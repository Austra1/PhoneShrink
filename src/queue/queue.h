#pragma once
#include "image/preview.h"
#include "queue/image_backend.h"
#include "queue/source.h"
#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QHash>
#include <QPointer>
#include <QSet>
#include <QtConcurrent>
#include <utility>
#include <variant>

namespace phoneshrink { template<class> struct TestAccess; }
namespace phoneshrink::queue {
struct Progress {
    QString id, phase, encoder, unit;
    double done = 0, total = 0, speed = 0;
    std::optional<double> eta;
    qint64 outputBytes = -1;
};

struct ExportIssue {
    QString source, reason;
    bool pathIssue = false;
    bool operator==(const ExportIssue &) const = default;
};

struct ExportChoices {
    qsizetype eligible = 0;
    QList<ExportIssue> issues;
    QList<QPair<std::variant<FileObservation, MtpSnapshot>, QString>> imageTargets{};
    QList<QPair<QString, QStringList>> videoChanges{};
    bool operator==(const ExportChoices &) const = default;
};

enum class ActionCode { Ok, Started, Queued, Rejected, NeedsConflictChoice, Blocked };
struct ActionResult {
    ActionCode code = ActionCode::Ok;
    QString message{};
    QString focusId{};
    std::optional<ExportChoices> exportChoices{};
    bool ok() const { return code == ActionCode::Ok || code == ActionCode::Started || code == ActionCode::Queued; }
};

struct SourceItem {
    MediaKind kind = MediaKind::Video;
    QString sourceFolder;
    std::optional<DeviceRef> adbDevice;
    std::optional<FileObservation> adbFile;
    std::optional<MtpOrigin> mtpOrigin;
    bool isMtp() const { return mtpOrigin.has_value(); }
    QByteArray idKey() const { return mtpOrigin ? mtpOrigin->file.object.wpdPuid.toUtf8() : adbFile ? adbFile->path : QByteArray{}; }
    QString name() const {
        return mtpOrigin ? mtpOrigin->file.originalName
                         : adbFile ? QString::fromUtf8(adbFile->path).section(u'/', -1) : QString{};
    }
    quint64 bytes() const { return mtpOrigin ? mtpOrigin->file.bytes : adbFile ? adbFile->bytes : 0; }
    QString dedupKey() const;
};
QList<SourceItem> toSourceItems(const BrowseSelection &, MediaKind);
QList<SourceItem> toSourceItems(const MtpSelection &, MediaKind);

struct ImageExclusion { FileObservation file; QString reason; };
using FrozenPhotos = QHash<QByteArray, QJsonObject>;
struct VideoReview { QJsonObject plan; QString reason; };
using VideoReviews = QHash<QByteArray, VideoReview>;
struct ImageAdmission { BrowseSelection eligible; QList<ImageExclusion> excluded; QString message; };
struct MtpImageAdmission { MtpSelection eligible; QList<QPair<MtpSnapshot, QString>> excluded; QString message; };

QString reviewDeviceLabel(const Job &);

class Queue final : public QObject {
    Q_OBJECT
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    Queue(QString root, media::Tools, Source &,
          std::shared_ptr<const ImageProcessor> images = {},
          MtpSource *mtp = nullptr, MtpWriter *writer = nullptr);
    ~Queue() override;

    QString error() const { return store.error; }
    bool storeOpen() const { return store.open(); }
    QString workspace() const { return store.root; }
    const QStringList &corruptRecordIds() const { return store.corruptIds; }
    QString newWorkDirectory() const { return newWork.isEmpty() ? workspace() : newWork; }
    bool usingCustomWorkDirectory() const { return !newWork.isEmpty(); }
    bool setNewWorkDirectory(const QString &);
    QStringList knownWorkDirectories() const { return knownWorkDirs; }
    void setKnownWorkDirectories(const QStringList &dirs);
    QStringList allCacheRoots() const;
    bool pruneEmptyHistoryDirectories(const std::function<bool(const QString &)> &hasExternalCache = {});

    const QList<Job> &jobs() const { return items; }
    bool paused() const { return halted; }
    bool busy() const { return !current.id.isEmpty(); }
    bool restoringBackup() const;
    bool usesTransport() const;
    ConnectionMode connectionMode() const { return selectedMode; }
    bool canSelectConnectionMode(ConnectionMode) const;
    bool selectConnectionMode(ConnectionMode);
    void selectDraftDevice(const DeviceRef &, const MtpDeviceRef & = {});
    Progress progress() const { return current.last; }

    const media::Capabilities &capabilities() const { return caps; }
    bool checking() const { return discovering; }
    void discover(bool refresh = false);

