#include "ui/image_trial_dialog.h"
#include "device/protocol.h"
#include "media/desk.h"
#include "queue/files.h"
#include "runtime/local_path.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include "ui/browser.h"
#include "ui/dialogs.h"
#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QPainter>
#include <QPainterPath>
#include <QProgressBar>
#include <QScopeGuard>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrentRun>

namespace phoneshrink {
namespace {
using namespace Qt::StringLiterals;
using namespace appearance;
struct ImageTrialResult { image::Result outcome; image::PreviewFrames original, compressed; queue::Stamp stamp; };

bool isDarkColor(const QColor &c) {
    return (c.red() * 299 + c.green() * 587 + c.blue() * 114) / 1000 < 128;
}

QIcon roleIcon(Glyph g, Button role) {
    if (usesSystemPalette()) return icon(g);
    const auto &t = tokens();
    if (role == Button::Primary) return icon(g, t.onAccent);
    if (role == Button::Danger) return icon(g, t.dangerInk);
    return icon(g);
}

class MatteSwatchButton final : public QPushButton {
public:
    MatteSwatchButton(const QString &caption, const QColor &col, QWidget *parent)
        : QPushButton(parent), caption_(caption), color_(col) {
        setObjectName(u"mattePresetBtn"_s);
        setAccessibleName(caption);
        setToolTip(caption + u" ("_s + col.name(QColor::HexRgb).toUpper() + u')');
        setAutoDefault(false);
        setFlat(true);
        setAttribute(Qt::WA_Hover, true);
        setCursor(Qt::PointingHandCursor);
        setFixedHeight(56);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this] { update(); });
    }

    void setSelected(bool on) {
        if (selected_ == on) return;
        selected_ = on;
        update();
    }

    QColor swatchColor() const { return color_; }

protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF bounds = QRectF(rect()).adjusted(1.5, 1.5, -1.5, -1.5);
        if (isDown()) {
            p.setPen(Qt::NoPen);
            p.setBrush(t.pressedBg);
            p.drawRoundedRect(bounds, metric::mediaRadius, metric::mediaRadius);
        } else if (underMouse() || selected_) {
            p.setPen(selected_ ? QPen(t.accent, 1.0) : Qt::NoPen);
            p.setBrush(selected_ ? t.selectionBg : t.hoverBg);
            p.drawRoundedRect(bounds, metric::mediaRadius, metric::mediaRadius);
        }

        const qreal cx = width() * 0.5;
        const qreal cy = 20.0;
        const qreal rad = 12.0;
        const QRectF circle(cx - rad, cy - rad, rad * 2.0, rad * 2.0);

        if (selected_) {
            p.setPen(QPen(t.accent, 2.0));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(circle.adjusted(-3.0, -3.0, 3.0, 3.0));
        }

        p.setPen(QPen(t.highContrast ? palette().color(QPalette::WindowText) : t.controlOutline, 1.0));
        p.setBrush(color_);
        p.drawEllipse(circle);

        if (selected_) {
            const QColor checkInk = isDarkColor(color_) ? QColor(u"#FFFFFF"_s) : QColor(u"#111111"_s);
            paintGlyph(p, QRectF(cx - 6.5, cy - 6.5, 13.0, 13.0), Glyph::Check, checkInk);
        }

        QFont f = appearance::font(Type::Caption, font());
        if (selected_) f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(t.highContrast ? palette().color(QPalette::WindowText)
                                : (selected_ ? t.selectionText : t.textSecondary));
        p.drawText(QRectF(2.0, 36.0, width() - 4.0, 16.0), Qt::AlignHCenter | Qt::AlignVCenter, caption_);

        if (hasFocus()) {
            p.setPen(QPen(t.focusRing, 1.5));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(bounds, metric::mediaRadius, metric::mediaRadius);
        }
    }

private:
    QString caption_;
    QColor color_;
    bool selected_ = false;
};

