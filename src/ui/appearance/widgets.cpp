#include "ui/appearance/widgets.h"

#include <QApplication>
#include <QEvent>
#include <QGraphicsOpacityEffect>
#include <QLocale>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QTimer>
#include <QVariantAnimation>
#include <cmath>

namespace phoneshrink::appearance {
namespace {

using namespace Qt::StringLiterals;

inline qreal snapPx(qreal v, qreal dpr) {
    if (dpr <= 0.0) dpr = 1.0;
    return (std::floor(v * dpr) + 0.5) / dpr;
}

} // namespace

// ============================================================================
// SettingsCard
// ============================================================================
class SettingsCard::CardSurface final : public QWidget {
public:
    explicit CardSurface(QWidget *parent) : QWidget(parent) {
        layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
    }

    QVBoxLayout *layout = nullptr;

protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = tokens();
        const qreal dpr = devicePixelRatioF() > 0 ? devicePixelRatioF() : 1.0;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
        if (!t.highContrast && !t.dark) {
            p.setPen(Qt::NoPen);
            p.setBrush(t.bottomShadow);
            p.drawRoundedRect(r.translated(0, 0.8), metric::cardRadius, metric::cardRadius);
        }

        p.setPen(QPen(t.highContrast ? palette().color(QPalette::Mid) : t.cardHairline, 1.0));
        p.setBrush(t.highContrast ? palette().color(QPalette::Base) : t.cardBg);
        p.drawRoundedRect(r, metric::cardRadius, metric::cardRadius);

        if (!t.highContrast && t.dark) {
            QPainterPath clip;
            clip.addRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), metric::cardRadius, metric::cardRadius);
            p.setClipPath(clip);
            p.setPen(QPen(t.topHighlight, 1.0));
            p.drawLine(QPointF(r.left() + 4, r.top() + 1.0), QPointF(r.right() - 4, r.top() + 1.0));
            p.setClipping(false);
        }

        // Draw 14px-left-indented 1px hairline dividers between consecutive visible rows
        QVector<QWidget *> visibleRows;
        for (int i = 0; i < layout->count(); ++i) {
            if (auto *w = layout->itemAt(i)->widget(); w && !w->isHidden()) {
                visibleRows.push_back(w);
            }
        }
        if (visibleRows.size() > 1) {
            p.setRenderHint(QPainter::Antialiasing, false);
            p.setPen(QPen(t.highContrast ? palette().color(QPalette::Mid) : t.cardHairline, 1.0));
            for (int i = 0; i + 1 < visibleRows.size(); ++i) {
                const QRect rowR = visibleRows[i]->geometry();
                const qreal y = snapPx(rowR.bottom() + 0.5, dpr);
                p.drawLine(QPointF(14.0, y), QPointF(width() - 1.0, y));
            }
        }
    }
};

SettingsCard::SettingsCard(const QString &headerTitle, QWidget *parent) : QWidget(parent) {
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(6);

    headerLabel_ = new QLabel(headerTitle, this);
    headerLabel_->setTextFormat(Qt::PlainText);
    setType(*headerLabel_, Type::Detail);
    QFont hf = headerLabel_->font();
    hf.setWeight(QFont::DemiBold);
    headerLabel_->setFont(hf);
    headerLabel_->setContentsMargins(4, 0, 4, 0);
    headerLabel_->setVisible(!headerTitle.isEmpty());
    outer->addWidget(headerLabel_);

    surface_ = new CardSurface(this);
    outer->addWidget(surface_);

    footerLabel_ = new QLabel(this);
    footerLabel_->setTextFormat(Qt::PlainText);
    footerLabel_->setWordWrap(true);
    setType(*footerLabel_, Type::Detail);
    footerLabel_->setContentsMargins(4, 0, 4, 0);
    footerLabel_->hide();
    outer->addWidget(footerLabel_);

    connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this]() {
        if (surface_) surface_->update();
        if (headerLabel_) setMuted(*headerLabel_, true);
        if (footerLabel_) setMuted(*footerLabel_, true);
    });
}

void SettingsCard::setHeaderTitle(const QString &title) {
    headerLabel_->setText(title);
    headerLabel_->setVisible(!title.isEmpty());
}

void SettingsCard::setFooterText(const QString &text) {
    footerLabel_->setText(text);
    footerLabel_->setVisible(!text.isEmpty());
}

