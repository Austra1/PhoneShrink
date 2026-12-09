#include "common/test_access.h"
#include "device/adb.h"
#include "device/protocol.h"
#include "media/media.h"
#include "mtp/library.h"
#include "mtp/transaction.h"
#include "queue/nonroot_replace.h"
#include "queue/queue.h"
#include "queue/source.h"
#include "runtime/layout.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QThread>
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <memory>
#include <stdexcept>

namespace {
using namespace phoneshrink;
namespace q = phoneshrink::queue;
namespace m = phoneshrink::mtp;

void check(bool ok, const QString &why) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", why.toUtf8().constData());
        throw std::runtime_error(why.toStdString());
    }
}

bool until(const std::function<bool()> &pred, int ms = 12000) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (pred()) return true;
        QThread::msleep(5);
    }
    return pred();
}

void writeFile(const QString &path, const QByteArray &data) {
    QFile f(path);
    check(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(data) == data.size(),
          "write file " + path);
}

QByteArray readFile(const QString &path) {
    QFile f(path);
    check(f.open(QIODevice::ReadOnly), "read file " + path);
    return f.readAll();
}

QString toPosixPath(const QString &winPath, const QString &bash) {
    QProcess p;
    p.setWorkingDirectory(winPath);
    p.start(bash, {"--noprofile", "--norc", "-c", "pwd -P"});
    check(p.waitForStarted(5000) && p.waitForFinished(5000) && p.exitCode() == 0,
          "resolve posix path for " + winPath);
    return QString::fromUtf8(p.readAllStandardOutput().trimmed());
}

FileObservation makeObs(const QByteArray &root, const QByteArray &relPath, quint64 bytes = 4096) {
    return FileObservation{
        root,
        root + "/" + relPath,
        bytes,
        100,
        200,
        1714567596,
        "2024-05-01 12:46:36.000000000 +0000",
        false,
    };
}

// Self-invoked fake adb executable for testing NonRootReplace::publishCopy & check scripts.
int runFakeAdb(const QStringList &args) {
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    const QString bash = qEnvironmentVariable("PS_UNIV_BASH");
    const QString storageWin = qEnvironmentVariable("PS_UNIV_STORAGE_WIN");
    const QString storagePosix = qEnvironmentVariable("PS_UNIV_STORAGE_POSIX");
    const QString tmpWin = qEnvironmentVariable("PS_UNIV_TMP_WIN");
    const QString tmpPosix = qEnvironmentVariable("PS_UNIV_TMP_POSIX");
    const QString sdkVal = qEnvironmentVariable("PS_UNIV_SDK", "34");
    const QString abiList = qEnvironmentVariable("PS_UNIV_ABILIST", "arm64-v8a,armeabi-v7a");
    const QString abiSingle = qEnvironmentVariable("PS_UNIV_ABI", "arm64-v8a");
    const QString uidMode = qEnvironmentVariable("PS_UNIV_UID", "2000");
    const QString retireEacces = qEnvironmentVariable("PS_UNIV_RETIRE_EACCES", "0");
    const QString broadcastLog = qEnvironmentVariable("PS_UNIV_BCAST_LOG");
    if (bash.isEmpty() || storagePosix.isEmpty() || tmpPosix.isEmpty() || tmpWin.isEmpty()) return 90;

    if (args.size() >= 8 && args[4] == "push" && args[5] == "-Z") {
        if (args[0] != "-L" || !args[1].startsWith("tcp:localhost:")) return 91;
        const QString localPath = args[6], remotePath = args[7];
        if (!remotePath.startsWith("/data/local/tmp/")) return 91;
        QFile in(localPath);
        if (!in.open(QIODevice::ReadOnly)) return 93;
        const QByteArray payload = in.readAll();
        const QString dstPath = tmpWin + remotePath.mid(15);
        QFile out(dstPath);
        if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate) || out.write(payload) != payload.size() || !out.flush()) return 93;
        return 0;
    }
    const int shellAt = args.indexOf("shell");
    if (shellAt < 0 || shellAt + 1 >= args.size()) return 92;
    QByteArray script = args.last().toUtf8();
    if (script.startsWith("su ")) {
        std::fprintf(stderr, "unexpected su invocation in non-root copy test\n");
        return 99;
    }

    if (script.startsWith("am broadcast")) {
        if (!broadcastLog.isEmpty()) {
            QFile log(broadcastLog);
            if (log.open(QIODevice::WriteOnly | QIODevice::Append)) {
                log.write(script);
                log.write("\n");
            }
        }
        std::puts("Broadcast completed");
        return 0;
    }
    if (script.contains("am broadcast")) {
        const QByteArray bcastPath = QDir::fromNativeSeparators(broadcastLog).toUtf8();
        const QByteArray amShim =
            "am() {\n"
            "  if [ -n " + quotePath(bcastPath) + " ]; then printf 'am %s\\n' \"$*\" >> " + quotePath(bcastPath) + "; fi\n"
            "  echo 'Broadcast completed'\n"
            "  return 0\n"
            "}\n";
        script.prepend(amShim);
    }

    // Rewrite Android paths to isolated MSYS directories.
    script.replace("'/storage/emulated/0/", "'" + storagePosix.toUtf8() + "/");
    script.replace("'/storage/emulated/0'", "'" + storagePosix.toUtf8() + "'");
    script.replace("'/storage/self/primary/", "'" + storagePosix.toUtf8() + "/");
    script.replace("'/storage/self/primary'", "'" + storagePosix.toUtf8() + "'");
    script.replace("'/data/local/tmp/", "'" + tmpPosix.toUtf8() + "/");
    script.replace("/data/local/tmp", tmpPosix.toUtf8());

    // Emulate `exec ./replace copy ...` and `exec ./replace retire ...`
    // in bash so we exercise the full production NonRootReplace shell orchestration on Windows!
    const QByteArray copyShim =
        "phoneshrink_fake_replace() {\n"
        "  mode=\"$1\"; src=\"$2\"; orig_sha=\"$3\"; orig_bytes=\"$4\"; new_sha=\"$5\"; new_bytes=\"$6\"; leaf=\"$7\"; new_id=\"$8\"\n"
        "  dir=$(dirname \"$src\")\n"
        "  dst=\"$dir/$leaf\"\n"
        "  if [ \"$mode\" = copy ]; then\n"
        "    entries=$(ls -1A \"$dir\") || exit 42\n"
        "    printf '%s\\n' \"$entries\" | awk -v n=\"$leaf\" 'BEGIN{nl=tolower(n)} tolower($0)==nl { exit 46 }'\n"
        "    [ $? -eq 46 ] && exit 46\n"
        "    [ ! -e \"$dst\" ] && [ ! -L \"$dst\" ] || exit 46\n"
        "    [ \"$(stat -c %s \"$src\")\" = \"$orig_bytes\" ] || exit 47\n"
        "    [ \"$(sha \"$src\")\" = \"$orig_sha\" ] || exit 47\n"
        "    [ \"$(stat -c %s ./upload)\" = \"$new_bytes\" ] || exit 48\n"
        "    [ \"$(sha ./upload)\" = \"$new_sha\" ] || exit 48\n"
        "    cp ./upload \"$dst\" || exit 42\n"
        "    printf 'COPIED %s\\n' \"$(stat -c '%d:%i' \"$dst\")\"\n"
        "    exit 0\n"
        "  elif [ \"$mode\" = retire ]; then\n"
        "    [ -f \"$dst\" ] && [ ! -L \"$dst\" ] || exit 48\n"
        "    [ \"$(stat -c '%d:%i' \"$dst\")\" = \"$new_id\" ] || exit 48\n"
        "    [ \"$(stat -c %s \"$dst\")\" = \"$new_bytes\" ] || exit 48\n"
        "    [ \"$(sha \"$dst\")\" = \"$new_sha\" ] || exit 48\n"
        "    if [ ! -e \"$src\" ] && [ ! -L \"$src\" ]; then\n"
        "      echo RETIRED\n"
        "      exit 0\n"
        "    fi\n"
        "    [ -f \"$src\" ] && [ ! -L \"$src\" ] || exit 47\n"
        "    [ \"$(stat -c %s \"$src\")\" = \"$orig_bytes\" ] || exit 47\n"
        "    [ \"$(sha \"$src\")\" = \"$orig_sha\" ] || exit 47\n"
        "    if [ " + quotePath(retireEacces.toUtf8()) + " = 1 ]; then exit 13; fi\n"
        "    rm \"$src\" || exit 13\n"
        "    echo RETIRED\n"
        "    exit 0\n"
        "  fi\n"
        "  exit 41\n"
        "}\n";

    // Substitute Android-only checks (PATH, uid, getprop, df, ./replace copy)
    const QByteArray envShim =
        "export PATH=/usr/bin LC_ALL=C\n" +
        copyShim +
        "getprop() {\n"
        "  case \"$1\" in\n"
        "    ro.product.cpu.abilist) echo " + quotePath(abiList.toUtf8()) + ";;\n"
        "    ro.product.cpu.abi) echo " + quotePath(abiSingle.toUtf8()) + ";;\n"
        "    ro.build.version.sdk) echo " + quotePath(sdkVal.toUtf8()) + ";;\n"
        "    *) echo '';;\n"
        "  esac\n"
        "}\n"
        "df() { echo 'fs 9999999 0 9999999 0% /data/local/tmp'; }\n";

    script.replace("export PATH=/system/bin LC_ALL=C", envShim);
    script.replace("export PATH=/system/bin", envShim);
    if (uidMode == "0") {
        script.replace("= 0 ]", "= \"$(id -u)\" ]");
    } else {
        script.replace("= 2000 ]", "= \"$(id -u)\" ]");
    }
    script.replace("exec ./replace copy ", "phoneshrink_fake_replace copy ");
    script.replace("exec ./replace retire ", "phoneshrink_fake_replace retire ");

    // Handle uploadStream stdin forwarding (when `shell -T` without `-n` is used)
    const bool hasStdin = !args.contains("-n");
    QByteArray stdinBytes;
    if (hasStdin) {
        QFile in;
        if (in.open(stdin, QIODevice::ReadOnly)) stdinBytes = in.readAll();
    }

    QProcess p;
    p.setWorkingDirectory(storageWin);
    p.setProcessChannelMode(QProcess::ForwardedChannels);
    const QString scriptFile = storageWin + "/.fake-adb-cmd.sh";
    {
        QFile f(scriptFile);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(script) != script.size()) return 93;
    }
    p.start(bash, {"--noprofile", "--norc", scriptFile});
    if (!p.waitForStarted(5000)) return 94;
    if (!stdinBytes.isEmpty()) p.write(stdinBytes);
    p.closeWriteChannel();
    const bool finished = p.waitForFinished(15000);
    QFile::remove(scriptFile);
    return finished && p.exitStatus() == QProcess::NormalExit ? p.exitCode() : 95;
}

