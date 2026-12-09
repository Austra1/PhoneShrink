#include "catalog/preview.h"
#include "device/adb.h"
#include "mtp/library.h"
#include "queue/queue.h"
#include "queue/source.h"
#include "queue/store.h"
#include "runtime/local_path.h"
#include "runtime/startup.h"
#include "ui/browser.h"
#include "ui/catalog_model.h"
#include "ui/product.h"
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPushButton>
#include <QThread>
#include <QTimer>
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>

using namespace phoneshrink;

namespace {
void check(bool ok, const char *why) {
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", why);
        std::exit(1);
    }
}

bool until(const std::function<bool()> &ready, int budget = 5000) {
    QElapsedTimer clock;
    clock.start();
    while (!ready() && clock.elapsed() < budget) {
        QCoreApplication::processEvents();
        QThread::msleep(4);
    }
    return ready();
}

void writeFileBytes(const QString &path, const QByteArray &data) {
    QFile f(runtime::fileApiPath(path));
    check(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(data) == data.size() && f.flush(),
          "write fixture file");
}

QByteArray readFileBytes(const QString &path) {
    QFile f(runtime::fileApiPath(path));
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void scribbleStack() {
    volatile unsigned char noise[8192];
    for (size_t i = 0; i < sizeof(noise); ++i) noise[i] = 0xA5;
}

struct MtpState {
    std::atomic_int sessions = 0;
    std::atomic_int inventories = 0;
    std::atomic_int scans = 0;
};

class MockMtpDriver final : public mtp::Driver {
public:
    explicit MockMtpDriver(std::shared_ptr<MtpState> s) : state(std::move(s)) {
        ref.sessionId = QString::number(++state->sessions);
    }
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override {
        ++state->inventories;
        return {ref};
    }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &, const mtp::Ticket &, const std::function<void(mtp::Batch)> &send) override {
        ++state->scans;
        send({{{"vol", "puid", "Synthetic volume", mtp::Storage::Internal, {}, {}}}, {}});
        return {};
    }
    mtp::Status scanFolder(const MtpDeviceRef &, const mtp::Folder &, const mtp::Ticket &, QVector<mtp::Entry> &) override {
        return {};
    }
    MtpSnapshot identify(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return {}; }
    MtpSnapshot rebind(const MtpOrigin &, const mtp::Ticket &) override { return {}; }
    void stream(const MtpDeviceRef &, const mtp::Entry *, const MtpSnapshot *, const mtp::Ticket &, const mtp::Chunk &) override {}
    QByteArray thumbnail(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return {}; }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &, const mtp::Ticket &) override {
        throw mtp::Failure{{mtp::Code::Io, "mock driver is read-only"}};
    }

private:
    std::shared_ptr<MtpState> state;
    MtpDeviceRef ref{{"fixture", "USB-fixture", "Fixture Phone"}, QString{}, Connection::Ready};
};

void activateCombo(QComboBox &combo, int index) {
    combo.setCurrentIndex(index);
    check(QMetaObject::invokeMethod(&combo, "activated", index), "activate connection combo");
}

