#include "ui/appearance/theme.h"
#include "ui/appearance/style.h"

#include <QApplication>
#include <QCheckBox>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QStyle>
#include <QStyleHints>
#include <QTabBar>
#include <QWidget>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <dwmapi.h>
#endif

static void initPhoneShrinkFontsResource() {
    Q_INIT_RESOURCE(fonts);
}

namespace phoneshrink::appearance {
namespace {

using namespace Qt::StringLiterals;

Tokens gTokens = makeLightTokens();
Colors gColors{};
bool gSystemMode = false;
bool gForcedSystemMode = false;
bool gFontsLoaded = false;
bool gHasInterFont = false;
bool gSchemeConnected = false;
ThemePreference gThemePref = ThemePreference::System;
BackdropPreference gBackdropPref = BackdropPreference::Auto;
QPalette gOriginalSystemPalette;
QFont gOriginalSystemFont;

bool isOffscreenPlatform() {
    return QGuiApplication::platformName().compare(u"offscreen"_s, Qt::CaseInsensitive) == 0;
}

bool detectSystemHighContrast() {
#ifdef Q_OS_WIN
    if (isOffscreenPlatform()) return false;
    HIGHCONTRASTW s{};
    s.cbSize = sizeof(s);
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, s.cbSize, &s, 0) && (s.dwFlags & HCF_HIGHCONTRASTON);
#else
    return false;
#endif
}

int windowsBuildNumber() {
#ifdef Q_OS_WIN
    static const int build = []() -> int {
        using RtlGetVersionFn = LONG(WINAPI *)(PRTL_OSVERSIONINFOW);
        if (auto *ntdll = GetModuleHandleW(L"ntdll.dll")) {
            auto fn = reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "RtlGetVersion")));
            if (fn) {
                RTL_OSVERSIONINFOW info{};
                info.dwOSVersionInfoSize = sizeof(info);
                if (fn(&info) == 0 && info.dwMajorVersion >= 10)
                    return static_cast<int>(info.dwBuildNumber);
            }
        }
        return 0;
    }();
    return build;
#else
    return 0;
#endif
}

bool detectSystemDarkScheme() {
    if (auto *hints = QGuiApplication::styleHints()) {
        const auto scheme = hints->colorScheme();
        if (scheme == Qt::ColorScheme::Dark) return true;
        if (scheme == Qt::ColorScheme::Light) return false;
    }
    return false;
}

Colors colorsFromTokens(const Tokens &t) {
    return Colors{
        t.windowBg,
        t.contentBg,
        t.mediaStageBg,
        t.textPrimary,
        t.textSecondary,
        t.mediaText,
        t.hairline,
        t.controlOutline,
        t.accent,
        t.accentHover,
        t.onAccent,
        t.selectionBg,
        t.selectionText,
        t.focusRing,
        t.hoverBg,
        t.pressedBg,
        t.disabledBg,
        t.disabledText,
        t.disabledOutline,
        t.warningInk,
        t.warningSurface,
        t.dangerInk,
        t.dangerSurface,
        t.successInk,
        t.successSurface,
    };
}

