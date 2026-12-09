#include "ui/appearance/chrome.h"
#include "ui/appearance/theme.h"

#include <QAbstractButton>
#include <QAbstractNativeEventFilter>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QEvent>
#include <QGuiApplication>
#include <QHash>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenuBar>
#include <QPainter>
#include <QPainterPath>
#include <QSlider>
#include <QTabBar>
#include <cmath>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#endif

namespace phoneshrink::appearance {

namespace {

using namespace Qt::StringLiterals;

bool isOffscreen() {
    return QGuiApplication::platformName().compare(u"offscreen"_s, Qt::CaseInsensitive) == 0;
}

int defaultHeightForKind(WindowChrome::Kind kind) {
    switch (kind) {
    case WindowChrome::Kind::MainWindow: return metric::titleBarMain;
    case WindowChrome::Kind::SecondaryWindow: return metric::titleBarSecondary;
    case WindowChrome::Kind::Dialog: return metric::titleBarDialog;
    }
    return metric::titleBarMain;
}

#ifdef Q_OS_WIN
int winSystemMetricsForDpi(int index, UINT dpi) {
    using GetMetricsFn = int(WINAPI *)(int, UINT);
    static auto fn = []() -> GetMetricsFn {
        if (auto *u32 = GetModuleHandleW(L"user32.dll")) {
            return reinterpret_cast<GetMetricsFn>(reinterpret_cast<void *>(GetProcAddress(u32, "GetSystemMetricsForDpi")));
        }
        return nullptr;
    }();
    return fn ? fn(index, dpi) : GetSystemMetrics(index);
}

UINT winDpiForWindow(HWND hwnd) {
    using GetDpiFn = UINT(WINAPI *)(HWND);
    static auto fn = []() -> GetDpiFn {
        if (auto *u32 = GetModuleHandleW(L"user32.dll")) {
            return reinterpret_cast<GetDpiFn>(reinterpret_cast<void *>(GetProcAddress(u32, "GetDpiForWindow")));
        }
        return nullptr;
    }();
    return (fn && hwnd) ? fn(hwnd) : 96u;
}
#endif

} // namespace

// Crisp high-DPI pixel-aligned native Windows top-right caption button (─, □/❐, ×)
class WindowChrome::CaptionButton final : public QAbstractButton {
public:
    enum class Role { Minimize, Maximize, Close };

    CaptionButton(Role role, QWidget *parent) : QAbstractButton(parent), role_(role) {
        setFocusPolicy(Qt::NoFocus);
        setAttribute(Qt::WA_Hover, true);
        setFixedWidth(44);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
        setProperty("psNoDrag", true);
        if (role == Role::Minimize) setToolTip(u"最小化"_s);
        else if (role == Role::Maximize) setToolTip(u"最大化"_s);
        else setToolTip(u"关闭"_s);
    }

    void setMaximized(bool max) {
        if (maximized_ == max) return;
        maximized_ = max;
        if (role_ == Role::Maximize) setToolTip(max ? u"向下还原"_s : u"最大化"_s);
        update();
    }

    void setWindowActive(bool active) {
        if (active_ == active) return;
        active_ = active;
        update();
    }

    void setExternalHover(bool hovered) {
        if (extHover_ == hovered) return;
        extHover_ = hovered;
        update();
    }

    void setExternalPressed(bool pressed) {
        if (extPressed_ == pressed) return;
        extPressed_ = pressed;
        update();
    }

protected:
    bool event(QEvent *e) override {
        if (e->type() == QEvent::HoverEnter) { hovered_ = true; update(); }
        else if (e->type() == QEvent::HoverLeave) { hovered_ = false; update(); }
        return QAbstractButton::event(e);
    }