    bool canReplace(const BrowseSelection &, OutputMode = OutputMode::PhoneReplace) const;
    bool canReplaceDevice(const DeviceRef &d, OutputMode = OutputMode::PhoneReplace) const {
        return selectedMode == ConnectionMode::Adb && phoneDevice(d) && source.supportsReplace();
    }
    bool canReplace(const MtpSelection &, OutputMode) const;
    QString destinationIssue(const Job &, OutputMode) const;
    QString targetIssue(const Job &, const QString &) const;
    VideoReview reviewVideo(const media::Info &, const media::Settings &, OutputMode) const;

    ImageAdmission assessImages(const BrowseSelection &, bool computer = false, bool checked = false) const;
    MtpImageAdmission assessImages(const MtpSelection &, bool computer = false, bool checked = false) const;

    // Unified enqueue entry points with cross-transport (ADB/MTP) deduplication.
    ActionResult enqueueVideos(const QList<SourceItem> &, const media::Settings &, const QString &directory,
                               OutputMode, bool keep, const std::optional<ExportChoices> &accepted = {},
                               const QList<ExportIssue> &sourceIssues = {}, const VideoReviews *reviews = nullptr,
                               bool dryRun = false);
    ActionResult enqueueImages(const QList<SourceItem> &, image::Preset jpegPreset, const QString &exportDir,
                               OutputMode, bool keep = false, const std::optional<ExportChoices> &accepted = {},
                               const FrozenPhotos *checked = nullptr, const QList<ExportIssue> &sourceIssues = {},
                               bool dryRun = false);

    ActionResult startBatch(bool previewBeforeWrite = false);
    ActionResult resume();
    void pause();
    ActionResult approve(const QString &id);
    ActionResult retry(const QString &id, const QString &newTarget = {});
    ActionResult saveInstead(const QString &id, const QString &target);
    ActionResult cancel(const QString &id);
    ActionResult clearDrafts();
    ActionResult removeJob(const QString &id, bool includeBackup = false);

    ActionResult restoreBackup(const QString &id, const QString &target, QString *restoreId = nullptr);
    ActionResult removeBackup(const QString &id);
    bool canDiscardCache(const Job &) const;
    ActionResult discardCache(const QString &id);
    struct CacheDirUsage {
        QString directory;
        qint64 backupBytes = 0;
        qint64 tempBytes = 0;
        qint64 protectedBytes = 0;
        qint64 totalBytes() const { return backupBytes + tempBytes + protectedBytes; }
    };
    struct CacheUsage {
        qint64 backupBytes = 0;
        qsizetype backupCount = 0;
        qint64 tempBytes = 0;
        qsizetype tempJobCount = 0;
        qint64 orphanBytes = 0;
        qint64 protectedBytes = 0;
        qsizetype protectedCount = 0;
        QList<CacheDirUsage> directories;
        qint64 totalBytes() const { return backupBytes + tempBytes + protectedBytes; }
        qint64 cleanableBytes() const { return backupBytes + tempBytes; }
    };
    struct CacheCleanResult {
        qint64 freedBytes = 0;
        qsizetype backupsRemoved = 0;
        qsizetype tempJobsCleared = 0;
        qsizetype failedItems = 0;
        QString error;
    };
    CacheUsage cacheUsage() const;
    CacheCleanResult cleanCache(bool removeBackups, bool discardTempCaches);
    qint64 cachedBytes() const;

    bool canRequestMtpRollback(const Job &) const;
    ActionResult requestMtpRollback(const QString &id);
    bool canCancel(const Job &) const;

    ActionResult setDraftPreset(const QString &id, int qualityLevel);
    ActionResult setDraftVideoSettings(const QString &id, const media::Settings &);
    ActionResult setDraftPreset(const QString &id, image::Preset);
    QString reviewDeviceIssue(const Job &) const;
    image::PreviewFrames reviewImagePreview(const Job &, QSize fitBox, QSize detailBox, const image::Cancel &) const;

