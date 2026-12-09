#include "ui/product.h"
#include "device/protocol.h"
#include "media/desk.h"
#include "media/presets.h"
#include "mtp/transaction.h"
#include "runtime/local_path.h"
#include "runtime/startup.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/icons.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include "ui/browser.h"
#include "ui/dialogs.h"
#include "ui/hardware_dialog.h"
#include "ui/photo_batch_dialog.h"
#include <QActionGroup>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QMenu>
#include <QPainter>
#include <QProgressBar>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTextDocument>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace phoneshrink {
namespace {
using namespace Qt::StringLiterals;
using appearance::Button;
using appearance::Glyph;
using appearance::Status;
using appearance::Type;
namespace space = appearance::space;
namespace metric = appearance::metric;

constexpr const char *kPhotoPresetFile = "photo-presets.json";
constexpr qint64 kLargeCacheWarnBytes = 512LL << 20;

bool validPhotoPreset(const QJsonObject &json) { return PhotoCompression::fromJson(json).has_value(); }

QIcon roleIcon(Glyph g, Button role) {
    if (appearance::usesSystemPalette()) return appearance::icon(g);
    const auto &t = appearance::tokens();
    if (role == Button::Primary) return appearance::icon(g, t.onAccent);
    if (role == Button::Danger) return appearance::icon(g, t.dangerInk);
    return appearance::icon(g);
}

class StatusBarFrame final : public QFrame {
public:
    explicit StatusBarFrame(QWidget *parent = nullptr) : QFrame(parent) {
        setFrameShape(QFrame::NoFrame);
        setFixedHeight(metric::statusBarMain);
        setAttribute(Qt::WA_StyledBackground, false);
        connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, [this] { update(); });
    }
protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = appearance::tokens();
        QPainter p(this);
        if (appearance::usesSystemPalette()) {
            p.fillRect(rect(), palette().color(QPalette::Window));
            p.setPen(QPen(palette().color(QPalette::Mid), 1.0));
            p.drawLine(0, 0, width(), 0);
            return;
        }
        p.fillRect(rect(), t.statusBarBg);
        const qreal dpr = devicePixelRatioF() > 0 ? devicePixelRatioF() : 1.0;
        const qreal y = (std::floor(0.5 * dpr) + 0.5) / dpr;
        p.setPen(QPen(t.hairline, 1.0));
        p.drawLine(QPointF(0.0, y), QPointF(width(), y));
    }
};

class StripDivider final : public QWidget {
public:
    explicit StripDivider(int h = 14, QWidget *parent = nullptr) : QWidget(parent) {
        setFixedSize(1, h);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, [this] { update(); });
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), appearance::usesSystemPalette() ? palette().color(QPalette::Mid) : appearance::tokens().hairline);
    }
};

// Small 8px colored category indicator dot used beside Cache Manager cleanup checkboxes.
class CategoryDot final : public QWidget {
public:
    enum class Kind { Backup, Temp, Thumb };
    explicit CategoryDot(Kind k, QWidget *parent = nullptr) : QWidget(parent), kind_(k) {
        setFixedSize(10, 24);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
        connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, [this] { update(); });
    }
protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = appearance::tokens();
        const QColor col = appearance::usesSystemPalette()
            ? palette().color(QPalette::Highlight)
            : (kind_ == Kind::Backup ? t.storageBackup : kind_ == Kind::Temp ? t.storageTemp : t.storageThumb);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        p.setBrush(col);
        p.drawEllipse(QPointF(width() * 0.5, height() * 0.5), 4.0, 4.0);
    }
private:
    Kind kind_;
};
} // namespace

Product::Product(Browser &b, queue::Queue &q, queue::Source &source, media::Tools t, const QString &preferences,
                 std::shared_ptr<const queue::ImageProcessor> codec, mtp::TransactionWriter *w)
    : browser(b), jobs(q), trialSource(source), tools(std::move(t)), images(std::move(codec)), writer(w),
      window(q, &b, tools.root, preferences, tools, true),
      preferencesPath(preferences),
      videoTrial(std::make_unique<VideoTrialLauncher>(b, source, tools, this)) {
    if (writer) window.setConnectionSelected(false);
    browser.installEventFilter(this);

    // §6 Video Compression Inspector Section
    auto *card = new QFrame;
    card->setObjectName("compression");
    card->setFrameShape(QFrame::NoFrame);
    auto *form = makeBlock(card, space::small, 0);
    form->addWidget(makeHairline(card));

    auto *hl = new QHBoxLayout;
    hl->setSpacing(space::tight);
    auto *title = makeLabel(u"压缩设置"_s);
    appearance::setType(*title, Type::Section);
    hl->addWidget(title, 1);
    trialButton = makeButton(u"试压对比…"_s, "productTrialOpen");
    trialButton->setIcon(appearance::icon(Glyph::Columns2));
    trialButton->setIconSize({14, 14});
    advanced = makeButton(u"高级…"_s, "productAdvanced", Button::Quiet);
    advanced->setIcon(appearance::icon(Glyph::Sliders));
    advanced->setIconSize({14, 14});
    hl->addWidget(trialButton);
    hl->addWidget(advanced);
    form->addLayout(hl);

    quickPanel = new media::QuickPanel(card, [this](const media::Settings &next) {
        if (next.player != settings.player) automaticTarget = false;
        settings = next; syncSettings();
    });
    form->addWidget(quickPanel);

    compressionBanner = new appearance::CalloutBanner({}, Status::Neutral, card);
    compressionBanner->setGlyph(Glyph::Cpu);
    compressionMeta = compressionBanner->label();
    compressionMeta->setObjectName("compressionMeta");
    form->addWidget(compressionBanner);

    auto *backupCard = new appearance::SettingsCard({}, card);
    backupCard->setRowPadding(12, 8);
    keepOriginal = new QCheckBox(u"在电脑保留原件备份"_s);
    keepOriginal->setObjectName("productKeepBackup");
    keepOriginal->setChecked(window.keepsBackupByDefault());
    appearance::setField(*keepOriginal);
    appearance::setToggleSwitch(*keepOriginal);
    backupCard->addFullRow(keepOriginal);
    form->addWidget(backupCard);

    videoWriteBanner = new appearance::CalloutBanner({}, Status::Neutral, card);
    videoWriteHint = videoWriteBanner->label();
    videoWriteBanner->hide();
    videoWriteHint->hide();
    form->addWidget(videoWriteBanner);

    // §6 Image Compression Inspector Section
    auto *stillCard = new QFrame;
    stillCard->setObjectName("imageCompression");
    stillCard->setFrameShape(QFrame::NoFrame);
    auto *stillForm = makeBlock(stillCard, space::small, 0);
    stillForm->addWidget(makeHairline(stillCard));

    auto *stillTitle = makeLabel(u"图片压缩"_s);
    appearance::setType(*stillTitle, Type::Section);
    stillForm->addWidget(stillTitle);

    auto *savedPhotoCard = new appearance::SettingsCard({}, stillCard);
    savedPhotoCard->setRowPadding(12, 8);
    savedPhoto = new QComboBox;
    savedPhoto->setObjectName("productSavedPhotoPreset");
    savedPhoto->setAccessibleName(u"我的图片预设"_s);
    savedPhoto->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    savedPhoto->setMinimumContentsLength(10);
    savedPhoto->setMinimumWidth(156);
    appearance::setField(*savedPhoto);
    savedPhotoCard->addRow(u"我的预设"_s, savedPhoto);
    savedPhotoCard->setVisible(bool(images));
    stillForm->addWidget(savedPhotoCard);

    photoFields = new PhotoSettingsFields(stillCard, "product", true);
    stillForm->addWidget(photoFields);
    photoFields->jpeg->setEnabled(bool(images));

    auto *photoOptionsCard = new appearance::SettingsCard({}, stillCard);
    photoOptionsCard->setRowPadding(12, 8);
    photoIndividual = new QCheckBox(u"入队前逐张调整"_s);
    photoIndividual->setObjectName("productPhotoIndividual");
    appearance::setField(*photoIndividual);
    appearance::setToggleSwitch(*photoIndividual);
    photoOptionsCard->addFullRow(photoIndividual);

    imageKeepOriginal = new QCheckBox(u"在电脑保留原件备份"_s);
    imageKeepOriginal->setObjectName("productImageKeepBackup");
    imageKeepOriginal->setChecked(keepOriginal->isChecked());
    appearance::setField(*imageKeepOriginal);
    appearance::setToggleSwitch(*imageKeepOriginal);
    photoOptionsCard->addFullRow(imageKeepOriginal);
    stillForm->addWidget(photoOptionsCard);

    connect(keepOriginal, &QCheckBox::toggled, this, [this](bool on) {
        if (imageKeepOriginal && imageKeepOriginal->isChecked() != on) {
            const QSignalBlocker blocker(imageKeepOriginal);
            imageKeepOriginal->setChecked(on);
        }
        refreshConnectionActions();
    });
    connect(imageKeepOriginal, &QCheckBox::toggled, this, [this](bool on) {
        if (keepOriginal && keepOriginal->isChecked() != on) {
            const QSignalBlocker blocker(keepOriginal);
            keepOriginal->setChecked(on);
        }
        refreshConnectionActions();
    });
    connect(savedPhoto, &QComboBox::activated, this, [this](int idx) {
        if (const auto c = PhotoCompression::fromJson(photoPresets[savedPhoto->itemData(idx).toString()].toObject())) photoFields->setValue(*c);
        syncPhotoPresets();
        refreshConnectionActions();
    });
    for (auto *box : photoFields->findChildren<QComboBox *>()) connect(box, &QComboBox::currentIndexChanged, this, [this] {
        syncPhotoPresets();
        refreshConnectionActions();
    });
    connect(photoFields->quality, &QSpinBox::valueChanged, this, [this] { syncPhotoPresets(); });
    connect(photoFields->stripCapture, &QCheckBox::toggled, this, [this] { syncPhotoPresets(); });

    imageTrialButton = makeButton(u"试压对比…"_s, "productImageTrialOpen");
    imageTrialButton->setIcon(appearance::icon(Glyph::Columns2));
    imageTrialButton->setIconSize({14, 14});
    stillForm->addWidget(imageTrialButton);

    imageWriteBanner = new appearance::CalloutBanner({}, Status::Neutral, stillCard);
    imageWriteHint = imageWriteBanner->label();
    imageWriteHint->setObjectName("productImageWriteHint");
    imageWriteBanner->hide();
    imageWriteHint->hide();
    stillForm->addWidget(imageWriteBanner);

    // §7 Refined 36px Bottom Status Bar (#queueStrip)
    auto *strip = new StatusBarFrame;
    strip->setObjectName("queueStrip");
    auto *stripRow = new QHBoxLayout(strip);
    stripRow->setContentsMargins(14, 0, 10, 0);
    stripRow->setSpacing(space::small);

    queueDot = new appearance::StatusDot(Status::Neutral, strip);
    stripRow->addWidget(queueDot, 0, Qt::AlignVCenter);

    auto *elidedStatus = new appearance::ElidedLabel({}, Qt::ElideRight, strip);
    elidedStatus->setObjectName("productStatus");
    appearance::setType(*elidedStatus, Type::Detail);
    appearance::setTabularNumbers(*elidedStatus);
    queueStatus = elidedStatus;
    stripRow->addWidget(queueStatus, 1, Qt::AlignVCenter);

    queueBar = new QProgressBar(strip);
    queueBar->setObjectName("productQueueProgress");
    appearance::setInlineProgress(*queueBar, 110);
    queueBar->hide();
    stripRow->addWidget(queueBar, 0, Qt::AlignVCenter);

    stripRow->addWidget(new StripDivider(14, strip), 0, Qt::AlignVCenter);

    cacheButton = makeButton(u"缓存 0 B"_s, "productCache", Button::Quiet);
    cacheButton->setIcon(appearance::icon(Glyph::HardDrive));
    cacheButton->setIconSize({14, 14});
    appearance::setFilterControl(*cacheButton, false);
    appearance::setTabularNumbers(*cacheButton);
    cacheButton->setToolTip(u"查看本机缓存占用明细（原件备份、任务临时缓存、缩略图缓存）并手动清理"_s);
    stripRow->addWidget(cacheButton, 0, Qt::AlignVCenter);

    stripRow->addWidget(new StripDivider(14, strip), 0, Qt::AlignVCenter);

    openQueueButton = makeButton(u"打开队列"_s, "productOpenQueue", Button::Quiet);
    openQueueButton->setIcon(appearance::icon(Glyph::Queue));
    openQueueButton->setIconSize({14, 14});
    appearance::setFilterControl(*openQueueButton, false);
    appearance::setTabularNumbers(*openQueueButton);
    stripRow->addWidget(openQueueButton, 0, Qt::AlignVCenter);

    stripRow->addWidget(new StripDivider(14, strip), 0, Qt::AlignVCenter);

    auto *historyButton = makeButton(u"历史与备份"_s, "productHistory", Button::Quiet);
    historyButton->setIcon(appearance::icon(Glyph::History));
    historyButton->setIconSize({14, 14});
    appearance::setFilterControl(*historyButton, false);
    stripRow->addWidget(historyButton, 0, Qt::AlignVCenter);

    // §1 Top-Bar More (⋯) Menu with Lucide Icons + Quick Theme Switch
    auto *utilities = makeButton({}, "productTools", Button::Quiet);
    utilities->setAccessibleName(u"更多"_s);
    utilities->setIcon(appearance::icon(Glyph::More));
    utilities->setIconSize({16, 16});
    utilities->setFixedSize(32, 30);
    utilities->setProperty("psHideMenuArrow", true);
    utilities->setToolTip(u"硬件检测、管理预设、软件设置与外观切换"_s);

    auto *menu = new QMenu(utilities);
    auto *hardwareItem = menu->addAction(appearance::icon(Glyph::Cpu), u"硬件检测…"_s);
    hardwareItem->setObjectName("productHardware");
    auto *presetsItem = menu->addAction(appearance::icon(Glyph::Sliders), u"管理预设…"_s);
    presetsItem->setObjectName("productManage");
    auto *settingsItem = menu->addAction(appearance::icon(Glyph::Settings), u"软件设置…"_s);
    settingsItem->setObjectName("productSettings");
    menu->addSeparator();

    auto *themeGroup = new QActionGroup(menu);
    themeGroup->setExclusive(true);
    const auto addThemeAction = [&](const char *objName, Glyph g, const QString &label, appearance::ThemePreference pref) {
        auto *act = menu->addAction(appearance::icon(g), label);
        act->setObjectName(objName);
        act->setCheckable(true);
        themeGroup->addAction(act);
        connect(act, &QAction::triggered, this, [this, pref] {
            appearance::setThemePreference(pref);
            if (!preferencesPath.isEmpty()) {
                runtime::writeAppearanceTheme(preferencesPath, appearance::themePreferenceToString(pref));
            }
        });
        return act;
    };
    themeSystemAction = addThemeAction("productThemeSystem", Glyph::Monitor, u"外观：跟随系统"_s, appearance::ThemePreference::System);
    themeLightAction = addThemeAction("productThemeLight", Glyph::Sun, u"外观：浅色"_s, appearance::ThemePreference::Light);
    themeDarkAction = addThemeAction("productThemeDark", Glyph::Moon, u"外观：深色"_s, appearance::ThemePreference::Dark);
    utilities->setMenu(menu);

    // §5 Multi-Selection Action Bar Controls
    const auto makeActionBar = [](QComboBox *&purpose, const char *pId, QPushButton *&btn, const char *bId) {
        auto *wrap = new QWidget;
        auto *row = new QHBoxLayout(wrap);
        row->setContentsMargins(0, 0, 0, 0);
        row->setSpacing(space::small);
        purpose = new QComboBox;
        purpose->setObjectName(pId);
        purpose->setAccessibleName(u"保存去向"_s);
        purpose->setIconSize({14, 14});
        const std::array<std::pair<queue::OutputMode, Glyph>, 3> destinations = {{
            {queue::OutputMode::Computer, Glyph::Download},
            {queue::OutputMode::PhoneCopy, Glyph::Copy},
            {queue::OutputMode::PhoneReplace, Glyph::ArrowRightLeft},
        }};
        for (const auto &[m, g] : destinations) {
            purpose->addItem(appearance::icon(g), queue::modeText(m), int(m));
        }
        appearance::setField(*purpose);
        row->addWidget(purpose);
        btn = makeButton(u"加入队列"_s, bId, Button::Primary);
        btn->setIcon(roleIcon(Glyph::Plus, Button::Primary));
        btn->setIconSize({14, 14});
        btn->setToolTip(u"先加入待开始清单；点「开始任务」才按所选去向处理。"_s);
        row->addWidget(btn);
        return wrap;
    };
    browser.installProduct(card, strip, utilities, makeActionBar(videoPurpose, "productVideoPurpose", computerEnqueue, "productEnqueueComputer"),
                           stillCard, makeActionBar(imagePurpose, "productImagePurpose", imageComputer, "productImageComputer"));
    settings = media::withQuickPreset(settings, media::PresetBalanced); settings.player = media::Player::Compatible; settings.phone = media::Phone::Ask;
    presets = media::readPresets(tools.workspace); syncSettings(); loadPhotoPresets();

    connect(computerEnqueue, &QPushButton::clicked, this, [this] { enqueue(selectedDestination(false)); });
    connect(imageComputer, &QPushButton::clicked, this, [this] { enqueuePhotos(selectedDestination(true)); });
    for (auto *box : {videoPurpose, imagePurpose}) connect(box, &QComboBox::currentIndexChanged, this, &Product::refreshConnectionActions);
    connect(advanced, &QPushButton::clicked, this, [this] {
        const QPointer<Product> self(this);
        if (auto next = media::editAdvanced(&browser, settings, jobs.capabilities(), true); next && self) {
            if (next->player != self->settings.player) self->automaticTarget = false;
            self->settings = *next; self->syncSettings();
        }
    });
    connect(trialButton, &QPushButton::clicked, this, &Product::startTrial);
    connect(imageTrialButton, &QPushButton::clicked, this, &Product::startImageTrial);
    connect(cacheButton, &QPushButton::clicked, this, [this] { openCacheManager(&browser); });
    connect(openQueueButton, &QPushButton::clicked, &window, &queue::Window::showQueue);
    connect(historyButton, &QPushButton::clicked, &window, &queue::Window::showHistory);
    connect(hardwareItem, &QAction::triggered, this, &Product::showHardware);
    connect(presetsItem, &QAction::triggered, this, &Product::openPresets);
    connect(settingsItem, &QAction::triggered, this, [this] {
        const auto before = window.keepsBackupByDefault(); window.showSettings();
        if (before != window.keepsBackupByDefault()) keepOriginal->setChecked(window.keepsBackupByDefault());
        refreshCacheStatus();
    });
    window.setCacheManager(
        [this] { return totalCacheBytes(); },
        [this](QWidget *parent) { openCacheManager(parent); },
        [this] { return workDirectorySwitchBlockedReason(); },
        [this] { syncCacheDirectory(); pruneHistoryAndPersist(); refreshCacheStatus(); });
    cacheRefreshTimer.setSingleShot(true);
    cacheRefreshTimer.setInterval(800);
    connect(&cacheRefreshTimer, &QTimer::timeout, this, &Product::refreshCacheStatus);
    connect(&browser, &Browser::thumbnailCacheChanged, this, [this] { scheduleCacheRefresh(1500); });
    const auto modeControls = [this, utilities, hardwareItem] {
        const bool still = browser.mediaKind() == MediaKind::Image;
        hardwareItem->setVisible(!still);
        utilities->setToolTip(still ? u"管理预设、软件设置与外观切换"_s : u"硬件检测、管理预设、软件设置与外观切换"_s);
    };
    modeControls();
    connect(&browser, &Browser::librarySnapshotChanged, this, [this, modeControls] { imageTrialSourceChanged(); modeControls(); refreshSettings(); renderProgress(); });
    connect(&browser, &Browser::focusChanged, this, &Product::refreshSettings);
    connect(&browser, &Browser::mediaSelectionChanged, this, &Product::refreshSettings);
    const auto selectDevice = [this] { jobs.selectDraftDevice(browser.currentDevice(), browser.mtpDevice()); };
    selectDevice();
    connect(&browser, &Browser::deviceChanged, this, [this, selectDevice] { selectDevice(); imageTrialSourceChanged(); syncSettings(); });
    connect(&browser, &Browser::queueRequested, &window, &queue::Window::showQueue);
    connect(&jobs, &queue::Queue::changed, this, [this] { syncCacheDirectory(); refreshSettings(); progress(); scheduleCacheRefresh(800); });
    connect(&jobs, &queue::Queue::advanced, this, &Product::progress);
    browser.catalog()->setProcessed([this](const CatalogRow &r) { return r.mtp ? jobs.processed(browser.mtpDevice(), r.mtp->source) : jobs.processed(browser.currentDevice(), r.file); });
    connect(&jobs, &queue::Queue::processedChanged, browser.catalog(), &CatalogModel::refreshProcessed);
    connect(&jobs, &queue::Queue::mediaReplaced, &browser, &Browser::mediaReplaced);
    connect(&jobs, &queue::Queue::mtpMediaUpdated, &browser, &Browser::mtpMediaUpdated);
    connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, this, &Product::applyTheme);

    applyTheme();
    syncCacheDirectory();
    jobs.discover(); progress(); refreshCacheStatus();
}