QPalette paletteFromTokens(const Tokens &t) {
    QPalette p = gOriginalSystemPalette.resolveMask() ? gOriginalSystemPalette : QApplication::palette();
    const std::initializer_list<std::pair<QPalette::ColorRole, QColor>> roles = {
        {QPalette::Window, t.windowBg},
        {QPalette::WindowText, t.textPrimary},
        {QPalette::Base, t.contentBg},
        {QPalette::AlternateBase, t.windowBg},
        {QPalette::Text, t.textPrimary},
        {QPalette::Button, t.controlBg},
        {QPalette::ButtonText, t.textPrimary},
        {QPalette::PlaceholderText, t.textTertiary},
        {QPalette::ToolTipBase, t.popoverBg},
        {QPalette::ToolTipText, t.textPrimary},
        {QPalette::Highlight, t.selectionBg},
        {QPalette::HighlightedText, t.selectionText},
        {QPalette::Accent, t.accent},
        {QPalette::Link, t.accent},
        {QPalette::Mid, t.hairline},
        {QPalette::Midlight, t.cardHairline},
        {QPalette::Dark, t.controlOutline},
        {QPalette::Shadow, t.bottomShadow},
    };
    for (const auto &[role, col] : roles) {
        p.setColor(QPalette::Active, role, col);
        p.setColor(QPalette::Inactive, role, col);
    }
    p.setColor(QPalette::Inactive, QPalette::Highlight, t.selectionInactiveBg);
    p.setColor(QPalette::Inactive, QPalette::HighlightedText, t.textPrimary);
    for (auto role : {QPalette::Text, QPalette::WindowText, QPalette::ButtonText, QPalette::PlaceholderText}) {
        p.setColor(QPalette::Disabled, role, t.disabledText);
    }
    p.setColor(QPalette::Disabled, QPalette::Base, t.disabledBg);
    p.setColor(QPalette::Disabled, QPalette::Button, t.disabledBg);
    p.setColor(QPalette::Disabled, QPalette::Window, t.windowBg);
    return p;
}

void ensureBundledFonts() {
    if (gFontsLoaded) return;
    gFontsLoaded = true;
    initPhoneShrinkFontsResource();
    int loaded = 0;
    for (const auto *res : {
             ":/phoneshrink/fonts/Inter-Regular.ttf",
             ":/phoneshrink/fonts/Inter-Medium.ttf",
             ":/phoneshrink/fonts/Inter-SemiBold.ttf",
         }) {
        if (QFontDatabase::addApplicationFont(QString::fromLatin1(res)) >= 0) ++loaded;
    }
    gHasInterFont = loaded > 0;
}

QString minimalStylesheet(const Tokens &t) {
    if (t.highContrast) return {};
    // All 16 standard control families are painted natively by RefinedStyle;
    // keep stylesheet ultra-light (tooltip padding + plain-text edit selection hygiene).
    return QStringLiteral(
        "QToolTip { background-color: %1; color: %2; border: 1px solid %3; "
        "border-radius: 8px; padding: 6px 10px; font-size: 12px; }\n"
        "QLineEdit, QPlainTextEdit, QTextEdit { selection-background-color: %4; selection-color: %5; }\n"
    ).arg(t.popoverBg.name(), t.textPrimary.name(), t.popoverBorder.name(),
          t.selectionBg.name(), t.selectionText.name());
}

void setPropertyAndRepolish(QWidget &w, const char *name, const QVariant &val) {
    if (w.property(name) == val) return;
    w.setProperty(name, val);
    polishWidget(w);
}

void refreshAllTopLevelWidgets() {
    if (!qApp) return;
    for (QWidget *w : qApp->topLevelWidgets()) {
        if (!w) continue;
        syncNativeWindowTheme(*w);
        w->update();
        const auto children = w->findChildren<QWidget *>();
        for (QWidget *child : children) {
            if (!child) continue;
            if (child->property("psMuted").toBool()) {
                if (auto *lbl = qobject_cast<QLabel *>(child)) setMuted(*lbl, true);
            }
            if (child->property("psStatusRole").isValid()) {
                if (auto *lbl = qobject_cast<QLabel *>(child)) {
                    setStatus(*lbl, static_cast<Status>(child->property("psStatusRole").toInt()));
                }
            }
            child->update();
        }
    }
}