void SettingsCard::setRowPadding(int horizontal, int vertical) {
    hPad_ = qMax(0, horizontal);
    vPad_ = qMax(0, vertical);
}

QWidget *SettingsCard::addRow(const QString &label, QWidget *control, const QString &subtitle) {
    auto *left = new QWidget(surface_);
    auto *lv = new QVBoxLayout(left);
    lv->setContentsMargins(0, 0, 0, 0);
    lv->setSpacing(2);

    auto *lbl = new QLabel(label, left);
    lbl->setTextFormat(Qt::PlainText);
    setType(*lbl, Type::Body);
    lv->addWidget(lbl);

    if (!subtitle.isEmpty()) {
        auto *sub = new QLabel(subtitle, left);
        sub->setTextFormat(Qt::PlainText);
        sub->setWordWrap(true);
        setType(*sub, Type::Detail);
        lv->addWidget(sub);
    }
    return addRow(left, control);
}

QWidget *SettingsCard::addRow(QWidget *leftWidget, QWidget *rightWidget) {
    auto *row = new QWidget(surface_);
    auto *hl = new QHBoxLayout(row);
    hl->setContentsMargins(hPad_, vPad_, hPad_, vPad_);
    hl->setSpacing(12);
    if (leftWidget) {
        leftWidget->setParent(row);
        hl->addWidget(leftWidget, 1);
    }
    if (rightWidget) {
        rightWidget->setParent(row);
        hl->addWidget(rightWidget, 0, Qt::AlignRight | Qt::AlignVCenter);
    }
    surface_->layout->addWidget(row);
    surface_->update();
    return row;
}

QWidget *SettingsCard::addFullRow(QWidget *widget) {
    auto *row = new QWidget(surface_);
    auto *hl = new QHBoxLayout(row);
    hl->setContentsMargins(hPad_, vPad_, hPad_, vPad_);
    hl->setSpacing(8);
    if (widget) {
        widget->setParent(row);
        hl->addWidget(widget, 1);
    }
    surface_->layout->addWidget(row);
    surface_->update();
    return row;
}

QWidget *SettingsCard::cardFrame() const { return surface_; }
QVBoxLayout *SettingsCard::rowsLayout() const { return surface_->layout; }
int SettingsCard::rowCount() const { return surface_->layout->count(); }

// ============================================================================
// StatusDot
// ============================================================================
StatusDot::StatusDot(Status status, QWidget *parent) : QWidget(parent), status_(status) {
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this]() { update(); });
}

void StatusDot::setStatus(Status status) {
    if (status_ == status) return;
    status_ = status;
    updateAnimation();
    update();
}

Status StatusDot::status() const { return status_; }

void StatusDot::setPulsing(bool pulsing) {
    if (pulsing_ == pulsing) return;
    pulsing_ = pulsing;
    updateAnimation();
    update();
}

bool StatusDot::isPulsing() const { return pulsing_; }
QSize StatusDot::sizeHint() const { return QSize(12, 12); }
QSize StatusDot::minimumSizeHint() const { return QSize(10, 10); }

void StatusDot::updateAnimation() {
    const bool want = pulsing_ && !isReducedMotion();
    if (!want) {
        if (pulseAnim_) pulseAnim_->stop();
        pulsePhase_ = 0.0;
        return;
    }
    if (!pulseAnim_) {
        pulseAnim_ = new QVariantAnimation(this);
        pulseAnim_->setStartValue(0.0);
        pulseAnim_->setEndValue(1.0);
        pulseAnim_->setDuration(1400);
        pulseAnim_->setLoopCount(-1);
        connect(pulseAnim_, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
            pulsePhase_ = v.toReal();
            update();
        });
    }
    if (pulseAnim_->state() != QAbstractAnimation::Running) pulseAnim_->start();
}

void StatusDot::paintEvent(QPaintEvent *) {
    const auto st = statusColors(status_);
    const QColor dotColor = usesSystemPalette() ? palette().color(QPalette::WindowText) : st.ink;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QPointF c(width() * 0.5, height() * 0.5);

    if (pulsing_ && !isReducedMotion() && !usesSystemPalette()) {
        const qreal haloR = 3.5 + 2.5 * pulsePhase_;
        QColor halo = dotColor;
        halo.setAlphaF((1.0 - pulsePhase_) * 0.35);
        p.setPen(Qt::NoPen);
        p.setBrush(halo);
        p.drawEllipse(c, haloR, haloR);
    }

    p.setPen(Qt::NoPen);
    p.setBrush(dotColor);
    p.drawEllipse(c, 3.5, 3.5);
}

