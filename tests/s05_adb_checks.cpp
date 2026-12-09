#include <winsock2.h>
#include <windows.h>
#include <winioctl.h>
#include "device/adb.h"
#include "device/protocol.h"
#include "runtime/local_path.h"
#include "runtime/startup.h"
#include "s01_paths.h"
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSet>
#include <QTemporaryDir>
#include <QThread>
#include <cstdio>
#include <cstdlib>

using namespace phoneshrink;

namespace {
void require(bool condition, const char *message) {
    if (!condition) {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}
void emitBytes(const QByteArray &bytes) {
    DWORD wrote = 0;
    require(WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), bytes.constData(), DWORD(bytes.size()), &wrote, nullptr) &&
            wrote == DWORD(bytes.size()), "write fixture stdout");
}

RunPaths fixturePaths(const QTemporaryDir &dir) {
    require(dir.isValid() && QDir(dir.path()).mkdir("runtime"), "isolated fixture directory");
    RunPaths paths;
    paths.base = dir.path();
    paths.work = dir.path();
    paths.adb = QCoreApplication::applicationFilePath();
    paths.adbHome = dir.path() + "/runtime/adb/usb-identity";
    require(QDir().mkpath(paths.adbHome) && QDir().mkpath(dir.path() + "/tmp") && QDir().mkpath(dir.path() + "/home"),
            "create fixture runtime dirs");
    return paths;
}

} // namespace