void applyCurrentTheme(bool emitSignal) {
    if (!qApp) return;
    gSystemMode = gForcedSystemMode || detectSystemHighContrast();
    if (gSystemMode) {
        gTokens = makeSystemTokens(gOriginalSystemPalette.resolveMask() ? gOriginalSystemPalette : qApp->palette());
        gColors = colorsFromTokens(gTokens);
        qApp->setPalette(gOriginalSystemPalette.resolveMask() ? gOriginalSystemPalette : qApp->palette());
        qApp->setStyleSheet(QString());
    } else {
        bool wantDark = false;
        switch (gThemePref) {
        case ThemePreference::Dark: wantDark = true; break;
        case ThemePreference::Light: wantDark = false; break;
        case ThemePreference::System: wantDark = detectSystemDarkScheme(); break;
        }
        gTokens = wantDark ? makeDarkTokens() : makeLightTokens();
        gColors = colorsFromTokens(gTokens);
        qApp->setPalette(paletteFromTokens(gTokens));
        qApp->setStyleSheet(minimalStylesheet(gTokens));
    }
    refreshAllTopLevelWidgets();
    if (emitSignal) emit ThemeBus::instance().themeChanged();
}

} // namespace

ThemeBus &ThemeBus::instance() {
    static ThemeBus bus;
    return bus;
}

void install(QApplication &app, Mode mode) {
    gOriginalSystemPalette = app.palette();
    gOriginalSystemFont = app.font();
    gForcedSystemMode = (mode == Mode::System);
    if (mode == Mode::Light) gThemePref = ThemePreference::Light;
    else if (mode == Mode::Dark) gThemePref = ThemePreference::Dark;
    else gThemePref = ThemePreference::System;

    gSystemMode = gForcedSystemMode || detectSystemHighContrast();
    app.setStyle(new RefinedStyle);

    if (!gSystemMode) {
        ensureBundledFonts();
        auto f = app.font();
        QStringList families;
        if (gHasInterFont) families << u"Inter"_s;
        families << u"PingFang SC"_s << u"Microsoft YaHei UI"_s << u"Yu Gothic UI"_s << u"Segoe UI"_s;
        f.setFamilies(families);
        app.setFont(font(Type::Body, f));
    }

    applyCurrentTheme(false);

    if (!gSchemeConnected) {
        gSchemeConnected = true;
        if (auto *hints = QGuiApplication::styleHints()) {
            QObject::connect(hints, &QStyleHints::colorSchemeChanged, &ThemeBus::instance(), [](Qt::ColorScheme) {
                if (!gForcedSystemMode && gThemePref == ThemePreference::System) {
                    applyCurrentTheme(true);
                }
            });
        }
    }
}

void setThemePreference(ThemePreference pref) {
    if (gThemePref == pref && !gForcedSystemMode) return;
    gThemePref = pref;
    if (!gForcedSystemMode) {
        applyCurrentTheme(true);
    }
}

ThemePreference themePreference() { return gThemePref; }

void setBackdropPreference(BackdropPreference pref) {
    if (gBackdropPref == pref) return;
    gBackdropPref = pref;
    emit ThemeBus::instance().backdropChanged();
}

BackdropPreference backdropPreference() { return gBackdropPref; }

const Tokens &tokens() { return gTokens; }
const Colors &colors() { return gColors; }
bool usesSystemPalette() { return gSystemMode; }
bool isDarkTheme() { return gTokens.dark; }

bool isReducedMotion() {
    if (isOffscreenPlatform()) return true;
#ifdef Q_OS_WIN
    BOOL anim = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0) && !anim) return true;
#endif
    return false;
}

int animDuration(int normalMs) {
    return isReducedMotion() ? 0 : qMax(0, normalMs);
}

bool isWindows11() {
    return windowsBuildNumber() >= 22000;
}

bool supportsMica() {
    return !isOffscreenPlatform() && !gSystemMode && windowsBuildNumber() >= 22621;
}