Product::~Product() {
    browser.catalog()->setProcessed({}); browser.removeEventFilter(this); mtp::Library::cancel(identifying);
    videoTrial.reset(); delete imageTrial.data(); delete hardware.data();
}

void Product::syncQueueStatusPalette() {
    if (!queueStatus) return;
    const auto &t = appearance::tokens();
    QPalette pal = queueStatus->palette();
    const QColor ink = queueStatusWarning ? appearance::statusColors(Status::Warning).ink
                     : queueStatusActive  ? t.textPrimary
                                          : t.textSecondary;
    pal.setColor(QPalette::WindowText, ink);
    queueStatus->setPalette(pal);
    queueStatus->update();
}

void Product::applyTheme() {
    const auto pref = appearance::themePreference();
    if (themeSystemAction) themeSystemAction->setChecked(pref == appearance::ThemePreference::System);
    if (themeLightAction) themeLightAction->setChecked(pref == appearance::ThemePreference::Light);
    if (themeDarkAction) themeDarkAction->setChecked(pref == appearance::ThemePreference::Dark);

    if (computerEnqueue) computerEnqueue->setIcon(roleIcon(Glyph::Plus, Button::Primary));
    if (imageComputer) imageComputer->setIcon(roleIcon(Glyph::Plus, Button::Primary));
    if (cacheButton) {
        const bool warn = cacheButton->property("psFilterActive").toBool();
        cacheButton->setIcon(warn && !appearance::usesSystemPalette()
            ? appearance::icon(Glyph::HardDrive, appearance::tokens().selectionText)
            : appearance::icon(Glyph::HardDrive));
    }
    syncQueueStatusPalette();
}

bool Product::transferBusy() const { return (videoTrial && videoTrial->pulling()) || (imageTrial && imageTrial->pulling()); }
bool Product::busyUi() const { return transferBusy() || bool(identifying) || (imageTrial && (imageTrial->working() || imageTrial->prompting())); }

bool Product::selectConnectionMode(ConnectionMode mode) {
    if ((videoTrial && videoTrial->active()) || imageTrial || transferBusy() || identifying) {
        showMessage(&browser, QMessageBox::Information, u"暂不能切换"_s, transferBusy() || identifying
            ? u"请等待当前媒体核对或试压传输结束，再切换连接方式。"_s : u"请关闭试压窗口并等待当前试压结束，再切换连接方式。"_s);
        return false;
    }
    if (!jobs.canSelectConnectionMode(mode)) {
        showMessage(&browser, QMessageBox::Information, u"暂不能切换"_s, jobs.paused()
            ? u"请等待当前任务收尾，再切换连接方式。"_s : u"请等待当前批次结束，或暂停并等待当前步骤结束，再切换连接方式。"_s);
        return false;
    }
    if (!jobs.selectConnectionMode(mode)) return false;
    window.setConnectionSelected(true); ++identifyingSequence; mtp::Library::cancel(std::exchange(identifying, {}));
    return true;
}