struct S05AdbTag {};
template<> struct phoneshrink::TestAccess<S05AdbTag> {
static void peers() {
    // Verify B04 coexistence: AdbService starts cleanly on its own ephemeral port even while port 5037 is occupied.
    WSADATA wsa{};
    require(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup");
    SOCKET foreign5037 = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bool weBound5037 = false;
    if (foreign5037 != INVALID_SOCKET) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(5037);
        if (bind(foreign5037, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0 && listen(foreign5037, 1) == 0)
            weBound5037 = true;
        else { closesocket(foreign5037); foreign5037 = INVALID_SOCKET; }
    }
    QTemporaryDir dir(QDir::currentPath() + "/s05-coexist-XXXXXX");
    const auto paths = fixturePaths(dir);
    AdbService adb(paths);
    adb.start(true);
    require(adb.active() && adb.port != 0 && adb.port != 5037,
            "AdbService must start on an independent ephemeral port even when port 5037 is occupied");
    QElapsedTimer wait; wait.start();
    while (!adb.listening && wait.elapsed() < 5000) { QCoreApplication::processEvents(); QThread::msleep(10); }
    require(adb.listening && adb.active(), "AdbService polled devices cleanly alongside port 5037 listener");
    adb.stop();
    wait.restart();
    while (adb.active() && wait.elapsed() < 3000) { QCoreApplication::processEvents(); QThread::msleep(10); }
    require(!adb.active(), "AdbService stopped cleanly");
    if (weBound5037) {
        sockaddr_in checkAddr{};
        int len = sizeof(checkAddr);
        require(getsockname(foreign5037, reinterpret_cast<sockaddr *>(&checkAddr), &len) == 0 &&
                ntohs(checkAddr.sin_port) == 5037, "foreign port 5037 listener remained intact");
        closesocket(foreign5037);
    }
    WSACleanup();
    std::printf("s05_peers coexistence: AdbService ran on port %u alongside port 5037 (bound5037=%d)\n",
                adb.port, weBound5037);
}

static QByteArray stagingPayload() {
    QByteArray data(1024 * 1024, Qt::Uninitialized);
    for (qsizetype i = 0; i < data.size(); ++i) data[i] = char((i * 73 + i / 257) % 256);
    data.replace(0, 6, QByteArray("\x00\x0a\x0d\x1a\xff\x0a", 6));
    return data;
}

static void stagingStream() {
    QTemporaryDir dir(QDir::currentPath() + "/r622-adb-XXXXXX");
    const auto paths = fixturePaths(dir);
    auto nested = paths.work;
    for (int i = 0; i < 4; ++i) nested += '/' + QString(65, QLatin1Char('a' + i));
    require(QDir().mkpath(nested), "create safe deep upload source");
    const auto longLocal = nested + "/candidate.bin";
    const auto shortLocal = paths.work + "/short-candidate.bin";
    const auto payload = stagingPayload();
    for (const auto &path : {shortLocal, longLocal}) {
        QFile input(runtime::fileApiPath(path));
        require(input.open(QIODevice::WriteOnly | QIODevice::NewOnly) &&
                input.write(payload) == payload.size(), "create binary push fixture");
        input.close();
    }
    require(QDir::toNativeSeparators(shortLocal).size() < MAX_PATH - 1 &&
            QDir::toNativeSeparators(longLocal).size() > MAX_PATH, "verify short and >MAX_PATH fixtures");

    AdbService adb(paths);
    const DeviceRef device{"fixture", "synthetic", 1, Connection::Ready, {}};
    adb.session = device.sessionId; adb.devices = {device}; adb.listening = true;
    adb.server.setProcessEnvironment(paths.environment());
    constexpr int idle = 720;
    const auto result = [&](const QString &localPath, const QString &remotePath, int stop = 0, bool disconnect = false) {
        QEventLoop loop;
        std::optional<ToolResult> finished;
        const auto done = [&](ToolResult r) { finished = std::move(r); loop.quit(); };
        auto *command = adb.push(device, localPath, remotePath, done, idle);
        require(command != nullptr, "launch native adb push");
        if (stop) QTimer::singleShot(stop, command, [&, command, disconnect] {
            if (disconnect) { adb.devices.clear(); emit adb.changed(); }
            else command->cancel();
        });
        QTimer::singleShot(12000, &loop, &QEventLoop::quit);
        loop.exec();
        require(finished.has_value(), "push idle watchdog must settle");
        return *finished;
    };
    const auto shortRes = result(shortLocal, "/data/local/tmp/r622-push-short");
    require(shortRes.ok(), "short-path native adb push -Z must succeed");
    {
        QFile f(paths.work + "/runtime/r622-push-short");
        require(f.open(QIODevice::ReadOnly) && f.readAll() == payload, "short push received exact bytes including 0x1A/0x0A/0x0D");
    }
    QElapsedTimer clock; clock.start();
    const auto uploaded = result(longLocal, "/data/local/tmp/r622-push-slow");
    if (!uploaded.ok()) std::fprintf(stderr, "slow push: code=%d normal=%d timeout=%d err=%s\n",
        uploaded.code, uploaded.normal, uploaded.timedOut, uploaded.err.constData());
    require(uploaded.ok() && clock.elapsed() > idle, "slow binary push with progress must outlast idle deadline");
    require(QDir(paths.work + "/tmp").entryList({"adb-push-*"}, QDir::Files).isEmpty(),
            "long-path push must clean up short temp file on completion");
    {
        QFile scratch(paths.work + "/runtime/r622-push-slow");
        require(scratch.open(QIODevice::ReadOnly) && scratch.readAll() == payload, "long-path push received exact bytes");
    }
    require(result(longLocal, "/data/local/tmp/r622-push-stalled").timedOut, "a silent stalled push must time out");
    require(QDir(paths.work + "/tmp").entryList({"adb-push-*"}, QDir::Files).isEmpty(),
            "timed-out long-path push must clean up short temp file");
    require(result(longLocal, "/data/local/tmp/r622-push-stalled", 180).cancelled, "cancel reaches push");
    require(QDir(paths.work + "/tmp").entryList({"adb-push-*"}, QDir::Files).isEmpty(),
            "cancelled long-path push must clean up short temp file");
    require(result(longLocal, "/data/local/tmp/r622-push-stalled", 180, true).cancelled, "bound transport loss interrupts push");
    require(QDir(paths.work + "/tmp").entryList({"adb-push-*"}, QDir::Files).isEmpty(),
            "disconnected long-path push must clean up short temp file");

    // F-P0-03 + F-P0-07: Silent slow push (zero stdout/stderr, like real ADB 37.0.3 over pipe)
    // must report strictly increasing intermediate progress and refresh idle watchdog via remote stat polling!
    adb.devices = {device};
    {
        QEventLoop loop;
        std::optional<ToolResult> finished;
        QVector<quint64> progressPoints;
        QElapsedTimer silentClock; silentClock.start();
        auto *cmd = adb.push(device, shortLocal, "/data/local/tmp/r622-push-silent-slow",
            [&](ToolResult r) { finished = std::move(r); loop.quit(); }, idle,
            [&](quint64 doneBytes) {
                require(progressPoints.isEmpty() || doneBytes > progressPoints.last(),
                        "push progress callbacks must be strictly increasing");
                progressPoints.append(doneBytes);
            });
        require(cmd != nullptr, "launch silent slow push");
        QTimer::singleShot(12000, &loop, &QEventLoop::quit);
        loop.exec();
        require(finished && finished->ok() && silentClock.elapsed() > idle,
                "F-P0-07: silent push extended idle watchdog via remote stat polling");
        require(progressPoints.size() >= 2 && progressPoints.first() > 0 &&
                progressPoints.first() < quint64(payload.size()) &&
                progressPoints.last() == quint64(payload.size()),
                "F-P0-03: silent push emitted strictly increasing intermediate progress and reached 100%");
        QFile f(paths.work + "/runtime/r622-push-silent-slow");
        require(f.open(QIODevice::ReadOnly) && f.readAll() == payload, "silent slow push received exact bytes");
    }

    // F-P0-04: Reparse-tag filter blocks only SYMLINK/MOUNT_POINT and allows OneDrive cloud/dedup/WOF tags!
    {
        require(AdbService::isBlockedReparseTag(IO_REPARSE_TAG_SYMLINK) &&
                AdbService::isBlockedReparseTag(IO_REPARSE_TAG_MOUNT_POINT),
                "symlink and mount-point reparse tags must be rejected");
        constexpr quint32 kOneDriveCloud = 0x9000001Au;
        constexpr quint32 kOneDriveCloud1 = 0x9000101Au;
        constexpr quint32 kOneDriveCloudF = 0x9000F01Au;
        constexpr quint32 kDedup = 0x80000013u;
        constexpr quint32 kWof = 0x80000017u;
        require(!AdbService::isBlockedReparseTag(kOneDriveCloud) &&
                !AdbService::isBlockedReparseTag(kOneDriveCloud1) &&
                !AdbService::isBlockedReparseTag(kOneDriveCloudF) &&
                !AdbService::isBlockedReparseTag(kDedup) &&
                !AdbService::isBlockedReparseTag(kWof),
                "F-P0-04: OneDrive cloud, dedup, and WOF reparse tags must be allowed");
        // Directory and directory junction must still be rejected as push inputs.
        QEventLoop dirLoop;
        std::optional<ToolResult> dirRes;
        adb.push(device, paths.work, "/data/local/tmp/reject-dir", [&](ToolResult r) { dirRes = std::move(r); dirLoop.quit(); }, idle);
        dirLoop.exec();
        require(dirRes && !dirRes->ok() && dirRes->err.contains("regular file"), "directory rejected as push input");

        // Regular file inside a junction ancestor must succeed (OneDrive synced folder behavior).
        const QString jTarget = paths.work + "/j-real";
        const QString jLink = paths.work + "/j-link";
        require(QDir().mkpath(jTarget), "create junction target dir");
        const QString insideReal = jTarget + "/cloud.bin";
        {
            QFile f(insideReal);
            require(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(payload) == payload.size(), "seed junction child");
        }
        const auto print = QDir::toNativeSeparators(jTarget);
        const auto subst = QStringLiteral(R"(\??\)") + print;
        struct { DWORD tag; WORD len, res, sOff, sLen, pOff, pLen; wchar_t buf[2 * MAX_PATH]; } rp{};
        const auto total = (subst.size() + print.size() + 2) * sizeof(wchar_t);
        require(total <= sizeof(rp.buf) && QDir().mkdir(jLink), "create junction mount dir");
        rp.tag = IO_REPARSE_TAG_MOUNT_POINT;
        rp.sLen = WORD(subst.size() * sizeof(wchar_t));
        rp.pOff = WORD(rp.sLen + sizeof(wchar_t));
        rp.pLen = WORD(print.size() * sizeof(wchar_t));
        rp.len = WORD(8 + total);
        subst.toWCharArray(rp.buf);
        print.toWCharArray(rp.buf + subst.size() + 1);
        const HANDLE jh = CreateFileW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(jLink).utf16()), GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        DWORD ig = 0;
        const bool madeJ = jh != INVALID_HANDLE_VALUE && DeviceIoControl(jh, FSCTL_SET_REPARSE_POINT, &rp, rp.len + 8, nullptr, 0, &ig, nullptr);
        if (jh != INVALID_HANDLE_VALUE) CloseHandle(jh);
        require(madeJ, "create NTFS junction for push test");
        {
            QEventLoop jLoop;
            std::optional<ToolResult> jDirRes;
            adb.push(device, jLink, "/data/local/tmp/reject-junc", [&](ToolResult r) { jDirRes = std::move(r); jLoop.quit(); }, idle);
            jLoop.exec();
            require(jDirRes && !jDirRes->ok(), "junction itself rejected by push");
        }
        const auto jChildRes = result(jLink + "/cloud.bin", "/data/local/tmp/r622-push-short");
        require(jChildRes.ok(), "regular file inside junction ancestor accepted by push");
        QDir().rmdir(jLink);
    }

    // Verify AdbService::execOut receives raw binary bytes (0x00, 0x0A, 0x0D, 0x1A, 0xFF) losslessly.
    adb.devices = {device};
    {
        QEventLoop loop;
        QByteArray received;
        std::optional<ToolResult> res;
        auto *cmd = adb.execOut(device, "r622-exec-out-binary", 3000,
            [&](ToolResult r) { res = std::move(r); loop.quit(); },
            [&](QByteArray chunk) { received += chunk; });
        require(cmd != nullptr, "launch execOut binary fixture");
        loop.exec();
        const QByteArray expected = QByteArray("\x00\x0a\x0d\x1a\xff\x0a", 6) + QByteArray(kThumbnailReadTrailer.data(), kThumbnailReadTrailer.size());
        require(res && res->ok() && received == expected, "execOut must preserve raw binary bytes and 8-byte trailer");
    }
    std::puts("R6.22 ADB push -Z + exec-out: short, >MAX_PATH, slow, stalled, cancelled, disconnected, byte-exact");
}

static int pushClient(const QString &localPath, const QString &remotePath) {
    if (QDir::toNativeSeparators(localPath).size() >= MAX_PATH - 1) return 94;
    if (remotePath.endsWith("stalled")) {
        Sleep(6000);
        return 0;
    }
    QFile in(localPath);
    if (!in.open(QIODevice::ReadOnly)) return 6;
    const QString outName = remotePath.section('/', -1);
    QFile remote(outName);
    if (!remote.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 7;
    if (remotePath.endsWith("silent-slow")) {
        while (!in.atEnd()) {
            const auto block = in.read(64 * 1024);
            if (remote.write(block) != block.size() || !remote.flush()) return 8;
            // Intentionally emit ZERO stdout/stderr (official ADB 37.0.3 pipe behavior).
            Sleep(65);
        }
    } else if (remotePath.endsWith("slow")) {
        while (!in.atEnd()) {
            const auto block = in.read(64 * 1024);
            if (remote.write(block) != block.size()) return 8;
            emitBytes(QByteArray("[ 50%] ") + outName.toUtf8() + '\n');
            Sleep(55);
        }
    } else {
        const auto all = in.readAll();
        if (remote.write(all) != all.size()) return 8;
    }
    return remote.flush() && remote.size() == stagingPayload().size() ? 0 : 9;
}

static void pullIdle() {
    QTemporaryDir dir(QDir::currentPath() + "/s05-pull-XXXXXX");
    const auto paths = fixturePaths(dir);
    auto folder = paths.work;
    for (int i = 0; i < 4; ++i) folder += '/' + QString(62, QLatin1Char('a' + i));
    require(QDir().mkpath(folder), "long local path fixture");
    const auto target = folder + "/live.bin";
    const auto native = runtime::fileApiPath(target);
    const auto writer = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW, 0, nullptr);
    require(writer != INVALID_HANDLE_VALUE && native.startsWith(QStringLiteral("\\\\?\\")),
            "hold a long-path writer open");
    const auto append = [writer] {
        DWORD wrote = 0;
        const QByteArray data(256, 'x');
        require(WriteFile(writer, data.constData(), DWORD(data.size()), &wrote, nullptr) && wrote == 256,
                "append without close or metadata flush");
    };
    {
        Command sampler(nullptr, paths, {}, {}, {}, 0, {});
        sampler.pullTarget = target;
        require(!sampler.samplePull(), "empty handle is not progress");
        append();
        require(sampler.samplePull() && sampler.pullHighWater == 256, "observe first live write");
        append();
        require(sampler.samplePull() && sampler.pullHighWater == 512 && !sampler.samplePull(),
                "observe live growth from handles, but do not re-credit the same size");
    }
    {
        QEventLoop loop;
        QTimer writerClock;
        QVector<quint64> progressPoints;
        QObject::connect(&writerClock, &QTimer::timeout, &loop, append);
        writerClock.start(100);
        new Command(&loop, paths, QProcessEnvironment::systemEnvironment(), paths.adb, {"--wait"}, 650,
            [&](ToolResult r) { require(r.ok(), "live file growth must extend idle deadline"); loop.quit(); },
            {}, target, {}, [&](quint64 doneBytes) {
                require(progressPoints.isEmpty() || doneBytes > progressPoints.last(),
                        "F-P0-01: pull progress must be strictly increasing");
                progressPoints.append(doneBytes);
            });
        loop.exec();
        require(progressPoints.size() >= 3 && progressPoints.first() > 0,
                "F-P0-01: Command::samplePull must emit multiple live intermediate byte callbacks");
    }
    CloseHandle(writer);
}

static void thumbnail(const QString &bash) {
    QTemporaryDir dir(QDir::currentPath() + "/s05-thumb-XXXXXX");
    require(dir.isValid(), "isolated thumbnail fixture");
    const auto leaf = QByteArray("video 'part'.mp4");
    const auto local = dir.path() + '/' + QString::fromUtf8(leaf);
    QByteArray bytes(3 * 65536 + 17, '\0');
    quint32 generator = 1;
    for (auto &byte : bytes) {
        generator = 1664525u * generator + 1013904223u;
        byte = char(generator >> 24);
    }
    bytes.replace(0, 6, QByteArray("\x00\x0a\x0d\x1a\xff\x0a", 6));
    QFile disk(local);
    require(disk.open(QIODevice::WriteOnly) && disk.write(bytes) == bytes.size(), "write synthetic thumbnail bytes");
    disk.close();
    const auto run = [&](const QByteArray &script) {
        QProcess shell;
        shell.setWorkingDirectory(dir.path());
        const QByteArray prolog = R"sh(
export PATH=/usr/bin LC_ALL=C TZ=UTC0
toybox() {
  app=$1; shift
  case "$app" in
    dd) for arg; do
        case "$arg" in bs=*|skip=*|count=*) ;; *) return 49;; esac
      done;;
    *) return 49;;
  esac
  command "$app" "$@"
}
)sh";
        shell.start(bash, {"--noprofile", "--norc", "-c", QString::fromUtf8(prolog + script)});
        require(shell.waitForFinished(8000) && shell.exitStatus() == QProcess::NormalExit, "run local shell fixture");
        const auto err = shell.readAllStandardError();
        if (shell.exitCode() && !err.isEmpty()) std::fprintf(stderr, "%s", err.constData());
        return std::pair{shell.exitCode(), shell.readAllStandardOutput()};
    };
    const auto [pwdStatus, pwd] = run("pwd -P");
    require(pwdStatus == 0 && pwd.startsWith('/'), "resolve fixture cwd in MSYS namespace");
    const auto root = pwd.trimmed();
    const auto posix = root + '/' + leaf;
    const auto [rc, raw] = run(inspectCommand(posix));
    const auto source = parseStat(root, posix, raw);
    if (rc || !source)
        std::fprintf(stderr, "inspect exit=%d path=%s output=%s\n", rc, posix.constData(), raw.constData());
    require(rc == 0 && source && source->bytes == quint64(bytes.size()), "capture real snapshot with quoted path");
    const QByteArray trailer(kThumbnailReadTrailer.data(), kThumbnailReadTrailer.size());
    for (const auto &[offset, count] : {std::pair<quint64, quint64>{0, 257}, {0, quint64(bytes.size())},
                                     {65536, 65536}, {65536, 31}, {3, 300}, {65541, 65536 + 17},
                                     {quint64(bytes.size()) - 9, 9}, {quint64(bytes.size()), 0}}) {
        const auto [code, out] = run(thumbnailReadCommand(*source, offset, count));
        require(code == 0 && out == bytes.mid(qsizetype(offset), qsizetype(count)) + trailer,
                "range must return exactly the requested raw binary bytes plus 8-byte trailer");
    }
    for (const auto &[offset, count] : {std::pair<quint64, quint64>{quint64(bytes.size()), 1}, {UINT64_MAX, 1}, {1, UINT64_MAX}}) {
        const auto [code, out] = run(thumbnailReadCommand(*source, offset, count));
        require(code == 24 && out.isEmpty(), "reject an out-of-range slice without output");
    }
    auto stale = *source;
    ++stale.inode;
    const auto [status, out] = run(thumbnailReadCommand(stale, 0, 1));
    require(status == 24 && out.isEmpty(), "open file identity mismatch prevents a read");
}

