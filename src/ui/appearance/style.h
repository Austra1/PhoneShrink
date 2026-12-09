#pragma once

#include <QHash>
#include <QProxyStyle>

class QTimer;
class QVariantAnimation;
class QWidget;

namespace phoneshrink::appearance {

class RefinedStyle final : public QProxyStyle {
    Q_OBJECT
public:
    RefinedStyle();
    ~RefinedStyle() override;

    void polish(QWidget *widget) override;
    void unpolish(QWidget *widget) override;

    void drawPrimitive(PrimitiveElement element, const QStyleOption *option,
                       QPainter *painter, const QWidget *widget = nullptr) const override;
    void drawControl(ControlElement element, const QStyleOption *option,
                     QPainter *painter, const QWidget *widget = nullptr) const override;
    void drawComplexControl(ComplexControl control, const QStyleOptionComplex *option,
                            QPainter *painter, const QWidget *widget = nullptr) const override;

    int pixelMetric(PixelMetric metric, const QStyleOption *option = nullptr,
                    const QWidget *widget = nullptr) const override;
    QSize sizeFromContents(ContentsType type, const QStyleOption *option,
                           const QSize &size, const QWidget *widget = nullptr) const override;
    QRect subElementRect(SubElement element, const QStyleOption *option,
                         const QWidget *widget = nullptr) const override;
    QRect subControlRect(ComplexControl control, const QStyleOptionComplex *option,
                         SubControl subControl, const QWidget *widget = nullptr) const override;
    int styleHint(StyleHint hint, const QStyleOption *option = nullptr,
                  const QWidget *widget = nullptr, QStyleHintReturn *returnData = nullptr) const override;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct AnimState {
        qreal value = 0.0;
        qreal target = 0.0;
        QVariantAnimation *anim = nullptr;
    };

    qreal animatedValue(const QWidget *widget, const char *key, qreal target, int durationMs) const;
    void ensureBusyTicker(const QWidget *bar) const;
    void paintFocusHalo(QPainter *p, const QRectF &rect, qreal radius, bool insideOnly = false) const;

    mutable QHash<const QWidget *, QHash<QByteArray, AnimState>> anims_;
    mutable QHash<const QWidget *, bool> busyBars_;
    mutable QTimer *busyTimer_ = nullptr;
    mutable qreal busyPhase_ = 0.0;
};

} // namespace phoneshrink::appearance