void Product::refreshConnectionActions() {
    const bool mtp = browser.isMtp(), busyTransfer = bool(identifying) || transferBusy(), still = browser.mediaKind() == MediaKind::Image;
    auto *box = still ? imagePurpose : videoPurpose;
    auto *hint = still ? imageWriteHint : videoWriteHint;
    auto *banner = still ? imageWriteBanner : videoWriteBanner;
    bool replace = false, copy = false, compressible = false, jpegSel = false, fmtOk = false, gifSel = false;
    QString copyReason, replaceReason;

    const auto observeImg = [&](const QByteArray &name, quint64 bytes) {
        const auto fmt = photoFormatFromName(name);
        if (fmt == image::Format::Gif) { gifSel = true; return; }
        if (fmt == image::Format::Unknown && !images) return;
        fmtOk = true; if (!bytes || bytes > queue::imageInputMax) return;
        compressible = true; jpegSel |= fmt == image::Format::Jpeg;
    };
    const auto probeAdb = [&](const queue::Job &p) {
        if (!copy) { const auto w = jobs.destinationIssue(p, queue::OutputMode::PhoneCopy); if (w.isEmpty()) copy = true; else if (copyReason.isEmpty()) copyReason = w; }
        if (!replace) { const auto w = jobs.destinationIssue(p, queue::OutputMode::PhoneReplace); if (w.isEmpty()) replace = true; else if (replaceReason.isEmpty()) replaceReason = w; }
    };

    if (mtp) {
        if (const auto sel = browser.mtpPick(false)) {
            const auto choice = still ? photoFields->value() : PhotoCompression{};
            const auto outFmt = still ? choice.format : image::Format::Unknown;
            bool allR = !sel->rows.isEmpty();
            for (const auto &row : sel->rows) {
                const auto name = row.second.view.originalName.toUtf8();
                if (still) {
                    observeImg(name, row.second.view.bytes);
                    if (!row.second.view.bytes || row.second.view.bytes > queue::imageInputMax || gifName(name)) continue;
                    const auto dec = decidePhotoByName(name, choice);
                    if (!dec.plan) {
                        if (copyReason.isEmpty() && !dec.reason.isEmpty()) copyReason = dec.reason;
                        if (replaceReason.isEmpty() && !dec.reason.isEmpty()) replaceReason = dec.reason;
                        continue;
                    }
                }
                if (!copy && writer && writer->permitsCopyBrowse({sel->scope.device, row.second.view})) copy = true;
                const bool sameFmt = !still || outFmt == image::Format::Unknown || outFmt == photoFormatFromName(name);
                const bool okR = sameFmt && writer && writer->permitsBrowse(sel->scope.device, row.second.view, sel->kind);
                if (still) replace |= okR; else allR &= okR;
                if (copy && (still ? (replace && compressible && jpegSel) : !allR)) break;
            }
            replace = still ? (bool(images) && replace) : allR;
        }
    } else if (still) {
        if (const auto scope = browser.browseSelection(); scope && scope->kind == MediaKind::Image) {
            const auto choice = photoFields->value();
            for (const auto &f : scope->files) {
                observeImg(f.path, f.bytes);
                if (copy && replace && compressible && jpegSel) break;
                if (!images || gifName(f.path) || !f.bytes || f.bytes > queue::imageInputMax) continue;
                const auto dec = decidePhotoByName(f.path, choice);
                if (!dec.plan) {
                    if (copyReason.isEmpty() && !dec.reason.isEmpty()) copyReason = dec.reason;
                    if (replaceReason.isEmpty() && !dec.reason.isEmpty()) replaceReason = dec.reason;
                    continue;
                }
                queue::Job p; p.device = scope->device; p.source = f; p.kind = MediaKind::Image;
                p.plan = *dec.plan;
                probeAdb(p);
            }
        }
    } else if (const auto scope = browser.enqueueSelection()) {
        for (const auto &f : scope->files) { queue::Job p; p.device = scope->device; p.source = f; probeAdb(p); if (copy && replace) break; }
    }

    if (copyReason.isEmpty()) copyReason = mtp ? u"当前手机或目录暂不支持通过文件传输保存副本，可改为保存到电脑"_s : u"当前手机或目录暂不支持保存手机副本，可改为保存到电脑"_s;
    if (replaceReason.isEmpty() || mtp)
        replaceReason = mtp ? u"当前文件或手机的文件传输协议暂不支持同格式原位替换；可改为保存副本、保存到电脑，或改用 USB 调试（ADB）"_s
                            : u"当前文件、格式或目录暂不支持替换原件，可改为保存副本到手机或保存到电脑"_s;

    auto *model = qobject_cast<QStandardItemModel *>(box->model());
    model->item(1)->setEnabled(copy && !busyTransfer && (!still || compressible));
    model->item(2)->setEnabled(replace && !busyTransfer && (!still || compressible));
    model->item(1)->setToolTip(copy ? u"用新文件名保存，保留原件"_s : copyReason);
    model->item(2)->setToolTip(replace ? u"校验通过并确认后才会替换原件"_s : replaceReason);

    const bool destReady = box->currentIndex() == 0 || (box->currentIndex() == 1 ? copy : replace);
    const bool keep = keepOriginal->isChecked();
    const auto replaceHint = still
        ? (keep ? u"压缩并校验通过后才替换原件；替换时电脑保留原图备份。"_s : u"压缩并校验通过后才替换原件；替换完成后不保留电脑端原图备份。"_s)
        : (keep ? u"压缩并校验通过后才替换原件；电脑会先保留原件备份。"_s : u"压缩并校验通过后才替换原件；替换完成后不保留电脑端原件备份。"_s);
    const auto msg = box->currentIndex() == 1 ? (copy ? u"在手机原文件夹新建副本，不改动原件。"_s : copyReason)
        : box->currentIndex() == 2 ? (destReady ? replaceHint : replaceReason)
        : (!copy && !replace ? u"当前选中的文件暂不支持直接写回手机，仍可正常保存到电脑。"_s : u"只保存到电脑，不会改动手机原件。"_s);

    if (still) {
        const bool sel = browser.selectedMediaCount() > 0;
        imageComputer->setEnabled(bool(images) && compressible && destReady && !busyUi());
        photoFields->jpeg->setEnabled(bool(images) && (!sel || jpegSel));
        const bool showHint = identifying || transferBusy() || !images || !fmtOk || !compressible || box->currentIndex() != 0 || (writer && !copy && !replace);
        const bool visible = (sel || busyTransfer) && showHint;
        const QString text = identifying ? u"正在核对所选图片的身份…"_s : transferBusy() ? u"USB 传输进行中，结束后可加入队列。"_s : !images ? u"此构建未启用图片压缩。"_s
            : !fmtOk ? (gifSel ? u"动态图片（如 GIF）只可浏览，不参与压缩；静态图片可正常压缩和写回。"_s : u"所选图片只可浏览。"_s)
            : !compressible ? u"所选图片为空或超过 256 MiB，不能加入压缩队列。"_s : msg;
        const Status st = (identifying || transferBusy()) ? Status::Active
                        : (!images || !fmtOk || !compressible || !destReady || (box->currentIndex() == 2 && !keep)) ? Status::Warning
                        : Status::Neutral;
        if (banner) { banner->setStatus(st); banner->setVisible(visible); }
        hint->setVisible(visible);
        hint->setText(text);
        return;
    }
    const bool uiBusy = busyUi();
    computerEnqueue->setEnabled(!uiBusy && destReady);
    const bool showHint = uiBusy || box->currentIndex() != 0 || (writer && !copy && !replace);
    const bool visible = (browser.selectedMediaCount() > 0 || uiBusy) && showHint;
    const QString text = identifying ? u"正在核对所选对象的身份…"_s : transferBusy() ? u"USB 传输进行中，结束后可加入队列。"_s
        : uiBusy ? u"试压或媒体核对进行中，结束后可加入队列。"_s : msg;
    const Status st = uiBusy ? Status::Active
                    : (!destReady || (box->currentIndex() == 2 && !keep)) ? Status::Warning
                    : Status::Neutral;
    if (banner) { banner->setStatus(st); banner->setVisible(visible); }
    hint->setVisible(visible);
    hint->setText(text);
}

media::Settings Product::resolved() const { return media::resolveSettings(settings, jobs.capabilities()); }

media::Settings Product::forQueue() const {
    auto s = resolved();
    s.confirmedTracks = s.audio == media::Audio::AAC || s.audio == media::Audio::None || s.tracks == media::Tracks::First || !s.subtitles;
    s.validation = media::Validation::Quick; s.reuseQuickOutput = false;
    return s;
}

queue::OutputMode Product::selectedDestination(bool still) const { return queue::OutputMode((still ? imagePurpose : videoPurpose)->currentData().toInt()); }

bool Product::allowVideoSubmission(const media::Settings &s) {
    if (s.phone != media::Phone::Ask || !media::phoneChoiceNeeded(s)) return true;
    if (const auto *info = selectedInfo(); info && media::Engine(tools).makePlan(*info, s, jobs.capabilities()).valid()) return true;
    showMessage(&browser, QMessageBox::Information, u"选择高规格取舍"_s, u"请在压缩设置中选择「按手机上限」或「保留所选规格」。只对超限文件应用所选取舍；保留超限规格时，需在目标手机上试播。"_s);
    return false;
}

const media::Info *Product::selectedInfo() const {
    if (!inspected || browser.selectedMediaCount() != 1 || !trialFresh(inspected->first)) return nullptr;
    const auto &in = inspected->first;
    if (in.mtp) {
        if (const auto s = browser.mtpPick(false); s && s->scope == in.mtp->scope &&
            s->rows.front().first == in.mtp->rows.front().first && s->rows.front().second.view == in.mtp->rows.front().second.view) return &inspected->second;
    } else if (const auto s = browser.browseSelection(); s && s->files == in.adb->files) return &inspected->second;
    return nullptr;
}

void Product::enqueueMtp(queue::OutputMode mode, bool still) {
    if (busyUi()) return;
    const auto pick = browser.mtpPick(false); if (!pick || still != (pick->kind == MediaKind::Image)) return;
    const auto snap = forQueue(); if (!still && !allowVideoSubmission(snap)) return;
    const bool keep = keepOriginal->isChecked(); const auto photo = photoFields->value();
    QVector<mtp::Entry> rows; QHash<QString, QString> folders;
    for (const auto &r : pick->rows) { rows << r.second; folders.insert(r.second.view.object.wpdPuid, browser.mtpFolderLabel(r.first)); }
    const QPointer<Product> self(this);
    auto identified = [self, pick = *pick, mode, still, snap, keep, photo, folders = std::move(folders),
                       seq = ++identifyingSequence](mtp::Status res, MtpSelection scope, QVector<mtp::Library::RejectedEntry> rej) mutable {
        if (!self || self->identifyingSequence != seq) return;
        auto ticket = std::exchange(self->identifying, {}); self->refreshConnectionActions();
        QList<queue::ExportIssue> issues;
        if (mode == queue::OutputMode::Computer) {
            QSet<QString> omitted;
            for (const auto &r : rej) {
                const auto f = folders.value(r.entry.view.object.wpdPuid), n = displayIdentity(r.entry.view.originalName);
                issues << queue::ExportIssue{f.isEmpty() ? n : f + u" / "_s + n, r.failure.detail.isEmpty() ? u"无法核验文件身份"_s : r.failure.detail};
                omitted.insert(r.entry.id);
            }
            pick.rows.removeIf([&](const auto &row) { return omitted.contains(row.second.id); });
        }
        const auto fresh = [self, pick, seq, ticket] { return self && self->identifyingSequence == seq && (!ticket || !*ticket) && self->browser.mtpFresh(pick); };
        if (!fresh()) return;
        if (!res.ok()) { showMessage(&self->browser, QMessageBox::Information, u"未加入队列"_s, (res.detail.isEmpty() ? u"无法核对对象身份。"_s : res.detail) + u"\n请刷新重选。"_s); return; }
        scope.sourceFolders = folders;
        if (still) { self->submitPhotos(std::move(scope), mode, fresh, std::move(issues), photo); return; }
        if (mode == queue::OutputMode::PhoneReplace) {
            if (!self->jobs.canReplace(scope, mode)) { showMessage(&self->browser, QMessageBox::Information, u"未加入队列"_s, u"所选设备、存储卷或格式不支持同名替换。"_s); return; }
            if (!confirm(&self->browser, u"文件传输 · 同名替换"_s,
                         u"将把 %1 项加入待开始列表。压缩并校验通过且体积更小时才会写回手机。\n\n%2"_s.arg(scope.files.size())
                             .arg(keep ? u"写回手机期间请勿拔线，电脑会保留原件备份以便恢复。"_s : u"写回手机期间请勿拔线；替换完成后不保留电脑端原件备份。"_s),
                         u"加入替换队列"_s)) return;
        }
        if (fresh()) self->window.submitVideos(queue::toSourceItems(scope, MediaKind::Video), snap, mode, keep, fresh, nullptr, issues);
        else showMessage(&self->browser, QMessageBox::Information, u"未加入队列"_s, u"媒体库或手机已变化，请重新选择。"_s);
    };
    identifying = mode == queue::OutputMode::Computer
        ? browser.mtpLibrary()->identifyForExport(pick->scope, std::move(rows), pick->kind, std::move(identified))
        : browser.mtpLibrary()->identify(pick->scope, std::move(rows), pick->kind,
              [identified = std::move(identified)](mtp::Status st, MtpSelection s) mutable { identified(std::move(st), std::move(s), {}); });
    refreshConnectionActions();
}