void testUniversalAdbEligibility() {
    const QList<QString> models{"Pixel 8", "Galaxy S24 Ultra", "Xiaomi 14", "OPPO Find X7", ""};
    for (const auto &model : models) {
        DeviceRef dev{"sess-1", "SER-" + model.toUtf8() + "-01", 1, Connection::Ready, model};
        check(q::phoneDevice(dev), "phoneDevice accepts arbitrary Android model: " + model);

        for (const QByteArray &root : {
                 QByteArray("/storage/emulated/0"),
                 QByteArray("/storage/emulated/10"),
                 QByteArray("/storage/self/primary"),
                 QByteArray("/storage/1A2B-3C4D"),
                 QByteArray("/storage/12345678-1234-1234-1234-123456789abc"),
             }) {
            const auto mp4 = makeObs(root, "DCIM/Camera/clip.mp4");
            const auto jpg = makeObs(root, "DCIM/Camera/photo.jpg");
            const auto png = makeObs(root, "Pictures/screen.png");
            const auto webp = makeObs(root, "Pictures/web.webp");
            const auto tiff = makeObs(root, "Pictures/raw.tiff");
            const auto androidMediaMp4 = makeObs(root, "Android/media/com.whatsapp/clip.mp4");
            const auto androidMediaJpg = makeObs(root, "Android/media/com.whatsapp/photo.jpg");
            const auto androidData = makeObs(root, "Android/data/a/clip.mp4");
            const auto androidObb = makeObs(root, "Android/obb/a/clip.mp4");
            const auto androidSandbox = makeObs(root, "Android/sandbox/a/clip.mp4");
            const auto hiddenDir = makeObs(root, ".thumbnails/clip.mp4");
            const auto rootFile = makeObs(root, "top.mp4");

            check(q::phoneCandidate(dev, mp4) && q::phoneCandidate(dev, androidMediaMp4),
                  "phoneCandidate accepts " + QString::fromUtf8(mp4.path) + " and Android/media");
            check(q::phoneImageCandidate(dev, jpg) && q::phoneImageCandidate(dev, png) &&
                      q::phoneImageCandidate(dev, webp) && q::phoneImageCandidate(dev, tiff) &&
                      q::phoneImageCandidate(dev, androidMediaJpg),
                  "phoneImageCandidate accepts supported image formats and Android/media on " + QString::fromUtf8(root));
            check(!q::phoneImageCandidate(dev, mp4),
                  "phoneImageCandidate rejects video mp4");
            check(q::publicStorageSource(mp4) && q::publicStorageSource(jpg) &&
                      q::publicStorageSource(androidMediaMp4) && q::publicStorageSource(androidMediaJpg),
                  "publicStorageSource accepts " + QString::fromUtf8(root) + " and Android/media");
            for (const auto &blocked : {androidData, androidObb, androidSandbox}) {
                check(!q::phoneCandidate(dev, blocked) && !q::phoneImageCandidate(dev, blocked) &&
                          !q::publicStorageSource(blocked),
                      "Android/data|obb|sandbox is always rejected");
            }
            check(!q::phoneCandidate(dev, hiddenDir) && !q::publicStorageSource(hiddenDir),
                  "hidden dot segment is always rejected");
            check(q::publicStorageSource(rootFile), "publicStorageSource accepts valid public storage file");
        }
    }

    DeviceRef offline{"sess-1", "SER-OFF", 1, Connection::Offline, "Pixel 8"};
    DeviceRef unauth{"sess-1", "SER-UNAUTH", 1, Connection::Unauthorized, "Pixel 8"};
    DeviceRef noSerial{"sess-1", {}, 1, Connection::Ready, "Pixel 8"};
    check(!q::phoneDevice(offline) && !q::phoneDevice(unauth) && !q::phoneDevice(noSerial),
          "offline/unauthorized/empty-serial devices are rejected");

    const auto badRoot = makeObs("/data/local/tmp", "sub/clip.mp4");
    const auto sdcardAlias = makeObs("/sdcard", "DCIM/clip.mp4");
    DeviceRef pixel{"sess-1", "PIXEL8-SER", 1, Connection::Ready, "Pixel 8"};
    check(!q::phoneCandidate(pixel, badRoot) && !q::phoneCandidate(pixel, sdcardAlias) &&
              !q::publicStorageSource(badRoot) && !q::publicStorageSource(sdcardAlias),
          "non-canonical /data/local/tmp and /sdcard roots are rejected");

    std::puts("universal ADB eligibility checks: PASS");
}

