#pragma once

#include <QColor>
#include <QRectF>
#include <QWidget>

class QPainter;
class QVariantAnimation;

namespace phoneshrink::appearance {

enum class Illustration {
    ConnectPhone,
    AuthorizeUsb,
    Disconnected,
    EmptyFolder,
    EmptySearch,
    Transfer,
};

// Layered cobalt-blue folder art (Doc 01 §4.2 #2); degrades cleanly in Dark & High Contrast modes.
void paintFolderIcon(QPainter &painter, const QRectF &rect);
void paintFolderIcon(QPainter &painter, const QRectF &rect, bool darkMode, bool highContrast);

// Two-tone geometric badge illustration (ideal at 48-84px) for welcome, auth, disconnect & empty states.
void paintIllustration(QPainter &painter, const QRectF &rect, Illustration kind);

// Crisp circular arc loading spinner renderer.
void paintSpinner(QPainter &painter, const QRectF &rect, qreal angleDeg, const QColor &ink = {});

// Reusable animated circular loading indicator (static in offscreen / reduced motion).
class Spinner final : public QWidget {
    Q_OBJECT
public:
    explicit Spinner(int diameter = 20, QWidget *parent = nullptr);

    void setRunning(bool running);
    bool isRunning() const;
    void setColor(const QColor &ink);

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    void syncAnimation();
    int diameter_ = 20;
    bool running_ = true;
    qreal angle_ = 0.0;
    QColor customInk_;
    QVariantAnimation *anim_ = nullptr;
};

} // namespace phoneshrink::appearance
