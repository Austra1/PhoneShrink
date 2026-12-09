#pragma once
#include "catalog/library.h"
#include "catalog/preview.h"
#include "device/protocol.h"
#include "ui/catalog_model.h"
#include "ui/gallery.h"
#include "ui/mtp_browse.h"
#include <QMainWindow>

class QCheckBox;
class QComboBox;
class QHBoxLayout;
class QLabel;
class QPushButton;
class QSpinBox;
class QStackedLayout;
class QVBoxLayout;

namespace phoneshrink {
namespace appearance {
class SettingsCard;
class Spinner;
class WindowChrome;
enum class Illustration;
}
template<class> struct TestAccess;
class GalleryThumbnails;
class ThumbTask;

class Browser final : public QMainWindow {
    Q_OBJECT
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    explicit Browser(RunPaths paths);
    ~Browser() override;

    bool scanning() const { return isMtp() ? (mtpBrowse && mtpBrowse->busy()) : (library && library->busy()); }
    void startLibrary(std::unique_ptr<VideoLibrary> fixture = {}, VideoLibrary::Read fixtureThumbnails = {}, bool autoConnectUsb = true);
    const VideoLibrary *videoLibrary() const { return library.get(); }
    MediaKind mediaKind() const { return viewKind; }
    void setMediaKind(MediaKind);
    Gallery *videoGallery() const { return gallery; }
    const QByteArray &directory() const { return folder; }
    qsizetype folders() const { return gallery ? gallery->folderCount() : 0; }
    Preview *previewState() { return &preview; }
    CatalogModel *catalog() { return &model; }
    AdbService &readService() { return adb; }

    void enableQueue();
    void setQueueBadge(int count);
    void installProduct(QWidget *settings, QWidget *status, QPushButton *tools, QWidget *actions,
                        QWidget *stillSettings = nullptr, QWidget *stillActions = nullptr);
    void mediaReplaced(MediaKind, const DeviceRef &, const FileObservation &before);
    const BrowseMedia *selectedVideoMetadata() const;
    qsizetype selectedMediaCount() const { return selectedIds().size(); }
    std::optional<BrowseSelection> enqueueSelection() const;
    std::optional<FileObservation> browseFocused();
    std::optional<BrowseSelection> focusedSelection();
    std::optional<BrowseSelection> browseSelection() const;
    quint64 libraryGeneration() const;
    bool selectionFresh(const BrowseSelection &, quint64 generation) const;
    void queueHasPriority(bool);
    void trialHasPriority(bool);
    const DeviceRef &currentDevice() const { return device; }
    void setEnqueueStatus(bool ready, const QString &reason);

    void enableConnections(mtp::Library &, std::function<bool(ConnectionMode)>,
                           std::optional<ConnectionMode> saved = {}, bool autoStart = true,
                           std::unique_ptr<VideoLibrary> adbFixture = {}, VideoLibrary::Read adbThumbs = {});
    bool isMtp() const { return connection == ConnectionMode::Mtp; }
    bool connectionChosen() const { return !connectionBox || connection.has_value(); }
    const MtpDeviceRef &mtpDevice() const;
    std::optional<MtpPick> mtpPick(bool focusedOnly) const;
    bool mtpFresh(const MtpPick &) const;
    std::optional<PreviewCopy> completedMtpPreview(const MtpPick &) const;
    QString mtpFolderLabel(const QByteArray &key) const;
    mtp::Library *mtpLibrary() const { return mtpBrowse ? &mtpBrowse->library : nullptr; }
    void mtpMediaUpdated(MediaKind, const MtpDeviceRef &, const MtpSnapshot &, const MtpSnapshot &);
    bool previewBusy() const { return preview.busy() || preview.playing() || bool(imageTask) || bool(mtpPreviewTicket); }
    void setCacheDirectories(const QString &customCacheDir, const QStringList &knownCacheDirs = {});
    QString activeScratchDirectory() const;
    QString activeThumbnailDirectory() const;
    bool hasThumbnailsInCacheRoot(const QString &cacheRoot) const;
    struct ThumbnailDirUsage {
        QString cacheRoot;
        QString thumbDir;
        bool isDefault = false;
        qint64 bytes = 0;
        qsizetype count = 0;
    };
    struct ThumbnailCacheUsage {
        qint64 bytes = 0;
        qsizetype count = 0;
        QList<ThumbnailDirUsage> directories;
    };
    ThumbnailCacheUsage thumbnailCacheUsage() const;
    qint64 clearThumbnailCache();
signals:
    void queueRequested();
    void mediaSelectionChanged();
    void focusChanged();
    void deviceChanged();
    void librarySnapshotChanged();
    void thumbnailCacheChanged();
private:
    void buildUi();
    void bindThumbnailLookup();
    void deviceList();
    void libraryState();
    void refreshBrowser();
    bool inFolder() const { return gallery->page() == Gallery::Page::Folder; }
    bool refreshingFolder() const { return isMtp() ? (mtpBrowse && mtpBrowse->refreshingFolder()) : (library && library->refreshingFolder()); }
    QString folderRefreshStatus() const;
    void applyLibraryDelta(MediaKind, const BoundRoot &, const QVector<FileObservation> &,
                           const QVector<DirectoryGroup> &, const QVector<QByteArray> &removed = {});
    void galleryContext();
    void project(MediaKind);
    void updateLibraryMode();
    void captureSelection();
    void updateThumbnailPriority();
    bool sourceCurrent() const;
    void chooseDevice();
    void applyFilter();
    void updateConnectIcon(bool warning);
    void updateConnectIconArt(bool warning, appearance::Illustration kind, bool force = false);
    void applyTheme();
    void alarms();
    void syncSelection();
    QVector<int> selectedIds() const;
    QString selectionSummary() const;
    QString adbFolderLabel(const FileObservation &) const;
    void restoreSelection();
    BrowseSelection selectedScope(int &excluded) const;
    void focusVideo();
    void readFocused(bool play, bool explicitAction);
    void closeImagePreview();
    void startImagePreview();
    void applyImageMetadata(int rowId, BrowseMedia decoded, const QString &message);
    void mediaFields();
    void image(const QImage &frame);
    void selectConnection(ConnectionMode, bool start = true);
    void startMtpConnection();
    void refreshMtpDevices();
    void mtpDeviceList();
    void scanMtp(MtpDeviceRef);
    void resetProjection(bool clearQuery = false);
    void readMtp(bool play);
    void closeMtpPreview();
    QString defaultScratchDirectory() const;
    QString defaultThumbnailDirectory(bool ensureExists) const;
    QList<ThumbnailDirUsage> collectThumbnailTargets() const;

