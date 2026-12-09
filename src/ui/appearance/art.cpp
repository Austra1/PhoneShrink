#include "ui/appearance/art.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"

#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>
#include <QVariantAnimation>

namespace phoneshrink::appearance {

void paintFolderIcon(QPainter &painter, const QRectF &rect) {
    paintFolderIcon(painter, rect, isDarkTheme(), usesSystemPalette());
}

void paintFolderIcon(QPainter &p, const QRectF &rect, bool darkMode, bool highContrast) {
    if (rect.width() <= 1.0 || rect.height() <= 1.0) return;

    // Fit a 48x38 folder aspect cleanly centered inside rect
    const qreal aspect = 48.0 / 38.0;
    qreal w = rect.width();
    qreal h = w / aspect;
    if (h > rect.height()) {
        h = rect.height();
        w = h * aspect;
    }
    const QRectF box(rect.center().x() - w * 0.5, rect.center().y() - h * 0.5, w, h);
    const qreal sx = w / 48.0;
    const qreal sy = h / 38.0;

    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    p.translate(box.topLeft());
    p.scale(sx, sy);

    if (highContrast) {
        const auto &t = tokens();
        QPainterPath back;
        back.moveTo(4, 3);
        back.lineTo(17, 3);
        back.quadTo(19.5, 3, 21, 5.2);
        back.lineTo(23, 8);
        back.lineTo(44, 8);
        back.quadTo(46, 8, 46, 10.5);
        back.lineTo(46, 33);
        back.quadTo(46, 36, 43, 36);
        back.lineTo(5, 36);
        back.quadTo(2, 36, 2, 33);
        back.lineTo(2, 5.5);
        back.quadTo(2, 3, 4, 3);
        p.setPen(QPen(t.textPrimary, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.setBrush(Qt::NoBrush);
        p.drawPath(back);
        p.drawLine(QPointF(2.5, 13.5), QPointF(45.5, 13.5));
        p.restore();
        return;
    }

    // Soft grounding shadow
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 0, 0, darkMode ? 55 : 22));
    p.drawRoundedRect(QRectF(4.0, 33.5, 40.0, 4.0), 2.0, 2.0);

    // Back tab layer (deeper PhoneShrink cobalt blue)
    QPainterPath backPath;
    backPath.moveTo(5.5, 2.5);
    backPath.lineTo(16.5, 2.5);
    backPath.quadTo(19.5, 2.5, 21.2, 5.0);
    backPath.lineTo(23.2, 7.8);
    backPath.lineTo(42.5, 7.8);
    backPath.quadTo(45.5, 7.8, 45.5, 10.8);
    backPath.lineTo(45.5, 32.0);
    backPath.quadTo(45.5, 35.0, 42.5, 35.0);
    backPath.lineTo(5.5, 35.0);
    backPath.quadTo(2.5, 35.0, 2.5, 32.0);
    backPath.lineTo(2.5, 5.5);
    backPath.quadTo(2.5, 2.5, 5.5, 2.5);

    QLinearGradient backGrad(0, 2.5, 0, 22.0);
    if (darkMode) {
        backGrad.setColorAt(0.0, QColor("#1D62C2"));
        backGrad.setColorAt(1.0, QColor("#12448F"));
    } else {
        backGrad.setColorAt(0.0, QColor("#247AF0"));
        backGrad.setColorAt(1.0, QColor("#125CC7"));
    }
    p.setBrush(backGrad);
    p.setPen(QPen(darkMode ? QColor(255, 255, 255, 26) : QColor("#0E4FA8"), 0.7));
    p.drawPath(backPath);

    // Subtle paper peek line between back tab and front pocket
    p.setPen(Qt::NoPen);
    p.setBrush(darkMode ? QColor(220, 236, 255, 46) : QColor(255, 255, 255, 145));
    p.drawRoundedRect(QRectF(5.5, 9.6, 37.0, 2.4), 1.2, 1.2);

    // Front bright pocket layer
    QPainterPath frontPath;
    frontPath.addRoundedRect(QRectF(2.0, 11.4, 44.0, 24.4), 3.6, 3.6);
    QLinearGradient frontGrad(0, 11.4, 0, 35.8);
    if (darkMode) {
        frontGrad.setColorAt(0.0, QColor("#3E92FA"));
        frontGrad.setColorAt(0.55, QColor("#2274DF"));
        frontGrad.setColorAt(1.0, QColor("#1757B5"));
    } else {
        frontGrad.setColorAt(0.0, QColor("#5DB0FF"));
        frontGrad.setColorAt(0.55, QColor("#2584F7"));
        frontGrad.setColorAt(1.0, QColor("#0F66DB"));
    }
    p.setBrush(frontGrad);
    p.setPen(QPen(darkMode ? QColor(12, 34, 72, 130) : QColor(8, 72, 168, 95), 0.75));
    p.drawPath(frontPath);

    // 1px glass top edge highlight on front pocket
    p.save();
    p.setClipPath(frontPath);
    p.setPen(QPen(QColor(255, 255, 255, darkMode ? 88 : 138), 1.1));
    p.drawLine(QPointF(4.0, 12.1), QPointF(44.0, 12.1));

    // Gentle bottom inner depth rim
    p.setPen(QPen(QColor(0, 24, 72, darkMode ? 90 : 52), 1.0));
    p.drawLine(QPointF(4.0, 35.1), QPointF(44.0, 35.1));
    p.restore();

    p.restore();
}

void paintIllustration(QPainter &p, const QRectF &rect, Illustration kind) {
    const qreal side = qMin(rect.width(), rect.height());
    if (side <= 4.0) return;

    const auto &t = tokens();
    const QRectF box(rect.center().x() - side * 0.5, rect.center().y() - side * 0.5, side, side);

    QColor primary = t.accent;
    QColor surface = t.activeSurface;
    Glyph mainGlyph = Glyph::Phone;
    Glyph badgeGlyph = Glyph::Usb;
    bool hasBadge = false;

    switch (kind) {
    case Illustration::ConnectPhone:
        primary = t.accent;
        surface = t.activeSurface;
        mainGlyph = Glyph::Phone;
        badgeGlyph = Glyph::Usb;
        hasBadge = true;
        break;
    case Illustration::AuthorizeUsb:
        primary = t.warningInk;
        surface = t.warningSurface;
        mainGlyph = Glyph::ShieldCheck;
        badgeGlyph = Glyph::PlugZap;
        hasBadge = true;
        break;
    case Illustration::Disconnected:
        primary = t.warningInk;
        surface = t.warningSurface;
        mainGlyph = Glyph::Unplug;
        hasBadge = false;
        break;
    case Illustration::EmptyFolder:
        primary = t.textSecondary;
        surface = t.wellBg;
        mainGlyph = Glyph::FolderOpen;
        hasBadge = false;
        break;
    case Illustration::EmptySearch:
        primary = t.textSecondary;
        surface = t.wellBg;
        mainGlyph = Glyph::Search;
        hasBadge = false;
        break;
    case Illustration::Transfer:
        primary = t.accent;
        surface = t.activeSurface;
        mainGlyph = Glyph::Download;
        hasBadge = false;
        break;
    }

    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);

