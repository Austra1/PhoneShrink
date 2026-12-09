#include "ui/appearance/tokens.h"

namespace phoneshrink::appearance {

Tokens makeLightTokens() {
    Tokens t;
    t.resolved = ResolvedTheme::Light;
    t.dark = false;
    t.highContrast = false;

    // Surfaces (Doc 01 §1.2)
    t.windowBg = QColor("#F3F4F6");
    t.sidebarBg = QColor("#F3F4F6");
    t.chromeBg = QColor("#F6F6F8");
    t.chromeInactiveBg = QColor("#FAFAFC");
    t.statusBarBg = QColor("#F6F6F8");
    t.contentBg = QColor("#FFFFFF");
    t.cardBg = QColor("#FFFFFF");
    t.controlBg = QColor("#FFFFFF");
    t.wellBg = QColor("#ECEEF2");
    t.inputBg = QColor("#FFFFFF");
    t.segmentedTrack = QColor("#E6E7EC");
    t.segmentedActive = QColor("#FFFFFF");
    t.popoverBg = QColor("#FFFFFF");
    t.mediaStageBg = QColor("#16171B");
    t.mediaText = QColor("#E8EAF0");

    // Typography
    t.textPrimary = QColor("#1D1D1F");
    t.textSecondary = QColor("#52555E");
    t.textTertiary = QColor("#636773");

    // Hairlines & borders
    t.hairline = QColor("#D9DCE3");
    t.cardHairline = QColor("#E5E7EC");
    t.controlBorder = QColor("#C7CBD4");
    t.controlOutline = QColor("#858B97");
    t.topHighlight = QColor(255, 255, 255, 180);
    t.bottomShadow = QColor(0, 0, 0, 18);
    t.popoverBorder = QColor("#CFD3DC");

    // Accent & interaction
    t.accent = QColor("#0066D6");
    t.accentTop = QColor("#147DF5");
    t.accentHover = QColor("#0057B8");
    t.accentPressed = QColor("#004494");
    t.onAccent = QColor("#FFFFFF");
    t.selectionBg = QColor("#E3F0FF");
    t.selectionText = QColor("#0F264A");
    t.selectionInactiveBg = QColor("#ECEEF2");
    t.focusRing = QColor("#0066D6");
    t.focusHalo = QColor(0, 102, 214, 72);
    t.hoverBg = QColor("#ECEEF2");
    t.pressedBg = QColor("#E0E3EA");

    // Disabled
    t.disabledBg = QColor("#F0F1F4");
    t.disabledText = QColor("#626875");
    t.disabledOutline = QColor("#D2D5DD");

    // Semantic status
    t.successInk = QColor("#166B33");
    t.successSurface = QColor("#E6F6EC");
    t.warningInk = QColor("#8C4B00");
    t.warningSurface = QColor("#FFF3DC");
    t.dangerInk = QColor("#B81D24");
    t.dangerSurface = QColor("#FDECEE");
    t.dangerSolid = QColor("#C9242C");
    t.dangerSolidHover = QColor("#B01C23");
    t.dangerSolidPressed = QColor("#91151B");
    t.activeInk = QColor("#0059BF");
    t.activeSurface = QColor("#E5F1FF");

    // Windows top-right caption buttons
    t.captionIcon = QColor("#4A4D57");
    t.captionIconInactive = QColor(74, 77, 87, 115);
    t.captionHoverBg = QColor("#E6E8EE");
    t.captionPressedBg = QColor("#D9DCE4");
    t.closeHoverBg = QColor("#D92D20");
    t.closePressedBg = QColor("#B42318");
    t.closeHoverIcon = QColor("#FFFFFF");

    // StorageBar chart colors
    t.storageBackup = QColor("#0A6CE0");
    t.storageTemp = QColor("#D9820B");
    t.storageThumb = QColor("#7B5CE6");
    t.storageProtected = QColor("#8E95A4");
    return t;
}

Tokens makeDarkTokens() {
    Tokens t;
    t.resolved = ResolvedTheme::Dark;
    t.dark = true;
    t.highContrast = false;

    // Surfaces (Doc 01 §1.2)
    t.windowBg = QColor("#1E1E20");
    t.sidebarBg = QColor("#1E1E20");
    t.chromeBg = QColor("#262629");
    t.chromeInactiveBg = QColor("#212123");
    t.statusBarBg = QColor("#262629");
    t.contentBg = QColor("#171719");
    t.cardBg = QColor("#28282C");
    t.controlBg = QColor("#333338");
    t.wellBg = QColor("#1A1A1D");
    t.inputBg = QColor("#222226");
    t.segmentedTrack = QColor("#1A1A1D");
    t.segmentedActive = QColor("#44444A");
    t.popoverBg = QColor("#2C2C30");
    t.mediaStageBg = QColor("#101012");
    t.mediaText = QColor("#E8EAF0");

    // Typography
    t.textPrimary = QColor("#F5F5F7");
    t.textSecondary = QColor("#A6A8B1");
    t.textTertiary = QColor("#8E9099");

    // Hairlines & borders
    t.hairline = QColor("#38383D");
    t.cardHairline = QColor("#333338");
    t.controlBorder = QColor("#45454C");
    t.controlOutline = QColor("#848896");
    t.topHighlight = QColor(255, 255, 255, 28);
    t.bottomShadow = QColor(0, 0, 0, 72);
    t.popoverBorder = QColor("#45454D");

    // Accent & interaction (WCAG AA >= 4.5:1 with #FFFFFF on all states)
    t.accent = QColor("#1170E2");
    t.accentTop = QColor("#1E7CF0");
    t.accentHover = QColor("#0D62CC");
    t.accentPressed = QColor("#0951AD");
    t.onAccent = QColor("#FFFFFF");
    t.selectionBg = QColor("#1B3554");
    t.selectionText = QColor("#EBF4FF");
    t.selectionInactiveBg = QColor("#2C2C31");
    t.focusRing = QColor("#58A9FF");
    t.focusHalo = QColor(88, 169, 255, 86);
    t.hoverBg = QColor("#2E2E33");
    t.pressedBg = QColor("#38383E");

    // Disabled
    t.disabledBg = QColor("#232327");
    t.disabledText = QColor("#9295A0");
    t.disabledOutline = QColor("#3C3C42");

    // Semantic status
    t.successInk = QColor("#5EE086");
    t.successSurface = QColor("#173322");
    t.warningInk = QColor("#FFB84D");
    t.warningSurface = QColor("#382814");
    t.dangerInk = QColor("#FF6961");
    t.dangerSurface = QColor("#3A1C1E");
    t.dangerSolid = QColor("#C9282E");
    t.dangerSolidHover = QColor("#B02026");
    t.dangerSolidPressed = QColor("#91181D");
    t.activeInk = QColor("#66B2FF");
    t.activeSurface = QColor("#182D47");

    // Windows top-right caption buttons
    t.captionIcon = QColor("#B8BAC2");
    t.captionIconInactive = QColor(184, 186, 194, 115);
    t.captionHoverBg = QColor("#38383F");
    t.captionPressedBg = QColor("#44444C");
    t.closeHoverBg = QColor("#E03E36");
    t.closePressedBg = QColor("#B82C25");
    t.closeHoverIcon = QColor("#FFFFFF");

    // StorageBar chart colors
    t.storageBackup = QColor("#3D96FF");
    t.storageTemp = QColor("#F5A623");
    t.storageThumb = QColor("#A58BFF");
    t.storageProtected = QColor("#7D808D");
    return t;
}

Tokens makeSystemTokens(const QPalette &p) {
    Tokens t;
    t.resolved = ResolvedTheme::HighContrast;
    const QColor win = p.color(QPalette::Window);
    const QColor base = p.color(QPalette::Base);
    const QColor txt = p.color(QPalette::Text);
    const QColor ink = p.color(QPalette::WindowText);
    const QColor btn = p.color(QPalette::Button);
    const QColor sel = p.color(QPalette::Highlight);
    const QColor selTxt = p.color(QPalette::HighlightedText);
    const QColor mid = p.color(QPalette::Mid);
    const QColor disBg = p.color(QPalette::Disabled, QPalette::Button);
    const QColor disTxt = p.color(QPalette::Disabled, QPalette::ButtonText);

    t.dark = win.lightness() < 128;
    t.highContrast = true;

    t.windowBg = win;
    t.sidebarBg = win;
    t.chromeBg = win;
    t.chromeInactiveBg = win;
    t.statusBarBg = win;
    t.contentBg = base;
    t.cardBg = base;
    t.controlBg = btn;
    t.wellBg = base;
    t.inputBg = base;
    t.segmentedTrack = win;
    t.segmentedActive = sel;
    t.popoverBg = base;
    t.mediaStageBg = base;
    t.mediaText = txt;

    t.textPrimary = ink;
    t.textSecondary = ink;
    t.textTertiary = ink;

    t.hairline = mid;
    t.cardHairline = mid;
    t.controlBorder = ink;
    t.controlOutline = ink;
    t.topHighlight = Qt::transparent;
    t.bottomShadow = Qt::transparent;
    t.popoverBorder = ink;

    t.accent = sel;
    t.accentTop = sel;
    t.accentHover = sel;
    t.accentPressed = sel;
    t.onAccent = selTxt;
    t.selectionBg = sel;
    t.selectionText = selTxt;
    t.selectionInactiveBg = mid;
    t.focusRing = sel;
    t.focusHalo = Qt::transparent;
    t.hoverBg = base;
    t.pressedBg = base;

    t.disabledBg = disBg;
    t.disabledText = disTxt;
    t.disabledOutline = disTxt;

    t.successInk = ink;
    t.successSurface = win;
    t.warningInk = ink;
    t.warningSurface = win;
    t.dangerInk = ink;
    t.dangerSurface = win;
    t.dangerSolid = sel;
    t.dangerSolidHover = sel;
    t.dangerSolidPressed = sel;
    t.activeInk = ink;
    t.activeSurface = win;

    t.captionIcon = ink;
    t.captionIconInactive = disTxt;
    t.captionHoverBg = sel;
    t.captionPressedBg = sel;
    t.closeHoverBg = sel;
    t.closePressedBg = sel;
    t.closeHoverIcon = selTxt;

    t.storageBackup = sel;
    t.storageTemp = ink;
    t.storageThumb = mid;
    t.storageProtected = disTxt;
    return t;
}

QString themePreferenceToString(ThemePreference pref) {
    switch (pref) {
    case ThemePreference::Light: return QStringLiteral("light");
    case ThemePreference::Dark: return QStringLiteral("dark");
    case ThemePreference::System:
    default: return QStringLiteral("system");
    }
}

ThemePreference themePreferenceFromString(const QString &value) {
    const QString v = value.trimmed().toLower();
    if (v == QLatin1String("light")) return ThemePreference::Light;
    if (v == QLatin1String("dark")) return ThemePreference::Dark;
    return ThemePreference::System;
}

QString backdropPreferenceToString(BackdropPreference pref) {
    return pref == BackdropPreference::Opaque ? QStringLiteral("opaque") : QStringLiteral("auto");
}

BackdropPreference backdropPreferenceFromString(const QString &value) {
    return value.trimmed().toLower() == QLatin1String("opaque")
        ? BackdropPreference::Opaque
        : BackdropPreference::Auto;
}

} // namespace phoneshrink::appearance