static void filetime() {
    FileObservation source;
    source.mtimeSeconds = -11644473600LL;
    require(!adbModificationTime(source), "FILETIME zero means leave unchanged, not an exportable time");
    source.mtimeSeconds = -11644473601LL;
    require(!adbModificationTime(source), "pre-1601 timestamp rejected");
    source.mtimeSeconds = 0;
    require(adbModificationTime(source) == 116444736000000000ULL, "Unix epoch converts to exact FILETIME");
    source.mtimeSeconds = 1714566896;
    require(adbModificationTime(source) == 133590404960000000ULL, "mtimeSeconds converts cleanly to FILETIME");
}

static void outputLimit() {
    QTemporaryDir dir(QDir::currentPath() + "/s05-output-XXXXXX");
    const auto paths = fixturePaths(dir);
    for (const bool overflow : {false, true}) {
        std::optional<ToolResult> result;
        Command command(nullptr, paths, QProcessEnvironment::systemEnvironment(), paths.adb, {}, 0,
                        [&](ToolResult r) { result = std::move(r); });
        command.process.blockSignals(true);
        command.process.start(paths.adb, {"--output", overflow ? "over" : "exact"});
        require(command.process.waitForFinished(12000) && command.process.exitCode() == 0 &&
                command.process.exitStatus() == QProcess::NormalExit, "synthetic child naturally exited zero");
        command.finish(0, true);
        require(result && result->code == 0 && result->ok() == !overflow, "output limit controls success after exit");
        if (overflow)
            require(!result->normal && result->out.isEmpty() && result->err == "tool output limit exceeded",
                    "overflow must retain diagnostic and discard stdout");
        else
            require(result->out.size() == 8 * 1024 * 1024, "exact limit is accepted");
    }
}

static void startFailure() {
    QTemporaryDir dir(QDir::currentPath() + "/s05-start-fail-XXXXXX");
    require(dir.isValid(), "isolated start-failure fixture");
    const auto baseDir = dir.path() + "/separate-resources";
    const auto workDir = dir.path() + "/work";
    const auto adbHome = workDir + "/runtime/adb/usb-identity";
    for (const auto &d : {baseDir, workDir + "/runtime", workDir + "/tmp", workDir + "/home", adbHome})
        require(QDir().mkpath(d), "create start-failure directories");
    const auto badAdb = workDir + "/not-an-exe.exe";
    {
        QFile invalid(badAdb);
        require(invalid.open(QIODevice::WriteOnly) && invalid.write("not a win32 executable") > 0,
                "write unlaunchable fake adb");
    }
    RunPaths paths;
    paths.base = baseDir;
    paths.work = workDir;
    paths.adb = badAdb;
    paths.adbHome = adbHome;
    AdbService adb(paths);
    adb.start(false);
    require(!adb.active() && !adb.clock.isActive() && !adb.stopping && adb.ownerJob == nullptr,
            "synchronous FailedToStart must stop clock and clean up server ownership");
    require(adb.status == QStringLiteral("无法启动内置 ADB；请检查工具文件。"),
            "synchronous FailedToStart error must not be overwritten by starting status");
    QCoreApplication::processEvents();
    require(!adb.active() && !adb.clock.isActive() &&
            adb.status == QStringLiteral("无法启动内置 ADB；请检查工具文件。"),
            "FailedToStart state must stay stable after event-loop turn");

    // P0-1: server abnormal exit must preserve its stderr diagnostic summary in status.
    paths.adb = QCoreApplication::applicationFilePath();
    qputenv("PS_S05_CRASH_STDERR", "adb F 12-08 06:00:00  1234  5678 adb.cpp:999] listening on specified hostname currently unsupported\n");
    AdbService crashAdb(paths);
    crashAdb.start(false);
    QElapsedTimer wait; wait.start();
    while ((crashAdb.active() || !crashAdb.status.contains("listening on specified hostname")) && wait.elapsed() < 5000) {
        QCoreApplication::processEvents();
        QThread::msleep(10);
    }
    qunsetenv("PS_S05_CRASH_STDERR");
    require(!crashAdb.active() && crashAdb.status.contains("listening on specified hostname"),
            "AdbService must retain server stderr diagnostic on unexpected exit");

    // F-P0-05: Once listening, 1 or 2 transient `devices -l` failures must NOT halt ADB server;
    // any success resets failure counter; 3 consecutive failures halts cleanly.
    {
        const QString counterFile = workDir + "/poll-counter.txt";
        QFile::remove(counterFile);
        qputenv("PS_S05_POLL_SCRIPT", counterFile.toUtf8());
        AdbService pollAdb(paths);
        pollAdb.start(false);
        require(pollAdb.active() && !pollAdb.isListening() && pollAdb.clock.interval() == 50,
                "F6-补3: cold-start AdbService polls at 50ms and reports isListening() == false until devices -l completes");
        QElapsedTimer w; w.start();
        while (!pollAdb.isListening() && w.elapsed() < 5000) { QCoreApplication::processEvents(); QThread::msleep(10); }
        require(pollAdb.isListening() && pollAdb.active() && pollAdb.clock.interval() == 1600,
                "F-P0-05 / F6-补3: poll fixture reached listening and switched to 1600ms steady interval");
        // Sequence in devices -l mock:
        // call 1 -> ok (initial listening), call 2 -> fail (1), call 3 -> fail (2),
        // call 4 -> ok (resets pollFailures to 0!), call 5 -> fail (1), call 6 -> fail (2), call 7 -> fail (3 -> halt!)
        auto triggerPollAndWait = [&] {
            pollAdb.refresh();
            QElapsedTimer t; t.start();
            while (pollAdb.query && t.elapsed() < 3000) { QCoreApplication::processEvents(); QThread::msleep(5); }
        };
        triggerPollAndWait(); // fail #1
        require(pollAdb.listening && pollAdb.active() && pollAdb.pollFailures == 1,
                "F-P0-05: 1st poll failure must not halt ADB");
        triggerPollAndWait(); // fail #2
        require(pollAdb.listening && pollAdb.active() && pollAdb.pollFailures == 2,
                "F-P0-05: 2nd consecutive poll failure must not halt ADB");
        triggerPollAndWait(); // ok -> resets to 0
        require(pollAdb.listening && pollAdb.active() && pollAdb.pollFailures == 0,
                "F-P0-05: successful poll resets failure counter");
        triggerPollAndWait(); // fail #1
        require(pollAdb.listening && pollAdb.active() && pollAdb.pollFailures == 1, "post-reset fail #1 survives");
        triggerPollAndWait(); // fail #2
        require(pollAdb.listening && pollAdb.active() && pollAdb.pollFailures == 2, "post-reset fail #2 survives");
        triggerPollAndWait(); // fail #3 -> halt!
        w.restart();
        while (pollAdb.active() && w.elapsed() < 3000) { QCoreApplication::processEvents(); QThread::msleep(10); }
        qunsetenv("PS_S05_POLL_SCRIPT");
        require(!pollAdb.active() && !pollAdb.listening,
                "F-P0-05: 3rd consecutive poll failure halts ADB service");
        std::puts("s05_start_failure poll_tolerance: 2 fails survived, reset on ok, 3rd consecutive halted");
    }
}