    if (t.highContrast) {
        p.setPen(QPen(t.textPrimary, 1.5));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(box.adjusted(2, 2, -2, -2));
        paintGlyph(p, box.adjusted(side * 0.24, side * 0.24, -side * 0.24, -side * 0.24), mainGlyph, t.textPrimary);
        p.restore();
        return;
    }

    // Outer soft concentric halo ring
    QColor outerHalo = surface;
    outerHalo.setAlphaF(t.dark ? 0.55 : 0.72);
    p.setPen(Qt::NoPen);
    p.setBrush(outerHalo);
    p.drawEllipse(box);

    // Inner elevated circular disc
    const QRectF inner = box.adjusted(side * 0.11, side * 0.11, -side * 0.11, -side * 0.11);
    QRadialGradient radGrad(inner.center() - QPointF(0, inner.height() * 0.18), inner.width() * 0.75);
    radGrad.setColorAt(0.0, t.cardBg);
    radGrad.setColorAt(1.0, surface);
    QColor rim = primary;
    rim.setAlpha(t.dark ? 78 : 52);
    p.setPen(QPen(rim, 1.0));
    p.setBrush(radGrad);
    p.drawEllipse(inner);

    // Center duotone hero glyph
    QColor wash = primary;
    wash.setAlphaF(t.dark ? 0.20 : 0.14);
    const QRectF glyphR = box.adjusted(side * 0.27, side * 0.27, -side * 0.27, -side * 0.27);
    paintGlyphDuotone(p, glyphR, mainGlyph, primary, wash);