class MattePreviewWell final : public QLabel {
public:
    explicit MattePreviewWell(QWidget *parent) : QLabel(parent) {
        setObjectName(u"matteColorPreview"_s);
        setFixedHeight(44);
        setAlignment(Qt::AlignCenter);
        setFont(monoFont(13));
        setTabularNumbers(*this);
        connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this] { update(); });
    }

    void setColor(const QColor &c) {
        color_ = QColor(c.red(), c.green(), c.blue());
        setText(color_.name(QColor::HexRgb).toUpper());
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        QPainterPath clip;
        clip.addRoundedRect(r, metric::mediaRadius, metric::mediaRadius);
        p.save();
        p.setClipPath(clip);

        // Left checkerboard strip illustrates transparency matting into the chosen opaque color
        constexpr int cell = 6;
        const int stripW = 36;
        const QColor cA = t.highContrast ? palette().color(QPalette::Mid) : t.hairline;
        const QColor cB = t.highContrast ? palette().color(QPalette::Base) : t.cardBg;
        for (int y = 0; y < height(); y += cell) {
            for (int x = 0; x < stripW; x += cell) {
                const bool odd = ((x / cell) + (y / cell)) % 2 == 1;
                p.fillRect(QRect(x, y, cell, cell), odd ? cA : cB);
            }
        }
        p.fillRect(QRectF(stripW, 0, width() - stripW, height()), color_);
        p.setPen(QPen(t.hairline, 1.0));
        p.drawLine(QPointF(stripW + 0.5, 0), QPointF(stripW + 0.5, height()));
        p.restore();

        p.setPen(QPen(t.highContrast ? palette().color(QPalette::WindowText) : t.controlOutline, 1.0));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(r, metric::mediaRadius, metric::mediaRadius);

        QFont f = font();
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        p.setPen(isDarkColor(color_) ? QColor(u"#FFFFFF"_s) : QColor(u"#111111"_s));
        p.drawText(QRectF(stripW, 0, width() - stripW, height()), Qt::AlignCenter, text());
    }

private:
    QColor color_ = Qt::white;
};

class ImageStageLabel final : public QLabel {
public:
    ImageStageLabel(const QString &placeholder, const char *id, QWidget *parent) : QLabel(placeholder, parent) {
        setObjectName(QLatin1String(id));
        setTextFormat(Qt::PlainText);
        setFrameShape(QFrame::NoFrame);
        setType(*this, Type::Detail);
        setAlignment(Qt::AlignCenter);
        setWordWrap(true);
        setMinimumSize(300, 220);
        setMargin(space::tight);
        applyTheme();
        connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this] { applyTheme(); });
    }

protected:
    void paintEvent(QPaintEvent *e) override {
        const auto &t = tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        p.setBrush(t.highContrast ? palette().color(QPalette::Base) : t.mediaStageBg);
        p.setPen(QPen(t.highContrast ? palette().color(QPalette::Mid) : QColor(255, 255, 255, 22), 1.0));
        p.drawRoundedRect(r, metric::mediaRadius, metric::mediaRadius);
        p.end();
        QLabel::paintEvent(e);
    }

private:
    void applyTheme() {
        const auto &t = tokens();
        QPalette pal = palette();
        pal.setColor(QPalette::WindowText, t.highContrast ? QApplication::palette().color(QPalette::WindowText) : t.mediaText);
        setPalette(pal);
        update();
    }
};

