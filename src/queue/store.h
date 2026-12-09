#pragma once
#include "contracts/catalog.h"
#include "contracts/mtp.h"
#include "image/image.h"
#include "queue/files.h"
#include <QList>
#include <QLockFile>
#include <QStringList>
#include <memory>
struct sqlite3;

namespace phoneshrink::queue {
enum class OutputMode { Computer, PhoneCopy, PhoneReplace };
enum class GalleryRefresh { NotAttempted, Requested, RequestFailed };
QString modeText(OutputMode);

// 8-state queue lifecycle (sub-phases live in Progress::phase and Job::writePhase).
enum class State {
    Queued,      // draft=true -> 待开始; draft=false -> 等待执行
    Running,     // 拉取 / 编码 / 写回
    Paused,      // 暂停或设备断连
    NeedsReview, // 待确认写回或人工核对
    Completed,   // 已完成（电脑保存 / 手机副本 / 手机替换 / 还原原件）
    Skipped,     // 未变小或动图/格式跳过
    Failed,      // 失败（如有本地备份或缓存，可重试或清理）
    Cancelled    // 已取消
};

enum class MtpCheckpointKind { Replacing, RestoringCandidate, RestoringPartial, Installed, Restored };
struct MtpCheckpoint {
    MtpSnapshot observed;
    quint64 verifiedPrefix = 0;
    MtpCheckpointKind kind = MtpCheckpointKind::Replacing;
    quint64 previousCandidatePrefix = 0;
    quint64 pendingThrough = 0;
    bool truncatePending = false;
    bool armed() const { return pendingThrough || truncatePending; }
    bool operator==(const MtpCheckpoint &) const = default;
};

struct PhoneTarget {
    QString name;       // New leaf name in source directory; never a local path.
    QByteArray anchor;  // ADB parent stat (dev:inode); empty for MTP.
    QJsonObject receipt;
    bool retireSource = false; // Cross-format replace: remove source after verified publish.
};

struct Job {
    QString id, attempt, target, detail;
    QString workDirectory, sourceFolder;
    QString backupJob, backupAttempt;
    DeviceRef device;
    FileObservation source;
    std::optional<MtpOrigin> mtp;
    MediaKind kind = MediaKind::Video;
    OutputMode mode = OutputMode::Computer;
    State state = State::Queued;
    bool draft = false;
    bool keep = false;
    bool previewBeforeWrite = false;
    bool approvedReview = false;
    int writePhase = 0; // 0 = not started, 1 = phone write intent persisted, 2 = phone write verified
    bool mtpRollback = false;
    int runs = 0;
    qint64 created = 0;
    media::Settings settings;
    QJsonObject plan, report;
    Stamp asset, backup, original;
    std::optional<PhoneTarget> phoneTarget;
    std::optional<MtpCheckpoint> mtpCheckpoint;
    std::optional<MtpSnapshot> mtpResult;
    std::optional<FileObservation> adbResult;
    GalleryRefresh galleryRefresh = GalleryRefresh::NotAttempted;
    bool writeRecovery = false; // Transient runtime flag; never persisted.

    bool isPhone() const { return mode != OutputMode::Computer; }
    bool isImage() const { return kind == MediaKind::Image; }
    bool restore() const { return !backupJob.isEmpty(); }
    bool inFlight() const { return state == State::Running; }
    bool batchWork() const { return !draft && (state == State::Queued || state == State::Paused || state == State::Running); }
    bool final() const { return state == State::Completed || state == State::Skipped || state == State::Cancelled; }
    bool hasLocalBackup() const { return !restore() && backup.valid(); }
    bool needsPhone() const { return !restore() && (isPhone() || (!asset.valid() && !original.valid())); }
    ConnectionMode connectionMode() const { return mtp ? ConnectionMode::Mtp : ConnectionMode::Adb; }
    quint64 inputBytes() const { return mtp ? mtp->file.bytes : source.bytes; }
    QByteArray inputName() const { return mtp ? mtp->file.originalName.toUtf8() : source.path; }
    bool hasVideoTrackReview() const { return !isImage() && plan.contains(QStringLiteral("confirmedTrackDetails")); }
    bool hasPhoneReceipt() const {
        return isPhone() && (writePhase == 2 || (phoneTarget && !phoneTarget->receipt.isEmpty()) ||
                             mtpCheckpoint.has_value() || mtpResult.has_value() || adbResult.has_value());
    }
    bool canSaveInstead() const;
    QJsonObject json() const;
    static std::optional<Job> read(const QByteArray &);
};

inline constexpr quint64 imageInputMax = 256 * 1024 * 1024;
bool validMtpCheckpoint(const Job &, const MtpCheckpoint &);
bool validMtpResult(const Job &, const MtpSnapshot &, bool restored = false);
QString stateText(const Job &);
QString workPath(const QString &root, const Job &);
QString attemptPath(const QString &root, const Job &);
QString inputPath(const QString &root, const Job &);
QString assetPath(const QString &root, const Job &);

image::Format imageFormat(const QByteArray &originalPath);
image::Format imagePathFormat(const QByteArray &path);
image::Format imageSourceFormat(const Job &);
image::Format imageOutputFormat(const Job &);
bool extendedPhotoPlan(const Job &);
bool advancedPhotoPlan(const Job &);
QString imageExtension(const Job &);
bool imageTargetMatchesOutput(const Job &, const QString &path);
bool needsNewPhoneName(const Job &);
bool verifiedImageReport(const Job &);
bool imageCommitRecord(const Job &);
QString phoneExtension(const Job &);
bool validPhoneTarget(const Job &);
bool validWriteAnchor(const QByteArray &);
QJsonObject phoneObjectReceipt(const MtpSnapshot &);
std::optional<MtpSnapshot> fromPhoneObjectReceipt(const QJsonObject &);

class Store {
public:
    explicit Store(QString folder);
    ~Store();
    bool open() const { return db && healthy; }
    bool write(const QList<Job> &);
    bool remove(const QString &id);
    bool removeMany(const QStringList &ids);
    QList<Job> load();
    QString error, root;
    QStringList corruptIds; // Malformed rows skipped during load (single-row isolation).
private:
    std::unique_ptr<QLockFile> lock;
    sqlite3 *db = nullptr;
    bool healthy = false;
    bool exec(const char *, bool fatalOnError = false);
    void fail(bool fatal = false);
};
}
