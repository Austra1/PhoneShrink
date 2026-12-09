#include "ui/browser.h"
#include "catalog/thumbnail.h"
#include "runtime/local_path.h"
#include "ui/appearance/art.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include "ui/dialogs.h"
#include "ui/gallery_thumbnails.h"
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLineEdit>
#include <QListView>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QShortcut>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSplitter>
#include <QStackedLayout>
#include <QTextDocument>
#include <QTimer>
#include <QVariantAnimation>
#include <QtConcurrentRun>
#include <algorithm>
#include <cmath>
#include <utility>

using namespace Qt::StringLiterals;
namespace phoneshrink {
namespace {
using appearance::Button;
using appearance::Glyph;
using appearance::Illustration;
using appearance::Status;
using appearance::Type;
namespace space = appearance::space;
namespace metric = appearance::metric;

constexpr quint64 kLargePreviewConfirmBytes = 256ULL << 20;

// Clean token-painted surface container (zero hardcoded stylesheet, instant Light/Dark/High-Contrast switching).
class SurfaceWidget final : public QWidget {
public:
    enum class Role { Content, Sidebar, ChromeBar };
    explicit SurfaceWidget(Role role, QWidget *parent = nullptr) : QWidget(parent), role_(role) {
        setAttribute(Qt::WA_StyledBackground, false);
    }
protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = appearance::tokens();
        QPainter p(this);
        if (appearance::usesSystemPalette()) {
            p.fillRect(rect(), palette().color(role_ == Role::Content ? QPalette::Base : QPalette::Window));
            if (role_ == Role::ChromeBar) {
                p.setPen(QPen(palette().color(QPalette::Mid), 1.0));
                p.drawLine(0, 0, width(), 0);
            }
            return;
        }
        const QColor bg = role_ == Role::Content ? t.contentBg
                        : role_ == Role::Sidebar ? t.sidebarBg
                                                 : t.chromeBg;
        p.fillRect(rect(), bg);
        if (role_ == Role::ChromeBar) {
            const qreal dpr = devicePixelRatioF() > 0 ? devicePixelRatioF() : 1.0;
            const qreal y = (std::floor(0.5 * dpr) + 0.5) / dpr;
            p.setPen(QPen(t.hairline, 1.0));
            p.drawLine(QPointF(0.0, y), QPointF(width(), y));
        }
    }
private:
    Role role_;
};

// QComboBox whose preferred sizeHint() fits item contents (up to maximumWidth), while
// minimumSizeHint() honors minimumWidth() so narrow toolbars shrink & elide cleanly without overlap.
class ToolbarComboBox final : public QComboBox {
public:
    using QComboBox::QComboBox;
    QSize minimumSizeHint() const override {
        const QSize base = QComboBox::minimumSizeHint();
        return QSize(minimumWidth() > 0 ? qMin(base.width(), minimumWidth()) : base.width(), base.height());
    }
};

// Centered top-bar device connection capsule pill (Doc 03 §1).
class DeviceCapsuleWidget final : public QWidget {
public:
    explicit DeviceCapsuleWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setAttribute(Qt::WA_StyledBackground, false);
        setProperty("psNoDrag", true);
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    }
protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = appearance::tokens();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        const qreal rad = qMin<qreal>(r.height() * 0.5, 10.0);
        if (appearance::usesSystemPalette()) {
            p.setPen(QPen(palette().color(QPalette::Mid), 1.0));
            p.setBrush(palette().color(QPalette::Window));
        } else {
            p.setPen(QPen(t.cardHairline, 1.0));
            p.setBrush(t.dark ? t.wellBg : t.cardBg);
        }
        p.drawRoundedRect(r, rad, rad);
    }
};

// Subtle 1px vertical hairline inside capsule/bars.
class VerticalHairline final : public QWidget {
public:
    explicit VerticalHairline(int height = 16, QWidget *parent = nullptr) : QWidget(parent) {
        setFixedSize(1, height);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), appearance::usesSystemPalette() ? palette().color(QPalette::Mid) : appearance::tokens().hairline);
    }
};

// StatusBadge rendered as a true QLabel subclass (preserves findChild<QLabel*>("badge") & toolTip/text contracts).
class StatusBadgeLabel final : public QLabel {
public:
    explicit StatusBadgeLabel(QWidget *parent = nullptr) : QLabel(parent) {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
        setFont(appearance::font(Type::Caption, this->font()));
        appearance::setTabularNumbers(*this);
        connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, [this] { update(); });
    }

    void setBadgeState(Status role, const QString &labelText, bool pulsing = false) {
        status_ = role;
        pulsing_ = pulsing;
        setText(labelText);
        setVisible(!labelText.isEmpty());
        updatePulse();
        updateGeometry();
        update();
    }

    QSize sizeHint() const override {
        if (text().isEmpty()) return QSize(0, 22);
        const QFontMetrics fm(font());
        return QSize(qMax(28, 9 + 6 + 6 + fm.horizontalAdvance(text()) + 9), 22);
    }
    QSize minimumSizeHint() const override { return sizeHint(); }

protected:
    void showEvent(QShowEvent *e) override { QLabel::showEvent(e); updatePulse(); }
    void hideEvent(QHideEvent *e) override { QLabel::hideEvent(e); updatePulse(); }

    void paintEvent(QPaintEvent *) override {
        if (text().isEmpty()) return;
        const auto &t = appearance::tokens();
        const auto st = appearance::statusColors(status_);
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        const qreal rad = r.height() * 0.5;

        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        if (t.highContrast) {
            p.setPen(QPen(palette().color(QPalette::WindowText), 1.0));
            p.setBrush(palette().color(QPalette::Window));
        } else {
            QColor border = st.ink;
            border.setAlpha(t.dark ? 64 : 40);
            p.setPen(QPen(border, 1.0));
            p.setBrush(st.surface);
        }
        p.drawRoundedRect(r, rad, rad);

        const QPointF dotC(r.left() + 10.5, r.center().y());
        if (pulsing_ && !appearance::isReducedMotion() && !t.highContrast) {
            QColor halo = st.ink;
            halo.setAlphaF((1.0 - phase_) * 0.35);
            p.setPen(Qt::NoPen);
            p.setBrush(halo);
            p.drawEllipse(dotC, 3.0 + 2.5 * phase_, 3.0 + 2.5 * phase_);
        }
        p.setPen(Qt::NoPen);
        p.setBrush(st.ink);
        p.drawEllipse(dotC, 3.0, 3.0);

        p.setFont(font());
        p.setPen(st.ink);
        p.drawText(QRectF(dotC.x() + 7.5, r.top(), r.right() - dotC.x() - 14.0, r.height()),
                   Qt::AlignVCenter | Qt::AlignLeft | Qt::TextSingleLine, text());
    }

private:
    void updatePulse() {
        const bool want = pulsing_ && isVisible() && !appearance::isReducedMotion();
        if (!want) {
            if (anim_) anim_->stop();
            phase_ = 0.0;
            return;
        }
        if (!anim_) {
            anim_ = new QVariantAnimation(this);
            anim_->setStartValue(0.0);
            anim_->setEndValue(1.0);
            anim_->setDuration(1400);
            anim_->setLoopCount(-1);
            connect(anim_, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
                phase_ = v.toReal();
                update();
            });
        }
        if (anim_->state() != QAbstractAnimation::Running) anim_->start();
    }

    Status status_ = Status::Neutral;
    bool pulsing_ = false;
    qreal phase_ = 0.0;
    QVariantAnimation *anim_ = nullptr;
};

// Side-by-side ADB / MTP selectable card button (preserves QPushButton base class & exact objectName).
class ModeChoiceCard final : public QPushButton {
public:
    ModeChoiceCard(const QString &accessibleText, const QString &title, const QString &badgeText,
                   const QString &subtitle, Glyph glyph, bool recommended, QWidget *parent = nullptr)
        : QPushButton(accessibleText, parent), title_(title), badgeText_(badgeText), subtitle_(subtitle),
          glyph_(glyph), recommended_(recommended) {
        setAutoDefault(false);
        setAttribute(Qt::WA_Hover, true);
        setCursor(Qt::PointingHandCursor);
        setFixedSize(238, 122);
        connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, [this] { update(); });
    }

protected:
    bool event(QEvent *e) override {
        if (e->type() == QEvent::HoverEnter) { hovered_ = true; update(); }
        else if (e->type() == QEvent::HoverLeave) { hovered_ = false; update(); }
        return QPushButton::event(e);
    }

    void paintEvent(QPaintEvent *) override {
        const auto &t = appearance::tokens();
        const bool hc = appearance::usesSystemPalette();
        const bool down = isDown();
        const bool focused = hasFocus();

        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF r = QRectF(rect()).adjusted(1.5, 1.5, -1.5, -1.5);

        if (!hc && !t.dark && !down) {
            p.setPen(Qt::NoPen);
            p.setBrush(t.bottomShadow);
            p.drawRoundedRect(r.translated(0, 1.2), metric::cardRadius, metric::cardRadius);
        }

        QColor bg = hc ? palette().color(QPalette::Button)
                  : down ? t.pressedBg
                  : hovered_ ? (recommended_ ? t.selectionBg : t.hoverBg)
                             : t.cardBg;
        QColor border = hc ? palette().color(QPalette::WindowText)
                      : focused ? t.focusRing
                      : hovered_ ? t.accent
                      : recommended_ ? QColor(t.accent.red(), t.accent.green(), t.accent.blue(), t.dark ? 120 : 96)
                                     : t.cardHairline;
        p.setPen(QPen(border, (focused || hovered_) ? 1.5 : 1.0));
        p.setBrush(bg);
        p.drawRoundedRect(r, metric::cardRadius, metric::cardRadius);

        if (!hc && t.dark && !down) {
            QPainterPath clip;
            clip.addRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), metric::cardRadius, metric::cardRadius);
            p.setClipPath(clip);
            p.setPen(QPen(t.topHighlight, 1.0));
            p.drawLine(QPointF(r.left() + 6, r.top() + 1.0), QPointF(r.right() - 6, r.top() + 1.0));
            p.setClipping(false);
        }

        // Top row: icon badge + title + optional recommended pill
        const QRectF iconBox(r.left() + 14.0, r.top() + 14.0, 34.0, 34.0);
        p.setPen(Qt::NoPen);
        p.setBrush(hc ? palette().color(QPalette::Window) : (recommended_ ? t.activeSurface : t.wellBg));
        p.drawRoundedRect(iconBox, 8.0, 8.0);
        const QColor glyphColor = hc ? palette().color(QPalette::WindowText)
                                : recommended_ ? t.activeInk
                                               : t.textPrimary;
        appearance::paintGlyph(p, iconBox.adjusted(8.0, 8.0, -8.0, -8.0), glyph_, glyphColor);

        QFont tf = appearance::font(Type::Section, font());
        p.setFont(tf);
        p.setPen(hc ? palette().color(QPalette::ButtonText) : t.textPrimary);
        const qreal textLeft = iconBox.right() + 10.0;
        p.drawText(QRectF(textLeft, r.top() + 14.0, r.right() - textLeft - 12.0, 20.0),
                   Qt::AlignVCenter | Qt::AlignLeft | Qt::TextSingleLine, title_);

        if (!badgeText_.isEmpty()) {
            QFont bf = appearance::font(Type::Caption, font());
            const int bw = QFontMetrics(bf).horizontalAdvance(badgeText_) + 14;
            const QRectF br(textLeft, r.top() + 36.0, bw, 18.0);
            p.setPen(Qt::NoPen);
            p.setBrush(hc ? palette().color(QPalette::Highlight) : t.activeSurface);
            p.drawRoundedRect(br, 9.0, 9.0);
            p.setFont(bf);
            p.setPen(hc ? palette().color(QPalette::HighlightedText) : t.activeInk);
            p.drawText(br, Qt::AlignCenter, badgeText_);
        }

        // Bottom 2-line capability subtitle
        p.setFont(appearance::font(Type::Detail, font()));
        p.setPen(hc ? palette().color(QPalette::ButtonText) : t.textSecondary);
        p.drawText(QRectF(r.left() + 14.0, iconBox.bottom() + 12.0, r.width() - 28.0, r.bottom() - iconBox.bottom() - 22.0),
                   Qt::AlignTop | Qt::AlignLeft | Qt::TextWordWrap, subtitle_);

        if (focused && !hc) {
            p.setPen(QPen(t.focusHalo, 3.0));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(QRectF(rect()).adjusted(1.5, 1.5, -1.5, -1.5), metric::cardRadius, metric::cardRadius);
        }
    }

private:
    QString title_, badgeText_, subtitle_;
    Glyph glyph_;
    bool recommended_ = false;
    bool hovered_ = false;
};

// Compact 3-step USB debugging authorization guide strip (Doc 03 §2).
class AuthStepsWidget final : public QWidget {
public:
    explicit AuthStepsWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
        setFixedHeight(34);
        connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, [this] { update(); });
    }
    QSize sizeHint() const override { return QSize(416, 34); }
protected:
    void paintEvent(QPaintEvent *) override {
        static const QStringList steps = {u"① 解锁手机"_s, u"② 勾选一律允许"_s, u"③ 点击允许调试"_s};
        const auto &t = appearance::tokens();
        const bool hc = appearance::usesSystemPalette();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        QFont f = appearance::font(Type::Detail, font());
        p.setFont(f);
        const QFontMetrics fm(f);
        const qreal arrowW = 18.0;
        QVector<qreal> widths;
        qreal totalW = 0.0;
        for (int i = 0; i < steps.size(); ++i) {
            const qreal w = fm.horizontalAdvance(steps[i]) + 20.0;
            widths.push_back(w);
            totalW += w + (i > 0 ? arrowW : 0.0);
        }
        qreal x = qMax<qreal>(0.0, (width() - totalW) * 0.5);
        for (int i = 0; i < steps.size(); ++i) {
            if (i > 0) {
                appearance::paintGlyph(p, QRectF(x + 3.0, height() * 0.5 - 6.0, 12.0, 12.0), Glyph::ChevronRight, t.textTertiary);
                x += arrowW;
            }
            const QRectF pill(x, 3.0, widths[i], height() - 6.0);
            p.setPen(QPen(hc ? palette().color(QPalette::Mid) : t.cardHairline, 1.0));
            p.setBrush(hc ? palette().color(QPalette::Window) : t.cardBg);
            p.drawRoundedRect(pill, pill.height() * 0.5, pill.height() * 0.5);
            p.setPen(hc ? palette().color(QPalette::WindowText) : t.textPrimary);
            p.drawText(pill, Qt::AlignCenter, steps[i]);
            x += widths[i];
        }
    }
};

