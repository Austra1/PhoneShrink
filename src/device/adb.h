#pragma once
#include <QElapsedTimer>
#include <QFuture>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QTcpSocket>
#include <QTimer>
#include <atomic>
#include <functional>
#include <memory>
#include "contracts/catalog.h"

namespace phoneshrink {
template<class> struct TestAccess;
struct RunPaths {
    QString base, work, adb, adbHome, ffmpeg, ffprobe, ffplay;
    static RunPaths locate();
    QProcessEnvironment environment() const;
    bool ready() const;
    QString thumbnailCache() const;
};
struct ToolResult {
    int code = -1;
    bool normal = false, cancelled = false, timedOut = false;
    QByteArray out, err;
    bool ok() const { return normal && code == 0 && !cancelled && !timedOut; }
};
class Command : public QObject {
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    using Done = std::function<void(ToolResult)>;
    using Chunk = std::function<void(QByteArray)>;
    using Progress = std::function<void(quint64)>;
    Command(QObject *owner, const RunPaths &, QProcessEnvironment, QString program, QStringList args,
            int idleMs, Done, Chunk = {}, QString pullTarget = {}, QString cleanupTemp = {}, Progress onProgress = {});
    ~Command() override;
    void cancel();
    void cancelAndWait(int ms = 2000);
    qint64 pid() const { return process.processId(); }
private:
    friend class AdbService;
    void startProcess();
    void resetIdle();
    void read();
    bool samplePull();
    void onProcessFinished(int, bool);
    void finish(int, bool);
    QProcess process;
    QTimer timer, pullPoll;
    QString program;
    QStringList args;
    int idleTimeoutMs = 0;
    QString pullTarget, cleanupTemp, stageSrc, stageDst, moveDest;
    qint64 pullHighWater = 0;
    Done done;
    Chunk chunk;
    Progress progress;
    std::function<void()> onStop;
    std::shared_ptr<std::atomic_bool> ioCancel;
    QFuture<quint32> ioFuture;
    ToolResult result;
    QByteArray errTail;
    bool errTruncated = false, finished = false, outputOverflow = false;
    bool pullProgressEmitted = false, ioRunning = false, moving = false;
};
class AdbService final : public QObject {
    Q_OBJECT
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    explicit AdbService(RunPaths paths, QObject *parent = nullptr);
    ~AdbService() override;
    void start(bool usb = true);
    void stop();
    void refresh();
    bool current(const DeviceRef &) const;
    Command *run(const DeviceRef &dev, QStringList args, int idleMs, Command::Done, Command::Chunk = {});
    Command *pull(const DeviceRef &, const QString &remote, const QString &privateTarget, bool preserveAttributes,
                  Command::Done, int idleMs = 300000, Command::Progress onProgress = {});
    Command *push(const DeviceRef &, const QString &local, const QString &remote,
                  Command::Done, int idleMs = 300000, Command::Progress onProgress = {});
    Command *shell(const DeviceRef &dev, const QByteArray &script, int idleMs, Command::Done done, Command::Chunk chunk = {});
    Command *execOut(const DeviceRef &dev, const QByteArray &script, int idleMs, Command::Done done, Command::Chunk chunk = {});
    QVector<DeviceRef> devices;
    QString status;
    bool active() const { return server.state() != QProcess::NotRunning; }
    bool isListening() const { return listening; }
signals:
    void changed();
private:
    static bool isBlockedReparseTag(quint32 tag);
    void poll();
    void probePort(const QString &activeSession, bool ipv6);
    Command *client(QStringList args, int idleMs, Command::Done, Command::Chunk = {},
                    QString pullTarget = {}, QString cleanupTemp = {}, Command::Progress onProgress = {});
    Command *forDevice(const DeviceRef &, QStringList args, int idleMs, Command::Done, Command::Chunk,
                       QString pullTarget = {}, QString cleanupTemp = {}, bool cancelOnDisconnect = false,
                       Command::Progress onProgress = {});
    void halt(const QString &message);
    void cancelClients(bool silent);
    void closeOwner();
    RunPaths paths;
    QProcess server;
    QTimer clock;
    QElapsedTimer launchTimer;
    QPointer<Command> query;
    QPointer<QTcpSocket> probe;
    QString session;
    QByteArray serverErrTail;
    quint16 port = 0;
    bool usb = false, portReady = false, listening = false, stopping = false;
    int pollFailures = 0, probeAttempts = 0;
    void *ownerJob = nullptr;
};
}