// ============================================================================
// StatusBadge
// ============================================================================
StatusBadge::StatusBadge(const QString &text, Status status, QWidget *parent)
    : QWidget(parent), status_(status), text_(text) {
    setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    setFont(appearance::font(Type::Caption, this->font()));
    setTabularNumbers(*this);
    connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this]() { update(); });
}

void StatusBadge::setStatus(Status status, const QString &text) {
    status_ = status;
    if (!text.isEmpty() || text_.isEmpty()) text_ = text;
    updateAnimation();
    updateGeometry();
    update();
}

void StatusBadge::setText(const QString &text) {
    if (text_ == text) return;
    text_ = text;
    updateGeometry();
    update();
}

void StatusBadge::setPulsing(bool pulsing) {
    if (pulsing_ == pulsing) return;
    pulsing_ = pulsing;
    updateAnimation();
    update();
}

Status StatusBadge::status() const { return status_; }
QString StatusBadge::text() const { return text_; }

QSize StatusBadge::sizeHint() const {
    const QFontMetrics fm(font());
    const int textW = text_.isEmpty() ? 0 : fm.horizontalAdvance(text_);
    const int w = 9 + 6 + (textW > 0 ? 6 + textW : 0) + 9;
    return QSize(qMax(24, w), 22);
}

QSize StatusBadge::minimumSizeHint() const { return sizeHint(); }

void StatusBadge::updateAnimation() {
    const bool want = pulsing_ && !isReducedMotion();
    if (!want) {
        if (pulseAnim_) pulseAnim_->stop();
        pulsePhase_ = 0.0;
        return;
    }
    if (!pulseAnim_) {
        pulseAnim_ = new QVariantAnimation(this);
        pulseAnim_->setStartValue(0.0);
        pulseAnim_->setEndValue(1.0);
        pulseAnim_->setDuration(1400);
        pulseAnim_->setLoopCount(-1);
        connect(pulseAnim_, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
            pulsePhase_ = v.toReal();
            update();
        });
    }
    if (pulseAnim_->state() != QAbstractAnimation::Running) pulseAnim_->start();
}

void StatusBadge::paintEvent(QPaintEvent *) {
    const auto &t = tokens();
    const auto st = statusColors(status_);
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
    if (pulsing_ && !isReducedMotion() && !t.highContrast) {
        QColor halo = st.ink;
        halo.setAlphaF((1.0 - pulsePhase_) * 0.35);
        p.setPen(Qt::NoPen);
        p.setBrush(halo);
        p.drawEllipse(dotC, 3.0 + 2.5 * pulsePhase_, 3.0 + 2.5 * pulsePhase_);
    }
    p.setPen(Qt::NoPen);
    p.setBrush(st.ink);
    p.drawEllipse(dotC, 3.0, 3.0);

    if (!text_.isEmpty()) {
        p.setPen(st.ink);
        p.setFont(font());
        p.drawText(QRectF(dotC.x() + 7.5, r.top(), r.right() - dotC.x() - 14.0, r.height()),
                   Qt::AlignVCenter | Qt::AlignLeft, text_);
    }
}

// ============================================================================
// SegmentedGroup
// ============================================================================
SegmentedGroup::SegmentedGroup(QWidget *parent) : QFrame(parent) {
    setFrameShape(QFrame::NoFrame);
    setFixedHeight(metric::segmentedHeight);
    setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    setProperty("psNoDrag", true);

    layout_ = new QHBoxLayout(this);
    layout_->setContentsMargins(2, 2, 2, 2);
    layout_->setSpacing(0);

    connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this]() { update(); });
}

void SegmentedGroup::addButton(QPushButton *button) {
    if (!button) return;
    button->setParent(this);
    button->setProperty("psSegmentItem", true);
    button->setProperty("psNoDrag", true);
    button->setFlat(true);
    button->setAutoDefault(false);
    button->setFixedHeight(metric::segmentedHeight - 4);
    polishWidget(*button);
    button->installEventFilter(this);

    buttons_.push_back(button);
    layout_->addWidget(button);

    connect(button, &QPushButton::toggled, this, [this](bool) { syncActiveIndicator(true); });
    connect(button, &QPushButton::clicked, this, [this, button]() {
        if (!button->isCheckable()) explicitActive_ = button;
        syncActiveIndicator(true);
    });
    syncActiveIndicator(false);
}