QColor pickMatteColor(QWidget *owner, const QColor &initial) {
    const QPointer<QWidget> guard(owner);
    QPointer<QDialog> dlg(new QDialog(owner));
    const auto dlgGuard = qScopeGuard([dlg] { if (dlg) delete dlg; });
    dlg->setObjectName(u"imageMatteColorDialog"_s);
    dlg->setWindowTitle(u"选择 JPEG 不透明底色"_s);
    dlg->setMinimumWidth(420);

    auto *root = new QVBoxLayout(dlg);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *chrome = WindowChrome::attach(dlg, {WindowChrome::Kind::Dialog, true, true, false, false, 0});
    chrome->insertIntoLayout(root);

    auto *body = new QVBoxLayout;
    body->setContentsMargins(space::outer, space::related, space::outer, space::related);
    body->setSpacing(space::related);
    body->addWidget(makeWrapLabel(u"JPEG 不支持透明通道，请选择用于填充透明区域的不透明底色："_s, nullptr, Type::Detail));

    QColor chosen = initial.isValid() ? initial : QColor(Qt::white);
    auto *swatch = new MattePreviewWell(dlg);

    auto *rSpin = new QSpinBox(dlg); rSpin->setObjectName(u"matteRed"_s); rSpin->setRange(0, 255);
    auto *gSpin = new QSpinBox(dlg); gSpin->setObjectName(u"matteGreen"_s); gSpin->setRange(0, 255);
    auto *bSpin = new QSpinBox(dlg); bSpin->setObjectName(u"matteBlue"_s); bSpin->setRange(0, 255);
    for (auto *sp : {rSpin, gSpin, bSpin}) {
        setField(*sp);
        setTabularNumbers(*sp);
    }

    QList<MatteSwatchButton *> swatchButtons;
    const auto syncUi = [&](const QColor &c) {
        chosen = QColor(c.red(), c.green(), c.blue());
        rSpin->blockSignals(true); gSpin->blockSignals(true); bSpin->blockSignals(true);
        rSpin->setValue(chosen.red()); gSpin->setValue(chosen.green()); bSpin->setValue(chosen.blue());
        rSpin->blockSignals(false); gSpin->blockSignals(false); bSpin->blockSignals(false);
        swatch->setColor(chosen);
        for (auto *btn : swatchButtons) btn->setSelected(btn->swatchColor() == chosen);
    };

    auto *presetsCard = new SettingsCard(u"常用底色"_s, dlg);
    presetsCard->setRowPadding(8, 6);
    auto *presetsHost = new QWidget(presetsCard);
    auto *presets = new QHBoxLayout(presetsHost);
    presets->setContentsMargins(0, 0, 0, 0);
    presets->setSpacing(space::tight);
    for (const auto &[label, col] : {std::pair{u"纯白"_s, QColor(255, 255, 255)},
                                     std::pair{u"暖纸"_s, QColor(247, 243, 234)},
                                     std::pair{u"浅灰"_s, QColor(229, 231, 235)},
                                     std::pair{u"深灰"_s, QColor(43, 43, 43)},
                                     std::pair{u"纯黑"_s, QColor(0, 0, 0)}}) {
        auto *btn = new MatteSwatchButton(label, col, presetsHost);
        swatchButtons << btn;
        QObject::connect(btn, &QPushButton::clicked, dlg, [&syncUi, col] { syncUi(col); });
        presets->addWidget(btn, 1);
    }
    presetsCard->addFullRow(presetsHost);
    body->addWidget(presetsCard);

    body->addWidget(swatch);

    auto *rgbCard = new SettingsCard(u"自定义 RGB"_s, dlg);
    rgbCard->setRowPadding(12, 8);
    auto *rgbHost = new QWidget(rgbCard);
    auto *rgbRow = new QHBoxLayout(rgbHost);
    rgbRow->setContentsMargins(0, 0, 0, 0);
    rgbRow->setSpacing(space::small);
    rgbRow->addWidget(makeLabel(u"R"_s)); rgbRow->addWidget(rSpin, 1);
    rgbRow->addWidget(makeLabel(u"G"_s)); rgbRow->addWidget(gSpin, 1);
    rgbRow->addWidget(makeLabel(u"B"_s)); rgbRow->addWidget(bSpin, 1);
    rgbCard->addFullRow(rgbHost);
    body->addWidget(rgbCard);
    root->addLayout(body, 1);

    syncUi(chosen);

    const auto onRgb = [&] { syncUi(QColor(rSpin->value(), gSpin->value(), bSpin->value())); };
    QObject::connect(rSpin, &QSpinBox::valueChanged, dlg, [&onRgb](int) { onRgb(); });
    QObject::connect(gSpin, &QSpinBox::valueChanged, dlg, [&onRgb](int) { onRgb(); });
    QObject::connect(bSpin, &QSpinBox::valueChanged, dlg, [&onRgb](int) { onRgb(); });

    root->addWidget(makeHairline(dlg));

    auto *footerWrap = new QVBoxLayout;
    footerWrap->setContentsMargins(space::outer, space::related, space::outer, space::related);
    footerWrap->setSpacing(0);
    auto *okBtn = makeButton(u"确定"_s, "matteAccept", Button::Primary, dlg);
    okBtn->setAutoDefault(true);
    okBtn->setDefault(true);
    auto *cancelBtn = makeButton(u"取消"_s, "matteCancel", Button::Secondary, dlg);
    footerWrap->addLayout(makeDialogButtonRow(okBtn, cancelBtn));
    root->addLayout(footerWrap);

    QObject::connect(okBtn, &QPushButton::clicked, dlg, &QDialog::accept);
    QObject::connect(cancelBtn, &QPushButton::clicked, dlg, &QDialog::reject);
    const int rc = dlg->exec();
    return (!owner || guard) && dlg && rc == QDialog::Accepted ? chosen : QColor{};
}
} // namespace