    void paintEvent(QPaintEvent *) override {
        const auto &t = tokens();
        const bool isHover = hovered_ || extHover_;
        const bool down = isDown() || extPressed_;
        const qreal dpr = devicePixelRatioF() > 0 ? devicePixelRatioF() : 1.0;

        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        // Soft 6px inner rounded hover pill (Doc 01 §1.4)
        const QRectF pill = QRectF(rect()).adjusted(3.0, 4.0, -3.0, -4.0);
        if (role_ == Role::Close) {
            if (down) {
                p.setPen(Qt::NoPen);
                p.setBrush(t.closePressedBg);
                p.drawRoundedRect(pill, 6.0, 6.0);
            } else if (isHover) {
                p.setPen(Qt::NoPen);
                p.setBrush(t.closeHoverBg);
                p.drawRoundedRect(pill, 6.0, 6.0);
            }
        } else {
            if (down) {
                p.setPen(Qt::NoPen);
                p.setBrush(t.captionPressedBg);
                p.drawRoundedRect(pill, 6.0, 6.0);
            } else if (isHover) {
                p.setPen(Qt::NoPen);
                p.setBrush(t.captionHoverBg);
                p.drawRoundedRect(pill, 6.0, 6.0);
            }
        }

        const QColor iconColor = (role_ == Role::Close && (isHover || down))
                                     ? t.closeHoverIcon
                                     : (isHover || down) ? t.textPrimary
                                     : active_           ? t.captionIcon
                                                         : t.captionIconInactive;

        const qreal cx = rect().width() * 0.5;
        const qreal cy = rect().height() * 0.5;
        const qreal stroke = qMax(1.0, std::round(1.15 * dpr) / dpr);
        auto snap = [dpr](qreal v) { return (std::floor(v * dpr) + 0.5) / dpr; };

        p.setBrush(Qt::NoBrush);
        if (role_ == Role::Minimize) {
            p.setRenderHint(QPainter::Antialiasing, false);
            p.setPen(QPen(iconColor, stroke, Qt::SolidLine, Qt::FlatCap));
            const qreal y = snap(cy + 0.5);
            p.drawLine(QPointF(snap(cx - 5.0), y), QPointF(snap(cx + 5.0), y));
        } else if (role_ == Role::Maximize) {
            p.setRenderHint(QPainter::Antialiasing, true);
            p.setPen(QPen(iconColor, stroke, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            if (!maximized_) {
                const QRectF sq(snap(cx - 4.5), snap(cy - 4.5), 9.0, 9.0);
                p.drawRoundedRect(sq, 1.5, 1.5);
            } else {
                // Overlapping restore squares
                const QRectF front(snap(cx - 4.5), snap(cy - 2.5), 7.5, 7.5);
                p.drawRoundedRect(front, 1.2, 1.2);
                QPainterPath back;
                const qreal bx = snap(cx - 2.5);
                const qreal by = snap(cy - 4.5);
                back.moveTo(bx, front.top());
                back.lineTo(bx, by + 1.2);
                back.quadTo(bx, by, bx + 1.2, by);
                back.lineTo(bx + 6.3, by);
                back.quadTo(bx + 7.5, by, bx + 7.5, by + 1.2);
                back.lineTo(bx + 7.5, by + 6.3);
                back.quadTo(bx + 7.5, by + 7.5, bx + 6.3, by + 7.5);
                back.lineTo(front.right(), by + 7.5);
                p.drawPath(back);
            }
        } else {
            p.setRenderHint(QPainter::Antialiasing, true);
            p.setPen(QPen(iconColor, stroke * 1.05, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(cx - 4.5, cy - 4.5), QPointF(cx + 4.5, cy + 4.5));
            p.drawLine(QPointF(cx + 4.5, cy - 4.5), QPointF(cx - 4.5, cy + 4.5));
        }
    }

private:
    Role role_;
    bool maximized_ = false;
    bool active_ = true;
    bool hovered_ = false;
    bool extHover_ = false;
    bool extPressed_ = false;
};

class WindowChrome::TitleBarWidget final : public QWidget {
public:
    explicit TitleBarWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setObjectName(u"psTitleBar"_s);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setAttribute(Qt::WA_StyledBackground, false);

        rootLayout = new QHBoxLayout(this);
        rootLayout->setContentsMargins(12, 0, 4, 0);
        rootLayout->setSpacing(8);

        leftIdentity = new QWidget(this);
        leftIdentity->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);
        auto *idRow = new QHBoxLayout(leftIdentity);
        idRow->setContentsMargins(0, 0, 2, 0);
        idRow->setSpacing(8);

        iconLabel = new QLabel(leftIdentity);
        iconLabel->setFixedSize(18, 18);
        iconLabel->setScaledContents(true);
        idRow->addWidget(iconLabel);

        titleLabel = new QLabel(leftIdentity);
        setType(*titleLabel, Type::Callout);
        idRow->addWidget(titleLabel);

        subtitleLabel = new QLabel(leftIdentity);
        setType(*subtitleLabel, Type::Detail);
        subtitleLabel->hide();
        idRow->addWidget(subtitleLabel);

        rootLayout->addWidget(leftIdentity);

        contentHost = new QWidget(this);
        contentHost->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        contentLayout = new QHBoxLayout(contentHost);
        contentLayout->setContentsMargins(0, 0, 0, 0);
        contentLayout->setSpacing(8);
        rootLayout->addWidget(contentHost, 1);

        captionDivider = new QWidget(this);
        captionDivider->setFixedSize(1, 18);
        rootLayout->addWidget(captionDivider, 0, Qt::AlignVCenter);

        captionBox = new QWidget(this);
        captionBox->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
        captionLayout = new QHBoxLayout(captionBox);
        captionLayout->setContentsMargins(0, 0, 0, 0);
        captionLayout->setSpacing(0);
        rootLayout->addWidget(captionBox);
    }

    void setWindowActive(bool active) {
        if (active_ == active) return;
        active_ = active;
        update();
    }

    void setBottomBorderVisible(bool visible) {
        if (bottomBorder_ == visible) return;
        bottomBorder_ = visible;
        update();
    }

    void updateAppIcon(const QIcon &ic) {
        if (ic.isNull()) {
            iconLabel->clear();
        } else {
            iconLabel->setPixmap(ic.pixmap(QSize(18, 18), devicePixelRatioF()));
        }
    }

    QHBoxLayout *rootLayout = nullptr;
    QWidget *leftIdentity = nullptr;
    QLabel *iconLabel = nullptr;
    QLabel *titleLabel = nullptr;
    QLabel *subtitleLabel = nullptr;
    QWidget *contentHost = nullptr;
    QHBoxLayout *contentLayout = nullptr;
    QWidget *captionDivider = nullptr;
    QWidget *captionBox = nullptr;
    QHBoxLayout *captionLayout = nullptr;

protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = tokens();
        QPainter p(this);
        if (!t.highContrast) {
            p.fillRect(rect(), active_ ? t.chromeBg : t.chromeInactiveBg);
        } else {
            p.fillRect(rect(), palette().color(QPalette::Window));
        }

        if (bottomBorder_) {
            const qreal dpr = devicePixelRatioF() > 0 ? devicePixelRatioF() : 1.0;
            const qreal y = (std::floor((height() - 1) * dpr) + 0.5) / dpr;
            p.setPen(QPen(t.hairline, 1.0));
            p.drawLine(QPointF(0.0, y), QPointF(width(), y));
        }

        if (captionDivider && captionDivider->isVisible()) {
            const QRect dr = captionDivider->geometry();
            p.fillRect(dr, t.hairline);
        }
    }

private:
    bool active_ = true;
    bool bottomBorder_ = true;
};

#ifdef Q_OS_WIN
struct WindowChrome::NativeDispatcher final : QAbstractNativeEventFilter {
    static NativeDispatcher &instance() {
        static NativeDispatcher inst;
        return inst;
    }