void SegmentedGroup::setActiveButton(QPushButton *button) {
    explicitActive_ = button;
    syncActiveIndicator(true);
}

QPushButton *SegmentedGroup::activeButton() const { return resolveActive(); }
const QVector<QPointer<QPushButton>> &SegmentedGroup::buttons() const { return buttons_; }

QPushButton *SegmentedGroup::resolveActive() const {
    for (const auto &b : buttons_) {
        if (b && !b->isHidden() && b->isChecked()) return b.data();
    }
    if (explicitActive_ && !explicitActive_->isHidden()) return explicitActive_.data();
    return nullptr;
}

void SegmentedGroup::syncActiveIndicator(bool animate) {
    QPushButton *act = resolveActive();
    if (!act) {
        pillRect_ = QRectF();
        update();
        return;
    }
    const QRectF target(act->geometry());
    const int dur = animate ? animDuration(155) : 0;
    if (dur <= 0 || pillRect_.isNull()) {
        if (slideAnim_) slideAnim_->stop();
        pillRect_ = target;
        update();
        return;
    }
    if (!slideAnim_) {
        slideAnim_ = new QVariantAnimation(this);
        slideAnim_->setEasingCurve(QEasingCurve::OutCubic);
        connect(slideAnim_, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
            pillRect_ = v.toRectF();
            update();
        });
    }
    slideAnim_->stop();
    slideAnim_->setDuration(dur);
    slideAnim_->setStartValue(pillRect_);
    slideAnim_->setEndValue(target);
    slideAnim_->start();
}

void SegmentedGroup::resizeEvent(QResizeEvent *event) {
    QFrame::resizeEvent(event);
    syncActiveIndicator(false);
}

bool SegmentedGroup::eventFilter(QObject *watched, QEvent *event) {
    if (event && (event->type() == QEvent::Move || event->type() == QEvent::Resize || event->type() == QEvent::Show)) {
        syncActiveIndicator(false);
    }
    return QFrame::eventFilter(watched, event);
}

void SegmentedGroup::paintEvent(QPaintEvent *) {
    const auto &t = tokens();
    const qreal dpr = devicePixelRatioF() > 0 ? devicePixelRatioF() : 1.0;
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    p.setPen(QPen(t.highContrast ? palette().color(QPalette::Mid)
                                 : (t.dark ? QColor(255, 255, 255, 16) : QColor(0, 0, 0, 14)), 1.0));
    p.setBrush(t.highContrast ? palette().color(QPalette::Window) : t.segmentedTrack);
    p.drawRoundedRect(r, 7.0, 7.0);

    QPushButton *act = resolveActive();
    QVector<QPushButton *> vis;
    for (const auto &b : buttons_) {
        if (b && !b->isHidden()) vis.push_back(b.data());
    }
    if (vis.size() > 1) {
        p.setRenderHint(QPainter::Antialiasing, false);
        p.setPen(QPen(t.hairline, 1.0));
        for (int i = 0; i + 1 < vis.size(); ++i) {
            if (vis[i] == act || vis[i + 1] == act) continue;
            const qreal x = snapPx(vis[i]->geometry().right() + 0.5, dpr);
            const qreal cy = height() * 0.5;
            p.drawLine(QPointF(x, cy - 6.0), QPointF(x, cy + 6.0));
        }
        p.setRenderHint(QPainter::Antialiasing, true);
    }

    if (act && !pillRect_.isNull()) {
        const QRectF pill = pillRect_.adjusted(0.5, 0.5, -0.5, -0.5);
        if (!t.highContrast && !t.dark) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0, 0, 0, 22));
            p.drawRoundedRect(pill.translated(0, 0.8), 5.0, 5.0);
        }
        p.setPen(QPen(t.highContrast ? palette().color(QPalette::Highlight)
                                     : (t.dark ? QColor(255, 255, 255, 24) : QColor(0, 0, 0, 16)), 1.0));
        p.setBrush(t.highContrast ? palette().color(QPalette::Highlight) : t.segmentedActive);
        p.drawRoundedRect(pill, 5.0, 5.0);
        if (!t.highContrast && t.dark) {
            p.setPen(QPen(t.topHighlight, 1.0));
            p.drawLine(QPointF(pill.left() + 4, pill.top() + 0.8), QPointF(pill.right() - 4, pill.top() + 0.8));
        }
    }
}