TrialPullHandle::~TrialPullHandle() {
    stop();
    if (state) {
        state->alive = false;
        ++state->seq;
    }
}

void TrialPullHandle::stop() {
    if (!state || !state->active) return;
    ++state->seq;
    state->active = false;
    if (state->mtpPull) mtp::Library::cancel(std::exchange(state->mtpPull, {}));
    if (std::exchange(state->adbPull, false)) source.stop();
    browser.trialHasPriority(false);
}

void TrialPullHandle::start(const TrialSourceRef &in, MediaKind kind, const QString &dst,
                            std::function<void(quint64, quint64)> onProgress, std::function<void(queue::PullResult)> onDone) {
    if (!state) state = std::make_shared<State>();
    state->active = true;
    const auto req = ++state->seq;
    const auto st = state;
    browser.trialHasPriority(true);
    if (in.mtp) {
        st->mtpPull = browser.mtpLibrary()->preview(in.mtp->scope, in.mtp->rows.front().second, dst,
            [st, req, onProgress = std::move(onProgress)](quint64 g, quint64 t) { if (st->alive && st->seq == req && onProgress) onProgress(g, t); },
            [st, req, onDone = std::move(onDone)](mtp::Status res) mutable {
                if (!st->alive || st->seq != req) return;
                st->mtpPull.reset();
                onDone({res.detail, res.code == mtp::Code::Disconnected, queue::GalleryRefresh::NotAttempted, res.code == mtp::Code::Identity});
            });
    } else {
        queue::Job job;
        job.kind = kind;
        job.device = in.adb->device;
        job.source = in.adb->files.front();
        st->adbPull = true;
        source.pullTracked(job, dst,
            [st, req, onDone = std::move(onDone)](queue::PullResult r) mutable {
                if (!st->alive || st->seq != req) return;
                st->adbPull = false;
                onDone(std::move(r));
            },
            [st, req, onProgress = std::move(onProgress)](quint64 g, quint64 t) {
                if (st->alive && st->seq == req && onProgress) onProgress(g, t);
            });
    }
}