// Cinema dark preview stage preserving QLabel::text() & QLabel::pixmap() contracts.
class PreviewFrame final : public QLabel {
public:
    PreviewFrame() {
        setTextFormat(Qt::PlainText);
        setAlignment(Qt::AlignCenter);
        connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, [this] { syncPalette(); update(); });
        syncPalette();
    }
    void reset(const QString &ph, bool still = false) {
        frame = {};
        videoPlaceholder = !still;
        setContentsMargins(0, 44, 0, 0);
        setText(ph);
        update();
    }
    void setFrame(const QImage &v) {
        frame = v;
        setContentsMargins(0, 0, 0, 0);
        fit();
        update();
    }
protected:
    void resizeEvent(QResizeEvent *e) override { QLabel::resizeEvent(e); fit(); }
    void paintEvent(QPaintEvent *e) override {
        const auto &t = appearance::tokens();
        const bool hc = appearance::usesSystemPalette();
        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        const qreal rad = metric::cardRadius;
        {
            QPainter p(this);
            p.setRenderHint(QPainter::Antialiasing, true);
            p.setPen(Qt::NoPen);
            p.setBrush(t.mediaStageBg);
            p.drawRoundedRect(r, rad, rad);
        }
        if (frame.isNull()) {
            QPainter p(this);
            p.setRenderHint(QPainter::Antialiasing, true);
            const QPointF c(width() * 0.5, height() * 0.5 - 15.0);
            if (!hc) {
                p.setPen(QPen(QColor(255, 255, 255, 32), 1.0));
                p.setBrush(QColor(255, 255, 255, 20));
                p.drawEllipse(c, 19.0, 19.0);
            }
            appearance::paintGlyph(p, QRectF(c.x() - 10.0, c.y() - 10.0, 20.0, 20.0),
                                   videoPlaceholder ? Glyph::Play : Glyph::Image, t.mediaText);
            p.end();
            QLabel::paintEvent(e);
        } else {
            QPainter p(this);
            p.setRenderHint(QPainter::Antialiasing, true);
            p.setRenderHint(QPainter::SmoothPixmapTransform, true);
            QPainterPath clip;
            clip.addRoundedRect(r.adjusted(1.0, 1.0, -1.0, -1.0), rad - 1.0, rad - 1.0);
            p.setClipPath(clip);
            const QPixmap pm = pixmap();
            if (!pm.isNull()) {
                const QSize logical = pm.deviceIndependentSize().toSize();
                const QRect target((width() - logical.width()) / 2, (height() - logical.height()) / 2, logical.width(), logical.height());
                p.drawPixmap(target, pm);
            }
        }
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(QPen(hc ? t.hairline : QColor(255, 255, 255, 22), 1.0));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(r, rad, rad);
    }
private:
    void syncPalette() {
        QPalette pal = palette();
        pal.setColor(QPalette::WindowText, appearance::tokens().mediaText);
        setPalette(pal);
    }
    void fit() {
        if (frame.isNull()) return;
        const auto dpr = devicePixelRatioF() > 0 ? devicePixelRatioF() : 1.0;
        const QSize box = (size() - QSize(8, 8)).expandedTo(QSize(16, 16));
        auto scaled = QPixmap::fromImage(frame.scaled(box * dpr, Qt::KeepAspectRatio, Qt::SmoothTransformation));
        scaled.setDevicePixelRatio(dpr);
        setPixmap(scaled);
    }
    QImage frame;
    bool videoPlaceholder = true;
};

// Finder "Get Info"-style key-value metadata grid rendered inside a QLabel (preserves QLabel::text() assertions!).
class MetadataTableLabel final : public QLabel {
public:
    explicit MetadataTableLabel(QWidget *parent = nullptr) : QLabel(parent) {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        setFont(appearance::font(Type::Detail, this->font()));
        appearance::setTabularNumbers(*this);
        connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, [this] { update(); });
    }

    void setEntries(QVector<QPair<QString, QString>> items, const QString &plainSummary) {
        rows_ = std::move(items);
        setText(plainSummary);
        updateGeometry();
        update();
    }

    void clearEntries() {
        rows_.clear();
        clear();
        updateGeometry();
        update();
    }

    QSize sizeHint() const override {
        const int rowH = qMax(22, fontMetrics().height() + 6);
        return QSize(180, rows_.isEmpty() ? 0 : rows_.size() * rowH);
    }
    QSize minimumSizeHint() const override { return sizeHint(); }

protected:
    void paintEvent(QPaintEvent *) override {
        if (rows_.isEmpty()) return;
        const auto &t = appearance::tokens();
        const bool hc = appearance::usesSystemPalette();
        const qreal dpr = devicePixelRatioF() > 0 ? devicePixelRatioF() : 1.0;
        const int rowH = qMax(22, fontMetrics().height() + 6);

        QPainter p(this);
        QFont keyFont = appearance::font(Type::Detail, font());
        QFont valFont = keyFont;
        valFont.setFeature(QFont::Tag("tnum"), 1);

        const QFontMetrics kfm(keyFont);
        const QFontMetrics vfm(valFont);

        for (int i = 0; i < rows_.size(); ++i) {
            const int top = i * rowH;
            if (i > 0) {
                const qreal y = (std::floor(top * dpr) + 0.5) / dpr;
                p.setPen(QPen(hc ? palette().color(QPalette::Mid) : t.cardHairline, 1.0));
                p.drawLine(QPointF(0.0, y), QPointF(width(), y));
            }
            const int keyW = qMin(width() / 2, kfm.horizontalAdvance(rows_[i].first) + 8);
            p.setFont(keyFont);
            p.setPen(hc ? palette().color(QPalette::WindowText) : t.textSecondary);
            p.drawText(QRect(0, top, keyW, rowH), Qt::AlignVCenter | Qt::AlignLeft | Qt::TextSingleLine, rows_[i].first);

            const int valLeft = keyW + 8;
            const int valW = qMax(0, width() - valLeft);
            p.setFont(valFont);
            p.setPen(hc ? palette().color(QPalette::WindowText) : t.textPrimary);
            const QString elidedVal = vfm.elidedText(rows_[i].second, Qt::ElideMiddle, valW);
            p.drawText(QRect(valLeft, top, valW, rowH), Qt::AlignVCenter | Qt::AlignRight | Qt::TextSingleLine, elidedVal);
        }
    }

private:
    QVector<QPair<QString, QString>> rows_;
};

void decorate(QPushButton &w, Glyph g, int px = metric::icon) {
    w.setIcon(appearance::icon(g));
    w.setIconSize({px, px});
}

void decorateRole(QPushButton &w, Glyph g, Button role, int px = metric::icon) {
    if (appearance::usesSystemPalette()) {
        w.setIcon(appearance::icon(g));
    } else if (role == Button::Primary) {
        w.setIcon(appearance::icon(g, appearance::tokens().onAccent));
    } else if (role == Button::Danger) {
        w.setIcon(appearance::icon(g, appearance::tokens().dangerInk));
    } else {
        w.setIcon(appearance::icon(g));
    }
    w.setIconSize({px, px});
}

void decorateActive(QPushButton &w, Glyph g, bool active, int px = metric::icon) {
    if (active && !appearance::usesSystemPalette()) {
        w.setIcon(appearance::icon(g, appearance::tokens().selectionText));
    } else {
        w.setIcon(appearance::icon(g));
    }
    w.setIconSize({px, px});
}

QLabel *mutedLabel(const QString &text = {}, const char *id = nullptr) {
    auto *l = makeWrapLabel(text, id, Type::Detail);
    appearance::setMuted(*l, true);
    return l;
}

QString stateName(Connection s) { return s == Connection::Ready ? u"已连接"_s : s == Connection::Unauthorized ? u"待授权"_s : s == Connection::Offline ? u"离线"_s : u"不可用"_s; }
QString volumeName(const QByteArray &path) { return displayPath(path.mid(path.lastIndexOf('/') + 1)); }

QString libraryStatus(const LibraryState &s) {
    switch (s.phase) {
    case ScanPhase::Waiting: return u"用数据线连接手机，在手机上开启 USB 调试。"_s;
    case ScanPhase::ChooseDevice: return u"发现多台 USB 设备，请选择要扫描的手机。"_s;
    case ScanPhase::Unauthorized: return u"解锁手机，确认「允许 USB 调试」，授权后会自动扫描。"_s;
    case ScanPhase::Offline: return u"解锁手机并检查数据线；重新连接后会自动识别。"_s;
    case ScanPhase::Binding: return u"正在识别手机存储…"_s;
    case ScanPhase::Scanning:
        for (const auto &v : s.volumes) if (v.phase == ScanPhase::Scanning)
            return v.root.primary ? u"正在扫描手机内部存储…"_s : u"正在扫描存储卡 %1…"_s.arg(volumeName(v.root.path));
        return u"正在扫描手机存储…"_s;
    case ScanPhase::Complete: return u"扫描完成"_s;
    case ScanPhase::Empty: return u"扫描完成 · 没有找到可支持的文件"_s;
    case ScanPhase::Partial: return s.issue == ScanIssue::Permission ? u"部分完成 · 有文件夹无权访问"_s : s.issue == ScanIssue::Protocol ? u"部分完成 · 部分文件夹信息读取不完整"_s : u"部分完成 · 有内容未能读取"_s;
    case ScanPhase::Cancelled: return u"已停止扫描 · 保留已读取结果"_s;
    case ScanPhase::Disconnected: return u"手机已断开 · 当前列表仅供浏览，重连后自动刷新。"_s;
    case ScanPhase::RootUnavailable: return u"暂时无法读取手机存储 · 请解锁手机后刷新"_s;
    case ScanPhase::Unsupported: return u"此设备暂不支持安全读取文件列表 · 建议改用「文件传输（MTP）」"_s;
    case ScanPhase::Timeout: return u"读取超时 · 保留已读取结果，可刷新重试"_s;
    }
    return {};
}

QString inventoryHint(const mtp::InventoryProblems &p) {
    QStringList h;
    if (p.inaccessible) h << u"检测到手机但尚未授权读取存储，请解锁手机并点击允许访问。"_s;
    if (p.incompatible) h << u"检测到部分设备未处于文件传输模式，请在手机上切换为「文件传输」。"_s;
    if (p.unavailable) h << u"暂时打不开手机存储，请重新插拔数据线后刷新。"_s;
    return h.join(u' ');
}
} // namespace

Browser::Browser(RunPaths p) : paths(std::move(p)), adb(paths), preview(paths, &adb), model() {
    buildUi();
    connect(&adb, &AdbService::changed, this, &Browser::deviceList);
    connect(devices, &QComboBox::currentIndexChanged, this, &Browser::chooseDevice);
    connect(connectUsb, &QPushButton::clicked, this, [this] { if (connectionChosen() && !isMtp()) { if (adb.active()) adb.stop(); else adb.start(); } });
    connect(reload, &QPushButton::clicked, this, &Browser::refreshBrowser);
    connect(stop, &QPushButton::clicked, this, [this] { if (isMtp()) mtpBrowse->stopScan(); else if (library) library->stop(); });
    connect(&model, &CatalogModel::viewBefore, this, [this] { resetting = true; if (!restoringProjection) captureSelection(); });
    connect(&model, &CatalogModel::viewAfter, this, &Browser::restoreSelection);
    connect(&model, &CatalogModel::resultChanged, this, &Browser::alarms);
    connect(read, &QPushButton::clicked, this, [this] { readFocused(false, true); });
    connect(play, &QPushButton::clicked, this, [this] { readFocused(true, true); });
    connect(stopPreview, &QPushButton::clicked, this, [this] {
        preview.close(); closeImagePreview(); closeMtpPreview(); updateThumbnailPriority();
        clipMessage->setText(u"已停止预览"_s); clipMessage->show();
    });
    connect(&preview, &Preview::message, this, [this](const QString &m) { clipMessage->setText(m); clipMessage->setVisible(!m.isEmpty()); });
    connect(&preview, &Preview::metadata, this, [this](BrowseMedia m) { model.applyMedia(focused, std::move(m)); mediaFields(); });
    connect(&preview, &Preview::frame, this, &Browser::image);
    connect(&preview, &Preview::stateChanged, this, [this] { updateThumbnailPriority(); alarms(); });
    connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, &Browser::applyTheme);
    deviceList();
}

Browser::~Browser() {
    disconnect(&preview, nullptr, this, nullptr);
    mtp::Library::cancel(mtpInventory); closeMtpPreview(); mtpBrowse.reset();
    delete imageTask.data(); thumbnails.reset(); preview.close();
    disconnect(&adb, nullptr, this, nullptr);
}