// ============================================================================
// CalloutBanner
// ============================================================================
namespace {
class BannerGlyphWidget final : public QWidget {
public:
    explicit BannerGlyphWidget(QWidget *parent) : QWidget(parent) {
        setFixedSize(16, 16);
    }
    void set(Glyph g, QColor col) {
        glyph_ = g;
        color_ = col;
        update();
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        paintGlyph(p, rect(), glyph_, color_);
    }
private:
    Glyph glyph_ = Glyph::Info;
    QColor color_;
};
} // namespace

CalloutBanner::CalloutBanner(const QString &text, Status status, QWidget *parent)
    : QFrame(parent), status_(status) {
    setFrameShape(QFrame::NoFrame);
    layout_ = new QHBoxLayout(this);
    layout_->setContentsMargins(12, 9, 12, 9);
    layout_->setSpacing(8);

    iconHost_ = new BannerGlyphWidget(this);
    layout_->addWidget(iconHost_, 0, Qt::AlignTop);

    textLabel_ = new QLabel(text, this);
    textLabel_->setTextFormat(Qt::PlainText);
    textLabel_->setWordWrap(true);
    textLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    setType(*textLabel_, Type::Detail);
    layout_->addWidget(textLabel_, 1);

    refreshVisuals();
    connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this]() { refreshVisuals(); });
}

void CalloutBanner::setStatus(Status status) {
    if (status_ == status) return;
    status_ = status;
    refreshVisuals();
}

void CalloutBanner::setText(const QString &text) { textLabel_->setText(text); }

void CalloutBanner::setGlyph(Glyph glyph) {
    hasCustomGlyph_ = true;
    customGlyph_ = glyph;
    refreshVisuals();
}

void CalloutBanner::clearCustomGlyph() {
    hasCustomGlyph_ = false;
    refreshVisuals();
}

void CalloutBanner::setTrailingWidget(QWidget *widget) {
    if (trailing_) {
        layout_->removeWidget(trailing_);
        trailing_->setParent(nullptr);
    }
    trailing_ = widget;
    if (widget) {
        widget->setParent(this);
        layout_->addWidget(widget, 0, Qt::AlignRight | Qt::AlignVCenter);
    }
}

Status CalloutBanner::status() const { return status_; }
QString CalloutBanner::text() const { return textLabel_->text(); }
QLabel *CalloutBanner::label() const { return textLabel_; }

Glyph CalloutBanner::effectiveGlyph() const {
    if (hasCustomGlyph_) return customGlyph_;
    switch (status_) {
    case Status::Success: return Glyph::CheckCircle;
    case Status::Warning: return Glyph::Warning;
    case Status::Danger: return Glyph::AlertCircle;
    case Status::Active:
    case Status::Neutral:
    default: return Glyph::Info;
    }
}

void CalloutBanner::refreshVisuals() {
    const auto st = statusColors(status_);
    auto pal = textLabel_->palette();
    pal.setColor(QPalette::WindowText, st.ink);
    textLabel_->setPalette(pal);
    static_cast<BannerGlyphWidget *>(iconHost_)->set(effectiveGlyph(), st.ink);
    update();
}

void CalloutBanner::paintEvent(QPaintEvent *) {
    const auto &t = tokens();
    const auto st = statusColors(status_);
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    if (t.highContrast) {
        p.setPen(QPen(palette().color(QPalette::WindowText), 1.0));
        p.setBrush(palette().color(QPalette::Window));
    } else {
        QColor border = st.ink;
        border.setAlpha(t.dark ? 68 : 42);
        p.setPen(QPen(border, 1.0));
        p.setBrush(st.surface);
    }
    p.drawRoundedRect(r, metric::mediaRadius, metric::mediaRadius);
}

