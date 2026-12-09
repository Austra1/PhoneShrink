#include "media/desk.h"
#include "media/presets.h"
#include "runtime/local_path.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include "ui/dialogs.h"
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMutex>
#include <QMutexLocker>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>
#include <cmath>
#include <tuple>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace phoneshrink::media {
namespace {
using namespace appearance;

void spacing(QLayout &l, int m = space::section, int g = space::related) {
    l.setContentsMargins(m, m, m, m);
    l.setSpacing(g);
}

QLabel *label(const QString &text = {}, const char *style = nullptr) {
    auto *w = new QLabel(text);
    w->setTextFormat(Qt::PlainText);
    if (style) {
        const auto role = QLatin1String(style);
        if (role == "title") setType(*w, Type::Title);
        else if (role == "section") setType(*w, Type::Section);
        else if (role == "callout") setType(*w, Type::Callout);
        else if (role == "muted") { setType(*w, Type::Detail); setMuted(*w, true); }
    }
    return w;
}

QPushButton *button(const QString &caption, const char *name = nullptr, Button role = Button::Secondary) {
    auto *b = new QPushButton(caption);
    if (name) b->setObjectName(name);
    setButton(*b, role);
    b->setAutoDefault(false);
    return b;
}

QIcon roleIcon(Glyph g, Button role) {
    if (usesSystemPalette()) return icon(g);
    const auto &t = tokens();
    if (role == Button::Primary) return icon(g, t.onAccent);
    if (role == Button::Danger) return icon(g, t.dangerInk);
    return icon(g);
}

class Hairline final : public QWidget {
public:
    explicit Hairline(bool vertical = false, QWidget *parent = nullptr) : QWidget(parent) {
        if (vertical) setFixedWidth(1);
        else setFixedHeight(1);
        connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this] { update(); });
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), tokens().highContrast ? palette().color(QPalette::Mid) : tokens().hairline);
    }
};

class SurfacePanel final : public QWidget {
public:
    enum class Role { Sidebar, StatusBar, Content };
    explicit SurfacePanel(Role role, QWidget *parent = nullptr) : QWidget(parent), role_(role) {
        connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this] { update(); });
    }
protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = tokens();
        QPainter p(this);
        if (t.highContrast) {
            p.fillRect(rect(), palette().color(QPalette::Window));
            return;
        }
        const QColor bg = role_ == Role::Sidebar   ? t.sidebarBg
                        : role_ == Role::StatusBar ? t.statusBarBg
                                                   : t.contentBg;
        p.fillRect(rect(), bg);
    }
private:
    Role role_;
};

void syncTransparentEditor(QPlainTextEdit &edit) {
    const auto &t = tokens();
    QPalette pal = edit.palette();
    if (!t.highContrast) {
        pal.setColor(QPalette::Base, Qt::transparent);
        pal.setColor(QPalette::Text, t.textPrimary);
    }
    edit.setPalette(pal);
    if (edit.viewport()) edit.viewport()->setAutoFillBackground(t.highContrast);
}

QString bytes(qint64 n) {
    return n < 0 ? "—" : n < 1024 ? QString::number(n) + " B"
         : n < 1024 * 1024 ? QString::number(n / 1024.0, 'f', 1) + " KiB"
         : QString::number(n / (1024.0 * 1024), 'f', 2) + " MiB";
}

QString time(double sec) {
    const int s = qMax(0, qRound(sec));
    return QString("%1:%2").arg(s / 60, 2, 10, QChar('0')).arg(s % 60, 2, 10, QChar('0'));
}

void selectValue(QComboBox *cb, int v) { cb->setCurrentIndex(qMax(0, cb->findData(v))); }

QComboBox *list(QWidget *owner, const QList<QPair<QString, int>> &entries, int chosen) {
    auto *cb = new QComboBox(owner);
    for (const auto &[name, id] : entries) cb->addItem(name, id);
    selectValue(cb, chosen);
    setField(*cb);
    return cb;
}

QSpinBox *spin(QWidget *owner, int lo, int hi, int val, const QString &suffix = {}) {
    auto *s = new QSpinBox(owner);
    s->setRange(lo, hi);
    s->setValue(val);
    s->setSuffix(suffix);
    setField(*s);
    setTabularNumbers(*s);
    return s;
}

double parseRatio(const QString &t, QChar sep) {
    const auto at = t.indexOf(sep);
    if (at <= 0) return 0;
    bool a = false, b = false;
    const auto n = t.left(at).toLongLong(&a), d = t.mid(at + 1).toLongLong(&b);
    return a && b && n > 0 && d > 0 ? double(n) / double(d) : 0;
}

bool swappedByRotation(const QJsonObject &vs) {
    auto q = [](double deg) { const auto m = std::llround(std::abs(deg)) % 180; return std::isfinite(deg) && m >= 45 && m <= 135; };
    for (const auto &e : vs["side_data_list"].toArray()) {
        const auto o = e.toObject();
        if (o["side_data_type"].toString() == "Display Matrix" && o.contains("rotation")) {
            const auto v = o["rotation"];
            if (v.isDouble()) return q(v.toDouble());
            bool ok = false;
            const auto p = v.toString().toDouble(&ok);
            if (ok) return q(p);
        }
    }
    bool ok = false;
    const auto p = vs["tags"].toObject()["rotate"].toString().toDouble(&ok);
    return ok && q(p);
}

QSizeF displayDimensions(QSize coded, const QString &sarText, bool rotated) {
    if (coded.width() <= 0 || coded.height() <= 0) return {};
    double sar = parseRatio(sarText, ':');
    if (sar <= 0) sar = parseRatio(sarText, '/');
    if (sar <= 0) sar = 1.0;
    double w = sar >= 1.0 ? coded.width() * sar : coded.width();
    double h = sar >= 1.0 ? coded.height() : coded.height() / sar;
    if (rotated) std::swap(w, h);
    return {w, h};
}

QSizeF displayDimensions(const QJsonObject &vs) {
    return displayDimensions({vs["width"].toInt(), vs["height"].toInt()}, vs["sample_aspect_ratio"].toString(), swappedByRotation(vs));
}

QString encoderFamily(const QString &enc) {
    if (enc.endsWith("_nvenc")) return QStringLiteral("nvenc");
    if (enc.endsWith("_qsv")) return QStringLiteral("qsv");
    if (enc.endsWith("_amf")) return QStringLiteral("amf");
    if (enc == "libx264" || enc == "libx265") return QStringLiteral("cpu");
    return {};
}

QString saveFilterForPath(const QString &path) {
    const auto ext = QFileInfo(path).suffix().toLower();
    if (ext == "jpg" || ext == "jpeg" || ext == "jpe") return QStringLiteral("JPEG 图片 (*.jpg *.jpeg);;所有文件 (*.*)");
    if (ext == "png") return QStringLiteral("PNG 图片 (*.png);;所有文件 (*.*)");
    if (ext == "webp") return QStringLiteral("WebP 图片 (*.webp);;所有文件 (*.*)");
    if (ext == "tif" || ext == "tiff") return QStringLiteral("TIFF 图片 (*.tif *.tiff);;所有文件 (*.*)");
    if (ext == "mp4") return QStringLiteral("MP4 视频 (*.mp4);;所有文件 (*.*)");
    if (!ext.isEmpty()) return QString("%1 文件 (*.%2);;所有文件 (*.*)").arg(ext.toUpper(), ext);
    return QStringLiteral("所有文件 (*.*)");
}
} // namespace

QString qualityLabel(int level) {
    return level >= PresetHigh ? "高画质" : level == PresetBalanced ? "均衡"
         : level <= PresetCompact ? "高压缩" : QString("质量 %1/5").arg(std::clamp(level, 1, 5));
}

QString playerLabel(Player value) {
    return QStringList{"电脑本地", "现代手机 · HEVC / H.264", "通用兼容 · H.264"}.value(int(value));
}

QString frameChoice(const Settings &s) { return s.frameBox ? QString("最高 %1p").arg(s.frameBox) : "保留原尺寸"; }
QString fpsChoice(int peak) { return peak ? QString("最高 %1 fps").arg(peak) : "保持原帧率"; }

QString qualityChoice(const Settings &s, const QString &encoder) {
    if (s.videoKbps) return QString("目标码率 %1 Mb/s").arg(s.videoKbps / 1000., 0, 'g', 5);
    if (s.qualityValue >= 0) {
        const auto v = qualityValueText(encoder, s.qualityValue);
        return v.startsWith("CQ 自动") ? v : "自定义 " + v;
    }
    return QString("质量 %1/5").arg(std::clamp(s.qualityLevel, 1, 5));
}

QString settingsSummary(const Settings &s) {
    return QStringList{qualityChoice(s, s.encoder), s.encoder.isEmpty() ? "自动" : codecLabel(s.encoder),
                       frameChoice(s), fpsChoice(s.peakFps)}.join(" · ");
}

QuickPanel::QuickPanel(QWidget *owner, std::function<void(Settings)> apply) : QWidget(owner), change(std::move(apply)) {
    auto *outer = new QVBoxLayout(this);
    spacing(*outer, 0, space::small);

    segmented = new SegmentedGroup(this);
    segmented->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    for (const auto &[title, id, lvl] : {std::tuple{"体积优先", "quickCompact", PresetCompact},
                                         {"均衡", "quickBalanced", PresetBalanced},
                                         {"画质优先", "quickHigh", PresetHigh}}) {
        auto *b = button(title, id, Button::Quiet);
        b->setCheckable(true);
        b->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        b->setToolTip(QString(title) + (lvl == PresetHigh ? " · 高画质有损，非无损" : ""));
        segmented->addButton(b);
        shortcuts << b;
        connect(b, &QPushButton::clicked, this, [this, lvl] { change(withQuickPreset(settings, lvl)); });
    }
    outer->addWidget(segmented);

    matching = label({}, "muted");
    matching->setObjectName("quickMatching");
    matching->setContentsMargins(4, 0, 4, 0);
    outer->addWidget(matching);

    card = new SettingsCard(QString(), this);
    card->setRowPadding(12, 7);

    frame = list(this, {{"保留原尺寸", 0}, {"最高 2160p", 2160}, {"最高 1440p", 1440},
                        {"最高 1080p", 1080}, {"最高 720p", 720}, {"最高 480p", 480}}, 0);
    fps = list(this, {{"保持原帧率", 0}, {"最高 30 fps", 30}, {"最高 60 fps", 60}}, 0);
    quality = list(this, {}, 0);
    phone = list(this, {{"超限时询问", int(Phone::Ask)}, {"按手机兼容上限", int(Phone::Limit)},
                        {"保留所选规格", int(Phone::Preserve)}}, int(Phone::Ask));
    phone->setToolTip("逐条检查，仅超出手机常规规格的视频受影响；保留高规格时请在手机上试播确认。");
    saved = list(this, {}, 0);

    for (auto *c : {frame, fps, quality, phone, saved}) {
        c->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        c->setMinimumContentsLength(10);
        c->setMinimumWidth(148);
        c->setMaximumWidth(164);
        setTabularNumbers(*c);
    }
    frame->setObjectName("quickResolution");
    fps->setObjectName("quickFps");
    quality->setObjectName("quickQuality");
    phone->setObjectName("quickPhone");
    saved->setObjectName("quickSavedPreset");

    card->addRow(QStringLiteral("分辨率"), frame);
    card->addRow(QStringLiteral("帧率"), fps);
    card->addRow(QStringLiteral("质量等级"), quality);
    phoneRow = card->addRow(QStringLiteral("超出手机规格时"), phone);
    savedRow = card->addRow(QStringLiteral("我的预设"), saved);
    outer->addWidget(card);

    connect(frame, &QComboBox::activated, this, [this](int i) {
        if (const int v = frame->itemData(i).toInt(); v >= 0) { auto s = settings; s.frameBox = v; change(s); }
    });
    connect(fps, &QComboBox::activated, this, [this](int i) {
        if (const int v = fps->itemData(i).toInt(); v >= 0) { auto s = settings; s.peakFps = v; change(s); }
    });
    connect(quality, &QComboBox::activated, this, [this](int i) {
        if (const int v = quality->itemData(i).toInt(); v > 0) {
            auto s = settings; s.qualityLevel = v; s.qualityValue = -1; s.videoKbps = 0; change(s);
        }
    });
    connect(phone, &QComboBox::activated, this, [this](int i) {
        auto s = settings; s.phone = Phone(phone->itemData(i).toInt()); change(s);
    });
    connect(saved, &QComboBox::activated, this, [this](int i) {
        if (const auto s = Settings::fromJson(presets[saved->itemData(i).toString()].toObject())) change(*s);
    });
}