ImageTrialDialog::ImageTrialDialog(Browser &b, queue::Source &source, media::Tools t,
                                   std::shared_ptr<const queue::ImageProcessor> img, QString expDir,
                                   TrialSourceRef in, PhotoCompression ch,
                                   std::function<bool(const TrialSourceRef &)> freshCb,
                                   std::function<bool()> busyCb, std::function<void()> onState,
                                   QString scratch)
    : QDialog(&b), browser(b), pull(b, source), tools(std::move(t)), codec(std::move(img)),
      exportDir(std::move(expDir)), scratchDir(std::move(scratch)), input(std::move(in)), choice(std::move(ch)),
      isFresh(std::move(freshCb)), queueBusy(std::move(busyCb)), stateChanged(std::move(onState)),
      cancel(std::make_shared<image::Cancel>(false)) {
    setObjectName("productImageTrial");
    setWindowTitle(u"图片试压对比"_s);
    setMinimumWidth(700);

    const QString leafName = displayIdentity(QString::fromUtf8(input.name).section(u'/', -1));

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *chrome = WindowChrome::attach(this, {WindowChrome::Kind::Dialog, true, true, false, false, 0});
    chrome->setSubtitle(leafName);
    chrome->insertIntoLayout(root);

    auto *body = new QVBoxLayout;
    body->setContentsMargins(space::outer, space::related, space::outer, space::related);
    body->setSpacing(space::related);

    description = makeWrapLabel(leafName, nullptr, Type::Callout);
    setTabularNumbers(*description);
    body->addWidget(description);

    statusBanner = new CalloutBanner(u"正在临时复制原图…"_s, Status::Active, this);
    status = statusBanner->label();
    status->setObjectName("imageTrialStatus");
    setTabularNumbers(*status);
    body->addWidget(statusBanner);

    meter = new QProgressBar(this);
    setProgress(*meter);
    setBusyProgress(*meter);
    body->addWidget(meter);

    localNoticeBanner = new CalloutBanner(u"原手机未连接。对比与另存使用本次试压的电脑文件。"_s, Status::Neutral, this);
    localNotice = localNoticeBanner->label();
    localNotice->setObjectName("imageTrialLocalNotice");
    localNoticeBanner->hide();
    body->addWidget(localNoticeBanner);

    colorNoticeBanner = new CalloutBanner(u"预览色彩受限：此图片的色彩声明暂不支持，画面仅供参考。"_s, Status::Warning, this);
    colorNotice = colorNoticeBanner->label();
    colorNotice->setObjectName("imageTrialColorNotice");
    colorNoticeBanner->hide();
    body->addWidget(colorNoticeBanner);

    comparison = new QWidget(this);
    auto *panels = new QHBoxLayout(comparison);
    panels->setContentsMargins(0, 0, 0, 0);
    panels->setSpacing(space::related);
    const auto makePanel = [&](const QString &cap, const char *id, StatusBadge *&badgeOut) {
        auto *col = new QVBoxLayout;
        col->setContentsMargins(0, 0, 0, 0);
        col->setSpacing(space::small);

        auto *hdRow = new QHBoxLayout;
        hdRow->setContentsMargins(0, 0, 0, 0);
        hdRow->setSpacing(space::small);
        auto *hd = makeLabel(cap);
        setType(*hd, Type::Section);
        hdRow->addWidget(hd);
        badgeOut = new StatusBadge(QString(), Status::Neutral, comparison);
        badgeOut->hide();
        hdRow->addWidget(badgeOut);
        hdRow->addStretch(1);
        col->addLayout(hdRow);

        auto *view = new ImageStageLabel(u"无法显示预览"_s, id, comparison);
        col->addWidget(view, 1);
        panels->addLayout(col, 1);
        return view;
    };
    original = makePanel(u"原图"_s, "imageTrialOriginal", originalBadge);
    compressed = makePanel(u"压缩后"_s, "imageTrialCompressed", compressedBadge);
    comparison->hide();
    body->addWidget(comparison, 1);
    root->addLayout(body, 1);

    root->addWidget(makeHairline(this));

    auto *footerWrap = new QVBoxLayout;
    footerWrap->setContentsMargins(space::outer, space::related, space::outer, space::related);
    footerWrap->setSpacing(0);
    detail = makeButton(u"中心细节"_s, "imageTrialDetail", Button::Secondary, this);
    detail->setIcon(icon(Glyph::ZoomIn));
    detail->setCheckable(true);
    detail->setToolTip(u"查看同一个中心区域的原始像素，不缩放。"_s);
    detail->hide();

    save = makeButton(u"另存已验证成品"_s, "imageTrialSave", Button::Primary, this);
    save->setIcon(roleIcon(Glyph::Download, Button::Primary));
    connect(&ThemeBus::instance(), &ThemeBus::themeChanged, save, [s = save] {
        s->setIcon(roleIcon(Glyph::Download, Button::Primary));
    });
    save->hide();
    connect(save, &QPushButton::clicked, this, &ImageTrialDialog::saveOutput);

    closeBtn = makeButton(u"取消试压"_s, "imageTrialClose", Button::Secondary, this);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::reject);

    footerWrap->addLayout(makeDialogButtonRow(save, closeBtn, detail));
    root->addLayout(footerWrap);

    connect(this, &QDialog::finished, this, [this] {
        cancel->store(true);
        if (prompt) { auto *p = prompt.data(); prompt = nullptr; promptActive = false; p->reject(); }
        for (auto *child : findChildren<QDialog *>(QString{}, Qt::FindDirectChildrenOnly)) if (child->isVisible()) child->reject();
        if (spaceTimer) spaceTimer->stop();
        pull.stop();
        detachWorker();
        if (stateChanged) stateChanged();
        deleteLater();
    });

    const QString fallbackDir = runtime::canonicalLocalPath(tools.workspace);
    QString workDir = runtime::resolveWritableScratchDir(scratchDir, fallbackDir);
    owned = std::make_shared<QTemporaryDir>(workDir + u"/image-trial-XXXXXX"_s);
    if (!owned->isValid() && workDir != fallbackDir) {
        workDir = fallbackDir;
        owned = std::make_shared<QTemporaryDir>(workDir + u"/image-trial-XXXXXX"_s);
    }
    if (!owned->isValid()) { fail(u"无法创建电脑临时试压文件夹，请检查工作盘写入权限。"_s); return; }
    sourcePath = owned->filePath(u"source.bin"_s);

    const auto showProgress = [this](quint64 got, quint64 total) {
        const quint64 denom = total ? total : input.bytes;
        if (!got || !denom) { setBusyProgress(*meter); return; }
        const quint64 shown = qMin(got, denom);
        statusBanner->setText(u"正在复制到电脑 · %1 / %2 · %3%"_s.arg(sizeLabel(shown), sizeLabel(denom))
                                  .arg(int(100 * qBound(0.0, double(shown) / double(denom), 1.0))));
        statusBanner->setStatus(Status::Active);
        updateProgress(*meter, double(shown), double(denom));
    };
    spaceTimer = new QTimer(this);
    connect(spaceTimer, &QTimer::timeout, this, [this, workDir] {
        if (queue::available(workDir) < queue::reserveFor(qint64(input.bytes))) {
            spaceTimer->stop();
            reject();
            showMessage(&browser, QMessageBox::Warning, u"已停止试压"_s, u"工作卷空间不足。"_s);
        }
    });
    spaceTimer->start(180);
    const QPointer<ImageTrialDialog> self(this);
    pull.start(input, MediaKind::Image, sourcePath,
        [self, showProgress](quint64 g, quint64 t) { if (self) showProgress(g, t); },
        [self](queue::PullResult r) { if (self) self->onPulled(std::move(r)); });
    if (stateChanged) stateChanged();
}