static QByteArray syntheticPullPayload() {
    QByteArray data(128 * 1024 + 37, '\0');
    quint32 g = 0x13579bdfu;
    for (qsizetype i = 0; i < data.size(); ++i) {
        g = 1664525u * g + 1013904223u;
        data[i] = char(g >> 24);
    }
    data.replace(0, 8, QByteArray("\x00\r\n\x0a\x0d\x1a\xff\x00", 8));
    return data;
}

static void longPull() {
    QTemporaryDir dir(QDir::currentPath() + "/s05-long-pull-XXXXXX");
    const auto paths = fixturePaths(dir);
    AdbService adb(paths);
    const DeviceRef device{"fixture", "synthetic", 1, Connection::Ready, "Android Phone"};
    adb.session = device.sessionId;
    adb.devices = {device};
    adb.listening = true;
    adb.server.setProcessEnvironment(QProcessEnvironment::systemEnvironment());

    const QByteArray expected = syntheticPullPayload();
    const auto readApiFile = [](const QString &path) -> QByteArray {
        QFile f(runtime::fileApiPath(path));
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };
    const auto apiExists = [](const QString &path) -> bool {
        const auto api = runtime::fileApiPath(path);
        return GetFileAttributesW(reinterpret_cast<LPCWSTR>(api.utf16())) != INVALID_FILE_ATTRIBUTES;
    };

    const QString shortDir = paths.work + "/short";
    require(QDir().mkpath(shortDir), "create short pull dir");
    const QString shortTarget = shortDir + "/source.bin";
    require(QDir::toNativeSeparators(shortTarget).size() < MAX_PATH - 1, "short sample below MAX_PATH");

    const QString exactDir = phoneshrink::tests::directoryAtLength(paths.work + "/edge", 249);
    require(QDir().mkpath(exactDir), "create 260-char target parent");
    const QString edgeTarget = exactDir + "/source.bin";
    require(QDir::toNativeSeparators(edgeTarget).size() == 260 &&
            runtime::fileApiPath(edgeTarget).startsWith(QStringLiteral(R"(\\?\)")),
            "edge target crosses exact MAX_PATH=260 boundary");

    const QString deepDir = phoneshrink::tests::directoryAtLength(paths.work + "/deep", 279);
    require(QDir().mkpath(deepDir), "create 290-char target parent");
    const QString deepTarget = deepDir + "/source.bin";
    require(QDir::toNativeSeparators(deepTarget).size() == 290, "deep target is 290 chars");

    for (const auto &[label, remote, target] : {
            std::tuple{"short", QString("/fixture/short-full.bin"), shortTarget},
            std::tuple{"edge260", QString("/fixture/long-full.bin"), edgeTarget},
            std::tuple{"deep290", QString("/fixture/long-full.bin"), deepTarget}}) {
        QEventLoop loop;
        ToolResult result;
        QVector<quint64> progressPoints;
        QElapsedTimer timer;
        timer.start();
        require(adb.pull(device, remote, target, true, [&](ToolResult r) { result = std::move(r); loop.quit(); }, 650,
                         [&](quint64 doneBytes) {
                             require(progressPoints.isEmpty() || doneBytes > progressPoints.last(),
                                     "F-P0-01: pull progress must be strictly increasing");
                             progressPoints.append(doneBytes);
                         }),
                "start pull fixture");
        loop.exec();
        require(result.ok() && readApiFile(target) == expected,
                qPrintable(QString("%1 pull failed or corrupted binary bytes (len=%2)").arg(label).arg(QDir::toNativeSeparators(target).size())));
        require(!progressPoints.isEmpty() && progressPoints.last() == quint64(expected.size()),
                "F-P0-01: pull progress must reach exact final byte count");
        if (QString::fromLatin1(label) != "short") {
            require(timer.elapsed() > 650, "long-path pull extended idle timeout via live temp growth");
            require(progressPoints.size() >= 2 && progressPoints.first() < quint64(expected.size()),
                    "F-P0-01: slow long-path pull emitted intermediate progress before 100%");
        }
        std::printf("long_pull %s (pathLen=%lld): ok, %lld exact binary bytes in %lld ms\n",
                    label, static_cast<long long>(QDir::toNativeSeparators(target).size()),
                    static_cast<long long>(expected.size()), static_cast<long long>(timer.elapsed()));
    }

    const QString existingTarget = deepDir + "/recover.bin";
    {
        QFile pre(runtime::fileApiPath(existingTarget));
        require(pre.open(QIODevice::WriteOnly | QIODevice::NewOnly) && pre.write("stale-garbage", 13) == 13,
                "seed pre-existing long target");
    }
    {
        QEventLoop loop;
        ToolResult result;
        require(adb.pull(device, "/fixture/long-full.bin", existingTarget, false,
            [&](ToolResult r) { result = std::move(r); loop.quit(); }, 650), "start pre-existing long pull");
        loop.exec();
        require(result.ok() && readApiFile(existingTarget) == expected,
                "pre-existing long target replaced with exact bytes");
    }

    const QString cancelTarget = deepDir + "/cancel.bin";
    {
        QEventLoop loop;
        ToolResult result;
        QPointer<Command> cmd = adb.pull(device, "/fixture/long-cancel.bin", cancelTarget, false,
            [&](ToolResult r) { result = std::move(r); loop.quit(); }, 5000);
        require(bool(cmd), "start cancellable long pull");
        QElapsedTimer wait; wait.start();
        while (QDir(paths.work + "/tmp").entryList({"adb-pull-*"}, QDir::Files).isEmpty() && wait.elapsed() < 3000) {
            QCoreApplication::processEvents(); QThread::msleep(5);
        }
        cmd->cancel();
        loop.exec();
        require(result.cancelled && !result.ok() && !apiExists(cancelTarget) &&
                QDir(paths.work + "/tmp").entryList({"adb-pull-*"}, QDir::Files).isEmpty(),
                "cancelled long-path pull must clean up short temp file and not publish target");
        std::puts("long_pull cancel (290 chars): cancelled=1, temp cleaned=1");
    }

    const QString stallTarget = deepDir + "/stalled.bin";
    {
        QEventLoop loop;
        ToolResult result;
        require(adb.pull(device, "/fixture/long-stalled.bin", stallTarget, false,
            [&](ToolResult r) { result = std::move(r); loop.quit(); }, 550), "start stalled long pull");
        loop.exec();
        require(result.timedOut && !result.ok() && !apiExists(stallTarget) &&
                QDir(paths.work + "/tmp").entryList({"adb-pull-*"}, QDir::Files).isEmpty(),
                "stalled long-path pull must time out despite stderr and clean up short temp file");
        std::puts("long_pull stalled (290 chars): timedOut=1, temp cleaned=1");
    }
}

