#pragma once

#include <QHBoxLayout>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QVBoxLayout>
#include <QWidget>

namespace phoneshrink::appearance {

// Integrated Windows 10/11 DWM titlebar with native top-right [─ □ ×] caption buttons,
// Win11 rounded corners, optional Mica backdrop, Aero Snap, Win11 Snap Layouts (HTMAXBUTTON),
// and automatic bypass in QT_QPA_PLATFORM=offscreen and High Contrast (usesSystemPalette()).
class WindowChrome final : public QObject {
    Q_OBJECT
public:
    enum class Kind {
        MainWindow,      // 50px height, Min + Max + Close
        SecondaryWindow, // 46px height, Min + Max + Close (Queue, Video Trial)
        Dialog,          // 42px height, Close only by default
    };

    struct Options {
        Kind kind = Kind::MainWindow;
        bool showIcon = true;
        bool showTitle = true;
        bool minimizable = true;
        bool maximizable = true;
        int height = 0; // 0 = auto from kind (50 / 46 / 42)
    };

    // Attach integrated chrome to any QMainWindow or QDialog (owned by window).
    // On QMainWindow, automatically installs titleBar() as menuWidget().
    // On QDialog, call insertIntoLayout(rootLayout) or add titleBar() at top of root layout.
    static WindowChrome *attach(QWidget *window);
    static WindowChrome *attach(QWidget *window, const Options &options);
    static WindowChrome *forWindow(const QWidget *window);

    ~WindowChrome() override;

    QWidget *titleBar() const;
    // Content host between top-left [Icon + Title] and top-right [─ □ ×].
    QWidget *contentHost() const;
    QHBoxLayout *contentLayout() const;

    // Convenience for QDialog: inserts titleBar() at index 0 of rootLayout and removes top margin.
    void insertIntoLayout(QVBoxLayout *rootLayout);

    void setTitle(const QString &title);
    void setSubtitle(const QString &subtitle);
    void setIconVisible(bool visible);
    void setTitleVisible(bool visible);
    void setBottomBorderVisible(bool visible);
    void setDragExcluded(QWidget *widget, bool excluded = true);

    bool isCustomChromeActive() const;
    void syncDwm();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    explicit WindowChrome(QWidget *window, const Options &options);
    void registerNative();
    void unregisterNative();
    void updateWindowState();
    void updateThemeVisuals();
    void updateActiveState(bool active);
    void updateVisibilityForMode();
    bool isPointOverInteractiveWidget(const QPoint &windowLocalPos) const;

    class TitleBarWidget;
    class CaptionButton;
    struct NativeDispatcher;
    friend struct NativeDispatcher;

    QPointer<QWidget> window_;
    Options options_;
    TitleBarWidget *titleBar_ = nullptr;
    QWidget *contentHost_ = nullptr;
    QHBoxLayout *contentLayout_ = nullptr;
    CaptionButton *minBtn_ = nullptr;
    CaptionButton *maxBtn_ = nullptr;
    CaptionButton *closeBtn_ = nullptr;
    bool customActive_ = false;
    bool registered_ = false;
    void *hwnd_ = nullptr;
};

} // namespace phoneshrink::appearance