    void add(HWND hwnd, WindowChrome *chrome) {
        if (!installed && qApp) {
            qApp->installNativeEventFilter(this);
            installed = true;
        }
        map.insert(hwnd, chrome);
    }

    void remove(HWND hwnd, WindowChrome *chrome) {
        if (map.value(hwnd) == chrome) map.remove(hwnd);
    }

    bool nativeEventFilter(const QByteArray &eventType, void *message, qintptr *result) override {
        if (eventType != "windows_generic_MSG" && eventType != "windows_dispatcher_MSG") return false;
        auto *msg = static_cast<MSG *>(message);
        if (!msg || !msg->hwnd) return false;
        WindowChrome *chrome = map.value(msg->hwnd, nullptr);
        if (!chrome || !chrome->customActive_ || !chrome->window_) return false;

        HWND hwnd = msg->hwnd;
        switch (msg->message) {
        case WM_NCCALCSIZE: {
            if (msg->wParam == TRUE) {
                auto *params = reinterpret_cast<NCCALCSIZE_PARAMS *>(msg->lParam);
                if (IsZoomed(hwnd)) {
                    const UINT dpi = winDpiForWindow(hwnd);
                    const int frameX = winSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) + winSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                    const int frameY = winSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) + winSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                    params->rgrc[0].left += frameX;
                    params->rgrc[0].top += frameY;
                    params->rgrc[0].right -= frameX;
                    params->rgrc[0].bottom -= frameY;
                }
                if (result) *result = 0;
                return true;
            }
            return false;
        }