void QuickPanel::sync(const Settings &s, const Capabilities &caps, const QJsonObject &choices) {
    settings = s;
    presets = choices;
    const auto resolved = resolveSettings(s, caps);
    const auto active = quickPreset(s);
    matching->setText(active ? QString("当前：") + (*active == PresetHigh ? "画质优先" : *active == PresetBalanced ? "均衡" : "体积优先")
                             : "当前：自定义");
    matching->setVisible(!active);

    QPushButton *activeBtn = nullptr;
    static constexpr int btnLvls[]{PresetCompact, PresetBalanced, PresetHigh};
    for (qsizetype i = 0; i < shortcuts.size(); ++i) {
        const bool on = active && *active == btnLvls[i];
        {
            const QSignalBlocker block(shortcuts[i]);
            shortcuts[i]->setChecked(on);
        }
        shortcuts[i]->update();
        if (on) activeBtn = shortcuts[i];
    }
    segmented->setActiveButton(activeBtn);

    selectValue(frame, s.frameBox);
    if (const int custom = fps->findData(-1); custom >= 0) fps->removeItem(custom);
    if (s.peakFps && fps->findData(s.peakFps) < 0) {
        fps->addItem(fpsChoice(s.peakFps), -1);
        selectValue(fps, -1);
    } else {
        selectValue(fps, s.peakFps);
    }

    quality->clear();
    for (int i = 1; i <= 5; ++i) quality->addItem(QString("%1/5").arg(i), i);
    if (s.videoKbps || s.qualityValue >= 0) {
        quality->addItem(qualityChoice(s, resolved.encoder), 0);
        selectValue(quality, 0);
    } else {
        selectValue(quality, std::clamp(s.qualityLevel, 1, 5));
    }
    const QString meaning = s.videoKbps ? "手机兼容模式下仍会遵循对应分辨率的码率上限。"
        : s.qualityValue >= 0 ? (resolved.encoder.endsWith("_nvenc") ? "CQ 0 为自动；非零数值越小画质越清晰。"
            : resolved.encoder == "libx264" ? "CRF 越小画质越清晰；CRF 0 为无损。" : "质量值越小画质越清晰。")
        : "等级越高画质越清晰（最高档仍为有损压缩）。";
    quality->setToolTip(quality->currentText() + " · " + meaning);

    phoneRow->setVisible(phoneChoiceNeeded(s));
    selectValue(phone, int(s.phone));
    savedRow->setVisible(!presets.isEmpty());
    saved->clear();
    saved->addItem("选择已保存预设…");
    for (const auto &name : presets.keys()) {
        saved->addItem(name, name);
        if (presets[name].toObject() == s.toJson()) saved->setCurrentIndex(saved->count() - 1);
    }
    saved->setToolTip(saved->currentText());
    card->cardFrame()->update();
}

QString planSummary(const Info &in, const Plan &p) {
    if (!p.valid()) return p.error;
    const auto v = in.video();
    QSize from(v["width"].toInt(), v["height"].toInt()), to = p.dimensions;
    if (swappedByRotation(v)) { from.transpose(); to.transpose(); }
    const double fps = parseRatio(v["avg_frame_rate"].toString(), '/');
    const auto sz = [](QSize s) { return QString("%1×%2").arg(s.width()).arg(s.height()); };
    return QString("%1%2 → %3 · %4 · %5 · %6").arg(sz(from), fps > 0 ? " / " + QString::number(fps, 'g', 4) + " fps" : QString(),
        sz(to), fpsChoice(p.peakFps), p.codec == "h264" ? "H.264" : p.codec.toUpper(), qualityChoice(p.settings, p.encoder));
}

QSize playWindowSize(const QJsonObject &vs, const QSize &avail) {
    const int maxW = avail.width() > 0 ? qMin(960, qMax(1, int(std::floor(avail.width() * 0.85)))) : 960;
    const int maxH = avail.height() > 0 ? qMin(640, qMax(1, int(std::floor(avail.height() * 0.85)))) : 640;
    const auto disp = displayDimensions(vs);
    if (disp.width() <= 0 || disp.height() <= 0) return {maxW, qMin(maxH, qMax(1, maxW * 9 / 16))};
    const double sc = qMin(maxW / disp.width(), maxH / disp.height());
    return {qBound(1, int(std::lround(disp.width() * sc)), maxW), qBound(1, int(std::lround(disp.height() * sc)), maxH)};
}