static void dotfileScan(const QString &bash) {
    QTemporaryDir dir(QDir::currentPath() + "/s05-dotfile-XXXXXX");
    require(dir.isValid(), "isolated dotfile scan fixture");
    const QString storage = dir.path() + "/storage/emulated/0";
    const QString dcim = storage + "/DCIM";
    const QString hiddenDir = dcim + "/.thumbnails";
    const QString mixedCasePrivate = storage + "/aNdRoId/DaTa/com.app";
    require(QDir().mkpath(hiddenDir) && QDir().mkpath(mixedCasePrivate), "create dotfile DCIM, .thumbnails and mixed-case Android/data dirs");
    for (const char *name : {".jpg", ".JPG", ".mp4", ".MP4", ".hidden.jpg", ".hidden.mp4", "..jpg",
                             ".pending-1700000000-clip.mp4", "._photo.jpg",
                             ".trashed-1700000000-photo.jpg", ".TRASHED-1700000000-clip.mp4",
                             "photo.JPG", "clip.mp4", "note.txt"}) {
        QFile f(dcim + "/" + QString::fromLatin1(name));
        require(f.open(QIODevice::WriteOnly) && f.write("x", 1) == 1, "seed dotfile scan entry");
    }
    for (const QString &extra : {hiddenDir + "/thumb.jpg", mixedCasePrivate + "/private.mp4"}) {
        QFile f(extra);
        require(f.open(QIODevice::WriteOnly) && f.write("x", 1) == 1, "seed pruned dir entry");
    }
    const auto runBash = [&](const QByteArray &script) {
        QProcess sh;
        sh.setWorkingDirectory(dir.path());
        // Android 8-16 Toybox parity: reject `xargs -r`, `-n`, and `-s`!
        const QByteArray prolog = R"sh(
export PATH=/usr/bin LC_ALL=C TZ=UTC0
toybox() {
  app=$1; shift
  if [ "$app" = xargs ]; then
    for a; do
      case "$a" in
        -n|-r|-s|-n*|-s*) return 49;;
        -*) ;;
        *) break;;
      esac
    done
  fi
  command "$app" "$@"
}
)sh";
        sh.start(bash, {"--noprofile", "--norc", "-c", QString::fromUtf8(prolog + script)});
        require(sh.waitForFinished(10000) && sh.exitStatus() == QProcess::NormalExit, "run bash dotfile scan");
        return std::tuple{sh.exitCode(), sh.readAllStandardOutput(), sh.readAllStandardError()};
    };
    const auto [pwdCode, pwdOut, pwdErr] = runBash("cd storage/emulated/0 && readlink -fn . && printf '\\n' && stat -c '%d' .");
    require(pwdCode == 0, "resolve POSIX root + dev");
    const auto pwdLines = pwdOut.trimmed().split('\n');
    require(pwdLines.size() == 2 && pwdLines[0].startsWith('/'), "expected POSIX root and st_dev");
    const QByteArray posixRoot = pwdLines[0].trimmed();
    const quint64 stDev = pwdLines[1].trimmed().toULongLong();
    const QByteArray posixDcim = posixRoot + "/DCIM";

    for (const bool folderOnly : {false, true}) {
        QByteArray cmd = folderOnly ? libraryFolderCommand(posixDcim, stDev)
                                    : libraryScanCommand(posixRoot, std::nullopt);
        if (!folderOnly) cmd.replace("/proc/self/mountinfo", "/dev/null");
        const auto [rc, out, err] = runBash(cmd);
        if (rc != 0) std::fprintf(stderr, "dotfileScan rc=%d err=%s\n", rc, err.constData());
        require(rc == 0 && !err.contains("find:") && !err.contains("stat:") && !err.contains("xargs:"),
                "real find scan succeeded cleanly without xargs -r");
        CatalogFrames frames(posixRoot, folderOnly ? posixDcim : posixRoot, !folderOnly, std::nullopt);
        QSet<QByteArray> found;
        require(frames.feed(out, [&](FileObservation f) { found.insert(f.path); }) && frames.complete(),
                "decode real raw binary find output");
        require(frames.omitted == 0, "dotfiles and pruned dirs must NOT emit omitted>0");
        const QSet<QByteArray> expected{
            posixDcim + "/photo.JPG",
            posixDcim + "/clip.mp4",
        };
        require(found == expected, "F1/F6-补2 unified dotfile exclusion & case-insensitive POSIX -path Android/data prune");
        std::printf("dotfile_scan %s: omitted=0, found=%lld (all dotfiles, .pending-*, ._*, .trashed-*, aNdRoId/DaTa excluded)\n",
                    folderOnly ? "folder" : "library", static_cast<long long>(found.size()));

        // P1-5: non-zero `find` exit code must NOT be swallowed by `| toybox xargs`.
        const QByteArray failingFindProlog = R"sh(
export PATH=/usr/bin LC_ALL=C TZ=UTC0
toybox() { "$@"; }
find() { command find "$@"; return 1; }
)sh";
        QProcess shFail;
        shFail.setWorkingDirectory(dir.path());
        shFail.start(bash, {"--noprofile", "--norc", "-c", QString::fromUtf8(failingFindProlog + cmd)});
        require(shFail.waitForFinished(10000) && shFail.exitStatus() == QProcess::NormalExit && shFail.exitCode() != 0,
                "pipeline must propagate non-zero find exit code instead of returning xargs 0");
    }
    // Empty folder without xargs -r must exit 0 with empty output (batchedStat guards $# == 0).
    {
        const QString emptyDir = storage + "/EmptyDir";
        require(QDir().mkpath(emptyDir), "create empty folder");
        const auto [rc, out, err] = runBash(libraryFolderCommand(posixRoot + "/EmptyDir", stDev));
        require(rc == 0 && out.isEmpty(), "empty folder scan without xargs -r succeeds cleanly");
    }
    // F1: sharedRootCommand() ignores unmounted OEM placeholders (/storage/usbotg, /storage/sdcard1, /storage/.android_secure)
    // and decodes octal escapes in mountinfo (e.g. \040).
    {
        const QString rootSim = dir.path() + "/simroot";
        for (const char *sub : {"/storage/emulated/0", "/storage/usbotg", "/storage/sdcard1",
                                "/storage/.android_secure", "/storage/1A2B-3C4D", "/storage/USB Drive"}) {
            require(QDir().mkpath(rootSim + QString::fromLatin1(sub)), "create sharedRootCommand fixture dir");
        }
        const auto [pCode, pOut, pErr] = runBash("cd simroot && pwd -P");
        require(pCode == 0 && pOut.trimmed().startsWith('/'), "resolve simroot POSIX path");
        const QByteArray simPosix = pOut.trimmed();
        const QString mountInfoPath = rootSim + "/mountinfo";
        {
            QFile mf(mountInfoPath);
            require(mf.open(QIODevice::WriteOnly | QIODevice::Truncate), "write synthetic mountinfo");
            mf.write("1 0 0:1 / " + simPosix + "/storage/1A2B-3C4D rw - fuse /dev/fuse rw\n");
            mf.write("2 0 0:2 / " + simPosix + "/storage/USB\\040Drive rw - fuse /dev/fuse rw\n");
        }
        QByteArray script = sharedRootCommand();
        script.replace("/proc/self/mountinfo", simPosix + "/mountinfo");
        script.replace("/storage/", simPosix + "/storage/");
        script.replace("readlink -fn /sdcard", "printf '%s' " + quotePath(simPosix + "/storage/emulated/0"));
        script.replace("[ -r /storage ]", "[ -r " + quotePath(simPosix + "/storage") + " ]");
        script.replace("[ -x /storage ]", "[ -x " + quotePath(simPosix + "/storage") + " ]");
        QProcess shRoot;
        shRoot.setWorkingDirectory(dir.path());
        shRoot.start(bash, {"--noprofile", "--norc", "-s"});
        require(shRoot.waitForStarted(5000), "start bash for sharedRootCommand");
        shRoot.write("export PATH=/usr/bin LC_ALL=C TZ=UTC0\n" + script);
        shRoot.closeWriteChannel();
        require(shRoot.waitForFinished(10000) && shRoot.exitStatus() == QProcess::NormalExit && shRoot.exitCode() == 0,
                "F1 sharedRootCommand real bash execution succeeded");
        const auto out = shRoot.readAllStandardOutput();
        const auto fields = out.split('\0');
        require(fields.size() >= 3 && fields.size() % 2 == 1 && fields.last().isEmpty(), "valid NUL-delimited root pairs");
        QMap<QByteArray, QByteArray> emitted;
        for (qsizetype i = 0; i + 1 < fields.size(); i += 2) emitted.insert(fields[i], fields[i + 1]);
        if (!emitted.contains(simPosix + "/storage/emulated/0") ||
            !emitted.contains(simPosix + "/storage/1A2B-3C4D") ||
            !emitted.contains(simPosix + "/storage/USB Drive")) {
            std::fprintf(stderr, "simPosix=%s keys:", simPosix.constData());
            for (const auto &k : emitted.keys()) std::fprintf(stderr, " [%s]", k.constData());
            std::fprintf(stderr, "\n");
        }
        require(emitted.contains(simPosix + "/storage/emulated/0") &&
                emitted.contains(simPosix + "/storage/1A2B-3C4D") &&
                emitted.contains(simPosix + "/storage/USB Drive"),
                "F1 sharedRootCommand emits primary, mounted UUID, and octal-unescaped mounted volume");
        require(!emitted.contains(simPosix + "/storage/usbotg") &&
                !emitted.contains(simPosix + "/storage/sdcard1") &&
                !emitted.contains(simPosix + "/storage/.android_secure"),
                "F1 sharedRootCommand ignores unmounted OEM placeholders and dot dirs");
    }
}

