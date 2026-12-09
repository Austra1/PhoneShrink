#pragma once

#include "ui/appearance/tokens.h"

#include <QColor>
#include <QFont>
#include <QObject>
#include <QPalette>
#include <QString>

class QApplication;
class QCheckBox;
class QLabel;
class QLineEdit;
class QMessageBox;
class QProgressBar;
class QPushButton;
class QTabBar;
class QWidget;

namespace phoneshrink::appearance {

enum class Mode { Automatic, System, Light, Dark };

// First 4 values preserve 0.17.0 ABI/source compatibility; extended roles follow Doc 01 §2.2.
enum class Type { Body, Detail, Section, Title, LargeTitle, Title2, Callout, Caption, Mono };
enum class Button { Secondary, Primary, Quiet, Danger };
enum class Status { Neutral, Active, Warning, Danger, Success };

// Legacy Colors aggregate preserved 100% for backward compatibility; kept in sync with tokens().
struct Colors {
    QColor workspace, surface, media, text, muted, mediaText, divider, outline;
    QColor accent, accentHover, onAccent, selection, selectionText, focus, hover, pressed;
    QColor disabledSurface, disabledText, disabledOutline;
    QColor warning, warningSurface, danger, dangerSurface, success, successSurface;
};

struct StatusColors {
    QColor ink, surface;
};

// Live runtime theme notification bus. Connect windows/delegates to refresh dynamically.
class ThemeBus final : public QObject {
    Q_OBJECT
public:
    static ThemeBus &instance();

signals:
    void themeChanged();
    void backdropChanged();

private:
    ThemeBus() = default;
};

// Call once after QApplication, before constructing windows.
// Mode::System preserves platform palette & font (automatic when Windows High Contrast is active).
void install(QApplication &app, Mode mode = Mode::Automatic);

void setThemePreference(ThemePreference pref);
ThemePreference themePreference();
void setBackdropPreference(BackdropPreference pref);
BackdropPreference backdropPreference();

const Colors &colors();
bool usesSystemPalette();
bool isDarkTheme();
bool isReducedMotion();
int animDuration(int normalMs);
bool isWindows11();
bool supportsMica();

QFont font(Type role, QFont base);
QFont monoFont(int pixelSize = 12);
void setTabularNumbers(QWidget &widget);
StatusColors statusColors(Status role);

void setType(QLabel &label, Type role);
void setMuted(QLabel &label, bool muted = true);
void setStatus(QLabel &label, Status role);
void setButton(QPushButton &button, Button role = Button::Secondary);
// Applies to QLineEdit, QComboBox, QAbstractSpinBox and QCheckBox; set on the outer widget.
void setField(QWidget &field);
// Marks a QLineEdit as a pill search input with search glyph, optional shortcut hint & clear button.
void setSearchField(QLineEdit &edit, const QString &shortcutHint = QStringLiteral("Ctrl+F"));
// Renders an existing QCheckBox as a 34x20 animated pill toggle switch (preserves QCheckBox base class).
void setToggleSwitch(QCheckBox &checkbox);
// Renders an existing QTabBar as an inset capsule segmented controller (preserves QTabBar base class).
void setSegmentedTabs(QTabBar &tabs);
// Marks a compact filter button/combo (26px height) with active highlight support.
void setFilterControl(QWidget &control, bool active = false);

// Put the stage and percentage in a separate visible label, never over the fill.
void setProgress(QProgressBar &progress);
void setInlineProgress(QProgressBar &progress, int width = 110);
void setBusyProgress(QProgressBar &progress);
void updateProgress(QProgressBar &progress, double done, double total);

// Uses the existing message box and button roles. Only explicit activation
// can choose the destructive action; Enter defaults to cancel, Esc cancels.
void setDangerConfirmation(QMessageBox &box, QPushButton &action, QPushButton &cancel);

void polishWidget(QWidget &widget);
// Syncs native Win32 DWM dark titlebar & rounded corners on any top-level window or QMessageBox.
void syncNativeWindowTheme(QWidget &window);

} // namespace phoneshrink::appearance