namespace {
std::pair<QWidget *, std::function<std::optional<Settings>()>>
videoSettingsEditor(QWidget *owner, Settings s, const Capabilities &caps, bool includePlayer, bool inPreset,
                    std::function<void(bool)> validityChanged = {}) {
    auto *pages = new QTabWidget(owner);
    pages->setObjectName("advancedGroups");
    pages->setDocumentMode(true);
    setSegmentedTabs(*pages->tabBar());

    auto makePage = [&](const QString &name) {
        auto *scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->viewport()->setAutoFillBackground(false);
        auto *page = new QWidget;
        page->setAutoFillBackground(false);
        auto *body = new QVBoxLayout(page);
        body->setContentsMargins(space::tight, space::related, space::tight, space::small);
        body->setSpacing(space::related);
        scroll->setWidget(page);
        pages->addTab(scroll, name);
        return body;
    };

    auto *videoPage = makePage(inPreset ? QStringLiteral("画面与画质") : QStringLiteral("视频"));
    auto *encoderPage = inPreset ? makePage(QStringLiteral("编码")) : videoPage;
    auto *audioPage = makePage(QStringLiteral("音频"));
    auto *metadataPage = makePage(QStringLiteral("字幕与元数据"));
    auto *validationPage = makePage(inPreset ? QStringLiteral("节省空间") : QStringLiteral("验证"));
    auto &d = *pages;

    auto tuneCombo = [](QComboBox *cb, int minChars = 14) {
        cb->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        cb->setMinimumContentsLength(minChars);
        cb->setMinimumWidth(240);
        cb->setMaximumWidth(300);
        return cb;
    };

    auto *target = tuneCombo(list(&d, {{playerLabel(Player::Local), int(Player::Local)},
                                       {playerLabel(Player::Modern), int(Player::Modern)},
                                       {playerLabel(Player::Compatible), int(Player::Compatible)}}, int(s.player)), 14);
    if (!includePlayer) target->hide();

    auto *enc = new QComboBox(&d);
    enc->setObjectName("advancedEncoder");
    setField(*enc);
    tuneCombo(enc, 16);
    enc->addItem("自动（硬件优先，可用 CPU）", QString());
    constexpr int adapterRole = Qt::UserRole + 1;
    for (const auto &c : caps) if (c.available) {
        enc->addItem(c.encoder == "libx264" ? QString("仅 CPU · H.264 / x264") : capabilityLabel(c), c.encoder);
        enc->setItemData(enc->count() - 1, c.adapter, adapterRole);
    }
    const bool noEncoder = enc->count() == 1;
    int selected = -1;
    for (int i = 0; i < enc->count(); ++i)
        if (enc->itemData(i).toString() == s.encoder && enc->itemData(i, adapterRole).toString() == s.adapter) { selected = i; break; }
    if (selected < 0) {
        const auto *cap = encoderCapability(s, caps);
        if (cap && !inPreset) {
            for (int i = 0; i < enc->count(); ++i)
                if (enc->itemData(i).toString() == cap->encoder && enc->itemData(i, adapterRole).toString() == cap->adapter) {
                    selected = i;
                    break;
                }
        }
        if (selected < 0) {
            enc->addItem(cap ? "原有设置 · " + codecLabel(s.encoder) : "未通过探测 · " + s.encoder, s.encoder);
            selected = enc->count() - 1;
            enc->setItemData(selected, s.adapter, adapterRole);
        }
    }
    enc->setCurrentIndex(selected);

    auto *decode = tuneCombo(list(&d, {{"软件解码（默认）", 0}, {"CUDA 解码（自动回退软件）", 1}}, s.cudaDecode), 14);
    decode->setObjectName("advancedDecode");
    auto *speed = new QComboBox(&d);
    speed->setObjectName("advancedSpeed");
    setField(*speed);
    tuneCombo(speed, 12);

    const auto effectiveEncoder = [enc, target, caps] {
        const auto c = enc->currentData().toString();
        return c.isEmpty() ? recommendedEncoder(Player(target->currentData().toInt()), caps) : c;
    };
    const auto fillSpeed = [speed, effectiveEncoder, inPreset](QString pref, bool keep = false) {
        speed->clear();
        speed->addItem("编码器默认", QString());
        const auto a = effectiveEncoder();
        if (a == "libx264" || a == "libx265") for (auto x : {"veryfast", "fast", "medium", "slow", "veryslow"}) speed->addItem(x, x);
        else if (a.endsWith("_amf")) for (auto x : {"speed", "balanced", "quality"}) speed->addItem(x, x);
        else if (a.endsWith("_qsv")) for (auto x : {"veryfast", "faster", "fast", "medium", "slow", "slower", "veryslow"}) speed->addItem(x, x);
        else if (a.endsWith("_nvenc")) for (int i = 1; i <= 7; ++i) {
            const auto k = "p" + QString::number(i);
            speed->addItem(k + (i == 1 ? "  ·  最快" : i == 7 ? "  ·  最慢" : ""), k);
        }
        if (inPreset && keep && !pref.isEmpty() && speed->findData(pref) < 0) speed->addItem(pref + "（原有设置）", pref);
        speed->setCurrentIndex(qMax(0, speed->findData(pref)));
    };
    fillSpeed(s.encoderPreset, true);

    const auto restrictDecode = [effectiveEncoder, decode] {
        const bool ok = effectiveEncoder().endsWith("_nvenc");
        decode->setEnabled(ok);
        if (!ok) decode->setCurrentIndex(decode->findData(0));
    };
    restrictDecode();
    QObject::connect(enc, &QComboBox::currentIndexChanged, &d, [fillSpeed, restrictDecode] { fillSpeed({}); restrictDecode(); });

    auto *rate = tuneCombo(list(&d, {{"随质量等级 / 预设", 0}, {"手动质量值", 1}, {"目标视频码率（VBR / ABR）", 2}},
                                s.videoKbps ? 2 : s.qualityValue >= 0 ? 1 : 0), 14);
    auto *cq = spin(&d, 0, 51, s.qualityValue < 0 ? 24 : s.qualityValue);
    cq->setMinimumWidth(116);
    auto *kbps = spin(&d, inPreset && s.videoKbps > 0 && s.videoKbps < 100 ? s.videoKbps : 100, 100000,
                      s.videoKbps ? s.videoKbps : 4000, " kb/s");
    kbps->setMinimumWidth(132);
    auto *fps = tuneCombo(list(&d, {{"保持原帧率（支持动态帧率）", 0}, {"最高 24 fps", 24}, {"最高 25 fps", 25},
                                    {"最高 30 fps", 30}, {"最高 50 fps", 50}, {"最高 60 fps", 60}}, s.peakFps), 14);
    if (s.peakFps && fps->findData(s.peakFps) < 0) {
        fps->addItem(fpsChoice(s.peakFps), s.peakFps);
        selectValue(fps, s.peakFps);
    }
    rate->setObjectName("advancedRate");
    cq->setObjectName("advancedQuality");
    kbps->setObjectName("advancedVideoKbps");
    fps->setObjectName("advancedFps");

    auto *pix = tuneCombo(list(&d, {{"4:2:0 · 自动位深", 0}, {"4:2:0 · 8-bit", 8}, {"4:2:0 · 10-bit", 10}}, s.depth), 12);
    auto *audio = tuneCombo(list(&d, {{"兼容优先：兼容轨直拷，其他转 AAC", 0}, {"原样复制", 1}, {"重新编码 AAC", 2}, {"不带音频", 3}},
                                 int(s.audio)), 16);
    auto *tracks = tuneCombo(list(&d, {{"保留全部音轨", 0}, {"仅第一音轨", 1}}, int(s.tracks)), 12);
    auto *audioRate = spin(&d, 32, 512, s.audioKbps, " kb/s");
    audioRate->setObjectName("advancedAudioKbps");
    audioRate->setMinimumWidth(124);
    auto *subs = tuneCombo(list(&d, {{"保留文本字幕（自动转 MP4 mov_text）", 1}, {"不带字幕", 0}}, s.subtitles), 16);

    auto *sdr8 = new QCheckBox(&d);
    sdr8->setObjectName("advancedSdr4208");
    sdr8->setAccessibleName(QStringLiteral("强制 8-bit 4:2:0 输出（HDR 不做色调映射）"));
    sdr8->setChecked(s.sdr4208);
    sdr8->setToolTip("强制按 8-bit 4:2:0 输出；HDR 源不做色调映射，建议现代设备 10-bit HEVC 保留 HDR。");
    setToggleSwitch(*sdr8);

    auto *stereo = new QCheckBox(&d);
    stereo->setObjectName("advancedStereoAac");
    stereo->setAccessibleName(QStringLiteral("重编码 AAC-LC：48 kHz，最多双声道"));
    stereo->setChecked(s.stereoAac);
    setToggleSwitch(*stereo);

    auto *omit = new QLineEdit(&d);
    omit->setObjectName("advancedOmitSubtitleTracks");
    omit->setPlaceholderText("例如 2, 4（源轨道编号）");
    omit->setMinimumWidth(240);
    omit->setMaximumWidth(300);
    setField(*omit);
    setTabularNumbers(*omit);
    {
        QStringList idx;
        for (int i : s.omitSubtitles) idx << QString::number(i);
        omit->setText(idx.join(", "));
    }
    const auto omitList = [omit, subs]() -> std::optional<QList<int>> {
        QList<int> r;
        const auto in = omit->text().trimmed();
        if (in.isEmpty() || !subs->currentData().toBool()) return r;
        for (const auto &p : in.split(',')) {
            bool ok = false;
            const int idx = p.trimmed().toInt(&ok);
            if (!ok || idx < 0 || idx > 1023 || r.size() >= 64 || r.contains(idx)) return {};
            r << idx;
        }
        std::sort(r.begin(), r.end());
        return r;
    };

    auto *tags = tuneCombo(list(&d, {{"保留拍摄时间、GPS、文件时间与章节", 1}, {"不复制描述性元数据和章节", 0}}, s.metadata), 16);
    auto *saving = spin(&d, 0, 99, s.minimumPercent, "%");
    saving->setMinimumWidth(104);

    auto *skipLarger = new QCheckBox(&d);
    skipLarger->setObjectName("advancedSkipIfLarger");
    skipLarger->setAccessibleName(QStringLiteral("未变小时自动跳过"));
    skipLarger->setChecked(s.skipIfLarger);
    setToggleSwitch(*skipLarger);

    QComboBox *frame = nullptr, *level = nullptr, *phonePolicy = nullptr;
    QWidget *levelRow = nullptr, *cqRow = nullptr, *kbpsRow = nullptr;
    SettingsCard *qualityCard = nullptr;

    auto *qualityHintBanner = new CalloutBanner(QString(), Status::Neutral, &d);
    auto *qualityHint = qualityHintBanner->label();
    qualityHint->setObjectName("advancedQualityHint");
    qualityHintBanner->hide();

    if (noEncoder) {
        auto *warnBanner = new CalloutBanner(
            inPreset ? QStringLiteral("还没有可用的编码器。可以先保存预设，压缩前再查看硬件检测结果。")
                     : QStringLiteral("还没有可用的编码器。可在「编码能力」中查看检测结果。"),
            Status::Warning, &d);
        encoderPage->addWidget(warnBanner);
    }

    if (inPreset) {
        frame = tuneCombo(list(&d, {{"保留原尺寸", 0}, {"最高 2160p", 2160}, {"最高 1440p", 1440},
                                    {"最高 1080p", 1080}, {"最高 720p", 720}, {"最高 480p", 480}}, s.frameBox), 12);
        level = tuneCombo(list(&d, {{"1 / 5 · 体积更小", 1}, {"2 / 5 · 体积优先", 2}, {"3 / 5 · 均衡", 3},
                                    {"4 / 5", 4}, {"5 / 5 · 画质更清晰", 5}}, std::clamp(s.qualityLevel, 1, 5)), 12);
        phonePolicy = tuneCombo(list(&d, {{"超限时询问", int(Phone::Ask)}, {"按手机兼容上限", int(Phone::Limit)},
                                          {"保留所选规格", int(Phone::Preserve)}}, int(s.phone)), 12);
        frame->setObjectName("presetVideoResolution");
        level->setObjectName("presetVideoQualityLevel");
        phonePolicy->setObjectName("presetVideoPhone");

        auto *specCard = new SettingsCard(QStringLiteral("画面与兼容规格"), &d);
        specCard->addRow(QStringLiteral("分辨率"), frame);
        specCard->addRow(QStringLiteral("帧率"), fps);
        specCard->addRow(QStringLiteral("播放目标"), target);
        specCard->addRow(QStringLiteral("超出手机规格时"), phonePolicy);
        videoPage->addWidget(specCard);

        qualityCard = new SettingsCard(QStringLiteral("画质与码率"), &d);
        qualityCard->addRow(QStringLiteral("质量控制"), rate);
        levelRow = qualityCard->addRow(QStringLiteral("质量等级"), level);
        cqRow = qualityCard->addRow(QStringLiteral("质量值"), cq);
        kbpsRow = qualityCard->addRow(QStringLiteral("目标视频码率"), kbps);
        videoPage->addWidget(qualityCard);
        videoPage->addWidget(qualityHintBanner);

        auto *encCard = new SettingsCard(QStringLiteral("编码器与硬件加速"), &d);
        encCard->addRow(QStringLiteral("编码器"), enc);
        encCard->addRow(QStringLiteral("输入解码"), decode);
        encCard->addRow(QStringLiteral("编码速度"), speed);
        encoderPage->addWidget(encCard);

        auto *colorCard = new SettingsCard(QStringLiteral("像素与色彩"), &d);
        colorCard->addRow(QStringLiteral("像素格式 / 位深"), pix);
        colorCard->addRow(QStringLiteral("强制 8-bit 4:2:0 输出"), sdr8, QStringLiteral("HDR 源不做色调映射，建议现代设备 10-bit HEVC 保留 HDR"));
        encoderPage->addWidget(colorCard);
    } else {
        auto *encCard = new SettingsCard(QStringLiteral("编码器与目标"), &d);
        if (includePlayer) encCard->addRow(QStringLiteral("播放目标"), target);
        encCard->addRow(QStringLiteral("编码器"), enc);
        encCard->addRow(QStringLiteral("输入解码"), decode);
        encCard->addRow(QStringLiteral("编码速度"), speed);
        videoPage->addWidget(encCard);

        qualityCard = new SettingsCard(QStringLiteral("画质与码率"), &d);
        qualityCard->addRow(QStringLiteral("质量控制"), rate);
        cqRow = qualityCard->addRow(QStringLiteral("质量值"), cq);
        kbpsRow = qualityCard->addRow(QStringLiteral("目标视频码率"), kbps);
        videoPage->addWidget(qualityCard);
        videoPage->addWidget(qualityHintBanner);

        auto *colorCard = new SettingsCard(QStringLiteral("帧率与色彩"), &d);
        colorCard->addRow(QStringLiteral("帧率"), fps);
        colorCard->addRow(QStringLiteral("像素格式 / 位深"), pix);
        colorCard->addRow(QStringLiteral("强制 8-bit 4:2:0 输出"), sdr8, QStringLiteral("HDR 源不做色调映射，建议现代设备 10-bit HEVC 保留 HDR"));
        videoPage->addWidget(colorCard);
    }

    auto *audioCard = new SettingsCard(QStringLiteral("音频编码与音轨"), &d);
    audioCard->addRow(QStringLiteral("音频编码"), audio);
    audioCard->addRow(QStringLiteral("音轨策略"), tracks);
    audioCard->addRow(QStringLiteral("AAC 音轨码率"), audioRate);
    audioCard->addRow(QStringLiteral("兼容音轨重编码"), stereo, QStringLiteral("重编码 AAC-LC：48 kHz，最多双声道"));
    audioCard->setFooterText(QStringLiteral("手机兼容标准：AAC-LC，44.1/48 kHz，单/双声道。不兼容的音轨会自动转换；选「原样复制」则保持不动。"));
    audioPage->addWidget(audioCard);

    auto *metaCard = new SettingsCard(QStringLiteral("字幕与元数据"), &d);
    metaCard->addRow(QStringLiteral("字幕"), subs);
    metaCard->addRow(QStringLiteral("元数据"), tags);
    metaCard->addRow(QStringLiteral("仅省略字幕轨 #"), omit, QStringLiteral("按源轨道编号以逗号分隔"));
    metadataPage->addWidget(metaCard);

    auto *valCard = new SettingsCard(QStringLiteral("体积保护与校验"), &d);
    valCard->addRow(QStringLiteral("最低节省"), saving);
    valCard->addRow(QStringLiteral("未变小时自动跳过"), skipLarger, QStringLiteral("成品大于或等于原片体积时自动跳过"));
    valCard->setFooterText(QStringLiteral("最低节省为 0% 且关闭「未变小时自动跳过」时，允许保留未变小的成品。"));
    validationPage->addWidget(valCard);

    for (auto *pg : {videoPage, audioPage, metadataPage, validationPage}) pg->addStretch(1);
    if (inPreset) encoderPage->addStretch(1);

    auto valid = std::make_shared<bool>(true);
    const auto refreshRate = [=] {
        const auto encoder = effectiveEncoder();
        const bool nv = encoder.endsWith("_nvenc"), qsv = encoder.endsWith("_qsv"), amf = encoder.endsWith("_amf");
        const bool manual = rate->currentData() == 1;
        rate->setItemText(rate->findData(1), nv ? "手动 CQ（NVENC）" : qsv ? "手动 ICQ（QSV）" : amf ? "手动 CQP（AMF）" : "手动 CRF（CPU）");
        const int minQ = (qsv || amf) ? 1 : 0;
        if (cq->minimum() != minQ) {
            const QSignalBlocker b(cq);
            cq->setMinimum(minQ);
        }
        cq->setEnabled(manual);
        cq->setSpecialValueText(minQ == 0 ? qualityValueText(encoder, 0) : QString());
        cq->setAccessibleName(nv ? "NVENC CQ" : qsv ? "QSV ICQ" : amf ? "AMF CQP" : "CPU CRF");
        kbps->setEnabled(rate->currentData() == 2);
        if (levelRow) {
            levelRow->setVisible(rate->currentData() == 0);
            cqRow->setVisible(manual);
            kbpsRow->setVisible(rate->currentData() == 2);
            qualityCard->cardFrame()->update();
        }
        pix->setEnabled(!sdr8->isChecked());
        omit->setEnabled(subs->currentData().toBool());
        skipLarger->setEnabled(saving->value() == 0);

        auto pending = s;
        pending.videoKbps = 0;
        pending.qualityValue = cq->value();
        const auto targetPlayer = Player(target->currentData().toInt());
        const bool phone = targetPlayer == Player::Compatible;
        if (phonePolicy) phonePolicy->setEnabled(phone);

        QString encErr;
        if (!noEncoder && (!inPreset || !enc->currentData().toString().isEmpty())) {
            encErr = encoderIssue(targetPlayer, encoder, caps);
            if (encErr.isEmpty() && !enc->currentData().toString().isEmpty()) {
                Settings chosen;
                chosen.player = targetPlayer;
                chosen.encoder = encoder;
                chosen.adapter = enc->currentData(adapterRole).toString();
                if (!encoderCapability(resolveSettings(chosen, caps), caps))
                    encErr = "所选显卡未通过本机探测；请重新检测或选择其他后端";
            }
        }
        const auto conflict = manual && phone ? phoneQualityIssue(pending, encoder) : QString();
        const auto tip = !encErr.isEmpty() ? encErr
            : !conflict.isEmpty() ? conflict
            : manual && nv ? QString("CQ 0 是自动；1–51 是质量目标，越小越偏清晰。")
            : manual && encoder == "libx264" ? QString("CRF 越小越偏清晰；CRF 0 是无损。")
            : manual ? QString("质量值越小画质越清晰（推荐 18–28）。") : QString();
        qualityHintBanner->setText(tip);
        qualityHintBanner->setVisible(!tip.isEmpty());
        qualityHintBanner->setStatus((!encErr.isEmpty() || !conflict.isEmpty()) ? Status::Warning : Status::Neutral);
        *valid = omitList().has_value() && encErr.isEmpty() && conflict.isEmpty();
        if (validityChanged) validityChanged(*valid);
    };
    for (auto *cb : {rate, audio, subs, enc}) QObject::connect(cb, &QComboBox::currentIndexChanged, &d, refreshRate);
    if (phonePolicy) QObject::connect(phonePolicy, &QComboBox::currentIndexChanged, &d, refreshRate);
    for (auto *sp : {cq, saving}) QObject::connect(sp, &QSpinBox::valueChanged, &d, refreshRate);
    QObject::connect(omit, &QLineEdit::textChanged, &d, refreshRate);
    QObject::connect(sdr8, &QCheckBox::toggled, &d, refreshRate);
    QObject::connect(stereo, &QCheckBox::toggled, &d, refreshRate);
    QObject::connect(target, &QComboBox::currentIndexChanged, &d, [=] {
        fillSpeed(speed->currentData().toString(), false);
        restrictDecode();
        refreshRate();
    });
    refreshRate();

    return {pages, [=]() -> std::optional<Settings> {
        if (!*valid) return {};
        auto r = s;
        if (frame) {
            r.frameBox = frame->currentData().toInt();
            r.qualityLevel = level->currentData().toInt();
            r.phone = Phone(phonePolicy->currentData().toInt());
        }
        r.player = Player(target->currentData().toInt());
        r.encoder = enc->currentData().toString();
        r.encoderPreset = speed->currentData().toString();
        r.adapter = enc->currentData(adapterRole).toString();
        r.cudaDecode = decode->currentData().toBool();
        r.qualityValue = rate->currentData() == 1 ? cq->value() : -1;
        r.videoKbps = rate->currentData() == 2 ? kbps->value() : 0;
        r.peakFps = fps->currentData().toInt();
        r.depth = pix->currentData().toInt();
        r.audio = Audio(audio->currentData().toInt());
        r.tracks = Tracks(tracks->currentData().toInt());
        r.audioKbps = audioRate->value();
        r.subtitles = subs->currentData().toBool();
        r.metadata = tags->currentData().toBool();
        r.sdr4208 = sdr8->isChecked();
        r.stereoAac = stereo->isChecked();
        r.omitSubtitles = *omitList();
        r.minimumPercent = saving->value();
        r.skipIfLarger = skipLarger->isChecked();
        return inPreset ? Settings::fromJson(r.toJson()) : std::optional(r);
    }};
}
} // namespace