static void largeBatchScan(const QString &bash) {
    QTemporaryDir dir(QDir::currentPath() + "/s05-largebatch-XXXXXX");
    require(dir.isValid(), "isolated large-batch scan fixture");
    const QString storage = dir.path() + "/storage/emulated/0";
    const QString camera = storage + "/DCIM/Camera";
    const QString shimDir = dir.path() + "/shim-mksh";
    const QString dashDir = dir.path() + "/shim-dash";
    require(QDir().mkpath(camera) && QDir().mkpath(shimDir) && QDir().mkpath(dashDir),
            "create large-batch fixture and shim directories");

    constexpr int kFileCount = 2100; // > ~1,900 where unchunked stat output exceeds 128 KiB MAX_ARG_STRLEN
    QVector<QByteArray> relNames;
    relNames.reserve(kFileCount);
    const QVector<QString> trickyNames = {
        QStringLiteral("IMG 0000 space.jpg"),
        QStringLiteral("IMG_0001_'quote'.JPG"),
        QStringLiteral("VID_0002_$dollar.mp4"),
        QStringLiteral("IMG_0003_中文相册.jpeg"),
        QStringLiteral("VID_0004_日本語(1).mov"),
    };
    for (int i = 0; i < kFileCount; ++i) {
        const QString name = i < trickyNames.size()
            ? trickyNames[i]
            : (i % 7 == 0 ? QStringLiteral("VID_%1.mp4").arg(i, 5, 10, QLatin1Char('0'))
                          : QStringLiteral("IMG_%1.jpg").arg(i, 5, 10, QLatin1Char('0')));
        QFile f(camera + "/" + name);
        require(f.open(QIODevice::WriteOnly) && f.write("x", 1) == 1, "seed large-batch media file");
        relNames.append(name.toUtf8());
    }

    // Shim `sh` simulating Android mksh: no builtin printf, external /usr/bin/printf only,
    // and strict Linux MAX_ARG_STRLEN (131072 bytes) enforcement per single argument.
    {
        QFile shim(shimDir + "/sh");
        require(shim.open(QIODevice::WriteOnly | QIODevice::Truncate), "write mksh-sim sh shim");
        const QByteArray body =
            "#!/usr/bin/bash\n"
            "if [ \"$1\" = \"-c\" ]; then\n"
            "  shift\n"
            "  __script=$1\n"
            "  shift\n"
            "  __arg0=$1\n"
            "  shift\n"
            "  export LC_ALL=C\n"
            "  enable -n printf\n"
            "  printf() {\n"
            "    for __a do\n"
            "      if [ \"${#__a}\" -ge 131072 ]; then\n"
            "        /usr/bin/printf 'mksh-sim: printf: Argument list too long (%s)\\n' \"${#__a}\" >&2\n"
            "        return 126\n"
            "      fi\n"
            "    done\n"
            "    if [ -n \"${PHONESHRINK_PRINTF_LOG:-}\" ]; then\n"
            "      echo x >> \"$PHONESHRINK_PRINTF_LOG\"\n"
            "    fi\n"
            "    /usr/bin/printf \"$@\"\n"
            "  }\n"
            "  eval \"$__script\"\n"
            "  exit $?\n"
            "fi\n"
            "exec /usr/bin/bash --noprofile --norc \"$@\"\n";
        require(shim.write(body) == body.size(), "persist mksh-sim sh shim");
    }
    {
        QFile dshim(dashDir + "/sh");
        require(dshim.open(QIODevice::WriteOnly | QIODevice::Truncate), "write dash sh shim");
        const QByteArray body = "#!/usr/bin/dash\nexec /usr/bin/dash \"$@\"\n";
        require(dshim.write(body) == body.size(), "persist dash sh shim");
    }

    const auto runBash = [&](const QByteArray &script, const QByteArray &extraPath = {},
                             const QByteArray &printfLog = {}) {
        QProcess sh;
        sh.setWorkingDirectory(dir.path());
        QByteArray prolog =
            "export LC_ALL=C TZ=UTC0\n"
            "toybox() {\n"
            "  app=$1; shift\n"
            "  if [ \"$app\" = xargs ]; then\n"
            "    for a; do\n"
            "      case \"$a\" in\n"
            "        -n|-r|-s|-n*|-s*) return 49;;\n"
            "        -*) ;;\n"
            "        *) break;;\n"
            "      esac\n"
            "    done\n"
            "  fi\n"
            "  command \"$app\" \"$@\"\n"
            "}\n";
        if (!extraPath.isEmpty()) prolog += "export PATH=" + quotePath(extraPath) + ":/usr/bin\n";
        else prolog += "export PATH=/usr/bin\n";
        if (!printfLog.isEmpty()) prolog += "export PHONESHRINK_PRINTF_LOG=" + quotePath(printfLog) + "\n";
        sh.start(bash, {"--noprofile", "--norc", "-c", QString::fromUtf8(prolog + script)});
        require(sh.waitForFinished(45000) && sh.exitStatus() == QProcess::NormalExit, "run large-batch bash");
        return std::tuple{sh.exitCode(), sh.readAllStandardOutput(), sh.readAllStandardError()};
    };

    const auto [prepRc, prepOut, prepErr] = runBash(
        "chmod +x shim-mksh/sh shim-dash/sh && "
        "printf '%s\\n' \"$(cd storage/emulated/0 && readlink -fn .)\" "
        "\"$(stat -c '%d' storage/emulated/0)\" "
        "\"$(cd shim-mksh && pwd -P)\" "
        "\"$(cd shim-dash && pwd -P)\" "
        "\"$(pwd -P)\"");
    require(prepRc == 0, "resolve large-batch POSIX paths");
    const auto prepLines = prepOut.trimmed().split('\n');
    require(prepLines.size() == 5, "expected 5 POSIX path lines");
    const QByteArray posixRoot = prepLines[0].trimmed();
    const quint64 stDev = prepLines[1].trimmed().toULongLong();
    const QByteArray posixShim = prepLines[2].trimmed();
    const QByteArray posixDash = prepLines[3].trimmed();
    const QByteArray posixBase = prepLines[4].trimmed();
    const QByteArray posixCamera = posixRoot + "/DCIM/Camera";

    // Extract the exact batchedStat script embedded in libraryScanCommand() so we can also
    // feed all 2,100 paths in ONE single `sh -c` invocation (matching Android Toybox `xargs -0`
    // passing thousands of paths at once when ARG_MAX is large).
    const QByteArray scanCmd = libraryScanCommand(posixRoot, std::nullopt);
    const QByteArray xargsMarker = "toybox xargs -0 sh -c ";
    const QByteArray xargsTail = " phoneshrink >&3";
    const qsizetype execIdx = scanCmd.indexOf(xargsMarker);
    const qsizetype tailIdx = scanCmd.lastIndexOf(xargsTail);
    require(execIdx > 0 && tailIdx > execIdx, "locate toybox xargs -0 sh -c script in libraryScanCommand");
    const QByteArray quotedBatchedStat = scanCmd.sliced(execIdx + xargsMarker.size(), tailIdx - (execIdx + xargsMarker.size()));

    // Negative control: confirm that passing all 2,100 files in one `sh -c` invocation to unchunked
    // `stat + external printf` exceeds Linux's 128 KiB MAX_ARG_STRLEN and fails with exit 126 under mksh-sim.
    {
        const QByteArray unchunked =
            "sh -c " + quotePath(
                "a=$(stat -c " + QByteArray(StatFormat) + " \"$@\") && printf '%s\\0' \"$#\" \"$@\" \"$a\"") +
            " phoneshrink " + quotePath(posixCamera) + "/*";
        const auto [rc, out, err] = runBash(unchunked, posixShim);
        if (rc == 0 || !err.contains("Argument list too long")) {
            std::fprintf(stderr, "negative control unexpected rc=%d outLen=%lld err=%s\n",
                         rc, static_cast<long long>(out.size()), err.constData());
        }
        require(rc == 126 && err.contains("Argument list too long"),
                "negative control: unchunked 2,100-file stat output must exceed 128 KiB MAX_ARG_STRLEN");
    }

    QSet<QByteArray> expected;
    expected.reserve(kFileCount);
    for (const auto &rel : relNames) expected.insert(posixCamera + "/" + rel);

    struct FrameStats {
        qsizetype frameCount = 0;
        qsizetype maxExpected = 0;
        qsizetype maxStatBytes = 0;
        qsizetype singleFrames = 0;
    };
    const auto inspectFrames = [&](const QByteArray &out) {
        FrameStats st;
        qsizetype pos = 0;
        while (pos < out.size()) {
            const qsizetype nEnd = out.indexOf('\0', pos);
            require(nEnd > pos, "frame count field terminated by NUL");
            bool ok = false;
            const qsizetype count = out.sliced(pos, nEnd - pos).toLongLong(&ok);
            require(ok && count > 0 && count <= 256, "every emitted frame must have 1 <= count <= 256");
            pos = nEnd + 1;
            for (qsizetype i = 0; i < count; ++i) {
                const qsizetype pEnd = out.indexOf('\0', pos);
                require(pEnd > pos, "frame path field terminated by NUL");
                pos = pEnd + 1;
            }
            const qsizetype sEnd = out.indexOf('\0', pos);
            require(sEnd >= pos, "frame stat field terminated by NUL");
            const qsizetype statBytes = sEnd - pos;
            pos = sEnd + 1;
            ++st.frameCount;
            st.maxExpected = qMax(st.maxExpected, count);
            st.maxStatBytes = qMax(st.maxStatBytes, statBytes);
            if (count == 1) ++st.singleFrames;
        }
        require(pos == out.size(), "all raw frame bytes accounted for");
        return st;
    };

    // Single-invocation stress test: feed all 2,100 paths at once to batchedStat via mksh-sim
    // (exact Toybox `xargs -0` behavior where unchunked `$a` exceeds 128 KiB).
    {
        const QByteArray logPosix = posixBase + "/printf-single.log";
        const QString logHost = dir.path() + "/printf-single.log";
        QFile::remove(logHost);
        const QByteArray singleCmd =
            "sh -c " + quotedBatchedStat + " phoneshrink " + quotePath(posixCamera) + "/*";
        const auto [rc, out, err] = runBash(singleCmd, posixShim, logPosix);
        if (rc != 0) std::fprintf(stderr, "largeBatchScan(single-2100) rc=%d err=%s\n", rc, err.constData());
        require(rc == 0 && !err.contains("Argument list too long") && !err.contains("printf:"),
                "single 2,100-arg sh -c invocation succeeded under external /usr/bin/printf and 128 KiB cap");
        const auto st = inspectFrames(out);
        require(st.frameCount == (kFileCount + 255) / 256 && st.maxExpected == 256 && st.maxStatBytes < 32768,
                "single 2,100-arg invocation emitted exact ceil(2100/256)=9 chunks with <32 KiB stat payload");
        QFile logFile(logHost);
        require(logFile.open(QIODevice::ReadOnly), "read single-invocation external /usr/bin/printf log");
        const qsizetype extCalls = logFile.readAll().count('\n');
        require(extCalls == st.frameCount, "every chunk invoked external /usr/bin/printf");
        CatalogFrames frames(posixRoot, posixCamera, false, std::nullopt);
        QSet<QByteArray> found;
        found.reserve(kFileCount);
        require(frames.feed(out, [&](FileObservation f) { found.insert(f.path); }) &&
                frames.complete() && frames.omitted == 0 && found == expected,
                "single 2,100-arg invocation decoded all 2,100 files without omission");
        std::printf("large_batch_scan single-2100: files=%lld, frames=%lld, maxExpected=%lld, maxStatBytes=%lld, extPrintf=%lld\n",
                    static_cast<long long>(found.size()), static_cast<long long>(st.frameCount),
                    static_cast<long long>(st.maxExpected), static_cast<long long>(st.maxStatBytes),
                    static_cast<long long>(extCalls));
    }

    // Test both libraryScanCommand (recursive) and libraryFolderCommand (single folder)
    // across all 2,100 files through mksh-sim (external /usr/bin/printf + 128 KiB arg cap).
    for (const bool folderOnly : {false, true}) {
        const QByteArray logPosix = posixBase + (folderOnly ? "/printf-folder.log" : "/printf-library.log");
        const QString logHost = dir.path() + (folderOnly ? "/printf-folder.log" : "/printf-library.log");
        QFile::remove(logHost);
        QByteArray cmd = folderOnly ? libraryFolderCommand(posixCamera, stDev)
                                    : libraryScanCommand(posixRoot, std::nullopt);
        if (!folderOnly) cmd.replace("/proc/self/mountinfo", "/dev/null");
        const auto [rc, out, err] = runBash(cmd, posixShim, logPosix);
        if (rc != 0) std::fprintf(stderr, "largeBatchScan(%s) rc=%d err=%s\n",
                                  folderOnly ? "folder" : "library", rc, err.constData());
        require(rc == 0 && !err.contains("Argument list too long") && !err.contains("printf:"),
                "chunked 2,100-file scan succeeded under external /usr/bin/printf and 128 KiB arg cap");

        const auto st = inspectFrames(out);
        require(st.frameCount >= (kFileCount + 255) / 256 && st.maxExpected > 0 && st.maxExpected <= 256 && st.maxStatBytes < 32768,
                "every frame bounded to <=256 paths and <32 KiB stat payload (well below 128 KiB)");

        QFile logFile(logHost);
        require(logFile.open(QIODevice::ReadOnly), "read external /usr/bin/printf invocation log");
        const qsizetype extCalls = logFile.readAll().count('\n');
        require(extCalls == st.frameCount, "every emitted frame invoked external /usr/bin/printf");

        CatalogFrames frames(posixRoot, folderOnly ? posixCamera : posixRoot, !folderOnly, std::nullopt);
        QSet<QByteArray> found;
        found.reserve(kFileCount);
        for (qsizetype off = 0; off < out.size(); off += 4096) {
            require(frames.feed(out.mid(off, 4096), [&](FileObservation f) { found.insert(f.path); }),
                    "CatalogFrames decoded chunked large-batch stream");
        }
        require(frames.complete() && frames.omitted == 0 && found == expected,
                "all 2,100 files decoded with exact identities and zero omissions");
        std::printf("large_batch_scan %s: files=%lld, frames=%lld, maxExpected=%lld, maxStatBytes=%lld, extPrintf=%lld\n",
                    folderOnly ? "folder" : "library", static_cast<long long>(found.size()),
                    static_cast<long long>(st.frameCount), static_cast<long long>(st.maxExpected),
                    static_cast<long long>(st.maxStatBytes), static_cast<long long>(extCalls));
    }

    // Strict POSIX shell (/usr/bin/dash) verification of chunk boundaries (255, 256, 257, 512, 513)
    // and isolated per-chunk fallback when 1 file in chunk #2 of a 520-file batch vanishes.
    if (QFileInfo::exists(QFileInfo(bash).absolutePath() + "/dash.exe")) {
        const QByteArray &quotedScript = quotedBatchedStat;

        for (const int n : {255, 256, 257, 512, 513}) {
            const QByteArray cmd =
                "files=(" + quotePath(posixCamera) + "/*); "
                "sh -c " + quotedScript + " phoneshrink \"${files[@]:0:" + QByteArray::number(n) + "}\"";
            const auto [rc, out, err] = runBash(cmd, posixDash);
            if (rc != 0 || !err.isEmpty()) {
                std::fprintf(stderr, "dash boundary n=%d rc=%d err=%s\n", n, rc, err.constData());
            }
            require(rc == 0 && err.isEmpty(), "dash strict POSIX boundary scan succeeded");
            const auto st = inspectFrames(out);
            require(st.frameCount == (n + 255) / 256 && st.maxExpected == qMin(n, 256),
                    "dash exact chunk count and max batch size match 256-path chunking");
            CatalogFrames frames(posixRoot, posixCamera, false, std::nullopt);
            QSet<QByteArray> found;
            require(frames.feed(out, [&](FileObservation f) { found.insert(f.path); }) &&
                    frames.complete() && frames.omitted == 0 && found.size() == n,
                    "dash decoded exact boundary file count");
            for (const auto &p : found) require(expected.contains(p), "dash boundary file belongs to fixture");
        }

        // 520 files across 3 chunks (256 + 256 + 8), with index 300 (in chunk #2) missing:
        // chunks #1 and #3 must stay batched while chunk #2 falls back to per-file stat.
        const QByteArray missingPath = posixCamera + "/IMG_VANISHED_300.jpg";
        const QByteArray fallbackCmd =
            "files=(" + quotePath(posixCamera) + "/*); "
            "batch=(\"${files[@]:0:300}\" " + quotePath(missingPath) + " \"${files[@]:301:219}\"); "
            "sh -c " + quotedScript + " phoneshrink \"${batch[@]}\"";
        const auto [rc, out, err] = runBash(fallbackCmd, posixDash);
        if (rc != 0) std::fprintf(stderr, "dash fallback rc=%d err=%s\n", rc, err.constData());
        require(rc == 0, "dash per-chunk fallback with 1 vanished file still exits 0");
        const auto st = inspectFrames(out);
        require(st.frameCount == 258 && st.maxExpected == 256 && st.singleFrames == 256,
                "only the affected 256-file chunk falls back to single-item frames (1+256+1=258 frames)");
        CatalogFrames frames(posixRoot, posixCamera, false, std::nullopt);
        QSet<QByteArray> found;
        require(frames.feed(out, [&](FileObservation f) { found.insert(f.path); }) &&
                frames.complete() && frames.omitted == 1 && found.size() == 519 && !found.contains(missingPath),
                "all 519 surviving files recovered and only the 1 vanished file omitted");
        for (const auto &p : found) require(expected.contains(p), "dash fallback file belongs to fixture");
        std::puts("large_batch_scan dash_posix: boundaries={255,256,257,512,513} OK, missing_in_chunk2=519/520 (frames=258)");
    }
}