void Product::enqueue(queue::OutputMode mode) {
    if (busyUi()) return;
    if (browser.isMtp()) { enqueueMtp(mode, false); return; }
    auto scope = browser.enqueueSelection();
    if (!scope) { showMessage(&browser, QMessageBox::Information, u"未加入队列"_s, u"请等列表更新，或重连手机后重新选中视频。"_s); return; }
    const auto snap = forQueue(); if (!allowVideoSubmission(snap)) return;
    const bool keep = keepOriginal->isChecked();
    const auto fresh = [this, scope = *scope] { return browser.selectionFresh(scope, scope.generation); };
    if (mode != queue::OutputMode::Computer) {
        QStringList crossExt, skipped; QVector<FileObservation> eligible;
        for (const auto &f : scope->files) {
            queue::Job p; p.device = scope->device; p.source = f;
            if (const auto why = jobs.destinationIssue(p, mode); !why.isEmpty()) { skipped << displayIdentity(displayPath(f.path)) + u" · "_s + why; continue; }
            eligible << f;
            if (!f.path.toLower().endsWith(".mp4") && crossExt.size() < 6)
                crossExt << u"· 非 MP4 原件「%1」将在校验核对新 MP4 后移除"_s.arg(displayIdentity(displayPath(f.path).section(u'/', -1)));
        }
        if (eligible.isEmpty()) { showMessage(&browser, QMessageBox::Information, u"未加入队列"_s, skipped.join(u'\n')); return; }
        scope->files = std::move(eligible);
        if (mode == queue::OutputMode::PhoneReplace) {
            const QString backupNote = keep ? u"电脑会先保留原件备份。"_s : u"替换完成后不保留电脑端原件备份。"_s;
            QString d = crossExt.isEmpty() ? (u"校验并核对后写回手机原路径；中断时电脑仍保留原件，可继续或恢复。"_s + (keep ? QString{} : u"替换完成后不保留电脑端原件备份。"_s))
                                           : u"本批包含跨格式替换：\n%1\n\n校验并核对新文件后，才移除旧格式原件；%2"_s.arg(crossExt.join(u'\n'), backupNote);
            if (!skipped.isEmpty()) d += u"\n\n已跳过 %1 项不支持此方式的文件：\n%2"_s.arg(skipped.size()).arg(skipped.mid(0, 6).join(u'\n'));
            if (!confirm(&browser, queue::modeText(mode), u"将 %1 项加入待开始清单。选齐后点「开始任务」，不会并入正在运行的批次。\n\n%2"_s.arg(scope->files.size()).arg(d), u"加入替换队列"_s)) return;
        } else if (!skipped.isEmpty() && !confirm(&browser, queue::modeText(mode),
                         u"可加入 %1 项，已跳过 %2 项不支持此方式的文件：\n%3"_s.arg(scope->files.size()).arg(skipped.size()).arg(skipped.mid(0, 6).join(u'\n')), u"加入副本队列"_s, Button::Secondary)) return;
    }
    if (!fresh()) { showMessage(&browser, QMessageBox::Information, u"未加入队列"_s, u"视频库已刷新、源文件已变化或设备已断开。请重新选择视频。"_s); return; }
    window.submitVideos(queue::toSourceItems(*scope, MediaKind::Video), snap, mode, keep, fresh);
}

void Product::enqueuePhotos(queue::OutputMode mode) {
    if (busyUi()) return;
    if (browser.isMtp()) { enqueueMtp(mode, true); return; }
    const auto scope = browser.browseSelection();
    if (!scope || scope->kind != MediaKind::Image) { showMessage(&browser, QMessageBox::Information, u"未加入队列"_s, u"图片库正在更新或设备已断开，请重新选择图片。"_s); return; }
    if (images) submitPhotos(*scope, mode, [this, s = *scope] { return browser.selectionFresh(s, s.generation); });
}

void Product::submitPhotos(SelectionOrigin scope, queue::OutputMode mode, const std::function<bool()> &fresh,
                           QList<queue::ExportIssue> issues, std::optional<PhotoCompression> snapshot) {
    if (!images || !fresh()) return;
    const bool computer = mode == queue::OutputMode::Computer;
    const auto chosen = snapshot.value_or(photoFields->value());
    QList<PhotoBatchRow> rows; QHash<QByteArray, FileObservation> adbFiles; QHash<QByteArray, MtpSnapshot> mtpFiles;
    if (auto *adb = std::get_if<BrowseSelection>(&scope)) {
        const auto adm = jobs.assessImages(*adb, true, true);
        if (!adm.message.isEmpty()) { showMessage(&browser, QMessageBox::Information, u"未加入队列"_s, adm.message); return; }
        for (const auto &r : adm.excluded) issues << queue::ExportIssue{displayIdentity(displayPath(r.file.path)), r.reason};
        *adb = adm.eligible;
        for (const auto &f : adb->files) { adbFiles.insert(f.path, f); rows << PhotoBatchRow{f.path, f.path, photoFormatFromName(f.path), {}}; }
    } else if (auto &s = std::get<MtpSelection>(scope); !s.files.isEmpty()) {
        const auto adm = jobs.assessImages(s, true, true);
        if (!adm.message.isEmpty()) { showMessage(&browser, QMessageBox::Information, u"未加入队列"_s, adm.message); return; }
        for (const auto &[f, why] : adm.excluded) issues << queue::ExportIssue{displayIdentity(f.originalName), why};
        s = adm.eligible;
        for (const auto &f : s.files) { const auto k = f.object.wpdPuid.toUtf8(); mtpFiles.insert(k, f); rows << PhotoBatchRow{k, f.originalName.toUtf8(), photoFormatFromName(f.originalName.toUtf8()), {}}; }
    }

    const auto decide = [&](const PhotoBatchRow &r, const PhotoCompression &choice) {
        auto out = decidePhotoByName(r.name, choice, r.sourceFormat);
        if (computer || !out.plan) return out;
        queue::Job p; p.kind = MediaKind::Image; p.plan = *out.plan;
        if (const auto *adb = std::get_if<BrowseSelection>(&scope)) { p.device = adb->device; p.source = adbFiles.value(r.key); }
        else p.mtp = MtpOrigin{std::get<MtpSelection>(scope).device, mtpFiles.value(r.key)};
        if (const auto why = jobs.destinationIssue(p, mode); !why.isEmpty()) { out.plan.reset(); out.reason = why; }
        return out;
    };
    for (auto &r : rows) r.decision = decide(r, chosen);
    const bool keep = keepOriginal->isChecked();
    const bool needsDialog = photoIndividual->isChecked() || std::any_of(rows.cbegin(), rows.cend(), [](const PhotoBatchRow &r) { return !r.decision.browse && !r.decision.plan; });
    if (needsDialog && !rows.isEmpty()) {
        if (!runPhotoBatchDialog(&browser, mode, chosen, rows, issues, decide, photoIndividual->isChecked(), keep)) return;
        if (!fresh()) {
            showMessage(&browser, QMessageBox::Information, u"未加入队列"_s, u"图片库已切换、源文件已变化或设备已断开，请重新选择。"_s);
            return;
        }
        if (computer) issues.clear();
    }

    queue::FrozenPhotos plans;
    for (const auto &r : rows) {
        if (r.decision.plan) plans.insert(r.key, *r.decision.plan);
        else if (!needsDialog || !computer) issues << queue::ExportIssue{displayIdentity(displayPath(r.name)), r.decision.reason};
    }
    if (!computer) {
        QStringList reasons; for (const auto &i : issues) reasons << i.source + u" · "_s + i.reason;
        if (plans.isEmpty()) {
            showMessage(&browser, QMessageBox::Information, mode == queue::OutputMode::PhoneCopy ? u"未加入副本队列"_s : u"未加入替换队列"_s, reasons.isEmpty() ? u"没有可加入的照片。"_s : reasons.join(u'\n'));
            return;
        }
        if (!needsDialog && (mode != queue::OutputMode::PhoneCopy || !issues.isEmpty())) {
            QStringList routes; for (const auto &r : rows) if (r.decision.plan && !routes.contains(r.decision.caption)) routes << r.decision.caption;
            const auto replaceNote = keep ? u"校验且变小后才写入；替换时电脑保留原图备份。"_s
                                          : u"校验且变小后才写入；替换完成后不保留电脑端原图备份。"_s;
            if (!confirm(&browser, queue::modeText(mode), u"可加入 %1 项 · %2 项未加入\n%3%4\n\n%5\n点「开始任务」才执行，不会并入正在运行的批次。"_s
                         .arg(plans.size()).arg(issues.size()).arg(routes.join(u" / "_s), reasons.isEmpty() ? QString{} : u'\n' + reasons.join(u'\n'),
                              mode == queue::OutputMode::PhoneCopy ? u"原目录新建副本，保留手机原件；校验通过且更小后才写入。"_s : replaceNote),
                         mode == queue::OutputMode::PhoneCopy ? u"加入副本队列"_s : u"加入替换队列"_s,
                         mode == queue::OutputMode::PhoneCopy ? Button::Secondary : Button::Danger)) return;
        }
        if (!fresh()) { showMessage(&browser, QMessageBox::Information, u"未加入队列"_s, u"图片库已切换、源文件已变化或设备已断开，请重新选择。"_s); return; }
    }
    if (auto *adb = std::get_if<BrowseSelection>(&scope)) {
        adb->files.removeIf([&](const auto &f) { return !plans.contains(f.path); });
        window.submitImages(queue::toSourceItems(*adb, MediaKind::Image), chosen.jpegPreset, mode, keep, fresh, &plans, issues);
    } else {
        auto &s = std::get<MtpSelection>(scope);
        s.files.removeIf([&](const auto &f) { return !plans.contains(f.object.wpdPuid.toUtf8()); });
        window.submitImages(queue::toSourceItems(s, MediaKind::Image), chosen.jpegPreset, mode, keep, fresh, &plans, issues);
    }
}

bool Product::eventFilter(QObject *watched, QEvent *event) {
    if (watched != &browser || event->type() != QEvent::Close) return QObject::eventFilter(watched, event);
    if (!closingWindows) {
        const QScopedValueRollback guard(closingWindows, true);
        const bool skipPrompt = std::exchange(closingFromPending, false);
        const bool anyBusy = jobs.busy() || transferBusy() || (videoTrial && videoTrial->busy()) || (imageTrial && (imageTrial->working() || imageTrial->prompting()));
        if (skipPrompt || !anyBusy || confirm(&browser, u"关闭主窗口"_s, u"队列或试压仍在处理。关闭将中止正在运行的操作；取消可继续运行。"_s, u"关闭程序"_s)) {
            const bool videoClosed = !videoTrial || videoTrial->closeWindow();
            const bool imageClosed = !imageTrial || imageTrial->close();
            const bool hwClosed = !hardware || hardware->close();
            if (videoClosed && imageClosed && hwClosed && window.close()) {
                pendingMainClose = false;
                return false;
            }
            if (!videoClosed && videoTrial && videoTrial->active()) pendingMainClose = true;
        }
    }
    event->ignore(); return true;
}

void Product::openPresets() {
    const QPointer<Product> self(this);
    QList<media::PresetSection> sections;
    sections << media::videoPresetSection(settings, jobs.capabilities(), [self](media::Settings next) { if (self) { self->automaticTarget = false; self->settings = std::move(next); } });
    if (images) {
        QJsonObject built;
        for (const auto &[name, p] : {std::pair{"高画质", image::Preset::High}, {"均衡", image::Preset::Balanced}, {"高压缩", image::Preset::Compact}}) {
            PhotoCompression c; c.jpegPreset = p; built[QString::fromUtf8(name)] = c.toJson();
        }
        sections << media::PresetSection{u"图片"_s, kPhotoPresetFile, u"例如：照片归档 · PNG"_s, photoFields->value().toJson(), built, validPhotoPreset,
            [](QWidget *owner, const QJsonObject &json) {
                auto *page = new QWidget(owner); auto *body = new QVBoxLayout(page);
                auto *ed = new PhotoSettingsFields(page, "preset", true); ed->setValue(*PhotoCompression::fromJson(json));
                body->addWidget(ed); body->addStretch();
                return media::PresetEditor{page, [ed]() -> std::optional<QJsonObject> { return ed->value().toJson(); }};
            },
            [self](const QJsonObject &json) { if (self) if (const auto c = PhotoCompression::fromJson(json)) self->photoFields->setValue(*c); }};
    }
    media::managePresetSections(&browser, tools.workspace, std::move(sections), sections.size() > 1 && browser.mediaKind() == MediaKind::Image ? 1 : 0);
    if (!self) return;
    self->presets = media::readPresets(self->tools.workspace); self->syncSettings(); self->loadPhotoPresets();
}

void Product::loadPhotoPresets() {
    photoPresets = media::readPresetFile(tools.workspace, kPhotoPresetFile, validPhotoPreset);
    savedPhoto->clear(); savedPhoto->addItem(u"选择已保存预设…"_s);
    for (const auto &k : photoPresets.keys()) savedPhoto->addItem(k, k);
    syncPhotoPresets();
}

