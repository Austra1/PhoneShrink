#pragma once

#include <QColor>
#include <QPalette>
#include <QString>

namespace phoneshrink::appearance {

namespace space {
inline constexpr int micro = 2;
inline constexpr int tight = 4;
inline constexpr int small = 8;
inline constexpr int related = 12;
inline constexpr int section = 16;
inline constexpr int outer = 20;
} // namespace space

namespace metric {
inline constexpr int control = 32;
inline constexpr int compactControl = 26;
inline constexpr int segmentedHeight = 28;
inline constexpr int toggleWidth = 34;
inline constexpr int toggleHeight = 20;
inline constexpr int progressHeight = 6;
inline constexpr int titleBarMain = 50;
inline constexpr int titleBarSecondary = 46;
inline constexpr int titleBarDialog = 42;
inline constexpr int statusBarMain = 36;
inline constexpr int statusBarSecondary = 28;
inline constexpr int radius = 6;
inline constexpr int cardRadius = 10;
inline constexpr int mediaRadius = 8;
inline constexpr int popoverRadius = 10;
inline constexpr int pillRadius = 999;
inline constexpr int icon = 16;
inline constexpr int focus = 2;
inline constexpr int focusHalo = 3;
} // namespace metric

enum class ThemePreference { System, Light, Dark };
enum class BackdropPreference { Auto, Opaque };
enum class ResolvedTheme { Light, Dark, HighContrast };

struct Tokens {
    ResolvedTheme resolved = ResolvedTheme::Light;
    bool dark = false;
    bool highContrast = false;

    // Surface elevation (L0 .. L3 + M0)
    QColor windowBg;
    QColor sidebarBg;
    QColor chromeBg;
    QColor chromeInactiveBg;
    QColor statusBarBg;
    QColor contentBg;
    QColor cardBg;
    QColor controlBg;
    QColor wellBg;
    QColor inputBg;
    QColor segmentedTrack;
    QColor segmentedActive;
    QColor popoverBg;
    QColor mediaStageBg;
    QColor mediaText;

    // Typography ink
    QColor textPrimary;
    QColor textSecondary;
    QColor textTertiary;

    // Hairlines, borders & subtle 3D highlights
    QColor hairline;
    QColor cardHairline;
    QColor controlBorder;
    QColor controlOutline;
    QColor topHighlight;
    QColor bottomShadow;
    QColor popoverBorder;

    // Accent & interaction states
    QColor accent;
    QColor accentTop;
    QColor accentHover;
    QColor accentPressed;
    QColor onAccent;
    QColor selectionBg;
    QColor selectionText;
    QColor selectionInactiveBg;
    QColor focusRing;
    QColor focusHalo;
    QColor hoverBg;
    QColor pressedBg;

    // Disabled state
    QColor disabledBg;
    QColor disabledText;
    QColor disabledOutline;

    // Semantic status roles
    QColor successInk;
    QColor successSurface;
    QColor warningInk;
    QColor warningSurface;
    QColor dangerInk;
    QColor dangerSurface;
    QColor dangerSolid;
    QColor dangerSolidHover;
    QColor dangerSolidPressed;
    QColor activeInk;
    QColor activeSurface;

    // Native Windows top-right caption controls
    QColor captionIcon;
    QColor captionIconInactive;
    QColor captionHoverBg;
    QColor captionPressedBg;
    QColor closeHoverBg;
    QColor closePressedBg;
    QColor closeHoverIcon;

    // StorageBar category colors
    QColor storageBackup;
    QColor storageTemp;
    QColor storageThumb;
    QColor storageProtected;
};

Tokens makeLightTokens();
Tokens makeDarkTokens();
Tokens makeSystemTokens(const QPalette &palette);
const Tokens &tokens();

QString themePreferenceToString(ThemePreference pref);
ThemePreference themePreferenceFromString(const QString &value);
QString backdropPreferenceToString(BackdropPreference pref);
BackdropPreference backdropPreferenceFromString(const QString &value);

} // namespace phoneshrink::appearance
