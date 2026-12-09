#include "mtp/read_cancellation.h"
#include "mtp/transaction.h"
#include "queue/nonroot_replace.h"
#include "queue/queue.h"
#include "common/test_access.h"
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSemaphore>
#include <QThread>
#include <atomic>
#include <cstdio>
#include <stdexcept>

using namespace phoneshrink;
using namespace phoneshrink::queue;
using namespace Qt::StringLiterals;

namespace {
void require(bool ok, const QString &msg) {
    if (!ok) throw std::runtime_error(msg.toStdString());
}
bool until(const std::function<bool()> &pred, int ms = 8000) {
    QElapsedTimer t;
    t.start();
    while (!pred() && t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return pred();
}
void writeBytes(const QString &path, const QByteArray &data) {
    QFile f(path);
    require(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(data) == data.size(), "write fixture");
}

struct NullAdbSource final : Source {
    bool current(const DeviceRef &) const override { return false; }
    void pull(const Job &, const QString &, Done cb) override { cb({u"unused"_s}); }
    void stop() override {}
};

struct FakeMtpState {
    MtpDeviceRef dev{{"SER-R622", "PNP-R622", "MTP Phone"}, "sess-r622", Connection::Ready};
    MtpSnapshot snap{{"vol-1", "dir-1", "obj-1", QByteArray(16, 'a'), QByteArray(16, 'p')},
                     "clip.mp4", "2026-01-01T00:00:00Z", "{B9820000-AE6C-4804-98BA-C57B46965FE7}", 0};
    QByteArray remoteBytes;
    bool failNextWrite = false;
    int truncateCalls = 0;
    int openJournaledCalls = 0;
    int beginCalls = 0;
    QSemaphore *blockInEdit = nullptr;
    QSemaphore *enteredEdit = nullptr;
    QByteArray createdBytes;
};

struct FakeEdit final : mtp::Edit {
    std::shared_ptr<FakeMtpState> st;
    explicit FakeEdit(std::shared_ptr<FakeMtpState> s) : st(std::move(s)) {}
    quint64 freeBytes() override { return 1024ULL * 1024 * 1024; }
    MtpSnapshot observe() override {
        if (st->enteredEdit) st->enteredEdit->release();
        if (st->blockInEdit) st->blockInEdit->acquire();
        auto s = st->snap;
        s.bytes = quint64(st->remoteBytes.size());
        return s;
    }
    QByteArray read(quint64 off, int len) override { return st->remoteBytes.mid(qsizetype(off), len); }
    void streamVisible(const mtp::Chunk &chunk) override { chunk(st->remoteBytes); }
    void begin() override { ++st->beginCalls; }
    bool write(quint64 off, QByteArray bytes) override {
        if (st->failNextWrite) {
            st->failNextWrite = false;
            throw mtp::Failure{{mtp::Code::Disconnected, u"simulated disconnect mid-write"_s}};
        }
        if (qsizetype(off) + bytes.size() > st->remoteBytes.size())
            st->remoteBytes.resize(qsizetype(off) + bytes.size());
        std::memcpy(st->remoteBytes.data() + off, bytes.constData(), size_t(bytes.size()));
        return true;
    }
    void truncate(quint64 bytes) override { ++st->truncateCalls; st->remoteBytes.resize(qsizetype(bytes)); }
    void end() override {}
};

struct FakeDriver final : mtp::Driver {
    std::shared_ptr<FakeMtpState> st;
    explicit FakeDriver(std::shared_ptr<FakeMtpState> s) : st(std::move(s)) {}
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override { return {st->dev}; }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &, const mtp::Ticket &, const std::function<void(mtp::Batch)> &) override { return {}; }
    MtpSnapshot identify(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return st->snap; }
    MtpSnapshot rebind(const MtpOrigin &, const mtp::Ticket &) override { return st->snap; }
    void stream(const MtpDeviceRef &, const mtp::Entry *, const MtpSnapshot *, const mtp::Ticket &, const mtp::Chunk &c) override {
        c(st->remoteBytes);
    }
    void streamCopyReadback(const MtpDeviceRef &, const MtpSnapshot &, const mtp::Ticket &, const mtp::Chunk &c) override {
        const auto half = st->createdBytes.size() / 2;
        if (half > 0) c(st->createdBytes.left(half));
        c(st->createdBytes.mid(half));
    }
    using mtp::Driver::createCopy;
    MtpSnapshot createCopy(const MtpOrigin &origin, const QString &name, queue::VerifiedFile &source, const mtp::Ticket &,
                           const BeforeCreate &beforeCreate, const mtp::Progress &onProgress) override {
        if (beforeCreate && !beforeCreate()) throw mtp::Failure{{mtp::Code::Cancelled, u"cancelled"_s}};
        const auto total = quint64(source.stamp().bytes);
        st->createdBytes.clear();
        if (onProgress) onProgress(0, total);
        for (qint64 at = 0; at < source.stamp().bytes;) {
            const auto part = source.read(at, int(qMin<qint64>(16384, source.stamp().bytes - at)));
            st->createdBytes += part;
            at += part.size();
            if (onProgress) onProgress(quint64(at), total);
        }
        MtpSnapshot out = origin.file;
        out.object.wpdPuid = u"created-puid-f2"_s;
        out.originalName = name;
        out.bytes = total;
        return out;
    }
    QByteArray thumbnail(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return {}; }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &, const mtp::Ticket &) override { return std::make_unique<FakeEdit>(st); }
    std::unique_ptr<mtp::Edit> openJournaledEdit(const MtpOrigin &, const mtp::Ticket &) override {
        ++st->openJournaledCalls;
        return std::make_unique<FakeEdit>(st);
    }
};

