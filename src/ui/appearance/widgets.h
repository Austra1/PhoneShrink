#pragma once

#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"

#include <QColor>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QVBoxLayout>
#include <QVector>
#include <QWidget>

class QVariantAnimation;

namespace phoneshrink::appearance {

// 1. Inset grouped settings card (10px radius, cardBg, 1px hairline, auto 14px-indented row dividers).
class SettingsCard : public QWidget {
    Q_OBJECT
public:
    explicit SettingsCard(const QString &headerTitle = {}, QWidget *parent = nullptr);

    void setHeaderTitle(const QString &title);
    void setFooterText(const QString &text);
    void setRowPadding(int horizontal, int vertical);

    // Adds a standard "Label [+ optional subtitle] ... [Control]" row inside the card.
    QWidget *addRow(const QString &label, QWidget *control, const QString &subtitle = {});
    // Adds a custom two-column row inside the card.
    QWidget *addRow(QWidget *leftWidget, QWidget *rightWidget);
    // Adds a full-width widget row inside the card.
    QWidget *addFullRow(QWidget *widget);

    QWidget *cardFrame() const;
    QVBoxLayout *rowsLayout() const;
    int rowCount() const;

private:
    class CardSurface;
    QLabel *headerLabel_ = nullptr;
    CardSurface *surface_ = nullptr;
    QLabel *footerLabel_ = nullptr;
    int hPad_ = 14;
    int vPad_ = 10;
};

// 2. Tiny 7px/8px semantic status dot with optional gentle pulse on Active.
class StatusDot : public QWidget {
    Q_OBJECT
public:
    explicit StatusDot(Status status = Status::Neutral, QWidget *parent = nullptr);

    void setStatus(Status status);
    Status status() const;
    void setPulsing(bool pulsing);
    bool isPulsing() const;

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    void updateAnimation();
    Status status_ = Status::Neutral;
    bool pulsing_ = false;
    qreal pulsePhase_ = 0.0;
    QVariantAnimation *pulseAnim_ = nullptr;
};

// 3. 22px semantic status pill badge (6px dot + short text, tabular figures).
class StatusBadge : public QWidget {
    Q_OBJECT
public:
    explicit StatusBadge(const QString &text = {}, Status status = Status::Neutral, QWidget *parent = nullptr);

    void setStatus(Status status, const QString &text = {});
    void setText(const QString &text);
    void setPulsing(bool pulsing);

    Status status() const;
    QString text() const;

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    void updateAnimation();
    Status status_ = Status::Neutral;
    QString text_;
    bool pulsing_ = false;
    qreal pulsePhase_ = 0.0;
    QVariantAnimation *pulseAnim_ = nullptr;
};

// 4. Capsule segmented controller wrapping existing QPushButtons without altering their base class or objectName.
class SegmentedGroup : public QFrame {
    Q_OBJECT
public:
    explicit SegmentedGroup(QWidget *parent = nullptr);

    void addButton(QPushButton *button);
    void setActiveButton(QPushButton *button);
    QPushButton *activeButton() const;
    const QVector<QPointer<QPushButton>> &buttons() const;

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void syncActiveIndicator(bool animate);
    QPushButton *resolveActive() const;

    QHBoxLayout *layout_ = nullptr;
    QVector<QPointer<QPushButton>> buttons_;
    QPointer<QPushButton> explicitActive_;
    QRectF pillRect_;
    QVariantAnimation *slideAnim_ = nullptr;
};

// 5. Semantic callout banner (8px rounded soft surface + left Glyph icon + wrapping text).
class CalloutBanner : public QFrame {
    Q_OBJECT
public:
    explicit CalloutBanner(const QString &text = {}, Status status = Status::Neutral, QWidget *parent = nullptr);

    void setStatus(Status status);
    void setText(const QString &text);
    void setGlyph(Glyph glyph);
    void clearCustomGlyph();
    void setTrailingWidget(QWidget *widget);

    Status status() const;
    QString text() const;
    QLabel *label() const;

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    void refreshVisuals();
    Glyph effectiveGlyph() const;

    Status status_ = Status::Neutral;
    bool hasCustomGlyph_ = false;
    Glyph customGlyph_ = Glyph::Info;
    QHBoxLayout *layout_ = nullptr;
    QWidget *iconHost_ = nullptr;
    QLabel *textLabel_ = nullptr;
    QPointer<QWidget> trailing_;
};

// 6. Smooth collapsible disclosure section (preserves QPushButton header for objectName binding).
class DisclosureSection : public QWidget {
    Q_OBJECT
public:
    explicit DisclosureSection(const QString &title = {}, QWidget *parent = nullptr);

    QPushButton *toggleButton() const;
    void setTitle(const QString &title);
    void setContent(QWidget *content);
    QWidget *content() const;

    void setExpanded(bool expanded);
    bool isExpanded() const;

signals:
    void toggled(bool expanded);

private:
    void updateChevron();
    QPushButton *headerBtn_ = nullptr;
    QVBoxLayout *rootLayout_ = nullptr;
    QPointer<QWidget> content_;
    bool expanded_ = false;
};

// 7. Multi-segment visual storage capacity bar + tabular color-dot legend.
class StorageBar : public QWidget {
    Q_OBJECT
public:
    struct Segment {
        QString label;
        qint64 bytes = 0;
        QColor color;
        QString detail;
    };

    explicit StorageBar(QWidget *parent = nullptr);

    void setSegments(const QVector<Segment> &segments, qint64 totalBytes = 0);
    const QVector<Segment> &segments() const;
    qint64 totalBytes() const;
    void setLegendVisible(bool visible);
    bool isLegendVisible() const;

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    static QString formatBytes(qint64 bytes);
    QVector<Segment> segments_;
    qint64 totalBytes_ = 0;
    bool showLegend_ = true;
};

// 8. Transient floating feedback pill (e.g. "已复制") shown beside an anchor widget.
class ToastChip : public QWidget {
    Q_OBJECT
public:
    static ToastChip *showNear(QWidget *anchor, const QString &text,
                               Status status = Status::Success, int durationMs = 1400);

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    ToastChip(const QString &text, Status status, QWidget *parent);
    QString text_;
    Status status_ = Status::Success;
};

// 9. Single-line eliding label that never inflates status-bar minimum widths.
class ElidedLabel : public QLabel {
    Q_OBJECT
public:
    explicit ElidedLabel(const QString &text = {}, Qt::TextElideMode mode = Qt::ElideRight, QWidget *parent = nullptr);

    void setElideMode(Qt::TextElideMode mode);
    Qt::TextElideMode elideMode() const;
    void setFullText(const QString &text);
    QString fullText() const;

    QSize minimumSizeHint() const override;
    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
    void updateElidedTooltip();
    QString fullText_;
    Qt::TextElideMode mode_ = Qt::ElideRight;
};

} // namespace phoneshrink::appearance