void Product::syncPhotoPresets() {
    const QSignalBlocker b(savedPhoto); const auto val = photoFields->value().toJson(); int match = 0;
    for (int i = 1; i < savedPhoto->count(); ++i) if (photoPresets.value(savedPhoto->itemData(i).toString()).toObject() == val) { match = i; break; }
    savedPhoto->setCurrentIndex(match);
    savedPhoto->setToolTip(match ? savedPhoto->currentText() : u"在「更多 → 管理预设」中保存常用的图片设置。"_s);
}

void Product::syncSettings() { if (quickPanel) quickPanel->sync(settings, jobs.capabilities(), presets); refreshSettings(); }

void Product::refreshSettings() {
    if (browser.mediaKind() == MediaKind::Image) { refreshConnectionActions(); refreshImageSettings(); return; }
    const auto s = resolved(); auto issue = jobs.error();
    if (issue.isEmpty()) issue = tools.launchIssue();
    if (issue.isEmpty()) issue = jobs.checking() ? u"正在检测本机显卡与编码能力…"_s : media::settingsIssue(settings, jobs.capabilities());
    const auto *cap = media::encoderCapability(s, jobs.capabilities());
    const auto method = settings.encoder.isEmpty() && s.encoder == u"libx264"_s ? u"H.264 · CPU / x264（无可用硬编，速度较慢）"_s
                        : cap ? media::capabilityLabel(*cap) : media::codecLabel(s.encoder);
    QString summary = method + u" · "_s + (s.minimumPercent ? u"最少节省 %1%"_s.arg(s.minimumPercent) : u"体积变小才保存"_s) + u'\n' + media::playerLabel(s.player);
    if (issue.isEmpty()) {
        if (const auto *info = selectedInfo()) {
            const auto p = media::Engine(tools).makePlan(*info, s, jobs.capabilities());
            summary = media::planSummary(*info, p);
            for (const auto &n : p.notes) if (n.startsWith(u"音轨 "_s) || n.startsWith(u"超出项"_s) || n.contains(u"实播待验"_s)) summary += u'\n' + n;
        } else {
            QString src;
            if (const auto *m = browser.selectedVideoMetadata()) {
                if (m->dimensions.state == FieldState::Known) src = u"原片 %1×%2"_s.arg(m->dimensions.value.width()).arg(m->dimensions.value.height());
                if (m->averageFps.state == FieldState::Known) src += (src.isEmpty() ? u"原片 "_s : u" / "_s) + QString::number(m->averageFps.value, 'g', 4) + u" fps"_s;
            }
            if (!src.isEmpty()) summary = src + u" → "_s + media::frameChoice(s) + u" · "_s + media::fpsChoice(s.peakFps) + u'\n' + summary;
            if (s.player == media::Player::Compatible && s.audio != media::Audio::None)
                summary += s.audio == media::Audio::Copy ? u"\n保持原音轨（不自动转换）"_s : u"\n手机兼容：不常见音轨自动转为双声道 AAC"_s;
        }
    }
    if (compressionBanner) {
        compressionBanner->setText(issue.isEmpty() ? summary : issue);
        compressionBanner->setStatus(issue.isEmpty() ? Status::Neutral : jobs.checking() ? Status::Active : Status::Warning);
    } else {
        compressionMeta->setText(issue.isEmpty() ? summary : issue);
    }
    advanced->setEnabled(!jobs.checking() && !jobs.capabilities().isEmpty());
    browser.setEnqueueStatus(issue.isEmpty(), issue); refreshConnectionActions();
    const bool hasSrc = issue.isEmpty() && focusedForTrial().has_value(), blocked = busyUi(), hasWin = videoTrial && videoTrial->active();
    trialButton->setEnabled(!jobs.busy() && (hasWin || (hasSrc && !blocked)));
    trialButton->setToolTip(jobs.busy() ? u"队列正在处理任务，结束后可试压。"_s : !hasWin && blocked ? u"USB 传输或媒体核对进行中，结束后可试压。"_s : hasSrc || hasWin ? QString{} : u"在列表中选中一个可读取的视频"_s);
}

void Product::progress() {
    browser.queueHasPriority(jobs.usesTransport());
    if (jobs.busy()) { if (videoTrial) videoTrial->cancelIfPulling(); if (imageTrial) imageTrial->cancelIfPulling(); }
    if (browser.mediaKind() == MediaKind::Image) refreshImageSettings();
    renderProgress();
}

void Product::renderProgress() {
    const auto p = jobs.progress(); int pending = 0, saved = 0, attention = 0, other = 0; const auto drafts = jobs.draftCount(); const queue::Job *active = nullptr;
    for (const auto &j : jobs.jobs()) {
        if (j.id == p.id) active = &j;
        if (writer && !j.restore() && j.connectionMode() != jobs.connectionMode() && (j.draft || j.batchWork())) { ++other; continue; }
        if (j.state == queue::State::Completed) ++saved; else if (j.batchWork()) ++pending; else if (!j.draft && !j.final()) ++attention;
    }
    if (!p.phase.isEmpty()) {
        for (const auto &j : jobs.jobs()) {
            if (writer && !j.restore() && j.connectionMode() != jobs.connectionMode()) continue;
            if (j.batchWork()) activeBatchIds.insert(j.id);
        }
        if (active) activeBatchIds.insert(active->id);
    } else if (!jobs.busy()) {
        activeBatchIds.clear();
    }
    int batchTotal = int(activeBatchIds.size()), batchRemaining = 0;
    if (batchTotal > 0) {
        for (const auto &j : jobs.jobs()) if (activeBatchIds.contains(j.id) && j.batchWork()) ++batchRemaining;
    }
    const int batchCurrent = batchTotal > 0 ? qBound(1, batchTotal - batchRemaining + 1, batchTotal) : 0;

    QString text = u"压缩队列"_s;
    if (!p.phase.isEmpty()) {
        if (batchTotal > 0) text += u"（%1/%2）"_s.arg(batchCurrent).arg(batchTotal);
        if (active) text += u"  ·  "_s + displayIdentity(displayPath(active->inputName()).section(u'/', -1));
        text += u"  ·  "_s + queue::progressCaption(p);
    } else if (pending || saved || attention || drafts) {
        text += u"  ·  待开始 %1 / 执行队列 %2 / 已完成 %3"_s.arg(drafts).arg(pending).arg(saved);
        if (jobs.paused() && pending) text += jobs.matchingPhonesReady() ? u"  ·  可继续上次任务"_s : u"  ·  等待同一手机"_s;
        if (attention) text += u"  /  需关注 %1"_s.arg(attention);
    } else if (jobs.checking() && browser.mediaKind() == MediaKind::Video) text += u"  ·  正在检测编码器"_s;
    else text += jobs.jobs().isEmpty() ? u"  ·  队列为空"_s : u"  ·  查看队列结果"_s;
    if (!browser.connectionChosen()) text = u"压缩队列  ·  选择连接方式后可开始或继续"_s;
    else if (other && p.phase.isEmpty()) text += u"  ·  %1 项需切换到%2"_s.arg(other).arg(browser.isMtp() ? u" USB 调试"_s : u"文件传输"_s);
    if (browser.connectionChosen() && p.phase.isEmpty() && jobs.draftsWaitingForDevice()) text += u"  ·  另有 %1 项等待其他设备"_s.arg(jobs.draftsWaitingForDevice());

    const bool running = !p.phase.isEmpty();
    queueStatusWarning = browser.connectionChosen() && ((jobs.paused() && pending > 0) || attention > 0);
    queueStatusActive = running;
    if (queueDot) {
        const Status dotRole = running ? Status::Active
                             : queueStatusWarning ? Status::Warning
                             : (saved > 0 && pending == 0 && drafts == 0 && browser.connectionChosen()) ? Status::Success
                                                                                                         : Status::Neutral;
        queueDot->setStatus(dotRole);
        queueDot->setPulsing(running);
    }

    static_cast<appearance::ElidedLabel *>(queueStatus)->setFullText(text);
    queueStatus->setToolTip(Qt::convertFromPlainText(active ? displayPath(active->inputName()) + u'\n' + text : text));
    syncQueueStatusPalette();

    queueBar->setVisible(running);
    queueBar->setAccessibleName(text);
    if (running && p.total <= 0) appearance::setBusyProgress(*queueBar);
    else appearance::updateProgress(*queueBar, p.done, p.total);

    const int badgeCount = browser.connectionChosen() ? int(drafts) + pending : 0;
    browser.setQueueBadge(badgeCount);
    if (openQueueButton) {
        openQueueButton->setProperty("psBadge", badgeCount > 0 ? QString::number(badgeCount) : QString());
        appearance::polishWidget(*openQueueButton);
    }
}

void Product::scheduleCacheRefresh(int delayMs) {
    if (!cacheRefreshTimer.isActive()) {
        cacheRefreshTimer.start(delayMs);
    } else if (delayMs < cacheRefreshTimer.remainingTime()) {
        cacheRefreshTimer.start(delayMs);
    }
}

QString Product::customCacheDirectory() const {
    return jobs.usingCustomWorkDirectory() ? runtime::canonicalLocalPath(jobs.newWorkDirectory()) : QString{};
}

QString Product::activeScratchDirectory() const {
    return runtime::resolveWritableScratchDir(customCacheDirectory(), tools.workspace);
}

QString Product::workDirectorySwitchBlockedReason() const {
    if (jobs.busy()) return u"队列任务正在运行，请先暂停或等待当前任务完成后再更改缓存目录。"_s;
    if (transferBusy() || browser.previewBusy() || bool(identifying) ||
        (videoTrial && videoTrial->busy()) || (imageTrial && (imageTrial->working() || imageTrial->prompting()))) {
        return u"预览或试压正在进行，请等待当前传输或处理结束后再更改缓存目录。"_s;
    }
    return {};
}

void Product::syncCacheDirectory() {
    const QString cur = customCacheDirectory();
    const QStringList allRoots = jobs.allCacheRoots();
    if (cacheDirSynced && cur == syncedCacheDir && allRoots == syncedCacheRoots) return;
    syncedCacheDir = cur;
    syncedCacheRoots = allRoots;
    cacheDirSynced = true;
    browser.setCacheDirectories(cur, allRoots);
    if (videoTrial) videoTrial->setScratchDirectory(cur);
}

void Product::pruneHistoryAndPersist() {
    const bool pruned = jobs.pruneEmptyHistoryDirectories([this](const QString &d) {
        return browser.hasThumbnailsInCacheRoot(d);
    });
    if (pruned) syncCacheDirectory();
    window.savePreferences();
}

QList<Product::CacheLocation> Product::collectCacheLocations(const queue::Queue::CacheUsage &qUsage,
                                                             const Browser::ThumbnailCacheUsage &tUsage) const {
    const QString defaultDisplay = runtime::canonicalLocalPath(tools.workspace);
    const QString defaultQueueKey = runtime::canonicalLocalPath(jobs.workspace()).toLower();
    const QString defaultDisplayKey = defaultDisplay.toLower();
    const QString curCustom = customCacheDirectory();
    const QString curDisplayKey = curCustom.isEmpty() ? defaultDisplayKey : curCustom.toLower();

    QHash<QString, CacheLocation> map;
    auto entryFor = [&](const QString &key, const QString &path, bool isDefault) -> CacheLocation & {
        auto it = map.find(key);
        if (it == map.end()) {
            CacheLocation loc;
            loc.path = path;
            loc.isDefault = isDefault;
            loc.isCurrent = isDefault ? curCustom.isEmpty() : (path.toLower() == curDisplayKey);
            it = map.insert(key, std::move(loc));
        }
        return it.value();
    };
    for (const auto &qd : qUsage.directories) {
        const QString clean = runtime::canonicalLocalPath(qd.directory);
        const QString lower = clean.toLower();
        const bool isDef = (lower == defaultQueueKey) || (lower == defaultDisplayKey);
        auto &loc = entryFor(isDef ? u"__default__"_s : lower, isDef ? defaultDisplay : clean, isDef);
        loc.backupBytes += qd.backupBytes;
        loc.tempBytes += qd.tempBytes;
        loc.protectedBytes += qd.protectedBytes;
    }
    for (const auto &td : tUsage.directories) {
        const QString clean = runtime::canonicalLocalPath(td.cacheRoot);
        const QString lower = clean.toLower();
        const bool isDef = td.isDefault || (lower == defaultDisplayKey) || (lower == defaultQueueKey);
        auto &loc = entryFor(isDef ? u"__default__"_s : lower, isDef ? defaultDisplay : clean, isDef);
        loc.thumbBytes += td.bytes;
        loc.thumbCount += td.count;
    }
    QList<CacheLocation> out;
    out.reserve(map.size());
    for (auto it = map.cbegin(); it != map.cend(); ++it) {
        if (it->totalBytes() > 0) out.push_back(*it);
    }
    std::sort(out.begin(), out.end(), [](const CacheLocation &a, const CacheLocation &b) {
        if (a.isCurrent != b.isCurrent) return a.isCurrent;
        if (a.isDefault != b.isDefault) return a.isDefault;
        if (a.totalBytes() != b.totalBytes()) return a.totalBytes() > b.totalBytes();
        return a.path.compare(b.path, Qt::CaseInsensitive) < 0;
    });
    return out;
}

