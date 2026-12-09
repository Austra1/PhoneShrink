#include "ui/appearance/icons.h"
#include "ui/appearance/glyph_data.inl"
#include "ui/appearance/theme.h"

#include <QIconEngine>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <cmath>

namespace phoneshrink::appearance {
namespace {

static_assert(kGlyphCount == detail::kGlyphCount, "Glyph enum count must match glyph_data.inl");

QPainterPath buildGlyphPath(Glyph glyph) {
    const int idx = static_cast<int>(glyph);
    if (idx < 0 || idx >= detail::kGlyphCount) return {};
    const auto &entry = detail::kGlyphTable[idx];
    QPainterPath path;
    int ci = entry.coordOffset;
    for (int i = 0; i < entry.opCount; ++i) {
        const auto op = detail::kGlyphOps[entry.opOffset + i];
        switch (op) {
        case detail::kOpMove: {
            const float x = detail::kGlyphCoords[ci++];
            const float y = detail::kGlyphCoords[ci++];
            path.moveTo(x, y);
            break;
        }
        case detail::kOpLine: {
            const float x = detail::kGlyphCoords[ci++];
            const float y = detail::kGlyphCoords[ci++];
            path.lineTo(x, y);
            break;
        }
        case detail::kOpCubic: {
            const float c1x = detail::kGlyphCoords[ci++];
            const float c1y = detail::kGlyphCoords[ci++];
            const float c2x = detail::kGlyphCoords[ci++];
            const float c2y = detail::kGlyphCoords[ci++];
            const float x = detail::kGlyphCoords[ci++];
            const float y = detail::kGlyphCoords[ci++];
            path.cubicTo(c1x, c1y, c2x, c2y, x, y);
            break;
        }
        case detail::kOpClose:
            path.closeSubpath();
            break;
        case detail::kOpEllipse: {
            const float cx = detail::kGlyphCoords[ci++];
            const float cy = detail::kGlyphCoords[ci++];
            const float rx = detail::kGlyphCoords[ci++];
            const float ry = detail::kGlyphCoords[ci++];
            path.addEllipse(QPointF(cx, cy), rx, ry);
            break;
        }
        case detail::kOpRoundRect: {
            const float x = detail::kGlyphCoords[ci++];
            const float y = detail::kGlyphCoords[ci++];
            const float w = detail::kGlyphCoords[ci++];
            const float h = detail::kGlyphCoords[ci++];
            const float rx = detail::kGlyphCoords[ci++];
            const float ry = detail::kGlyphCoords[ci++];
            path.addRoundedRect(QRectF(x, y, w, h), rx, ry);
            break;
        }
        default:
            break;
        }
    }
    return path;
}

const QPainterPath &cachedPath(Glyph glyph) {
    static const QPainterPath cache[kGlyphCount] = {
        buildGlyphPath(static_cast<Glyph>(0)),  buildGlyphPath(static_cast<Glyph>(1)),
        buildGlyphPath(static_cast<Glyph>(2)),  buildGlyphPath(static_cast<Glyph>(3)),
        buildGlyphPath(static_cast<Glyph>(4)),  buildGlyphPath(static_cast<Glyph>(5)),
        buildGlyphPath(static_cast<Glyph>(6)),  buildGlyphPath(static_cast<Glyph>(7)),
        buildGlyphPath(static_cast<Glyph>(8)),  buildGlyphPath(static_cast<Glyph>(9)),
        buildGlyphPath(static_cast<Glyph>(10)), buildGlyphPath(static_cast<Glyph>(11)),
        buildGlyphPath(static_cast<Glyph>(12)), buildGlyphPath(static_cast<Glyph>(13)),
        buildGlyphPath(static_cast<Glyph>(14)), buildGlyphPath(static_cast<Glyph>(15)),
        buildGlyphPath(static_cast<Glyph>(16)), buildGlyphPath(static_cast<Glyph>(17)),
        buildGlyphPath(static_cast<Glyph>(18)), buildGlyphPath(static_cast<Glyph>(19)),
        buildGlyphPath(static_cast<Glyph>(20)), buildGlyphPath(static_cast<Glyph>(21)),
        buildGlyphPath(static_cast<Glyph>(22)), buildGlyphPath(static_cast<Glyph>(23)),
        buildGlyphPath(static_cast<Glyph>(24)), buildGlyphPath(static_cast<Glyph>(25)),
        buildGlyphPath(static_cast<Glyph>(26)), buildGlyphPath(static_cast<Glyph>(27)),
        buildGlyphPath(static_cast<Glyph>(28)), buildGlyphPath(static_cast<Glyph>(29)),
        buildGlyphPath(static_cast<Glyph>(30)), buildGlyphPath(static_cast<Glyph>(31)),
        buildGlyphPath(static_cast<Glyph>(32)), buildGlyphPath(static_cast<Glyph>(33)),
        buildGlyphPath(static_cast<Glyph>(34)), buildGlyphPath(static_cast<Glyph>(35)),
        buildGlyphPath(static_cast<Glyph>(36)), buildGlyphPath(static_cast<Glyph>(37)),
        buildGlyphPath(static_cast<Glyph>(38)), buildGlyphPath(static_cast<Glyph>(39)),
        buildGlyphPath(static_cast<Glyph>(40)), buildGlyphPath(static_cast<Glyph>(41)),
        buildGlyphPath(static_cast<Glyph>(42)), buildGlyphPath(static_cast<Glyph>(43)),
        buildGlyphPath(static_cast<Glyph>(44)), buildGlyphPath(static_cast<Glyph>(45)),
        buildGlyphPath(static_cast<Glyph>(46)), buildGlyphPath(static_cast<Glyph>(47)),
        buildGlyphPath(static_cast<Glyph>(48)), buildGlyphPath(static_cast<Glyph>(49)),
        buildGlyphPath(static_cast<Glyph>(50)), buildGlyphPath(static_cast<Glyph>(51)),
        buildGlyphPath(static_cast<Glyph>(52)), buildGlyphPath(static_cast<Glyph>(53)),
        buildGlyphPath(static_cast<Glyph>(54)), buildGlyphPath(static_cast<Glyph>(55)),
        buildGlyphPath(static_cast<Glyph>(56)), buildGlyphPath(static_cast<Glyph>(57)),
    };
    const int idx = static_cast<int>(glyph);
    if (idx < 0 || idx >= kGlyphCount) return cache[0];
    return cache[idx];
}

// Optical stroke width in 24-unit coordinate space per Doc 01 §4.1:
// 16px -> ~1.58px rendered, 20px -> ~1.75px rendered, 24px -> ~1.90px rendered.
qreal opticalStrokeWidth24(qreal renderedSize) {
    if (renderedSize <= 0.1) return 1.9;
    qreal targetPx = 1.9;
    if (renderedSize <= 16.0) {
        targetPx = 1.45 + (renderedSize / 16.0) * 0.15;
    } else if (renderedSize <= 20.0) {
        targetPx = 1.60 + ((renderedSize - 16.0) / 4.0) * 0.15;
    } else if (renderedSize <= 24.0) {
        targetPx = 1.75 + ((renderedSize - 20.0) / 4.0) * 0.15;
    } else {
        targetPx = 1.90 * (renderedSize / 24.0);
    }
    const qreal scale = renderedSize / 24.0;
    return qBound(1.55, targetPx / scale, 2.35);
}

enum class InkRole { Auto, Fixed, Accent, Muted };

class GlyphEngine final : public QIconEngine {
public:
    GlyphEngine(Glyph glyph, QColor ink, InkRole role = InkRole::Auto, bool duotone = false, QColor fill = {})
        : glyph(glyph), ink(std::move(ink)), role(role), duotone(duotone), fill(std::move(fill)) {}