        case WM_NCHITTEST: {
            RECT wr{};
            if (!GetWindowRect(hwnd, &wr)) return false;
            const int x = GET_X_LPARAM(msg->lParam);
            const int y = GET_Y_LPARAM(msg->lParam);
            const UINT dpi = winDpiForWindow(hwnd);
            const int border = qMax(5, qRound(6.0 * dpi / 96.0));
            const bool maximized = IsZoomed(hwnd) != FALSE;
            const bool resizable = chrome->options_.maximizable ||
                (chrome->window_->minimumSize() != chrome->window_->maximumSize());

            if (!maximized && resizable) {
                const bool left = x >= wr.left && x < wr.left + border;
                const bool right = x <= wr.right && x > wr.right - border;
                const bool top = y >= wr.top && y < wr.top + border;
                const bool bottom = y <= wr.bottom && y > wr.bottom - border;
                if (top && left) { *result = HTTOPLEFT; return true; }
                if (top && right) { *result = HTTOPRIGHT; return true; }
                if (bottom && left) { *result = HTBOTTOMLEFT; return true; }
                if (bottom && right) { *result = HTBOTTOMRIGHT; return true; }
                if (left) { *result = HTLEFT; return true; }
                if (right) { *result = HTRIGHT; return true; }
                if (top) { *result = HTTOP; return true; }
                if (bottom) { *result = HTBOTTOM; return true; }
            }

            if (chrome->titleBar_ && chrome->titleBar_->isVisible()) {
                const qreal dpr = chrome->window_->devicePixelRatioF() > 0 ? chrome->window_->devicePixelRatioF() : 1.0;
                const QPoint localPos(qRound((x - wr.left) / dpr), qRound((y - wr.top) / dpr));
                const QRect tbRect(chrome->titleBar_->mapTo(chrome->window_, QPoint(0, 0)), chrome->titleBar_->size());
                if (tbRect.contains(localPos)) {
                    // Win11 Snap Layouts: expose Maximize button as HTMAXBUTTON
                    if (chrome->maxBtn_ && chrome->maxBtn_->isVisible()) {
                        const QRect maxR(chrome->maxBtn_->mapTo(chrome->window_, QPoint(0, 0)), chrome->maxBtn_->size());
                        if (maxR.contains(localPos)) {
                            *result = HTMAXBUTTON;
                            return true;
                        }
                    }
                    if (chrome->isPointOverInteractiveWidget(localPos)) {
                        *result = HTCLIENT;
                        return true;
                    }
                    *result = HTCAPTION;
                    return true;
                }
            }
            return false;
        }

        case WM_NCMOUSEMOVE: {
            if (chrome->maxBtn_) chrome->maxBtn_->setExternalHover(msg->wParam == HTMAXBUTTON);
            return false;
        }

        case WM_NCMOUSELEAVE:
        case WM_MOUSEMOVE: {
            if (chrome->maxBtn_) {
                chrome->maxBtn_->setExternalHover(false);
                chrome->maxBtn_->setExternalPressed(false);
            }
            return false;
        }

