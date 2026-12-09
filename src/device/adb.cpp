#include <windows.h>
#include "device/adb.h"
#include "device/protocol.h"
#include "runtime/layout.h"
#include "runtime/local_path.h"
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHostAddress>
#include <QPointer>
#include <QTcpServer>
#include <QUuid>
#include <QtConcurrent>
#include <limits>
#include <vector>

namespace phoneshrink {
namespace {
constexpr qsizetype kServerErrCap = 4096;
constexpr qint64 kColdStartLimitMs = 20000;
constexpr int kPollTimeoutMs = 9000;
constexpr int kMaxPollFailures = 3;

void appendServerErr(QByteArray &buf, const QByteArray &chunk) {
    if (chunk.isEmpty()) return;
    buf += chunk;
    if (buf.size() > kServerErrCap) buf = buf.right(kServerErrCap);
}
QString serverErrorSummary(const QByteArray &buf) {
    QString first;
    for (const auto &rawLine : buf.split('\n')) {
        const auto t = rawLine.trimmed();
        if (t.isEmpty()) continue;
        const auto lower = t.toLower();
        if (lower.contains("fatal") || lower.contains("error") || lower.contains("unsupported") || lower.contains("failed"))
            return QString::fromUtf8(t.left(160));
        if (first.isEmpty()) first = QString::fromUtf8(t.left(160));
    }
    return first;
}
DWORD CALLBACK copyMoveProgress(LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER,
                                DWORD, DWORD, HANDLE, HANDLE, LPVOID data) {
    auto *cancel = static_cast<std::atomic_bool *>(data);
    return (cancel && cancel->load(std::memory_order_relaxed)) ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}
bool queryReparseTag(const QString &apiPath, DWORD &attrsOut, DWORD &tagOut) {
    attrsOut = 0; tagOut = 0;
    const HANDLE raw = CreateFileW(reinterpret_cast<LPCWSTR>(apiPath.utf16()), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (raw != INVALID_HANDLE_VALUE) {
        FILE_ATTRIBUTE_TAG_INFO tagInfo{};
        const bool gotTag = GetFileInformationByHandleEx(raw, FileAttributeTagInfo, &tagInfo, sizeof(tagInfo)) != 0;
        CloseHandle(raw);
        if (gotTag) {
            attrsOut = tagInfo.FileAttributes;
            tagOut = tagInfo.ReparseTag;
            return true;
        }
    }
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(reinterpret_cast<LPCWSTR>(apiPath.utf16()), GetFileExInfoStandard, &data)) return false;
    attrsOut = data.dwFileAttributes;
    if (attrsOut & FILE_ATTRIBUTE_REPARSE_POINT) {
        WIN32_FIND_DATAW fd{};
        const HANDLE find = FindFirstFileW(reinterpret_cast<LPCWSTR>(apiPath.utf16()), &fd);
        if (find == INVALID_HANDLE_VALUE) return false;
        tagOut = fd.dwReserved0;
        FindClose(find);
    }
    return true;
}
} // namespace

bool AdbService::isBlockedReparseTag(quint32 tag) {
    return tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT;
}

RunPaths RunPaths::locate() {
    const auto root = runtime::installRoot();
    if (root.isEmpty()) return {};
    const QDir d(root);
    if (runtime::isPortable()) {
        const auto data = d.filePath("data");
        return {root, data, d.filePath("tools/adb.exe"),
                data + "/runtime/adb/usb-identity", d.filePath("tools/ffmpeg.exe"),
                d.filePath("tools/ffprobe.exe"), d.filePath("tools/ffplay.exe")};
    }
    const auto officialAdb = d.filePath(".tools/bin/adb-official/adb.exe");
    const auto adbExe = QFileInfo::exists(officialAdb) ? officialAdb : d.filePath(".tools/bin/adb/adb.exe");
    const auto sharedBin = d.filePath(".tools/ffmpeg-shared/bin");
    const bool useShared = QFileInfo::exists(sharedBin + "/ffmpeg.exe");
    return {root, d.filePath(".work"), adbExe, d.filePath(".work/runtime/adb/usb-identity"),
            useShared ? sharedBin + "/ffmpeg.exe" : d.filePath(".tools/bin/media/ffmpeg.exe"),
            useShared ? sharedBin + "/ffprobe.exe" : d.filePath(".tools/bin/media/ffprobe.exe"),
            useShared ? sharedBin + "/ffplay.exe" : d.filePath(".tools/bin/preview/ffplay.exe")};
}
bool RunPaths::ready() const {
    return !base.isEmpty() && runtime::plainDirectory(work + "/runtime") &&
           runtime::plainDirectory(work + "/tmp") && runtime::plainDirectory(work + "/home");
}
QString RunPaths::thumbnailCache() const {
    if (!runtime::plainDirectory(work + "/runtime")) return {};
    QDir rt(work + "/runtime");
    const auto p = rt.filePath("thumbs-v1");
    if (!rt.exists("thumbs-v1")) rt.mkdir("thumbs-v1");
    return runtime::plainDirectory(p) ? p : QString{};
}
QProcessEnvironment RunPaths::environment() const {
    auto env = QProcessEnvironment::systemEnvironment();
    for (const auto &k : env.keys()) {
        const auto u = k.toUpper();
        if (u.startsWith("ADB_") || u.startsWith("ANDROID_") || u.startsWith("MDNS_") ||
            u.startsWith("PHONESHRINK_") || u.startsWith("SDL_") || u.startsWith("CUDA_") || u == "FFREPORT") env.remove(k);
    }
    QStringList prefix;
    for (const auto &tool : {ffmpeg, ffprobe, ffplay, adb}) {
        if (tool.isEmpty()) continue;
        const auto dir = QDir::toNativeSeparators(QFileInfo(tool).absolutePath());
        if (!dir.isEmpty() && !prefix.contains(dir, Qt::CaseInsensitive)) prefix << dir;
    }
    if (!base.isEmpty()) {
        const auto rootDir = QDir::toNativeSeparators(QDir::cleanPath(base));
        if (!prefix.contains(rootDir, Qt::CaseInsensitive)) prefix << rootDir;
    }
    if (const auto cur = env.value("PATH"); !prefix.isEmpty()) env.insert("PATH", cur.isEmpty() ? prefix.join(';') : (prefix.join(';') + ';' + cur));
    const auto homeDir = QDir::toNativeSeparators(QDir::cleanPath(work + "/home"));
    const auto tmpDir = QDir::toNativeSeparators(QDir::cleanPath(work + "/tmp"));
    env.insert("HOME", homeDir);
    env.insert("TEMP", tmpDir);
    env.insert("TMP", tmpDir);
    env.insert("CUDA_CACHE_PATH", tmpDir);
    return env;
}

Command::Command(QObject *owner, const RunPaths &paths, QProcessEnvironment env, QString prog,
                 QStringList arguments, int idleMs, Done onDone, Chunk onChunk,
                 QString target, QString tempFile, Progress onProgress)
    : QObject(owner), program(std::move(prog)), args(std::move(arguments)), idleTimeoutMs(idleMs),
      pullTarget(std::move(target)), cleanupTemp(std::move(tempFile)),
      done(std::move(onDone)), chunk(std::move(onChunk)), progress(std::move(onProgress)) {
    process.setProcessEnvironment(env);
    process.setWorkingDirectory(paths.work + "/runtime");
    process.setStandardInputFile(QProcess::nullDevice());
    process.setCreateProcessArgumentsModifier([](auto *a) { a->flags |= CREATE_NO_WINDOW; });
    connect(&process, &QProcess::readyReadStandardOutput, this, &Command::read);
    connect(&process, &QProcess::readyReadStandardError, this, &Command::read);
    connect(&process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus s) { onProcessFinished(code, s == QProcess::NormalExit); });
    connect(&process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) { result.err = process.errorString().toUtf8(); finish(-1, false); }
    });
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, this, [this] {
        if (samplePull()) { if (!finished && !result.cancelled) timer.start(); return; }
        result.timedOut = true; pullPoll.stop(); process.kill();
    });
    connect(&pullPoll, &QTimer::timeout, this, [this] {
        if (samplePull() && !finished && !result.cancelled && timer.isActive()) timer.start();
    });
    QTimer::singleShot(0, this, [this] {
        if (finished || result.cancelled) return;
        if (!stageSrc.isEmpty()) {
            ioRunning = true;
            ioCancel = std::make_shared<std::atomic_bool>(false);
            auto *watcher = new QFutureWatcher<quint32>(this);
            connect(watcher, &QFutureWatcher<quint32>::finished, this, [this, watcher] {
                ioRunning = false;
                const quint32 err = watcher->result();
                watcher->deleteLater();
                if (finished) return;
                if (result.cancelled) { finish(-1, false); return; }
                if (err != ERROR_SUCCESS) {
                    result.err = "local long-path push copy failed (Win32 " + QByteArray::number(qulonglong(err)) + ")";
                    finish(-1, false);
                    return;
                }
                startProcess();
            });
            ioFuture = QtConcurrent::run([src = stageSrc, dst = stageDst, cancel = ioCancel]() -> quint32 {
                if (cancel && cancel->load(std::memory_order_relaxed)) return ERROR_REQUEST_ABORTED;
                if (CopyFileExW(reinterpret_cast<LPCWSTR>(src.utf16()), reinterpret_cast<LPCWSTR>(dst.utf16()),
                                copyMoveProgress, cancel.get(), nullptr, COPY_FILE_FAIL_IF_EXISTS))
                    return ERROR_SUCCESS;
                const DWORD err = GetLastError();
                DeleteFileW(reinterpret_cast<LPCWSTR>(dst.utf16()));
                return err ? quint32(err) : quint32(ERROR_GEN_FAILURE);
            });
            watcher->setFuture(ioFuture);
            return;
        }
        startProcess();
    });
}
void Command::startProcess() {
    if (finished || result.cancelled) return;
    if (idleTimeoutMs > 0) timer.start(idleTimeoutMs);
    if (!pullTarget.isEmpty() && !chunk && (idleTimeoutMs > 0 || progress)) {
        samplePull();
        pullPoll.start(idleTimeoutMs > 0 ? qBound(1, idleTimeoutMs / 4, 250) : 250);
    }
    process.start(program, args);
}
void Command::resetIdle() {
    if (!finished && !result.cancelled && timer.isActive()) timer.start();
}
bool Command::samplePull() {
    if (pullTarget.isEmpty() || chunk) return false;
    const auto path = runtime::fileApiPath(pullTarget);
    const auto file = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{}; const bool ok = GetFileSizeEx(file, &size); CloseHandle(file);
    if (!ok || size.QuadPart <= pullHighWater) return false;
    pullHighWater = size.QuadPart;
    if (progress && !result.cancelled && !result.timedOut) {
        pullProgressEmitted = true;
        progress(quint64(pullHighWater));
    }
    return true;
}
Command::~Command() {
    finished = true;
    if (auto stopFn = std::exchange(onStop, {})) stopFn();
    if (ioCancel) ioCancel->store(true, std::memory_order_relaxed);
    disconnect(&process, nullptr, this, nullptr);
    if (process.state() != QProcess::NotRunning) { process.kill(); process.waitForFinished(1000); }
    if (ioFuture.isRunning()) ioFuture.waitForFinished();
    if (!cleanupTemp.isEmpty()) {
        const auto api = runtime::fileApiPath(cleanupTemp);
        DeleteFileW(reinterpret_cast<LPCWSTR>(api.utf16()));
        cleanupTemp.clear();
    }
}
void Command::read() {
    const auto out = process.readAllStandardOutput(), err = process.readAllStandardError();
    if (outputOverflow) return;
    if (pullTarget.isEmpty() && timer.isActive() && (!out.isEmpty() || !err.isEmpty())) timer.start();
    if (!err.isEmpty()) {
        constexpr qsizetype Head = 12 * 1024, Tail = 4 * 1024;
        const auto take = qMin(qMax<qsizetype>(0, Head - result.err.size()), err.size());
        if (take > 0) result.err += err.left(take);
        if (take < err.size()) { errTail += err.sliced(take); if (errTail.size() > Tail) { errTruncated = true; errTail = errTail.right(Tail); } }
    }
    if (!out.isEmpty()) {
        if (chunk && !result.cancelled && !result.timedOut) chunk(out);
        else if (!chunk) {
            if (out.size() > 8 * 1024 * 1024 - result.out.size()) { outputOverflow = true; result.out.clear(); result.err = "tool output limit exceeded"; process.kill(); }
            else result.out += out;
        }
    }
}
void Command::onProcessFinished(int code, bool normal) {
    if (finished || moving) return;
    timer.stop(); pullPoll.stop(); read();
    if (auto stopFn = std::exchange(onStop, {})) stopFn();
    const bool processOk = normal && code == 0 && !outputOverflow && !result.cancelled && !result.timedOut;
    if (processOk && !moveDest.isEmpty()) {
        if (!pullTarget.isEmpty() && !chunk && progress) {
            if (!samplePull() && !pullProgressEmitted) { pullProgressEmitted = true; progress(quint64(pullHighWater)); }
        }
        moving = true;
        ioRunning = true;
        ioCancel = std::make_shared<std::atomic_bool>(false);
        auto *watcher = new QFutureWatcher<quint32>(this);
        connect(watcher, &QFutureWatcher<quint32>::finished, this, [this, watcher, code] {
            ioRunning = false;
            moving = false;
            const quint32 err = watcher->result();
            watcher->deleteLater();
            if (finished) return;
            if (result.cancelled) { finish(-1, false); return; }
            if (err != ERROR_SUCCESS) {
                result.err = "local long-path pull move failed (Win32 " + QByteArray::number(qulonglong(err)) + ")";
                finish(code, false);
                return;
            }
            cleanupTemp.clear();
            finish(code, true);
        });
        ioFuture = QtConcurrent::run([src = runtime::fileApiPath(pullTarget), dst = moveDest, cancel = ioCancel]() -> quint32 {
            if (cancel && cancel->load(std::memory_order_relaxed)) return ERROR_REQUEST_ABORTED;
            if (MoveFileWithProgressW(reinterpret_cast<LPCWSTR>(src.utf16()), reinterpret_cast<LPCWSTR>(dst.utf16()),
                                      copyMoveProgress, cancel.get(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))
                return ERROR_SUCCESS;
            const DWORD err = GetLastError();
            return err ? quint32(err) : quint32(ERROR_GEN_FAILURE);
        });
        watcher->setFuture(ioFuture);
        return;
    }
    finish(code, normal);
}
void Command::finish(int code, bool normal) {
    if (finished) return;
    finished = true; timer.stop(); pullPoll.stop(); read();
    if (auto stopFn = std::exchange(onStop, {})) stopFn();
    if (!outputOverflow && !errTail.isEmpty()) {
        if (errTruncated && !result.err.isEmpty() && !result.err.endsWith('\n')) result.err += '\n';
        result.err += errTail; errTail.clear();
    }
    result.code = code; result.normal = normal && !outputOverflow;
    if (result.ok() && !pullTarget.isEmpty() && !chunk && progress && !pullProgressEmitted) {
        if (!samplePull()) { pullProgressEmitted = true; progress(quint64(pullHighWater)); }
    } else if (result.ok() && !pullTarget.isEmpty() && !chunk && progress && moveDest.isEmpty()) {
        samplePull();
    }
    if (!cleanupTemp.isEmpty()) {
        const auto api = runtime::fileApiPath(cleanupTemp);
        DeleteFileW(reinterpret_cast<LPCWSTR>(api.utf16()));
        cleanupTemp.clear();
    }
    auto cb = std::exchange(done, {});
    chunk = {};
    progress = {};
    deleteLater();
    if (cb) cb(std::move(result));
}
void Command::cancel() {
    if (finished) return;
    result.cancelled = true; timer.stop(); pullPoll.stop();
    if (auto stopFn = std::exchange(onStop, {})) stopFn();
    if (ioCancel) ioCancel->store(true, std::memory_order_relaxed);
    if (process.state() != QProcess::NotRunning) process.kill();
    else if (!ioRunning) finish(-1, false);
}
void Command::cancelAndWait(int ms) {
    cancel();
    if (process.state() != QProcess::NotRunning) process.waitForFinished(ms);
    if (ioFuture.isRunning()) ioFuture.waitForFinished();
}

AdbService::AdbService(RunPaths p, QObject *parent)
    : QObject(parent), status(QStringLiteral("USB 未连接 · 开启后使用内置 ADB")), paths(std::move(p)) {
    clock.setInterval(50);
    connect(&clock, &QTimer::timeout, this, &AdbService::poll);
    connect(&server, &QProcess::readyReadStandardError, this, [this] { appendServerErr(serverErrTail, server.readAllStandardError()); });
    connect(&server, &QProcess::readyReadStandardOutput, this, [this] { server.readAllStandardOutput(); });
    connect(&server, &QProcess::started, this, [this] {
        const qint64 pid = server.processId();
        HANDLE proc = pid ? OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, DWORD(pid)) : nullptr;
        const bool ok = proc && ownerJob && AssignProcessToJobObject(ownerJob, proc);
        bool alreadyExited = false;
        if (!ok) {
            const DWORD err = GetLastError();
            if (server.state() == QProcess::NotRunning ||
                (proc && WaitForSingleObject(proc, 0) == WAIT_OBJECT_0) ||
                (!proc && err == ERROR_INVALID_PARAMETER))
                alreadyExited = true;
        }
        if (proc) CloseHandle(proc);
        if (!ok && !alreadyExited) halt(QStringLiteral("无法约束内置 ADB 的生命周期，已停止连接。"));
    });
    connect(&server, &QProcess::finished, this, [this] {
        appendServerErr(serverErrTail, server.readAllStandardError());
        if (!stopping) {
            const auto detail = serverErrorSummary(serverErrTail);
            halt(detail.isEmpty() ? QStringLiteral("内置 ADB 已退出；请重新连接。")
                                  : QStringLiteral("内置 ADB 已退出（%1）；请重新连接。").arg(detail));
        }
        closeOwner(); stopping = false; emit changed();
    });
    connect(&server, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) halt(QStringLiteral("无法启动内置 ADB；请检查工具文件。"));
    });
}
AdbService::~AdbService() {
    clock.stop(); stopping = true; listening = false; portReady = false;
    if (probe) { probe->abort(); delete probe; probe = nullptr; }
    cancelClients(true);
    disconnect(&server, nullptr, this, nullptr);
    if (active()) { server.kill(); server.waitForFinished(1000); }
    closeOwner();
}
void AdbService::closeOwner() { if (ownerJob) CloseHandle(ownerJob); ownerJob = nullptr; }
void AdbService::cancelClients(bool silent) {
    query = nullptr;
    QList<QPointer<Command>> cmds;
    for (QObject *child : children())
        if (auto *cmd = dynamic_cast<Command *>(child)) cmds.append(cmd);
    for (const auto &cmd : cmds) {
        if (!cmd) continue;
        if (silent) { cmd->done = {}; cmd->chunk = {}; cmd->progress = {}; }
        cmd->cancelAndWait(500);
    }
}
void AdbService::start(bool useUsb) {
    if (stopping && server.state() != QProcess::NotRunning) {
        server.waitForFinished(1000);
        if (server.state() == QProcess::NotRunning) { closeOwner(); stopping = false; }
    }
    if (active()) return;
    usb = useUsb;
    if (!paths.ready() || !QFileInfo(paths.adb).isFile()) return halt(QStringLiteral("内置 ADB 或专用配置目录不可用。请检查程序目录的工具文件。"));
    port = 0;
    {
        std::vector<std::unique_ptr<QTcpServer>> held;
        for (int attempt = 0; attempt < 16; ++attempt) {
            auto res = std::make_unique<QTcpServer>();
            if (!res->listen(QHostAddress::LocalHost, 0)) break;
            const quint16 candidate = res->serverPort();
            if (candidate != 0 && candidate != 5037) { port = candidate; break; }
            held.push_back(std::move(res));
        }
    }
    if (!port) return halt(QStringLiteral("无法预留本机回环端口。"));
    closeOwner();
    ownerJob = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{}; limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!ownerJob || !SetInformationJobObject(ownerJob, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return halt(QStringLiteral("无法创建内置 ADB 的生命周期约束。"));
    session = QUuid::createUuid().toString(QUuid::WithoutBraces);
    listening = stopping = portReady = false; pollFailures = 0; probeAttempts = 0; serverErrTail.clear();
    launchTimer.start();
    auto env = paths.environment();
    env.insert("ANDROID_ADB_SERVER_PORT", QString::number(port));
    env.insert("ADB_USB", usb ? "1" : "0");
    env.insert("ADB_REJECT_KILL_SERVER", "1");
    env.insert("ANDROID_ADB_LOG_PATH", QDir::toNativeSeparators(QDir::cleanPath(paths.work + "/tmp/adb.log")));
    for (const auto name : {"ADB_EMU", "ADB_MDNS", "ADB_LIBUSB"}) env.insert(name, "0");
    server.setProcessEnvironment(env); server.setWorkingDirectory(paths.work + "/runtime");
    server.setStandardInputFile(QProcess::nullDevice());
    server.setCreateProcessArgumentsModifier([](auto *a) { a->flags |= CREATE_NO_WINDOW; });
    status = QStringLiteral("正在开启内置 ADB…"); clock.start(50);
    server.start(paths.adb, {"-L", QString("tcp:localhost:%1").arg(port), "server", "nodaemon"});
    if (!stopping && active()) emit changed();
}
void AdbService::halt(const QString &msg) {
    clock.stop(); stopping = true; listening = false; portReady = false; pollFailures = 0; probeAttempts = 0; devices.clear();
    if (probe) { probe->disconnect(this); probe->abort(); probe->deleteLater(); probe = nullptr; }
    cancelClients(false);
    if (active()) server.kill(); else { closeOwner(); stopping = false; }
    status = msg; emit changed();
}
void AdbService::stop() { halt(QStringLiteral("USB 已断开 · 不影响其他 ADB")); }
void AdbService::refresh() { if (active()) poll(); }
void AdbService::probePort(const QString &activeSession, bool ipv6) {
    auto *sock = new QTcpSocket(this);
    probe = sock;
    auto *timeout = new QTimer(sock);
    timeout->setSingleShot(true);
    const QPointer<QTcpSocket> sockPtr(sock);
    const QPointer<QTimer> timeoutPtr(timeout);
    auto finishProbe = [this, sockPtr, timeoutPtr] {
        if (timeoutPtr) timeoutPtr->stop();
        if (sockPtr) {
            sockPtr->disconnect(this);
            sockPtr->abort();
            sockPtr->deleteLater();
        }
        if (probe == sockPtr) probe = nullptr;
    };
    connect(timeout, &QTimer::timeout, this, [this, finishProbe, activeSession] {
        if (activeSession != session || stopping) return;
        finishProbe();
    });
    connect(sock, &QTcpSocket::connected, this, [this, finishProbe, activeSession] {
        finishProbe();
        if (activeSession != session || stopping || !active()) return;
        portReady = true;
        poll();
    });
    connect(sock, &QTcpSocket::errorOccurred, this, [finishProbe](QAbstractSocket::SocketError) {
        finishProbe();
    });
    timeout->start(120);
    sock->connectToHost(ipv6 ? QHostAddress::LocalHostIPv6 : QHostAddress::LocalHost, port);
}
void AdbService::poll() {
    if (stopping || !active() || query) return;
    if (!portReady) {
        if (launchTimer.elapsed() >= kColdStartLimitMs) {
            if (probe) { probe->disconnect(this); probe->abort(); probe->deleteLater(); probe = nullptr; }
            halt(QStringLiteral("内置 ADB 启动超时；请重新连接。"));
            return;
        }
        if (probe) return;
        const bool tryIpv6 = (++probeAttempts % 4) == 0;
        probePort(session, tryIpv6);
        return;
    }
    auto activeSession = session;
    query = client({"devices", "-l"}, kPollTimeoutMs, [this, activeSession](ToolResult r) {
        if (activeSession != session || stopping) return;
        query = nullptr;
        auto parsed = r.ok() ? parseDevices(r.out, session) : std::nullopt;
        if (!parsed) {
            if (!listening) {
                if (launchTimer.elapsed() < kColdStartLimitMs) return;
                return halt(QStringLiteral("读取设备列表失败；请重新连接。"));
            }
            if (++pollFailures < kMaxPollFailures) return;
            return halt(QStringLiteral("读取设备列表失败；请重新连接。"));
        }
        pollFailures = 0;
        listening = true;
        if (clock.interval() != 1600) clock.start(1600);
        devices = std::move(*parsed);
        status = devices.isEmpty() ? QStringLiteral("未发现设备 · 用数据线连接，并在手机开启 USB 调试")
                                   : QStringLiteral("内置 ADB · %1 台设备").arg(devices.size());
        emit changed();
    });
}
bool AdbService::current(const DeviceRef &d) const {
    if (!listening || d.sessionId != session || !d.transportId || d.state != Connection::Ready) return false;
    for (const auto &now : devices) if (now.serial == d.serial && now.transportId == d.transportId && now.state == Connection::Ready) return true;
    return false;
}
Command *AdbService::client(QStringList args, int idleMs, Command::Done done, Command::Chunk chunk,
                            QString pullTarget, QString cleanupTemp, Command::Progress onProgress) {
    args.prepend(QString("tcp:localhost:%1").arg(port)); args.prepend("-L");
    auto *c = new Command(this, paths, server.processEnvironment(), paths.adb, std::move(args), idleMs,
                          std::move(done), std::move(chunk), std::move(pullTarget), std::move(cleanupTemp), std::move(onProgress));
    connect(&c->process, &QProcess::started, this, [this, c] {
        if (!ownerJob || !c->pid()) return;
        if (HANDLE proc = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, DWORD(c->pid()))) {
            AssignProcessToJobObject(ownerJob, proc);
            CloseHandle(proc);
        }
    });
    return c;
}
Command *AdbService::run(const DeviceRef &d, QStringList args, int idleMs, Command::Done done, Command::Chunk chunk) {
    return forDevice(d, std::move(args), idleMs, std::move(done), std::move(chunk));
}
Command *AdbService::pull(const DeviceRef &dev, const QString &remote, const QString &privateTarget,
                          bool preserveAttributes, Command::Done done, int idleMs, Command::Progress onProgress) {
    const auto cleaned = runtime::canonicalLocalPath(privateTarget);
    const auto nativeTarget = QDir::toNativeSeparators(cleaned);
    QStringList args{"pull"}; if (preserveAttributes) args << "-a";
    if (nativeTarget.size() < MAX_PATH - 1) {
        args << "-Z" << remote << nativeTarget;
        return forDevice(dev, std::move(args), idleMs, std::move(done), {}, cleaned, {}, true, std::move(onProgress));
    }
    const QString tmpDir = paths.work + "/tmp"; QDir().mkpath(tmpDir);
    const QString shortTemp = QDir::toNativeSeparators(QDir::cleanPath(tmpDir + "/adb-pull-" + QUuid::createUuid().toString(QUuid::Id128)));
    args << "-Z" << remote << shortTemp;
    auto *c = forDevice(dev, std::move(args), idleMs, std::move(done), {}, shortTemp, shortTemp, true, std::move(onProgress));
    if (c) c->moveDest = runtime::fileApiPath(cleaned);
    return c;
}
Command *AdbService::push(const DeviceRef &dev, const QString &local, const QString &remote,
                          Command::Done done, int idleMs, Command::Progress onProgress) {
    const auto cleaned = runtime::canonicalLocalPath(local);
    const auto srcApi = runtime::fileApiPath(cleaned);
    DWORD attrs = 0, reparseTag = 0;
    bool regular = queryReparseTag(srcApi, attrs, reparseTag) &&
                   !(attrs & FILE_ATTRIBUTE_DIRECTORY) &&
                   !((attrs & FILE_ATTRIBUTE_REPARSE_POINT) && isBlockedReparseTag(reparseTag));
    quint64 bytes = 0;
    if (regular) {
        const HANDLE file = CreateFileW(reinterpret_cast<LPCWSTR>(srcApi.utf16()), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            regular = false;
        } else {
            BY_HANDLE_FILE_INFORMATION info{};
            LARGE_INTEGER sz{};
            regular = GetFileInformationByHandle(file, &info) != 0 &&
                      !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                      GetFileSizeEx(file, &sz) != 0 && sz.QuadPart >= 0;
            if (regular) bytes = quint64(sz.QuadPart);
            CloseHandle(file);
        }
    }
    if (!regular || bytes > quint64(std::numeric_limits<qint64>::max())) {
        QTimer::singleShot(0, this, [done = std::move(done)] { ToolResult r; r.err = "push input is not a local regular file"; done(std::move(r)); });
        return nullptr;
    }

    struct PushProbeState {
        QPointer<QTimer> poll;
        QPointer<Command> probe;
        quint64 highWater = 0;
        quint64 totalBytes = 0;
        bool stopped = false;
        Command::Progress onProgress;
    };
    auto probeState = std::make_shared<PushProbeState>();
    probeState->totalBytes = bytes;
    probeState->onProgress = std::move(onProgress);

    auto wrappedDone = [probeState, done = std::move(done)](ToolResult r) mutable {
        probeState->stopped = true;
        if (probeState->poll) probeState->poll->stop();
        if (auto p = probeState->probe) { probeState->probe = nullptr; p->cancel(); }
        if (r.ok() && probeState->onProgress && probeState->totalBytes > probeState->highWater) {
            probeState->highWater = probeState->totalBytes;
            probeState->onProgress(probeState->totalBytes);
        }
        probeState->onProgress = {};
        if (done) done(std::move(r));
    };

    const auto nativeLocal = QDir::toNativeSeparators(cleaned);
    Command *c = nullptr;
    if (nativeLocal.size() < MAX_PATH - 1) {
        c = forDevice(dev, {"push", "-Z", nativeLocal, remote}, idleMs, std::move(wrappedDone), {}, {}, {}, true);
    } else {
        const QString tmpDir = paths.work + "/tmp"; QDir().mkpath(tmpDir);
        const QString shortTemp = QDir::toNativeSeparators(QDir::cleanPath(tmpDir + "/adb-push-" + QUuid::createUuid().toString(QUuid::Id128)));
        c = forDevice(dev, {"push", "-Z", shortTemp, remote}, idleMs, std::move(wrappedDone), {}, {}, shortTemp, true);
        if (c) {
            c->stageSrc = srcApi;
            c->stageDst = runtime::fileApiPath(shortTemp);
        }
    }
    if (!c) return nullptr;

    c->onStop = [probeState] {
        probeState->stopped = true;
        if (probeState->poll) probeState->poll->stop();
        if (auto p = probeState->probe) { probeState->probe = nullptr; p->cancel(); }
    };

    const bool trackRemote = !remote.isEmpty() && !remote.endsWith('/') && bytes > 0;
    if (trackRemote) {
        const int intervalMs = (idleMs > 0 && idleMs < 3000) ? qBound(100, idleMs / 3, 750) : 750;
        const QByteArray statScript = "stat -c %s " + quotePath(remote.toUtf8()) + " 2>/dev/null || true";
        auto *pollTimer = new QTimer(c);
        pollTimer->setSingleShot(true);
        probeState->poll = pollTimer;
        const QPointer<AdbService> self(this);
        const QPointer<Command> cmd(c);
        connect(pollTimer, &QTimer::timeout, c, [self, cmd, dev, statScript, intervalMs, probeState] {
            if (!self || !cmd || cmd->finished || probeState->stopped || probeState->probe || !self->current(dev)) return;
            probeState->probe = self->shell(dev, statScript, 4000, [self, cmd, intervalMs, probeState](ToolResult r) {
                probeState->probe = nullptr;
                if (!self || !cmd || cmd->finished || probeState->stopped) return;
                if (r.ok()) {
                    bool ok = false;
                    const quint64 n = r.out.trimmed().toULongLong(&ok);
                    if (ok && n > probeState->highWater && n <= probeState->totalBytes) {
                        probeState->highWater = n;
                        cmd->resetIdle();
                        if (probeState->onProgress) probeState->onProgress(n);
                    }
                }
                if (!probeState->stopped && probeState->poll) probeState->poll->start(intervalMs);
            });
        });
        connect(&c->process, &QProcess::started, c, [probeState, intervalMs] {
            if (!probeState->stopped && probeState->poll) probeState->poll->start(intervalMs);
        });
    }
    return c;
}
Command *AdbService::forDevice(const DeviceRef &d, QStringList args, int idleMs, Command::Done done, Command::Chunk chunk,
                               QString pullTarget, QString cleanupTemp, bool cancelOnDisconnect, Command::Progress onProgress) {
    if (!current(d)) { QTimer::singleShot(0, this, [done = std::move(done)] { done({}); }); return nullptr; }
    args.prepend(QString::number(d.transportId)); args.prepend("-t");
    auto *c = client(std::move(args), idleMs, std::move(done), std::move(chunk),
                     std::move(pullTarget), std::move(cleanupTemp), std::move(onProgress));
    if (cancelOnDisconnect) connect(this, &AdbService::changed, c, [this, d, c] { if (!current(d)) c->cancel(); });
    return c;
}
Command *AdbService::shell(const DeviceRef &d, const QByteArray &script, int idleMs, Command::Done done, Command::Chunk chunk) {
    return run(d, {"shell", "-T", "-n", QString::fromUtf8(script)}, idleMs, std::move(done), std::move(chunk));
}
Command *AdbService::execOut(const DeviceRef &d, const QByteArray &script, int idleMs, Command::Done done, Command::Chunk chunk) {
    return run(d, {"exec-out", QString::fromUtf8(script)}, idleMs, std::move(done), std::move(chunk));
}
}
