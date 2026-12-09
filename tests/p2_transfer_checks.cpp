#include "common/test_access.h"
#include "catalog/preview.h"
#include "mtp/library.h"
#include "mtp/read_cancellation.h"
#include "queue/queue.h"
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QThread>
#include <cstdio>
#include <stdexcept>

using namespace phoneshrink;
namespace {
void check(bool yes, const QString &name) {
    if (!yes) throw std::runtime_error(name.toStdString());
    std::printf("PASS %s\n", qPrintable(name));
}
bool until(const std::function<bool()> &f, int timeout = 5000) {
    QElapsedTimer clock;
    clock.start();
    do {
        QCoreApplication::processEvents();
        if (f()) return true;
        QThread::msleep(5);
    } while (clock.elapsed() < timeout);
    return false;
}
void put(const QString &name, const QByteArray &bytes, QIODevice::OpenMode mode = QIODevice::Truncate) {
    QFile f(name);
    if (!f.open(QIODevice::WriteOnly | mode) || f.write(bytes) != bytes.size() || !f.flush())
        throw std::runtime_error(name.toStdString());
}
QByteArray get(const QString &name) {
    QFile f(name);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
}
const MtpDeviceRef mtpDevice{{"synthetic", "USB-fixture", "Android sample"}, "session", Connection::Ready};
struct ReadModel {
    QSemaphore blocked, unblock;
    bool honorCancel = true;
    std::atomic_int calls{0};
    std::atomic_bool released{false};
};
struct Driver final : mtp::Driver {
    explicit Driver(std::shared_ptr<ReadModel> fixture) : fixture(std::move(fixture)) {}
    ~Driver() override { fixture->released = true; }
    std::shared_ptr<ReadModel> fixture;
    mtp::CancelDispatcher cancelDispatcher;
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override { return {mtpDevice}; }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &, const mtp::Ticket &, const std::function<void(mtp::Batch)> &) override { return {}; }
    MtpSnapshot identify(const MtpDeviceRef &, const mtp::Entry &e, const mtp::Ticket &) override { return e.view; }
    MtpSnapshot rebind(const MtpOrigin &o, const mtp::Ticket &) override { return o.file; }
    void stream(const MtpDeviceRef &, const mtp::Entry *, const MtpSnapshot *, const mtp::Ticket &t,
                const mtp::Chunk &chunk) override {
        mtp::ReadCancellation cancellation(cancelDispatcher, t, [fixture = fixture] {
            if (++fixture->calls == 1 && fixture->honorCancel) fixture->unblock.release();
        });
        chunk("half");
        fixture->blocked.release();
        if (!fixture->unblock.tryAcquire(1, 7000)) throw mtp::Failure{{mtp::Code::Io, "test timeout"}};
        chunk("late");
    }
    QByteArray thumbnail(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return {}; }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &, const mtp::Ticket &) override {
        throw std::logic_error("unexpected write");
    }
};
void readCancel(const QDir &dir, bool honors) {
    auto model = std::make_shared<ReadModel>();
    model->honorCancel = honors;
    auto lib = std::make_unique<mtp::Library>(nullptr, [model] { return std::make_unique<Driver>(model); });
    lib->refreshDevices();
    check(until([&] { return lib->current(mtpDevice); }), "10 synthetic device inventory");
    const auto scope = lib->select(mtpDevice);
    mtp::Entry entry;
    entry.view.bytes = 8;
    const auto local = dir.filePath(honors ? "honors.bin" : "late.bin");
    std::optional<mtp::Code> code;
    const auto ticket = lib->preview(scope, entry, local, {}, [&](mtp::Status status) { code = status.code; });
    check(until([&] { return model->blocked.tryAcquire(); }), "10 native read substitute blocked after partial write");
    check(!QFile::exists(local), "10 partial file not published");
    QElapsedTimer clock;
    clock.start();
    if (honors) {
        mtp::Library::cancel(ticket);
        check(until([&] { return code.has_value(); }, 1700) && *code == mtp::Code::Cancelled && model->calls >= 1,
              QString("10 cancel from other thread released read in %1 ms").arg(clock.elapsed()));
        check(lib->current(mtpDevice), "10 cancel is not a disconnect");
        lib.reset();
    } else {
        lib.reset();
        check(clock.elapsed() < 850 && !model->released && model->calls >= 1,
              QString("10 shutdown returned in %1 ms; stuck driver still owns its handles").arg(clock.elapsed()));
        model->unblock.release();
        check(until([&] { return model->released.load(); }) && !code,
              "10 late completion cannot call the destroyed owner");
    }
    check(!QFile::exists(local) && dir.entryList({".phoneshrink-mtp-*"}, QDir::Files | QDir::Hidden).isEmpty(),
          "06/10 incomplete staged download removed");
}
struct NoPhone final : queue::Source {
    bool current(const DeviceRef &) const override { return false; }
    void pull(const queue::Job &, const QString &, Done) override { throw std::logic_error("unexpected phone pull"); }
    void stop() override {}
};
void queueRecoveryAndCleanup(const QDir &parent) {
    const QDir dir(parent.filePath("queue-recovery"));
    check(QDir().mkpath(dir.path()), "create queue-recovery dir");
    const auto db = dir.filePath("queue");
    const auto exportOk = dir.filePath("exported.jpg");
    const auto exportCancel = dir.filePath("cancelled.jpg");
    const auto orphanJobId = queue::freshId();
    queue::Job running, cancelled;
    {
        queue::Store store(db);
        check(store.open(), "open queue store");
        running.id = queue::freshId();
        running.attempt = queue::freshId();
        running.runs = 1;
        running.kind = MediaKind::Image;
        running.mode = queue::OutputMode::Computer;
        running.state = queue::State::Running;
        running.device = {"old-session", "synth-serial", 1, Connection::Ready, "Synthetic"};
        running.source = {"/storage/emulated/0", "/storage/emulated/0/DCIM/test.jpg", 1000, 1, 2, 3, "3", false};
        running.target = exportOk;
        running.plan = {{"ruleVersion", 1}, {"format", "JPEG"}};
        const auto aPath = queue::assetPath(store.root, running);
        check(QDir().mkpath(queue::attemptPath(store.root, running)), "mkpath running attempt");
        put(aPath, "verified staged image payload");
        const media::Cancel never{false};
        running.asset = queue::observe(aPath, never).stamp;
        running.report = {{"format", "JPEG"}, {"status", "Verified"}, {"code", "verified"},
                          {"sourceBytes", 1000}, {"outputBytes", running.asset.bytes},
                          {"width", 5}, {"height", 5}};

        cancelled = running;
        cancelled.id = queue::freshId();
        cancelled.attempt = queue::freshId();
        cancelled.state = queue::State::Failed;
        cancelled.target = exportCancel;
        const auto cPath = queue::assetPath(store.root, cancelled);
        check(QDir().mkpath(queue::attemptPath(store.root, cancelled)), "mkpath failed attempt");
        put(cPath, "staged failed payload");
        cancelled.asset = queue::observe(cPath, never).stamp;

        // Seed a UUID orphan attempt folder belonging to no job + a non-UUID user folder that must be preserved (F6-P0-02).
        const auto orphanDir = store.root + "/jobs/" + orphanJobId + "/" + queue::freshId();
        const auto nonUuidDir = store.root + "/jobs/non-uuid-user-folder";
        check(QDir().mkpath(orphanDir) && QDir().mkpath(nonUuidDir), "mkpath orphan attempt and non-uuid guard");
        put(orphanDir + "/stale.tmp", "orphan bytes");
        put(nonUuidDir + "/keep.txt", "user bytes");

        check(store.write({running, cancelled}), "seed running + failed jobs");
    }
    NoPhone phone;
    media::Tools tools;
    tools.workspace = dir.path();
    queue::Queue q(db, tools, phone);
    check(q.error().isEmpty() && q.jobs().size() == 2, "reopen loads both rows");
    check(q.jobs()[0].state == queue::State::Paused, "interrupted Running job recovers to Paused");
    check(!QDir(db + "/jobs/" + orphanJobId).exists(), "startup sweeps UUID orphan attempt directories");
    check(QFileInfo::exists(db + "/jobs/non-uuid-user-folder/keep.txt"),
          "F6-P0-02: startup sweep never deletes non-UUID folders under jobs/");

    // Cancelling the failed job cleans its staged cache without touching the other row.
    const auto cRes = q.cancel(cancelled.id);
    check(cRes.ok() && q.jobs()[1].state == queue::State::Cancelled &&
          !QFileInfo::exists(queue::assetPath(db, cancelled)) && !QFileInfo::exists(exportCancel),
          "cancel cleans failed job cache and leaves no export");

    // Retrying the recovered job exports its already-verified asset offline without touching phone.
    const auto rRes = q.retry(running.id);
    check(rRes.ok() && until([&] { return !q.busy() && q.jobs()[0].state == queue::State::Completed; }),
          "recovered job publishes verified asset offline");
    check(get(exportOk) == "verified staged image payload", "published bytes match staged asset");
    check(!QFileInfo::exists(queue::assetPath(db, running)), "staged asset cleaned after computer publish");
}
int fakeAdb(const QStringList &args, const QString &path) {
    if (args.size() >= 8 && args[5] == "pull") {
        const auto &remote = args[args.size() - 2], &local = args[args.size() - 1];
        const auto bytes = get(path);
        if (bytes.isEmpty()) return 92;
        QFile out(local);
        if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) return 94;
        if (remote.contains("cancel.mp4")) {
            if (out.write(bytes.constData(), qMin<qint64>(16384, bytes.size())) <= 0 || !out.flush()) return 94;
            QThread::msleep(7000);
            return 93;
        }
        return out.write(bytes) == bytes.size() && out.flush() ? 0 : 94;
    }
    if (args.size() == 9 && args[5] == "shell" && args[6] == "-T" && args[7] == "-n") {
        std::printf("%lld|1714567596|100|23|81a4|2024-05-01 12:46:36 +0000\n",
                    static_cast<long long>(QFileInfo(path).size()));
        return 0;
    }
    return 91;
}
void adbReads(const QDir &dir, const QString &fixture) {
    auto paths = RunPaths::locate();
    paths.work = dir.filePath("adb-fixture");
    paths.adb = QCoreApplication::applicationFilePath();
    const auto runtime = paths.work + "/runtime";
    for (const auto &d : {paths.work + "/tmp", paths.work + "/home", runtime})
        if (!QDir().mkpath(d)) throw std::runtime_error("ADB fixture runtime");
    const DeviceRef device{"fixture-session", "fixture-only", 2, Connection::Ready, "Synthetic"};
    AdbService adb(paths);
    adb.devices = {device};
    auto env = paths.environment();
    env.insert("PATH", qEnvironmentVariable("PATH"));
    env.insert("PS_P2_LOCAL_ADB", QFileInfo(fixture).absoluteFilePath());
    TestAccess<>::seedAdb(adb, device.sessionId, &env);
    FileObservation f{"/storage/emulated/0", "/storage/emulated/0/DCIM/full.mp4", quint64(QFileInfo(fixture).size()),
                      100, 23, 1714567596, "2024-05-01 12:46:36 +0000", false};
    const auto expected = get(fixture);
    check(!expected.isEmpty(), "06 binary synthetic ADB fixture available");
    {
        queue::PhoneSource trial(adb, queue::PhoneSource::Access::ReadOnly);
        queue::Job j;
        j.source = f;
        j.device = device;
        QTemporaryDir tempDir(runtime + "/trial-input-XXXXXX");
        check(tempDir.isValid(), "06 temp dir for read-only pull");
        const auto dest = tempDir.filePath("source.video");
        std::optional<queue::PullResult> done;
        trial.pull(j, dest, [&](auto r) { done = std::move(r); });
        check(until([&] { return done.has_value(); }) && done->error.isEmpty() && get(dest) == expected,
              "06 actual read-only ADB source streams binary to trial file");
    }
    Preview preview(paths, &adb);
    preview.open(device, f, {}, false, true);
    check(until([&] { return preview.completedCopy(device, f).has_value() && !preview.busy(); }) &&
          get(preview.completedCopy(device, f)->path) == expected,
          "06 actual ADB whole preview decodes its staged input");
    preview.close();
    QString last;
    QObject::connect(&preview, &Preview::message, &preview, [&](const auto &msg) { last = msg; });
    f.path = "/storage/emulated/0/DCIM/cancel.mp4";
    preview.open(device, f, {}, false, true);
    const auto hasPartial = [&] {
        const auto sel = TestAccess<>::previewSelectedLocal(preview);
        return sel && QFileInfo(*sel).size() == 16384;
    };
    const bool seen = until(hasPartial);
    check(seen, "06 ADB whole preview partial observed" + (seen ? QString{} : "：" + last));
    const auto canceled = *TestAccess<>::previewSelectedLocal(preview);
    preview.close();
    check(until([&] { return !QFileInfo::exists(canceled); }) && !adb.active(),
          "06 ADB cancellation removes tracked preview, no actual ADB server");
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (const auto fixture = qEnvironmentVariable("PS_P2_LOCAL_ADB"); !fixture.isEmpty()) return fakeAdb(args, fixture);
    try {
        if ((args.size() != 2 && args.size() != 3) || !QDir().mkpath(args[1])) return 2;
        const QDir dir(QFileInfo(args[1]).absoluteFilePath());
        readCancel(dir, true);
        readCancel(dir, false);
        queueRecoveryAndCleanup(dir);
        if (args.size() == 3) adbReads(dir, args[2]);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL %s\n", e.what());
        return 1;
    }
}