        case WM_NCLBUTTONDOWN: {
            if (msg->wParam == HTMAXBUTTON && chrome->maxBtn_) {
                chrome->maxBtn_->setExternalPressed(true);
                if (result) *result = 0;
                return true;
            }
            return false;
        }

        case WM_NCLBUTTONUP: {
            if (msg->wParam == HTMAXBUTTON && chrome->maxBtn_) {
                chrome->maxBtn_->setExternalPressed(false);
                if (chrome->window_->isMaximized()) chrome->window_->showNormal();
                else chrome->window_->showMaximized();
                if (result) *result = 0;
                return true;
            }
            return false;
        }

        case WM_NCACTIVATE: {
            chrome->updateActiveState(msg->wParam != FALSE);
            return false;
        }

        default:
            return false;
        }
    }

    QHash<HWND, WindowChrome *> map;
    bool installed = false;
};
#else
struct WindowChrome::NativeDispatcher {};
#endif

WindowChrome *WindowChrome::attach(QWidget *window) {
    return attach(window, Options{});
}

WindowChrome *WindowChrome::attach(QWidget *window, const Options &options) {
    if (!window) return nullptr;
    if (auto *existing = forWindow(window)) return existing;
    auto *chrome = new WindowChrome(window, options);
    window->setProperty("_psWindowChrome", QVariant::fromValue<QObject *>(chrome));
    return chrome;
}

WindowChrome *WindowChrome::forWindow(const QWidget *window) {
    if (!window) return nullptr;
    return qobject_cast<WindowChrome *>(window->property("_psWindowChrome").value<QObject *>());
}

WindowChrome::WindowChrome(QWidget *window, const Options &options)
    : QObject(window), window_(window), options_(options) {
    if (options_.kind == Kind::Dialog) {
        // Dialogs default to Close-only unless caller explicitly overrides via options
        if (options.height == 0 && !options.minimizable && !options.maximizable) {
            // keep caller explicit false
        }
    }

    titleBar_ = new TitleBarWidget(window);
    const int h = options_.height > 0 ? options_.height : defaultHeightForKind(options_.kind);
    titleBar_->setFixedHeight(h);
    contentHost_ = titleBar_->contentHost;
    contentLayout_ = titleBar_->contentLayout;

    titleBar_->iconLabel->setVisible(options_.showIcon);
    titleBar_->titleLabel->setVisible(options_.showTitle);
    titleBar_->titleLabel->setText(window->windowTitle());
    QIcon ic = window->windowIcon();
    if (ic.isNull() && qApp) ic = qApp->windowIcon();
    titleBar_->updateAppIcon(ic);

    if (options_.minimizable && options_.kind != Kind::Dialog) {
        minBtn_ = new CaptionButton(CaptionButton::Role::Minimize, titleBar_->captionBox);
        connect(minBtn_, &QAbstractButton::clicked, this, [this]() {
            if (window_) window_->showMinimized();
        });
        titleBar_->captionLayout->addWidget(minBtn_);
    }

    if (options_.maximizable && options_.kind != Kind::Dialog) {
        maxBtn_ = new CaptionButton(CaptionButton::Role::Maximize, titleBar_->captionBox);
        connect(maxBtn_, &QAbstractButton::clicked, this, [this]() {
            if (!window_) return;
            if (window_->isMaximized()) window_->showNormal();
            else window_->showMaximized();
        });
        titleBar_->captionLayout->addWidget(maxBtn_);
    }

    closeBtn_ = new CaptionButton(CaptionButton::Role::Close, titleBar_->captionBox);
    connect(closeBtn_, &QAbstractButton::clicked, this, [this]() {
        if (window_) window_->close();
    });
    titleBar_->captionLayout->addWidget(closeBtn_);

    if (auto *mw = qobject_cast<QMainWindow *>(window)) {
        mw->setMenuWidget(titleBar_);
    }

    window->installEventFilter(this);

    connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this]() {
        updateThemeVisuals();
        syncDwm();
    });
    connect(&ThemeBus::instance(), &ThemeBus::backdropChanged, this, [this]() {
        syncDwm();
    });

    updateVisibilityForMode();
    if (window->testAttribute(Qt::WA_WState_Created)) {
        registerNative();
        syncDwm();
    }
}