std::optional<Settings> editAdvanced(QWidget *owner, Settings s, const Capabilities &caps, bool includePlayer) {
    const QPointer<QWidget> ownerGuard(owner);
    QPointer<QDialog> dialog(new QDialog(owner));
    dialog->setObjectName("mediaAdvanced");
    dialog->setWindowTitle("高级参数");
    dialog->setMinimumSize(520, 480);
    dialog->resize(610, 580);

    auto *root = new QVBoxLayout(dialog);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *chrome = WindowChrome::attach(dialog, {WindowChrome::Kind::Dialog, true, true, false, false, 0});
    chrome->insertIntoLayout(root);

    auto *ok = makeButton("应用", "advancedApply", Button::Primary, dialog);
    ok->setAutoDefault(true);
    ok->setDefault(true);
    auto *cancel = makeButton("取消", "advancedCancel", Button::Secondary, dialog);

    auto [editor, value] = videoSettingsEditor(dialog, std::move(s), caps, includePlayer, false, [ok](bool e) { ok->setEnabled(e); });

    auto *body = new QVBoxLayout;
    body->setContentsMargins(space::section, space::related, space::section, space::related);
    body->setSpacing(space::related);
    body->addWidget(editor, 1);
    root->addLayout(body, 1);

    root->addWidget(new Hairline(false, dialog));

    auto *footerWrap = new QVBoxLayout;
    footerWrap->setContentsMargins(space::section, space::related, space::section, space::related);
    footerWrap->setSpacing(0);
    footerWrap->addLayout(makeDialogButtonRow(ok, cancel));
    root->addLayout(footerWrap);

    QObject::connect(ok, &QPushButton::clicked, dialog, &QDialog::accept);
    QObject::connect(cancel, &QPushButton::clicked, dialog, &QDialog::reject);

    const auto accepted = dialog->exec() == QDialog::Accepted;
    std::optional<Settings> result;
    if (dialog) {
        if (accepted && (!owner || ownerGuard)) result = value();
        delete dialog.data();
    }
    return result;
}

PresetSection videoPresetSection(const Settings &current, const Capabilities &caps, std::function<void(Settings)> apply,
                                 const QString &applyLabel) {
    QJsonObject built;
    for (int q : {PresetHigh, PresetBalanced, PresetCompact}) {
        Settings st;
        st.player = current.player;
        st.phone = current.phone;
        built[qualityLabel(q)] = withQuickPreset(st, q).toJson();
    }
    return {"视频", "media-presets.json", "例如：旅行视频 · 720p", current.toJson(), built,
        [](const QJsonObject &json) { return Settings::fromJson(json).has_value(); },
        [caps](QWidget *owner, const QJsonObject &json) {
            auto [w, get] = videoSettingsEditor(owner, Settings::fromJson(json).value_or(Settings{}), caps, true, true);
            return PresetEditor{w, [get = std::move(get)]() -> std::optional<QJsonObject> {
                if (const auto s = get()) return s->toJson();
                return {};
            }};
        },
        apply ? std::function<void(const QJsonObject &)>([apply = std::move(apply)](const QJsonObject &json) {
            if (const auto s = Settings::fromJson(json)) apply(*s);
        }) : std::function<void(const QJsonObject &)>{},
        applyLabel};
}

QString choosePath(QWidget *owner, const QString &initial, const QString &project, PathMode mode,
                   const QString &caption, const std::function<QString(const QString &directory)> &suggestName,
                   const QString &filter) {
    const QString fallback = initial.isEmpty() ? project : initial;
    const QString title = caption.isEmpty()
        ? (mode == PathMode::Directory ? "选择保存目录" : mode == PathMode::SaveFile ? "另存成品" : "选择文件") : caption;
    const QFileInfo fi(fallback);
    const QString baseDir = fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath();
    const QString leaf = mode == PathMode::SaveFile ? (suggestName ? suggestName(baseDir) : fi.fileName()) : QString();
    const QString targetPath = leaf.isEmpty() ? fallback : QDir(baseDir).filePath(leaf);
    const QString activeFilter = !filter.isEmpty() ? filter
        : mode == PathMode::SaveFile ? saveFilterForPath(targetPath)
        : mode == PathMode::OpenVideo ? QStringLiteral("视频文件 (*.mp4 *.mov *.mkv *.webm *.m4v *.avi *.mts *.ts *.3gp *.flv *.mpg *.mpeg *.wmv *.rm *.ogv *.mxf);;所有文件 (*.*)")
        : mode == PathMode::OpenFile ? QStringLiteral("所有文件 (*.*)") : QString();
    if (QGuiApplication::platformName() == "offscreen") {
        QDialog dlg(owner);
        dlg.setObjectName("mediaPicker");
        dlg.setWindowTitle(title);
        dlg.setProperty("pickerFilter", activeFilter);
        auto *box = new QVBoxLayout(&dlg);
        auto *edit = new QLineEdit(mode == PathMode::SaveFile && !leaf.isEmpty() ? leaf : fallback, &dlg);
        edit->setObjectName("pickerPath");
        box->addWidget(edit);
        auto *ok = button("确定", "pickerAccept", Button::Primary);
        box->addWidget(ok);
        QObject::connect(ok, &QPushButton::clicked, &dlg, &QDialog::accept);
        if (dlg.exec() != QDialog::Accepted) return {};
        const QString text = edit->text().trimmed();
        if (text.isEmpty()) return {};
        return QDir::cleanPath(QFileInfo(text).isAbsolute() ? text : QDir(baseDir).filePath(text));
    }
    QString chosen;
    if (mode == PathMode::Directory) chosen = QFileDialog::getExistingDirectory(owner, title, fallback);
    else if (mode == PathMode::SaveFile) chosen = QFileDialog::getSaveFileName(owner, title, targetPath, activeFilter);
    else if (mode == PathMode::OpenVideo) chosen = QFileDialog::getOpenFileName(owner, title, fallback, activeFilter);
    else chosen = QFileDialog::getOpenFileName(owner, title, fallback, activeFilter);
    return chosen.isEmpty() ? QString() : QDir::cleanPath(chosen);
}

