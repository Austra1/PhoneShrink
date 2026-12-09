#pragma once
#include "queue/window.h"
#include "ui/browser.h"
#include "ui/image_trial_dialog.h"
#include "ui/mtp_browse.h"
#include "ui/photo_settings.h"
#include "ui/video_trial_launcher.h"
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <variant>

namespace phoneshrink::appearance {
class CalloutBanner;
class StatusDot;
}
namespace phoneshrink::media { class QuickPanel; }
class QAction;
class QCheckBox;
class QComboBox;
class QDialog;
class QLabel;
class QPushButton;
class QProgressBar;

namespace phoneshrink {
template<class> struct TestAccess;
class Browser;
namespace mtp { class TransactionWriter; }

class Product final : public QObject {
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    Product(Browser &, queue::Queue &, queue::Source &trialSource, media::Tools, const QString &preferences,
            std::shared_ptr<const queue::ImageProcessor> images = {}, mtp::TransactionWriter *writer = nullptr);
    ~Product() override;
    bool selectConnectionMode(ConnectionMode);
protected:
    bool eventFilter(QObject *, QEvent *) override;
private:
    using SelectionOrigin = std::variant<BrowseSelection, MtpSelection>;
    bool transferBusy() const;
    bool busyUi() const;
    std::optional<TrialSourceRef> focusedForTrial() const;
    bool trialFresh(const TrialSourceRef &) const;
    const media::Info *selectedInfo() const;
    media::Settings resolved() const;
    media::Settings forQueue() const;
    queue::OutputMode selectedDestination(bool still) const;
    bool allowVideoSubmission(const media::Settings &);
    void refreshConnectionActions();
    void syncSettings();
    void syncPhotoPresets();
    void loadPhotoPresets();
    void openPresets();
    void enqueue(queue::OutputMode);
    void enqueuePhotos(queue::OutputMode);
    void enqueueMtp(queue::OutputMode, bool still);
    void submitPhotos(SelectionOrigin, queue::OutputMode, const std::function<bool()> &fresh,
                      QList<queue::ExportIssue> issues = {}, std::optional<PhotoCompression> snapshot = {});
    void refreshImageSettings();
    void startImageTrial();
    void imageTrialSourceChanged();
    void refreshSettings();
    void progress();
    void renderProgress();
    void syncQueueStatusPalette();
    void applyTheme();
    void scheduleCacheRefresh(int delayMs = 800);
    void refreshCacheStatus();
    void updateCacheButtonDisplay(const queue::Queue::CacheUsage &, const Browser::ThumbnailCacheUsage &);
    qint64 totalCacheBytes() const;
    QString customCacheDirectory() const;
    QString activeScratchDirectory() const;
    QString workDirectorySwitchBlockedReason() const;
    void syncCacheDirectory();
    void pruneHistoryAndPersist();
    struct CacheLocation {
        QString path;
        bool isDefault = false;
        bool isCurrent = false;
        qint64 backupBytes = 0;
        qint64 tempBytes = 0;
        qint64 protectedBytes = 0;
        qint64 thumbBytes = 0;
        qsizetype thumbCount = 0;
        qint64 totalBytes() const { return backupBytes + tempBytes + protectedBytes + thumbBytes; }
    };
    QList<CacheLocation> collectCacheLocations(const queue::Queue::CacheUsage &, const Browser::ThumbnailCacheUsage &) const;
    bool applyWorkDirectoryChange(const QString &candidate, QWidget *dialogParent, QString &feedback,
                                  queue::Queue::CacheUsage *outQ = nullptr, Browser::ThumbnailCacheUsage *outT = nullptr);
    void openCacheManager(QWidget *parent = nullptr);
    void showHardware();
    void startTrial();

    Browser &browser;
    queue::Queue &jobs;
    queue::Source &trialSource;
    media::Tools tools;
    const std::shared_ptr<const queue::ImageProcessor> images;
    mtp::TransactionWriter *const writer;
    queue::Window window;
    media::Settings settings;
    QJsonObject presets, photoPresets;
    media::QuickPanel *quickPanel = nullptr;
    QComboBox *savedPhoto = nullptr, *videoPurpose = nullptr, *imagePurpose = nullptr;
    PhotoSettingsFields *photoFields = nullptr;
    QCheckBox *photoIndividual = nullptr, *keepOriginal = nullptr, *imageKeepOriginal = nullptr;
    QPushButton *advanced = nullptr, *trialButton = nullptr, *imageTrialButton = nullptr, *computerEnqueue = nullptr, *imageComputer = nullptr, *cacheButton = nullptr, *openQueueButton = nullptr;
    QLabel *videoWriteHint = nullptr, *imageWriteHint = nullptr, *compressionMeta = nullptr, *queueStatus = nullptr;
    appearance::CalloutBanner *compressionBanner = nullptr, *videoWriteBanner = nullptr, *imageWriteBanner = nullptr;
    appearance::StatusDot *queueDot = nullptr;
    QAction *themeSystemAction = nullptr, *themeLightAction = nullptr, *themeDarkAction = nullptr;
    QString preferencesPath;
    QProgressBar *queueBar = nullptr;
    bool queueStatusWarning = false, queueStatusActive = false;
    QTimer cacheRefreshTimer;
    std::unique_ptr<VideoTrialLauncher> videoTrial;
    QPointer<ImageTrialDialog> imageTrial;
    QPointer<QDialog> hardware;
    mtp::Ticket identifying;
    quint64 identifyingSequence = 0;
    bool closingWindows = false, automaticTarget = true, pendingMainClose = false, closingFromPending = false, cacheDirSynced = false;
    QString syncedCacheDir;
    QStringList syncedCacheRoots;
    QSet<QString> activeBatchIds;
    std::optional<std::pair<TrialSourceRef, media::Info>> inspected;
};
}