void ImageTrialDialog::detachWorker() {
    if (!worker) return;
    auto *w = worker.data();
    worker = nullptr;
    w->disconnect(this);
    w->setParent(nullptr);
    if (w->isFinished()) w->deleteLater();
    else connect(w, &QFutureWatcherBase::finished, w, &QObject::deleteLater);
}

ImageTrialDialog::~ImageTrialDialog() {
    cancel->store(true);
    pull.stop();
    detachWorker();
}

void ImageTrialDialog::updateConnectionNotice(bool connected) {
    if (hasVerifiedOutput()) localNoticeBanner->setVisible(!connected);
    else if (!connected && pull.isActive()) reject();
}

void ImageTrialDialog::fail(const QString &text) {
    statusBanner->setText(text);
    statusBanner->setStatus(Status::Warning);
    meter->hide();
    closeBtn->setText(u"关闭"_s);
    if (stateChanged) stateChanged();
}

void ImageTrialDialog::onPulled(queue::PullResult r) {
    if (spaceTimer) spaceTimer->stop();
    pull.stop();
    if (stateChanged) stateChanged();
    if (cancel->load()) return;
    if (r.error.isEmpty() && !isFresh(input)) r.error = u"图片库或源文件已变化，请重新选择。"_s;
    if (!r.error.isEmpty()) { fail(r.error); return; }
    inspectPulled();
}