    RunPaths paths;
    QString customCacheDir;
    QStringList extraCacheDirs;
    bool product = false, enqueueReady = true, libraryFixture = false;
    AdbService adb;
    Preview preview;
    CatalogModel model;
    std::unique_ptr<VideoLibrary> library;
    std::unique_ptr<GalleryThumbnails> thumbnails;
    std::unique_ptr<MtpBrowse> mtpBrowse;
    std::optional<ConnectionMode> connection;
    std::function<bool(ConnectionMode)> acceptConnection;
    QComboBox *connectionBox = nullptr;
    QTimer mtpInventoryTimer, galleryOrderTimer;
    mtp::Ticket mtpInventory, mtpPreviewTicket;
    std::optional<MtpDeviceKey> mtpPreferred;
    QString mtpInventoryError;
    std::shared_ptr<QTemporaryDir> mtpPreviewDir;
    std::shared_ptr<std::atomic_bool> mtpPreviewCancel;
    std::optional<MtpPick> mtpPreviewSource;
    quint64 mtpPreviewSequence = 0, mtpInventorySequence = 0, imageSequence = 0, folderRefreshSequence = 0;
    bool mtpAccessEnabled = false, queuePriority = false, trialPriority = false, resetting = false, restoringProjection = false;
    VideoLibrary::Read libraryMediaRead;
    QPointer<ThumbTask> imageTask;
    Gallery *gallery = nullptr;
    DeviceRef device;
    QVector<DeviceRef> shownDevices;
    QByteArray root, folder, refreshedFolder;
    QString folderRefreshResult;
    int focused = -1, savedFocus = -1, savedAnchor = -1, savedAnchorTop = 0;
    struct ViewMemory { QVector<int> selection; int focus = -1, anchor = -1, anchorTop = 0; };
    std::array<Gallery::View, 2> savedGalleryViews{};
    std::array<ViewMemory, 2> savedFileViews{};
    MediaKind viewKind = MediaKind::Video;
    std::optional<FileObservation> focusedObservation;
    std::optional<CatalogRow::MtpRow> focusedMtp;
    qsizetype enqueueCount = 0;
    QVector<int> savedSelection;

    QLabel *badge, *chosen, *clipStats, *clipMessage, *frameView, *previewTitle, *connectTitle, *connectHelp, *connectIcon;
    ElidedLabel *clipTitle, *clipPath;
    QComboBox *devices, *minSize, *codec, *resolution;
    QCheckBox *hideProcessed = nullptr;
    QSpinBox *customSize = nullptr;
    QVBoxLayout *workspaceLayout, *rightLayout;
    QHBoxLayout *toolbarLocation, *toolbarDevice, *toolbarTools, *selectionLayout;
    QWidget *selectionBar, *pathRow, *sidebar, *connectCard, *connectionChoices;
    QWidget *enqueueActions = nullptr, *videoSettings = nullptr, *imageSettings = nullptr, *imageActions = nullptr;
    QWidget *librarySurface = nullptr, *deviceCapsule = nullptr, *deviceDivider = nullptr, *authGuide = nullptr, *clipStatsRow = nullptr;
    appearance::WindowChrome *chrome = nullptr;
    appearance::Spinner *connectSpinner = nullptr;
    appearance::SettingsCard *infoCard = nullptr;
    QStackedLayout *catalogArea;
    QPushButton *firstConnect, *copyPath, *connectUsb, *queueButton, *reload, *stop, *selectMedia, *read, *play, *stopPreview;
    QPushButton *clearFiltersButton = nullptr;
    bool connectWarning = false;
    int connectArtKind = -1;
    int firstConnectGlyph = -1;
    bool firstConnectPrimary = true;
};
}