QFont font(Type role, QFont base) {
    if (gSystemMode) {
        if (role == Type::Section || role == Type::Title || role == Type::LargeTitle || role == Type::Title2) {
            base.setWeight(QFont::DemiBold);
        }
        return base;
    }
    if (role == Type::Mono) return monoFont(12);

    int target = 13;
    QFont::Weight weight = QFont::Normal;
    switch (role) {
    case Type::Title:
    case Type::LargeTitle:
        target = 22;
        weight = QFont::DemiBold;
        break;
    case Type::Title2:
        target = 17;
        weight = QFont::DemiBold;
        break;
    case Type::Section:
        target = 14;
        weight = QFont::DemiBold;
        break;
    case Type::Callout:
        target = 13;
        weight = QFont::Medium;
        break;
    case Type::Body:
        target = 13;
        weight = QFont::Normal;
        break;
    case Type::Detail:
        target = 12;
        weight = QFont::Normal;
        break;
    case Type::Caption:
        target = 11;
        weight = QFont::Medium;
        break;
    case Type::Mono:
        break;
    }

    base.setWeight(weight);
    const int basePx = base.pixelSize() > 0
        ? base.pixelSize()
        : (base.pointSizeF() > 0 ? qRound(base.pointSizeF() * 96.0 / 72.0) : 0);
    base.setPixelSize(basePx > 14 ? qMax(target, qRound(double(basePx) * target / 14.0)) : target);
    return base;
}

QFont monoFont(int pixelSize) {
    QFont f;
    f.setFamilies({u"Cascadia Mono"_s, u"Consolas"_s, u"Microsoft YaHei UI"_s});
    f.setStyleHint(QFont::Monospace);
    f.setPixelSize(qMax(10, pixelSize));
    return f;
}

void setTabularNumbers(QWidget &widget) {
    QFont f = widget.font();
    f.setFeature(QFont::Tag("tnum"), 1);
    widget.setFont(f);
    widget.setProperty("psTabular", true);
}

StatusColors statusColors(Status role) {
    const auto &t = tokens();
    if (gSystemMode) return {t.textPrimary, t.windowBg};
    switch (role) {
    case Status::Neutral: return {t.textSecondary, t.wellBg};
    case Status::Active: return {t.activeInk, t.activeSurface};
    case Status::Warning: return {t.warningInk, t.warningSurface};
    case Status::Danger: return {t.dangerInk, t.dangerSurface};
    case Status::Success: return {t.successInk, t.successSurface};
    }
    return {t.textPrimary, t.windowBg};
}

void setType(QLabel &label, Type role) {
    label.setFont(font(role, label.font()));
    if (role == Type::Detail || role == Type::Caption) {
        if (!label.property("psStatusRole").isValid()) setMuted(label, true);
    }
}

void setMuted(QLabel &label, bool muted) {
    label.setProperty("psMuted", muted);
    auto p = label.palette();
    const auto &t = tokens();
    p.setColor(QPalette::WindowText, muted ? t.textSecondary : t.textPrimary);
    p.setColor(QPalette::Disabled, QPalette::WindowText, t.disabledText);
    label.setPalette(p);
}

void setStatus(QLabel &label, Status role) {
    label.setProperty("psStatusRole", static_cast<int>(role));
    label.setProperty("psMuted", false);
    auto p = label.palette();
    const auto st = statusColors(role);
    p.setColor(QPalette::WindowText, st.ink);
    p.setColor(QPalette::Window, st.surface);
    p.setColor(QPalette::Disabled, QPalette::WindowText, colors().disabledText);
    label.setPalette(p);
    label.setAutoFillBackground(true);
}

void setButton(QPushButton &button, Button role) {
    const char *v = role == Button::Primary ? "primary"
                  : role == Button::Quiet   ? "quiet"
                  : role == Button::Danger  ? "danger"
                                            : "secondary";
    setPropertyAndRepolish(button, "psButton", QString::fromLatin1(v));
}

void setField(QWidget &field) {
    setPropertyAndRepolish(field, "psField", true);
    field.setMinimumHeight(qMax(field.minimumHeight(), metric::control));
}

void setSearchField(QLineEdit &edit, const QString &shortcutHint) {
    edit.setClearButtonEnabled(true);
    edit.setProperty("psField", true);
    edit.setProperty("psSearch", true);
    edit.setProperty("psShortcutHint", shortcutHint);
    edit.setMinimumHeight(qMax(edit.minimumHeight(), metric::control - 2));
    polishWidget(edit);
}