namespace {
class CompareView : public QLabel {
public:
    explicit CompareView(const QString &name) {
        setObjectName("preview");
        setAccessibleName(name);
        setTextFormat(Qt::PlainText);
        setFrameShape(QFrame::NoFrame);
        setType(*this, Type::Detail);
        setAlignment(Qt::AlignCenter);
        setWordWrap(true);
        setMinimumSize(140, 112);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
        setMargin(space::tight);
        applyTheme();
        connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this] { applyTheme(); });
    }
    void showImage(const QImage &img, const QString &ph = {}, bool orig = false) {
        native = orig;
        pix = QPixmap::fromImage(img);
        empty = ph;
        draw();
    }
    void alignWith(CompareView *other) { peer = other; }
    QSize minimumSizeHint() const override { return {140, 112}; }
    QSize sizeHint() const override { return {320, 200}; }
protected:
    void resizeEvent(QResizeEvent *e) override {
        QLabel::resizeEvent(e);
        draw();
        if (peer) peer->draw();
    }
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
    void draw() {
        if (pix.isNull()) { setText(empty); return; }
        const auto area = (peer ? contentsRect().size().boundedTo(peer->contentsRect().size()) : contentsRect().size())
                          - QSize(2 * margin(), 2 * margin());
        if (area.isEmpty()) return;
        const qreal dpr = devicePixelRatioF();
        const QSize box(qMax(1, int(std::floor(area.width() * dpr))), qMax(1, int(std::floor(area.height() * dpr))));
        const auto crop = pix.size().boundedTo(box);
        auto frame = native ? pix.copy((pix.width() - crop.width()) / 2, (pix.height() - crop.height()) / 2, crop.width(), crop.height())
                            : pix.scaled(box, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        frame.setDevicePixelRatio(dpr);
        setPixmap(frame);
    }
    QString empty;
    QPixmap pix;
    bool native = false;
    QPointer<CompareView> peer;
};

struct PreviewPair { QImage a, b; QString sourceError, outputError; };
struct PreviewCache { int posPct = -1; bool hasFit = false, hasNative = false; PreviewPair fit, native; };
struct TrialDesk {
    Capabilities caps;
    Settings settings;
    QString name, path;
    std::shared_ptr<QTemporaryDir> owned;
    std::function<void(Settings)> apply;
    std::function<void(Info)> inspected;
    QString dataDirectory;
};
} // namespace