void testMtpWriteJournalAndRollback(const QString &root) {
    auto st = std::make_shared<FakeMtpState>();
    const QByteArray origData(128 * 1024, 'O');
    const QByteArray candData(64 * 1024, 'C');
    st->remoteBytes = origData;
    st->snap.bytes = quint64(origData.size());

    mtp::Library lib(nullptr, [st] { return std::make_unique<FakeDriver>(st); });
    bool refreshed = false;
    lib.refreshDevices([&](mtp::Status) { refreshed = true; });
    require(until([&] { return refreshed && lib.current(st->dev); }), "MTP fake device online");
    mtp::TransactionWriter writer(lib, true);
    NullAdbSource adb;

    const auto qDir = root + u"/queue"_s;
    const auto id = freshId(), att = freshId();
    const auto attDir = qDir + u"/jobs/"_s + id + u'/' + att;
    require(QDir().mkpath(attDir), "mkpath attempt");
    const auto origPath = attDir + u"/source.bin"_s;
    const auto candPath = attDir + u"/verified.mp4"_s;
    writeBytes(origPath, origData);
    writeBytes(candPath, candData);
    const media::Cancel never{false};

    Job j;
    j.id = id;
    j.attempt = att;
    j.kind = MediaKind::Video;
    j.mode = OutputMode::PhoneReplace;
    j.state = State::Queued;
    j.keep = true;
    j.mtp = MtpOrigin{st->dev, st->snap};
    j.original = observe(origPath, never).stamp;
    j.backup = j.original;
    j.asset = observe(candPath, never).stamp;
    {
        Store s(qDir);
        require(s.open() && s.write({j}), "seed MTP replace job");
    }

    // First attempt: simulate disconnect mid-write -> job pauses with armed checkpoint persisted!
    st->failNextWrite = true;
    {
        Queue q(qDir, media::Tools{}, adb, {}, &lib, &writer);
        require(q.selectConnectionMode(ConnectionMode::Mtp), "select MTP mode");
        require(q.resume().code == ActionCode::Started, "resume MTP job");
        require(until([&] { return !q.busy() && q.jobs().first().state == State::Paused; }),
                "mid-write disconnect pauses job");
        require(q.jobs().first().writePhase == 1 && q.jobs().first().mtpCheckpoint.has_value(),
                "armed MTP checkpoint persisted on disconnect");

        // Reconnect simulated USB device, request rollback -> resume -> restores original bytes and marks Cancelled!
        refreshed = false;
        lib.refreshDevices([&](mtp::Status) { refreshed = true; });
        require(until([&] { return refreshed && lib.current(st->dev); }), "MTP fake device reconnected");
        require(q.canRequestMtpRollback(q.jobs().first()), "rollback available");
        require(q.requestMtpRollback(id).ok(), "request MTP rollback");
        st->remoteBytes = candData; // Simulate smaller candidate before rollback (P1-10: grow rollback must NOT call truncate)
        st->truncateCalls = 0;
        require(q.resume().code == ActionCode::Started, "resume for rollback");
        require(until([&] { return !q.busy() && q.jobs().first().state == State::Cancelled; }),
                "rollback completes as Cancelled");
        require(st->remoteBytes == origData, "remote phone bytes match original after rollback");
        require(st->truncateCalls == 0, "P1-10 rollback from smaller candidate to larger original skips truncate()");
        require(!q.jobs().first().mtpCheckpoint.has_value() && !q.jobs().first().mtpRollback && q.jobs().first().writePhase == 0,
                "P0-5 RolledBack clears mtpCheckpoint and mtpRollback");
    }
    // Reopen Queue after RolledBack -> 0 corrupt rows!
    {
        Queue reopened(qDir, media::Tools{}, adb, {}, &lib, &writer);
        require(reopened.error().isEmpty() && reopened.corruptRecordIds().isEmpty() && reopened.jobs().size() == 1,
                "P0-5 reopen after RolledBack loads cleanly");
    }

    // H2 P0-5: MTP PhoneReplace Verified clears mtpCheckpoint; restart preserves source.bin backup!
    {
        const auto vDir = root + u"/queue-verified"_s;
        const auto vid = freshId(), vatt = freshId();
        const auto vAttDir = vDir + u"/jobs/"_s + vid + u'/' + vatt;
        require(QDir().mkpath(vAttDir), "mkpath verified attempt");
        writeBytes(vAttDir + u"/source.bin"_s, origData);
        writeBytes(vAttDir + u"/verified.mp4"_s, candData);
        st->remoteBytes = origData;
        st->snap.bytes = quint64(origData.size());
        Job vj;
        vj.id = vid; vj.attempt = vatt; vj.kind = MediaKind::Video;
        vj.mode = OutputMode::PhoneReplace; vj.state = State::Queued; vj.keep = true;
        vj.mtp = MtpOrigin{st->dev, st->snap};
        vj.original = observe(vAttDir + u"/source.bin"_s, never).stamp;
        vj.backup = vj.original;
        vj.asset = observe(vAttDir + u"/verified.mp4"_s, never).stamp;
        { Store s(vDir); require(s.open() && s.write({vj}), "seed verified job"); }
        {
            Queue q(vDir, media::Tools{}, adb, {}, &lib, &writer);
            require(q.selectConnectionMode(ConnectionMode::Mtp) && q.resume().code == ActionCode::Started, "start verified replace");
            require(until([&] { return !q.busy() && q.jobs().first().state == State::Completed; }), "MTP Verified completes");
            require(!q.jobs().first().mtpCheckpoint.has_value() && q.jobs().first().writePhase == 2,
                    "P0-5 Verified clears mtpCheckpoint");
        }
        Queue reopened(vDir, media::Tools{}, adb, {}, &lib, &writer);
        require(reopened.error().isEmpty() && reopened.corruptRecordIds().isEmpty() && reopened.jobs().size() == 1 &&
                reopened.jobs().first().hasLocalBackup() && QFileInfo::exists(vAttDir + u"/source.bin"_s),
                "P0-5 restart after Verified keeps job history and source.bin backup intact");
    }

    // H2 P0-21: Terminal Installed checkpoint recovery tolerates MediaScanner modified timestamp drift via sameEditIdentity().
    {
        st->remoteBytes = candData;
        auto postScanSnap = st->snap;
        postScanSnap.bytes = quint64(candData.size());
        postScanSnap.modified = u"2026-06-15T12:34:56Z"_s; // MediaScanner bumped mtime!
        st->snap = postScanSnap;
        const auto p21Dir = root + u"/p21"_s;
        require(QDir().mkpath(p21Dir), "mkpath p21");
        writeBytes(p21Dir + u"/orig.bin"_s, origData);
        writeBytes(p21Dir + u"/cand.bin"_s, candData);
        auto lo = VerifiedFile::openTrusted(p21Dir + u"/orig.bin"_s, observe(p21Dir + u"/orig.bin"_s, never).stamp);
        auto lc = VerifiedFile::openTrusted(p21Dir + u"/cand.bin"_s, observe(p21Dir + u"/cand.bin"_s, never).stamp);
        MtpWriteRequest req;
        req.jobId = freshId(); req.attempt = freshId();
        req.origin = {st->dev, MtpSnapshot{st->snap.object, st->snap.originalName, u"2026-01-01T00:00:00Z"_s, st->snap.format, quint64(origData.size())}};
        req.original = lo->stamp(); req.candidate = lc->stamp();
        req.lockedOriginal = lo; req.lockedCandidate = lc;
        req.recovery = true;
        auto cpSnap = req.origin.file; cpSnap.bytes = quint64(candData.size());
        req.checkpoint = MtpCheckpoint{cpSnap, quint64(candData.size()), MtpCheckpointKind::Installed, 0, 0, false};
        st->openJournaledCalls = 0;
        std::optional<MtpWriteResult> res;
        writer.run(std::move(req), [](const MtpCheckpoint &) { return true; }, [&](MtpWriteResult r) { res = std::move(r); }, {});
        require(until([&] { return res.has_value(); }) && res->status == MtpWriteStatus::Verified && st->openJournaledCalls == 1,
                "P0-21 terminal Installed checkpoint recovers via sameEditIdentity despite modified timestamp drift");
    }

    // H2 P0-20: Destroying TransactionWriter while in-flight masks all subsequent record/phase/done callbacks (no UAF).
    {
        QSemaphore entered, release;
        st->remoteBytes = origData;
        st->snap.bytes = quint64(origData.size());
        st->enteredEdit = &entered;
        st->blockInEdit = &release;
        const auto p20Dir = root + u"/p20"_s;
        require(QDir().mkpath(p20Dir), "mkpath p20");
        writeBytes(p20Dir + u"/orig.bin"_s, origData);
        writeBytes(p20Dir + u"/cand.bin"_s, candData);
        auto lo = VerifiedFile::openTrusted(p20Dir + u"/orig.bin"_s, observe(p20Dir + u"/orig.bin"_s, never).stamp);
        auto lc = VerifiedFile::openTrusted(p20Dir + u"/cand.bin"_s, observe(p20Dir + u"/cand.bin"_s, never).stamp);
        std::atomic_int lateCalls{0};
        {
            mtp::TransactionWriter tempWriter(lib, true);
            MtpWriteRequest req;
            req.jobId = freshId(); req.attempt = freshId();
            req.origin = {st->dev, st->snap};
            req.original = lo->stamp(); req.candidate = lc->stamp();
            req.lockedOriginal = lo; req.lockedCandidate = lc;
            tempWriter.run(std::move(req),
                [&](const MtpCheckpoint &) { ++lateCalls; return true; },
                [&](MtpWriteResult) { ++lateCalls; },
                [&](const QString &) { ++lateCalls; });
            require(entered.tryAcquire(1, 5000), "P0-20 worker entered observe()");
            lateCalls.store(0); // Reset initial synchronous phase() call; count only post-destruction callbacks!
        } // tempWriter destroyed here while worker is still blocked!
        st->enteredEdit = nullptr;
        st->blockInEdit = nullptr;
        release.release();
        QElapsedTimer settle; settle.start();
        while (settle.elapsed() < 250) { QCoreApplication::processEvents(QEventLoop::AllEvents, 10); QThread::msleep(5); }
        require(lateCalls.load() == 0, "P0-20 ~TransactionWriter masked all late callbacks");
    }

    // F2 P0-03 & P1: TransactionWriter runTracked/publishTracked byte progress + deferred intent + null lockedOriginal + stop() pre-commit cancel.
    {
        const auto f2Dir = root + u"/f2-writer"_s;
        require(QDir().mkpath(f2Dir), "mkpath f2-writer");
        writeBytes(f2Dir + u"/orig.bin"_s, origData);
        writeBytes(f2Dir + u"/cand.bin"_s, candData);
        auto lo = VerifiedFile::openTrusted(f2Dir + u"/orig.bin"_s, observe(f2Dir + u"/orig.bin"_s, never).stamp);
        auto lc = VerifiedFile::openTrusted(f2Dir + u"/cand.bin"_s, observe(f2Dir + u"/cand.bin"_s, never).stamp);

        // 1. runTracked(): deferred PublishIntent runs BEFORE begin() mutation AND progress callback fires monotonically.
        st->remoteBytes = origData;
        st->snap.bytes = quint64(origData.size());
        st->beginCalls = 0;
        bool intentBeforeBegin = false;
        QVector<QPair<quint64, quint64>> runProg;
        std::optional<MtpWriteResult> runRes;
        MtpWriteRequest req;
        req.jobId = freshId(); req.attempt = freshId();
        req.origin = {st->dev, st->snap};
        req.original = lo->stamp(); req.candidate = lc->stamp();
        req.lockedOriginal = lo; req.lockedCandidate = lc;
        writer.run(std::move(req),
                   [](const MtpCheckpoint &) { return true; },
                   [&](MtpWriteResult r) { runRes = std::move(r); },
                   {},
                   [&](quint64 done, quint64 total) { runProg.push_back({done, total}); },
                   [&] { intentBeforeBegin = (st->beginCalls == 0); return true; });
        require(until([&] { return runRes.has_value(); }, 5000) && runRes->status == MtpWriteStatus::Verified,
                "F2 runTracked completes Verified");
        require(intentBeforeBegin && st->beginCalls == 1,
                "F2 deferred writePhase=1 intent fires BEFORE edit->begin() mutation");
        require(!runProg.isEmpty() && runProg.last().first == quint64(candData.size()) &&
                runProg.last().second == quint64(candData.size()),
                "F2 runTracked reports byte progress through write and readback");

        // 2. publishTracked(): works with NULL lockedOriginal (no unnecessary source.bin hashing) + monotonic byte progress.
        QVector<QPair<quint64, quint64>> pubProg;
        std::optional<PullResult> pubRes;
        QJsonObject pubRec;
        bool pubIntentCalled = false;
        Job pubJob;
        pubJob.id = freshId(); pubJob.attempt = freshId(); pubJob.kind = MediaKind::Video;
        pubJob.mode = OutputMode::PhoneCopy;
        pubJob.mtp = MtpOrigin{st->dev, st->snap};
        pubJob.phoneTarget = PhoneTarget{u"clip_PhoneShrink.mp4"_s, {}, {}, false};
        pubJob.original = lo->stamp(); pubJob.asset = lc->stamp();
        writer.publish(pubJob, nullptr, lc, // Explicitly null orig for PhoneCopy!
                       [&](const QJsonObject &rec) { pubRec = rec; return true; },
                       [&](PullResult r) { pubRes = std::move(r); },
                       {},
                       [&] { pubIntentCalled = true; return true; },
                       [&](quint64 done, quint64 total) { pubProg.push_back({done, total}); });
        require(until([&] { return pubRes.has_value(); }, 5000) && pubRes->error.isEmpty() && !pubRec.isEmpty() && pubIntentCalled,
                "F2 publishTracked succeeds with null lockedOriginal");
        require(pubProg.size() >= 2 && pubProg.last().first == quint64(candData.size()) &&
                pubProg.last().second == quint64(candData.size()),
                "F2 publishTracked reports monotonic byte progress across createCopy and readback");

        // 3. TransactionWriter::stop() cancels an uncommitted operation cleanly before mutation!
        QSemaphore enteredStop, releaseStop;
        st->remoteBytes = origData;
        st->snap.bytes = quint64(origData.size());
        st->enteredEdit = &enteredStop;
        st->blockInEdit = &releaseStop;
        st->beginCalls = 0;
        std::optional<MtpWriteResult> stopRes;
        MtpWriteRequest stopReq;
        stopReq.jobId = freshId(); stopReq.attempt = freshId();
        stopReq.origin = {st->dev, st->snap};
        stopReq.original = lo->stamp(); stopReq.candidate = lc->stamp();
        stopReq.lockedOriginal = lo; stopReq.lockedCandidate = lc;
        writer.run(std::move(stopReq),
                   [](const MtpCheckpoint &) { return true; },
                   [&](MtpWriteResult r) { stopRes = std::move(r); },
                   {});
        require(enteredStop.tryAcquire(1, 5000), "F2 stop test worker entered observe()");
        writer.stop();
        st->enteredEdit = nullptr;
        st->blockInEdit = nullptr;
        releaseStop.release();
        require(until([&] { return stopRes.has_value(); }, 5000) &&
                stopRes->status == MtpWriteStatus::Paused && stopRes->noRemoteMutation && st->beginCalls == 0,
                "F2 TransactionWriter::stop() cancels uncommitted operation with noRemoteMutation=true");
    }
}