void Browser::buildUi() {
    setWindowTitle(u"PhoneShrink"_s); resize(1240, 730); setMinimumSize(1000, 615);

    // §1 Integrated 50px MainWindow WindowChrome with top-right native Windows [─ □ ×]
    appearance::WindowChrome::Options chromeOpts;
    chromeOpts.kind = appearance::WindowChrome::Kind::MainWindow;
    chromeOpts.showIcon = true;
    chromeOpts.showTitle = false;
    chromeOpts.minimizable = true;
    chromeOpts.maximizable = true;
    chrome = appearance::WindowChrome::attach(this, chromeOpts);

    auto *bar = new QWidget;
    bar->setObjectName("toolbar");
    bar->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    auto *barLayout = new QHBoxLayout(bar);
    barLayout->setContentsMargins(0, 0, 2, 0);
    barLayout->setSpacing(space::small);

    toolbarLocation = new QHBoxLayout;
    toolbarLocation->setContentsMargins(0, 0, 0, 0);
    toolbarLocation->setSpacing(space::small);

    deviceCapsule = new DeviceCapsuleWidget(bar);
    toolbarDevice = new QHBoxLayout(deviceCapsule);
    toolbarDevice->setContentsMargins(4, 2, 4, 2);
    toolbarDevice->setSpacing(4);

    toolbarTools = new QHBoxLayout;
    toolbarTools->setContentsMargins(0, 0, 0, 0);
    toolbarTools->setSpacing(space::tight);

    barLayout->addLayout(toolbarLocation);
    barLayout->addStretch(1);
    barLayout->addWidget(deviceCapsule, 0, Qt::AlignVCenter);
    barLayout->addStretch(1);
    barLayout->addLayout(toolbarTools);
    if (chrome && chrome->contentLayout()) {
        chrome->contentLayout()->addWidget(bar, 1);
        if (chrome->titleBar()) chrome->titleBar()->setVisible(true);
    }

    deviceDivider = new VerticalHairline(16, deviceCapsule);
    deviceDivider->hide();
    toolbarDevice->addWidget(deviceDivider);

    devices = new ToolbarComboBox;
    devices->setObjectName("devices");
    devices->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    devices->setPlaceholderText(u"未选择设备"_s);
    devices->setAccessibleName(u"USB 设备"_s);
    devices->setMinimumWidth(96);
    devices->setMaximumWidth(190);
    devices->setMinimumContentsLength(6);
    devices->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    appearance::setField(*devices);
    appearance::setFilterControl(*devices, false);
    devices->setEnabled(false);
    toolbarDevice->addWidget(devices);

    badge = new StatusBadgeLabel(deviceCapsule);
    badge->setObjectName("badge");
    badge->setMaximumWidth(160);
    toolbarDevice->addWidget(badge);

    connectUsb = makeButton(u"重试"_s, "usb", Button::Quiet);
    connectUsb->setAccessibleName(u"重试 USB 连接"_s);
    connectUsb->setToolTip(u"重试 USB 连接"_s);
    appearance::setFilterControl(*connectUsb, false);
    decorate(*connectUsb, Glyph::PlugZap, 14);
    toolbarDevice->addWidget(connectUsb);

    queueButton = makeButton(u"队列"_s, "queue", Button::Quiet);
    queueButton->setToolTip(u"打开压缩队列"_s);
    queueButton->setFixedHeight(30);
    appearance::setTabularNumbers(*queueButton);
    decorate(*queueButton, Glyph::Queue, 15);
    queueButton->hide();
    connect(queueButton, &QPushButton::clicked, this, &Browser::queueRequested);
    toolbarTools->addWidget(queueButton);

    auto *panel = new QWidget;
    panel->setObjectName("workspace");
    workspaceLayout = makeBlock(panel, 0, 0);
    setCentralWidget(panel);

    auto *main = new QWidget;
    auto *body = makeBlock(main, 0, 0);
    auto *split = new QSplitter(Qt::Horizontal);
    split->setObjectName("workspaceSplit");
    split->setChildrenCollapsible(false);
    split->setHandleWidth(6);
    body->addWidget(split, 1);
    workspaceLayout->addWidget(main, 1);

    auto *libContainer = new SurfaceWidget(SurfaceWidget::Role::Content);
    libContainer->setObjectName("librarySurface");
    librarySurface = libContainer;
    split->addWidget(libContainer);
    auto *center = makeBlock(libContainer, space::small, space::section);
    center->setContentsMargins(space::section, space::related, space::section, 0);

    gallery = new Gallery(model);
    gallery->installToolbar(*toolbarLocation, *toolbarTools);
    reload = makeButton(u"刷新媒体库"_s, "reload", Button::Quiet);
    decorate(*reload, Glyph::Refresh, 15);
    stop = makeButton(u"停止扫描"_s, "stop");
    decorate(*stop, Glyph::Square, 13);
    gallery->installScanControls(reload, stop);

    const auto makeFilterBox = [](const char *id) {
        auto *b = new QComboBox;
        b->setObjectName(id);
        appearance::setField(*b);
        appearance::setFilterControl(*b, false);
        return b;
    };
    minSize = makeFilterBox("sizeFilter");
    for (const auto &[t, v] : {std::pair{u"任意大小"_s, 0ull}, {u"≥ 256 KiB"_s, 256ull << 10}, {u"≥ 1 MiB"_s, 1ull << 20},
                               {u"≥ 10 MiB"_s, 10ull << 20}, {u"≥ 100 MiB"_s, 100ull << 20}, {u"≥ 1 GiB"_s, 1ull << 30}}) minSize->addItem(t, v);
    minSize->addItem(u"自定义大小…"_s);
    customSize = new QSpinBox;
    customSize->setObjectName("galleryMinimumMiB");
    customSize->setAccessibleName(u"最低大小（MiB）"_s);
    customSize->setRange(0, 2'000'000);
    customSize->setPrefix(u"≥ "_s);
    customSize->setSuffix(u" MiB"_s);
    customSize->setKeyboardTracking(false);
    customSize->setMinimumWidth(114);
    appearance::setField(*customSize);
    appearance::setFilterControl(*customSize, false);
    appearance::setTabularNumbers(*customSize);
    customSize->hide();

    resolution = makeFilterBox("resolutionFilter");
    for (const auto &[t, v] : {std::pair{u"所有分辨率"_s, 0}, {u"短边 ≥ 720"_s, 720}, {u"短边 ≥ 1080"_s, 1080},
                               {u"短边 ≥ 2160"_s, 2160}, {u"分辨率 · 尚未读取"_s, -1}}) resolution->addItem(t, v);
    codec = makeFilterBox("codecFilter");
    codec->addItem(u"所有编码"_s, QString{});
    for (const auto *n : {"h264", "hevc", "av1", "vp8", "vp9", "mpeg4", "mpeg2video", "mjpeg", "h263", "wmv3"})
        codec->addItem(QString::fromLatin1(n).toUpper(), QString::fromLatin1(n));
    codec->addItem(u"编码 · 尚未读取"_s, u"#unread"_s);

    hideProcessed = new QCheckBox(u"隐藏已处理"_s);
    hideProcessed->setObjectName("galleryHideProcessed");
    hideProcessed->setToolTip(u"隐藏已经压缩保存或替换过的文件。"_s);
    appearance::setField(*hideProcessed);
    appearance::setToggleSwitch(*hideProcessed);

    clearFiltersButton = makeButton(u"清除筛选"_s, "galleryClearFilters", Button::Quiet);
    decorate(*clearFiltersButton, Glyph::X, 13);
    appearance::setFilterControl(*clearFiltersButton, false);
    gallery->installFilters({minSize, customSize, resolution, codec, hideProcessed, clearFiltersButton});

    for (auto *box : {minSize, codec, resolution}) connect(box, &QComboBox::currentIndexChanged, this, &Browser::applyFilter);
    connect(customSize, &QSpinBox::valueChanged, this, &Browser::applyFilter);
    connect(hideProcessed, &QCheckBox::toggled, this, &Browser::applyFilter);
    connect(clearFiltersButton, &QPushButton::clicked, this, [this] {
        const QSignalBlocker a(minSize), b(resolution), c(codec), d(hideProcessed), e(customSize);
        minSize->setCurrentIndex(0); resolution->setCurrentIndex(0); codec->setCurrentIndex(0); hideProcessed->setChecked(false); customSize->setValue(0); applyFilter();
    });
    connect(new QShortcut(QKeySequence::Find, this), &QShortcut::activated, this, [this] {
        if (auto *f = gallery->searchField(); f->isEnabled()) { f->setFocus(Qt::ShortcutFocusReason); f->selectAll(); }
    });

    // §2 Welcome / Connection Mode / Auth / Disconnected Page
    catalogArea = new QStackedLayout;
    connectCard = new QWidget;
    connectCard->setObjectName("connectCard");
    auto *welcome = makeBlock(connectCard, space::related, space::outer);
    welcome->addStretch(4);

    connectIcon = makeLabel({}, "connectIcon");
    connectIcon->setFixedSize(76, 76);
    connectIcon->setAlignment(Qt::AlignCenter);
    welcome->addWidget(connectIcon, 0, Qt::AlignHCenter);

    auto *titleRow = new QHBoxLayout;
    titleRow->setContentsMargins(0, 0, 0, 0);
    titleRow->setSpacing(space::small);
    connectSpinner = new appearance::Spinner(20, connectCard);
    connectSpinner->setRunning(false);
    connectSpinner->hide();
    connectTitle = makeLabel(u"从手机选择视频"_s, "connectHeading");
    appearance::setType(*connectTitle, Type::LargeTitle);
    titleRow->addStretch(1);
    titleRow->addWidget(connectSpinner, 0, Qt::AlignVCenter);
    titleRow->addWidget(connectTitle, 0, Qt::AlignVCenter);
    titleRow->addStretch(1);
    welcome->addLayout(titleRow);

    connectHelp = mutedLabel({}, "connectHelp");
    connectHelp->setFixedWidth(460);
    connectHelp->setAlignment(Qt::AlignCenter);
    welcome->addWidget(connectHelp, 0, Qt::AlignHCenter);

    authGuide = new AuthStepsWidget(connectCard);
    authGuide->hide();
    welcome->addWidget(authGuide, 0, Qt::AlignHCenter);

    connectionChoices = new QWidget(connectCard);
    auto *choices = new QHBoxLayout(connectionChoices);
    choices->setContentsMargins(0, space::tight, 0, 0);
    choices->setSpacing(space::section);
    auto *chooseAdb = new ModeChoiceCard(
        u"USB 调试（ADB · 推荐）"_s,
        u"USB 调试（ADB）"_s,
        u"推荐"_s,
        u"扫描、缩略图与传输更快，支持跨格式原位替换"_s,
        Glyph::Usb, true, connectionChoices);
    chooseAdb->setObjectName("chooseAdb");
    auto *chooseMtp = new ModeChoiceCard(
        u"文件传输（MTP）"_s,
        u"文件传输（MTP）"_s,
        {},
        u"无需开启开发者选项，手机选文件传输即插即用"_s,
        Glyph::Cable, false, connectionChoices);
    chooseMtp->setObjectName("chooseMtp");
    choices->addWidget(chooseAdb);
    choices->addWidget(chooseMtp);
    connect(chooseAdb, &QPushButton::clicked, this, [this] { selectConnection(ConnectionMode::Adb); });
    connect(chooseMtp, &QPushButton::clicked, this, [this] { selectConnection(ConnectionMode::Mtp); });
    welcome->addWidget(connectionChoices, 0, Qt::AlignHCenter);
    connectionChoices->hide();

    firstConnect = makeButton(u"重试 USB"_s, "firstConnect", Button::Primary);
    connect(firstConnect, &QPushButton::clicked, this, [this] {
        if (scanning()) stop->click(); else if (reload->isEnabled()) reload->click(); else if (isMtp()) startMtpConnection(); else connectUsb->click();
    });
    welcome->addWidget(firstConnect, 0, Qt::AlignHCenter);
    welcome->addStretch(5);
    catalogArea->addWidget(connectCard);
    catalogArea->addWidget(gallery);
    center->addLayout(catalogArea, 1);

    // §5 Multi-Selection Bottom Action Bar
    selectionBar = new SurfaceWidget(SurfaceWidget::Role::ChromeBar);
    selectionBar->setObjectName("selectionBar");
    selectionBar->setMinimumHeight(50);
    selectionLayout = new QHBoxLayout(selectionBar);
    selectionLayout->setContentsMargins(space::section, space::small, space::section, space::small);
    selectionLayout->setSpacing(space::related);
    chosen = makeWrapLabel({}, "chosen", Type::Callout);
    appearance::setTabularNumbers(*chosen);
    selectionLayout->addWidget(chosen, 1);
    selectMedia = makeButton(u"全选"_s, "selectAllMedia", Button::Quiet);
    decorate(*selectMedia, Glyph::ListChecks, 15);
    selectMedia->setToolTip(u"选择当前文件夹或搜索结果中显示的全部媒体"_s);
    connect(selectMedia, &QPushButton::clicked, this, [this] {
        if (!gallery->videoView()->isHidden() && !model.updating() && model.rowCount())
            gallery->videoView()->selectionModel()->select({model.index(0, 0), model.index(model.rowCount() - 1, 0)}, QItemSelectionModel::ClearAndSelect);
    });
    selectionLayout->addWidget(selectMedia);
    center->addWidget(selectionBar);

    // §6 Soft Right Inspector Sidebar
    auto *inspectorWidget = new SurfaceWidget(SurfaceWidget::Role::Sidebar);
    inspectorWidget->setObjectName("libraryInspector");
    inspectorWidget->setMinimumWidth(300);
    inspectorWidget->setMaximumWidth(440);
    split->addWidget(inspectorWidget);
    sidebar = inspectorWidget;
    auto *inspector = makeBlock(inspectorWidget, space::small, space::related);

    auto *vp = new QScrollArea;
    vp->setObjectName("previewScroll");
    vp->setFrameShape(QFrame::NoFrame);
    vp->setWidgetResizable(true);
    vp->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    vp->viewport()->setAutoFillBackground(false);
    auto *pc = new QWidget;
    pc->setObjectName("previewContent");
    pc->setAutoFillBackground(false);
    rightLayout = makeBlock(pc, space::related, 0);
    vp->setWidget(pc);
    inspector->addWidget(vp, 1);

    previewTitle = makeLabel(u"原片"_s);
    appearance::setType(*previewTitle, Type::Section);
    rightLayout->addWidget(previewTitle);

    frameView = new PreviewFrame;
    frameView->setObjectName("previewFrame");
    frameView->setFixedHeight(148);
    frameView->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    rightLayout->addWidget(frameView);

    auto *pr = new QHBoxLayout;
    pr->setSpacing(space::small);
    read = makeButton(u"读取完整预览"_s, "read");
    decorate(*read, Glyph::Eye, 15);
    read->setToolTip(u"把选中的视频临时复制到电脑，用来预览画面和查看编码、分辨率等信息。"_s);
    play = makeButton(u"播放"_s, "play");
    decorate(*play, Glyph::Play, 14);
    pr->addWidget(read, 1);
    pr->addWidget(play);
    rightLayout->addLayout(pr);

    stopPreview = makeButton(u"停止预览"_s, "stopPreview", Button::Quiet);
    decorate(*stopPreview, Glyph::Square, 13);
    rightLayout->addWidget(stopPreview);

    clipMessage = mutedLabel({}, "clipMessage");
    clipMessage->hide();
    rightLayout->addWidget(clipMessage);

    // Finder "Get Info"-style metadata card
    infoCard = new appearance::SettingsCard({}, pc);
    infoCard->setRowPadding(12, 10);

    auto *idWrap = new QWidget;
    auto *idBox = new QVBoxLayout(idWrap);
    idBox->setContentsMargins(0, 0, 0, 0);
    idBox->setSpacing(space::tight);
    clipTitle = new ElidedLabel;
    clipTitle->setTextFormat(Qt::PlainText);
    clipTitle->setObjectName("clipTitle");
    appearance::setType(*clipTitle, Type::Section);
    clipTitle->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    idBox->addWidget(clipTitle);

    pathRow = new QWidget;
    auto *pl = new QHBoxLayout(pathRow);
    pl->setContentsMargins(0, 0, 0, 0);
    pl->setSpacing(space::tight);
    clipPath = new ElidedLabel;
    clipPath->setObjectName("clipPath");
    clipPath->setTextFormat(Qt::PlainText);
    appearance::setType(*clipPath, Type::Detail);
    appearance::setMuted(*clipPath, true);
    clipPath->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    pl->addWidget(clipPath, 1);
    copyPath = makeButton({}, "copyOriginalPath", Button::Quiet);
    copyPath->setAccessibleName(u"复制原路径"_s);
    copyPath->setToolTip(copyPath->accessibleName());
    copyPath->setFixedSize(26, 26);
    decorate(*copyPath, Glyph::Copy, 14);
    connect(copyPath, &QPushButton::clicked, this, [this] {
        if (focused < 0) return;
        QGuiApplication::clipboard()->setText(model.entry(focused).pathForSearch);
        appearance::ToastChip::showNear(copyPath, u"已复制"_s, Status::Success, 1400);
        copyPath->setIcon(appearance::icon(Glyph::Check, appearance::tokens().successInk));
        const QPointer<QPushButton> btn(copyPath);
        QTimer::singleShot(1200, this, [btn] {
            if (btn) btn->setIcon(appearance::icon(Glyph::Copy));
        });
    });
    pl->addWidget(copyPath);
    pathRow->hide();
    idBox->addWidget(pathRow);
    infoCard->addFullRow(idWrap);

    clipStats = new MetadataTableLabel;
    clipStats->setObjectName("clipStats");
    clipStatsRow = infoCard->addFullRow(clipStats);
    clipStats->hide();
    clipStatsRow->hide();
    rightLayout->addWidget(infoCard);

    clipTitle->setFullText(u"未选择视频"_s);
    static_cast<PreviewFrame *>(frameView)->reset(u"选择一条视频"_s);
    rightLayout->addStretch(1);

    split->setSizes({920, 320});
    split->setStretchFactor(0, 1);
    setTabOrder({gallery->backButton(), devices, connectUsb, gallery->searchField(), queueButton});

    auto *view = gallery->videoView();
    connect(view->selectionModel(), &QItemSelectionModel::selectionChanged, this, [this] { if (!resetting) { syncSelection(); focusVideo(); } });
    connect(view->selectionModel(), &QItemSelectionModel::currentChanged, this, [this] { if (!resetting) focusVideo(); });
    connect(gallery, &Gallery::contextChanged, this, &Browser::galleryContext);
    connect(gallery, &Gallery::mediaKindRequested, this, &Browser::setMediaKind);
    galleryOrderTimer.setSingleShot(true);
    galleryOrderTimer.setInterval(220);
    connect(&galleryOrderTimer, &QTimer::timeout, &model, &CatalogModel::settleOrder);
    model.sort(CatalogModel::Size, Qt::DescendingOrder);

    applyTheme();
}