void ImageTrialDialog::inspectPulled() {
    statusBanner->setText(u"正在检查实际格式、图像结构和属性…"_s);
    statusBanner->setStatus(Status::Active);
    setBusyProgress(*meter);
    auto *inspector = new QFutureWatcher<image::PhotoInfo>(this);
    worker = inspector;
    const QPointer<ImageTrialDialog> self(this);
    connect(inspector, &QFutureWatcher<image::PhotoInfo>::finished, this, [self, inspector] {
        const auto info = inspector->result();
        inspector->deleteLater();
        if (!self) return;
        if (self->worker == inspector) self->worker = nullptr;
        if (self->cancel->load()) return;
        auto picked = self->choice;
        if (info.kind == image::PhotoKind::Still && !info.hdr && info.alpha && picked.format == image::Format::Jpeg && !picked.matte) {
            self->promptActive = true;
            if (self->stateChanged) self->stateChanged();
            const auto matte = pickMatteColor(self, Qt::white);
            if (!self) return;
            self->promptActive = false;
            if (self->stateChanged) self->stateChanged();
            if (self->cancel->load()) return;
            if (!matte.isValid()) { self->fail(u"未选择底色，未试压。"_s); return; }
            picked.matte = matte.rgb();
        }
        const auto d = decidePhotoFromInfo(info, self->input.name, picked);
        if (!d.plan) { self->fail(d.reason); return; }
        const auto leaf = displayIdentity(QString::fromUtf8(self->input.name).section(u'/', -1));
        auto launch = [self, leaf, caption = d.caption, plan = *d.plan]() mutable {
            if (!self) return;
            self->description->setText(leaf + u" · "_s + caption);
            self->runCompression(std::move(plan));
        };
        if (d.losses.isEmpty()) { launch(); return; }
        self->promptActive = true;
        if (self->stateChanged) self->stateChanged();
        self->prompt = confirmAsync(self, u"确认试压副本"_s,
            u"原图不变。所选输出的属性变化：\n\n• "_s + d.losses.join(u"\n• "_s), u"确认并试压"_s,
            [self, launch = std::move(launch)](bool accepted) mutable {
                if (!self) return;
                self->prompt = nullptr;
                self->promptActive = false;
                if (self->stateChanged) self->stateChanged();
                if (!self->cancel->load()) {
                    if (accepted) launch();
                    else self->fail(u"未确认属性变化，未试压。"_s);
                }
            });
    });
    inspector->setFuture(QtConcurrent::run([dir = owned, path = sourcePath, c = cancel] { return image::inspectPhotoFile(path, *c); }));
    if (stateChanged) stateChanged();
}