void testUniversalPhoneSource(const QString &base) {
    RunPaths paths = RunPaths::locate();
    paths.work = base + "/source-policy";
    check(QDir().mkpath(paths.work + "/runtime"), "mkpath source-policy");

    DeviceRef pixel{"sess-p8", "PIXEL8-SERIAL", 1, Connection::Ready, "Pixel 8"};
    DeviceRef galaxy{"sess-p8", "GALAXY-SERIAL", 2, Connection::Ready, "Galaxy S24"};
    AdbService adb(paths);
    TestAccess<>::seedAdb(adb, pixel.sessionId);
    adb.devices = {pixel, galaxy};

    const auto emu0Jpg = makeObs("/storage/emulated/0", "DCIM/Camera/a.jpg");
    const auto emu0Png = makeObs("/storage/emulated/0", "Pictures/b.png");
    const auto emu0Webp = makeObs("/storage/emulated/0", "Pictures/c.webp");
    const auto emu10Mp4 = makeObs("/storage/emulated/10", "Movies/work.mp4");
    const auto sdJpg = makeObs("/storage/1A2B-3C4D", "DCIM/sd.jpg");
    const auto sdMp4 = makeObs("/storage/1A2B-3C4D", "Movies/sd.mp4");

    // 1. Default universal ReadWrite PhoneSource
    q::PhoneSource universal(adb, q::PhoneSource::Access::ReadWrite);
    check(universal.supportsReplace(), "universal ReadWrite supports unified non-root replace");
    check(universal.imageWriteAccepted(pixel, emu0Jpg, image::Format::Jpeg) &&
              universal.imageWriteAccepted(pixel, emu0Png, image::Format::Png) &&
              universal.imageWriteAccepted(pixel, emu0Webp, image::Format::WebP) &&
              universal.imageWriteAccepted(galaxy, sdJpg, image::Format::Jpeg),
          "F1: universal PhoneSource accepts same-format jpg/png/webp replace on arbitrary models and SD card");
    check(!universal.imageWriteAccepted(pixel, emu0Jpg, image::Format::WebP) &&
              !universal.imageWriteAccepted(pixel, emu0Png, image::Format::Jpeg),
          "universal PhoneSource rejects cross-format imageWriteAccepted");

    // Non-root PhoneCopy (retire=false) works across internal & SD card for all supported formats
    for (const QString ext : {".mp4", ".jpg", ".jpeg", ".png", ".webp", ".JPG", ".PNG"}) {
        check(universal.placementIssue(pixel, emu0Jpg, ext, false).isEmpty(),
              "universal PhoneCopy accepts " + ext + " on emulated/0");
        check(universal.placementIssue(galaxy, sdMp4, ext, false).isEmpty(),
              "universal PhoneCopy accepts " + ext + " on SD card");
    }
    check(!universal.placementIssue(pixel, emu0Jpg, ".tiff", false).isEmpty() &&
              !universal.placementIssue(pixel, emu0Jpg, ".gif", false).isEmpty(),
          "universal PhoneCopy rejects unsupported extensions (.tiff, .gif)");

    // Cross-extension replace (retire=true) works on emulated internal storage (/storage/emulated/<N>, /storage/self/primary)
    // and on SD cards for Non-Root (while Queue::destinationIssue enforces emulated-only for Root!).
    const auto selfPrimaryAvi = makeObs("/storage/self/primary", "Movies/clip.avi");
    check(universal.placementIssue(pixel, emu0Png, ".webp", true).isEmpty() &&
              universal.placementIssue(pixel, emu10Mp4, ".mp4", true).isEmpty() &&
              universal.placementIssue(pixel, selfPrimaryAvi, ".mp4", true).isEmpty() &&
              universal.placementIssue(galaxy, sdJpg, ".webp", true).isEmpty(),
          "universal PhoneSource permits cross-extension placement on internal, self/primary and SD card");

    // Verify Queue::destinationIssue rules for unified PhoneReplace & PhoneCopy:
    {
        media::Tools tools{};
        tools.workspace = paths.work + "/q-policy";
        check(QDir().mkpath(tools.workspace), "mkpath q-policy");
        q::Queue queue(tools.workspace, tools, universal);

        const auto emu0Avi = makeObs("/storage/emulated/0", "Movies/old.avi");
        const auto sdAvi = makeObs("/storage/1A2B-3C4D", "Movies/sd.avi");
        const auto emu0Heic = makeObs("/storage/emulated/0", "DCIM/photo.heic");
        const auto emu0Raw = makeObs("/storage/emulated/0", "DCIM/sensor.dng");

        q::Job aviJob; aviJob.device = pixel; aviJob.source = emu0Avi;
        check(queue.destinationIssue(aviJob, q::OutputMode::PhoneReplace).isEmpty() &&
                  queue.destinationIssue(aviJob, q::OutputMode::PhoneCopy).isEmpty(),
              "non-MP4 (.avi) video accepts PhoneReplace and PhoneCopy on internal storage");

        q::Job selfAviJob; selfAviJob.device = pixel; selfAviJob.source = selfPrimaryAvi;
        check(queue.destinationIssue(selfAviJob, q::OutputMode::PhoneReplace).isEmpty(),
              "/storage/self/primary accepts PhoneReplace cross-extension replace");

        q::Job sdAviJob; sdAviJob.device = galaxy; sdAviJob.source = sdAvi;
        check(queue.destinationIssue(sdAviJob, q::OutputMode::PhoneReplace).isEmpty(),
              "SD card cross-extension video allows unified non-root PhoneReplace");

        q::Job pngToWebp; pngToWebp.kind = MediaKind::Image; pngToWebp.device = pixel; pngToWebp.source = emu0Png;
        pngToWebp.plan = QJsonObject{{"ruleVersion", 2}, {"format", "PNG"}, {"output", "WebP"}};
        check(queue.destinationIssue(pngToWebp, q::OutputMode::PhoneReplace).isEmpty(),
              "static photo cross-extension (PNG -> WebP) accepts PhoneReplace");

        q::Job heicToJpg; heicToJpg.kind = MediaKind::Image; heicToJpg.device = pixel; heicToJpg.source = emu0Heic;
        heicToJpg.plan = QJsonObject{{"ruleVersion", 2}, {"format", "HEIF"}, {"output", "JPEG"}};
        check(queue.destinationIssue(heicToJpg, q::OutputMode::PhoneReplace).isEmpty(),
              "static photo cross-extension (HEIC -> JPEG) accepts PhoneReplace");

        q::Job webpToPng; webpToPng.kind = MediaKind::Image; webpToPng.device = pixel; webpToPng.source = emu0Webp;
        webpToPng.plan = QJsonObject{{"ruleVersion", 2}, {"format", "WebP"}, {"output", "PNG"}};
        check(queue.destinationIssue(webpToPng, q::OutputMode::PhoneReplace).isEmpty(),
              "static photo cross-extension (WebP -> PNG) accepts PhoneReplace");

        q::Job sameWebp; sameWebp.kind = MediaKind::Image; sameWebp.device = pixel; sameWebp.source = emu0Webp;
        sameWebp.plan = QJsonObject{{"ruleVersion", 2}, {"format", "WebP"}, {"output", "WebP"}};
        check(queue.destinationIssue(sameWebp, q::OutputMode::PhoneReplace).isEmpty() &&
                  queue.destinationIssue(sameWebp, q::OutputMode::PhoneCopy).isEmpty(),
              "F1: same-extension WebP accepts both PhoneReplace and PhoneCopy");

        q::Job rawToPng; rawToPng.kind = MediaKind::Image; rawToPng.device = pixel; rawToPng.source = emu0Raw;
        rawToPng.plan = QJsonObject{{"ruleVersion", 2}, {"format", "DNG / RAW"}, {"output", "PNG"}};
        check(!queue.destinationIssue(rawToPng, q::OutputMode::PhoneReplace).isEmpty() &&
                  queue.destinationIssue(rawToPng, q::OutputMode::PhoneCopy).isEmpty(),
              "RAW sensor original cannot be replaced via PhoneReplace (only PhoneCopy)");
    }

    // 2. ReadOnly PhoneSource refuses all writes
    q::PhoneSource ro(adb, q::PhoneSource::Access::ReadOnly);
    check(!ro.supportsReplace() &&
              !ro.imageWriteAccepted(pixel, emu0Jpg, image::Format::Jpeg) &&
              !ro.placementIssue(pixel, emu0Jpg, ".webp", false).isEmpty(),
          "ReadOnly PhoneSource refuses all writes");

    std::puts("universal PhoneSource policy checks: PASS");
}

struct MockMtpDriver final : m::Driver {
    MtpDeviceRef pixel{{"PIX8-USB", "USB\\VID_18D1&PID_4EE1\\PIX8-USB", "Pixel 8"}, "sess-pix8", Connection::Ready};
    MtpDeviceRef legacy{{"LEG-USB", "USB\\VID_1234&PID_5678\\LEG-USB", "Legacy Phone"}, "sess-leg", Connection::Ready};

