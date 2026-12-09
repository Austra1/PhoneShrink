#include "mtp/library.h"
#include "mtp/read_cancellation.h"
#include "runtime/local_path.h"
#include <windows.h>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QSemaphore>
#include <QTimer>
#include <QUuid>
#include <mutex>

namespace phoneshrink::mtp {
namespace {
Status cancelled() { return {Code::Cancelled, "已取消文件传输操作"}; }
Status disconnected() { return {Code::Disconnected, "文件传输设备已断开，请重新选择"}; }
Status stalledScan() { return {Code::ScanStalled, "Windows 驱动尚未结束扫描。请重新连接手机，再查找设备。"}; }
Status stalledRead() { return {Code::ScanStalled, "Windows 驱动尚未结束读取。请重新连接手机，再查找设备。"}; }
}
struct Library::Worker {
    Factory factory;
    std::unique_ptr<Driver> driver;
    std::atomic_bool retired = false;
    QHash<quint64, Done> completions;
    std::mutex ownerLock;
    Library *owner = nullptr;
    bool post(std::function<void(Library &)> fn) {
        std::lock_guard g(ownerLock);
        return owner && QMetaObject::invokeMethod(owner, [r = owner, fn = std::move(fn)] { fn(*r); }, Qt::QueuedConnection);
    }
    void detach() { std::lock_guard g(ownerLock); owner = nullptr; }
};
struct Library::Read { enum Phase { Waiting, Reading, Returned, Abandoned }; std::atomic<Phase> phase = Waiting; };
void Library::cancel(const Ticket &t) { if (t) { t->store(true); CancelDispatcher::notifyAll(); } }
Library::Library(QObject *parent, Factory factory) : QObject(parent) { startWorker(std::move(factory)); }
void Library::startWorker(Factory factory) {
    io = std::make_shared<Worker>(); thread = new QThread; dispatch = new QObject;
    io->factory = std::move(factory); io->owner = this; dispatch->moveToThread(thread);
    connect(thread, &QThread::finished, dispatch, [io = io] { io->driver.reset(); }, Qt::DirectConnection);
    connect(thread, &QThread::finished, dispatch, &QObject::deleteLater);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater, Qt::QueuedConnection);
    thread->start();
}
Library::~Library() {
    io->detach(); io->completions.clear();
    for (auto &w : all) cancel(w.lock());
    thread->quit(); if (thread->wait(500)) delete thread;
}
Ticket Library::issue(bool browse) {
    auto t = std::make_shared<std::atomic_bool>(false);
    all.removeIf([](const auto &w) { return w.expired(); }); all << t;
    if (browse) { browsing.removeIf([](const auto &w) { return w.expired(); }); browsing << t; }
    return t;
}
quint64 Library::run(Ticket t, std::function<void(Driver &)> job, Done done, MtpDeviceRef device) {
    deviceWork.removeIf([](const auto &x) { return x.second.expired(); });
    if (device.ready()) deviceWork << qMakePair(device, std::weak_ptr<std::atomic_bool>(t));
    const auto id = ++requestId; io->completions.insert(id, std::move(done));
    QMetaObject::invokeMethod(dispatch, [io = io, id, t, job = std::move(job), device]() mutable {
        if (io->retired) return;
        Status result;
        try { if (*t) throw Failure{cancelled()}; if (!io->driver) io->driver = io->factory(); job(*io->driver); }
        catch (const Failure &e) { result = e.status; }
        catch (const std::exception &e) { result = {Code::Io, QString::fromUtf8(e.what())}; }
        job = {};
        if (*t) result = cancelled();
        if (io->retired) return;
        if (result.code == Code::Disconnected && device.ready() && io->driver) io->driver->forget(device);
        io->post([io, id, t, result, device](Library &owner) mutable {
            if (io->retired || !io->completions.contains(id)) return;
            auto cb = io->completions.take(id);
            if (device.ready() && !owner.current(device)) { if (cb) cb(disconnected()); return; }
            if (*t) { if (cb) cb(cancelled()); return; }
            if (result.code == Code::Disconnected && device.ready()) owner.disconnect(device);
            if (cb) cb(device.ready() && !owner.current(device) ? disconnected() : result);
        });
    }, Qt::QueuedConnection);
    return id;
}
int Library::activeQuarantined() const { int n = 0; for (const auto &w : quarantined) if (w && !w->isFinished()) ++n; return n; }
bool Library::quarantineAvailable() const { return activeQuarantined() < maxQuarantinedWorkers; }
bool Library::scanAvailable() const { return quarantineAvailable(); }
void Library::runRead(Ticket t, const MtpDeviceRef &device, std::function<void(Driver &)> read, Done done, ReadKind kind) {
    const auto stalled = kind == ReadKind::Inventory ? Status{Code::ScanStalled, "Windows 驱动尚未结束查找文件传输设备。"}
        : kind == ReadKind::Scan ? stalledScan() : stalledRead();
    if (kind != ReadKind::Inventory && !scanAvailable()) {
        QMetaObject::invokeMethod(this, [t, stalled, done = std::move(done)] { if (done) done(*t ? cancelled() : stalled); }, Qt::QueuedConnection);
        return;
    }
    auto *watch = new QTimer(this); auto state = std::make_shared<Read>();
    const auto id = run(t, [worker = io, state, t, read = std::move(read)](Driver &d) {
        auto waiting = Read::Waiting;
        if (!state->phase.compare_exchange_strong(waiting, Read::Reading)) throw Failure{cancelled()};
        struct Release { Read &s; Worker &w; ~Release() { auto a = Read::Reading; if (!s.phase.compare_exchange_strong(a, Read::Returned)) w.retired = true; } } release{*state, *worker};
        if (*t) throw Failure{cancelled()};
        read(d);
    }, [watch, done = std::move(done)](Status s) { watch->stop(); watch->deleteLater(); if (done) done(std::move(s)); }, device);
    auto clock = std::make_shared<QElapsedTimer>();
    connect(watch, &QTimer::timeout, this, [this, worker = io, t, state, id, clock, stalled, kind] {
        if (!*t) return;
        if (!clock->isValid()) clock->start();
        auto phase = state->phase.load();
        if (phase == Read::Reading && clock->elapsed() < 3000) return;
        while (phase == Read::Reading || phase == Read::Waiting) {
            if (phase == Read::Reading && !quarantineAvailable()) {
                if (auto cb = worker->completions.take(id)) cb(stalled);
                return;
            }
            if (!state->phase.compare_exchange_weak(phase, Read::Abandoned)) continue;
            if (phase == Read::Reading) quarantineRead(id, stalled, kind);
            else if (auto cb = worker->completions.take(id)) cb(cancelled());
            return;
        }
    });
    watch->start(25);
}
void Library::quarantineRead(quint64 request, const Status &stalled, ReadKind kind) {
    auto old = io; old->retired = true; old->detach();
    quarantined.removeIf([](const QPointer<QThread> &w) { return !w || w->isFinished(); });
    quarantined.append(thread); thread->quit(); startWorker(old->factory);
    auto pending = std::exchange(old->completions, {});
    clearSelection(); found.clear(); foundProblems = {}; noEditSessions.clear();
    if (auto cb = pending.take(request)) cb(stalled);
    for (auto &cb : pending) if (cb) cb(disconnected());
    if (kind != ReadKind::Inventory) emit scanSessionLost(stalled.detail);
    emit devicesChanged();
    if (kind == ReadKind::Inventory) emit inventorySessionLost();
}
Ticket Library::refreshDevices(Done done) {
    auto t = issue(); const auto req = ++inventoryRequest; auto out = std::make_shared<Inventory>();
    runRead(t, {}, [t, out](Driver &d) { *out = d.probeInventory(t); },
        [this, req, out, done = std::move(done)](Status s) {
            if (req != inventoryRequest) { if (done) done(cancelled()); return; }
            if (s.ok()) foundProblems = out->problems;
            if (s.ok() && (found != out->devices || noEditSessions != out->noInPlaceEditSessions)) {
                found = std::move(out->devices); noEditSessions = std::move(out->noInPlaceEditSessions);
                for (const auto &x : deviceWork) if (!current(x.first)) cancel(x.second.lock());
                if (chosen.generation && !current(chosen.device)) clearSelection();
                emit devicesChanged();
            }
            if (done) done(s);
        }, ReadKind::Inventory);
    return t;
}
bool Library::current(const MtpDeviceRef &ref) const { return ref.ready() && reconnect(ref.key) == ref; }
std::optional<MtpDeviceRef> Library::reconnect(const MtpDeviceKey &key) const {
    std::optional<MtpDeviceRef> exact;
    for (const auto &d : found) {
        if (!d.ready() || d.key != key) continue;
        if (exact) return {};
        exact = d;
    }
    if (exact) return exact;
    if (key.usbSerial.isEmpty()) return {};
    std::optional<MtpDeviceRef> bySerial;
    for (const auto &d : found) {
        if (!d.ready() || d.key.usbSerial != key.usbSerial || d.key.model != key.model) continue;
        if (bySerial) return {};
        bySerial = d;
    }
    return bySerial;
}
void Library::clearSelection() { for (auto &w : browsing) cancel(w.lock()); browsing.clear(); chosen = {}; }
Scope Library::select(const MtpDeviceRef &d) { clearSelection(); if (current(d)) chosen = {d, ++sequence}; return chosen; }
bool Library::live(const Scope &s) const { return s.generation && s == chosen && current(s.device); }
void Library::disconnect(const MtpDeviceRef &r) {
    const auto removed = found.removeAll(r);
    for (const auto &x : deviceWork) if (x.first == r) cancel(x.second.lock());
    if (chosen.device == r) clearSelection();
    if (!removed) return;
    ++inventoryRequest;
    QMetaObject::invokeMethod(dispatch, [io = io, r] { if (!io->retired && io->driver) io->driver->forget(r); }, Qt::QueuedConnection);
    emit devicesChanged();
}
Ticket Library::scan(Scope scope, std::function<void(Scope, Batch)> delta, Done done) {
    auto t = issue(true); if (!live(scope)) cancel(t);
    auto space = std::make_shared<QSemaphore>(4);
    runRead(t, scope.device, [io = io, scope, t, space, delta = std::move(delta)](Driver &d) {
        const auto s = d.scan(scope.device, t, [io, t, scope, space, delta](Batch batch) {
            while (!*t && !space->tryAcquire(1, 25)) {}
            if (*t) throw Failure{cancelled()};
            if (!io->post([scope, t, space, delta, batch = std::move(batch)](Library &owner) mutable {
                space->release(); if (!*t && owner.live(scope) && delta) delta(scope, std::move(batch));
            })) { space->release(); throw Failure{cancelled()}; }
        });
        if (!s.ok()) throw Failure{s};
    }, [this, scope, done = std::move(done)](Status s) { if (done) done(!live(scope) && s.ok() ? cancelled() : s); }, ReadKind::Scan);
    return t;
}
Ticket Library::scanFolder(Scope scope, Folder folder, std::function<void(Status, QVector<Entry>)> done) {
    auto t = issue(true); if (!live(scope)) cancel(t);
    auto rows = std::make_shared<QVector<Entry>>();
    runRead(t, scope.device, [scope, t, folder = std::move(folder), rows](Driver &d) {
        if (const auto s = d.scanFolder(scope.device, folder, t, *rows); !s.ok()) throw Failure{s};
    }, [this, scope, rows, done = std::move(done)](Status s) {
        if (s.ok() && !live(scope)) s = cancelled();
        if (done) done(s, s.ok() ? std::move(*rows) : QVector<Entry>{});
    }, ReadKind::Scan);
    return t;
}
Ticket Library::identify(Scope scope, QVector<Entry> rows, MediaKind kind, SelectionDone done) {
    return identifyRows(scope, std::move(rows), kind, false, [done = std::move(done)](Status s, MtpSelection sel, QVector<RejectedEntry>) { if (done) done(std::move(s), std::move(sel)); });
}
Ticket Library::identifyForExport(Scope scope, QVector<Entry> rows, MediaKind kind, ExportSelectionDone done) {
    return identifyRows(scope, std::move(rows), kind, true, std::move(done));
}
Ticket Library::identifyRows(Scope scope, QVector<Entry> rows, MediaKind kind, bool permitPartial, ExportSelectionDone done) {
    auto t = issue(true); if (!live(scope)) cancel(t);
    auto out = std::make_shared<MtpSelection>(MtpSelection{scope.device, {}, kind, scope.generation});
    auto rejected = std::make_shared<QVector<RejectedEntry>>();
    runRead(t, scope.device, [t, scope, rows = std::move(rows), out, rejected, permitPartial](Driver &d) {
        for (const auto &r : rows) {
            if (*t) throw Failure{cancelled()};
            try {
                if (r.type != (out->kind == MediaKind::Image ? EntryType::Image : EntryType::Video))
                    throw Failure{{Code::Identity, "媒体类型已变化，请刷新并重新选择"}};
                auto captured = d.identify(scope.device, r, t);
                if (!captured.valid()) throw Failure{{Code::Identity, "对象没有可核对的稳定身份，请重新选择"}};
                out->files << std::move(captured);
            } catch (const Failure &e) {
                const auto c = e.status.code;
                if (!permitPartial || !(c == Code::Identity || c == Code::NotFound || c == Code::Permission || c == Code::Unsupported || c == Code::Unavailable)) throw;
                rejected->push_back({r, e.status});
            }
        }
    }, [this, scope, out, rejected, done = std::move(done)](Status s) {
        if (s.ok() && !live(scope)) s = cancelled();
        if (done) done(s, s.ok() ? std::move(*out) : MtpSelection{}, s.ok() ? std::move(*rejected) : QVector<RejectedEntry>{});
    });
    return t;
}
Ticket Library::checkPreview(Scope scope, Entry row, Done done) {
    auto t = issue(true); if (!live(scope)) cancel(t);
    runRead(t, scope.device, [t, scope, row = std::move(row)](Driver &d) { d.checkPreview(scope.device, row, t); },
        [this, scope, done = std::move(done)](Status s) { if (done) done(s.ok() && !live(scope) ? cancelled() : s); });
    return t;
}
Ticket Library::rebind(MtpOrigin origin, Done done) {
    auto t = issue(); const auto dev = reconnect(origin.device.key);
    if (!dev) { QMetaObject::invokeMethod(this, [t, done = std::move(done)] { if (done) done(*t ? cancelled() : disconnected()); }, Qt::QueuedConnection); return t; }
    origin.device = *dev; const auto r = origin.device;
    runRead(t, r, [origin = std::move(origin), t](Driver &d) {
        if (!origin.file.valid()) throw Failure{{Code::Identity, "源文件缺少可复核的快照"}};
        if (d.rebind(origin, t) != origin.file) throw Failure{{Code::Identity, "源对象快照已变化；不会按同名重绑"}};
    }, [this, r, done = std::move(done)](Status s) { if (done) done(s.ok() && !current(r) ? disconnected() : s); });
    return t;
}
Ticket Library::locateEdited(Scope scope, MtpSnapshot observed, std::function<void(Status, Entry)> done) {
    auto t = issue(true); if (!live(scope)) cancel(t); auto row = std::make_shared<Entry>();
    runRead(t, scope.device, [t, origin = MtpOrigin{scope.device, std::move(observed)}, row](Driver &d) { *row = d.locateEdited(origin, t); },
        [this, scope, row, done = std::move(done)](Status s) { if (s.ok() && !live(scope)) s = cancelled(); if (done) done(s, s.ok() ? std::move(*row) : Entry{}); });
    return t;
}
void Driver::streamPrefix(const MtpDeviceRef &device, const Entry &entry, const Ticket &t, quint64 limit, const Prefix &consume) {
    struct Done {}; quint64 used = 0;
    try {
        stream(device, &entry, nullptr, t, [&](const QByteArray &data) {
            if (*t) throw Failure{cancelled()};
            const auto n = qMin(quint64(data.size()), limit - used); used += n;
            if (!consume(data.first(qsizetype(n))) || used == limit) throw Done{};
        });
    } catch (const Done &) { return; }
    if (used != limit) throw Failure{{Code::Io, "GIF 预览流提前结束"}};
}
Ticket Library::thumbnail(Scope scope, Entry entry, ThumbnailDone done) {
    auto t = issue(true); if (!live(scope)) cancel(t); auto bytes = std::make_shared<QByteArray>();
    runRead(t, scope.device, [scope, entry = std::move(entry), t, bytes](Driver &d) { *bytes = d.thumbnail(scope.device, entry, t); },
        [this, scope, bytes, done = std::move(done)](Status s) { if (s.ok() && !live(scope)) s = cancelled(); if (done) done(s, s.ok() ? std::move(*bytes) : QByteArray{}); });
    return t;
}
Ticket Library::previewPrefix(Scope scope, Entry entry, quint64 limit, Prefix consume, Done done, Prefix acceptThumb) {
    auto t = issue(true); if (!live(scope)) cancel(t);
    runRead(t, scope.device, [scope, entry = std::move(entry), t, limit, consume = std::move(consume), acceptThumb = std::move(acceptThumb)](Driver &d) {
        if (!limit || limit > entry.view.bytes) throw Failure{{Code::Unavailable, "没有可读取的预览数据"}};
        if (acceptThumb) {
            QByteArray native;
            try { native = d.thumbnail(scope.device, entry, t); } catch (const Failure &e) { if (e.status.code != Code::Unavailable) throw; }
            if (*t) throw Failure{cancelled()};
            if (!native.isEmpty() && acceptThumb(native)) return;
        }
        d.streamPrefix(scope.device, entry, t, limit, consume);
        if (*t) throw Failure{cancelled()};
    }, [this, scope, done = std::move(done)](Status s) { if (done) done(s.ok() && !live(scope) ? cancelled() : s); });
    return t;
}
Ticket Library::exportFile(std::optional<Scope> scope, MtpOrigin origin, std::optional<Entry> row,
                           QString local, Progress progress, Done done) {
    auto t = issue(scope.has_value()); if (scope ? !live(*scope) : !current(origin.device)) cancel(t);
    const auto device = origin.device;
    struct TempFile {
        QString path; bool accepted = false;
        ~TempFile() { if (!accepted && !path.isEmpty()) QFile::remove(runtime::fileApiPath(path)); }
    };
    auto staged = std::make_shared<TempFile>();
    staged->path = QDir(QFileInfo(local).absolutePath()).filePath(".phoneshrink-mtp-" + QUuid::createUuid().toString(QUuid::Id128));
    runRead(t, device, [io = io, t, origin = std::move(origin), row = std::move(row), local, progress, staged](Driver &d) {
        const auto expected = row ? row->view.bytes : origin.file.bytes;
        if (!row && !origin.file.valid()) throw Failure{{Code::Identity, "源文件缺少可复核的快照"}};
        if (!expected || expected > quint64(std::numeric_limits<qint64>::max() / 2) || !QDir::isAbsolutePath(local) ||
            QFileInfo::exists(runtime::fileApiPath(local)))
            throw Failure{{Code::Io, "需要尚未占用的本地临时文件和有效源大小"}};
        QFile tmp(runtime::fileApiPath(staged->path));
        if (!tmp.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            throw Failure{{Code::Io, "无法打开电脑暂存：" + tmp.errorString()}};
        quint64 count = 0; QElapsedTimer clock; clock.start();
        d.stream(origin.device, row ? &*row : nullptr, row ? nullptr : &origin.file, t, [&](const QByteArray &chunk) {
            if (*t) throw Failure{cancelled()};
            if (quint64(chunk.size()) > expected - count || tmp.write(chunk) != chunk.size()) throw Failure{{Code::Io, "流大小或电脑写入不符"}};
            count += quint64(chunk.size());
            if (progress && (count == expected || clock.elapsed() >= 100)) {
                clock.restart(); io->post([io, t, progress, count, expected](Library &) { if (!io->retired && !*t) progress(count, expected); });
            }
        });
        if (*t) throw Failure{cancelled()};
        if (count != expected || !tmp.flush()) throw Failure{{Code::Io, "下载不完整或电脑暂存无法刷盘"}};
        tmp.close();
    }, [this, t, device, scope, staged, local, done = std::move(done)](Status s) mutable {
        if (s.ok() && !(scope ? live(*scope) : current(device))) s = disconnected();
        if (s.ok()) {
            const auto srcW = runtime::fileApiPath(staged->path), dstW = runtime::fileApiPath(local);
            static constexpr DWORD kBackoffMs[] = {25, 50, 100, 150, 200};
            bool moved = false;
            for (int attempt = 0; attempt <= 5; ++attempt) {
                if (*t) { s = cancelled(); break; }
                if (MoveFileExW(reinterpret_cast<LPCWSTR>(srcW.utf16()), reinterpret_cast<LPCWSTR>(dstW.utf16()), MOVEFILE_WRITE_THROUGH)) {
                    moved = true;
                    break;
                }
                const DWORD err = GetLastError();
                const bool retryable = err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED || err == ERROR_LOCK_VIOLATION;
                if (attempt == 5 || !retryable) break;
                const DWORD delay = kBackoffMs[attempt];
                for (DWORD slept = 0; slept < delay && !*t; slept += 15) Sleep(qMin<DWORD>(15, delay - slept));
            }
            if (s.ok() && !moved) s = {Code::Io, "无法发布电脑副本；未覆盖已有文件"};
        }
        if (s.ok()) staged->accepted = true;
        staged.reset(); if (done) done(s);
    });
    return t;
}
Ticket Library::preview(Scope s, Entry r, QString l, Progress p, Done d) {
    return exportFile(s, {s.device, {}}, std::move(r), std::move(l), std::move(p), std::move(d));
}
Ticket Library::fetch(MtpOrigin o, QString l, Progress p, Done d) { return exportFile({}, std::move(o), {}, std::move(l), std::move(p), std::move(d)); }
void Library::pull(MtpOrigin o, const QString &l, queue::MtpSource::Done d) { pullTracked(std::move(o), l, std::move(d), {}); }
void Library::pullTracked(MtpOrigin origin, const QString &local, queue::MtpSource::Done done, mtp::Progress progress) {
    if (pulling) { QMetaObject::invokeMethod(this, [done = std::move(done)] { done({"前一项文件传输拉取尚未结束"}); }, Qt::QueuedConnection); return; }
    if (!current(origin.device)) { QMetaObject::invokeMethod(this, [done = std::move(done)] { done({disconnected().detail, true}); }, Qt::QueuedConnection); return; }
    pulling = fetch(std::move(origin), local, std::move(progress), [this, done = std::move(done)](Status s) {
        pulling.reset(); done({s.detail, s.code == Code::Disconnected || s.code == Code::ScanStalled, queue::GalleryRefresh::NotAttempted, s.code == Code::Identity});
    });
}
void Library::stop() { cancel(pulling); }
Ticket Library::edit(MtpOrigin origin, EditWork work, Done done, bool journaled) {
    return editTracked(std::move(origin), [work = std::move(work)](Edit &e, const OwnerCall &owner, const PostCall &) {
        work(e, owner);
    }, std::move(done), journaled);
}
Ticket Library::editTracked(MtpOrigin origin, TrackedEditWork work, Done done, bool journaled) {
    return copyTracked(origin, [origin, journaled, work = std::move(work)](Driver &d, const Ticket &t, const OwnerCall &owner, const PostCall &post) {
        auto e = journaled ? d.openJournaledEdit(origin, t) : d.openEdit(origin, t);
        work(*e, owner, post);
    }, std::move(done));
}
Ticket Library::copy(MtpOrigin origin, CopyWork work, Done done) {
    return copyTracked(std::move(origin), [work = std::move(work)](Driver &d, const Ticket &t, const OwnerCall &owner, const PostCall &) {
        work(d, t, owner);
    }, std::move(done));
}
Ticket Library::copyTracked(MtpOrigin origin, TrackedCopyWork work, Done done) {
    auto t = issue(); if (!current(origin.device) || !origin.file.valid()) cancel(t);
    const auto device = origin.device;
    run(t, [io = io, work = std::move(work), t](Driver &d) {
        const OwnerCall owner = [io, t](std::function<bool()> fn) {
            struct Ack { QSemaphore done; bool accepted = false; }; auto ack = std::make_shared<Ack>();
            if (*t || !io->post([t, ack, fn = std::move(fn)](Library &) { if (!*t) ack->accepted = fn(); ack->done.release(); })) return false;
            while (!*t) if (ack->done.tryAcquire(1, 25)) return ack->accepted && !*t;
            return false;
        };
        const PostCall post = [io, t](std::function<void()> fn) {
            if (*t) return;
            io->post([io, t, fn = std::move(fn)](Library &) { if (!io->retired && !*t) fn(); });
        };
        work(d, t, owner, post);
    }, std::move(done), device);
    return t;
}
}