bool Product::applyWorkDirectoryChange(const QString &candidate, QWidget *dialogParent, QString &feedback,
                                       queue::Queue::CacheUsage *outQ, Browser::ThumbnailCacheUsage *outT) {
    QWidget *owner = dialogParent ? dialogParent : static_cast<QWidget *>(&browser);
    if (const auto blocked = workDirectorySwitchBlockedReason(); !blocked.isEmpty()) {
        showMessage(owner, QMessageBox::Information, u"暂不能更改缓存目录"_s, blocked);
        return false;
    }
    const QString cleanCand = candidate.trimmed().isEmpty() ? QString{} : runtime::canonicalLocalPath(candidate);
    const QString defWs = runtime::canonicalLocalPath(jobs.workspace());
    const QString defRt = runtime::canonicalLocalPath(tools.workspace);
    const bool wantsDefault = cleanCand.isEmpty() ||
        cleanCand.compare(defWs, Qt::CaseInsensitive) == 0 ||
        (!defRt.isEmpty() && cleanCand.compare(defRt, Qt::CaseInsensitive) == 0);
    const QString target = wantsDefault ? defWs : cleanCand;
    if (target.compare(runtime::canonicalLocalPath(jobs.newWorkDirectory()), Qt::CaseInsensitive) == 0 &&
        window.offlineWorkDirectory().isEmpty()) {
        feedback = u"所选目录已是当前缓存目录，无需更改。"_s;
        return false;
    }
    if (const auto err = queue::validateWorkDirectory(wantsDefault ? QString{} : cleanCand, jobs.workspace(), tools.workspace, jobs.knownWorkDirectories());
        !err.isEmpty()) {
        showMessage(owner, QMessageBox::Warning, u"缓存目录不可用"_s, err);
        return false;
    }
    if (!jobs.setNewWorkDirectory(wantsDefault ? QString{} : cleanCand)) {
        showMessage(owner, QMessageBox::Warning, u"缓存目录不可用"_s, u"无法应用所选缓存目录，请检查路径长度与读写权限。"_s);
        return false;
    }
    window.clearOfflineWorkDirectory();
    syncCacheDirectory();
    pruneHistoryAndPersist();

    const auto qUsage = jobs.cacheUsage();
    const auto tUsage = browser.thumbnailCacheUsage();
    updateCacheButtonDisplay(qUsage, tUsage);
    const auto locs = collectCacheLocations(qUsage, tUsage);
    qint64 oldBytes = 0;
    for (const auto &loc : locs) if (!loc.isCurrent) oldBytes += loc.totalBytes();
    const QString shownNew = jobs.usingCustomWorkDirectory()
        ? QDir::toNativeSeparators(jobs.newWorkDirectory())
        : (QDir::toNativeSeparators(tools.workspace) + u"（默认）"_s);
    feedback = u"已切换缓存目录至 %1。新任务、缩略图、预览与试压将写入新目录（设置、预设与任务历史仍保留在固定配置库）。"_s.arg(shownNew);
    if (oldBytes > 0) {
        feedback += u"\n未自动搬运旧文件；旧目录仍有 %1 缓存，底栏会继续统一统计并支持原件恢复，你可按需保留或在下方一键清理。"_s
            .arg(queue::formatBytes(oldBytes));
        if (qUsage.protectedBytes > 0) {
            feedback += u"其中 %1 项进行中、待确认写回或写回保护期任务文件（%2）已受保护，不会被清理。"_s
                .arg(qUsage.protectedCount).arg(queue::formatBytes(qUsage.protectedBytes));
        }
    }
    if (outQ) *outQ = qUsage;
    if (outT) *outT = tUsage;
    return true;
}

qint64 Product::totalCacheBytes() const {
    return jobs.cacheUsage().totalBytes() + browser.thumbnailCacheUsage().bytes;
}

void Product::updateCacheButtonDisplay(const queue::Queue::CacheUsage &q, const Browser::ThumbnailCacheUsage &t) {
    cacheRefreshTimer.stop();
    if (!cacheButton) return;
    const auto locs = collectCacheLocations(q, t);
    const qint64 total = q.totalBytes() + t.bytes;
    const bool largeCache = total >= kLargeCacheWarnBytes;
    cacheButton->setText(u"缓存 %1"_s.arg(queue::formatBytes(total)));
    appearance::setFilterControl(*cacheButton, largeCache);
    cacheButton->setIcon(largeCache && !appearance::usesSystemPalette()
        ? appearance::icon(Glyph::HardDrive, appearance::tokens().selectionText)
        : appearance::icon(Glyph::HardDrive));
    QStringList parts;
    parts << u"原件备份 %1"_s.arg(queue::formatBytes(q.backupBytes));
    parts << u"任务临时缓存 %1"_s.arg(queue::formatBytes(q.tempBytes));
    parts << u"缩略图 %1"_s.arg(queue::formatBytes(t.bytes));
    if (q.protectedBytes > 0) parts << u"进行中受保护 %1"_s.arg(queue::formatBytes(q.protectedBytes));
    QString tip = u"当前本机缓存总计 %1（%2）"_s.arg(queue::formatBytes(total), parts.join(u" · "_s));
    if (locs.size() > 1)
        tip += u"\n分布于 %1 个缓存目录，统一统计并支持一键清理"_s.arg(locs.size());
    else if (locs.size() == 1 && !locs.first().isCurrent)
        tip += u"\n缓存位于旧目录（%1），统一统计并支持一键清理"_s.arg(QDir::toNativeSeparators(locs.first().path));
    if (!window.offlineWorkDirectory().isEmpty())
        tip += u"\n已配置缓存目录当前离线（%1），本次已临时回退到默认目录"_s.arg(QDir::toNativeSeparators(window.offlineWorkDirectory()));
    tip += u"\n点击查看明细、更改缓存目录或手动清理"_s;
    cacheButton->setToolTip(tip);
}

void Product::refreshCacheStatus() {
    if (!cacheButton) return;
    updateCacheButtonDisplay(jobs.cacheUsage(), browser.thumbnailCacheUsage());
}