static void stderrDisconnect() {
    QTemporaryDir dir(QDir::currentPath() + "/s05-stderr-XXXXXX");
    const auto paths = fixturePaths(dir);
    {
        QEventLoop loop;
        std::optional<ToolResult> result;
        new Command(&loop, paths, QProcessEnvironment::systemEnvironment(), paths.adb, {"--stderr-disconnect"}, 5000,
            [&](ToolResult r) { result = std::move(r); loop.quit(); });
        loop.exec();
        require(result && !result->ok() && result->code == 1, "disconnect fixture exited non-zero");
        require(result->err.size() <= 16 * 1024 + 1, "stderr stayed within bounded buffer");
        require(result->err.contains("Permission denied"), "head stderr preserved");
        const auto diag = shellDiagnostics(result->err);
        require(adbLinkLost(diag), "trailing adb: error: closed after >16 KiB stderr must be detected as link lost");
    }
    {
        QEventLoop loop;
        std::optional<ToolResult> result;
        new Command(&loop, paths, QProcessEnvironment::systemEnvironment(), paths.adb, {"--stderr-short"}, 5000,
            [&](ToolResult r) { result = std::move(r); loop.quit(); });
        loop.exec();
        require(result && !result->ok() && result->err.size() == 14 * 1024,
                "stderr below 16 KiB cap must remain lossless");
    }
}
};

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    const auto mode = args.value(1);
    if (mode == "--wait") Sleep(1650);
    else if (mode == "--stderr-disconnect") {
        const QByteArray line = "find: /storage/emulated/0/Restricted/dir: Permission denied\r\n";
        for (int i = 0; i < 400; ++i) std::fwrite(line.constData(), 1, size_t(line.size()), stderr);
        std::fputs("adb: error: closed\r\n", stderr);
        std::fflush(stderr);
        return 1;
    } else if (mode == "--stderr-short") {
        const QByteArray payload(14 * 1024, 'e');
        std::fwrite(payload.constData(), 1, size_t(payload.size()), stderr);
        std::fflush(stderr);
        return 1;
    } else if (mode == "--output") {
        for (int i = 0; i < 128; ++i) emitBytes(QByteArray(65536, 'a'));
        if (args.value(2) == "over") emitBytes("a");
    } else if (mode == "-L" && args.size() == 5 && args.value(3) == "server" && args.value(4) == "nodaemon") {
        if (!args.value(2).startsWith("tcp:localhost:")) return 91;
        if (const auto crash = qgetenv("PS_S05_CRASH_STDERR"); !crash.isEmpty()) {
            std::fwrite(crash.constData(), 1, size_t(crash.size()), stderr);
            std::fflush(stderr);
            return 1;
        }
        WSADATA wsa{};
        const int port = args.value(2).mid(14).toInt();
        if (port < 1024 || port > 65535 || port == 5037 || WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 92;
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in ep{};
        ep.sin_family = AF_INET;
        ep.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ep.sin_port = htons(u_short(port));
        if (s == INVALID_SOCKET || bind(s, reinterpret_cast<sockaddr *>(&ep), sizeof(ep)) != 0 || listen(s, 4) != 0) return 93;
        Sleep(INFINITE);
    } else if (mode == "-L" && args.size() == 5 && args.value(3) == "devices" && args.value(4) == "-l") {
        if (!args.value(2).startsWith("tcp:localhost:")) return 91;
        if (const auto counterPath = qEnvironmentVariable("PS_S05_POLL_SCRIPT"); !counterPath.isEmpty()) {
            int n = 0;
            { QFile rf(counterPath); if (rf.open(QIODevice::ReadOnly)) n = rf.readAll().trimmed().toInt(); }
            ++n;
            { QFile wf(counterPath); if (wf.open(QIODevice::WriteOnly | QIODevice::Truncate)) wf.write(QByteArray::number(n)); }
            if (n == 2 || n == 3 || n >= 5) { std::fputs("adb: error: transient poll failure\n", stderr); return 1; }
        }
        std::puts("List of devices attached");
        return 0;
    } else if (mode == "-L" && args.size() == 9 && args.value(5) == "shell" && args.value(6) == "-T" && args.value(7) == "-n") {
        if (!args.value(2).startsWith("tcp:localhost:")) return 91;
        const QString script = args.value(8);
        if (script.startsWith("stat -c %s ")) {
            const int q1 = script.indexOf('\''), q2 = script.indexOf('\'', q1 + 1);
            if (q1 >= 0 && q2 > q1) {
                const QString remote = script.mid(q1 + 1, q2 - q1 - 1);
                const QString leaf = remote.section('/', -1);
                const HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(leaf.utf16()), FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
                if (h != INVALID_HANDLE_VALUE) {
                    LARGE_INTEGER sz{};
                    if (GetFileSizeEx(h, &sz) && sz.QuadPart >= 0) std::printf("%lld\n", static_cast<long long>(sz.QuadPart));
                    CloseHandle(h);
                }
            }
            return 0;
        }
        return 2;
    } else if (mode == "-L" && args.size() == 7 && args.value(5) == "exec-out" && args.value(6) == "r622-exec-out-binary") {
        if (!args.value(2).startsWith("tcp:localhost:")) return 91;
        emitBytes(QByteArray("\x00\x0a\x0d\x1a\xff\x0a", 6) + QByteArray(kThumbnailReadTrailer.data(), kThumbnailReadTrailer.size()));
        return 0;
    } else if (mode == "-L" && args.size() == 9 && args.value(5) == "push" && args.value(6) == "-Z") {
        if (!args.value(2).startsWith("tcp:localhost:")) return 91;
        return TestAccess<S05AdbTag>::pushClient(args.value(7), args.value(8));
    } else if (mode == "-L" && args.size() >= 9 && args.value(5) == "pull") {
        if (!args.value(2).startsWith("tcp:localhost:")) return 91;
        const bool keepAttr = args.value(6) == "-a";
        const int opt = keepAttr ? 7 : 6;
        if (args.value(opt) != "-Z" || args.size() != opt + 3) return 93;
        const QString remote = args.value(opt + 1), target = args.last();
        if (QDir::toNativeSeparators(target).size() >= MAX_PATH - 1) return 94;
        QFile out(target);
        if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 95;
        const QByteArray payload = TestAccess<S05AdbTag>::syntheticPullPayload();
        if (remote.contains("long-cancel.bin") || remote.contains("long-stalled.bin")) {
            out.write(payload.left(4096)); out.flush();
            for (int i = 0; i < 60; ++i) {
                if (remote.contains("long-stalled.bin")) { std::fputs("synthetic stalled stderr noise\n", stderr); std::fflush(stderr); }
                Sleep(100);
            }
            return 0;
        }
        if (remote.contains("long-full.bin")) {
            const qsizetype step = (payload.size() + 5) / 6;
            for (qsizetype at = 0; at < payload.size(); at += step) {
                if (out.write(payload.sliced(at, qMin(step, payload.size() - at))) <= 0 || !out.flush()) return 95;
                if (at + step < payload.size()) Sleep(180);
            }
            out.close();
            return 0;
        }
        if (out.write(payload) != payload.size()) return 95;
        out.close();
        return 0;
    } else if (mode == "peers") TestAccess<S05AdbTag>::peers();
    else if (mode == "pull_idle") TestAccess<S05AdbTag>::pullIdle();
    else if (mode == "r622_adb_stream") TestAccess<S05AdbTag>::stagingStream();
    else if (mode == "thumbnail") TestAccess<S05AdbTag>::thumbnail(args.value(2));
    else if (mode == "filetime") TestAccess<S05AdbTag>::filetime();
    else if (mode == "output_limit") TestAccess<S05AdbTag>::outputLimit();
    else if (mode == "start_failure") TestAccess<S05AdbTag>::startFailure();
    else if (mode == "stderr_disconnect") TestAccess<S05AdbTag>::stderrDisconnect();
    else if (mode == "long_pull") TestAccess<S05AdbTag>::longPull();
    else if (mode == "dotfile_scan") TestAccess<S05AdbTag>::dotfileScan(args.value(2));
    else if (mode == "large_batch_scan") TestAccess<S05AdbTag>::largeBatchScan(args.value(2));
    else return 2;
    return 0;
}