void testH2AdbAndCancellation(const QString &root) {
    // H2 P0-22 & P1-2: CancelDispatcher::disarm() immediately drops captured shared_ptr & immortal registry is safe.
    {
        mtp::CancelDispatcher disp;
        auto token = std::make_shared<std::atomic_bool>(true);
        auto sentinel = std::make_shared<int>(42);
        std::weak_ptr<int> weak = sentinel;
        std::atomic_int fired{0};
        disp.arm(token, [sentinel, &fired] { ++fired; });
        require(until([&] { return fired.load() >= 1; }, 2000), "CancelDispatcher invoked cancelFn");
        sentinel.reset();
        disp.disarm();
        require(weak.expired(), "P1-2 CancelDispatcher::disarm() immediately released captured objects");
    }

    // H2 P1-1: 3 quarantined workers full + stalled Inventory cancels after 3s grace period with Code::ScanStalled.
    {
        struct HangDriver final : mtp::Driver {
            QSemaphore *release;
            std::atomic_int *entered;
            HangDriver(QSemaphore *r, std::atomic_int *e) : release(r), entered(e) {}
            QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override {
                ++(*entered);
                release->tryAcquire(1, 12000);
                return {};
            }
            void forget(const MtpDeviceRef &) override {}
            mtp::Status scan(const MtpDeviceRef &, const mtp::Ticket &, const std::function<void(mtp::Batch)> &) override { return {}; }
            MtpSnapshot identify(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return {}; }
            MtpSnapshot rebind(const MtpOrigin &, const mtp::Ticket &) override { return {}; }
            void stream(const MtpDeviceRef &, const mtp::Entry *, const MtpSnapshot *, const mtp::Ticket &, const mtp::Chunk &) override {}
            QByteArray thumbnail(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return {}; }
            std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &, const mtp::Ticket &) override { return {}; }
        };
        QSemaphore release;
        std::atomic_int entered{0};
        {
            mtp::Library qlib(nullptr, [&] { return std::make_unique<HangDriver>(&release, &entered); });
            for (int k = 0; k < 4; ++k) {
                std::optional<mtp::Status> st;
                const int before = entered.load();
                auto t = qlib.refreshDevices([&](mtp::Status s) { st = std::move(s); });
                require(until([&] { return entered.load() > before; }, 2000), "stalled inventory entered worker");
                mtp::Library::cancel(t);
                require(until([&] { return st.has_value(); }, 5000) && st->code == mtp::Code::ScanStalled,
                        "P1-1 stalled Inventory returns ScanStalled even when 3 quarantine slots are full");
            }
        } // ~Library() with quarantined threads exits cleanly (P0-22).
        release.release(4);
    }

    // H2 P0-7, P0-8, P0-11, P1-2, P1-8: Real AdbService + fake ADB executable (self-reexec via PS_H2_FAKE_ADB).
    const auto adbDir = root + u"/h2-adb"_s;
    for (const auto &d : {adbDir + u"/tmp"_s, adbDir + u"/home"_s, adbDir + u"/runtime"_s}) require(QDir().mkpath(d), "mkpath adb");
    auto paths = RunPaths::locate();
    paths.work = adbDir;
    paths.adb = QCoreApplication::applicationFilePath();
    const DeviceRef dev{u"h2-sess"_s, "H2SER", 7, Connection::Ready, u"H2Phone"_s};

    const QString helperFile = adbDir + u"/fake-helper"_s;
    const QString origFile = adbDir + u"/source.bin"_s;
    const QString outFile = adbDir + u"/verified.mp4"_s;
    const QByteArray origBytes(4096, 'A'), outBytes(1024, 'B');
    writeBytes(helperFile, "fake-aarch64-helper");
    writeBytes(origFile, origBytes);
    writeBytes(outFile, outBytes);
    const media::Cancel never{false};

    auto makeAdb = [&](const QString &mode, const QString &logFile) {
        auto svc = std::make_unique<AdbService>(paths);
        svc->devices = {dev};
        auto env = paths.environment();
        env.insert(u"PS_H2_FAKE_ADB"_s, mode);
        env.insert(u"PS_H2_LOG"_s, logFile);
        TestAccess<>::seedAdb(*svc, dev.sessionId, &env);
        return svc;
    };

    // P0-7: NonRootReplace::cancelStaging() during staging exits cleanly with finite shell calls (no infinite loop).
    {
        const QString logPath = adbDir + u"/p07.log"_s;
        auto adb = makeAdb(u"p07"_s, logPath);
        NonRootReplace nr(*adb, helperFile);
        Job j;
        j.id = freshId(); j.attempt = freshId(); j.kind = MediaKind::Video;
        j.mode = OutputMode::PhoneReplace; j.writePhase = 1; j.device = dev;
        j.source = {"/storage/emulated/0", "/storage/emulated/0/DCIM/clip.mp4", quint64(origBytes.size()), 70, 11, 1715000000, "2024-05-01 00:00:00 +0000", false};
        j.original = observe(origFile, never).stamp;
        j.asset = observe(outFile, never).stamp;
        std::optional<PullResult> res;
        nr.run(j, outFile, [&](PullResult r) { res = std::move(r); }, [&](const QString &p) {
            if (p.contains(u"传入免 Root 助手"_s)) nr.cancelStaging();
        });
        require(until([&] { return res.has_value(); }, 5000), "P0-7 cancelStaging finishes promptly without infinite loop");
        require(res->noRemoteMutation, "P0-7 cancelStaging reports noRemoteMutation=true");
        QFile logF(logPath); require(logF.open(QIODevice::ReadOnly), "read p07 log");
        const auto lines = logF.readAll().trimmed().split('\n');
        require(lines.size() <= 4, "P0-7 bounded ADB calls (no infinite discardUncommittedScratch loop)");
    }

    // P0-11 + P1-8: NonRootReplace::visible() calls cleanScratch() (removing $d/intent & $d) and preserves observed + uses content call.
    {
        const QString logPath = adbDir + u"/p011.log"_s;
        auto adb = makeAdb(u"p011"_s, logPath);
        NonRootReplace nr(*adb, helperFile);
        Job j;
        j.id = freshId(); j.attempt = freshId(); j.kind = MediaKind::Video;
        j.mode = OutputMode::PhoneReplace; j.writePhase = 1; j.device = dev;
        j.source = {"/storage/emulated/0", "/storage/emulated/0/DCIM/clip.mp4", quint64(origBytes.size()), 70, 11, 1715000000, "2024-05-01 00:00:00 +0000", false};
        j.original = observe(origFile, never).stamp;
        j.asset = observe(outFile, never).stamp;
        std::optional<PullResult> res;
        nr.run(j, outFile, [&](PullResult r) { res = std::move(r); });
        require(until([&] { return res.has_value(); }, 6000) && res->error.isEmpty() && res->adbResult.has_value() &&
                res->galleryRefresh == GalleryRefresh::Requested && res->notice.isEmpty(),
                "P0-11 visible() -> cleanScratch() completes cleanly with observed adbResult");
        QFile logF(logPath); require(logF.open(QIODevice::ReadOnly), "read p011 log");
        const auto log = logF.readAll();
        require(log.contains("CLEANED_CALLED") && log.contains("CONTENT_CALL_SEEN"),
                "P0-11 cleanScratch removed /data/local/tmp dir and P1-8 used content call scan_file");
    }

    // P0-8: PhoneSource::stop() cancelling freezeDirectory() wakes Queue cleanly (no permanent deadlock).
    {
        const QString logPath = adbDir + u"/p08.log"_s;
        auto adb = makeAdb(u"p08"_s, logPath);
        PhoneSource phoneSrc(*adb, PhoneSource::Access::ReadWrite);
        const auto qDir = adbDir + u"/p08-queue"_s;
        const auto id = freshId(), att = freshId();
        const auto attDir = qDir + u"/jobs/"_s + id + u'/' + att;
        require(QDir().mkpath(attDir), "mkpath p08");
        writeBytes(attDir + u"/source.bin"_s, origBytes);
        writeBytes(attDir + u"/verified.mp4"_s, outBytes);
        Job j;
        j.id = id; j.attempt = att; j.kind = MediaKind::Video; j.mode = OutputMode::PhoneCopy;
        j.state = State::Queued; j.device = dev;
        j.source = {"/storage/emulated/0", "/storage/emulated/0/DCIM/clip.mp4", quint64(origBytes.size()), 70, 11, 1715000000, "2024-05-01 00:00:00 +0000", false};
        j.phoneTarget = PhoneTarget{u"clip_PhoneShrink.mp4"_s, {}, {}, false};
        j.original = observe(attDir + u"/source.bin"_s, never).stamp;
        j.asset = observe(attDir + u"/verified.mp4"_s, never).stamp;
        { Store s(qDir); require(s.open() && s.write({j}), "seed p08 job"); }
        Queue q(qDir, media::Tools{}, phoneSrc);
        require(q.resume().code == ActionCode::Started, "start p08 job entering freezeDirectory()");
        require(until([&] { return q.busy() && QFileInfo::exists(logPath); }, 4000), "freezeDirectory() shell started");
        q.pause();
        require(until([&] { return !q.busy() && q.jobs().first().state == State::Paused; }, 3000),
                "P0-8 PhoneSource::stop() during freezeDirectory() unblocks Queue cleanly with no deadlock");
    }
}