void testFreshStartupAndReopen(const QString &root, const QString &fakeAdb, bool manualUsb) {
    const QString pkg = root + (manualUsb ? "/fresh-manual" : "/fresh-default");
    const QString work = pkg + "/data";
    const QString runtimeDir = work + "/runtime";
    const QString adbHome = runtimeDir + "/adb/usb-identity";
    const QString pkgAdb = pkg + "/tools/adb/adb.exe";
    for (const auto *sub : {"/tools/adb", "/data/home", "/data/tmp", "/data/runtime/queue"})
        check(QDir().mkpath(pkg + sub), "create fresh package dirs");
    writeFileBytes(work + "/legacy-reconnect-fixture", "1");
    check(QFile::copy(fakeAdb, pkgAdb), "copy fake ADB into fresh package");

    RunPaths paths;
    paths.base = pkg;
    paths.work = work;
    paths.adb = pkgAdb;
    paths.adbHome = adbHome;

    const QString settingsPath = work + "/desktop-settings.json";
    check(runtime::readConnectionMode(settingsPath).isEmpty(), "fresh workspace starts with no saved connectionMode");

    // Session 1: first startup -> manually select ADB -> switch to MTP.
    {
        auto mtpState = std::make_shared<MtpState>();
        mtp::Library mtpLib(nullptr, [mtpState] { return std::make_unique<MockMtpDriver>(mtpState); });
        Browser browser(paths);
        queue::PhoneSource source(browser.readService(), queue::PhoneSource::Access::ReadOnly);
        queue::PhoneSource trial(browser.readService(), queue::PhoneSource::Access::ReadOnly);
        media::Tools tools{paths.base, runtimeDir, {}, {}, {}, paths.work};
        queue::Queue q(runtimeDir + "/queue", tools, source, {}, &mtpLib);
        Product product(browser, q, trial, tools, settingsPath);

        bool timerDone = false;
        int acceptCalls = 0;
        browser.show();
        QTimer::singleShot(0, &browser, [&] {
            browser.enableConnections(
                mtpLib,
                [&product, settingsPath, &acceptCalls](ConnectionMode mode) {
                    ++acceptCalls;
                    if (!product.selectConnectionMode(mode)) return false;
                    check(runtime::writeConnectionMode(settingsPath, mode == ConnectionMode::Mtp ? "mtp" : "adb"),
                          "persist manual connection mode");
                    return true;
                },
                std::nullopt, !manualUsb);
            timerDone = true;
        });

        check(until([&] { return timerDone; }), "startup singleShot returned");
        scribbleStack();

        auto *combo = browser.findChild<QComboBox *>("connectionMode");
        check(combo && combo->currentIndex() == 0, "fresh startup leaves connection unselected");
        check(acceptCalls == 0 && !QFileInfo::exists(runtimeDir + "/started") && !QFileInfo::exists(adbHome) && mtpState->sessions == 0,
              "fresh startup does not touch ADB or MTP");

        // Manually choose ADB after startup timer returned.
        activateCombo(*combo, 1);
        check(acceptCalls == 1 && runtime::readConnectionMode(settingsPath) == "adb",
              "manual ADB persisted to desktop-settings.json");
        check(until([&] {
            return browser.readService().active() && browser.readService().devices.size() == 1 &&
                   browser.readService().devices.first().serial == "SYNTH-LEGACY-01";
        }, 12000), "fake ADB started on manual ADB selection");
        const auto launchLog = QString::fromUtf8(readFileBytes(runtimeDir + "/launch.log"));
        check(launchLog.contains("cwd=" + QDir::toNativeSeparators(QDir::cleanPath(runtimeDir)), Qt::CaseInsensitive) &&
              !QFileInfo::exists(adbHome),
              "fresh manual ADB uses workspace runtime dir without creating unused usb-identity dir");

        // Switch to MTP after startup timer returned; must remember MTP.
        activateCombo(*combo, 2);
        check(acceptCalls == 2 && runtime::readConnectionMode(settingsPath) == "mtp",
              "manual switch to MTP persisted to desktop-settings.json");
        check(until([&] { return mtpState->scans > 0 && !browser.readService().active(); }, 5000),
              "MTP started and fake ADB stopped on switch");
    }

    // Session 2: reopen and verify saved choice ("mtp") is restored cleanly.
    {
        const auto savedText = runtime::readConnectionMode(settingsPath);
        check(savedText == "mtp", "saved connection mode survived exit");
        auto mtpState = std::make_shared<MtpState>();
        mtp::Library mtpLib(nullptr, [mtpState] { return std::make_unique<MockMtpDriver>(mtpState); });
        Browser browser(paths);
        queue::PhoneSource source(browser.readService(), queue::PhoneSource::Access::ReadOnly);
        queue::PhoneSource trial(browser.readService(), queue::PhoneSource::Access::ReadOnly);
        media::Tools tools{paths.base, runtimeDir, {}, {}, {}, paths.work};
        queue::Queue q(runtimeDir + "/queue", tools, source, {}, &mtpLib);
        Product product(browser, q, trial, tools, settingsPath);

        bool timerDone = false;
        browser.show();
        QTimer::singleShot(0, &browser, [&] {
            browser.enableConnections(
                mtpLib,
                [&product, settingsPath](ConnectionMode mode) {
                    if (!product.selectConnectionMode(mode)) return false;
                    check(runtime::writeConnectionMode(settingsPath, mode == ConnectionMode::Mtp ? "mtp" : "adb"),
                          "write mode on reopen");
                    return true;
                },
                ConnectionMode::Mtp, true);
            timerDone = true;
        });
        check(until([&] { return timerDone; }), "reopen startup singleShot returned");
        auto *combo = browser.findChild<QComboBox *>("connectionMode");
        check(combo && combo->currentIndex() == 2 && browser.isMtp(), "reopen restored MTP selection");
        check(until([&] { return mtpState->scans > 0; }, 5000), "reopen started restored MTP mode");
    }
    std::printf("r621 scenario 1 (fresh launch manualUsb=%d -> manual ADB -> MTP -> reopen): PASS\n", int(manualUsb));
}