void Browser::applyTheme() {
    if (connectArtKind >= 0) {
        updateConnectIconArt(connectWarning, static_cast<Illustration>(connectArtKind), true);
    }
    if (firstConnect && firstConnectGlyph >= 0) {
        decorateRole(*firstConnect, static_cast<Glyph>(firstConnectGlyph),
                     firstConnectPrimary ? Button::Primary : Button::Secondary, 14);
    }
    if (queueButton) {
        decorateActive(*queueButton, Glyph::Queue, queueButton->property("psFilterActive").toBool(), 15);
    }
    if (clearFiltersButton) {
        decorateActive(*clearFiltersButton, Glyph::X, clearFiltersButton->property("psFilterActive").toBool(), 13);
    }
    if (clipPath) appearance::setMuted(*clipPath, true);
    if (connectHelp) appearance::setMuted(*connectHelp, true);
    if (clipMessage) appearance::setMuted(*clipMessage, true);
    if (librarySurface) librarySurface->update();
    if (sidebar) sidebar->update();
    if (selectionBar) selectionBar->update();
    if (deviceCapsule) deviceCapsule->update();
    if (deviceDivider) deviceDivider->update();
    if (infoCard) infoCard->update();
    if (frameView) frameView->update();
}

void Browser::bindThumbnailLookup() {
    gallery->setThumbnailLookup([this](const CatalogRow &r) -> ThumbnailState {
        return r.mtp ? (mtpBrowse ? mtpBrowse->lookupThumbnail(r) : ThumbnailState{}) : (thumbnails ? thumbnails->lookup(r) : ThumbnailState{});
    });
}

void Browser::startLibrary(std::unique_ptr<VideoLibrary> fixtureIndex, VideoLibrary::Read fixtureThumbnails, bool autoConnectUsb) {
    if (library) return;
    const bool listen = !fixtureIndex; libraryFixture = !listen;
    library = listen ? std::make_unique<VideoLibrary>(adb) : std::move(fixtureIndex);
    galleryContext();
    connect(library.get(), &VideoLibrary::reset, this, [this] { if (!isMtp() && connectionChosen()) resetProjection(); });
    connect(library.get(), &VideoLibrary::projectionChanged, this, [this] { if (!isMtp() && connectionChosen() && library) project(library->mediaKind()); });
    connect(library.get(), &VideoLibrary::deviceChanged, this, [this] {
        if (isMtp() || !connectionChosen()) return;
        device = library->selectedDevice(); preview.close(); closeImagePreview();
        if (device.state != Connection::Ready) gallery->videoView()->selectionModel()->clear();
        alarms(); emit deviceChanged();
    });
    connect(library.get(), &VideoLibrary::changed, this, &Browser::libraryState);
    connect(library.get(), &VideoLibrary::delta, this, [this](const ScanToken &t, const BoundRoot &b, const QVector<FileObservation> &f, const QVector<DirectoryGroup> &g) {
        applyLibraryDelta(t.kind, b, f, g);
    });
    connect(library.get(), &VideoLibrary::folderDelta, this, [this](const ScanToken &t, const BoundRoot &b, const DirectoryGroup &g, const QVector<FileObservation> &f, const QVector<QByteArray> &rem) {
        applyLibraryDelta(t.kind, b, f, {g}, rem);
    });
    if (listen || fixtureThumbnails) {
        libraryMediaRead = listen ? VideoLibrary::Read([this](const DeviceRef &d, const QByteArray &s, int to, Command::Done dn, Command::Chunk ch) {
            const QPointer<Command> cmd = adb.execOut(d, s, to, std::move(dn), std::move(ch));
            return [cmd] { if (cmd) cmd->cancel(); };
        }) : std::move(fixtureThumbnails);
        thumbnails = std::make_unique<GalleryThumbnails>(paths, *gallery, model, *library, libraryMediaRead,
            [this](const DeviceRef &d) {
                const auto &s = library->selectedDevice();
                return !isMtp() && connectionChosen() && library->canRefresh() && d.sessionId == s.sessionId && d.serial == s.serial && d.transportId == s.transportId && (libraryFixture || adb.current(d));
            }, this, activeThumbnailDirectory());
        connect(&thumbnails->sharedCache(), &ThumbnailCache::diskUsageChanged, this, &Browser::thumbnailCacheChanged);
        bindThumbnailLookup(); updateThumbnailPriority();
        emit thumbnailCacheChanged();
    }
    shownDevices.clear(); deviceList();
    if (listen && autoConnectUsb) adb.start(true);
    if (!listen) connectUsb->hide();
}

void Browser::enableConnections(mtp::Library &io, std::function<bool(ConnectionMode)> accept, std::optional<ConnectionMode> saved, bool autoStart,
                                std::unique_ptr<VideoLibrary> adbFixture, VideoLibrary::Read adbThumbs) {
    if (library || connectionBox) return;
    acceptConnection = std::move(accept);
    connectionBox = new ToolbarComboBox;
    connectionBox->setObjectName("connectionMode");
    connectionBox->setAccessibleName(u"连接方式"_s);
    connectionBox->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    connectionBox->setMinimumContentsLength(5);
    connectionBox->setMinimumWidth(92);
    connectionBox->setMaximumWidth(188);
    connectionBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    connectionBox->addItems({u"选择连接方式"_s, u"USB 调试（ADB · 推荐）"_s, u"文件传输（MTP）"_s});
    appearance::setField(*connectionBox);
    appearance::setFilterControl(*connectionBox, false);
    startLibrary(std::move(adbFixture), std::move(adbThumbs), false);
    toolbarDevice->insertWidget(0, connectionBox);
    devices->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    devices->setMinimumWidth(96);
    devices->setMaximumWidth(190);
    devices->setMinimumContentsLength(6);
    devices->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    setTabOrder({gallery->backButton(), connectionBox, devices, connectUsb, gallery->searchField(), queueButton});
    mtpBrowse = std::make_unique<MtpBrowse>(io, *gallery, model, [this] { syncSelection(); }, thumbnails ? &thumbnails->sharedCache() : nullptr);
    bindThumbnailLookup();
    mtpInventoryTimer.setInterval(1600);
    connect(&mtpInventoryTimer, &QTimer::timeout, this, &Browser::refreshMtpDevices);
    connect(&io, &mtp::Library::devicesChanged, this, &Browser::mtpDeviceList);
    connect(&io, &mtp::Library::inventorySessionLost, this, &Browser::refreshMtpDevices);
    connect(&io, &mtp::Library::scanSessionLost, this, [this](const QString &detail) {
        if (!isMtp()) return;
        mtpInventoryTimer.stop(); mtpAccessEnabled = false; closeMtpPreview(); mtpBrowse->clear();
        { const QSignalBlocker b(devices); devices->clear(); }
        resetProjection(true); mtpInventoryError = detail; emit deviceChanged(); alarms();
    });
    connect(connectionBox, &QComboBox::activated, this, [this](int idx) {
        if (idx > 0) selectConnection(idx == 1 ? ConnectionMode::Adb : ConnectionMode::Mtp);
        else if (connection) connectionBox->setCurrentIndex(isMtp() ? 2 : 1);
    });
    if (saved) selectConnection(*saved, autoStart);
    if (!connection) { alarms(); emit librarySnapshotChanged(); }
}

void Browser::selectConnection(ConnectionMode next, bool start) {
    if (connection == next) {
        if (start) { if (isMtp() && !mtpAccessEnabled) startMtpConnection(); else if (!isMtp() && !libraryFixture && !adb.active()) adb.start(true); }
        return;
    }
    if (!acceptConnection(next)) { connectionBox->setCurrentIndex(!connection ? 0 : isMtp() ? 2 : 1); return; }
    connection = next; ++mtpInventorySequence; connectionBox->setCurrentIndex(isMtp() ? 2 : 1);
    preview.close(); closeImagePreview(); closeMtpPreview();
    copyPath->setAccessibleName(isMtp() ? u"复制显示位置"_s : u"复制原路径"_s); copyPath->setToolTip(copyPath->accessibleName());
    { const QSignalBlocker b(devices); devices->clear(); } shownDevices.clear();
    if (isMtp()) {
        adb.stop(); if (library) library->clearSession(); device = {}; mtpPreferred.reset(); mtpInventoryError.clear();
        resetProjection(true); if (start) startMtpConnection();
    } else {
        mtpAccessEnabled = false; mtpInventoryTimer.stop(); mtp::Library::cancel(std::exchange(mtpInventory, {})); mtpBrowse->clear();
        for (const auto &d : mtpBrowse->library.devices()) mtpBrowse->library.disconnect(d);
        resetProjection(true); deviceList(); if (!libraryFixture && start) adb.start(true);
    }
    emit deviceChanged(); alarms();
}

void Browser::startMtpConnection() { if (isMtp()) { mtpAccessEnabled = true; mtpInventoryTimer.start(); refreshMtpDevices(); } }

void Browser::refreshMtpDevices() {
    if (!isMtp() || !mtpAccessEnabled || mtpInventory) return;
    const QPointer<Browser> self(this); const auto prevHint = inventoryHint(mtpBrowse->library.inventoryProblems());
    mtpInventory = mtpBrowse->library.refreshDevices([self, seq = ++mtpInventorySequence, prevHint](mtp::Status st) {
        if (!self || !self->isMtp() || self->mtpInventorySequence != seq) return;
        self->mtpInventory.reset(); const auto prevErr = self->mtpInventoryError;
        if (st.code == mtp::Code::Cancelled) self->mtpInventoryError = u"已停止查找文件传输设备。可以重新查找。"_s;
        else if (st.ok()) { if (self->mtpBrowse->library.scanAvailable()) { self->mtpInventoryError.clear(); if (!self->mtpBrowse->live()) { self->mtpDeviceList(); return; } } }
        else self->mtpInventoryError = st.code == mtp::Code::Permission ? u"系统暂时无权访问手机存储，请解锁手机并允许访问，然后点刷新。"_s
                                                                        : u"系统暂时未能读取到手机列表，请重新插拔数据线后刷新。"_s;
        if (!self->mtpBrowse->live() || prevErr != self->mtpInventoryError || prevHint != inventoryHint(self->mtpBrowse->library.inventoryProblems())) self->alarms();
    });
    if (!mtpBrowse->live()) alarms();
}