    // Optional corner micro-badge
    if (hasBadge) {
        const qreal bs = side * 0.30;
        const QRectF badgeR(box.right() - bs - side * 0.04, box.bottom() - bs - side * 0.04, bs, bs);
        p.setPen(QPen(t.cardHairline, 1.0));
        p.setBrush(t.cardBg);
        p.drawEllipse(badgeR);
        const qreal pad = bs * 0.22;
        paintGlyph(p, badgeR.adjusted(pad, pad, -pad, -pad), badgeGlyph, primary);
    }

    p.restore();
}

void paintSpinner(QPainter &p, const QRectF &rect, qreal angleDeg, const QColor &ink) {
    const qreal side = qMin(rect.width(), rect.height());
    if (side <= 4.0) return;

    const auto &t = tokens();
    const QColor stroke = ink.isValid() ? ink : t.accent;
    const qreal penW = qBound(1.6, side * 0.11, 3.0);
    const QRectF arcR(rect.center().x() - side * 0.5 + penW,
                      rect.center().y() - side * 0.5 + penW,
                      side - penW * 2.0,
                      side - penW * 2.0);

    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);

    // Subtle full ring track
    QColor track = stroke;
    track.setAlphaF(t.highContrast ? 0.35 : 0.18);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(track, penW, Qt::SolidLine, Qt::RoundCap));
    p.drawEllipse(arcR);

    // Sweeping crisp arc
    p.setPen(QPen(stroke, penW, Qt::SolidLine, Qt::RoundCap));
    const int start16 = qRound((90.0 - angleDeg) * 16.0);
    p.drawArc(arcR, start16, -230 * 16);
    p.restore();
}

Spinner::Spinner(int diameter, QWidget *parent) : QWidget(parent), diameter_(qMax(12, diameter)) {
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setFixedSize(diameter_, diameter_);
    connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this]() { update(); });
}

void Spinner::setRunning(bool running) {
    if (running_ == running) return;
    running_ = running;
    syncAnimation();
    update();
}

bool Spinner::isRunning() const { return running_; }

void Spinner::setColor(const QColor &ink) {
    customInk_ = ink;
    update();
}

QSize Spinner::sizeHint() const { return QSize(diameter_, diameter_); }
QSize Spinner::minimumSizeHint() const { return QSize(diameter_, diameter_); }

void Spinner::showEvent(QShowEvent *event) {
    QWidget::showEvent(event);
    syncAnimation();
}

void Spinner::hideEvent(QHideEvent *event) {
    QWidget::hideEvent(event);
    syncAnimation();
}

void Spinner::syncAnimation() {
    const bool want = running_ && isVisible() && !isReducedMotion();
    if (!want) {
        if (anim_) anim_->stop();
        return;
    }
    if (!anim_) {
        anim_ = new QVariantAnimation(this);
        anim_->setStartValue(0.0);
        anim_->setEndValue(360.0);
        anim_->setDuration(900);
        anim_->setLoopCount(-1);
        connect(anim_, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) {
            angle_ = v.toReal();
            update();
        });
    }
    if (anim_->state() != QAbstractAnimation::Running) anim_->start();
}

void Spinner::paintEvent(QPaintEvent *) {
    QPainter p(this);
    paintSpinner(p, rect(), angle_, customInk_);
}

} // namespace phoneshrink::appearance