void testLegacyOfflineRestoreThenConnectAndSwitch(const QString &root, const QString &fakeAdb) {
    const QString pkg = root + "/pkg-offline";
    const QString work = root + "/custom-workspace";
    const QString queueDir = work + "/runtime/queue";
    const QString adbHome = work + "/runtime/adb/usb-identity";
    const QString pkgAdb = pkg + "/tools/adb/adb.exe";

    for (const auto *sub : {"/home", "/tmp", "/runtime/queue"})
        check(QDir().mkpath(work + sub), "create custom workspace dirs");
    check(QDir().mkpath(pkg + "/tools/adb"), "create package dirs");
    writeFileBytes(work + "/legacy-reconnect-fixture", "1");
    check(QFile::copy(fakeAdb, pkgAdb), "copy fake ADB");
    { queue::Store store(queueDir); check(store.open(), "create valid queue.sqlite"); }

    const QString settingsPath = work + "/desktop-settings.json";
    check(runtime::writeConnectionMode(settingsPath, "adb"), "seed saved adb connectionMode");

    const auto resolved = runtime::resolveWorkspace({"PhoneShrink.exe", "--workspace", work}, pkg + "/data");
    check(resolved.ok() && resolved.requested && resolved.path == QDir::cleanPath(work), "--workspace resolves custom dir");

    RunPaths paths;
    paths.base = pkg;
    paths.work = resolved.path;
    paths.adb = pkgAdb;
    paths.adbHome = adbHome;

    auto mtpState = std::make_shared<MtpState>();
    mtp::Library mtpLib(nullptr, [mtpState] { return std::make_unique<MockMtpDriver>(mtpState); });
    Browser browser(paths);
    queue::PhoneSource source(browser.readService(), queue::PhoneSource::Access::ReadOnly);
    queue::PhoneSource trial(browser.readService(), queue::PhoneSource::Access::ReadOnly);
    media::Tools tools{paths.base, paths.work + "/runtime", {}, {}, {}, paths.work};
    queue::Queue q(paths.work + "/runtime/queue", tools, source, {}, &mtpLib);
    Product product(browser, q, trial, tools, settingsPath);

    bool timerDone = false;
    browser.show();
    QTimer::singleShot(0, &browser, [&] {
        browser.enableConnections(
            mtpLib,
            [&product, settingsPath](ConnectionMode mode) {
                if (!product.selectConnectionMode(mode)) return false;
                check(runtime::writeConnectionMode(settingsPath, mode == ConnectionMode::Mtp ? "mtp" : "adb"),
                      "write updated connectionMode");
                return true;
            },
            ConnectionMode::Adb, false);
        timerDone = true;
    });

    check(until([&] { return timerDone; }), "offline startup singleShot returned");
    scribbleStack();

    auto *combo = browser.findChild<QComboBox *>("connectionMode");
    auto *connectBtn = browser.findChild<QPushButton *>("usb");
    check(combo && connectBtn && combo->currentIndex() == 1 && !browser.isMtp(),
          "offline startup restored visible ADB selection");

    // Confirm offline period: no auto-USB, no MTP.
    const QString rtDir = resolved.path + "/runtime";
    check(!until([&] {
        return mtpState->sessions || mtpState->inventories || browser.readService().active() ||
               QFileInfo::exists(rtDir + "/started");
    }, 1850), "offline restore must not auto-connect USB or MTP");

    // Step A: Manually connect USB -> launches fake ADB.
    connectBtn->click();
    check(until([&] {
        return browser.readService().active() && browser.readService().devices.size() == 1 &&
               browser.readService().devices.first().serial == "SYNTH-LEGACY-01";
    }, 12000), "manual connect after offline ADB restore launches fake ADB");

    // Step B: Switch from ADB to MTP -> updates desktop-settings.json to mtp.
    activateCombo(*combo, 2);
    check(runtime::readConnectionMode(settingsPath) == "mtp", "switching to MTP updated desktop-settings.json");
    check(until([&] { return mtpState->scans > 0 && !browser.readService().active(); }, 5000),
          "switching to MTP stopped fake ADB and scanned mock MTP device");

    // Step C: Switch back from MTP to ADB -> updates desktop-settings.json to adb.
    QFile::remove(rtDir + "/launch.log");
    activateCombo(*combo, 1);
    check(runtime::readConnectionMode(settingsPath) == "adb", "switching back to ADB updated desktop-settings.json");
    check(until([&] {
        return browser.readService().active() && browser.readService().devices.size() == 1 &&
               browser.readService().devices.first().serial == "SYNTH-LEGACY-01";
    }, 12000), "switching back to ADB restarted fake ADB cleanly");

    browser.readService().stop();
    check(until([&] { return !browser.readService().active(); }, 5000), "stopped fake ADB cleanly");
    std::puts("r621 scenario 2 (offline ADB restore -> manual connect -> MTP -> ADB): PASS");
}