class Desk final : public QWidget {
public:
    Desk(Tools setup, QWidget *parent, TrialDesk context)
        : QWidget(parent, Qt::Window), tools(std::move(setup)), engine(tools), trialContext(std::move(context)),
          progressGate(std::make_shared<ProgressGate>()) {
        progressGate->target = this;
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowTitle("试压对比 · PhoneShrink");
        setObjectName("productTrial");
        resize(1080, 720);
        setMinimumSize(850, 650);

        auto *outer = new QVBoxLayout(this);
        outer->setContentsMargins(0, 0, 0, 0);
        outer->setSpacing(0);

        // Integrated 46px Windows secondary titlebar with source identity + A/B compare controls
        auto *chrome = WindowChrome::attach(this, {WindowChrome::Kind::SecondaryWindow, true, false, true, true, 0});
        chrome->insertIntoLayout(outer);

        auto *identity = new QWidget(chrome->contentHost());
        identity->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        auto *idCol = new QVBoxLayout(identity);
        idCol->setContentsMargins(0, 4, 0, 4);
        idCol->setSpacing(1);

        sourceName = new appearance::ElidedLabel({}, Qt::ElideMiddle, identity);
        sourceName->setObjectName("deskSourceName");
        setType(*sourceName, Type::Callout);
        {
            QFont nf = sourceName->font();
            nf.setWeight(QFont::DemiBold);
            sourceName->setFont(nf);
        }
        sourceDetail = new appearance::ElidedLabel(QStringLiteral("读取媒体信息…"), Qt::ElideRight, identity);
        setType(*sourceDetail, Type::Caption);
        setMuted(*sourceDetail, true);
        setTabularNumbers(*sourceDetail);
        idCol->addWidget(sourceName);
        idCol->addWidget(sourceDetail);
        chrome->contentLayout()->addWidget(identity, 1);

        position = list(chrome->contentHost(), {{"25% 处", 25}, {"中间 · 50%", 50}, {"75% 处", 75}}, 50);
        position->setObjectName("trialPosition");
        position->setAccessibleName("对比位置");
        position->setToolTip("选择试压片段中的采样对比位置");
        setFilterControl(*position, false);
        setTabularNumbers(*position);
        chrome->setDragExcluded(position);

        pixelDetail = button("原像素细节", "trialPixelDetail", Button::Secondary);
        pixelDetail->setCheckable(true);
        pixelDetail->setIcon(icon(Glyph::ZoomIn));
        pixelDetail->setIconSize(QSize(14, 14));
        pixelDetail->setToolTip("对照同一时间点的画面中心，像素不缩放。再次点击返回全画面。");
        setFilterControl(*pixelDetail, false);
        chrome->setDragExcluded(pixelDetail);
        connect(pixelDetail, &QPushButton::toggled, this, [this](bool on) {
            pixelDetail->setText(on ? "返回全画面" : "原像素细节");
            setFilterControl(*pixelDetail, on);
            if (!cancellation) previewPair();
        });
        chrome->contentLayout()->addWidget(position, 0, Qt::AlignVCenter);
        chrome->contentLayout()->addWidget(pixelDetail, 0, Qt::AlignVCenter);

        // Main split: left cinema comparison stage + right grouped inspector sidebar
        auto *content = new QHBoxLayout;
        content->setContentsMargins(0, 0, 0, 0);
        content->setSpacing(0);

        auto *compare = new SurfacePanel(SurfacePanel::Role::Content, this);
        auto *leftStage = new QVBoxLayout(compare);
        leftStage->setContentsMargins(space::section, space::related, space::section, space::related);
        leftStage->setSpacing(space::small);

        auto *compareHeader = new QHBoxLayout;
        compareHeader->setContentsMargins(0, 0, 0, 0);
        compareHeader->setSpacing(space::small);
        compareLine = label("等待试压", "callout");
        compareLine->setObjectName("trialSummary");
        compareLine->setWordWrap(true);
        setTabularNumbers(*compareLine);
        compareHeader->addWidget(compareLine, 1);

        savingsBadge = new StatusBadge(QString(), Status::Success, compare);
        savingsBadge->hide();
        compareHeader->addWidget(savingsBadge, 0, Qt::AlignVCenter);
        leftStage->addLayout(compareHeader);

        auto *views = new QHBoxLayout;
        views->setContentsMargins(0, 0, 0, 0);
        views->setSpacing(space::related);
        for (int i = 0; i < 2; ++i) {
            const bool orig = i == 0;
            auto *surface = new QWidget(compare);
            surface->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
            surface->setMinimumWidth(140);
            auto *col = new QVBoxLayout(surface);
            col->setContentsMargins(0, 0, 0, 0);
            col->setSpacing(space::small);

            auto *hd = new QHBoxLayout;
            hd->setContentsMargins(0, 0, 0, 0);
            hd->setSpacing(space::small);
            auto *title = label(orig ? "原片" : "试压结果", "section");
            hd->addWidget(title);

            auto *sizeTag = new StatusBadge(QString(), orig ? Status::Neutral : Status::Active, surface);
            sizeTag->hide();
            hd->addWidget(sizeTag);
            hd->addStretch(1);

            auto *play = button("播放", orig ? "trialPlaySource" : "trialPlayOutput", Button::Secondary);
            play->setIcon(icon(Glyph::Play));
            play->setIconSize(QSize(13, 13));
            setFilterControl(*play, false);
            play->setAccessibleName(orig ? "播放原片片段" : "播放试压结果");
            play->setToolTip("在 FFplay 独立窗口播放 · Esc 关闭");
            hd->addWidget(play);

            auto *frame = new CompareView(title->text());
            frame->showImage({}, orig ? "等待原片画面" : "等待试压结果");
            col->addLayout(hd);
            col->addWidget(frame, 1);
            views->addWidget(surface, 1);

            (orig ? playSource : playTrial) = play;
            (orig ? sourceImage : trialImage) = frame;
            (orig ? sourceSizeBadge : trialSizeBadge) = sizeTag;
            connect(play, &QPushButton::clicked, this, [this, orig] { playClip(orig); });
        }
        sourceImage->alignWith(trialImage);
        trialImage->alignWith(sourceImage);
        leftStage->addLayout(views, 1);

        comparisonDetail = label("试压后，两侧显示同一片段位置的画面。", "muted");
        comparisonDetail->setObjectName("trialSampleNote");
        comparisonDetail->setWordWrap(true);
        setTabularNumbers(*comparisonDetail);
        leftStage->addWidget(comparisonDetail);

        // Right inspector sidebar (328px, soft sidebarBg + SettingsCard cards)
        auto *sidebar = new SurfacePanel(SurfacePanel::Role::Sidebar, this);
        sidebar->setFixedWidth(328);
        auto *sideRoot = new QVBoxLayout(sidebar);
        sideRoot->setContentsMargins(0, 0, 0, 0);
        sideRoot->setSpacing(0);

        auto *inspector = new QWidget;
        inspector->setAutoFillBackground(false);
        auto *options = new QVBoxLayout(inspector);
        options->setContentsMargins(space::related, space::related, space::related, space::related);
        options->setSpacing(space::related);
        options->addWidget(label("压缩设置", "section"));

        auto *targetCard = new SettingsCard(QString(), inspector);
        targetCard->setRowPadding(12, 7);
        playerProfile = list(inspector, {{playerLabel(Player::Modern), int(Player::Modern)},
            {playerLabel(Player::Compatible), int(Player::Compatible)},
            {playerLabel(Player::Local), int(Player::Local)}}, int(trialContext.settings.player));
        playerProfile->setSizeAdjustPolicy(QComboBox::AdjustToContents);
        playerProfile->setMinimumWidth(188);
        playerProfile->setMaximumWidth(202);
        targetCard->addRow(QStringLiteral("播放目标"), playerProfile);
        options->addWidget(targetCard);

        quickPanel = new QuickPanel(inspector, [this](const Settings &s) { change(s); });
        options->addWidget(quickPanel);

        auto *sb = new QHBoxLayout;
        sb->setContentsMargins(0, 0, 0, 0);
        sb->setSpacing(space::small);
        more = button("高级参数…", "deskAdvanced", Button::Secondary);
        more->setIcon(icon(Glyph::Sliders));
        manage = button("管理预设…", "deskPresets", Button::Secondary);
        manage->setIcon(icon(Glyph::Settings));
        sb->addWidget(more, 1);
        sb->addWidget(manage, 1);
        options->addLayout(sb);

        planBanner = new CalloutBanner(QStringLiteral("打开原片后查看编码方案"), Status::Neutral, inspector);
        planBanner->setGlyph(Glyph::Cpu);
        planLabel = planBanner->label();
        setTabularNumbers(*planLabel);
        options->addWidget(planBanner);

        auto *clipCard = new SettingsCard(QStringLiteral("试压片段"), inspector);
        clipCard->setRowPadding(12, 7);
        auto makeSec = [&](const char *id) {
            auto *sp = new QDoubleSpinBox(inspector);
            sp->setObjectName(id);
            sp->setDecimals(2);
            sp->setSingleStep(1);
            sp->setSuffix(" 秒");
            sp->setMinimumWidth(116);
            setField(*sp);
            setTabularNumbers(*sp);
            return sp;
        };
        clipStart = makeSec("trialStart");
        clipLength = makeSec("trialLength");
        clipCard->addRow(QStringLiteral("起点"), clipStart);
        clipCard->addRow(QStringLiteral("时长"), clipLength);
        options->addWidget(clipCard);

        trialButton = button("开始试压", "trialRun", Button::Primary);
        trialButton->setIcon(roleIcon(Glyph::Sparkles, Button::Primary));
        options->addWidget(trialButton);
        options->addStretch(1);

        auto *scroll = new QScrollArea(sidebar);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->viewport()->setAutoFillBackground(false);
        scroll->setWidget(inspector);
        sideRoot->addWidget(scroll, 1);

        content->addWidget(compare, 1);
        content->addWidget(new Hairline(true, this));
        content->addWidget(sidebar);
        outer->addLayout(content, 1);
        outer->addWidget(new Hairline(false, this));

        // Integrated 46px bottom status & commit bar (Windows button order: [Apply] [Cancel?] [Close])
        auto *statusBar = new SurfacePanel(SurfacePanel::Role::StatusBar, this);
        statusBar->setMinimumHeight(46);
        auto *footer = new QHBoxLayout(statusBar);
        footer->setContentsMargins(space::section, space::small, space::section, space::small);
        footer->setSpacing(space::small);

        statusDot = new StatusDot(Status::Neutral, statusBar);
        footer->addWidget(statusDot, 0, Qt::AlignVCenter);

        status = new appearance::ElidedLabel(QString(), Qt::ElideRight, statusBar);
        status->setObjectName("trialStatus");
        setType(*status, Type::Detail);
        setTabularNumbers(*status);
        footer->addWidget(status, 1, Qt::AlignVCenter);

        progress = new QProgressBar(statusBar);
        setInlineProgress(*progress, 120);
        progress->setObjectName("deskProgress");
        progress->hide();
        footer->addWidget(progress, 0, Qt::AlignVCenter);

        diagnostics = button("查看详情…", "deskDiagnostics", Button::Quiet);
        diagnostics->setIcon(icon(Glyph::FileText));
        diagnostics->hide();
        footer->addWidget(diagnostics, 0, Qt::AlignVCenter);

        applyButton = button("将参数用于主界面", "trialApply", Button::Secondary);
        applyButton->setIcon(roleIcon(Glyph::Check, Button::Secondary));
        cancelButton = button("取消当前步骤", "trialCancel", Button::Secondary);
        closeButton = button("关闭", "trialClose", Button::Secondary);
        footer->addWidget(applyButton, 0, Qt::AlignVCenter);
        footer->addWidget(cancelButton, 0, Qt::AlignVCenter);
        footer->addWidget(closeButton, 0, Qt::AlignVCenter);
        outer->addWidget(statusBar);

        connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this] {
            updateStatusColor();
            trialButton->setIcon(roleIcon(Glyph::Sparkles, testedSettings.has_value() ? Button::Secondary : Button::Primary));
            applyButton->setIcon(roleIcon(Glyph::Check, testedSettings.has_value() ? Button::Primary : Button::Secondary));
        });
        connect(diagnostics, &QPushButton::clicked, this, [this] { showDiagnostics(); });
        connect(applyButton, &QPushButton::clicked, this, [this] {
            if (trialContext.apply && testedSettings) trialContext.apply(*testedSettings);
            close();
        });
        connect(closeButton, &QPushButton::clicked, this, [this] { close(); });
        connect(more, &QPushButton::clicked, this, [this] {
            const QPointer<Desk> self(this);
            if (const auto s = editAdvanced(this, settings, caps); s && self) self->change(*s);
        });
        connect(manage, &QPushButton::clicked, this, [this] {
            const QPointer<Desk> self(this);
            managePresetSections(this, tools.workspace, {videoPresetSection(settings, caps, [self](Settings next) {
                if (!self) return;
                self->presets = readPresets(self->tools.workspace);
                self->change(next);
            }, "应用到当前试压")});
            if (self) self->loadPresets();
        });
        connect(playerProfile, &QComboBox::currentIndexChanged, this, [this] {
            if (syncing) return;
            auto s = settings;
            const auto prevFamily = encoderFamily(resolveSettings(s, caps).encoder);
            s.player = Player(playerProfile->currentData().toInt());
            if (!s.encoder.isEmpty() && !encoderIssue(s.player, s.encoder, caps).isEmpty()) {
                s.encoder.clear(); s.adapter.clear(); s.encoderPreset.clear(); s.cudaDecode = false;
            } else if (s.encoder.isEmpty()) {
                const auto nextEnc = recommendedEncoder(s.player, caps);
                if (encoderFamily(nextEnc) != prevFamily) {
                    s.encoderPreset.clear();
                    s.cudaDecode = false;
                }
            }
            change(s);
        });
        connect(clipStart, &QDoubleSpinBox::valueChanged, this, [this] { updateClipLimit(); });
        connect(position, &QComboBox::currentIndexChanged, this, [this] { if (trial.finished()) previewPair(); });
        connect(trialButton, &QPushButton::clicked, this, [this] { startTrial(); });
        connect(cancelButton, &QPushButton::clicked, this, [this] {
            if (cancellation) {
                *cancellation = true;
                message("正在停止当前步骤…", Status::Active);
                cancelButton->setEnabled(false);
            }
        });

        player.setObjectName("trialPlayer");
        player.setParent(this);
        player.setStandardInputFile(QProcess::nullDevice());
        connect(&player, &QProcess::stateChanged, this, [this](QProcess::ProcessState st) {
            if (st == QProcess::Starting) playerError.clear();
        });
        connect(&player, &QProcess::started, this, [this] {
            message("正在播放" + playing + " · 在 FFplay 中按 Esc 关闭", Status::Active);
        });
        connect(&player, &QProcess::finished, this, [this](int code, QProcess::ExitStatus st) {
            drainPlayerError();
            const bool wasStopping = stoppingPlayer;
            stoppingPlayer = false;
            if (!wasStopping && (code != 0 || st != QProcess::NormalExit))
                message("FFplay 未正常退出", Status::Danger,
                        QString("退出码：%1\n%2").arg(code).arg(QString::fromUtf8(playerError).trimmed()));
            else if (!wasStopping && !cancellation && status->text().startsWith("正在播放"))
                message("播放已结束");
        });
        connect(&player, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart) message("无法启动 FFplay", Status::Danger, player.errorString());
        });
        connect(&player, &QProcess::readyReadStandardOutput, this, [this] { player.readAllStandardOutput(); });
        connect(&player, &QProcess::readyReadStandardError, this, [this] { drainPlayerError(); });

        settings = trialContext.settings;
        caps = trialContext.caps;
        loadPresets();
        openLocal(trialContext.path);
        refresh();
    }

    ~Desk() override {
        {
            const QMutexLocker guard(&progressGate->lock);
            progressGate->target = nullptr;
        }
        if (cancellation) *cancellation = true;
        if (detachWorker) detachWorker();
        stopPlayer();
    }

    bool busy() const { return bool(cancellation); }
    void setDataDirectory(QString dir) { if (!busy()) trialContext.dataDirectory = std::move(dir); }

protected:
    void closeEvent(QCloseEvent *e) override {
        if (cancellation) {
            *cancellation = true;
            closeWhenDone = true;
            message("正在停止当前步骤，完成后关闭窗口…", Status::Active);
            cancelButton->setEnabled(false);
            e->ignore();
        } else {
            for (auto *dlg : findChildren<QDialog *>(Qt::FindDirectChildrenOnly)) if (dlg->isVisible()) dlg->reject();
            stopPlayer();
            QWidget::closeEvent(e);
        }
    }