    QVector<MtpDeviceRef> inventory(const m::Ticket &) override { return {pixel, legacy}; }
    m::Inventory probeInventory(const m::Ticket &) override {
        m::Inventory inv;
        inv.devices = {pixel, legacy};
        inv.noInPlaceEditSessions.insert(legacy.sessionId);
        return inv;
    }
    void forget(const MtpDeviceRef &) override {}
    m::Status scan(const MtpDeviceRef &, const m::Ticket &, const std::function<void(m::Batch)> &) override {
        return {};
    }
    MtpSnapshot identify(const MtpDeviceRef &, const m::Entry &, const m::Ticket &) override { return {}; }
    MtpSnapshot rebind(const MtpOrigin &, const m::Ticket &) override { return {}; }
    void stream(const MtpDeviceRef &, const m::Entry *, const MtpSnapshot *, const m::Ticket &,
                const m::Chunk &) override {}
    QByteArray thumbnail(const MtpDeviceRef &, const m::Entry &, const m::Ticket &) override { return {}; }
    std::unique_ptr<m::Edit> openEdit(const MtpOrigin &, const m::Ticket &) override { return {}; }
};

void testUniversalMtpWriter() {
    MtpDeviceRef pixel{{"PIX8-USB", "USB\\VID_18D1&PID_4EE1\\PIX8-USB", "Pixel 8"}, "sess-pix8", Connection::Ready};
    MtpDeviceRef legacy{{"LEG-USB", "USB\\VID_1234&PID_5678\\LEG-USB", "Legacy Phone"}, "sess-leg", Connection::Ready};
    m::Library lib(nullptr, [] { return std::make_unique<MockMtpDriver>(); });
    bool refreshed = false;
    lib.refreshDevices([&](m::Status s) { refreshed = s.ok(); });
    check(until([&] { return refreshed && lib.current(pixel) && lib.current(legacy); }),
          "mock MTP inventory ready");

    check(lib.supportsInPlaceEdit(pixel) && !lib.supportsInPlaceEdit(legacy),
          "Library::supportsInPlaceEdit reflects driver probeInventory noInPlaceEditSessions");

    const QString mp4Fmt = "{B9820000-AE6C-4804-98BA-C57B46965FE7}";
    const QString jpgFmt = "{38010000-AE6C-4804-98BA-C57B46965FE7}";
    const QString pngFmt = "{380B0000-AE6C-4804-98BA-C57B46965FE7}";

    const MtpSnapshot mp4Snap{{"vol-1", "dir-dcim", "obj-1", QByteArray(16, '1'), QByteArray(16, 'p')},
                              "clip.mp4", "2026-01-01T00:00:00", mp4Fmt, 4096};
    const MtpSnapshot jpgSnap{{"vol-1", "dir-dcim", "obj-2", QByteArray(16, '2'), QByteArray(16, 'p')},
                              "photo.jpg", "2026-01-01T00:00:00", jpgFmt, 4096};
    const MtpSnapshot pngSnap{{"vol-1", "dir-dcim", "obj-3", QByteArray(16, '3'), QByteArray(16, 'p')},
                              "shot.png", "2026-01-01T00:00:00", pngFmt, 4096};
    const MtpSnapshot webpSnap{{"vol-1", "dir-dcim", "obj-4", QByteArray(16, '4'), QByteArray(16, 'p')},
                               "pic.webp", "2026-01-01T00:00:00", "{30000000-AE6C-4804-98BA-C57B46965FE7}", 4096};
    const MtpSnapshot rootSnap{{"vol-1", "vol-1", "obj-5", QByteArray(16, '5'), QByteArray(16, 'p')},
                               "root.mp4", "2026-01-01T00:00:00", mp4Fmt, 4096};
    const MtpSnapshot noAnchorSnap{{"vol-1", "dir-dcim", "obj-6", QByteArray(16, '6'), QByteArray{}},
                                   "clip2.mp4", "2026-01-01T00:00:00", mp4Fmt, 4096};

    // Universal MTP writer
    m::TransactionWriter univWriter(lib, true);

    // Pixel 8 supports Android MTP Edit opcodes -> in-place replace allowed for mp4/jpg/png, not webp
    check(univWriter.permitsBrowse(pixel, mp4Snap, MediaKind::Video) &&
              univWriter.accepts(pixel, mp4Snap, MediaKind::Video) &&
              univWriter.permitsBrowse(pixel, jpgSnap, MediaKind::Image) &&
              univWriter.accepts(pixel, jpgSnap, MediaKind::Image) &&
              univWriter.permitsBrowse(pixel, pngSnap, MediaKind::Image) &&
              univWriter.accepts(pixel, pngSnap, MediaKind::Image),
          "universal MTP writer allows in-place replace on Pixel 8 for mp4/jpg/png");
    check(!univWriter.permitsBrowse(pixel, webpSnap, MediaKind::Image) &&
              !univWriter.accepts(pixel, webpSnap, MediaKind::Image),
          "universal MTP writer rejects in-place replace for webp");

    // Legacy Phone lacks Android Edit opcodes -> in-place replace dynamically blocked,
    // while standard MTP PhoneCopy STILL works!
    check(!univWriter.permitsBrowse(legacy, mp4Snap, MediaKind::Video) &&
              !univWriter.accepts(legacy, mp4Snap, MediaKind::Video) &&
              !univWriter.permitsBrowse(legacy, jpgSnap, MediaKind::Image) &&
              !univWriter.accepts(legacy, jpgSnap, MediaKind::Image),
          "universal MTP writer blocks in-place replace on device without Android Edit opcodes");

    for (const QString ext : {".mp4", ".jpg", ".jpeg", ".png", ".webp"}) {
        check(univWriter.copyIssue({pixel, mp4Snap}, ext).isEmpty(),
              "universal MTP PhoneCopy accepts " + ext + " on Pixel 8");
        check(univWriter.copyIssue({legacy, mp4Snap}, ext).isEmpty(),
              "universal MTP PhoneCopy accepts " + ext + " even on device without Android Edit opcodes");
    }
    check(univWriter.permitsCopyBrowse({pixel, mp4Snap}) && univWriter.permitsCopyBrowse({legacy, mp4Snap}),
          "universal MTP permitsCopyBrowse accepts any subfolder");
    check(univWriter.permitsCopyBrowse({pixel, rootSnap}) &&
              univWriter.copyIssue({pixel, rootSnap}, ".mp4").isEmpty(),
          "universal MTP PhoneCopy accepts storage root directory");
    MtpSnapshot missingParentSnap = rootSnap;
    missingParentSnap.object.parentPuid.clear();
    check(!univWriter.permitsCopyBrowse({pixel, missingParentSnap}) &&
              !univWriter.copyIssue({pixel, missingParentSnap}, ".mp4").isEmpty(),
          "universal MTP PhoneCopy rejects empty parentPuid");
    check(univWriter.copyIssue({pixel, noAnchorSnap}, ".mp4").isEmpty(),
          "B04 pure-WPD MTP PhoneCopy does not require nativeParentPuid anchor");
    check(!univWriter.copyIssue({pixel, mp4Snap}, ".tiff").isEmpty(),
          "universal MTP PhoneCopy rejects unsupported extension .tiff");

    // Read-only MTP writer blocks all writes
    m::TransactionWriter strictWriter(lib, false);
    check(!strictWriter.permitsBrowse(pixel, mp4Snap, MediaKind::Video) &&
              !strictWriter.accepts(pixel, mp4Snap, MediaKind::Video) &&
              !strictWriter.copyIssue({pixel, mp4Snap}, ".mp4").isEmpty(),
          "read-only TransactionWriter blocks all writes");

    std::puts("universal MTP TransactionWriter & capability probe checks: PASS");
}