void Browser::mtpDeviceList() {
    if (!isMtp() || !mtpAccessEnabled) return;
    QVector<MtpDeviceRef> avail; for (const auto &d : mtpBrowse->library.devices()) if (mtpBrowse->library.current(d)) avail << d;
    int selected = -1;
    {
        const QSignalBlocker b(devices); devices->clear();
        for (const auto &d : avail) {
            if (d == mtpBrowse->scope.device) selected = devices->count();
            devices->addItem(avail.size() == 1 ? d.key.model : QStringLiteral("%1. %2").arg(devices->count() + 1).arg(d.key.model));
        }
        devices->setCurrentIndex(selected); devices->setEnabled(!avail.isEmpty()); devices->setVisible(!avail.isEmpty());
    }
    if (!mtpBrowse->live()) {
        if (mtpBrowse->scope.generation) { closeMtpPreview(); mtpBrowse->clear(); resetProjection(true); emit deviceChanged(); }
        const auto next = mtpPreferred ? mtpBrowse->library.reconnect(*mtpPreferred) : avail.size() == 1 ? std::optional{avail.front()} : std::nullopt;
        if (next && mtpBrowse->library.scanAvailable()) { const QSignalBlocker b(devices); devices->setCurrentIndex(avail.indexOf(*next)); scanMtp(*next); }
    }
    alarms();
}

void Browser::scanMtp(MtpDeviceRef ref) {
    if (!isMtp() || !mtpAccessEnabled || !mtpBrowse->library.current(ref)) return;
    if (!mtpBrowse->library.scanAvailable()) { alarms(); return; }
    closeMtpPreview(); mtpPreferred = ref.key; mtpBrowse->clear(); resetProjection(true);
    mtpBrowse->scan(ref); alarms(); emit deviceChanged();
}

void Browser::applyLibraryDelta(MediaKind kind, const BoundRoot &bound, const QVector<FileObservation> &files,
                                const QVector<DirectoryGroup> &groups, const QVector<QByteArray> &removed) {
    if (isMtp() || !connectionChosen()) return;
    const bool visible = kind == viewKind;
    if (visible) gallery->upsert(bound, groups);
    model.remove(kind, removed);
    if (files.isEmpty()) return;
    QVector<CatalogRow> rows; rows.reserve(files.size());
    for (const auto &f : files) {
        auto r = makeRow(f);
        r.libraryPath = (bound.primary ? QString{} : volumeName(bound.path) + u'/') + displayIdentity(displayPath(f.path.mid(bound.path.size() + 1)));
        rows << std::move(r);
    }
    model.append(kind, std::move(rows));
    if (visible && gallery->page() != Gallery::Page::Home && !galleryOrderTimer.isActive()) galleryOrderTimer.start();
}

QString Browser::folderRefreshStatus() const {
    return !inFolder() || refreshedFolder != gallery->parentPath() ? QString{} : refreshingFolder() ? u"正在刷新当前文件夹…"_s : folderRefreshResult;
}

void Browser::refreshBrowser() {
    if (queuePriority || trialPriority) return;
    if (!inFolder()) { if (isMtp()) scanMtp(mtpDevice()); else if (library) library->refresh(); return; }
    if (scanning()) return;
    refreshedFolder = gallery->parentPath(); folderRefreshResult.clear();
    const auto seq = ++folderRefreshSequence;
    const auto report = [this, seq](QString t) { if (seq == folderRefreshSequence) { folderRefreshResult = std::move(t); syncSelection(); } };
    const bool started = isMtp()
        ? mtpBrowse->refreshFolder(refreshedFolder, [report](mtp::Status s) {
            report(s.ok() ? u"当前文件夹已刷新"_s : s.code == mtp::Code::Cancelled ? u"已停止刷新，保留原列表"_s
                   : s.detail.isEmpty() ? u"无法刷新当前文件夹，保留原列表"_s : s.detail + u" · 保留原列表"_s);
        })
        : library->refreshFolder(refreshedFolder, [report](ScanPhase ph, ScanIssue is) {
            report(ph == ScanPhase::Complete ? u"当前文件夹已刷新"_s : ph == ScanPhase::Cancelled ? u"已停止刷新，保留原列表"_s
                   : ph == ScanPhase::Timeout ? u"文件夹读取超时，保留原列表"_s : ph == ScanPhase::Disconnected ? u"设备已断开，保留原列表"_s
                   : is == ScanIssue::Permission ? u"无权读取当前文件夹，保留原列表"_s : u"无法完整读取当前文件夹，保留原列表"_s);
        });
    if (!started) report(u"无法刷新当前文件夹，保留原列表"_s); else syncSelection();
}

void Browser::setMediaKind(MediaKind kind) {
    if (isMtp()) { if (viewKind != kind) project(kind); }
    else if (library && connectionChosen()) library->setMediaKind(kind);
    else gallery->setMediaKind(viewKind);
}

void Browser::resetProjection(bool clearQuery) {
    galleryOrderTimer.stop(); ++folderRefreshSequence; refreshedFolder.clear(); folderRefreshResult.clear();
    savedGalleryViews = {}; savedFileViews = {}; resetting = true; restoringProjection = false;
    viewKind = isMtp() ? viewKind : (library ? library->mediaKind() : MediaKind::Video);
    updateLibraryMode(); root.clear(); folder.clear(); focused = -1; focusedObservation.reset(); focusedMtp.reset();
    model.setMediaKind(viewKind); model.reset();
    pathRow->hide();
    static_cast<MetadataTableLabel *>(clipStats)->clearEntries();
    clipStats->hide();
    if (clipStatsRow) clipStatsRow->hide();
    clipMessage->hide();
    resetting = false;
    if (clearQuery) gallery->restoreView({});
    gallery->reset(); emit librarySnapshotChanged();
}

void Browser::updateLibraryMode() {
    closeMtpPreview(); preview.close(); closeImagePreview();
    gallery->videoView()->selectionModel()->clear(); gallery->setMediaKind(viewKind);
    const bool still = viewKind == MediaKind::Image;
    previewTitle->setText(still ? u"原图"_s : u"原片"_s);
    static_cast<PreviewFrame *>(frameView)->reset(still ? u"选择一张图片"_s : u"选择一条视频"_s, still);
    clipTitle->setFullText(still ? u"未选择图片"_s : u"未选择视频"_s);
    read->setText(still ? u"读取图片预览"_s : u"读取完整预览"_s);
    read->setToolTip(still ? u"读取选中的图片，最多 %1 MiB。"_s.arg(ThumbTask::ImagePreviewBytes / ThumbBudget::MiB) : u"把当前视频临时复制到电脑，读取预览和媒体信息。"_s);
    play->setVisible(!still);
    if (videoSettings) videoSettings->setVisible(!still);
    if (enqueueActions) enqueueActions->setVisible(!still);
    if (imageSettings) imageSettings->setVisible(still);
    if (imageActions) imageActions->setVisible(still);
}

void Browser::project(MediaKind kind) {
    const auto prev = mediaSlot(viewKind); savedGalleryViews[prev] = gallery->captureView();
    if (!restoringProjection) { captureSelection(); savedFileViews[prev] = {savedSelection, savedFocus, savedAnchor, savedAnchorTop}; }
    viewKind = kind; resetting = restoringProjection = true; updateLibraryMode(); model.setMediaKind(viewKind); gallery->reset();
    if (isMtp()) mtpBrowse->showGroups(viewKind);
    else if (library) for (const auto &v : library->state().volumes) if (const auto g = library->groupsIn(v.root); !g.isEmpty()) gallery->upsert(v.root, g);
    const auto next = mediaSlot(viewKind);
    const auto &m = savedFileViews[next]; savedSelection = m.selection; savedFocus = m.focus; savedAnchor = m.anchor; savedAnchorTop = m.anchorTop;
    resetting = restoringProjection = true;
    gallery->restoreView(savedGalleryViews[next]);
    if (restoringProjection && !model.updating()) restoreSelection();
    emit librarySnapshotChanged();
}

void Browser::queueHasPriority(bool value) {
    if (queuePriority == value) return;
    queuePriority = value;
    if (value) {
        if (refreshingFolder()) stop->click();
        if (isMtp() && mtpPreviewTicket) { closeMtpPreview(); clipMessage->hide(); }
        if (!isMtp() && preview.busy()) { preview.close(); if (mediaKind() == MediaKind::Video && focused >= 0) { clipMessage->setText(u"已让出 USB；队列传输结束后可重新读取预览。"_s); clipMessage->show(); } }
        if (imageTask) { closeImagePreview(); if (mediaKind() == MediaKind::Image && focused >= 0) { clipMessage->setText(u"已让出 USB；队列传输结束后可重新读取预览。"_s); clipMessage->show(); } }
    }
    updateThumbnailPriority(); alarms();
}

void Browser::trialHasPriority(bool value) {
    trialPriority = value;
    if (value) { if (refreshingFolder()) stop->click(); if (!isMtp() && preview.busy()) preview.close(); closeImagePreview(); closeMtpPreview(); }
    updateThumbnailPriority(); alarms();
}

void Browser::updateThumbnailPriority() {
    const bool busy = queuePriority || trialPriority || preview.busy() || bool(imageTask);
    if (mtpBrowse) mtpBrowse->priority(!isMtp() || busy || bool(mtpPreviewTicket));
    if (library) library->prioritizeTransfer(busy);
    if (thumbnails) thumbnails->pause(busy || isMtp());
}

void Browser::libraryState() {
    if (isMtp() || !connectionChosen() || !library) return;
    const auto &st = library->state();
    if (root != st.root.path) { root = st.root.path; galleryContext(); }
    if (st.phase == ScanPhase::Disconnected) { preview.close(); closeImagePreview(); gallery->videoView()->selectionModel()->clear(); emit librarySnapshotChanged(); }
    if (!library->busy() && galleryOrderTimer.isActive()) { galleryOrderTimer.stop(); model.settleOrder(); }
    alarms();
}

void Browser::galleryContext() {
    galleryOrderTimer.stop(); folder = inFolder() ? gallery->parentPath() : root;
    auto *v = gallery->videoView(); v->selectionModel()->clear(); v->verticalScrollBar()->setValue(0);
    focusVideo(); applyFilter(); syncSelection();
}

void Browser::deviceList() {
    if (isMtp() || !connectionChosen()) return;
    if (connectionBox) devices->show();
    if (!libraryFixture) badge->setToolTip(adb.status);
    connectUsb->setText(adb.active() ? u"断开"_s : u"重试"_s);
    connectUsb->setAccessibleName(adb.active() ? u"断开 USB 连接"_s : u"重试 USB 连接"_s);
    connectUsb->setToolTip(connectUsb->accessibleName());
    decorate(*connectUsb, adb.active() ? Glyph::Unplug : Glyph::PlugZap, 14);
    if (shownDevices != adb.devices) {
        shownDevices = adb.devices; const QSignalBlocker b(devices); devices->clear();
        for (const auto &it : shownDevices) {
            const auto name = it.model.isEmpty() ? u"USB 设备 %1"_s.arg(devices->count() + 1) : it.model;
            const auto lbl = it.state == Connection::Ready ? name : u"%1 · %2"_s.arg(name, stateName(it.state));
            devices->addItem(shownDevices.size() == 1 ? lbl : u"%1. %2"_s.arg(devices->count() + 1).arg(lbl));
        }
        int row = -1; if (library) { library->updateDevices(shownDevices); row = int(library->selectedRow()); }
        devices->setCurrentIndex(row); devices->setEnabled(!shownDevices.isEmpty());
    }
    alarms();
}

void Browser::chooseDevice() {
    const int n = devices->currentIndex();
    if (isMtp()) {
        QVector<MtpDeviceRef> avail; for (const auto &d : mtpBrowse->library.devices()) if (mtpBrowse->library.current(d)) avail << d;
        if (n >= 0 && n < avail.size()) scanMtp(avail[n]);
    } else if (library) library->choose(n);
}

void Browser::applyFilter() {
    CatalogFilter f; f.parentRaw = gallery->parentPath();
    const bool custom = !minSize->currentData().isValid(); customSize->setVisible(custom);
    f.minBytes = custom ? (quint64(customSize->value()) << 20) : minSize->currentData().toULongLong();
    f.minShortEdge = resolution->currentData().toInt();
    const bool isVideo = mediaKind() == MediaKind::Video;
    codec->setVisible(isVideo);
    if (isVideo) f.codec = codec->currentData().toString();
    f.hideProcessed = hideProcessed->isChecked();
    f.hidden = gallery->page() == Gallery::Page::Home;
    if (!f.hidden) f.search = gallery->query();

    // Active highlight tinting on filter pills (Doc 03 §4)
    const bool sizeActive = minSize->currentIndex() > 0;
    const bool resActive = resolution->currentIndex() > 0;
    const bool codecActive = isVideo && codec->currentIndex() > 0;
    appearance::setFilterControl(*minSize, sizeActive);
    appearance::setFilterControl(*resolution, resActive);
    appearance::setFilterControl(*codec, codecActive);
    const bool anyActive = sizeActive || resActive || codecActive || f.hideProcessed;
    if (clearFiltersButton) {
        appearance::setFilterControl(*clearFiltersButton, anyActive);
        decorateActive(*clearFiltersButton, Glyph::X, anyActive, 13);
    }

    model.setFilter(std::move(f)); alarms();
}

void Browser::updateConnectIcon(bool warning) {
    updateConnectIconArt(warning, warning ? Illustration::Disconnected : Illustration::ConnectPhone, false);
}

void Browser::updateConnectIconArt(bool warning, Illustration kind, bool force) {
    const auto g = warning ? Glyph::Warning : Glyph::Phone;
    const int propVal = int(g) + 1;
    if (!force && connectIcon->property("glyph").toInt() == propVal && connectArtKind == int(kind)) return;
    connectWarning = warning;
    connectArtKind = int(kind);
    connectIcon->setProperty("glyph", propVal);

    const qreal dpr = connectIcon->devicePixelRatioF() > 0 ? connectIcon->devicePixelRatioF() : 1.0;
    const int logicalSide = 76;
    QPixmap pm(qRound(logicalSide * dpr), qRound(logicalSide * dpr));
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    appearance::paintIllustration(p, QRectF(2.0, 2.0, logicalSide - 4.0, logicalSide - 4.0), kind);
    p.end();
    connectIcon->setPixmap(pm);
}