    QIconEngine *clone() const override {
        return new GlyphEngine(glyph, ink, role, duotone, fill);
    }

    void paint(QPainter *p, const QRect &rect, QIcon::Mode mode, QIcon::State) override {
        const auto &t = tokens();
        QColor stroke;
        if (mode == QIcon::Disabled) {
            stroke = t.disabledText;
        } else if (role == InkRole::Fixed && ink.isValid()) {
            stroke = ink;
        } else if (mode == QIcon::Selected && role == InkRole::Auto) {
            stroke = t.selectionText;
        } else if (role == InkRole::Accent) {
            stroke = t.accent;
        } else if (role == InkRole::Muted) {
            stroke = t.textSecondary;
        } else {
            stroke = ink.isValid() ? ink : t.textPrimary;
        }

        if (duotone && !usesSystemPalette() && mode != QIcon::Disabled) {
            QColor wash = fill.isValid() ? fill : stroke;
            if (!fill.isValid()) wash.setAlphaF(t.dark ? 0.20 : 0.14);
            paintGlyphDuotone(*p, rect, glyph, stroke, wash);
        } else {
            paintGlyph(*p, rect, glyph, stroke);
        }
    }

    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State state) override {
        return scaledPixmap(size, mode, state, 1.0);
    }

    QPixmap scaledPixmap(const QSize &size, QIcon::Mode mode, QIcon::State state, qreal dpr) override {
        const qreal safeDpr = dpr > 0.0 ? dpr : 1.0;
        QPixmap result(QSize(qMax(1, qRound(size.width() * safeDpr)), qMax(1, qRound(size.height() * safeDpr))));
        result.setDevicePixelRatio(safeDpr);
        result.fill(Qt::transparent);
        QPainter p(&result);
        paint(&p, QRect(QPoint(), size), mode, state);
        return result;
    }

private:
    Glyph glyph;
    QColor ink;
    InkRole role;
    bool duotone;
    QColor fill;
};

} // namespace