void testNonRootCopyAndSdkAbi(const QString &base, const QString &bash) {
    const QString storageWin = base + "/nr-storage";
    const QString tmpWin = base + "/nr-tmp";
    const QString workWin = base + "/nr-work";
    check(QDir().mkpath(storageWin + "/DCIM/Camera") && QDir().mkpath(tmpWin) &&
              QDir().mkpath(workWin + "/runtime") && QDir().mkpath(workWin + "/home") &&
              QDir().mkpath(workWin + "/tmp"),
          "create isolated non-root copy dirs");

    const QString storagePosix = toPosixPath(storageWin, bash);
    const QString tmpPosix = toPosixPath(tmpWin, bash);

    const QByteArray origData = "ORIGINAL-PIXEL8-MEDIA-CONTENT-1234567890-PADDING-BYTES\x1a\r\nTAIL-BYTES";
    const QByteArray newData = "COMPRESSED\x1a\r\nSMALLER\nCOPY";
    const QString origWin = storageWin + "/DCIM/Camera/IMG_001.jpg";
    const QString outWin = workWin + "/runtime/output.webp";
    const QString helperWin = workWin + "/runtime/fake-helper";
    writeFile(origWin, origData);
    writeFile(outWin, newData);
    writeFile(helperWin, "FAKE-ARM64\x1a\r\nHELPER-ELF\x00\x1a\nEND");

    // Read real stat & directory anchor via MSYS bash so directoryProbe matches!
    const auto statOut = [&](const QString &cmd) {
        QProcess p;
        p.setWorkingDirectory(storageWin);
        p.start(bash, {"--noprofile", "--norc", "-c", "export PATH=/usr/bin LC_ALL=C; " + cmd});
        check(p.waitForStarted(5000) && p.waitForFinished(5000) && p.exitCode() == 0, "stat cmd: " + cmd);
        return p.readAllStandardOutput().trimmed();
    };
    const auto stParts = statOut("stat -c '%s|%Y|%d|%i|%y' " + QString::fromUtf8(quotePath((storagePosix + "/DCIM/Camera/IMG_001.jpg").toUtf8()))).split('|');
    check(stParts.size() == 5, "5 stat fields for IMG_001.jpg");
    const auto dirAnchor = statOut("stat -c '%d:%i' " + QString::fromUtf8(quotePath((storagePosix + "/DCIM/Camera").toUtf8())));

    FileObservation obs{"/storage/emulated/0", "/storage/emulated/0/DCIM/Camera/IMG_001.jpg",
                        stParts[0].toULongLong(), stParts[2].toULongLong(), stParts[3].toULongLong(),
                        stParts[1].toLongLong(), stParts[4], false};

    DeviceRef pixel{"sess-p8", "PIXEL8-NR", 1, Connection::Ready, "Pixel 8"};
    RunPaths paths = RunPaths::locate();
    paths.work = workWin;
    paths.adb = QCoreApplication::applicationFilePath();

    media::Cancel noCancel{false};
    const auto origStamp = q::observe(origWin, noCancel).stamp;
    const auto assetStamp = q::observe(outWin, noCancel).stamp;
    check(origStamp.valid() && assetStamp.valid(), "stamps valid");

    const auto makeEnv = [&](const QString &sdk, const QString &abilist, const QString &abi, const QString &uid) {
        auto env = paths.environment();
        env.insert("PATH", qEnvironmentVariable("PATH"));
        env.insert("PS_UNIV_FAKE_ADB", "1");
        env.insert("PS_UNIV_BASH", bash);
        env.insert("PS_UNIV_STORAGE_WIN", storageWin);
        env.insert("PS_UNIV_STORAGE_POSIX", storagePosix);
        env.insert("PS_UNIV_TMP_WIN", tmpWin);
        env.insert("PS_UNIV_TMP_POSIX", tmpPosix);
        env.insert("PS_UNIV_SDK", sdk);
        env.insert("PS_UNIV_ABILIST", abilist);
        env.insert("PS_UNIV_ABI", abi);
        env.insert("PS_UNIV_UID", uid);
        return env;
    };

    const auto makeCopyJob = [&](const QString &targetLeaf) {
        q::Job j;
        j.id = q::freshId();
        j.attempt = q::freshId();
        j.kind = MediaKind::Image;
        j.plan = QJsonObject{{"format", "JPEG"}, {"output", "WebP"}, {"ruleVersion", 2}};
        j.device = pixel;
        j.source = obs;
        j.target = QString::fromUtf8(obs.path);
        j.original = origStamp;
        j.asset = assetStamp;
        j.mode = q::OutputMode::PhoneCopy;
        j.writePhase = 0;
        j.phoneTarget = q::PhoneTarget{targetLeaf, dirAnchor, {}, false};
        check(q::validPhoneTarget(j), "initial copy job satisfies validPhoneTarget");
        return j;
    };

    // Case A: Android 7 (SDK 25) rejected with exit 41 and noRemoteMutation=true
    {
        AdbService adb(paths);
        adb.devices = {pixel};

        { const auto _env = makeEnv("25", "arm64-v8a", "arm64-v8a", "2000"); TestAccess<>::seedAdb(adb, pixel.sessionId, &_env); }
        q::NonRootReplace runner(adb, helperWin);
        std::optional<q::PullResult> res;
        bool intentCalled = false;
        runner.publishCopy(
            makeCopyJob("IMG_001-sdk25.webp"), outWin,
            [](const QJsonObject &) { return true; },
            [&](q::PullResult r) { res = std::move(r); },
            {},
            [&] { intentCalled = true; return true; });
        check(until([&] { return res.has_value(); }), "sdk25 copy finished");
        check(!res->error.isEmpty() && res->error.contains("Android 8.0") && res->noRemoteMutation && !intentCalled,
              "SDK 25 is rejected cleanly before intent/mutation: " + res->error);
    }

    // Case B1: Unsupported ABI (riscv64) rejected with exit 41 and noRemoteMutation=true
    {
        AdbService adb(paths);
        adb.devices = {pixel};

        { const auto _env = makeEnv("34", "riscv64", "riscv64", "2000"); TestAccess<>::seedAdb(adb, pixel.sessionId, &_env); }
        q::NonRootReplace runner(adb, helperWin);
        std::optional<q::PullResult> res;
        runner.publishCopy(
            makeCopyJob("IMG_001-riscv.webp"), outWin,
            [](const QJsonObject &) { return true; },
            [&](q::PullResult r) { res = std::move(r); },
            {},
            [] { return true; });
        check(until([&] { return res.has_value(); }), "riscv64 copy finished");
        check(!res->error.isEmpty() && res->error.contains("arm64-v8a / armeabi-v7a / x86_64") && res->noRemoteMutation,
              "unsupported ABI (riscv64) is rejected cleanly before mutation: " + res->error);
    }

    // Case B2: Multi-arch helpers: 32-bit ARM (armeabi-v7a) and x86_64 devices NOW SUCCEED!
    for (const auto &[abi, leaf] : std::vector<std::pair<QString, QString>>{
             {"armeabi-v7a", "IMG_001-armv7a.webp"},
             {"x86_64", "IMG_001-x86_64.webp"},
         }) {
        AdbService adb(paths);
        adb.devices = {pixel};
        { const auto _env = makeEnv("34", abi, abi, "2000"); TestAccess<>::seedAdb(adb, pixel.sessionId, &_env); }
        q::NonRootReplace runner(adb, helperWin);
        std::optional<q::PullResult> res;
        runner.publishCopy(
            makeCopyJob(leaf), outWin,
            [](const QJsonObject &) { return true; },
            [&](q::PullResult r) { res = std::move(r); },
            {},
            [] { return true; });
        check(until([&] { return res.has_value(); }) && res->error.isEmpty() &&
                  res->adbResult.has_value() && res->adbResult->path.endsWith("/" + leaf.toUtf8()) &&
                  readFile(storageWin + "/DCIM/Camera/" + leaf) == newData,
              "F1 multi-arch helper succeeded for " + abi + ": " + (res ? res->error : QString{}));
    }

    // Case C: Case-insensitive collision (existing `img_001-col.WEBP`) aborts with exit 46 and preserves existing file!
    {
        writeFile(storageWin + "/DCIM/Camera/img_001-col.WEBP", "EXISTING-USER-FILE");
        AdbService adb(paths);
        adb.devices = {pixel};

        { const auto _env = makeEnv("34", "arm64-v8a,armeabi-v7a", "arm64-v8a", "2000"); TestAccess<>::seedAdb(adb, pixel.sessionId, &_env); }
        q::NonRootReplace runner(adb, helperWin);
        std::optional<q::PullResult> res;
        runner.publishCopy(
            makeCopyJob("IMG_001-col.webp"), outWin,
            [](const QJsonObject &) { return true; },
            [&](q::PullResult r) { res = std::move(r); },
            {},
            [] { return true; });
        check(until([&] { return res.has_value(); }), "collision copy finished");
        check(!res->error.isEmpty() && res->error.contains("已被占用") && res->noRemoteMutation &&
                  readFile(storageWin + "/DCIM/Camera/img_001-col.WEBP") == "EXISTING-USER-FILE",
              "case-insensitive collision refuses without overwriting existing file");
    }

    // Case D: Android 14 (SDK 34, uid=2000) & Android 15 (SDK 35, uid=0) full Non-Root PhoneCopy success!
    for (const auto &[sdk, uid, leaf] : std::vector<std::tuple<QString, QString, QString>>{
             {"34", "2000", "IMG_001-compressed.webp"},
             {"26", "0", "IMG_001-sdk26-uid0.webp"},
         }) {
        AdbService adb(paths);
        adb.devices = {pixel};

        { const auto _env = makeEnv(sdk, "arm64-v8a,armeabi-v7a", "arm64-v8a", uid); TestAccess<>::seedAdb(adb, pixel.sessionId, &_env); }
        q::NonRootReplace runner(adb, helperWin);
        auto j = makeCopyJob(leaf);
        QJsonObject savedReceipt;
        bool intentCalled = false;
        std::optional<q::PullResult> res;
        runner.publishCopy(
            j, outWin,
            [&](const QJsonObject &rcpt) { savedReceipt = rcpt; return true; },
            [&](q::PullResult r) { res = std::move(r); },
            {},
            [&] { intentCalled = true; return true; });
        check(until([&] { return res.has_value(); }), "non-root copy completed for sdk=" + sdk);
        check(res->error.isEmpty() && intentCalled && savedReceipt.value("verified").toBool() &&
                  !savedReceipt.value("inode").toString().isEmpty() &&
                  res->adbResult.has_value() && res->adbResult->bytes == quint64(newData.size()) &&
                  res->adbResult->path == QByteArray("/storage/emulated/0/DCIM/Camera/") + leaf.toUtf8() &&
                  res->galleryRefresh == q::GalleryRefresh::Requested &&
                  readFile(storageWin + "/DCIM/Camera/" + leaf) == newData &&
                  readFile(origWin) == origData &&
                  !QDir(tmpWin + "/phoneshrink-nr-" + j.attempt).exists(),
              "non-root PhoneCopy succeeded with adbResult for sdk=" + sdk + " uid=" + uid + ": " + res->error);

        // Verify persisted receipt satisfies Store's validPhoneTarget() contract (inode + verified)!
        j.writePhase = 2;
        j.phoneTarget->receipt = savedReceipt;
        check(q::validPhoneTarget(j), "persisted non-root PhoneCopy receipt satisfies validPhoneTarget()");

        // B05 Bug Fix #3: crash-recovery (writePhase=1, empty receipt) safely adopts an already-written
        // target whose size + SHA-256 match candidate, instead of failing with target collision!
        auto jCrashAdopt = makeCopyJob(leaf);
        jCrashAdopt.writePhase = 1;
        QJsonObject adoptedReceipt;
        std::optional<q::PullResult> adoptRes;
        runner.publishCopy(
            jCrashAdopt, outWin,
            [&](const QJsonObject &rcpt) { adoptedReceipt = rcpt; return true; },
            [&](q::PullResult r) { adoptRes = std::move(r); },
            {},
            [] { return true; });
        check(until([&] { return adoptRes.has_value(); }) && adoptRes->error.isEmpty() &&
                  adoptedReceipt.value("verified").toBool() && !adoptedReceipt.value("inode").toString().isEmpty(),
              "B05 crash-recovery adopts already-written matching file via ALREADY_WRITTEN: " + adoptRes->error);
    }

    // Case E: Non-Root cross-extension replace (retireSource=true) for AVI video AND PNG->WebP static photo!
    // Covers full copy -> readback -> retire -> dual MediaStore broadcast -> cleanup, crash/reboot resume
    // (NEED_HELPER re-staging), idempotent retire when old source already unlinked, EACCES exit 13 safety,
    // and verifyCopyOnly RETIRED_NEW_PRESENT.
    {
        const auto makeRetireJob = [&](MediaKind kind, const QByteArray &root, const QString &relOrig,
                                       const QString &targetLeaf, const QByteArray &origBytes,
                                       const QString &localOut, const QJsonObject &plan) {
            const QString origFile = storageWin + "/" + relOrig;
            writeFile(origFile, origBytes);
            const auto st = statOut("stat -c '%s|%Y|%d|%i|%y' " +
                QString::fromUtf8(quotePath((storagePosix + "/" + relOrig).toUtf8()))).split('|');
            check(st.size() == 5, "5 stat fields for " + relOrig);
            const auto relDir = relOrig.section('/', 0, -2);
            const auto anc = statOut("stat -c '%d:%i' " +
                QString::fromUtf8(quotePath((storagePosix + "/" + relDir).toUtf8())));
            FileObservation f{root, root + "/" + relOrig.toUtf8(),
                              st[0].toULongLong(), st[2].toULongLong(), st[3].toULongLong(),
                              st[1].toLongLong(), st[4], false};
            q::Job j;
            j.id = q::freshId();
            j.attempt = q::freshId();
            j.kind = kind;
            j.plan = plan;
            j.device = pixel;
            j.source = f;
            j.target = QString::fromUtf8(f.path);
            j.original = q::observe(origFile, noCancel).stamp;
            j.asset = q::observe(localOut, noCancel).stamp;
            j.mode = q::OutputMode::PhoneReplace;
            j.keep = true;
            j.writePhase = 0;
            j.phoneTarget = q::PhoneTarget{targetLeaf, anc, {}, true};
            check(q::validPhoneTarget(j), "initial non-root retire job satisfies validPhoneTarget");
            return j;
        };

        // E1: Video .avi -> .mp4 on /storage/self/primary (fresh start -> dual broadcast -> old .avi removed!)
        const QString mp4Out = workWin + "/runtime/clip.mp4";
        writeFile(mp4Out, "COMPRESSED-MP4-BYTES");
        const QString bcastLog = workWin + "/runtime/bcast.log";
        QFile::remove(bcastLog);
        {
            auto j = makeRetireJob(MediaKind::Video, "/storage/self/primary", "DCIM/Camera/movie.avi",
                                   "movie.mp4", "ORIGINAL-AVI-VIDEO-BYTES-LONGER-THAN-OUTPUT-12345",
                                   mp4Out, QJsonObject{});
            AdbService adb(paths);
                        adb.devices = {pixel};
            auto env = makeEnv("34", "arm64-v8a,armeabi-v7a", "arm64-v8a", "2000");
            env.insert("PS_UNIV_BCAST_LOG", bcastLog);

            TestAccess<>::seedAdb(adb, pixel.sessionId, &env);
            q::NonRootReplace runner(adb, helperWin);
            QJsonObject savedReceipt;
            bool intentCalled = false;
            std::optional<q::PullResult> res;
            runner.publishCopy(
                j, mp4Out,
                [&](const QJsonObject &rcpt) { savedReceipt = rcpt; return true; },
                [&](q::PullResult r) { res = std::move(r); },
                {},
                [&] { intentCalled = true; return true; });
            check(until([&] { return res.has_value(); }), "E1 video non-root cross-ext replace finished");
            check(res->error.isEmpty() && intentCalled &&
                      savedReceipt.value("verified").toBool() && savedReceipt.value("retired").toBool() &&
                      res->galleryRefresh == q::GalleryRefresh::Requested &&
                      readFile(storageWin + "/DCIM/Camera/movie.mp4") == "COMPRESSED-MP4-BYTES" &&
                      !QFile::exists(storageWin + "/DCIM/Camera/movie.avi") &&
                      !QDir(tmpWin + "/phoneshrink-nr-" + j.attempt).exists(),
                  "E1 non-root AVI->MP4 replace removed old AVI, verified MP4, cleaned scratch: " + res->error);
            const auto bcast = readFile(bcastLog);
            check(bcast.contains("movie.mp4") && bcast.contains("movie.avi"),
                  "E1 dual MediaStore broadcast notified both new MP4 and retired AVI");
            j.writePhase = 2;
            j.phoneTarget->receipt = savedReceipt;
            check(q::validPhoneTarget(j), "E1 final receipt satisfies validPhoneTarget at writePhase=2");
        }

        // E2: Static photo .png -> .webp on /storage/emulated/0
        {
            auto j = makeRetireJob(MediaKind::Image, "/storage/emulated/0", "DCIM/Camera/shot.png",
                                   "shot.webp", "ORIGINAL-PNG-PHOTO-BYTES-LONGER-THAN-WEBP-1234567",
                                   outWin, QJsonObject{{"ruleVersion", 2}, {"format", "PNG"}, {"output", "WebP"}});
            AdbService adb(paths);
            adb.devices = {pixel};

            { const auto _env = makeEnv("34", "arm64-v8a,armeabi-v7a", "arm64-v8a", "2000"); TestAccess<>::seedAdb(adb, pixel.sessionId, &_env); }
            q::NonRootReplace runner(adb, helperWin);
            QJsonObject savedReceipt;
            std::optional<q::PullResult> res;
            runner.publishCopy(
                j, outWin,
                [&](const QJsonObject &rcpt) { savedReceipt = rcpt; return true; },
                [&](q::PullResult r) { res = std::move(r); },
                {},
                [] { return true; });
            check(until([&] { return res.has_value(); }), "E2 photo non-root cross-ext replace finished");
            check(res->error.isEmpty() && savedReceipt.value("retired").toBool() &&
                      readFile(storageWin + "/DCIM/Camera/shot.webp") == newData &&
                      !QFile::exists(storageWin + "/DCIM/Camera/shot.png"),
                  "E2 non-root PNG->WebP static photo replace succeeded: " + res->error);
            j.writePhase = 2;
            j.phoneTarget->receipt = savedReceipt;
            check(q::validPhoneTarget(j), "E2 photo final receipt satisfies validPhoneTarget");
        }

        // E3: Reboot/crash resume when verified=true && !retired and /data/local/tmp/phoneshrink-nr-* was wiped!
        {
            auto j = makeRetireJob(MediaKind::Video, "/storage/emulated/0", "DCIM/Camera/resume.avi",
                                   "resume.mp4", "ORIGINAL-RESUME-AVI-BYTES-LONGER-THAN-MP4-12345",
                                   mp4Out, QJsonObject{});
            writeFile(storageWin + "/DCIM/Camera/resume.mp4", "COMPRESSED-MP4-BYTES");
            const auto newId = statOut("stat -c '%d:%i' " +
                QString::fromUtf8(quotePath((storagePosix + "/DCIM/Camera/resume.mp4").toUtf8())));
            j.writePhase = 1;
            j.phoneTarget->receipt = QJsonObject{
                {"stage", QString::fromLatin1(dirAnchor)},
                {"inode", QString::fromLatin1(newId)},
                {"verified", true},
            };
            check(q::validPhoneTarget(j), "E3 pre-retire resume job satisfies validPhoneTarget");
            AdbService adb(paths);
            adb.devices = {pixel};

            { const auto _env = makeEnv("34", "arm64-v8a,armeabi-v7a", "arm64-v8a", "2000"); TestAccess<>::seedAdb(adb, pixel.sessionId, &_env); }
            q::NonRootReplace runner(adb, helperWin);
            QJsonObject savedReceipt;
            std::optional<q::PullResult> res;
            runner.publishCopy(
                j, mp4Out,
                [&](const QJsonObject &rcpt) { savedReceipt = rcpt; return true; },
                [&](q::PullResult r) { res = std::move(r); },
                {},
                [] { return true; });
            check(until([&] { return res.has_value(); }), "E3 reboot resume retire finished");
            check(res->error.isEmpty() && savedReceipt.value("retired").toBool() &&
                      !QFile::exists(storageWin + "/DCIM/Camera/resume.avi") &&
                      readFile(storageWin + "/DCIM/Camera/resume.mp4") == "COMPRESSED-MP4-BYTES" &&
                      !QDir(tmpWin + "/phoneshrink-nr-" + j.attempt).exists(),
                  "E3 resume re-staged helper via NEED_HELPER, retired old AVI, and cleaned scratch: " + res->error);
        }

        // E4: Idempotent resume when old AVI was already unlinked before receipt["retired"] was persisted!
        {
            auto j = makeRetireJob(MediaKind::Video, "/storage/emulated/0", "DCIM/Camera/idem.avi",
                                   "idem.mp4", "ORIGINAL-IDEM-AVI-BYTES-LONGER-THAN-MP4-1234567",
                                   mp4Out, QJsonObject{});
            writeFile(storageWin + "/DCIM/Camera/idem.mp4", "COMPRESSED-MP4-BYTES");
            const auto newId = statOut("stat -c '%d:%i' " +
                QString::fromUtf8(quotePath((storagePosix + "/DCIM/Camera/idem.mp4").toUtf8())));
            QFile::remove(storageWin + "/DCIM/Camera/idem.avi"); // simulate crash right after unlink
            j.writePhase = 1;
            j.phoneTarget->receipt = QJsonObject{
                {"stage", QString::fromLatin1(dirAnchor)},
                {"inode", QString::fromLatin1(newId)},
                {"verified", true},
            };
            AdbService adb(paths);
            adb.devices = {pixel};

            { const auto _env = makeEnv("34", "arm64-v8a,armeabi-v7a", "arm64-v8a", "2000"); TestAccess<>::seedAdb(adb, pixel.sessionId, &_env); }
            q::NonRootReplace runner(adb, helperWin);
            QJsonObject savedReceipt;
            std::optional<q::PullResult> res;
            runner.publishCopy(
                j, mp4Out,
                [&](const QJsonObject &rcpt) { savedReceipt = rcpt; return true; },
                [&](q::PullResult r) { res = std::move(r); },
                {},
                [] { return true; });
            check(until([&] { return res.has_value(); }), "E4 idempotent resume finished");
            check(res->error.isEmpty() && savedReceipt.value("retired").toBool() &&
                      readFile(storageWin + "/DCIM/Camera/idem.mp4") == "COMPRESSED-MP4-BYTES",
                  "E4 idempotent retire succeeded when old source already unlinked: " + res->error);
        }

        // E5: Exit 13 (EACCES) on retire preserves BOTH new MP4 and old AVI untouched!
        {
            auto j = makeRetireJob(MediaKind::Video, "/storage/emulated/0", "DCIM/Camera/locked.avi",
                                   "locked.mp4", "ORIGINAL-LOCKED-AVI-BYTES-LONGER-THAN-MP4-12345",
                                   mp4Out, QJsonObject{});
            AdbService adb(paths);
                        adb.devices = {pixel};
            auto env = makeEnv("34", "arm64-v8a,armeabi-v7a", "arm64-v8a", "2000");
            env.insert("PS_UNIV_RETIRE_EACCES", "1");

            TestAccess<>::seedAdb(adb, pixel.sessionId, &env);
            q::NonRootReplace runner(adb, helperWin);
            QJsonObject savedReceipt;
            std::optional<q::PullResult> res;
            runner.publishCopy(
                j, mp4Out,
                [&](const QJsonObject &rcpt) { savedReceipt = rcpt; return true; },
                [&](q::PullResult r) { res = std::move(r); },
                {},
                [] { return true; });
            check(until([&] { return res.has_value(); }), "E5 EACCES retire finished");
            check(!res->error.isEmpty() && res->error.contains("权限不足") &&
                      savedReceipt.value("verified").toBool() && !savedReceipt.contains("retired") &&
                      readFile(storageWin + "/DCIM/Camera/locked.mp4") == "COMPRESSED-MP4-BYTES" &&
                      readFile(storageWin + "/DCIM/Camera/locked.avi") == "ORIGINAL-LOCKED-AVI-BYTES-LONGER-THAN-MP4-12345",
                  "E5 EACCES reports permission denied and keeps both new MP4 and old AVI intact: " + res->error);
        }

        // E6 (F-P0-08 #2 & #7): Cross-reboot FUSE inode & anchor drift during writePhase==1 publishCopy recovery!
        {
            auto j = makeRetireJob(MediaKind::Video, "/storage/emulated/0", "DCIM/Camera/reboot.avi",
                                   "reboot.mp4", "ORIGINAL-REBOOT-AVI-BYTES-LONGER-THAN-MP4-12345",
                                   mp4Out, QJsonObject{});
            writeFile(storageWin + "/DCIM/Camera/reboot.mp4", "COMPRESSED-MP4-BYTES");
            const auto liveNewId = statOut("stat -c '%d:%i' " +
                QString::fromUtf8(quotePath((storagePosix + "/DCIM/Camera/reboot.mp4").toUtf8())));
            j.writePhase = 1;
            // Simulate pre-reboot FUSE dev:ino values that NO LONGER match after Android reboot!
            j.phoneTarget->anchor = "999:888";
            j.phoneTarget->receipt = QJsonObject{
                {"stage", "999:777"},
                {"inode", "999:999999"},
                {"verified", true},
            };
            AdbService adb(paths);
            adb.devices = {pixel};
            { const auto _env = makeEnv("34", "arm64-v8a,armeabi-v7a", "arm64-v8a", "2000"); TestAccess<>::seedAdb(adb, pixel.sessionId, &_env); }
            q::NonRootReplace runner(adb, helperWin);
            QJsonObject savedReceipt;
            std::optional<q::PullResult> res;
            runner.publishCopy(
                j, mp4Out,
                [&](const QJsonObject &rcpt) { savedReceipt = rcpt; return true; },
                [&](q::PullResult r) { res = std::move(r); },
                {},
                [] { return true; });
            check(until([&] { return res.has_value(); }), "E6 cross-reboot FUSE recovery finished");
            check(res->error.isEmpty() && savedReceipt.value("retired").toBool() &&
                      savedReceipt.value("inode").toString().toLatin1() == liveNewId &&
                      res->adbResult.has_value() && res->adbResult->path == "/storage/emulated/0/DCIM/Camera/reboot.mp4" &&
                      !QFile::exists(storageWin + "/DCIM/Camera/reboot.avi") &&
                      readFile(storageWin + "/DCIM/Camera/reboot.mp4") == "COMPRESSED-MP4-BYTES",
                  "E6 cross-reboot FUSE recovery refreshed inode receipt, returned adbResult, and retired old AVI: " + res->error);
        }
    }

    std::puts("non-root ADB PhoneCopy + cross-ext retire + SDK/ABI checks: PASS");
}