void Browser::alarms() {
    const bool updating = model.updating(), still = mediaKind() == MediaKind::Image, chosenMode = connectionChosen(), mtp = isMtp();
    const auto kindLabel = mediaLabel(mediaKind());
    reload->setText(inFolder() ? u"刷新文件夹"_s : u"刷新媒体库"_s);
    stop->setText(refreshingFolder() ? u"停止刷新"_s : u"停止扫描"_s);
    bool showLibrary = false, busyScan = false, showSpinner = false, showAuthSteps = false;
    QString statusText; LibraryState libState;
    auto *badgePill = static_cast<StatusBadgeLabel *>(badge);

    if (!chosenMode) {
        statusText = u"推荐使用「USB 调试（ADB）」：扫描、预览与批量传输速度更快、写回更稳；如暂不方便开启 USB 调试，也可选「文件传输（MTP）」。"_s;
        connectTitle->setText(u"先选择连接方式"_s);
        badgePill->setBadgeState(Status::Neutral, {}, false);
        badge->setToolTip({});
        updateConnectIconArt(false, Illustration::ConnectPhone);
        firstConnect->hide(); connectionChoices->show(); connectUsb->hide(); devices->hide();
    } else if (mtp) {
        const bool ready = mtpBrowse && mtpBrowse->live(); busyScan = mtpBrowse && mtpBrowse->busy();
        showLibrary = ready && mtpBrowse->hasVolumes(); libState = mtpBrowse ? mtpBrowse->state() : LibraryState{};
        if (busyScan && !refreshingFolder()) statusText = u"正在读取手机里的视频和照片…"_s;
        else if (ready && !mtpBrowse->status.detail.isEmpty()) statusText = mtpBrowse->status.detail;
        else if (ready) statusText = showLibrary ? u"文件传输 · 媒体库已就绪"_s : u"还没读到手机存储，请解锁手机并在弹窗里选「文件传输」后刷新。"_s;
        else if (devices->count()) statusText = u"请选择要浏览的手机。重新连接后，未完成的队列需要手动点「继续」。"_s;
        const auto hint = !mtpInventoryError.isEmpty() ? mtpInventoryError : !mtpAccessEnabled ? u"点击「查找手机」后才会访问 USB。"_s : inventoryHint(mtpBrowse->library.inventoryProblems());
        if (!hint.isEmpty()) statusText = statusText.isEmpty() ? hint : (statusText + u'\n' + hint);
        if (statusText.isEmpty()) statusText = mtpInventory ? u"正在查找文件传输设备…"_s : u"还没检测到手机。请用数据线连好电脑、解锁手机，并在手机 USB 弹窗中选择「文件传输」（无需开启 USB 调试）。"_s;
        badgePill->setBadgeState(ready ? Status::Success : (mtpInventory ? Status::Active : Status::Neutral),
                                 ready ? u"已连接"_s : u"等待手机"_s, !ready && bool(mtpInventory));
        badge->setToolTip(Qt::convertFromPlainText(statusText));
        connectTitle->setText(busyScan ? u"正在打开媒体库"_s : devices->count() && !ready ? u"选择要浏览的手机"_s : u"通过文件传输连接"_s);
        const auto p = mtpBrowse->library.inventoryProblems();
        const bool mtpWarn = !mtpInventoryError.isEmpty() || p.inaccessible || p.incompatible || p.unavailable || (ready && !showLibrary);
        const Illustration mtpArt = !mtpWarn ? Illustration::ConnectPhone
                                  : p.inaccessible ? Illustration::AuthorizeUsb
                                                   : Illustration::Disconnected;
        updateConnectIconArt(mtpWarn, mtpArt);
        showSpinner = !showLibrary && (busyScan || bool(mtpInventory));
        const Glyph fcGlyph = busyScan ? Glyph::Square : ready ? Glyph::Refresh : Glyph::Search;
        const Button fcRole = busyScan ? Button::Secondary : Button::Primary;
        firstConnectGlyph = int(fcGlyph);
        firstConnectPrimary = (fcRole == Button::Primary);
        firstConnect->setText(busyScan ? u"停止扫描"_s : ready ? u"刷新媒体库"_s : u"查找手机"_s);
        firstConnect->show();
        appearance::setButton(*firstConnect, fcRole);
        decorateRole(*firstConnect, fcGlyph, fcRole, 14);
        connectionChoices->hide(); connectUsb->hide(); devices->setVisible(devices->count() > 0);
    } else {
        libState = library ? library->state() : LibraryState{}; const auto ph = libState.phase;
        busyScan = scanning(); showLibrary = !folder.isEmpty(); statusText = library ? libraryStatus(libState) : QString{};
        if (statusText.isEmpty()) statusText = adb.active() ? u"用数据线连接手机并解锁，开启 USB 调试；如有提示，在手机上允许。"_s : u"用数据线连接手机，在手机上开启 USB 调试。"_s;
        if (library && !root.isEmpty()) {
            if (busyScan && !refreshingFolder()) statusText += u" · 已找到 视频 %1 / 图片 %2"_s.arg(library->fileCount(MediaKind::Video)).arg(library->fileCount(MediaKind::Image));
            else if (gallery->page() == Gallery::Page::Home && gallery->query().isEmpty()) statusText += u" · %1 个%2"_s.arg(library->files().size()).arg(kindLabel);
            if (libState.omitted) statusText += u" · 略过 %1 条无效或已消失的记录"_s.arg(libState.omitted);
            if (libState.waitingForTransfer) statusText += u" · 传输后继续扫描下一卷"_s;
            if (libState.staleItems) statusText += u" · %1 项待核对，暂不能入队"_s.arg(libState.staleItems);
        } else if (library && !libState.volumes.isEmpty()) {
            QStringList unread; for (const auto &v : libState.volumes) unread << displayPath(v.root.path);
            statusText += u"\n未扫描：%1"_s.arg(unread.join(u"、"_s));
        }
        const bool usbErr = library && !adb.active() && !adb.status.isEmpty() && !adb.status.startsWith(u"USB 未连接"_s) && !adb.status.startsWith(u"USB 已断开"_s);
        const bool warn = usbErr || ph == ScanPhase::Unauthorized || ph == ScanPhase::Offline || ph == ScanPhase::Disconnected || ph == ScanPhase::RootUnavailable || ph == ScanPhase::Unsupported || ph == ScanPhase::Timeout;
        const bool startingAdb = !showLibrary && !libraryFixture && adb.active() && !adb.isListening() && ph == ScanPhase::Waiting;
        const QString badgeText = startingAdb ? u"正在连接"_s : ph == ScanPhase::Unauthorized ? u"待授权"_s : ph == ScanPhase::Offline ? u"离线"_s : ph == ScanPhase::Disconnected ? u"已断开"_s : device.state == Connection::Ready ? u"已连接"_s : adb.active() ? u"等待手机"_s : u"未连接"_s;
        const Status badgeRole = warn ? Status::Warning : startingAdb ? Status::Active : device.state == Connection::Ready ? Status::Success : Status::Neutral;
        badgePill->setBadgeState(badgeRole, badgeText, startingAdb || (busyScan && !showLibrary));
        if (!showLibrary) {
            connectTitle->setText(startingAdb ? u"正在开启内置 ADB…"_s : usbErr ? u"无法连接手机"_s : device.state == Connection::Unauthorized ? u"在手机上允许 USB 调试"_s : ph == ScanPhase::ChooseDevice ? u"选择要浏览的手机"_s
                : ph == ScanPhase::Binding ? u"正在打开%1库"_s.arg(kindLabel) : ph == ScanPhase::Offline ? u"设备离线"_s : ph == ScanPhase::Disconnected ? u"手机已断开"_s
                : (ph == ScanPhase::RootUnavailable || ph == ScanPhase::Unsupported || ph == ScanPhase::Timeout) ? u"无法读取%1库"_s.arg(kindLabel) : u"连接手机"_s);
            const Illustration adbArt = !warn ? Illustration::ConnectPhone
                                      : (ph == ScanPhase::Unauthorized || device.state == Connection::Unauthorized) ? Illustration::AuthorizeUsb
                                      : Illustration::Disconnected;
            updateConnectIconArt(warn, adbArt);
            showSpinner = startingAdb || ph == ScanPhase::Binding || busyScan;
            showAuthSteps = (device.state == Connection::Unauthorized || ph == ScanPhase::Unauthorized);
        }
        if (startingAdb) statusText = u"正在启动内置 ADB 并检测 USB 调试设备（首次约需 3 秒），请稍候…"_s;
        connectionChoices->hide();
        const bool canRefAdb = library && library->canRefresh() && (libraryFixture || adb.current(device)) && !refreshingFolder() && !queuePriority && !trialPriority && !(inFolder() && (busyScan || ph == ScanPhase::Disconnected));
        const bool binding = !showLibrary && busyScan, rootRetry = !showLibrary && canRefAdb;
        const Glyph fcGlyph = binding ? Glyph::Square : rootRetry ? Glyph::Refresh : Glyph::PlugZap;
        const Button fcRole = binding ? Button::Secondary : Button::Primary;
        firstConnectGlyph = int(fcGlyph);
        firstConnectPrimary = (fcRole == Button::Primary);
        firstConnect->setText(binding ? u"停止扫描"_s : rootRetry ? u"刷新媒体库"_s : u"重试 USB"_s);
        firstConnect->setVisible(!startingAdb && (binding || rootRetry || (!libraryFixture && !adb.active() && device.state != Connection::Unauthorized)));
        appearance::setButton(*firstConnect, fcRole);
        decorateRole(*firstConnect, fcGlyph, fcRole, 14);
        connectUsb->setVisible(!libraryFixture && (adb.active() || showLibrary));
        if (usbErr && !showLibrary) statusText = adb.status;
    }

    if (deviceDivider) {
        deviceDivider->setVisible(connectionBox && (devices->isVisible() || !badge->text().isEmpty() || connectUsb->isVisible()));
    }
    if (deviceCapsule) {
        deviceCapsule->setVisible(connectionBox || devices->isVisible() || !badge->text().isEmpty() || connectUsb->isVisible());
    }
    if (connectSpinner) {
        connectSpinner->setVisible(showSpinner);
        connectSpinner->setRunning(showSpinner);
    }
    if (authGuide) authGuide->setVisible(showAuthSteps);

    const auto scoped = folderRefreshStatus(); if (!scoped.isEmpty()) statusText = scoped;
    connectHelp->setText(statusText); connectHelp->setMinimumHeight(connectHelp->heightForWidth(connectHelp->width()));
    catalogArea->setCurrentWidget(showLibrary ? static_cast<QWidget *>(gallery) : connectCard);
    const bool onMedia = showLibrary && gallery->page() != Gallery::Page::Home;
    sidebar->setVisible(onMedia); selectionBar->setVisible(onMedia); gallery->setSearchAvailable(showLibrary);
    gallery->setModeSwitchEnabled(chosenMode);
    gallery->updateState(libState, statusText, busyScan && (!refreshingFolder() || !scoped.isEmpty()), updating);
    selectMedia->setVisible(onMedia); selectMedia->setEnabled(onMedia && !updating && !gallery->videoView()->isHidden() && model.rowCount() > 0);
    devices->setToolTip(Qt::convertFromPlainText(devices->currentText()));

    reload->setEnabled(mtp ? (mtpBrowse && mtpBrowse->live() && !busyScan && !queuePriority && !trialPriority)
                           : (library && library->canRefresh() && (libraryFixture || adb.current(device)) && !refreshingFolder() && !queuePriority && !trialPriority && !(inFolder() && (busyScan || libState.phase == ScanPhase::Disconnected))));
    stop->setVisible(busyScan); stop->setEnabled(busyScan);

    const bool hasSel = mtp ? mtpPick(false).has_value() : (!updating && enqueueCount > 0 && sourceCurrent() && !(refreshingFolder() && inFolder() && gallery->parentPath() == refreshedFolder));
    if (enqueueActions) enqueueActions->setEnabled(!still && enqueueReady && hasSel);
    if (imageActions) imageActions->setEnabled(still && hasSel);
    if (!mtp && libState.phase == ScanPhase::Disconnected) chosen->setText(u"旧结果不可入队"_s);
    else if (!onMedia) chosen->setText(u"未选择%1"_s.arg(kindLabel));
    else chosen->setText(selectionSummary() + (product && !mtp && enqueueCount != selectedIds().size() ? u" · 可入队 %1"_s.arg(enqueueCount) : QString{}));

    const bool canRead = mtp ? (mtpPick(true).has_value() && !queuePriority && !trialPriority && !mtpPreviewTicket)
                             : (focused >= 0 && !queuePriority && !trialPriority && sourceCurrent() && !updating && (still ? bool(libraryMediaRead) : !libraryFixture));
    read->setEnabled(canRead && !preview.busy() && !imageTask);
    play->setEnabled(!still && canRead && !preview.playing());
    stopPreview->setEnabled(preview.busy() || preview.playing() || bool(imageTask) || bool(mtpPreviewTicket));
    stopPreview->setVisible(stopPreview->isEnabled());
}

QVector<int> Browser::selectedIds() const {
    QVector<int> ids; const auto idx = gallery->videoView()->selectionModel()->selectedIndexes(); ids.reserve(idx.size());
    for (const auto &i : idx) if (const int id = model.idAt(i.row()); id >= 0) ids << id;
    return ids;
}

QString Browser::selectionSummary() const {
    const auto ids = selectedIds(); quint64 bytes = 0; for (const int id : ids) bytes += model.entry(id).bytes();
    return u"已选 %1 项 · %2"_s.arg(ids.size()).arg(sizeLabel(bytes));
}

void Browser::syncSelection() {
    const auto ids = selectedIds(); enqueueCount = 0;
    if (product) for (const int id : ids) if (model.verdict(id) == Match::Match) ++enqueueCount;
    alarms(); emit mediaSelectionChanged();
}

void Browser::captureSelection() {
    savedSelection = selectedIds(); auto *v = gallery->videoView(); savedFocus = model.idAt(v->currentIndex().row()); savedAnchor = -1;
    if (v->verticalScrollBar()->value()) if (const auto a = v->indexAt({15, 4}); a.isValid()) { savedAnchor = model.idAt(a.row()); savedAnchorTop = v->visualRect(a).top(); }
}