QByteArray probeJsonWithTags(const QJsonObject &tags) {
    QJsonObject format{
        {"duration", "3.003000"},
        {"size", "397793"},
        {"bit_rate", "1059721"},
    };
    if (!tags.isEmpty()) format["tags"] = tags;
    const QJsonObject video{
        {"index", 0},
        {"codec_type", "video"},
        {"codec_name", "h264"},
        {"width", 640},
        {"height", 360},
        {"avg_frame_rate", "30000/1001"},
        {"disposition", QJsonObject{{"default", 1}, {"attached_pic", 0}}},
    };
    return QJsonDocument(QJsonObject{{"streams", QJsonArray{video}}, {"format", format}})
        .toJson(QJsonDocument::Compact);
}

void testCaptureTimeDisplay() {
    const auto cellFor = [](const QJsonObject &tags, FieldState *stateOut = nullptr, QString *sourceOut = nullptr) {
        const auto media = parseMedia(probeJsonWithTags(tags), 397793);
        check(media.has_value(), "parseMedia succeeded on valid minimal video probe");
        if (stateOut) *stateOut = media->captured.state;
        if (sourceOut) *sourceOut = media->captured.source;
        return mediaCell(&*media, CatalogModel::Capture);
    };

    QString source;
    FieldState state = FieldState::Pending;

    // 1. Single value stays unchanged.
    check(cellFor({{"creation_time", "2026-01-02T03:04:05.000000Z"}}, &state, &source) ==
              "2026-01-02T03:04:05.000000Z" &&
              state == FieldState::Known && source == QStringLiteral("容器标签 creation_time"),
          "single creation_time preserved");

    // 2. Identical semicolon-duplicated values collapse to a single display value.
    check(cellFor({{"creation_time", "2026-01-02T03:04:05.000000Z;2026-01-02T03:04:05.000000Z"}}, &state, &source) ==
              "2026-01-02T03:04:05.000000Z" &&
              state == FieldState::Known && source == QStringLiteral("容器标签 creation_time"),
          "duplicated identical creation_time displays once");
    check(cellFor({{"creation_time", " 2026-01-02T03:04:05.000000Z ; 2026-01-02T03:04:05.000000Z ; 2026-01-02T03:04:05.000000Z "}}) ==
              "2026-01-02T03:04:05.000000Z",
          "triplicated identical creation_time with spaces displays once");

    // 3. Distinct times, timezones, precision, mixed duplicates, or empty segments must NOT be merged.
    const QStringList mustNotMerge{
        "2026-01-02T03:04:05.000000Z;2026-01-02T03:04:06.000000Z",
        "2026-01-02T03:04:05.000000Z;2026-01-02T11:04:05.000000+08:00",
        "2026-01-02T03:04:05.000000Z;2026-01-02T03:04:05.000000+00:00",
        "2026-01-02T03:04:05.000000Z;2026-01-02T03:04:05Z",
        "2026-01-02T03:04:05.000000Z;2026-01-02T03:04:05.000000Z;2026-01-02T03:04:06.000000Z",
        "2026-01-02T03:04:05.000000Z;",
        ";",
    };
    for (const auto &raw : mustNotMerge) {
        check(cellFor({{"creation_time", raw}}) == raw, "distinct or asymmetric capture stamps must not be merged");
    }

    // 4. Tag priority preserved: com.apple.quicktime.creationdate beats creation_time.
    check(cellFor({{"com.apple.quicktime.creationdate", "2026-01-02T11:04:05+0800;2026-01-02T11:04:05+0800"},
                   {"creation_time", "2026-01-02T03:04:05.000000Z"}},
                  &state, &source) == "2026-01-02T11:04:05+0800" &&
              state == FieldState::Known && source == QStringLiteral("容器标签 com.apple.quicktime.creationdate"),
          "quicktime creationdate keeps priority over creation_time");
    check(cellFor({{"com.apple.quicktime.creationdate", "   "},
                   {"creation_time", "2026-01-02T03:04:05.000000Z;2026-01-02T03:04:05.000000Z"}},
                  &state, &source) == "2026-01-02T03:04:05.000000Z" &&
              state == FieldState::Known && source == QStringLiteral("容器标签 creation_time"),
          "blank quicktime creationdate falls back to creation_time");

    // 5. Missing/empty capture tags keep FieldState::Unavailable -> "未提供".
    check(cellFor({}, &state, &source) == QStringLiteral("未提供") && state == FieldState::Unavailable && source.isEmpty(),
          "missing capture tags stay Unavailable");
    check(cellFor({{"creation_time", "   "}}, &state, &source) == QStringLiteral("未提供") &&
              state == FieldState::Unavailable && source.isEmpty(),
          "whitespace-only capture tag stays Unavailable");

    std::puts("r621 capture time display (single, identical dedup, distinct non-merge, tag priority, missing): PASS");
}
}

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() == 4 && args[1] == "r621-connection") {
        const QString root = QDir(args[2]).absolutePath();
        const QString fakeAdb = args[3];
        check(QFileInfo(fakeAdb).fileName() == "r2_fake_adb.exe" && QFileInfo(fakeAdb).isFile(),
              "require dedicated fake ADB, never real ADB");
        testFreshStartupAndReopen(root, fakeAdb, false);
        testFreshStartupAndReopen(root, fakeAdb, true);
        testLegacyOfflineRestoreThenConnectAndSwitch(root, fakeAdb);
        return 0;
    }
    if (args.size() == 3 && args[1] == "r621-capture-time") {
        testCaptureTimeDisplay();
        return 0;
    }
    return 2;
}