// ============================================================================
// DisclosureSection
// ============================================================================
DisclosureSection::DisclosureSection(const QString &title, QWidget *parent) : QWidget(parent) {
    rootLayout_ = new QVBoxLayout(this);
    rootLayout_->setContentsMargins(0, 0, 0, 0);
    rootLayout_->setSpacing(8);

    headerBtn_ = new QPushButton(title, this);
    headerBtn_->setCheckable(true);
    headerBtn_->setChecked(false);
    headerBtn_->setAutoDefault(false);
    setButton(*headerBtn_, Button::Quiet);
    headerBtn_->setIconSize(QSize(14, 14));
    updateChevron();
    rootLayout_->addWidget(headerBtn_, 0, Qt::AlignLeft);

    connect(headerBtn_, &QPushButton::toggled, this, [this](bool on) {
        setExpanded(on);
    });
    connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this]() {
        updateChevron();
    });
}

QPushButton *DisclosureSection::toggleButton() const { return headerBtn_; }
void DisclosureSection::setTitle(const QString &title) { headerBtn_->setText(title); }

void DisclosureSection::setContent(QWidget *content) {
    if (content_ && content_ != content) {
        rootLayout_->removeWidget(content_);
    }
    content_ = content;
    if (content_) {
        content_->setParent(this);
        content_->setVisible(expanded_);
        rootLayout_->addWidget(content_);
    }
}

QWidget *DisclosureSection::content() const { return content_; }

void DisclosureSection::setExpanded(bool expanded) {
    if (expanded_ == expanded && headerBtn_->isChecked() == expanded) return;
    expanded_ = expanded;
    if (headerBtn_->isChecked() != expanded) headerBtn_->setChecked(expanded);
    if (content_) content_->setVisible(expanded);
    updateChevron();
    emit toggled(expanded);
}

bool DisclosureSection::isExpanded() const { return expanded_; }

void DisclosureSection::updateChevron() {
    headerBtn_->setIcon(mutedIcon(expanded_ ? Glyph::ChevronDown : Glyph::ChevronRight));
}

// ============================================================================
// StorageBar
// ============================================================================
StorageBar::StorageBar(QWidget *parent) : QWidget(parent) {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setFont(appearance::font(Type::Detail, this->font()));
    setTabularNumbers(*this);
    connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this]() { update(); });
}

void StorageBar::setSegments(const QVector<Segment> &segments, qint64 totalBytes) {
    segments_ = segments;
    qint64 sum = 0;
    for (const auto &s : segments_) sum += qMax<qint64>(0, s.bytes);
    totalBytes_ = totalBytes > sum ? totalBytes : sum;
    updateGeometry();
    update();
}

const QVector<StorageBar::Segment> &StorageBar::segments() const { return segments_; }
qint64 StorageBar::totalBytes() const { return totalBytes_; }

void StorageBar::setLegendVisible(bool visible) {
    if (showLegend_ == visible) return;
    showLegend_ = visible;
    updateGeometry();
    update();
}

bool StorageBar::isLegendVisible() const { return showLegend_; }

QSize StorageBar::sizeHint() const {
    return QSize(320, showLegend_ ? 40 : 14);
}

QSize StorageBar::minimumSizeHint() const {
    return QSize(160, showLegend_ ? 38 : 12);
}

QString StorageBar::formatBytes(qint64 bytes) {
    if (bytes <= 0) return u"0 B"_s;
    static const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = double(bytes);
    int u = 0;
    while (v >= 1024.0 && u < 4) {
        v /= 1024.0;
        ++u;
    }
    return u == 0 ? QString::number(bytes) + u" B"_s
                  : QString::number(v, 'f', v >= 100.0 ? 0 : 1) + u" "_s + QLatin1String(units[u]);
}