void Browser::restoreSelection() {
    auto *v = gallery->videoView(); QVector<int> rows;
    for (const int id : std::as_const(savedSelection)) if (const int r = model.rowFor(id); r >= 0) rows << r;
    std::sort(rows.begin(), rows.end());
    QItemSelection ranges;
    for (qsizetype i = 0; i < rows.size();) { const auto s = i++; while (i < rows.size() && rows[i] == rows[i - 1] + 1) ++i; ranges.select(model.index(rows[s], 0), model.index(rows[i - 1], 0)); }
    v->selectionModel()->select(ranges, QItemSelectionModel::ClearAndSelect);
    if (const int c = model.rowFor(savedFocus); c >= 0) v->selectionModel()->setCurrentIndex(model.index(c, 0), QItemSelectionModel::NoUpdate);
    if (const int r = model.rowFor(savedAnchor); r >= 0) {
        const auto a = model.index(r, 0); v->scrollTo(a, QAbstractItemView::PositionAtTop);
        auto *sb = v->verticalScrollBar(); sb->setValue(sb->value() + v->visualRect(a).top() - savedAnchorTop);
    }
    resetting = restoringProjection = false; focusVideo(); syncSelection();
}

void Browser::enableQueue() { queueButton->show(); }

void Browser::setQueueBadge(int count) {
    queueButton->setText(count > 0 ? u"队列 (%1)"_s.arg(count) : u"队列"_s);
    queueButton->setToolTip(count > 0 ? u"打开压缩队列（待开始或进行中 %1 项）"_s.arg(count) : u"打开压缩队列"_s);
    queueButton->setProperty("psFilterActive", count > 0);
    decorateActive(*queueButton, Glyph::Queue, count > 0, 15);
    appearance::polishWidget(*queueButton);
}

void Browser::installProduct(QWidget *settings, QWidget *status, QPushButton *tools, QWidget *actions, QWidget *stillSettings, QWidget *stillActions) {
    product = true;
    const auto ver = QCoreApplication::applicationVersion();
    setWindowTitle(ver.isEmpty() ? u"PhoneShrink"_s : u"PhoneShrink · %1"_s.arg(ver));
    toolbarTools->addWidget(tools); setTabOrder(queueButton, tools);
    rightLayout->insertWidget(rightLayout->count() - 1, settings); videoSettings = settings;
    imageSettings = stillSettings; if (imageSettings) rightLayout->insertWidget(rightLayout->count() - 1, imageSettings);
    workspaceLayout->addWidget(status); enqueueActions = actions; selectionLayout->addWidget(actions);
    imageActions = stillActions; if (imageActions) selectionLayout->addWidget(imageActions);
    const bool still = mediaKind() == MediaKind::Image;
    settings->setVisible(!still); actions->setVisible(!still);
    if (imageSettings) imageSettings->setVisible(still);
    if (imageActions) imageActions->setVisible(still);
    enableQueue(); syncSelection();
}

void Browser::mediaReplaced(MediaKind kind, const DeviceRef &from, const FileObservation &before) { if (library) library->refreshReplaced(kind, from, before); }
const BrowseMedia *Browser::selectedVideoMetadata() const { const auto ids = selectedIds(); return mediaKind() == MediaKind::Video && ids.size() == 1 ? model.entry(ids.front()).media.get() : nullptr; }

std::optional<FileObservation> Browser::browseFocused() {
    focusVideo();
    if (isMtp() || focused < 0 || !sourceCurrent() || (library && model.updating())) return {};
    const auto &e = model.entry(focused);
    return library && !library->fresh(library->state().token, {e.file}) ? std::nullopt : std::optional{e.file};
}

void Browser::setEnqueueStatus(bool ready, const QString &reason) { enqueueReady = ready; if (enqueueActions) enqueueActions->setToolTip(reason); alarms(); }

QString Browser::defaultScratchDirectory() const {
    return runtime::canonicalLocalPath(paths.work + u"/runtime"_s);
}

QString Browser::defaultThumbnailDirectory(bool ensureExists) const {
    if (ensureExists) return runtime::canonicalLocalPath(paths.thumbnailCache());
    return runtime::canonicalLocalPath(paths.work + u"/runtime/thumbs-v1"_s);
}

QString Browser::activeScratchDirectory() const {
    return runtime::resolveWritableScratchDir(customCacheDir, defaultScratchDirectory());
}

QString Browser::activeThumbnailDirectory() const {
    if (!customCacheDir.isEmpty() && runtime::writableDirectory(customCacheDir)) {
        const QString dir = runtime::canonicalLocalPath(customCacheDir + u"/thumbs-v1"_s);
        if (QDir().mkpath(runtime::fileApiPath(dir)) && runtime::plainDirectory(dir)) return dir;
    }
    return defaultThumbnailDirectory(true);
}

void Browser::setCacheDirectories(const QString &customDir, const QStringList &knownDirs) {
    customCacheDir = runtime::canonicalLocalPath(customDir);
    extraCacheDirs.clear();
    QSet<QString> seen;
    for (const auto &raw : knownDirs) {
        const QString clean = runtime::canonicalLocalPath(raw);
        if (clean.isEmpty()) continue;
        const QString key = clean.toLower();
        if (seen.contains(key)) continue;
        seen.insert(key);
        extraCacheDirs << clean;
    }
    preview.setScratchDirectory(customCacheDir);
    if (thumbnails) thumbnails->sharedCache().setDiskDirectory(activeThumbnailDirectory());
    emit thumbnailCacheChanged();
}

QList<Browser::ThumbnailDirUsage> Browser::collectThumbnailTargets() const {
    QList<ThumbnailDirUsage> targets;
    QSet<QString> seen;
    const QString defRoot = defaultScratchDirectory();
    const QString defThumb = defaultThumbnailDirectory(false);
    auto add = [&](const QString &root, const QString &thumbDir) {
        const QString cleanThumb = runtime::canonicalLocalPath(thumbDir);
        if (cleanThumb.isEmpty()) return;
        const QString key = cleanThumb.toLower();
        if (seen.contains(key)) return;
        seen.insert(key);
        const bool isDef = cleanThumb.compare(defThumb, Qt::CaseInsensitive) == 0;
        targets.push_back({isDef ? defRoot : runtime::canonicalLocalPath(root), cleanThumb, isDef, 0, 0});
    };
    if (!customCacheDir.isEmpty())
        add(customCacheDir, customCacheDir + u"/thumbs-v1"_s);
    if (thumbnails) {
        const QString liveThumb = runtime::canonicalLocalPath(thumbnails->sharedCache().diskDirectory());
        if (!liveThumb.isEmpty()) {
            const QString liveRoot = runtime::canonicalLocalPath(QFileInfo(liveThumb).absolutePath());
            add(liveRoot, liveThumb);
        }
    }
    add(defRoot, defThumb);
    for (const auto &r : extraCacheDirs) add(r, r + u"/thumbs-v1"_s);
    return targets;
}

bool Browser::hasThumbnailsInCacheRoot(const QString &cacheRoot) const {
    const QString cleanRoot = runtime::canonicalLocalPath(cacheRoot);
    if (cleanRoot.isEmpty() || !runtime::driveOnline(cleanRoot)) return false;
    const QString thumbDir = runtime::canonicalLocalPath(cleanRoot + u"/thumbs-v1"_s);
    if (thumbnails && runtime::canonicalLocalPath(thumbnails->sharedCache().diskDirectory()).compare(thumbDir, Qt::CaseInsensitive) == 0)
        return thumbnails->sharedCache().diskUsage().count > 0;
    return ThumbnailCache::scanDirectoryUsage(thumbDir).count > 0;
}

Browser::ThumbnailCacheUsage Browser::thumbnailCacheUsage() const {
    ThumbnailCacheUsage total;
    const QString activeThumb = thumbnails ? runtime::canonicalLocalPath(thumbnails->sharedCache().diskDirectory()) : QString{};
    for (auto entry : collectThumbnailTargets()) {
        ThumbnailCache::DiskUsage du;
        if (!activeThumb.isEmpty() && activeThumb.compare(entry.thumbDir, Qt::CaseInsensitive) == 0) {
            du = thumbnails->sharedCache().diskUsage();
        } else {
            du = ThumbnailCache::scanDirectoryUsage(entry.thumbDir);
        }
        if (du.bytes > 0 || du.count > 0) {
            entry.bytes = du.bytes;
            entry.count = du.count;
            total.bytes += du.bytes;
            total.count += du.count;
            total.directories.push_back(std::move(entry));
        }
    }
    return total;
}

qint64 Browser::clearThumbnailCache() {
    qint64 freed = 0;
    const QString activeThumb = thumbnails ? runtime::canonicalLocalPath(thumbnails->sharedCache().diskDirectory()) : QString{};
    for (const auto &entry : collectThumbnailTargets()) {
        if (!activeThumb.isEmpty() && activeThumb.compare(entry.thumbDir, Qt::CaseInsensitive) == 0) {
            freed += thumbnails->sharedCache().clearDiskSync();
        } else {
            freed += ThumbnailCache::clearDirectorySync(entry.thumbDir, !entry.isDefault);
        }
    }
    emit thumbnailCacheChanged();
    return freed;
}

BrowseSelection Browser::selectedScope(int &excluded) const {
    auto ids = selectedIds(); std::sort(ids.begin(), ids.end(), [this](int a, int b) { return model.rowFor(a) < model.rowFor(b); });
    BrowseSelection scope{device, {}, mediaKind(), libraryGeneration()};
    for (const int id : ids) {
        if (model.verdict(id) != Match::Match) { ++excluded; continue; }
        const auto &e = model.entry(id); scope.files << e.file; scope.sourceFolders.insert(e.file.path, adbFolderLabel(e.file));
    }
    return scope;
}

QString Browser::adbFolderLabel(const FileObservation &f) const {
    auto label = volumeName(f.root);
    if (f.root == "/storage/emulated/0" || f.root == "/storage/self/primary") label = u"内部共享存储"_s;
    else if (library) for (const auto &v : library->state().volumes) if (v.root.path == f.root && v.root.primary) { label = u"内部共享存储"_s; break; }
    const auto rel = displayPath(f.path.mid(f.root.size() + 1));
    return displayIdentity(label + (rel.contains(u'/') ? u'/' + rel.section(u'/', 0, -2) : QString{}));
}

std::optional<BrowseSelection> Browser::focusedSelection() {
    const auto f = browseFocused(); if (!f) return {};
    BrowseSelection s{device, {*f}, mediaKind(), libraryGeneration()}; s.sourceFolders.insert(f->path, adbFolderLabel(*f)); return s;
}

std::optional<BrowseSelection> Browser::enqueueSelection() const {
    return mediaKind() == MediaKind::Video && enqueueActions && enqueueReady && !(refreshingFolder() && inFolder() && gallery->parentPath() == refreshedFolder)
        ? browseSelection() : std::nullopt;
}

std::optional<BrowseSelection> Browser::browseSelection() const {
    if (isMtp() || model.updating()) return {};
    int ex = 0; auto scope = selectedScope(ex);
    return !scope.files.isEmpty() && selectionFresh(scope, libraryGeneration()) ? std::optional{std::move(scope)} : std::nullopt;
}

bool Browser::sourceCurrent() const {
    return (libraryFixture ? (library && library->canRefresh() && device == library->selectedDevice()) : adb.current(device)) && (!library || library->state().phase != ScanPhase::Disconnected);
}

quint64 Browser::libraryGeneration() const { return library ? library->state().token.generation : 0; }

bool Browser::selectionFresh(const BrowseSelection &scope, quint64 generation) const {
    if (scope.kind != mediaKind()) return false;
    if (!library) return adb.current(scope.device);
    const auto &t = library->state().token;
    return (!(scope.generation || scope.kind == MediaKind::Image) || scope.generation == generation) &&
           scope.device == device && sourceCurrent() && generation == t.generation && library->fresh(t, scope.files);
}

const MtpDeviceRef &Browser::mtpDevice() const { static const MtpDeviceRef none; return isMtp() && mtpBrowse ? mtpBrowse->scope.device : none; }

std::optional<MtpPick> Browser::mtpPick(bool focusedOnly) const {
    if (!isMtp() || !mtpBrowse || !mtpBrowse->live() || model.updating()) return {};
    auto ids = focusedOnly ? QVector<int>{focused} : selectedIds();
    std::sort(ids.begin(), ids.end(), [this](int a, int b) { return model.rowFor(a) < model.rowFor(b); });
    MtpPick pick{mtpBrowse->scope, mediaKind(), {}};
    for (const int id : ids) if (model.rowFor(id) >= 0 && model.verdict(id) == Match::Match) {
        const auto &r = model.entry(id);
        if (r.mtp) if (auto item = mtpBrowse->entry(r.key())) pick.rows << qMakePair(r.key(), *item);
    }
    return pick.rows.isEmpty() ? std::nullopt : std::optional{std::move(pick)};
}

std::optional<PreviewCopy> Browser::completedMtpPreview(const MtpPick &pick) const {
    if (pick.kind != MediaKind::Video || pick.rows.size() != 1 || !mtpPreviewDir || !mtpPreviewSource || !mtpFresh(pick) ||
        mtpPreviewSource->scope != pick.scope || mtpPreviewSource->rows.front().first != pick.rows.front().first ||
        mtpPreviewSource->rows.front().second.view != pick.rows.front().second.view) return {};
    const auto path = mtpPreviewDir->filePath(u"media"_s);
    return QFileInfo(path).size() == qint64(pick.rows.front().second.view.bytes) ? std::optional{PreviewCopy{path, mtpPreviewDir}} : std::nullopt;
}

QString Browser::mtpFolderLabel(const QByteArray &key) const { return isMtp() && mtpBrowse ? mtpBrowse->folderLabel(key) : QString{}; }
bool Browser::mtpFresh(const MtpPick &pick) const { return isMtp() && mtpBrowse && pick.kind == mediaKind() && mtpBrowse->fresh(pick); }

void Browser::mtpMediaUpdated(MediaKind kind, const MtpDeviceRef &dev, const MtpSnapshot &before, const MtpSnapshot &after) {
    if (!isMtp() || mtpDevice() != dev) return;
    if (mtpPreviewSource && mtpPreviewSource->kind == kind && mtpPreviewSource->scope.device == dev) {
        const auto &o = mtpPreviewSource->rows.front().second.view.object;
        if (o.volumePuid == before.object.volumePuid && o.parentPuid == before.object.parentPuid && o.wpdPuid == before.object.wpdPuid) {
            closeMtpPreview(); preview.close(); updateThumbnailPriority();
        }
    }
    mtpBrowse->edited(kind, dev, before, after);
}