WindowChrome::~WindowChrome() {
    unregisterNative();
}

QWidget *WindowChrome::titleBar() const { return titleBar_; }
QWidget *WindowChrome::contentHost() const { return contentHost_; }
QHBoxLayout *WindowChrome::contentLayout() const { return contentLayout_; }

void WindowChrome::insertIntoLayout(QVBoxLayout *rootLayout) {
    if (!rootLayout || !titleBar_) return;
    rootLayout->insertWidget(0, titleBar_);
}

void WindowChrome::setTitle(const QString &title) {
    if (window_ && window_->windowTitle() != title) window_->setWindowTitle(title);
    if (titleBar_) titleBar_->titleLabel->setText(title);
}

void WindowChrome::setSubtitle(const QString &subtitle) {
    if (!titleBar_) return;
    titleBar_->subtitleLabel->setText(subtitle);
    titleBar_->subtitleLabel->setVisible(!subtitle.isEmpty() && options_.showTitle);
}

void WindowChrome::setIconVisible(bool visible) {
    options_.showIcon = visible;
    if (titleBar_) titleBar_->iconLabel->setVisible(visible && customActive_);
}

void WindowChrome::setTitleVisible(bool visible) {
    options_.showTitle = visible;
    if (titleBar_) {
        titleBar_->titleLabel->setVisible(visible && customActive_);
        titleBar_->subtitleLabel->setVisible(visible && customActive_ && !titleBar_->subtitleLabel->text().isEmpty());
    }
}

void WindowChrome::setBottomBorderVisible(bool visible) {
    if (titleBar_) titleBar_->setBottomBorderVisible(visible);
}

void WindowChrome::setDragExcluded(QWidget *widget, bool excluded) {
    if (widget) widget->setProperty("psNoDrag", excluded);
}

bool WindowChrome::isCustomChromeActive() const { return customActive_; }

void WindowChrome::updateVisibilityForMode() {
#ifdef Q_OS_WIN
    customActive_ = !isOffscreen() && !usesSystemPalette();
#else
    customActive_ = false;
#endif
    if (!titleBar_) return;

    const bool showCaption = customActive_;
    titleBar_->captionBox->setVisible(showCaption);
    titleBar_->captionDivider->setVisible(showCaption && contentLayout_ && contentLayout_->count() > 0);
    titleBar_->iconLabel->setVisible(showCaption && options_.showIcon);
    titleBar_->titleLabel->setVisible(showCaption && options_.showTitle);
    titleBar_->subtitleLabel->setVisible(showCaption && options_.showTitle && !titleBar_->subtitleLabel->text().isEmpty());
    titleBar_->leftIdentity->setVisible(showCaption && (options_.showIcon || options_.showTitle));

    // In High Contrast / offscreen: if titleBar has no custom content widgets, hide the empty bar cleanly.
    const bool hasContent = contentLayout_ && contentLayout_->count() > 0;
    titleBar_->setVisible(showCaption || hasContent);
}

void WindowChrome::updateThemeVisuals() {
    updateVisibilityForMode();
    if (titleBar_) {
        titleBar_->update();
        if (minBtn_) minBtn_->update();
        if (maxBtn_) maxBtn_->update();
        if (closeBtn_) closeBtn_->update();
    }
}

void WindowChrome::updateActiveState(bool active) {
    if (titleBar_) titleBar_->setWindowActive(active);
    if (minBtn_) minBtn_->setWindowActive(active);
    if (maxBtn_) maxBtn_->setWindowActive(active);
    if (closeBtn_) closeBtn_->setWindowActive(active);
}

void WindowChrome::updateWindowState() {
    if (!window_) return;
    if (maxBtn_) maxBtn_->setMaximized(window_->isMaximized());
}