void StorageBar::paintEvent(QPaintEvent *) {
    const auto &t = tokens();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const qreal barH = 10.0;
    const QRectF track(0.5, 2.0, qMax(10.0, width() - 1.0), barH);
    const qreal rad = barH * 0.5;

    // Track background
    p.setPen(QPen(t.highContrast ? palette().color(QPalette::WindowText) : t.hairline, 1.0));
    p.setBrush(t.highContrast ? palette().color(QPalette::Window) : t.wellBg);
    p.drawRoundedRect(track, rad, rad);

    // Draw proportional segments clipped to pill track
    if (totalBytes_ > 0 && !segments_.isEmpty()) {
        QPainterPath clip;
        clip.addRoundedRect(track.adjusted(0.5, 0.5, -0.5, -0.5), rad, rad);
        p.save();
        p.setClipPath(clip);

        const qreal gap = 1.5;
        qreal x = track.left();
        int nonZeroCount = 0;
        for (const auto &s : segments_) if (s.bytes > 0) ++nonZeroCount;
        const qreal availW = qMax(0.0, track.width() - qMax(0, nonZeroCount - 1) * gap);

        static const Qt::BrushStyle hcPatterns[] = {
            Qt::SolidPattern, Qt::Dense3Pattern, Qt::BDiagPattern, Qt::HorPattern
        };
        int idx = 0;
        for (const auto &s : segments_) {
            if (s.bytes <= 0) { ++idx; continue; }
            const qreal rawW = availW * (qreal(s.bytes) / qreal(totalBytes_));
            const qreal segW = qMax(4.0, rawW);
            const QRectF segR(x, track.top(), qMin(segW, track.right() - x), track.height());
            if (segR.width() > 0.5) {
                p.setPen(Qt::NoPen);
                if (t.highContrast) {
                    p.setBrush(QBrush(palette().color(QPalette::Highlight), hcPatterns[idx % 4]));
                } else {
                    p.setBrush(s.color.isValid() ? s.color : t.accent);
                }
                p.drawRect(segR);
            }
            x += segW + gap;
            ++idx;
        }
        p.restore();
    }

    if (!showLegend_ || segments_.isEmpty()) return;

    // Color-dot legend below track
    p.setFont(font());
    const QFontMetrics fm(font());
    qreal lx = 2.0;
    const qreal ly = track.bottom() + 10.0;
    for (const auto &s : segments_) {
        const QString itemText = s.detail.isEmpty()
            ? (s.label + u" "_s + formatBytes(s.bytes))
            : (s.label + u" "_s + s.detail);
        const int tw = fm.horizontalAdvance(itemText);
        if (lx + 14.0 + tw > width() && lx > 4.0) break;

        p.setPen(Qt::NoPen);
        p.setBrush(t.highContrast ? palette().color(QPalette::Highlight)
                                  : (s.color.isValid() ? s.color : t.accent));
        p.drawEllipse(QPointF(lx + 4.0, ly + fm.height() * 0.5 - 1.0), 3.5, 3.5);

        p.setPen(t.textSecondary);
        p.drawText(QRectF(lx + 12.0, ly - 1.0, tw + 4.0, fm.height() + 2.0),
                   Qt::AlignVCenter | Qt::AlignLeft, itemText);
        lx += 12.0 + tw + 14.0;
    }
}

// ============================================================================
// ToastChip
// ============================================================================
ToastChip::ToastChip(const QString &text, Status status, QWidget *parent)
    : QWidget(parent, Qt::ToolTip | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint),
      text_(text), status_(status) {
    setAttribute(Qt::WA_ShowWithoutActivating, true);
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_DeleteOnClose, true);
    setFont(appearance::font(Type::Detail, this->font()));

    const QFontMetrics fm(font());
    const int w = 10 + 14 + 6 + fm.horizontalAdvance(text_) + 12;
    resize(qMax(64, w), 28);
}

ToastChip *ToastChip::showNear(QWidget *anchor, const QString &text, Status status, int durationMs) {
    if (!anchor || text.isEmpty()) return nullptr;
    auto *chip = new ToastChip(text, status, anchor->window());

    const QPoint globalPos = anchor->mapToGlobal(QPoint(anchor->width() / 2 - chip->width() / 2, -chip->height() - 6));
    QPoint clamped = globalPos;
    if (auto *scr = anchor->screen()) {
        const QRect avail = scr->availableGeometry();
        clamped.setX(qBound(avail.left() + 8, clamped.x(), avail.right() - chip->width() - 8));
        if (clamped.y() < avail.top() + 8) {
            clamped.setY(anchor->mapToGlobal(QPoint(0, anchor->height() + 6)).y());
        }
    }
    chip->move(clamped);
    chip->show();

    const int fadeMs = animDuration(160);
    if (fadeMs <= 0) {
        QTimer::singleShot(qMax(100, durationMs), chip, &QWidget::close);
        return chip;
    }

    auto *fx = new QGraphicsOpacityEffect(chip);
    chip->setGraphicsEffect(fx);
    fx->setOpacity(0.0);

    auto *fadeIn = new QVariantAnimation(chip);
    fadeIn->setDuration(fadeMs);
    fadeIn->setStartValue(0.0);
    fadeIn->setEndValue(1.0);
    fadeIn->setEasingCurve(QEasingCurve::OutCubic);
    QObject::connect(fadeIn, &QVariantAnimation::valueChanged, fx, [fx](const QVariant &v) {
        fx->setOpacity(v.toReal());
    });
    fadeIn->start();

    QTimer::singleShot(qMax(300, durationMs), chip, [chip, fx, fadeMs]() {
        auto *fadeOut = new QVariantAnimation(chip);
        fadeOut->setDuration(fadeMs);
        fadeOut->setStartValue(1.0);
        fadeOut->setEndValue(0.0);
        fadeOut->setEasingCurve(QEasingCurve::InCubic);
        QObject::connect(fadeOut, &QVariantAnimation::valueChanged, fx, [fx](const QVariant &v) {
            fx->setOpacity(v.toReal());
        });
        QObject::connect(fadeOut, &QVariantAnimation::finished, chip, &QWidget::close);
        fadeOut->start();
    });
    return chip;
}