void Browser::closeMtpPreview() {
    ++mtpPreviewSequence; if (mtpPreviewCancel) mtpPreviewCancel->store(true); mtpPreviewCancel.reset();
    mtp::Library::cancel(std::exchange(mtpPreviewTicket, {})); mtpPreviewDir.reset(); mtpPreviewSource.reset();
}

void Browser::focusVideo() {
    const auto *sel = gallery->videoView()->selectionModel(); const auto cur = sel->currentIndex();
    int id = cur.isValid() && sel->isSelected(cur) ? model.idAt(cur.row()) : -1;
    if (id < 0 && !sel->selection().isEmpty()) id = model.idAt(sel->selection().first().top());
    if (id == focused && (id < 0 || (isMtp() ? focusedMtp == model.entry(id).mtp : focusedObservation == model.entry(id).file))) { alarms(); return; }
    closeMtpPreview(); preview.close(); closeImagePreview();
    focused = id; focusedObservation = id >= 0 && !isMtp() ? std::optional{model.entry(id).file} : std::nullopt;
    focusedMtp = id >= 0 ? model.entry(id).mtp : std::nullopt;
    const bool still = mediaKind() == MediaKind::Image;
    static_cast<PreviewFrame *>(frameView)->reset(still ? (id < 0 ? u"选择一张图片"_s : u"尚未读取图片预览"_s) : (id < 0 ? u"选择一条视频"_s : u"尚未读取完整预览"_s), still);
    pathRow->setVisible(id >= 0);
    clipStats->setVisible(id >= 0);
    if (clipStatsRow) clipStatsRow->setVisible(id >= 0);
    if (id < 0) {
        clipTitle->setFullText(u"未选择%1"_s.arg(mediaLabel(mediaKind())));
        clipPath->setFullText({});
        static_cast<MetadataTableLabel *>(clipStats)->clearEntries();
        clipMessage->clear();
    } else {
        const auto &e = model.entry(id);
        clipTitle->setFullText(displayIdentity(e.title));
        clipPath->setFullText(displayIdentity(e.pathForSearch));
        mediaFields();
        clipMessage->setText(still && gifName(e.mediaName()) ? u"GIF 只可浏览。"_s : QString{});
    }
    if (infoCard && infoCard->cardFrame()) infoCard->cardFrame()->update();
    clipMessage->setVisible(!clipMessage->text().isEmpty()); alarms(); emit focusChanged();
}

void Browser::applyImageMetadata(int rowId, BrowseMedia merged, const QString &message) {
    if (merged.codec.state != FieldState::Known && merged.dimensions.state != FieldState::Known && message.isEmpty()) return;
    if (const auto &prior = model.entry(rowId).media) {
        if (merged.dimensions.state != FieldState::Known && prior->dimensions.state == FieldState::Known) merged.dimensions = prior->dimensions;
        if (merged.captured.state != FieldState::Known && prior->captured.state == FieldState::Known) merged.captured = prior->captured;
    }
    model.applyMedia(rowId, std::move(merged)); mediaFields();
}

void Browser::readFocused(bool shouldPlay, bool explicitAction) {
    if (isMtp()) { readMtp(shouldPlay); return; }
    focusVideo();
    if (mediaKind() == MediaKind::Image) {
        if (shouldPlay || !read->isEnabled() || !browseFocused()) return;
        const auto &f = model.entry(focused).file;
        if (!ThumbTask::supports(f, MediaKind::Image, true)) {
            clipMessage->setText(f.bytes > ThumbTask::ImagePreviewBytes ? u"图片超过 64 MiB，未读取预览。"_s : u"无法读取空文件的图片预览。"_s);
            clipMessage->show(); return;
        }
        startImagePreview(); return;
    }
    if (focused < 0 || queuePriority || trialPriority || (library && (libraryFixture || !sourceCurrent() || model.updating()))) return;
    const auto e = model.entry(focused); const auto dev = device; const auto gen = libraryGeneration();
    if (explicitAction && !preview.cached(dev, e.file) && e.file.bytes > kLargePreviewConfirmBytes) {
        if (!confirm(this, u"读取视频副本"_s, u"此视频为 %1。继续将完整视频临时复制到电脑，切换视频或退出时清理副本？"_s.arg(sizeLabel(e.bytes())), u"读取副本"_s, Button::Secondary)) return;
        if (queuePriority || trialPriority || !selectionFresh({dev, {e.file}}, gen) || focused < 0 || model.entry(focused).file != e.file) return;
    }
    preview.open(dev, e.file, e.localFile, shouldPlay, explicitAction);
}

void Browser::closeImagePreview() {
    ++imageSequence;
    if (auto *task = imageTask.data()) {
        imageTask = nullptr;
        task->cancel();
    }
    updateThumbnailPriority();
    alarms();
}

void Browser::startImagePreview() {
    if (imageTask) return;
    if (mediaKind() != MediaKind::Image || !sourceCurrent() || focused < 0 || queuePriority || trialPriority || !library) { updateThumbnailPriority(); alarms(); return; }
    const auto source = model.entry(focused).file; const auto token = library->state().token; const auto serial = ++imageSequence;
    if (!library->fresh(token, {source})) { updateThumbnailPriority(); clipMessage->setText(u"图片库或源文件已变化，请重新选择后读取。"_s); clipMessage->show(); alarms(); return; }
    clipMessage->setText(u"正在读取图片预览…"_s); clipMessage->show();
    imageTask = new ThumbTask(this, paths, libraryMediaRead, device, source, [this, token, serial, source](ThumbResult r, ImagePreview still) {
        if (serial == imageSequence) imageTask = nullptr;
        if (serial == imageSequence && focused >= 0 && model.entry(focused).file == source && sourceCurrent() && library->fresh(token, {source}) && r != ThumbResult::Cancelled) {
            applyImageMetadata(focused, std::move(still.media), still.message);
            if (r == ThumbResult::Ready) { image(still.image); if (thumbnails && !still.image.isNull()) thumbnails->remember(token.device, source, still.image); }
            if (still.message.isEmpty() && r == ThumbResult::Unavailable) still.message = u"图片未能完整读取，或源文件已变化。刷新后重试。"_s;
            clipMessage->setText(still.message); clipMessage->setVisible(!still.message.isEmpty());
        }
        updateThumbnailPriority(); alarms();
    });
    updateThumbnailPriority(); alarms();
}

void Browser::readMtp(bool playAfter) {
    const auto pick = mtpPick(true); if (!pick || mtpPreviewTicket || queuePriority || trialPriority) return;
    const auto [key, item] = pick->rows.front(); const bool still = pick->kind == MediaKind::Image; const auto bytes = item.view.bytes;
    const auto showMsg = [this](const QString &t) { clipMessage->setText(t); clipMessage->setVisible(!t.isEmpty()); };
    if (!still && completedMtpPreview(*pick)) { preview.openLocal(mtpPreviewDir->filePath(u"media"_s), bytes, mtpPreviewDir, playAfter); return; }
    const bool gif = still && gifName(item.view.originalName.toUtf8());
    if (!bytes || (still && !gif && bytes > ThumbTask::ImagePreviewBytes)) { showMsg(!bytes ? u"空文件无法预览。"_s : u"图片超过 64 MiB，未读取预览。"_s); return; }
    if (!still && bytes > kLargePreviewConfirmBytes &&
        !confirm(this, u"读取完整预览"_s, u"这个视频有 %1，需要先临时复制到电脑才能播放和查看详细参数（切换视频或关闭软件后会自动清理）。"_s.arg(sizeLabel(bytes)), u"继续读取"_s, Button::Secondary)) return;
    if (queuePriority || trialPriority || mtpPreviewTicket || !mtpFresh(*pick) || focused < 0 || model.entry(focused).key() != key) return;

    const auto finishStill = [this, key, showMsg](ImagePreview d) {
        if (focused < 0 || model.entry(focused).key() != key) return;
        applyImageMetadata(focused, std::move(d.media), d.message);
        if (!d.image.isNull()) { image(d.image); mtpBrowse->rememberThumbnail(key, d.image); }
        showMsg(d.message.isEmpty() && d.image.isNull() ? u"无法预览这张图片。"_s : d.message);
    };
    const QPointer<Browser> self(this);
    if (gif) {
        const auto seq = ++mtpPreviewSequence; showMsg(u"正在读取 GIF 预览…"_s); mtpBrowse->priority(true); mtpPreviewSource = pick;
        mtpPreviewTicket = mtpBrowse->gifPreview(item, true, [self, pick = *pick, seq, showMsg, finishStill](mtp::Status st, ImagePreview d) {
            if (!self || seq != self->mtpPreviewSequence) return;
            self->mtpPreviewTicket.reset(); self->mtpPreviewSource.reset();
            if (st.ok() && self->mtpFresh(pick)) finishStill(std::move(d));
            else showMsg(st.detail.isEmpty() ? u"手机文件列表已变动，请刷新后重新选择。"_s : st.detail);
            self->updateThumbnailPriority(); self->alarms();
        });
        alarms(); return;
    }
    const QString fallback = defaultScratchDirectory();
    QString scratchDir = activeScratchDirectory();
    auto avail = runtime::availableDiskBytes(scratchDir);
    if (avail < (64LL << 20) || bytes > quint64(avail - (64LL << 20))) { showMsg(u"电脑可用空间不足，暂时无法准备预览文件。"_s); return; }
    auto owned = std::make_shared<QTemporaryDir>(scratchDir + u"/mtp-view-XXXXXX"_s);
    if (!owned->isValid() && scratchDir != fallback) {
        avail = runtime::availableDiskBytes(fallback);
        if (avail < (64LL << 20) || bytes > quint64(avail - (64LL << 20))) { showMsg(u"电脑可用空间不足，暂时无法准备预览文件。"_s); return; }
        owned = std::make_shared<QTemporaryDir>(fallback + u"/mtp-view-XXXXXX"_s);
    }
    if (!owned->isValid()) { showMsg(u"无法在电脑上创建临时预览文件，请检查磁盘权限。"_s); return; }
    const auto local = owned->filePath(u"media"_s); const auto seq = ++mtpPreviewSequence;
    showMsg(u"正在通过文件传输读取预览…"_s); mtpBrowse->priority(true); mtpPreviewSource = pick;
    mtpPreviewTicket = mtpBrowse->library.preview(pick->scope, item, local,
        [self, seq, showMsg](quint64 got, quint64 total) { if (self && seq == self->mtpPreviewSequence) showMsg(u"复制到电脑 · %1 / %2"_s.arg(sizeLabel(got), sizeLabel(total))); },
        [self, pick = *pick, seq, local, owned, playAfter, still, bytes, showMsg, finishStill](mtp::Status st) {
            if (!self || seq != self->mtpPreviewSequence) return;
            if (!self->mtpFresh(pick) || !st.ok()) {
                self->closeMtpPreview(); showMsg(st.detail.isEmpty() ? u"手机文件列表已变动，请刷新后重新选择。"_s : st.detail);
                self->updateThumbnailPriority(); self->alarms(); return;
            }
            if (!still) { self->mtpPreviewTicket.reset(); self->mtpPreviewDir = owned; self->preview.openLocal(local, bytes, owned, playAfter); return; }
            if (self->mtpPreviewCancel) self->mtpPreviewCancel->store(true);
            const auto cancel = self->mtpPreviewCancel = std::make_shared<std::atomic_bool>(false);
            auto *w = new QFutureWatcher<ImagePreview>(self);
            QObject::connect(w, &QFutureWatcher<ImagePreview>::finished, self, [self, w, cancel, seq, finishStill] {
                w->deleteLater();
                if (!self || seq != self->mtpPreviewSequence || cancel->load()) return;
                if (self->mtpPreviewCancel == cancel) self->mtpPreviewCancel.reset();
                self->mtpPreviewTicket.reset(); self->mtpPreviewSource.reset();
                finishStill(w->result()); self->updateThumbnailPriority(); self->alarms();
            });
            w->setFuture(QtConcurrent::run([owned, local, cancel] {
                if (cancel->load()) return ImagePreview{};
                QFile f(local); return decodeStillPreview(f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{}, true, cancel.get());
            }));
        });
    alarms();
}

void Browser::mediaFields() {
    if (focused < 0) return;
    const auto &e = model.entry(focused);
    const auto cell = [&](CatalogModel::Col col) { return mediaCell(e.media.get(), col); };
    auto *table = static_cast<MetadataTableLabel *>(clipStats);
    const QString sz = sizeLabel(e.bytes());
    if (mediaKind() == MediaKind::Image) {
        const auto fmt = e.media && e.media->codec.state == FieldState::Known ? cell(CatalogModel::Codec) : imageNameFormat(e.mediaName()) + u"（后缀）"_s;
        const auto dim = cell(CatalogModel::Dimensions);
        const auto cap = cell(CatalogModel::Capture);
        const QString plain = u"大小 %1 · 格式 %2\n像素尺寸 %3\n拍摄时间 %4"_s.arg(sz, fmt, dim, cap);
        table->setEntries({{u"大小"_s, sz}, {u"格式"_s, fmt}, {u"像素尺寸"_s, dim}, {u"拍摄时间"_s, cap}}, plain);
    } else if (!e.media) {
        const QString plain = u"大小 %1"_s.arg(sz);
        table->setEntries({{u"大小"_s, sz}}, plain);
    } else {
        const auto dur = cell(CatalogModel::Duration);
        const auto dim = cell(CatalogModel::Dimensions);
        const auto cod = cell(CatalogModel::Codec);
        const auto fps = cell(CatalogModel::Fps);
        const auto br = cell(CatalogModel::Bitrate);
        const auto cap = cell(CatalogModel::Capture);
        const QString plain = u"大小 %1 · 时长 %2\n分辨率 %3 · 编码 %4\n平均帧率 %5 · 总码率 %6\n拍摄时间 %7"_s
            .arg(sz, dur, dim, cod, fps, br, cap);
        table->setEntries({{u"大小"_s, sz}, {u"时长"_s, dur}, {u"分辨率"_s, dim}, {u"编码"_s, cod},
                           {u"帧率"_s, fps}, {u"码率"_s, br}, {u"拍摄时间"_s, cap}}, plain);
    }
    if (infoCard && infoCard->cardFrame()) infoCard->cardFrame()->update();
}

void Browser::image(const QImage &frame) { static_cast<PreviewFrame *>(frameView)->setFrame(frame); }
}