void ImageTrialDialog::runCompression(QJsonObject plan) {
    statusBanner->setText(u"正在压缩并校验…"_s);
    statusBanner->setStatus(Status::Active);
    setBusyProgress(*meter);
    auto *w = new QFutureWatcher<ImageTrialResult>(this);
    worker = w;
    const auto dpr = devicePixelRatioF();
    const auto parsedPlan = image::Plan::fromJson(plan);
    const bool mustShrink = !parsedPlan || parsedPlan->skipIfLarger;
    const QPointer<ImageTrialDialog> self(this);
    connect(w, &QFutureWatcher<ImageTrialResult>::finished, this, [self, w, dpr, plan, mustShrink] {
        const auto res = w->result();
        w->deleteLater();
        if (!self) return;
        if (self->worker == w) self->worker = nullptr;
        if (self->stateChanged) self->stateChanged();
        if (self->cancel->load()) return;
        self->meter->hide();
        self->closeBtn->setText(u"关闭"_s);
        const auto &out = res.outcome;
        const auto sb = out.report.sourceBytes, ob = out.report.outputBytes;
        if (out.report.status != image::Status::Verified || out.path.isEmpty() || ob <= 0 || (mustShrink && ob >= sb)) {
            self->fail((out.report.status == image::Status::Skipped ? u"未生成成品："_s : u"试压未完成："_s) + out.report.detail);
            return;
        }
        const double pct = sb > 0 ? (ob < sb ? 100.0 * (sb - ob) / sb : 100.0 * (ob - sb) / sb) : 0.0;
        QString text = ob < sb
            ? u"通过校验 · %1 → %2 · 节省 %3%"_s.arg(sizeLabel(sb), sizeLabel(ob)).arg(pct, 0, 'f', 1)
            : u"通过校验 · %1 → %2 · 体积增加 %3%"_s.arg(sizeLabel(sb), sizeLabel(ob)).arg(pct, 0, 'f', 1);
        if (!out.report.sourceDescription.isEmpty()) text += u'\n' + out.report.sourceDescription + u" → "_s + out.report.outputDescription;
        if (!out.report.accommodations.isEmpty()) text += u"\n确认的变化："_s + out.report.accommodations.join(u"、"_s);
        self->statusBanner->setText(text);
        self->statusBanner->setToolTip(QStringLiteral("%1 → %2 字节").arg(sb).arg(ob));
        self->status->setToolTip(QStringLiteral("%1 → %2 字节").arg(sb).arg(ob));
        self->statusBanner->setStatus(Status::Success);

        self->originalBadge->setStatus(Status::Neutral, sizeLabel(sb));
        self->originalBadge->show();
        self->compressedBadge->setStatus(ob < sb ? Status::Success : Status::Warning,
            ob < sb ? u"%1 · -%2%"_s.arg(sizeLabel(ob)).arg(pct, 0, 'f', 1)
                    : u"%1 · +%2%"_s.arg(sizeLabel(ob)).arg(pct, 0, 'f', 1));
        self->compressedBadge->show();

        if (res.stamp.valid() && res.stamp.bytes == ob) {
            self->verifiedPath = out.path;
            self->verifiedPlanJson = plan;
            self->verifiedStamp = res.stamp;
            self->save->show();
        }
        self->colorNoticeBanner->setVisible(res.original.colorLimited || res.compressed.colorLimited);
        self->comparison->show();
        const auto showFrames = [self, orig = res.original, comp = res.compressed, dpr](bool zoom) {
            if (!self) return;
            self->detail->setText(zoom ? u"返回全图"_s : u"中心细节"_s);
            self->detail->setToolTip(zoom ? u"对比完整构图。"_s : u"查看同一个中心区域的原始像素，不缩放。"_s);
            for (const auto &[v, fr] : {std::pair{self->original, &orig}, std::pair{self->compressed, &comp}})
                if (const auto &f = zoom ? fr->detail : fr->fit; !f.isNull()) {
                    auto px = QPixmap::fromImage(f);
                    px.setDevicePixelRatio(dpr);
                    v->setPixmap(px);
                }
        };
        if (!res.original.detail.isNull() && !res.compressed.detail.isNull()) {
            self->detail->show();
            connect(self->detail, &QPushButton::toggled, self, showFrames);
        }
        showFrames(false);
        self->adjustSize();
    });
    queue::Job j;
    j.kind = MediaKind::Image;
    j.plan = plan;
    j.source.path = input.name;
    w->setFuture(QtConcurrent::run([proc = codec, dir = owned, path = sourcePath, parsedPlan,
                                    sf = queue::imageSourceFormat(j), df = queue::imageOutputFormat(j), c = cancel, box = QSize(300, 220) * dpr] {
        if (!parsedPlan) return ImageTrialResult{};
        ImageTrialResult r{proc->compress(path, *parsedPlan, dir->path(), *c), {}, {}, {}};
        if (r.outcome.report.status == image::Status::Verified && !c->load()) {
            r.original = image::readPreview(path, sf, box, box, *c);
            if (!c->load()) r.compressed = image::readPreview(r.outcome.path, df, box, box, *c);
            if (!c->load()) r.stamp = queue::observe(r.outcome.path, *c).stamp;
        }
        return r;
    }));
    if (stateChanged) stateChanged();
}

void ImageTrialDialog::saveOutput() {
    if (verifiedPath.isEmpty()) return;
    const QPointer<ImageTrialDialog> self(this);
    const auto ext = QFileInfo(verifiedPath).suffix();
    const auto target = media::choosePath(this, QDir(exportDir).filePath(QStringLiteral("trial-output.%1").arg(ext.isEmpty() ? u"jpg"_s : ext)),
                                          tools.root, media::PathMode::SaveFile, u"另存试压图片"_s);
    if (!self || target.isEmpty()) return;
    media::Cancel never{false};
    QString err;
    const bool ok = queue::atomicCopyAndPublish(verifiedPath, verifiedStamp, target, never, err);
    statusBanner->setText(ok ? u"已另存到电脑："_s + QDir::toNativeSeparators(target) : u"另存失败："_s + err);
    statusBanner->setStatus(ok ? Status::Success : Status::Warning);
    if (ok) {
        save->setEnabled(false);
        ToastChip::showNear(save, u"已另存成品"_s, Status::Success);
    }
}
} // namespace phoneshrink
