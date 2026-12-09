#pragma once
#include "device/protocol.h"
#include "queue/store.h"
#include <QObject>
#include <QPointer>
#include <utility>

namespace phoneshrink { class AdbService; class Command; struct ToolResult; }
namespace phoneshrink::queue {
class NonRootReplace;

bool isPublicStorageRoot(const QByteArray &root);
bool publicStorageSource(const FileObservation &file);
bool phoneDevice(const DeviceRef &);
bool phoneCandidate(const DeviceRef &, const FileObservation &);
bool phoneImageCandidate(const DeviceRef &, const FileObservation &);
QByteArray directoryProbe(const FileObservation &source, const QByteArray &expectedAnchor = {},
                          const QByteArray &recoveryOriginalHash = {});

struct PullResult {
    QString error;
    bool disconnected = false;
    GalleryRefresh galleryRefresh = GalleryRefresh::NotAttempted;
    bool sourceConflict = false;
    std::optional<FileObservation> adbResult{};
    QString notice{};
    bool noRemoteMutation = false;
};

class MtpSource {
public:
    using Done = std::function<void(PullResult)>;
    using Progress = std::function<void(quint64, quint64)>;
    virtual ~MtpSource() = default;
    virtual bool current(const MtpDeviceRef &) const = 0;
    virtual std::optional<MtpDeviceRef> reconnect(const MtpDeviceKey &) const = 0;
    virtual void pull(MtpOrigin, const QString &local, Done) = 0;
    virtual void pullTracked(MtpOrigin item, const QString &local, Done done, Progress) {
        pull(std::move(item), local, std::move(done));
    }
    virtual void stop() = 0;
};

struct MtpWriteRequest {
    QString jobId, attempt, originalPath, candidatePath;
    MtpOrigin origin;
    Stamp original, candidate;
    std::optional<MtpCheckpoint> checkpoint;
    bool recovery = false;
    bool rollback = false;
    std::shared_ptr<VerifiedFile> lockedOriginal, lockedCandidate;
};
enum class MtpWriteStatus { Verified, RolledBack, Paused, Attention, Unavailable };
struct MtpWriteResult {
    MtpWriteStatus status = MtpWriteStatus::Attention;
    QString detail;
    std::optional<MtpSnapshot> observed;
    bool noRemoteMutation = false;
};

class MtpWriter {
public:
    using Record = std::function<bool(const MtpCheckpoint &)>;
    using Done = std::function<void(MtpWriteResult)>;
    using Phase = std::function<void(const QString &)>;
    using Progress = std::function<void(quint64 done, quint64 total)>;
    using PublishIntent = std::function<bool()>;
    using PublishRecord = std::function<bool(const QJsonObject &)>;
    using PublishDone = std::function<void(PullResult)>;
    virtual ~MtpWriter() = default;
    virtual bool accepts(const MtpDeviceRef &, const MtpSnapshot &, MediaKind) const = 0;
    virtual void stop() {}
    virtual void run(MtpWriteRequest, Record, Done, Phase) = 0;
    virtual void runTracked(MtpWriteRequest req, Record rec, Done done, Phase phase,
                            Progress, PublishIntent intent) {
        if (intent && !req.recovery && !intent()) {
            done({MtpWriteStatus::Attention, QStringLiteral("无法保存写回意图，已停止改变手机内容"), {}, true});
            return;
        }
        run(std::move(req), std::move(rec), std::move(done), std::move(phase));
    }
    void run(MtpWriteRequest req, Record rec, Done done, Phase phase,
             Progress onProgress, PublishIntent intent = {}) {
        runTracked(std::move(req), std::move(rec), std::move(done), std::move(phase),
                   std::move(onProgress), std::move(intent));
    }
    virtual QString copyIssue(const MtpOrigin &, const QString &) const { return QStringLiteral("当前文件传输没有新建副本权限"); }
    virtual void publish(const Job &, std::shared_ptr<VerifiedFile>, std::shared_ptr<VerifiedFile>,
                         PublishRecord, PublishDone done, Phase, PublishIntent = {}) {
        done({QStringLiteral("此文件传输连接不支持排他新建")});
    }
    virtual void publishTracked(const Job &j, std::shared_ptr<VerifiedFile> orig, std::shared_ptr<VerifiedFile> cand,
                                PublishRecord rec, PublishDone done, Phase phase,
                                PublishIntent intent, Progress) {
        publish(j, std::move(orig), std::move(cand), std::move(rec), std::move(done), std::move(phase), std::move(intent));
    }
    void publish(const Job &j, std::shared_ptr<VerifiedFile> orig, std::shared_ptr<VerifiedFile> cand,
                 PublishRecord rec, PublishDone done, Phase phase,
                 PublishIntent intent, Progress onProgress) {
        publishTracked(j, std::move(orig), std::move(cand), std::move(rec), std::move(done),
                       std::move(phase), std::move(intent), std::move(onProgress));
    }
};

class Source {
public:
    using Done = std::function<void(PullResult)>;
    using Phase = std::function<void(const QString &)>;
    using Progress = std::function<void(quint64 done, quint64 total)>;
    using AnchorDone = std::function<void(QString, QByteArray)>;
    virtual ~Source() = default;
    virtual bool current(const DeviceRef &) const = 0;
    virtual void pull(const Job &, const QString &local, Done) = 0;
    virtual void pullTracked(const Job &j, const QString &local, Done d, Progress) { pull(j, local, std::move(d)); }
    virtual void stop() = 0;
    virtual bool supportsReplace() const { return false; }
    virtual bool stagingCancelable() const { return false; }
    virtual bool cancelStaging() { return false; }
    virtual bool imageWriteAccepted(const DeviceRef &, const FileObservation &, image::Format) const { return false; }
    virtual void freezeDirectory(const DeviceRef &, const FileObservation &, AnchorDone cb) {
        cb(QStringLiteral("无法登记 USB 调试目录身份"), {});
    }
    virtual QString placementIssue(const DeviceRef &, const FileObservation &, const QString &, bool) const {
        return QStringLiteral("当前 USB 调试连接没有原目录写入权限");
    }
    virtual void publish(const Job &, const QString &, MtpWriter::PublishRecord, Done cb, Phase,
                         MtpWriter::PublishIntent = {}) {
        cb({QStringLiteral("此来源不支持手机原目录写入")});
    }
    virtual void publishTracked(const Job &j, const QString &path, MtpWriter::PublishRecord mark, Done cb, Phase phase,
                                MtpWriter::PublishIntent intent, Progress) {
        publish(j, path, std::move(mark), std::move(cb), std::move(phase), std::move(intent));
    }
    void publish(const Job &j, const QString &path, MtpWriter::PublishRecord mark, Done cb, Phase phase,
                 MtpWriter::PublishIntent intent, Progress onProgress) {
        publishTracked(j, path, std::move(mark), std::move(cb), std::move(phase), std::move(intent), std::move(onProgress));
    }
    virtual bool bindForRead(DeviceRef &d) const { return current(d); }
    virtual bool bindForReplace(DeviceRef &) const { return false; }
    virtual void replace(const Job &, const QString &, Done cb, Phase = {}) {
        cb({QStringLiteral("此来源不支持手机替换")});
    }
    virtual void replaceTracked(const Job &j, const QString &path, Done cb, Phase phase, Progress) {
        replace(j, path, std::move(cb), std::move(phase));
    }
    void replace(const Job &j, const QString &path, Done cb, Phase phase, Progress onProgress) {
        replaceTracked(j, path, std::move(cb), std::move(phase), std::move(onProgress));
    }
};

class PhoneSource final : public QObject, public Source {
public:
    enum class Access { ReadOnly, ReadWrite };
    explicit PhoneSource(AdbService &service, Access access = Access::ReadWrite);
    ~PhoneSource() override;
    bool current(const DeviceRef &) const override;
    void pull(const Job &, const QString &, Done) override;
    void pullTracked(const Job &, const QString &, Done, Progress) override;
    void stop() override;
    bool supportsReplace() const override { return access == Access::ReadWrite; }
    bool stagingCancelable() const override;
    bool cancelStaging() override;
    bool imageWriteAccepted(const DeviceRef &, const FileObservation &, image::Format) const override;
    bool bindForRead(DeviceRef &) const override;
    bool bindForReplace(DeviceRef &) const override;
    void freezeDirectory(const DeviceRef &, const FileObservation &, AnchorDone) override;
    QString placementIssue(const DeviceRef &, const FileObservation &, const QString &, bool) const override;
    using Source::publish;
    void publish(const Job &, const QString &, MtpWriter::PublishRecord, Done, Phase,
                 MtpWriter::PublishIntent = {}) override;
    void publishTracked(const Job &, const QString &, MtpWriter::PublishRecord, Done, Phase,
                        MtpWriter::PublishIntent, Progress) override;
    using Source::replace;
    void replace(const Job &, const QString &, Done, Phase = {}) override;
    void replaceTracked(const Job &, const QString &, Done, Phase, Progress) override;
private:
    bool bindDevice(DeviceRef &d, bool requireModel) const;
    void check(bool after);
    void finish(PullResult);
    AdbService &adb;
    const Access access;
    QPointer<Command> command;
    QPointer<Command> freezeCommand;
    quint64 freezeSequence = 0;
    AnchorDone freezeDone;
    Done done;
    Progress progress;
    Job item;
    QString local;
    bool stopping = false;
    std::unique_ptr<NonRootReplace> writer;
};
}