void setToggleSwitch(QCheckBox &checkbox) {
    setPropertyAndRepolish(checkbox, "psToggle", true);
    checkbox.setMinimumHeight(qMax(checkbox.minimumHeight(), metric::toggleHeight + 6));
}

void setSegmentedTabs(QTabBar &tabs) {
    tabs.setDrawBase(false);
    tabs.setExpanding(false);
    tabs.setUsesScrollButtons(false);
    setPropertyAndRepolish(tabs, "psSegmented", true);
    tabs.setMinimumHeight(metric::segmentedHeight);
}

void setFilterControl(QWidget &control, bool active) {
    control.setProperty("psCompact", true);
    control.setProperty("psFilterActive", active);
    control.setMinimumHeight(metric::compactControl);
    polishWidget(control);
}

void setProgress(QProgressBar &progress) {
    progress.setOrientation(Qt::Horizontal);
    progress.setLayoutDirection(Qt::LeftToRight);
    progress.setInvertedAppearance(false);
    progress.setTextVisible(false);
    progress.setFixedHeight(metric::progressHeight);
    setPropertyAndRepolish(progress, "psProgress", true);
    updateProgress(progress, 0, 0);
}

void setInlineProgress(QProgressBar &progress, int width) {
    setProgress(progress);
    progress.setFixedWidth(qMax(48, width));
}

void setBusyProgress(QProgressBar &progress) {
    if (progress.minimum() != 0 || progress.maximum() != 0) progress.setRange(0, 0);
    progress.setAccessibleDescription(u"正在处理，进度暂不可测"_s);
}

void updateProgress(QProgressBar &progress, double done, double total) {
    const int v = total > 0 ? int(1000 * qBound(0.0, done / total, 1.0)) : 0;
    if (progress.maximum() != 1000) progress.setRange(0, 1000);
    progress.setValue(v);
    progress.setAccessibleDescription(total > 0 ? QString::number(v / 10) + "%"_L1 : u"暂无可测百分比"_s);
}

void setDangerConfirmation(QMessageBox &box, QPushButton &action, QPushButton &cancel) {
    setButton(action, Button::Danger);
    setButton(cancel, Button::Secondary);
    action.setAutoDefault(false);
    action.setDefault(false);
    cancel.setAutoDefault(false);
    box.setDefaultButton(&cancel);
    box.setEscapeButton(&cancel);
}

void polishWidget(QWidget &widget) {
    if (widget.testAttribute(Qt::WA_WState_Polished) && widget.style()) {
        widget.style()->unpolish(&widget);
        widget.style()->polish(&widget);
        widget.updateGeometry();
        widget.update();
    }
}

void syncNativeWindowTheme(QWidget &window) {
#ifdef Q_OS_WIN
    if (isOffscreenPlatform() || gSystemMode || !window.isWindow()) return;
    if (!window.testAttribute(Qt::WA_WState_Created)) return;
    HWND hwnd = reinterpret_cast<HWND>(window.winId());
    if (!hwnd) return;

    const BOOL dark = gTokens.dark ? TRUE : FALSE;
    constexpr DWORD kDarkAttr = 20;      // DWMWA_USE_IMMERSIVE_DARK_MODE (Win10 2004+ / Win11)
    constexpr DWORD kDarkAttrOld = 19;   // Win10 1809/1903 fallback
    if (FAILED(DwmSetWindowAttribute(hwnd, kDarkAttr, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(hwnd, kDarkAttrOld, &dark, sizeof(dark));
    }

    if (isWindows11()) {
        constexpr DWORD kCornerAttr = 33; // DWMWA_WINDOW_CORNER_PREFERENCE
        constexpr DWORD kCornerRound = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd, kCornerAttr, &kCornerRound, sizeof(kCornerRound));
    }
#else
    Q_UNUSED(window);
#endif
}

} // namespace phoneshrink::appearance