void Product::openCacheManager(QWidget *parent) {
    const QPointer<Product> self(this);
    QWidget *owner = parent ? parent : static_cast<QWidget *>(&browser);
    QPointer<QDialog> dlg(new QDialog(owner));
    const auto dlgGuard = qScopeGuard([dlg] { if (dlg) delete dlg; });
    dlg->setObjectName(u"cacheManagerDialog"_s);
    dlg->setWindowTitle(u"本机缓存管理"_s);
    dlg->setMinimumSize(580, 592);
    dlg->resize(580, 600);

    // §13.2 Integrated Dialog Chrome + StorageBar + SettingsCard grouped cleanup
    appearance::WindowChrome::Options chromeOpts;
    chromeOpts.kind = appearance::WindowChrome::Kind::Dialog;
    chromeOpts.minimizable = false;
    chromeOpts.maximizable = false;
    auto *dlgChrome = appearance::WindowChrome::attach(dlg, chromeOpts);

    auto *outer = new QVBoxLayout(dlg);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    if (dlgChrome) dlgChrome->insertIntoLayout(outer);

    auto *body = new QWidget(dlg);
    auto *root = makeBlock(body, 10, space::section);
    outer->addWidget(body, 1);

    auto *summaryLbl = makeWrapLabel({}, "cacheSummary", Type::Title2);
    appearance::setTabularNumbers(*summaryLbl);
    root->addWidget(summaryLbl);

    auto *storageBar = new appearance::StorageBar(body);
    storageBar->setObjectName(u"cacheStorageBar"_s);
    storageBar->setLegendVisible(true);
    root->addWidget(storageBar);

    // Directory configuration card
    auto *dirCard = new appearance::SettingsCard(u"缓存目录"_s, body);
    dirCard->setRowPadding(14, 8);
    auto *dirRowWrap = new QWidget;
    auto *dirRowLay = new QVBoxLayout(dirRowWrap);
    dirRowLay->setContentsMargins(0, 0, 0, 0);
    dirRowLay->setSpacing(space::small);
    auto *pathLbl = makeWrapLabel({}, "cachePath", Type::Detail);
    appearance::setMuted(*pathLbl, true);
    dirRowLay->addWidget(pathLbl);

    auto *dirBtns = new QHBoxLayout;
    dirBtns->setContentsMargins(0, 0, 0, 0);
    dirBtns->setSpacing(space::small);
    auto *changeDirBtn = makeButton(u"更改缓存目录…"_s, "cacheChangeDir", Button::Secondary);
    changeDirBtn->setIcon(appearance::icon(Glyph::FolderOpen));
    changeDirBtn->setIconSize({14, 14});
    auto *resetDirBtn = makeButton(u"恢复默认"_s, "cacheResetDir", Button::Quiet);
    resetDirBtn->setIcon(appearance::icon(Glyph::RotateCcw));
    resetDirBtn->setIconSize({14, 14});
    auto *openDirBtn = makeButton(u"打开目录"_s, "cacheOpenDir", Button::Quiet);
    openDirBtn->setIcon(appearance::icon(Glyph::ExternalLink));
    openDirBtn->setIconSize({14, 14});
    dirBtns->addWidget(changeDirBtn);
    dirBtns->addWidget(resetDirBtn);
    dirBtns->addWidget(openDirBtn);
    dirBtns->addStretch(1);
    dirRowLay->addLayout(dirBtns);
    dirCard->addFullRow(dirRowWrap);
    root->addWidget(dirCard);

    connect(openDirBtn, &QPushButton::clicked, dlg, [self] {
        if (!self) return;
        QString dir = self->jobs.usingCustomWorkDirectory() ? self->jobs.newWorkDirectory() : self->tools.workspace;
        if (dir.isEmpty() || !QFileInfo::exists(runtime::fileApiPath(dir))) dir = self->tools.workspace;
        if (!dir.isEmpty()) QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
    });

    // Multi-directory distribution card (hidden when all cache is in current dir)
    auto *locationsBox = new appearance::SettingsCard({}, body);
    locationsBox->setObjectName(u"cacheLocationsBox"_s);
    locationsBox->setRowPadding(14, 8);
    auto *locationsTitleBanner = new appearance::CalloutBanner({}, Status::Active, locationsBox);
    auto *locationsTitle = locationsTitleBanner->label();
    locationsTitle->setObjectName(u"cacheLocationsTitle"_s);
    locationsBox->addFullRow(locationsTitleBanner);
    auto *locationsListHost = new QWidget(locationsBox);
    auto *locationsList = new QVBoxLayout(locationsListHost);
    locationsList->setContentsMargins(0, 0, 0, 0);
    locationsList->setSpacing(space::small);
    locationsBox->addFullRow(locationsListHost);
    locationsBox->hide();
    root->addWidget(locationsBox);

    // Cleanup checkboxes SettingsCard
    auto *cleanCard = new appearance::SettingsCard(u"选择要清理的项目"_s, body);
    cleanCard->setRowPadding(14, 7);
    auto *checkBackups = new QCheckBox(dlg);
    checkBackups->setObjectName(u"cacheClearBackups"_s);
    appearance::setTabularNumbers(*checkBackups);
    auto *checkTemp = new QCheckBox(dlg);
    checkTemp->setObjectName(u"cacheClearTemp"_s);
    appearance::setTabularNumbers(*checkTemp);
    auto *checkThumbs = new QCheckBox(dlg);
    checkThumbs->setObjectName(u"cacheClearThumbs"_s);
    appearance::setTabularNumbers(*checkThumbs);

    checkBackups->setToolTip(u"替换手机原件后保留在电脑的原视频/原图备份（含全部历史缓存目录）；清理后无法通过本程序恢复原文件"_s);
    checkTemp->setToolTip(u"已暂停、失败且尚未写入手机的临时拉取与编码缓存，以及各缓存目录下的孤儿临时目录"_s);
    checkThumbs->setToolTip(u"当前目录、默认目录及历史曾用目录中的缩略图磁盘缓存；清理后下次浏览会自动重新生成"_s);

    const auto addCheckRow = [&](CategoryDot::Kind kind, QCheckBox *cb) {
        cb->setMinimumHeight(24);
        auto *rowW = new QWidget;
        rowW->setMinimumHeight(24);
        auto *rl = new QHBoxLayout(rowW);
        rl->setContentsMargins(0, 0, 0, 0);
        rl->setSpacing(space::small);
        rl->addWidget(new CategoryDot(kind, rowW), 0, Qt::AlignVCenter);
        rl->addWidget(cb, 1, Qt::AlignVCenter);
        cleanCard->addFullRow(rowW);
    };
    addCheckRow(CategoryDot::Kind::Backup, checkBackups);
    addCheckRow(CategoryDot::Kind::Temp, checkTemp);
    addCheckRow(CategoryDot::Kind::Thumb, checkThumbs);
    root->addWidget(cleanCard);

    // Semantic feedback banners
    auto *protectedBanner = new appearance::CalloutBanner({}, Status::Neutral, body);
    protectedBanner->setGlyph(Glyph::ShieldCheck);
    auto *protectedLbl = protectedBanner->label();
    protectedLbl->setObjectName(u"cacheProtectedNotice"_s);
    protectedBanner->hide();
    protectedLbl->hide();
    root->addWidget(protectedBanner);

    auto *verifyBanner = new appearance::CalloutBanner(
        u"提示：清理原件备份或任务缓存前，请务必先在手机或电脑上验证压缩后的视频与图片均可正常播放、打开且画面完整。"_s,
        Status::Warning, body);
    auto *verifyHint = verifyBanner->label();
    verifyHint->setObjectName(u"cacheVerifyHint"_s);
    root->addWidget(verifyBanner);

    auto *resultBanner = new appearance::CalloutBanner({}, Status::Success, body);
    auto *resultLbl = resultBanner->label();
    resultLbl->setObjectName(u"cacheResult"_s);
    resultBanner->hide();
    resultLbl->hide();
    root->addWidget(resultBanner);

    root->addWidget(makeHairline(body));

    // Windows standard footer order: [Auxiliary Left] <stretch> [Primary/Danger] [Close]
    auto *historyBtn = makeButton(u"打开历史与备份"_s, "cacheOpenHistory", Button::Quiet);
    historyBtn->setIcon(appearance::icon(Glyph::History));
    historyBtn->setIconSize({14, 14});
    historyBtn->setVisible(owner == &browser);
    auto *cleanBtn = makeButton(u"清理所选缓存"_s, "cacheCleanButton", Button::Primary);
    cleanBtn->setIcon(appearance::icon(Glyph::Trash2));
    cleanBtn->setIconSize({14, 14});
    auto *closeBtn = makeButton(u"关闭"_s, "cacheCloseButton", Button::Secondary);
    root->addLayout(makeDialogButtonRow(cleanBtn, closeBtn, historyBtn));

    queue::Queue::CacheUsage qUsage;
    Browser::ThumbnailCacheUsage tUsage;
    QList<CacheLocation> locations;
    bool busyAction = false;

    const auto syncStorageBar = [&] {
        const auto &t = appearance::tokens();
        QVector<appearance::StorageBar::Segment> segs;
        segs.push_back({u"原件备份"_s, qUsage.backupBytes, t.storageBackup, queue::formatBytes(qUsage.backupBytes)});
        segs.push_back({u"临时缓存"_s, qUsage.tempBytes, t.storageTemp, queue::formatBytes(qUsage.tempBytes)});
        segs.push_back({u"缩略图"_s, tUsage.bytes, t.storageThumb, queue::formatBytes(tUsage.bytes)});
        if (qUsage.protectedBytes > 0) {
            segs.push_back({u"受保护"_s, qUsage.protectedBytes, t.storageProtected, queue::formatBytes(qUsage.protectedBytes)});
        }
        storageBar->setSegments(segs, qUsage.totalBytes() + tUsage.bytes);
    };

    const auto updateActionState = [&] {
        const bool busy = jobs.busy();
        const QString switchBlocked = workDirectorySwitchBlockedReason();
        changeDirBtn->setEnabled(switchBlocked.isEmpty());
        changeDirBtn->setToolTip(switchBlocked.isEmpty() ? u"选择新的本机缓存目录（新任务、缩略图、预览与试压均落盘到新目录）"_s : switchBlocked);
        resetDirBtn->setVisible(jobs.usingCustomWorkDirectory() || !window.offlineWorkDirectory().isEmpty());
        resetDirBtn->setEnabled(switchBlocked.isEmpty());
        resetDirBtn->setToolTip(switchBlocked.isEmpty() ? u"切换回程序默认运行目录；旧目录缓存仍受统一统计与清理支持"_s : switchBlocked);
        const bool selBackups = checkBackups->isEnabled() && checkBackups->isChecked();
        const bool selTemp = checkTemp->isEnabled() && checkTemp->isChecked();
        const bool selThumbs = checkThumbs->isEnabled() && checkThumbs->isChecked();
        const bool canClean = !busy && (selBackups || selTemp || selThumbs);
        cleanBtn->setEnabled(canClean);
        appearance::setButton(*cleanBtn, selBackups ? Button::Danger : Button::Primary);
        cleanBtn->setIcon(roleIcon(Glyph::Trash2, selBackups ? Button::Danger : Button::Primary));
    };

    connect(&appearance::ThemeBus::instance(), &appearance::ThemeBus::themeChanged, dlg, [&] {
        syncStorageBar();
        updateActionState();
    });

    const auto rebuildLocations = [&] {
        while (auto *item = locationsList->takeAt(0)) {
            if (auto *w = item->widget()) { w->hide(); w->setParent(nullptr); w->deleteLater(); }
            else if (auto *sub = item->layout()) {
                while (auto *child = sub->takeAt(0)) {
                    if (auto *cw = child->widget()) { cw->hide(); cw->setParent(nullptr); cw->deleteLater(); }
                    delete child;
                }
                delete sub;
            }
            delete item;
        }
        const bool showDistribution = locations.size() > 1 || (locations.size() == 1 && !locations.first().isCurrent);
        locationsBox->setVisible(showDistribution);
        if (!showDistribution) return;
        locationsTitle->setText(locations.size() > 1
            ? u"缓存分布在 %1 个目录（底栏统计与一键清理均会统一覆盖以下全部目录）："_s.arg(locations.size())
            : u"当前缓存位于旧目录（新目录暂无缓存，底栏统计与一键清理均会覆盖以下目录）："_s);
        for (const auto &loc : locations) {
            auto *rowWidget = new QWidget(locationsBox);
            rowWidget->setObjectName(u"cacheLocationRow"_s);
            auto *row = new QHBoxLayout(rowWidget);
            row->setContentsMargins(0, 0, 0, 0);
            row->setSpacing(space::small);
            QStringList detailParts;
            if (loc.backupBytes > 0) detailParts << u"原件备份 %1"_s.arg(queue::formatBytes(loc.backupBytes));
            if (loc.tempBytes > 0) detailParts << u"临时缓存 %1"_s.arg(queue::formatBytes(loc.tempBytes));
            if (loc.thumbBytes > 0) detailParts << u"缩略图 %1"_s.arg(queue::formatBytes(loc.thumbBytes));
            if (loc.protectedBytes > 0) detailParts << u"受保护 %1"_s.arg(queue::formatBytes(loc.protectedBytes));
            const QString tag = loc.isCurrent ? u"当前目录"_s : loc.isDefault ? u"默认目录"_s : u"历史目录"_s;
            auto *tagBadge = new appearance::StatusBadge(tag, loc.isCurrent ? Status::Active : Status::Neutral, rowWidget);
            auto *lbl = makeWrapLabel(
                u"%1 — %2（%3）"_s.arg(QDir::toNativeSeparators(loc.path), queue::formatBytes(loc.totalBytes()), detailParts.join(u" · "_s)),
                "cacheLocationLabel", Type::Detail);
            appearance::setTabularNumbers(*lbl);
            auto *openLocBtn = makeButton(u"打开目录"_s, "cacheOpenLocationDir", Button::Quiet, rowWidget);
            openLocBtn->setIcon(appearance::icon(Glyph::ExternalLink));
            openLocBtn->setIconSize({13, 13});
            appearance::setFilterControl(*openLocBtn, false);
            const QString targetPath = loc.path;
            connect(openLocBtn, &QPushButton::clicked, rowWidget, [targetPath] {
                if (!targetPath.isEmpty() && QFileInfo::exists(runtime::fileApiPath(targetPath)))
                    QDesktopServices::openUrl(QUrl::fromLocalFile(targetPath));
            });
            row->addWidget(tagBadge, 0, Qt::AlignVCenter);
            row->addWidget(lbl, 1, Qt::AlignVCenter);
            row->addWidget(openLocBtn, 0, Qt::AlignVCenter);
            locationsList->addWidget(rowWidget);
        }
    };

    const auto reload = [&](bool resetChecks,
                            const queue::Queue::CacheUsage *preQ = nullptr,
                            const Browser::ThumbnailCacheUsage *preT = nullptr) {
        qUsage = preQ ? *preQ : jobs.cacheUsage();
        tUsage = preT ? *preT : browser.thumbnailCacheUsage();
        locations = collectCacheLocations(qUsage, tUsage);
        const qint64 total = qUsage.totalBytes() + tUsage.bytes;
        const qint64 cleanable = qUsage.cleanableBytes() + tUsage.bytes;
        summaryLbl->setText(u"当前本机缓存总计：%1（可清理 %2）"_s.arg(queue::formatBytes(total), queue::formatBytes(cleanable)));
        syncStorageBar();
        const QString activeDisplay = jobs.usingCustomWorkDirectory()
            ? QDir::toNativeSeparators(jobs.newWorkDirectory())
            : (QDir::toNativeSeparators(tools.workspace) + u"（默认）"_s);
        pathLbl->setText(u"当前缓存目录：%1"_s.arg(activeDisplay));
        rebuildLocations();

        checkBackups->setText(u"已完成任务的本地原件备份（%1 项 · %2）"_s.arg(qUsage.backupCount).arg(queue::formatBytes(qUsage.backupBytes)));
        const bool hasBackups = qUsage.backupBytes > 0;
        checkBackups->setEnabled(hasBackups);
        if (resetChecks || !hasBackups) checkBackups->setChecked(hasBackups);

        const QString tempDetail = qUsage.tempJobCount > 0
            ? u"%1 项 · %2"_s.arg(qUsage.tempJobCount).arg(queue::formatBytes(qUsage.tempBytes))
            : queue::formatBytes(qUsage.tempBytes);
        checkTemp->setText(u"未完成/失败任务的临时缓存（%1）"_s.arg(tempDetail));
        const bool hasTemp = qUsage.tempBytes > 0;
        checkTemp->setEnabled(hasTemp);
        if (resetChecks || !hasTemp) checkTemp->setChecked(hasTemp);

        checkThumbs->setText(u"缩略图磁盘缓存（%1 张 · %2）"_s.arg(tUsage.count).arg(queue::formatBytes(tUsage.bytes)));
        const bool hasThumbs = tUsage.bytes > 0;
        checkThumbs->setEnabled(hasThumbs);
        if (resetChecks || !hasThumbs) checkThumbs->setChecked(hasThumbs);

        QStringList notes;
        if (!window.offlineWorkDirectory().isEmpty()) {
            notes << u"已配置的自定义缓存目录当前离线（%1），本次运行已临时回退到默认目录；重新连接磁盘或更改目录后生效。"_s
                .arg(QDir::toNativeSeparators(window.offlineWorkDirectory()));
        }
        if (const auto blocked = workDirectorySwitchBlockedReason(); !blocked.isEmpty()) notes << blocked;
        if (qUsage.protectedBytes > 0) {
            notes << u"另有 %1 项进行中、待确认写回或写回保护期任务文件（%2）已受保护，本次不会清理。"_s
                .arg(qUsage.protectedCount).arg(queue::formatBytes(qUsage.protectedBytes));
        }
        const bool showNotes = !notes.isEmpty();
        protectedLbl->setText(notes.join(u'\n'));
        protectedBanner->setVisible(showNotes);
        protectedLbl->setVisible(showNotes);
        updateActionState();
        updateCacheButtonDisplay(qUsage, tUsage);
    };

    connect(changeDirBtn, &QPushButton::clicked, dlg, [&] {
        if (!self || !dlg) return;
        if (const auto blocked = self->workDirectorySwitchBlockedReason(); !blocked.isEmpty()) {
            reload(false);
            showMessage(dlg, QMessageBox::Information, u"暂不能更改缓存目录"_s, blocked);
            return;
        }
        const QString initial = self->jobs.usingCustomWorkDirectory() ? self->jobs.newWorkDirectory() : self->tools.workspace;
        const QString picked = media::choosePath(dlg, queue::localDirectory(initial) ? initial : self->jobs.workspace(),
                                                 self->tools.root.isEmpty() ? self->jobs.workspace() : self->tools.root,
                                                 media::PathMode::Directory, u"选择缓存目录"_s);
        if (!self || !dlg || picked.isEmpty()) return;
        QString feedback;
        queue::Queue::CacheUsage freshQ;
        Browser::ThumbnailCacheUsage freshT;
        busyAction = true;
        const bool changed = self->applyWorkDirectoryChange(picked, dlg, feedback, &freshQ, &freshT);
        busyAction = false;
        if (!self || !dlg) return;
        if (changed) {
            reload(true, &freshQ, &freshT);
            resultBanner->setStatus(Status::Success);
            resultLbl->setText(feedback);
            resultBanner->show();
            resultLbl->show();
        } else if (!feedback.isEmpty()) {
            resultBanner->setStatus(Status::Neutral);
            resultLbl->setText(feedback);
            resultBanner->show();
            resultLbl->show();
        }
    });

    connect(resetDirBtn, &QPushButton::clicked, dlg, [&] {
        if (!self || !dlg) return;
        QString feedback;
        queue::Queue::CacheUsage freshQ;
        Browser::ThumbnailCacheUsage freshT;
        busyAction = true;
        const bool changed = self->applyWorkDirectoryChange({}, dlg, feedback, &freshQ, &freshT);
        busyAction = false;
        if (!self || !dlg) return;
        if (changed) {
            reload(true, &freshQ, &freshT);
            resultBanner->setStatus(Status::Success);
            resultLbl->setText(feedback);
            resultBanner->show();
            resultLbl->show();
        }
    });

    for (auto *cb : {checkBackups, checkTemp, checkThumbs})
        connect(cb, &QCheckBox::toggled, dlg, [&] { updateActionState(); });

    connect(&jobs, &queue::Queue::changed, dlg, [&] { if (!busyAction) reload(false); });

    bool openHistoryAfter = false;
    connect(historyBtn, &QPushButton::clicked, dlg, [&openHistoryAfter, dlg] {
        openHistoryAfter = true;
        if (dlg) dlg->reject();
    });
    connect(closeBtn, &QPushButton::clicked, dlg, &QDialog::reject);

    connect(cleanBtn, &QPushButton::clicked, dlg, [&] {
        if (!self || !dlg) return;
        if (self->jobs.busy()) {
            reload(false);
            return;
        }
        const bool doBackups = checkBackups->isEnabled() && checkBackups->isChecked();
        const bool doTemp = checkTemp->isEnabled() && checkTemp->isChecked();
        const bool doThumbs = checkThumbs->isEnabled() && checkThumbs->isChecked();
        if (!doBackups && !doTemp && !doThumbs) return;

        qint64 selectedBytes = 0;
        QStringList lines;
        if (doBackups) {
            selectedBytes += qUsage.backupBytes;
            lines << u"• 已完成任务的本地原件备份（%1 项 · %2）"_s.arg(qUsage.backupCount).arg(queue::formatBytes(qUsage.backupBytes));
        }
        if (doTemp) {
            selectedBytes += qUsage.tempBytes;
            lines << u"• 未完成/失败任务的临时缓存（%1）"_s.arg(queue::formatBytes(qUsage.tempBytes));
        }
        if (doThumbs) {
            selectedBytes += tUsage.bytes;
            lines << u"• 缩略图磁盘缓存（%1 张 · %2）"_s.arg(tUsage.count).arg(queue::formatBytes(tUsage.bytes));
        }

        QPointer<QMessageBox> confirm(new QMessageBox(dlg));
        const auto confirmGuard = qScopeGuard([confirm] { if (confirm) delete confirm; });
        confirm->setObjectName(u"cacheCleanConfirm"_s);
        confirm->setTextFormat(Qt::PlainText);
        confirm->setIcon(QMessageBox::Warning);
        confirm->setIconPixmap(messageIconPixmap(QMessageBox::Warning, confirm->devicePixelRatioF()));
        confirm->setWindowTitle(u"确认清理本机缓存"_s);
        const bool touchesMedia = doBackups || doTemp;
        const bool multiDir = locations.size() > 1 || (locations.size() == 1 && !locations.first().isCurrent);
        const QString scopeNote = multiDir ? u"（覆盖当前目录及历史缓存目录）"_s : QString{};
        if (touchesMedia) {
            confirm->setText(
                u"清理前请先确认：您已检查手机或电脑中压缩保存/写回的视频与图片均可正常播放、打开且画面完整！\n\n"
                u"本次将永久删除以下本机缓存%1（共 %2）：\n%3\n\n"
                u"删除后，上述电脑端原件备份与临时缓存将无法通过本程序恢复。确定要继续清理吗？"_s
                    .arg(scopeNote, queue::formatBytes(selectedBytes), lines.join(u'\n')));
        } else {
            confirm->setText(
                u"确定要清理缩略图磁盘缓存%1（%2 张 · %3）吗？\n\n"
                u"清理缩略图不会影响手机或电脑上的视频与图片文件，下次浏览时会自动重新生成。"_s
                    .arg(scopeNote).arg(tUsage.count).arg(queue::formatBytes(tUsage.bytes)));
        }
        auto *acceptBtn = confirm->addButton(touchesMedia ? u"已验证，确认清理"_s : u"确认清理"_s, QMessageBox::DestructiveRole);
        acceptBtn->setObjectName(u"cacheConfirmAccept"_s);
        auto *cancelBtn = confirm->addButton(u"取消"_s, QMessageBox::RejectRole);
        cancelBtn->setObjectName(u"cacheConfirmCancel"_s);
        appearance::setDangerConfirmation(*confirm, *acceptBtn, *cancelBtn);
        appearance::syncNativeWindowTheme(*confirm);
        confirm->exec();
        if (!self || !dlg || !confirm || confirm->clickedButton() != acceptBtn) return;

        busyAction = true;
        qint64 freed = 0;
        QStringList doneParts;
        QString errMsg;
        qsizetype failedCount = 0;
        if (doBackups || doTemp) {
            self->window.stopReviewPlayer();
            const auto qRes = self->jobs.cleanCache(doBackups, doTemp);
            freed += qRes.freedBytes;
            failedCount += qRes.failedItems;
            if (!qRes.error.isEmpty()) errMsg = qRes.error;
            if (qRes.backupsRemoved > 0) doneParts << u"原件备份 %1 项"_s.arg(qRes.backupsRemoved);
            if (qRes.tempJobsCleared > 0) doneParts << u"任务缓存 %1 项"_s.arg(qRes.tempJobsCleared);
        }
        if (doThumbs) {
            const qint64 thumbFreed = self->browser.clearThumbnailCache();
            freed += thumbFreed;
            if (thumbFreed > 0) doneParts << u"缩略图缓存 %1"_s.arg(queue::formatBytes(thumbFreed));
        }
        self->pruneHistoryAndPersist();
        busyAction = false;

        reload(true);
        const qint64 left = qUsage.totalBytes() + tUsage.bytes;
        if (failedCount > 0 || !errMsg.isEmpty()) {
            resultBanner->setStatus(Status::Warning);
            resultLbl->setText(u"已释放 %1，部分项目未能删除（%2），当前缓存 %3。"_s
                .arg(queue::formatBytes(freed), errMsg.isEmpty() ? u"文件可能正被占用"_s : errMsg, queue::formatBytes(left)));
        } else {
            resultBanner->setStatus(Status::Success);
            const QString detail = doneParts.isEmpty() ? QString{} : u"（%1）"_s.arg(doneParts.join(u"、"_s));
            resultLbl->setText(u"已释放 %1%2，当前本机缓存 %3。"_s.arg(queue::formatBytes(freed), detail, queue::formatBytes(left)));
        }
        resultBanner->show();
        resultLbl->show();
    });

    reload(true);
    dlg->exec();
    if (!self) return;
    if (self->cacheRefreshTimer.isActive()) self->refreshCacheStatus();
    if (openHistoryAfter) self->window.showHistory();
}