int fakeH2Adb(const QString &mode, const QString &logPath, const QStringList &args) {
    auto appendLog = [&](const QByteArray &line) {
        QFile f(logPath);
        if (f.open(QIODevice::WriteOnly | QIODevice::Append)) f.write(line + "\n");
    };
    const int shellIdx = args.indexOf(u"shell"_s);
    const int pushIdx = args.indexOf(u"push"_s);
    if (pushIdx >= 0) {
        appendLog("PUSH");
        if (mode == u"p07"_s) { QThread::msleep(3000); return 1; }
        return 0;
    }
    if (shellIdx >= 0) {
        const QString script = args.last();
        appendLog("SHELL");
        if (mode == u"p08"_s) { QThread::msleep(5000); return 1; }
        if (script.contains(u"echo GONE"_s)) { appendLog("GONE_CALLED"); std::puts("GONE"); return 0; }
        if (script.contains(u"echo CLEANED"_s)) {
            if (script.contains(u"$d/intent"_s) && script.contains(u"rmdir \"$d\""_s)) appendLog("CLEANED_CALLED");
            std::puts("CLEANED");
            return 0;
        }
        if (script.contains(u"echo UPLOAD"_s)) { std::puts("UPLOAD"); return 0; }
        if (script.contains(u"chmod 700 \"$d/replace\""_s)) { return 0; }
        if (script.contains(u"exec ./replace inspect"_s)) { std::puts("OLD"); return 0; }
        if (script.contains(u"exec ./replace write"_s)) { std::puts("DONE"); return 0; }
        if (script.contains(u"echo CHECKED"_s)) {
            if (script.contains(u"content call --uri content://media/ --method scan_file"_s)) appendLog("CONTENT_CALL_SEEN");
            std::puts("1024|1715000010|70|11|81a4|2024-05-01 00:00:10 +0000");
            std::puts("CHECKED");
            return 0;
        }
    }
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    const auto args = app.arguments();
    if (const auto fakeMode = qEnvironmentVariable("PS_H2_FAKE_ADB"); !fakeMode.isEmpty())
        return fakeH2Adb(fakeMode, qEnvironmentVariable("PS_H2_LOG"), args);
    if (args.size() != 3 || (args[1] != u"mtp" && args[1] != u"r622-mtp")) return 2;
    try {
        const auto root = QFileInfo(args[2]).absoluteFilePath();
        require(QDir().mkpath(root), "mkpath root");
        testMtpWriteJournalAndRollback(root);
        testH2AdbAndCancellation(root);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "r622_regression_checks failed: %s\n", e.what());
        return 1;
    }
    return 0;
}
