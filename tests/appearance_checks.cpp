#include "ui/appearance/art.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/tokens.h"
#include "ui/appearance/widgets.h"
#include "ui/dialogs.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMessageBox>
#include <QPainter>
#include <QProgressBar>
#include <QPushButton>
#include <QSpinBox>
#include <QTabBar>
#include <QTest>
#include <QTimer>
#include <cmath>
#include <stdexcept>

using namespace Qt::StringLiterals;
namespace ap = phoneshrink::appearance;

namespace {
using B = ap::Button;
using G = ap::Glyph;
using S = ap::Status;
using T = ap::Type;

void need(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}

double luminance(QColor c) {
    const auto linear = [](double x) {
        return x <= .04045 ? x / 12.92 : std::pow((x + .055) / 1.055, 2.4);
    };
    return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
}

QJsonArray checkContrast(const QString &themeLabel) {
    const auto &c = ap::colors();
    const auto &t = ap::tokens();
    QJsonArray result;
    const auto verify = [&](const QString &role, QColor a, QColor b, double min) {
        const auto aL = luminance(a), bL = luminance(b);
        const auto ratio = (qMax(aL, bL) + .05) / (qMin(aL, bL) + .05);
        const QString fullRole = themeLabel + u":"_s + role;
        need(ratio >= min, qPrintable(u"contrast %1 = %2 < %3"_s.arg(fullRole).arg(ratio, 0, 'f', 2).arg(min)));
        result.push_back(QJsonObject{{"role", fullRole}, {"ratio", qRound(ratio * 100) / 100.0}, {"minimum", min}});
    };

    // Legacy Colors pairs + extended Token surface pairs
    verify("text/workspace", c.text, c.workspace, 4.5);
    verify("text/surface", c.text, c.surface, 4.5);
    verify("text/cardBg", t.textPrimary, t.cardBg, 4.5);
    verify("text/controlBg", t.textPrimary, t.controlBg, 4.5);
    verify("detail/workspace", c.muted, c.workspace, 4.5);
    verify("detail/surface", c.muted, c.surface, 4.5);
    verify("detail/cardBg", t.textSecondary, t.cardBg, 4.5);
    verify("tertiary/contentBg", t.textTertiary, t.contentBg, 4.5);
    verify("tertiary/cardBg", t.textTertiary, t.cardBg, 4.5);
    verify("media label", c.mediaText, c.media, 4.5);
    verify("primary text", c.onAccent, c.accent, 4.5);
    verify("primary hovered text", c.onAccent, c.accentHover, 4.5);
    verify("primary pressed text", t.onAccent, t.accentPressed, 4.5);
    verify("selection text", c.selectionText, c.selection, 4.5);
    verify("disabled text", c.disabledText, c.disabledSurface, 4.5);
    verify("danger button/surface", c.danger, c.surface, 4.5);
    verify("danger button/cardBg", t.dangerInk, t.cardBg, 4.5);
    verify("field boundary/surface", c.outline, c.surface, 3.0);
    verify("field boundary/workspace", c.outline, c.workspace, 3.0);
    verify("field boundary/cardBg", t.controlOutline, t.cardBg, 3.0);
    verify("keyboard focus/surface", c.focus, c.surface, 3.0);
    verify("keyboard focus/workspace", c.focus, c.workspace, 3.0);
    verify("keyboard focus/cardBg", t.focusRing, t.cardBg, 3.0);
    verify("keyboard focus/selection", c.focus, c.selection, 3.0);
    for (auto s : {S::Neutral, S::Active, S::Warning, S::Danger, S::Success}) {
        const auto value = ap::statusColors(s);
        verify(u"status %1"_s.arg(int(s)), value.ink, value.surface, 4.5);
    }
    return result;
}

bool imageHasVisiblePixels(const QImage &img) {
    if (img.isNull() || img.width() <= 0 || img.height() <= 0) return false;
    for (int y = 0; y < img.height(); ++y) {
        const auto *row = reinterpret_cast<const QRgb *>(img.constScanLine(y));
        for (int x = 0; x < img.width(); ++x) {
            if (qAlpha(row[x]) > 0) return true;
        }
    }
    return false;
}

void checkControlsAndIcons() {
    // 1. Buttons (all 4 roles)
    QPushButton primary(u"主操作"_s), secondary(u"次操作"_s), quiet(u"轻按钮"_s), danger(u"删除"_s);
    ap::setButton(primary, B::Primary);
    ap::setButton(secondary, B::Secondary);
    ap::setButton(quiet, B::Quiet);
    ap::setButton(danger, B::Danger);
    need(primary.property("psButton").toString() == "primary", "psButton primary property");
    need(secondary.property("psButton").toString() == "secondary", "psButton secondary property");
    need(quiet.property("psButton").toString() == "quiet", "psButton quiet property");
    need(danger.property("psButton").toString() == "danger", "psButton danger property");

    // 2. Fields & search field
    QLineEdit field;
    ap::setField(field);
    need(field.property("psField").toBool(), "psField property");
    need(field.minimumHeight() >= ap::metric::control, "field min height");

    QLineEdit search;
    ap::setSearchField(search, u"Ctrl+F"_s);
    need(search.property("psSearch").toBool() && search.isClearButtonEnabled(), "psSearch contract");

    QComboBox combo;
    combo.addItems({u"选项 A"_s, u"选项 B"_s});
    ap::setField(combo);
    QSpinBox spin;
    ap::setField(spin);

    // 3. Toggle switch preserves QCheckBox base class & keyboard contract
    QCheckBox toggle(u"保留备份"_s);
    toggle.setObjectName("productKeepBackup");
    ap::setToggleSwitch(toggle);
    need(toggle.property("psToggle").toBool(), "psToggle property");
    need(!toggle.isChecked(), "toggle initially unchecked");
    toggle.click();
    need(toggle.isChecked(), "toggle click checks QCheckBox");

    // 4. Segmented QTabBar preserves QTabBar base class
    QTabBar tabs;
    tabs.setObjectName("queueViews");
    tabs.addTab(u"待开始"_s);
    tabs.addTab(u"执行中"_s);
    tabs.addTab(u"历史与备份"_s);
    ap::setSegmentedTabs(tabs);
    need(tabs.property("psSegmented").toBool() && tabs.count() == 3, "psSegmented tab bar");

    // 5. Progress bar (6px sleek pill + determinate / busy / resume)
    QProgressBar bar;
    ap::setProgress(bar);
    need(bar.property("psProgress").toBool() && !bar.isTextVisible(), "psProgress property");
    need(bar.height() == ap::metric::progressHeight, "progress bar 6px height");
    ap::updateProgress(bar, 3, 10);
    need(bar.maximum() == 1000 && bar.value() == 300, "determinate progress");
    ap::updateProgress(bar, 0, 0);
    need(bar.maximum() == 1000 && bar.value() == 0, "zero progress");
    ap::setBusyProgress(bar);
    need(bar.minimum() == 0 && bar.maximum() == 0, "busy marquee progress");
    ap::updateProgress(bar, 5, 10);
    need(bar.maximum() == 1000 && bar.value() == 500, "resume determinate after busy progress");

    // 6. Typography & status labels
    QLabel lbl;
    ap::setType(lbl, T::Section);
    ap::setStatus(lbl, S::Success);
    need(!lbl.palette().color(QPalette::WindowText).name().isEmpty(), "status label palette");
    ap::setTabularNumbers(lbl);
    need(lbl.property("psTabular").toBool(), "tabular numbers helper");

    // 7. Reduced motion in offscreen
    need(ap::isReducedMotion() && ap::animDuration(160) == 0, "offscreen must zero animations");

    // 8. All 58 glyphs render cleanly (monochrome + duotone), preserving first 12 legacy enum indices
    need(int(G::Back) == 0 && int(G::Phone) == 4 && int(G::Warning) == 9 && int(G::Refresh) == 11,
         "original 12 Glyph enum values must stay immutable");
    need(ap::kGlyphCount >= 48, "at least 48 glyphs required");
    for (int i = 0; i < ap::kGlyphCount; ++i) {
        const auto g = static_cast<G>(i);
        const QPixmap pm = ap::icon(g, ap::colors().text).pixmap(QSize(24, 24));
        need(!pm.isNull() && pm.width() > 0 && pm.height() > 0 && imageHasVisiblePixels(pm.toImage()),
             "glyph renders non-empty visible pixmap");
        const QPixmap duo = ap::duotoneIcon(g, ap::colors().accent).pixmap(QSize(24, 24));
        need(!duo.isNull() && imageHasVisiblePixels(duo.toImage()), "duotone glyph renders");
    }
}

void checkCompositeWidgetsAndArt() {
    QWidget host;
    host.resize(640, 480);
    auto *lay = new QVBoxLayout(&host);

    // SettingsCard
    auto *card = new ap::SettingsCard(u"外观"_s, &host);
    card->setFooterText(u"跟随 Windows 深浅模式"_s);
    auto *sw = new QCheckBox(u"通透质感"_s);
    ap::setToggleSwitch(*sw);
    card->addRow(u"窗口材质"_s, sw, u"Windows 11 可用"_s);
    auto *combo = new QComboBox;
    combo->addItems({u"均衡"_s, u"体积优先"_s});
    card->addRow(u"质量档位"_s, combo);
    need(card->rowCount() == 2, "SettingsCard row count");
    lay->addWidget(card);

    // SegmentedGroup preserving QPushButton objectName & base class
    auto *seg = new ap::SegmentedGroup(&host);
    auto *btnVideo = new QPushButton(u"视频"_s);
    btnVideo->setObjectName("mediaVideo");
    btnVideo->setCheckable(true);
    btnVideo->setChecked(true);
    auto *btnImage = new QPushButton(u"图片"_s);
    btnImage->setObjectName("mediaImage");
    btnImage->setCheckable(true);
    seg->addButton(btnVideo);
    seg->addButton(btnImage);
    need(seg->findChild<QPushButton *>("mediaVideo") == btnVideo, "SegmentedGroup preserves mediaVideo QPushButton");
    need(seg->findChild<QPushButton *>("mediaImage") == btnImage, "SegmentedGroup preserves mediaImage QPushButton");
    need(seg->activeButton() == btnVideo, "SegmentedGroup tracks checked button");
    btnVideo->setChecked(false);
    btnImage->setChecked(true);
    need(seg->activeButton() == btnImage, "SegmentedGroup updates active button");
    lay->addWidget(seg);

    // StatusBadge & StatusDot
    auto *badge = new ap::StatusBadge(u"已连接"_s, S::Success, &host);
    badge->setPulsing(true);
    need(badge->text() == u"已连接"_s && badge->status() == S::Success, "StatusBadge state");
    lay->addWidget(badge);
    auto *dot = new ap::StatusDot(S::Active, &host);
    dot->setPulsing(true);
    lay->addWidget(dot);

    // CalloutBanner
    auto *banner = new ap::CalloutBanner(u"将使用硬件编码器 HEVC"_s, S::Active, &host);
    banner->setGlyph(G::Cpu);
    need(banner->text().contains(u"HEVC"_s), "CalloutBanner text");
    lay->addWidget(banner);

    // DisclosureSection
    auto *disc = new ap::DisclosureSection(u"高级设置"_s, &host);
    disc->toggleButton()->setObjectName("productPhotoAdvanced");
    auto *inner = new QLabel(u"压缩力度"_s);
    disc->setContent(inner);
    need(!disc->isExpanded() && inner->isHidden(), "DisclosureSection starts collapsed");
    disc->setExpanded(true);
    need(disc->isExpanded() && !inner->isHidden(), "DisclosureSection expands");
    lay->addWidget(disc);

    // StorageBar
    auto *sbar = new ap::StorageBar(&host);
    const auto &t = ap::tokens();
    sbar->setSegments({
        {u"原件备份"_s, 256 * 1024 * 1024LL, t.storageBackup, {}},
        {u"临时缓存"_s, 96 * 1024 * 1024LL, t.storageTemp, {}},
        {u"缩略图"_s, 32 * 1024 * 1024LL, t.storageThumb, {}},
    });
    need(sbar->segments().size() == 3 && sbar->totalBytes() == (256 + 96 + 32) * 1024 * 1024LL, "StorageBar totals");
    lay->addWidget(sbar);

    // ElidedLabel & Spinner
    auto *elided = new ap::ElidedLabel(u"/storage/emulated/0/DCIM/Camera/VID_20261211_123456.mp4"_s, Qt::ElideMiddle, &host);
    lay->addWidget(elided);
    auto *spinner = new ap::Spinner(20, &host);
    lay->addWidget(spinner);

    // Render entire composite host into an image to verify zero paint crashes
    host.show();
    QCoreApplication::processEvents();
    const QPixmap rendered = host.grab();
    need(!rendered.isNull() && imageHasVisiblePixels(rendered.toImage()), "composite widgets render cleanly");

    // ToastChip offscreen safety
    auto *chip = ap::ToastChip::showNear(badge, u"已复制"_s, S::Success, 100);
    need(chip != nullptr, "ToastChip created");
    chip->close();

    // Art renderers (folder icon + all 6 illustrations + spinner)
    QImage artImg(96, 96, QImage::Format_ARGB32_Premultiplied);
    for (bool dark : {false, true}) {
        artImg.fill(Qt::transparent);
        QPainter p(&artImg);
        ap::paintFolderIcon(p, QRectF(8, 12, 80, 72), dark, false);
        need(imageHasVisiblePixels(artImg), "folder art renders");
    }
    artImg.fill(Qt::transparent);
    {
        QPainter p(&artImg);
        ap::paintFolderIcon(p, QRectF(8, 12, 80, 72), false, true);
        need(imageHasVisiblePixels(artImg), "high contrast folder art renders");
    }
    for (auto ill : {ap::Illustration::ConnectPhone, ap::Illustration::AuthorizeUsb,
                     ap::Illustration::Disconnected, ap::Illustration::EmptyFolder,
                     ap::Illustration::EmptySearch, ap::Illustration::Transfer}) {
        artImg.fill(Qt::transparent);
        QPainter p(&artImg);
        ap::paintIllustration(p, QRectF(8, 8, 80, 80), ill);
        need(imageHasVisiblePixels(artImg), "illustration renders");
    }
    artImg.fill(Qt::transparent);
    {
        QPainter p(&artImg);
        ap::paintSpinner(p, QRectF(24, 24, 48, 48), 45.0);
        need(imageHasVisiblePixels(artImg), "spinner renders");
    }
}

void checkWindowChromeOffscreenSafety() {
    // QMainWindow integration
    QMainWindow mw;
    mw.setWindowTitle(u"PhoneShrink"_s);
    auto *chrome = ap::WindowChrome::attach(&mw, {ap::WindowChrome::Kind::MainWindow});
    need(chrome != nullptr && ap::WindowChrome::forWindow(&mw) == chrome, "WindowChrome attach on QMainWindow");
    need(!chrome->isCustomChromeActive(), "WindowChrome bypasses Win32 DWM hooks in offscreen");
    auto *tbBtn = new QPushButton(u"视频"_s);
    tbBtn->setObjectName("chromeTestBtn");
    chrome->contentLayout()->addWidget(tbBtn);
    mw.resize(1000, 615);
    mw.show();
    QCoreApplication::processEvents();
    need(mw.findChild<QPushButton *>("chromeTestBtn") == tbBtn, "titleBar content remains discoverable via findChild");
    mw.hide();

    // QDialog integration + Windows button order helper
    QDialog dlg;
    auto *root = phoneshrink::makeBlock(&dlg, 12, 16);
    auto *dchrome = ap::WindowChrome::attach(&dlg, {ap::WindowChrome::Kind::Dialog});
    dchrome->insertIntoLayout(root);
    auto *primary = phoneshrink::makeButton(u"保存"_s, "dlgSave", B::Primary, &dlg);
    auto *cancel = phoneshrink::makeButton(u"取消"_s, "dlgCancel", B::Secondary, &dlg);
    root->addLayout(phoneshrink::makeDialogButtonRow(primary, cancel));
    phoneshrink::configureDialog(dlg, u"设置"_s);
    dlg.resize(420, 220);
    dlg.show();
    QCoreApplication::processEvents();
    need(primary->geometry().right() < cancel->geometry().left(),
         "Windows dialog button order: [Primary] must be left of [Cancel]");
    dlg.hide();
}

void checkDangerDialog() {
    QWidget owner;
    owner.show();
    for (auto closing : {Qt::Key_Return, Qt::Key_Escape, Qt::Key_Space}) {
        QMessageBox box(QMessageBox::Warning, u"确认替换"_s, u"确认将选中文件加入替换队列？"_s,
                        QMessageBox::Yes | QMessageBox::No, &owner);
        auto *action = static_cast<QPushButton *>(box.button(QMessageBox::Yes));
        auto *cancel = static_cast<QPushButton *>(box.button(QMessageBox::No));
        ap::setDangerConfirmation(box, *action, *cancel);
        QTimer::singleShot(0, &box, [&] {
            if (QApplication::focusWidget() == cancel) QTest::keyClick(cancel, Qt::Key_Tab);
            if (QApplication::focusWidget() != action) action->setFocus(Qt::TabFocusReason);
            QTest::keyClick(action, closing);
        });
        QTimer::singleShot(1000, &box, &QMessageBox::reject);
        const auto result = box.exec();
        need(result == (closing == Qt::Key_Space ? QMessageBox::Yes : QMessageBox::No) &&
             !action->autoDefault() && !action->isDefault(), "dangerous Enter/Esc/Space contract");
    }

    // Verify dialogs.h makeConfirmBox maintains the exact danger safety contract
    std::unique_ptr<QMessageBox> box(phoneshrink::makeConfirmBox(
        &owner, u"清理缓存"_s, u"确认清理所选缓存？"_s, u"确认清理"_s, B::Danger));
    auto *yesBtn = static_cast<QPushButton *>(box->button(QMessageBox::Yes));
    auto *noBtn = static_cast<QPushButton *>(box->button(QMessageBox::No));
    need(!yesBtn->autoDefault() && !yesBtn->isDefault() && box->defaultButton() == noBtn && box->escapeButton() == noBtn,
         "dialogs.h makeConfirmBox danger contract");
}

} // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() < 3 || !QDir(args[1]).exists()) return 2;
    const bool system = args.contains("--system-palette");
    if (system) {
        auto p = app.palette();
        for (auto role : {QPalette::Window, QPalette::Base, QPalette::AlternateBase, QPalette::Button})
            p.setColor(role, QColor("#101010"));
        for (auto role : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText})
            p.setColor(role, QColor("#FFFFFF"));
        p.setColor(QPalette::Highlight, QColor("#FFF080"));
        p.setColor(QPalette::Accent, QColor("#FFF080"));
        p.setColor(QPalette::HighlightedText, QColor("#111111"));
        p.setColor(QPalette::Disabled, QPalette::ButtonText, QColor("#B6B6B6"));
        app.setPalette(p);
    }
    const auto initialFont = app.font();
    const auto initialPalette = app.palette();
    ap::install(app, system ? ap::Mode::System : ap::Mode::Automatic);

    QJsonObject report{{"case", system ? "injected system palette" : "light + dark theme"}};
    int exitCode = 0;
    try {
        // String round-trips for persisted preferences
        need(ap::themePreferenceFromString(ap::themePreferenceToString(ap::ThemePreference::Light)) == ap::ThemePreference::Light,
             "themePreference light roundtrip");
        need(ap::themePreferenceFromString(ap::themePreferenceToString(ap::ThemePreference::Dark)) == ap::ThemePreference::Dark,
             "themePreference dark roundtrip");
        need(ap::themePreferenceFromString(ap::themePreferenceToString(ap::ThemePreference::System)) == ap::ThemePreference::System,
             "themePreference system roundtrip");
        need(ap::backdropPreferenceFromString(ap::backdropPreferenceToString(ap::BackdropPreference::Opaque)) == ap::BackdropPreference::Opaque,
             "backdropPreference opaque roundtrip");

        if (system) {
            need(ap::usesSystemPalette() && app.font() == initialFont && app.palette() == initialPalette &&
                 ap::colors().selection == initialPalette.color(QPalette::Highlight) &&
                 !app.styleSheet().contains("#245bc4", Qt::CaseInsensitive) &&
                 !app.styleSheet().contains("#0066d6", Qt::CaseInsensitive),
                 "system palette/style must not be overwritten");
            checkControlsAndIcons();
            checkCompositeWidgetsAndArt();
            checkWindowChromeOffscreenSafety();
        } else {
            need(!ap::usesSystemPalette(), "automatic mode picked system palette");
            need(QFontDatabase::families().contains(u"Inter"_s), "bundled Inter font must load from fonts.qrc");

            int busEvents = 0;
            QObject::connect(&ap::ThemeBus::instance(), &ap::ThemeBus::themeChanged, &app, [&]() { ++busEvents; });

            // Light theme full verification
            ap::setThemePreference(ap::ThemePreference::Light);
            need(!ap::isDarkTheme() && ap::tokens().resolved == ap::ResolvedTheme::Light, "Light theme active");
            report["contrastLight"] = checkContrast(u"light"_s);
            checkControlsAndIcons();
            checkCompositeWidgetsAndArt();
            checkWindowChromeOffscreenSafety();
            checkDangerDialog();

            // Live switch to Dark theme + full WCAG AA & widget verification
            const int beforeDark = busEvents;
            ap::setThemePreference(ap::ThemePreference::Dark);
            need(busEvents > beforeDark, "ThemeBus emitted themeChanged on Dark switch");
            need(ap::isDarkTheme() && ap::tokens().resolved == ap::ResolvedTheme::Dark, "Dark theme active");
            report["contrastDark"] = checkContrast(u"dark"_s);
            checkControlsAndIcons();
            checkCompositeWidgetsAndArt();
            checkWindowChromeOffscreenSafety();

            // Switch back to Light cleanly
            ap::setThemePreference(ap::ThemePreference::Light);
            need(!ap::isDarkTheme(), "Live return to Light theme");
        }
        report["glyphCount"] = ap::kGlyphCount;
        report["result"] = "pass";
    } catch (const std::exception &e) {
        report["result"] = "fail";
        report["error"] = QString::fromUtf8(e.what());
        qCritical("%s", e.what());
        exitCode = 1;
    }
    QFile f(QDir(args[1]).filePath("appearance.json"));
    const auto json = QJsonDocument(report).toJson();
    if (!f.open(QIODevice::WriteOnly) || f.write(json) != json.size()) return 2;
    return exitCode;
}