void testVideoDeinterlaceAndNonH264PhoneWrite(const QString &base) {
    const QString dir = base + "/video-codecs";
    check(QDir().mkpath(dir + "/work/runtime") && QDir().mkpath(dir + "/work/tmp") &&
              QDir().mkpath(dir + "/work/home") && QDir().mkpath(dir + "/samples"),
          "create video-codecs test dirs");

    media::Tools tools = media::Tools::locate();
    tools.workspace = dir + "/work/runtime";
    tools.workRoot = dir + "/work";
    check(tools.ready(), "media tools ready for deinterlace & AVI checks: " + tools.launchIssue());

    const auto runFf = [&](const QStringList &args, const QString &label) {
        QProcess p;
        p.setProcessEnvironment(tools.environment());
        p.setWorkingDirectory(dir + "/samples");
        p.start(tools.ffmpeg, args);
        check(p.waitForStarted(10000) && p.waitForFinished(60000) && p.exitCode() == 0,
              label + " failed: " + QString::fromUtf8(p.readAllStandardError()));
    };

    // 1. Interlaced H.264 MP4 (field_order=tt) -> auto single-frame yadif deinterlace + full validation + phone OK!
    const QString interlacedMp4 = dir + "/samples/interlaced.mp4";
    runFf({"-hide_banner", "-v", "error", "-nostdin", "-y",
           "-f", "lavfi", "-i", "testsrc2=s=320x240:r=25:d=2",
           "-f", "lavfi", "-i", "sine=f=440:r=48000:d=2",
           "-c:v", "libx264", "-preset", "ultrafast", "-crf", "5", "-pix_fmt", "yuv420p",
           "-flags", "+ilme+ildct", "-x264-params", "tff=1",
           "-c:a", "aac", "-b:a", "128k", "-movflags", "+faststart", interlacedMp4},
          "generate interlaced.mp4");

    // 2. Non-H.264 AVI (mpeg4 video + mp2 non-AAC audio) -> H.264 + AAC MP4 + full validation + phone OK!
    const QString mpeg4Avi = dir + "/samples/legacy.avi";
    runFf({"-hide_banner", "-v", "error", "-nostdin", "-y",
           "-f", "lavfi", "-i", "testsrc2=s=320x240:r=25:d=2",
           "-f", "lavfi", "-i", "sine=f=440:r=48000:d=2",
           "-c:v", "mpeg4", "-q:v", "2", "-bf", "0", "-pix_fmt", "yuv420p",
           "-c:a", "mp2", "-b:a", "192k", mpeg4Avi},
          "generate legacy.avi");

    media::Cancel noCancel{false};
    media::Engine engine(tools);
    const media::Capabilities cpu{{"libx264", "CPU", "test", true, false}};

    RunPaths paths = RunPaths::locate();
    paths.work = dir + "/work";
    AdbService adb(paths);
    q::PhoneSource src(adb, q::PhoneSource::Access::ReadWrite);
    q::Queue queue(dir + "/work", tools, src);
    TestAccess<>::setQueueCaps(queue, cpu);

    media::Settings phoneSet;
    phoneSet.player = media::Player::Modern;
    phoneSet.encoder = "libx264";
    phoneSet.qualityLevel = media::PresetCompact;
    phoneSet.audio = media::Audio::Compatible;
    phoneSet.validation = media::Validation::Quick;

    // Verify interlaced MP4
    {
        const auto in = engine.inspect(interlacedMp4, noCancel);
        check(in.ok(), "inspect interlaced.mp4: " + in.error);
        const auto fo = in.video()["field_order"].toString();
        check(!fo.isEmpty() && fo != "progressive" && fo != "unknown",
              "fixture interlaced.mp4 must have interlaced field_order, got: " + fo);

        const auto plan = engine.makePlan(in, phoneSet, cpu);
        check(plan.valid() && plan.deinterlace, "interlaced.mp4 plan valid with deinterlace=true: " + plan.error);

        const auto rev = queue.reviewVideo(in, phoneSet, q::OutputMode::PhoneReplace);
        check(rev.reason.isEmpty() && rev.plan["deinterlace"].toBool(),
              "interlaced.mp4 accepted for PhoneReplace: " + rev.reason);

        const auto res = engine.encode(in, plan, {}, noCancel);
        check(res.finished() && res.report.fullValidationPassed && res.report.mediaValid() &&
                  res.report.sizePass && res.report.sourceCfr,
              "interlaced.mp4 encode + full validation passed: " + res.error + "\n" +
                  QString::fromUtf8(QJsonDocument(res.report.toJson()).toJson()));
        const auto out = engine.inspect(res.path, noCancel);
        check(out.ok() && out.video()["field_order"].toString() == "progressive",
              "deinterlaced output is progressive, got: " + out.video()["field_order"].toString());
    }

    // Verify non-H.264 MPEG-4 + MP2 AVI
    {
        const auto in = engine.inspect(mpeg4Avi, noCancel);
        check(in.ok() && in.video()["codec_name"].toString() == "mpeg4",
              "inspect legacy.avi mpeg4: " + in.error);

        const auto plan = engine.makePlan(in, phoneSet, cpu);
        check(plan.valid() && plan.inputCodec == "mpeg4" && plan.codec == "h264" &&
                  plan.audio.size() == 1 && plan.audio.front().codec == "aac" && !plan.audio.front().copy,
              "legacy.avi plan converts mpeg4->h264 and mp2->aac: " + plan.error);

        const auto rev = queue.reviewVideo(in, phoneSet, q::OutputMode::PhoneReplace);
        check(rev.reason.isEmpty(),
              "legacy.avi (mpeg4+mp2) accepted for PhoneReplace: " + rev.reason);

        const auto res = engine.encode(in, plan, {}, noCancel);
        check(res.finished() && res.report.fullValidationPassed && res.report.mediaValid() &&
                  res.report.sizePass && res.report.sourceCfr,
              "legacy.avi encode + full validation passed: " + res.error + "\n" +
                  QString::fromUtf8(QJsonDocument(res.report.toJson()).toJson()));
    }

    std::puts("video deinterlace (yadif) + non-H.264 AVI phone write checks: PASS");
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (qEnvironmentVariableIsSet("PS_UNIV_FAKE_ADB")) {
        return runFakeAdb(app.arguments().mid(1));
    }
    const auto args = app.arguments();
    if (args.size() < 3) {
        std::fprintf(stderr, "Usage: universal_write_checks <work_dir> <msys_bash>\n");
        return 2;
    }
    const QString base = args[1];
    const QString bash = args[2];
    QDir(base).removeRecursively();
    check(QDir().mkpath(base), "create base test dir");
    testUniversalAdbEligibility();
    testUniversalPhoneSource(base);
    testUniversalMtpWriter();
    testNonRootCopyAndSdkAbi(base, bash);
    testVideoDeinterlaceAndNonH264PhoneWrite(base);
    std::puts("ALL universal_write_checks PASSED");
    return 0;
}