bool WindowChrome::isPointOverInteractiveWidget(const QPoint &windowLocalPos) const {
    if (!window_) return false;
    QWidget *child = window_->childAt(windowLocalPos);
    while (child && child != titleBar_ && child != window_) {
        if (child->property("psNoDrag").toBool() ||
            qobject_cast<QAbstractButton *>(child) ||
            qobject_cast<QLineEdit *>(child) ||
            qobject_cast<QComboBox *>(child) ||
            qobject_cast<QTabBar *>(child) ||
            qobject_cast<QAbstractSpinBox *>(child) ||
            qobject_cast<QSlider *>(child) ||
            qobject_cast<QMenuBar *>(child)) {
            return true;
        }
        child = child->parentWidget();
    }
    return false;
}

void WindowChrome::registerNative() {
#ifdef Q_OS_WIN
    if (isOffscreen() || !window_ || !window_->testAttribute(Qt::WA_WState_Created)) return;
    HWND hwnd = reinterpret_cast<HWND>(window_->winId());
    if (!hwnd) return;
    if (registered_ && hwnd_ == hwnd) return;
    unregisterNative();
    hwnd_ = hwnd;
    registered_ = true;
    NativeDispatcher::instance().add(hwnd, this);

    if (customActive_) {
        LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        style |= WS_CAPTION | WS_SYSMENU;
        if (options_.minimizable && options_.kind != Kind::Dialog) style |= WS_MINIMIZEBOX;
        if (options_.maximizable && options_.kind != Kind::Dialog) style |= WS_MAXIMIZEBOX | WS_THICKFRAME;
        SetWindowLongPtrW(hwnd, GWL_STYLE, style);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
#endif
}

void WindowChrome::unregisterNative() {
#ifdef Q_OS_WIN
    if (registered_ && hwnd_) {
        NativeDispatcher::instance().remove(reinterpret_cast<HWND>(hwnd_), this);
    }
    registered_ = false;
    hwnd_ = nullptr;
#endif
}

void WindowChrome::syncDwm() {
#ifdef Q_OS_WIN
    if (isOffscreen() || !window_ || !window_->testAttribute(Qt::WA_WState_Created)) return;
    HWND hwnd = reinterpret_cast<HWND>(window_->winId());
    if (!hwnd) return;

    syncNativeWindowTheme(*window_);
    if (!customActive_) return;

    // Preserve native Win11 drop shadow & rounded corners under frameless client extension
    const MARGINS margins{0, 0, 1, 0};
    DwmExtendFrameIntoClientArea(hwnd, &margins);

    // Optional Win11 22621+ Mica backdrop attribute
    if (supportsMica()) {
        constexpr DWORD kBackdropAttr = 38; // DWMWA_SYSTEMBACKDROP_TYPE
        const DWORD backdrop = (backdropPreference() == BackdropPreference::Auto) ? 2u : 1u; // DWMSBT_MAINWINDOW vs NONE
        DwmSetWindowAttribute(hwnd, kBackdropAttr, &backdrop, sizeof(backdrop));
    }
#endif
}

bool WindowChrome::eventFilter(QObject *watched, QEvent *event) {
    if (watched == window_ && event) {
        switch (event->type()) {
        case QEvent::WinIdChange:
        case QEvent::Show:
            updateVisibilityForMode();
            registerNative();
            syncDwm();
            updateWindowState();
            updateActiveState(window_->isActiveWindow());
            break;
        case QEvent::WindowTitleChange:
            if (titleBar_) titleBar_->titleLabel->setText(window_->windowTitle());
            break;
        case QEvent::WindowIconChange:
            if (titleBar_) {
                QIcon ic = window_->windowIcon();
                if (ic.isNull() && qApp) ic = qApp->windowIcon();
                titleBar_->updateAppIcon(ic);
            }
            break;
        case QEvent::WindowStateChange:
            updateWindowState();
            break;
        case QEvent::WindowActivate:
            updateActiveState(true);
            break;
        case QEvent::WindowDeactivate:
            updateActiveState(false);
            break;
        case QEvent::Destroy:
            unregisterNative();
            break;
        default:
            break;
        }
    }
    return QObject::eventFilter(watched, event);
}

} // namespace phoneshrink::appearance