void ToastChip::paintEvent(QPaintEvent *) {
    const auto &t = tokens();
    const auto st = statusColors(status_);
    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    const qreal rad = r.height() * 0.5;

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(QPen(t.highContrast ? palette().color(QPalette::WindowText) : t.popoverBorder, 1.0));
    p.setBrush(t.highContrast ? palette().color(QPalette::Window) : t.popoverBg);
    p.drawRoundedRect(r, rad, rad);

    const Glyph g = status_ == Status::Success ? Glyph::CheckCircle
                  : status_ == Status::Warning ? Glyph::Warning
                  : status_ == Status::Danger  ? Glyph::AlertCircle
                                               : Glyph::Info;
    paintGlyph(p, QRectF(r.left() + 9.0, r.center().y() - 7.0, 14.0, 14.0), g, st.ink);

    p.setFont(font());
    p.setPen(t.textPrimary);
    p.drawText(QRectF(r.left() + 28.0, r.top(), r.width() - 36.0, r.height()),
               Qt::AlignVCenter | Qt::AlignLeft, text_);
}

// ============================================================================
// ElidedLabel
// ============================================================================
ElidedLabel::ElidedLabel(const QString &text, Qt::TextElideMode mode, QWidget *parent)
    : QLabel(parent), fullText_(text), mode_(mode) {
    setTextFormat(Qt::PlainText);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    QLabel::setText(text);
    updateElidedTooltip();
}

void ElidedLabel::setElideMode(Qt::TextElideMode mode) {
    if (mode_ == mode) return;
    mode_ = mode;
    updateElidedTooltip();
    update();
}

Qt::TextElideMode ElidedLabel::elideMode() const { return mode_; }

void ElidedLabel::setFullText(const QString &text) {
    if (fullText_ == text) return;
    fullText_ = text;
    QLabel::setText(text);
    updateElidedTooltip();
    updateGeometry();
    update();
}

QString ElidedLabel::fullText() const { return fullText_; }

QSize ElidedLabel::minimumSizeHint() const {
    return QSize(16, fontMetrics().height() + 2);
}

QSize ElidedLabel::sizeHint() const {
    return QSize(fontMetrics().horizontalAdvance(fullText_) + 4, fontMetrics().height() + 2);
}

void ElidedLabel::resizeEvent(QResizeEvent *event) {
    QLabel::resizeEvent(event);
    updateElidedTooltip();
}

void ElidedLabel::updateElidedTooltip() {
    const int avail = qMax(0, contentsRect().width());
    if (avail > 0 && fontMetrics().horizontalAdvance(fullText_) > avail) {
        if (toolTip().isEmpty() || toolTip() == fullText_) setToolTip(fullText_);
    } else if (toolTip() == fullText_) {
        setToolTip(QString());
    }
}

void ElidedLabel::paintEvent(QPaintEvent *) {
    QPainter p(this);
    const QRect r = contentsRect();
    const QString elided = fontMetrics().elidedText(fullText_, mode_, r.width());
    p.setFont(font());
    p.setPen(palette().color(isEnabled() ? QPalette::Active : QPalette::Disabled, foregroundRole()));
    p.drawText(r, int(alignment()), elided);
}

} // namespace phoneshrink::appearance