    struct BatchCounts { qsizetype exports = 0, writes = 0, withoutBackup = 0, copies = 0; };
    BatchCounts batchCounts(bool continuing) const;
    Processed processed(const DeviceRef &, const FileObservation &) const;
    Processed processed(const MtpDeviceRef &, const MtpSnapshot &) const;
    void transportChanged();
    qsizetype draftCount(bool allModes = false) const;
    qsizetype draftsWaitingForDevice() const;
    bool hasBatchWork() const;
    bool matchingPhonesReady(bool drafts = false) const;

signals:
    void changed();
    void advanced();
    void processedChanged();
    void mediaReplaced(MediaKind, const DeviceRef &, const FileObservation &before);
    void mtpMediaUpdated(MediaKind, const MtpDeviceRef &, const MtpSnapshot &before, const MtpSnapshot &after);

private:
    enum class Stop { None, Pause, Cancel, Space, Disconnect };
    enum class Step { Idle, Pull, Local, PhoneWrite, FreezeDir };
    struct RateSample { qint64 ms = 0; quint64 bytes = 0; };
    struct Slot {
        QString id;
        Stop stop = Stop::None;
        Step step = Step::Idle;
        Progress last;
        std::shared_ptr<media::Cancel> token;
        QString ratePhase;
        QElapsedTimer clock;
        qint64 lastEmitMs = -1;
        QList<RateSample> window;
        bool usingUsb() const { return step == Step::Pull || step == Step::PhoneWrite || step == Step::FreezeDir; }
    };

    Store store;
    media::Tools tools;
    Source &source;
    const std::shared_ptr<const ImageProcessor> images;
    MtpSource *const mtpSource;
    MtpWriter *const mtpWriter;
    ConnectionMode selectedMode = ConnectionMode::Adb;
    std::optional<DeviceRef> selectedDraftAdb;
    MtpDeviceRef selectedDraftMtp;
    QList<Job> items;
    QHash<QString, int> positions;
    QMultiHash<QByteArray, int> successfulAdb;
    QMultiHash<QString, int> successfulMtp;
    QSet<QString> sessionVerified; // "<jobId>:<attempt>" hashed in this process run (avoids duplicate multi-GB SHA-256)
    media::Capabilities caps;
    Slot current;
    std::shared_ptr<media::Cancel> discoverCancel;
    QThreadPool workers;
    bool halted = true, closing = false, discovering = false, capsKnown = false;
    QString newWork;
    QStringList knownWorkDirs;

    int index(const QString &) const;
    void indexSuccess(int);
    void rebuildIndices();
    bool write(const QList<Job> &);
    bool write(Job);
    bool activeMode(const Job &) const;
    bool currentSource(const Job &) const;
    bool matchingPhone(Job &) const;
    bool draftCandidate(const Job &) const;
    bool bindDraft(Job &) const;
    void stopSource(const Job &);
    bool mtpWriteAccepted(const MtpOrigin &, MediaKind) const;
    QString findActiveDuplicate(const SourceItem &) const;
    bool hasActiveDuplicate(const SourceItem &s) const { return !findActiveDuplicate(s).isEmpty(); }
    bool hasActiveRestoreFor(const QString &backupJobId) const;
    QString freezeDestination(Job &, OutputMode, const QByteArray &anchor = {}, QSet<QString> *batchClaimed = nullptr) const;
    QString attemptKey(const Job &j) const { return j.id + u':' + j.attempt; }

    void drive();
    void later();
    void begin(Job);
    void startPull(Job);
    void pulled(Job, PullResult);
    void encodeVideo(Job);
    void encodeImage(Job);
    void saveComputer(Job);
    void savePhone(Job);
    void publishPhoneCopy(Job);
    void openLockedPair(Job, QString failMsg,
                        std::function<void(Job, std::shared_ptr<VerifiedFile>, std::shared_ptr<VerifiedFile>)>,
                        bool needOriginal = true);
    void commitMtp(Job, bool recovery, std::shared_ptr<VerifiedFile> orig, std::shared_ptr<VerifiedFile> cand);
    void requestStop(Stop);
    bool interrupted(Job);
    void complete(Job, State, QString = {});
    void abortWriteFailure(const QString &id);
    bool canRemoveBackup(const Job &) const;
    bool canBulkCleanTempCache(const Job &) const;
    bool cleanup(const Job &, bool forceRemoveBackup = false);
    qsizetype sweepOrphanAttempts();
    void rememberWorkDirectory(const QString &dir);
    void end(const QString &id);
    void setProgress(Progress p);
    void reportPhase(const QString &id, const QString &phase);
    void reportBytes(const QString &id, const QString &phase, quint64 done, quint64 total);
    CopyProgress meter(const Job &, const QString &phase, qint64 bytes);

    template<class F> void work(F run, std::function<void(std::invoke_result_t<F>)> done) {
        using T = std::invoke_result_t<F>;
        auto *watcher = new QFutureWatcher<T>(this);
        const QPointer<Queue> self(this);
        connect(watcher, &QFutureWatcher<T>::finished, this, [self, watcher, done = std::move(done)] {
            auto result = watcher->result();
            watcher->deleteLater();
            if (self && !self->closing) done(std::move(result));
        });
        watcher->setFuture(QtConcurrent::run(&workers, std::move(run)));
    }
};
}