void paintGlyph(QPainter &painter, const QRectF &rect, Glyph glyph, const QColor &ink) {
    const qreal side = qMin(rect.width(), rect.height());
    if (side <= 0.0) return;
    const qreal scale = side / 24.0;

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.translate(rect.center());
    painter.scale(scale, scale);
    painter.translate(-12.0, -12.0);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(ink, opticalStrokeWidth24(side), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.drawPath(cachedPath(glyph));
    painter.restore();
}

void paintGlyphDuotone(QPainter &painter, const QRectF &rect, Glyph glyph, const QColor &ink, const QColor &accentFill) {
    const qreal side = qMin(rect.width(), rect.height());
    if (side <= 0.0) return;
    const qreal scale = side / 24.0;
    const QPainterPath &path = cachedPath(glyph);

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.translate(rect.center());
    painter.scale(scale, scale);
    painter.translate(-12.0, -12.0);

    if (!usesSystemPalette() && accentFill.isValid() && accentFill.alpha() > 0) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(accentFill);
        painter.drawPath(path);
    }

    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(ink, opticalStrokeWidth24(side), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.drawPath(path);
    painter.restore();
}

QIcon icon(Glyph glyph, const QColor &ink) {
    return QIcon(new GlyphEngine(glyph, ink, ink.isValid() ? InkRole::Fixed : InkRole::Auto));
}

QIcon duotoneIcon(Glyph glyph, const QColor &ink, const QColor &accentFill) {
    return QIcon(new GlyphEngine(glyph, ink, ink.isValid() ? InkRole::Fixed : InkRole::Auto, true, accentFill));
}

QIcon accentIcon(Glyph glyph) {
    return QIcon(new GlyphEngine(glyph, {}, InkRole::Accent));
}

QIcon mutedIcon(Glyph glyph) {
    return QIcon(new GlyphEngine(glyph, {}, InkRole::Muted));
}

} // namespace phoneshrink::appearance