void Product::showHardware() { showHardwareDialog(&browser, jobs, hardware); }

std::optional<TrialSourceRef> Product::focusedForTrial() const {
    if (browser.isMtp()) {
        auto pick = browser.mtpPick(true); if (!pick) return {};
        const auto &v = pick->rows.front().second.view; return TrialSourceRef{v.bytes, v.originalName.toUtf8(), {}, std::move(pick)};
    }
    auto scope = browser.focusedSelection(); if (!scope) return {};
    const auto f = scope->files.front(); return TrialSourceRef{f.bytes, f.path, std::move(scope), {}};
}

bool Product::trialFresh(const TrialSourceRef &in) const {
    if (in.mtp) return browser.mtpFresh(*in.mtp);
    const auto &s = *in.adb; return trialSource.current(s.device) && (!s.generation || browser.selectionFresh(s, s.generation));
}

void Product::refreshImageSettings() {
    const auto file = focusedForTrial();
    const bool ok = file && file->bytes && file->bytes <= queue::imageInputMax && photoFormatFromName(file->name) != image::Format::Unknown && !gifName(file->name);
    const bool working = imageTrial && (imageTrial->working() || imageTrial->prompting());
    imageTrialButton->setEnabled(imageTrial || (images && ok && !jobs.busy() && !busyUi()));
    imageTrialButton->setToolTip(imageTrial ? QString{} : !images ? u"此构建未启用图片压缩。"_s : jobs.busy() ? u"队列正在处理任务，结束后可试压。"_s
        : (transferBusy() || identifying) ? u"USB 传输进行中，结束后可试压。"_s : working ? u"正在结束上一次试压。"_s : !ok ? u"选中一张不超过 256 MiB 的静态图片。"_s : QString{});
}

void Product::imageTrialSourceChanged() {
    const bool ready = browser.isMtp() ? browser.mtpDevice().ready() : (browser.currentDevice().state == Connection::Ready);
    if (videoTrial && videoTrial->pulling() && (!ready || browser.mediaKind() != MediaKind::Video))
        videoTrial->cancelIfPulling();
    if (!imageTrial) return;
    if (imageTrial->pulling() && (!ready || browser.mediaKind() != MediaKind::Image)) { imageTrial->reject(); return; }
    imageTrial->updateConnectionNotice(ready);
}

void Product::startImageTrial() {
    if (imageTrial) { imageTrial->raise(); imageTrial->activateWindow(); return; }
    if (!images || busyUi() || jobs.busy() || browser.mediaKind() != MediaKind::Image) return;
    const auto file = focusedForTrial(); if (!file || !file->bytes || file->bytes > queue::imageInputMax || !trialFresh(*file)) return;
    if (!queue::fits(queue::available(activeScratchDirectory()), 4 * qint64(file->bytes))) {
        showMessage(&browser, QMessageBox::Information, u"空间不足"_s, u"电脑临时工作盘剩余空间不够，无法放下图片试压所需的临时文件。"_s); return;
    }
    const QPointer<Product> self(this);
    imageTrial = new ImageTrialDialog(browser, trialSource, tools, images, window.exportDirectory(), *file, photoFields->value(),
        [self](const TrialSourceRef &ref) { return self && self->trialFresh(ref); }, [self] { return !self || self->jobs.busy(); },
        [self] { if (self) self->refreshSettings(); }, customCacheDirectory());
    connect(imageTrial, &QObject::destroyed, this, [self] {
        if (self) { self->imageTrial = nullptr; self->refreshSettings(); }
    });
    imageTrial->show(); refreshSettings();
}

void Product::startTrial() {
    if (jobs.busy()) return;
    if (videoTrial->active()) { videoTrial->widget()->show(); videoTrial->widget()->raise(); videoTrial->widget()->activateWindow(); return; }
    if (busyUi()) return;
    const auto file = focusedForTrial(); const auto caps = jobs.capabilities();
    if (!file || !trialFresh(*file) || jobs.checking() || !media::settingsIssue(settings, caps).isEmpty()) return;
    const QPointer<Product> self(this);
    videoTrial->launch(*file, settings, caps, [self](const TrialSourceRef &r) { return self && self->trialFresh(r); },
        [self] { return !self || self->jobs.busy(); },
        [self](media::Settings used) { if (self) { self->settings = std::move(used); self->automaticTarget = false; self->presets = media::readPresets(self->tools.workspace); self->syncSettings(); } },
        [self](const TrialSourceRef &r, media::Info i) { if (self && self->trialFresh(r)) { self->inspected = std::pair(r, std::move(i)); self->refreshSettings(); } },
        [self] {
            if (!self) return;
            self->refreshSettings();
            if (self->pendingMainClose && (!self->videoTrial || !self->videoTrial->active())) {
                self->pendingMainClose = false;
                self->closingFromPending = true;
                QMetaObject::invokeMethod(&self->browser, &QWidget::close, Qt::QueuedConnection);
            }
        });
}
}