private:
    struct ProgressGate {
        QMutex lock;
        Desk *target = nullptr;
    };

    void updateStatusColor() {
        const auto &t = tokens();
        QPalette pal = status->palette();
        const QColor ink = t.highContrast ? QApplication::palette().color(QPalette::WindowText)
                         : lastStatusRole == Status::Neutral ? t.textSecondary
                                                             : statusColors(lastStatusRole).ink;
        pal.setColor(QPalette::WindowText, ink);
        status->setPalette(pal);
    }

    void openLocal(const QString &path) {
        stopPlayer();
        clearTrial();
        source = {};
        planDirty = true;
        sourceName->setFullText(trialContext.name);
        sourceName->setAccessibleName(trialContext.name);
        sourceName->setToolTip(trialContext.name);
        sourceDetail->setFullText(QStringLiteral("读取媒体信息…"));
        message("正在读取原片…", Status::Active);
        dispatch([e = engine, path, owned = trialContext.owned](Cancel &c) { return e.inspect(path, c); },
                 [this](Info received, bool cancelled) {
            source = std::move(received);
            planDirty = true;
            if (!source.ok()) {
                sourceDetail->setFullText(cancelled ? QStringLiteral("已取消读取") : QStringLiteral("未读取到可用的视频流"));
                message(cancelled ? "已取消读取原片" : "无法打开原片", cancelled ? Status::Neutral : Status::Danger, source.error);
                setCompareEmpty(cancelled ? "读取已取消" : "原片不可用");
                return;
            }
            const auto v = source.video();
            if (trialContext.inspected) trialContext.inspected(source);
            QSize srcDims(v["width"].toInt(), v["height"].toInt());
            if (swappedByRotation(v)) srcDims.transpose();
            sourceDetail->setFullText(QString("%1×%2  ·  %3  ·  %4  ·  %5  ·  %6 条音轨  ·  %7")
                .arg(srcDims.width()).arg(srcDims.height())
                .arg(v["codec_name"].toString().toUpper(), v["pix_fmt"].toString(), time(source.duration))
                .arg(source.tracksOf("audio").size()).arg(bytes(source.bytes)));
            clipStart->setRange(0, qMax(0.0, source.duration - 0.25));
            clipStart->setValue(0);
            updateClipLimit();
            clipLength->setValue(qMin(5.0, source.duration));
            ensurePlan();
            if (source.duration < 0.24) {
                setCompareEmpty("视频过短，不支持试压对比", "时长不足 0.24 秒", "请返回主界面直接压缩");
                message("原片时长不足 0.24 秒，无法截取试压片段（仍可直接加入主界面压缩队列）。", Status::Warning);
            } else {
                message(cachedPlan.valid() ? "原片已就绪" : "当前设置无法试压", cachedPlan.valid() ? Status::Neutral : Status::Warning);
            }
        });
    }

    void ensurePlan() {
        if (planDirty) {
            cachedPlan = source.ok() ? engine.makePlan(source, settings, caps) : Plan{};
            planDirty = false;
        }
    }

    void message(const QString &text, Status role = Status::Neutral, const QString &detail = {}) {
        lastStatusRole = role;
        status->setFullText(text);
        status->setToolTip(Qt::convertFromPlainText(detail.isEmpty() ? text : detail));
        statusDot->setStatus(role);
        statusDot->setPulsing(role == Status::Active);
        updateStatusColor();
        diagnosticText = detail;
        diagnostics->setVisible(!detail.isEmpty());
    }

    void showDiagnostics() {
        QPointer<QDialog> dp(new QDialog(this));
        dp->setObjectName("deskDiagnosticsDialog");
        dp->setWindowTitle("诊断详情");
        dp->setMinimumSize(480, 320);
        dp->resize(610, 400);

        auto *root = new QVBoxLayout(dp);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(0);

        auto *chrome = WindowChrome::attach(dp, {WindowChrome::Kind::Dialog, true, true, false, false, 0});
        chrome->insertIntoLayout(root);

        auto *body = new QVBoxLayout;
        body->setContentsMargins(space::outer, space::related, space::outer, space::related);
        body->setSpacing(space::related);

        auto *banner = new CalloutBanner(status->text(), lastStatusRole, dp);
        body->addWidget(banner);

        auto *card = new SettingsCard(QStringLiteral("诊断输出"), dp);
        card->setRowPadding(12, 10);
        auto *details = new QPlainTextEdit(dp);
        details->setReadOnly(true);
        details->setFrameShape(QFrame::NoFrame);
        details->setFont(monoFont(12));
        details->setPlainText(diagnosticText);
        syncTransparentEditor(*details);
        connect(&ThemeBus::instance(), &ThemeBus::themeChanged, details, [details] { syncTransparentEditor(*details); });
        card->addFullRow(details);
        body->addWidget(card, 1);
        root->addLayout(body, 1);

        root->addWidget(new Hairline(false, dp));

        auto *footerWrap = new QVBoxLayout;
        footerWrap->setContentsMargins(space::outer, space::related, space::outer, space::related);
        footerWrap->setSpacing(0);
        auto *copyBtn = makeButton(QStringLiteral("复制报告"), "deskDiagnosticsCopy", Button::Secondary, dp);
        copyBtn->setIcon(icon(Glyph::Copy));
        auto *done = makeButton(QStringLiteral("关闭"), "deskDiagnosticsClose", Button::Secondary, dp);
        done->setAutoDefault(true);
        done->setDefault(true);
        footerWrap->addLayout(makeDialogButtonRow(nullptr, done, copyBtn));
        root->addLayout(footerWrap);

        connect(copyBtn, &QPushButton::clicked, dp, [copyBtn, text = diagnosticText] {
            if (auto *cb = QGuiApplication::clipboard()) cb->setText(text);
            ToastChip::showNear(copyBtn, QStringLiteral("已复制报告"), Status::Success);
        });
        connect(done, &QPushButton::clicked, dp, &QDialog::accept);

        dp->exec();
        if (dp) delete dp.data();
    }

    template <class Work, class Complete> void dispatch(Work work, Complete done) {
        using T = std::invoke_result_t<Work, Cancel &>;
        if (cancellation) return;
        progress->setRange(0, 0);
        progress->setAccessibleDescription("正在处理");
        cancellation = std::make_shared<Cancel>(false);
        auto token = cancellation;
        auto *watch = new QFutureWatcher<T>(this);
        QPointer<Desk> self(this);
        detachWorker = [watch] {
            watch->setParent(nullptr);
            if (watch->isFinished()) watch->deleteLater();
            else QObject::connect(watch, &QFutureWatcher<T>::finished, watch, &QObject::deleteLater);
        };
        connect(watch, &QFutureWatcher<T>::finished, this, [self, watch, done = std::move(done), token] {
            if (!self) { watch->deleteLater(); return; }
            self->detachWorker = {};
            const auto res = watch->result();
            watch->deleteLater();
            self->cancellation.reset();
            if (self->closeWhenDone) { self->close(); return; }
            done(res, token->load());
            self->refresh();
        });
        watch->setFuture(QtConcurrent::run([work = std::move(work), token]() { return work(*token); }));
        refresh();
    }

    void refresh() {
        const bool busy = bool(cancellation), have = source.ok(), tooShort = have && source.duration < 0.24;
        ensurePlan();
        const auto &p = cachedPlan;
        more->setEnabled(!busy && !caps.isEmpty());
        manage->setEnabled(!busy && tools.ready());
        playerProfile->setEnabled(!busy);
        quickPanel->setEnabled(!busy);
        clipStart->setEnabled(!busy && have && !tooShort);
        clipLength->setEnabled(clipStart->isEnabled());
        trialButton->setEnabled(!busy && p.valid() && clipLength->isEnabled());
        trialButton->setToolTip(tooShort ? QStringLiteral("原片时长不足 0.24 秒，无法截取试压片段") : QString());
        position->setEnabled(!busy && trial.finished());
        playSource->setEnabled(!busy && trial.finished());
        playTrial->setEnabled(playSource->isEnabled());
        pixelDetail->setEnabled(!busy && trial.finished());
        cancelButton->setEnabled(busy && !*cancellation);
        cancelButton->setVisible(busy);
        progress->setVisible(busy);
        applyButton->setEnabled(!busy && testedSettings.has_value());
        const Button trialRole = testedSettings.has_value() ? Button::Secondary : Button::Primary;
        const Button applyRole = testedSettings.has_value() ? Button::Primary : Button::Secondary;
        setButton(*trialButton, trialRole);
        setButton(*applyButton, applyRole);
        trialButton->setIcon(roleIcon(Glyph::Sparkles, trialRole));
        applyButton->setIcon(roleIcon(Glyph::Check, applyRole));

        QString planText = have && p.valid() ? planSummary(source, p) + (p.notes.isEmpty() ? QString() : "\n" + p.notes.join("\n"))
                         : have ? p.error : QString("打开原片后查看编码方案");
        if (tooShort && p.valid()) planText += "\n原片时长不足 0.24 秒，暂不支持试压对比。";
        planBanner->setText(planText);
        planBanner->setStatus((have && (!p.valid() || tooShort)) ? Status::Warning : Status::Neutral);
    }

    void change(const Settings &v) {
        const bool changed = settings.toJson() != v.toJson();
        if (changed) { stopPlayer(); clearTrial(); planDirty = true; }
        settings = v;
        if (changed && source.ok()) {
            ensurePlan();
            if (source.duration < 0.24) {
                setCompareEmpty("视频过短，不支持试压对比", "时长不足 0.24 秒", "请返回主界面直接压缩");
                message("原片时长不足 0.24 秒，无法截取试压片段（仍可直接加入主界面压缩队列）。", Status::Warning);
            } else {
                message(cachedPlan.valid() ? "参数已更新，可重新试压。" : "当前设置无法试压",
                        cachedPlan.valid() ? Status::Neutral : Status::Warning);
            }
        }
        syncPresets();
        refresh();
    }

    void updateClipLimit() {
        clipLength->setRange(0.2, qMax(0.2, qMin(30.0, std::floor((source.duration - clipStart->value()) * 100) / 100)));
    }

    void clearTrial() {
        trial = {};
        trialDisplaySize = {};
        previewCache = {};
        testedSettings.reset();
        trialVideoIndex = -1;
        savingsBadge->hide();
        sourceSizeBadge->hide();
        trialSizeBadge->hide();
        if (pixelDetail->isChecked()) {
            const QSignalBlocker b(pixelDetail);
            pixelDetail->setChecked(false);
            pixelDetail->setText("原像素细节");
            setFilterControl(*pixelDetail, false);
        }
        setCompareEmpty("等待试压");
        comparisonDetail->setText("试压后，两侧显示同一片段位置的画面。");
    }

    void setCompareEmpty(const QString &sum, const QString &a = "等待原片画面", const QString &b = "等待试压结果") {
        compareLine->setText(sum);
        sourceImage->showImage({}, a);
        trialImage->showImage({}, b);
    }

    void syncPresets() {
        syncing = true;
        quickPanel->sync(settings, caps, presets);
        selectValue(playerProfile, int(settings.player));
        syncing = false;
    }

    void loadPresets() { presets = readPresets(tools.workspace); syncPresets(); }

    void applyProgress(const Progress &p) {
        if (!cancellation || *cancellation) return;
        QStringList parts{p.phase};
        if (p.stage == Progress::Stage::Encoding) parts << codecLabel(p.encoder);
        parts << (p.speed > 0 ? QString("%1×").arg(p.speed, 0, 'f', 1) : QString("速度 —"))
              << (p.eta() ? "剩余约 " + time(*p.eta()) : QString("剩余 —"));
        if (p.bytes >= 0) parts << bytes(p.bytes);
        if (p.total > 0) {
            parts.insert(1, QString::number(int(100 * qBound(0.0, p.elapsed / p.total, 1.0))) + "%");
            updateProgress(*progress, p.elapsed, p.total);
        } else {
            progress->setRange(0, 0);
            progress->setAccessibleDescription("正在处理");
        }
        message(parts.join(" · "), Status::Active);
    }

    void startTrial() {
        ensurePlan();
        if (!cachedPlan.valid()) return;
        const auto plan = cachedPlan;
        const auto userSettings = settings;
        stopPlayer();
        const Clip clip{clipStart->value(), clipLength->value()};
        clearTrial();
        setCompareEmpty("正在试压…", "等待提取同位置画面", "正在编码片段…");
        message("正在准备试压片段…", Status::Active);
        auto gate = progressGate;
        auto owned = trialContext.owned;
        const QString encodeDir = runtime::resolveWritableScratchDir(trialContext.dataDirectory, tools.workspace);
        dispatch([e = engine, src = source, plan, clip, gate, owned, encodeDir](Cancel &c) {
            return e.encode(src, plan, clip, c, [gate](const Progress &p) {
                {
                    const QMutexLocker guard(&gate->lock);
                    if (!gate->target) return;
                }
                if (auto *app = QCoreApplication::instance()) {
                    QMetaObject::invokeMethod(app, [gate, p] {
                        Desk *target = nullptr;
                        {
                            const QMutexLocker guard(&gate->lock);
                            target = gate->target;
                        }
                        if (target) target->applyProgress(p);
                    }, Qt::QueuedConnection);
                }
            }, {}, encodeDir);
        }, [this, plan, userSettings](Result r, bool cancelled) {
            if (!r.finished() || cancelled) {
                setCompareEmpty("没有试压结果", "无对比画面", "无对比画面");
                comparisonDetail->setText(cancelled ? "可调整片段后重新试压。" : "检查诊断详情，调整设置后再试。");
                message(cancelled ? "试压已取消" : "试压未完成", cancelled ? Status::Neutral : Status::Danger, r.error);
                return;
            }
            trial = std::move(r);
            trialCodec = plan.codec;
            trialVideoIndex = plan.videoIndex;
            trialDisplaySize = displayDimensions(plan.dimensions, plan.sar, swappedByRotation(source.video()));
            testedSettings = userSettings;

            QStringList stats;
            const auto a = trial.trialSourceVideoBytes, b = trial.trialOutputVideoBytes;
            if (a && b && *a > 0) {
                const double pct = 100.0 * (1.0 - double(*b) / double(*a));
                stats << QString("仅视频轨 · %1 → %2 · 节省 %3%").arg(bytes(*a), bytes(*b)).arg(pct, 0, 'f', 1);
                sourceSizeBadge->setStatus(Status::Neutral, bytes(*a));
                sourceSizeBadge->show();
                trialSizeBadge->setStatus(*b < *a ? Status::Success : Status::Warning, bytes(*b));
                trialSizeBadge->show();
                savingsBadge->setStatus(*b < *a ? Status::Success : Status::Warning,
                                        *b < *a ? QString("节省 %1%").arg(pct, 0, 'f', 1)
                                                : QString("+%1%").arg(-pct, 0, 'f', 1));
                savingsBadge->show();
            } else {
                if (a) {
                    stats << ("原片视频轨 " + bytes(*a));
                    sourceSizeBadge->setStatus(Status::Neutral, bytes(*a));
                    sourceSizeBadge->show();
                }
                const qint64 outSz = b ? *b : QFileInfo(trial.path).size();
                stats << (b ? "成品视频轨 " + bytes(*b) : "成品片段文件 " + bytes(outSz));
                trialSizeBadge->setStatus(Status::Active, bytes(outSz));
                trialSizeBadge->show();
            }
            if (trial.encoderSpeed > 0) stats << QString("编码速度 %1×").arg(trial.encoderSpeed, 0, 'f', 1);
            compareLine->setText(stats.join("  ·  "));
            compareLine->setToolTip(a && b ? QString("当前试压片段视频体积：%1 → %2 字节").arg(*a).arg(*b) : QString{});
            previewPair();
        });
    }

    void showPreviewResult(const PreviewPair &p, const Clip &clip, double offset, bool native) {
        sourceImage->showImage(p.a, "没有原片画面", native);
        trialImage->showImage(p.b, "没有结果画面", native);
        const auto tr = source.video()["color_transfer"].toString();
        const bool hdr = tr == "smpte2084" || tr == "arib-std-b67";
        comparisonDetail->setText(QString("原片 %1 秒 · 片段 +%2 秒\n%3").arg(clip.start + offset, 0, 'f', 2).arg(offset, 0, 'f', 2)
            .arg(hdr ? "HDR 预览画面仅供构图参考，实际亮度与色彩请用支持 HDR 的屏幕查看。"
                     : "试压仅反映当前片段效果（试听暂用 AAC、不含字幕），整片体积以正式压缩为准。"));
        QStringList missing;
        if (p.a.isNull()) missing << "原片：" + (p.sourceError.isEmpty() ? QString("未解码出对比帧") : p.sourceError);
        if (p.b.isNull()) missing << "试压结果：" + (p.outputError.isEmpty() ? QString("未解码出对比帧") : p.outputError);
        if (missing.isEmpty()) message("试压就绪", Status::Success);
        else message("部分或全部对比图不可用；片段仍可播放。", Status::Warning, missing.join("\n\n"));
    }

    void previewPair() {
        if (!trial.finished() || !trial.clip) return;
        const auto clip = *trial.clip;
        const int pct = position->currentData().toInt();
        const auto offset = clip.length * pct / 100.0;
        const bool native = pixelDetail->isChecked();
        if (previewCache.posPct != pct) previewCache = {pct, false, false, {}, {}};
        if (native && previewCache.hasNative) { showPreviewResult(previewCache.native, clip, offset, true); return; }
        if (!native && previewCache.hasFit) { showPreviewResult(previewCache.fit, clip, offset, false); return; }
        sourceImage->showImage({}, "正在提取原片画面…");
        trialImage->showImage({}, "正在提取结果画面…");
        comparisonDetail->setText(QString("原片 %1 秒 · 片段 +%2 秒").arg(clip.start + offset, 0, 'f', 2).arg(offset, 0, 'f', 2));
        message("正在读取同位置画面…", Status::Active);
        const auto srcDisp = displayDimensions(source.video()), dstDisp = trialDisplaySize;
        const int srcVideoIndex = trialVideoIndex >= 0 ? trialVideoIndex : source.video()["index"].toInt(-1);
        dispatch([e = engine, src = source, dst = trial, to = trialCodec, clip, offset, native, srcDisp, dstDisp,
                  srcVideoIndex, owned = trialContext.owned](Cancel &c) {
            PreviewPair p;
            p.a = QImage::fromData(e.still(src.path, src.video()["codec_name"].toString(), clip.start + offset, c, p.sourceError, native, {}, srcVideoIndex));
            if (!c) {
                QSize dstCrop;
                const bool matchFov = native && !p.a.isNull() && srcDisp.width() > 0 && srcDisp.height() > 0 &&
                    dstDisp.width() > 0 && dstDisp.height() > 0 &&
                    (std::abs(dstDisp.width() - srcDisp.width()) > 1.0 || std::abs(dstDisp.height() - srcDisp.height()) > 1.0);
                if (matchFov) dstCrop = {qMax(1, int(std::lround(p.a.width() * dstDisp.width() / srcDisp.width()))),
                                         qMax(1, int(std::lround(p.a.height() * dstDisp.height() / srcDisp.height())))};
                p.b = QImage::fromData(e.still(dst.path, to, offset, c, p.outputError, native, dstCrop));
                if (matchFov && !p.b.isNull() && p.b.size() != p.a.size())
                    p.b = p.b.scaled(p.a.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            }
            return p;
        }, [this, clip, offset, native, pct](PreviewPair p, bool cancelled) {
            if (cancelled) {
                sourceImage->showImage({}, "未读取画面");
                trialImage->showImage({}, "未读取画面");
                message("已取消读取对比图；片段仍可播放。");
                return;
            }
            if (previewCache.posPct == pct && !p.a.isNull() && !p.b.isNull()) {
                if (native) { previewCache.native = p; previewCache.hasNative = true; }
                else { previewCache.fit = p; previewCache.hasFit = true; }
            }
            showPreviewResult(p, clip, offset, native);
        });
    }

    void drainPlayerError() {
        constexpr qsizetype lim = 32 * 1024;
        const auto chunk = player.readAllStandardError();
        if (chunk.size() >= lim) playerError = chunk.last(lim);
        else {
            playerError.remove(0, qMax(qsizetype(0), playerError.size() + chunk.size() - lim));
            playerError += chunk;
        }
    }

    void stopPlayer() {
        if (player.state() != QProcess::NotRunning) {
            stoppingPlayer = true;
            player.kill();
            player.waitForFinished(800);
            if (player.state() == QProcess::NotRunning) stoppingPlayer = false;
        }
    }

    void playClip(bool orig) {
        if (!trial.clip || !QFileInfo(tools.ffplay).isFile()) {
            message("无法播放：找不到随包 FFplay", Status::Danger, tools.ffplay);
            return;
        }
        stopPlayer();
        if (player.state() != QProcess::NotRunning) return;
        const auto clip = *trial.clip;
        playing = orig ? "原片片段" : "试压结果";
        message("正在打开 FFplay…", Status::Active);
        const auto *scr = screen() ? screen() : QGuiApplication::primaryScreen();
        const auto win = playWindowSize(source.video(), scr ? scr->availableGeometry().size() : QSize{});
        QStringList args{"-hide_banner", "-v", "error", "-autoexit", "-x", QString::number(win.width()), "-y", QString::number(win.height()),
                         "-sn", "-window_title", playing + " · Esc 关闭", "-ss", number(orig ? clip.start : 0), "-t", number(clip.length)};
        player.setProcessEnvironment(tools.environment());
        player.setWorkingDirectory(tools.workspace);
        player.setCreateProcessArgumentsModifier([](auto *a) { a->flags |= CREATE_NO_WINDOW; });
        player.start(tools.ffplay, args + localInput() + QStringList{"-i", orig ? source.path : trial.path});
    }

    Tools tools;
    Engine engine;
    TrialDesk trialContext;
    std::shared_ptr<ProgressGate> progressGate;
    std::optional<Settings> testedSettings;
    std::function<void()> detachWorker;
    Settings settings;
    QJsonObject presets;
    Capabilities caps;
    Info source;
    Plan cachedPlan;
    bool planDirty = true;
    Result trial;
    PreviewCache previewCache;
    QSizeF trialDisplaySize;
    QString trialCodec, playing, diagnosticText;
    int trialVideoIndex = -1;
    Status lastStatusRole = Status::Neutral;
    QProcess player;
    QByteArray playerError;
    std::shared_ptr<Cancel> cancellation;
    bool syncing = false, stoppingPlayer = false, closeWhenDone = false;

    appearance::ElidedLabel *sourceName = nullptr;
    appearance::ElidedLabel *sourceDetail = nullptr;
    appearance::ElidedLabel *status = nullptr;
    QuickPanel *quickPanel = nullptr;
    CalloutBanner *planBanner = nullptr;
    StatusDot *statusDot = nullptr;
    StatusBadge *savingsBadge = nullptr;
    StatusBadge *sourceSizeBadge = nullptr;
    StatusBadge *trialSizeBadge = nullptr;
    QLabel *planLabel = nullptr;
    QLabel *compareLine = nullptr;
    QLabel *comparisonDetail = nullptr;
    QPushButton *more = nullptr, *manage = nullptr, *trialButton = nullptr, *cancelButton = nullptr;
    QPushButton *applyButton = nullptr, *closeButton = nullptr, *playSource = nullptr, *playTrial = nullptr;
    QPushButton *pixelDetail = nullptr, *diagnostics = nullptr;
    QComboBox *playerProfile = nullptr, *position = nullptr;
    QDoubleSpinBox *clipStart = nullptr, *clipLength = nullptr;
    QProgressBar *progress = nullptr;
    CompareView *sourceImage = nullptr, *trialImage = nullptr;
};

QJsonObject readPresets(const QString &workspace) {
    return readPresetFile(workspace, "media-presets.json", [](const QJsonObject &j) { return Settings::fromJson(j).has_value(); });
}

QWidget *createTrialDesk(QWidget *parent, const Tools &tools, const Capabilities &caps, const Settings &settings,
                         const QString &name, const QString &path, std::shared_ptr<QTemporaryDir> owned,
                         std::function<void(Settings)> apply, bool, std::function<void(Info)> inspected,
                         QString dataDirectory) {
    return new Desk(tools, parent, TrialDesk{caps, settings, name, path, std::move(owned), std::move(apply), std::move(inspected), std::move(dataDirectory)});
}

bool trialDeskBusy(const QWidget *window) {
    const auto *d = dynamic_cast<const Desk *>(window);
    return d && d->busy();
}

void setTrialDeskDataDirectory(QWidget *window, QString dataDirectory) {
    if (auto *d = dynamic_cast<Desk *>(window)) d->setDataDirectory(std::move(dataDirectory));
}
} // namespace phoneshrink::media
