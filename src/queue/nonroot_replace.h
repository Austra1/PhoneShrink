#pragma once
#include "device/adb.h"
#include "queue/source.h"
#include <QFuture>
#include <QTemporaryFile>

namespace phoneshrink { template<class> struct TestAccess; }
namespace phoneshrink::queue {
bool matchesInterruptedCopy(const QString &original, const QString &output, const QString &readback,
                            qint64 full, qint64 shortened, const QByteArray &hash, MediaKind,
                            const media::Cancel *cancel = nullptr);

// Unified non-root ADB writeback engine: same-format in-place replace, phone copy, and cross-format replace.
class NonRootReplace final : public QObject {
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    explicit NonRootReplace(AdbService &, QString helperOverride = {});
    ~NonRootReplace() override;
    void run(const Job &, const QString &outputPath, Source::Done, Source::Phase = {}, Source::Progress = {});
    void publishCopy(const Job &, const QString &outputPath, MtpWriter::PublishRecord, Source::Done,
                     Source::Phase = {}, MtpWriter::PublishIntent = {}, Source::Progress = {});
    bool stagingCancelable() const { return initialStaging && bool(done); }
    bool cancelStaging();
private:
    struct HelperBinary { QString path; QByteArray digest; };
    using Next = std::function<void(ToolResult)>;
    int shellTimeoutMs() const;
    bool unmutatedBeforeCommit() const;
    void shell(const QByteArray &, Next);
    void push(const QString &, const char *, Next, bool trackProgress = false);
    bool loadHelper(QString &error);
    void selectArch(const QByteArray &arch);
    QString activeHelperPath() const;
    QByteArray context() const;
    QByteArray call(const char *, const QByteArray & = {}, bool originalSnapshot = false) const;
    QByteArray imageIdentity(bool checkSize) const;
    void stageAndVerify(const QString &uploadPhase, const QString &verifyErr, bool isCopy, std::function<void()> onReady);
    void cleanScratch(GalleryRefresh refresh, QString failNotice, bool removeIntent = false,
                      std::optional<FileObservation> observed = {});
    void prepare();
    void inspect();
    void recover(const QByteArray &);
    void write(const QByteArray & = {}, bool originalSnapshot = false);
    void visible();
    void copyPrepare();
    void copyExecute();
    void copyReadback();
    void copyRetire(bool helperRestaged = false);
    void copyBroadcast(bool retiredSource);
    void discardUncommittedScratch(QString error, bool sourceConflict, bool noRemoteMutation, bool isCopy);
    void finish(QString = {}, GalleryRefresh = GalleryRefresh::NotAttempted, bool sourceConflict = false,
                bool disconnected = false, std::optional<FileObservation> observed = {},
                bool noRemoteMutation = false, QString notice = {});

    AdbService &adb;
    QPointer<Command> command;
    Source::Done done;
    Source::Phase phase;
    Source::Progress progress;
    MtpWriter::PublishRecord copyPersist;
    MtpWriter::PublishIntent copyIntent;
    bool copyStartedFromZero = false, hadIntentOnPhone = false, initialStaging = false, stagingCancelled = false, cleaningScratch = false, committed = false;
    void showPhase(const QString &s) { if (phase) phase(s); }
    Job job;
    QString helperOverride, helper, output, original;
    HelperBinary helperArm64, helperArmv7, helperX86_64;
    QByteArray directory, helperDigest, copyStageId, activeArch;
    std::optional<FileObservation> copyObserved;
    std::shared_ptr<QTemporaryFile> recovery;
    std::shared_ptr<media::Cancel> recoveryCancel;
    QFuture<bool> recoveryCheck;
};
}
