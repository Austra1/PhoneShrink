#include "catalog/library.h"
#include "contracts/media_types.h"
#include <utility>

namespace phoneshrink {
namespace {
constexpr std::array mediaKinds{MediaKind::Video, MediaKind::Image};
bool sameLink(const DeviceRef &a, const DeviceRef &b) {
    return a.serial == b.serial && a.sessionId == b.sessionId && a.transportId == b.transportId && a.state == b.state;
}
bool excluded(const QByteArray &path, const QByteArray &root) {
    return isPrunedRelativePath(QByteArrayView(path).sliced(root.size() + 1));
}
}
struct VideoLibrary::FolderRead {
    BoundRoot root;
    QByteArray parent;
    CatalogFrames frames;
    QHash<QByteArray, FileObservation> rows;
    Cancel cancel;
    FolderDone done;
    bool valid = true;
    FolderRead(BoundRoot vol, QByteArray dir, FolderDone cb)
        : root(std::move(vol)), parent(std::move(dir)), frames(root.path, parent, false, std::nullopt), done(std::move(cb)) {}
};
VideoLibrary::VideoLibrary(AdbService &adb) : VideoLibrary(
    [&adb](const DeviceRef &d, const QByteArray &script, int idleMs, Command::Done done, Command::Chunk chunk) {
        const QPointer<Command> c = script.isEmpty() ? adb.run(d, {"features"}, idleMs, std::move(done))
                                                     : adb.shell(d, script, idleMs, std::move(done), std::move(chunk));
        return [c] { if (c) c->cancel(); };
    }) {}
VideoLibrary::VideoLibrary(Read io) : read(std::move(io)) {}
VideoLibrary::~VideoLibrary() {
    abandon(); activeReplacement = 0;
    for (auto &p : projections) for (auto &job : p.pending) if (job.cancel) job.cancel();
}
void VideoLibrary::updateDevices(const QVector<DeviceRef> &next) {
    devices = next;
    qsizetype match = -1;
    for (qsizetype i = 0; i < devices.size(); ++i)
        if (!preferred.isEmpty() ? devices[i].serial == preferred : preferredTransport && devices[i].transportId == preferredTransport) { match = i; break; }
    if (match < 0 && preferred.isEmpty() && !preferredTransport && devices.size() == 1) match = 0;
    select(match, false);
}
void VideoLibrary::clearSession() {
    abandon(); devices.clear(); preferred.clear(); preferredTransport = 0;
    device = {}; featuresVerifiedDevice = {}; row = -1; scan = {}; volumeIndex = -1;
    clearIndex(); emit deviceChanged(); emit changed();
}
void VideoLibrary::choose(qsizetype index) { if (index >= 0 && index < devices.size()) select(index, true); }
void VideoLibrary::select(qsizetype index, bool explicitChoice) {
    row = index;
    const auto next = index < 0 ? DeviceRef{} : devices[index];
    const bool changedLink = !sameLink(device, next);
    const bool switchDevice = explicitChoice && (!preferred.isEmpty() ? next.serial != preferred : next.transportId != preferredTransport);
    if (!changedLink && !switchDevice) {
        const bool relabel = next != device; device = next;
        if (relabel) emit deviceChanged();
        if (index < 0 && (scan.phase == ScanPhase::Waiting || scan.phase == ScanPhase::ChooseDevice))
            setPhase(devices.isEmpty() ? ScanPhase::Waiting : ScanPhase::ChooseDevice);
        return;
    }
    const bool lostSelected = device.state == Connection::Ready && index < 0;
    device = next;
    if (changedLink) featuresVerifiedDevice = {};
    if (index >= 0) { preferred = device.serial; preferredTransport = device.transportId; }
    if (device.state == Connection::Ready) refresh();
    else {
        publish(); abandon(); scan.waitingForTransfer = false; activeReplacement = 0;
        for (auto &p : projections) for (auto &job : p.pending) { job.id = 0; if (auto s = std::exchange(job.cancel, {})) s(); }
        if (volumeIndex >= 0 && scan.volumes[volumeIndex].phase == ScanPhase::Scanning) scan.volumes[volumeIndex].phase = ScanPhase::Disconnected;
        volumeIndex = -1;
        if (switchDevice) { scan = {}; scan.token = {device, ++generation, kind}; clearIndex(); }
        const bool retained = !scan.root.path.isEmpty() || lostSelected;
        setPhase(device.state == Connection::Unauthorized ? ScanPhase::Unauthorized :
                 index >= 0 ? ScanPhase::Offline : retained ? ScanPhase::Disconnected :
                 devices.isEmpty() ? ScanPhase::Waiting : ScanPhase::ChooseDevice);
    }
    emit deviceChanged();
}
bool VideoLibrary::canRefresh() const { return device.state == Connection::Ready; }
bool VideoLibrary::busy() const { return refreshingFolder() || scan.phase == ScanPhase::Binding || scan.phase == ScanPhase::Scanning; }
void VideoLibrary::setMediaKind(MediaKind v) { if (v != kind) { kind = v; emit projectionChanged(); emit changed(); } }
LibraryState VideoLibrary::state(MediaKind k) const {
    auto r = scan; r.token.kind = k;
    const auto &p = view(k); r.staleItems = p.pending.size();
    if (r.phase == ScanPhase::Complete || r.phase == ScanPhase::Empty) r.phase = p.observations.isEmpty() ? ScanPhase::Empty : ScanPhase::Complete;
    for (auto &v : r.volumes)
        if (v.phase == ScanPhase::Complete || v.phase == ScanPhase::Empty)
            v.phase = p.volumeCounts.value(v.root.path) ? ScanPhase::Complete : ScanPhase::Empty;
    return r;
}
void VideoLibrary::prioritizeTransfer(bool v) {
    if (preferTransfer == v) return;
    preferTransfer = v;
    if (!v) { inspectReplacements(); if (scan.waitingForTransfer) nextVolume(request); }
}
void VideoLibrary::setPhase(ScanPhase phase, ScanIssue issue) {
    if (scan.phase != phase || scan.issue != issue) { scan.phase = phase; scan.issue = issue; emit changed(); }
}
void VideoLibrary::abandon() {
    ++request; cancelFolder(false);
    if (auto stop = std::exchange(cancel, {})) stop();
    frames.reset(); streamValid = true;
}
void VideoLibrary::clearIndex() {
    activeReplacement = 0;
    for (auto &p : projections) {
        auto pending = std::move(p.pending); p = {};
        for (auto &job : pending) if (job.cancel) job.cancel();
    }
    emit reset();
}
void VideoLibrary::refresh() {
    if (!canRefresh()) return;
    abandon();
    const auto id = request;
    scan = {}; scan.token = {device, ++generation, kind}; scan.phase = ScanPhase::Binding;
    volumeIndex = -1; clearIndex(); emit changed();
    if (id == request) bind(id);
}
bool VideoLibrary::refreshFolder(const QByteArray &parent, FolderDone done) {
    if (!canRefresh() || busy() || scan.phase == ScanPhase::Disconnected) return false;
    const BoundRoot *root = nullptr;
    for (const auto &v : std::as_const(scan.volumes))
        if (v.root.dev && inRoot(parent, v.root.path) && !excluded(parent + '/', v.root.path) && (!root || v.root.path.size() > root->path.size())) root = &v.root;
    if (!root) return false;
    const auto job = folderRead = std::make_shared<FolderRead>(*root, parent, std::move(done));
    const QPointer<VideoLibrary> self(this);
    job->cancel = read(device, libraryFolderCommand(parent, root->dev), 90000, [this, self, job](ToolResult res) {
        if (!self || folderRead != job) return;
        job->cancel = {};
        const auto err = shellDiagnostics(res.err);
        ScanPhase phase = ScanPhase::Complete; ScanIssue issue = ScanIssue::None;
        if (adbLinkLost(err)) phase = ScanPhase::Disconnected;
        else if (res.cancelled) phase = ScanPhase::Cancelled;
        else if (res.timedOut) phase = ScanPhase::Timeout;
        else if (!job->valid || (res.ok() && !job->frames.complete()) || (res.normal && res.code == 23)) { phase = ScanPhase::Partial; issue = ScanIssue::Protocol; }
        else if (!res.ok() || adbPermissionDenied(err)) { phase = ScanPhase::Partial; issue = adbPermissionDenied(err) ? ScanIssue::Permission : ScanIssue::Unreadable; }
        if (phase == ScanPhase::Complete || (phase == ScanPhase::Partial && issue != ScanIssue::Protocol && !job->rows.isEmpty()))
            applyFolder(job->root, job->parent, std::move(job->rows), phase == ScanPhase::Complete);
        if (folderRead != job) return;
        folderRead.reset();
        if (phase == ScanPhase::Disconnected) setPhase(phase);
        job->done(phase, issue); emit changed(); inspectReplacements();
    }, [this, self, job](QByteArray bytes) {
        if (!self || folderRead != job || !job->valid) return;
        job->valid = job->frames.feed(std::move(bytes), [job](FileObservation f) {
            if (f.directory || f.dev != job->root.dev || job->rows.contains(f.path)) { ++job->frames.omitted; return; }
            const auto p = f.path; job->rows.insert(p, std::move(f));
        });
    });
    emit changed(); return true;
}
void VideoLibrary::cancelFolder(bool notify) {
    auto job = std::exchange(folderRead, {});
    if (!job) return;
    if (auto s = std::exchange(job->cancel, {})) s();
    if (notify) { job->done(ScanPhase::Cancelled, ScanIssue::None); emit changed(); }
}
void VideoLibrary::stop() {
    if (refreshingFolder()) { cancelFolder(true); inspectReplacements(); return; }
    if (!busy()) return;
    publish(); abandon(); scan.waitingForTransfer = false;
    if (volumeIndex >= 0 && scan.volumes[volumeIndex].phase == ScanPhase::Scanning) scan.volumes[volumeIndex].phase = ScanPhase::Cancelled;
    setPhase(ScanPhase::Cancelled);
}
void VideoLibrary::bind(quint64 id) {
    if (sameLink(featuresVerifiedDevice, device)) { bindRoots(id); return; }
    const QPointer<VideoLibrary> self(this);
    cancel = read(device, {}, 7000, [this, self, id](ToolResult r) {
        if (!self || id != request) return;
        cancel = {};
        if (r.timedOut) return setPhase(ScanPhase::Timeout);
        if (adbLinkLost(shellDiagnostics(r.err))) return setPhase(ScanPhase::Disconnected);
        if (!r.ok() || !r.out.simplified().split(' ').contains("shell_v2")) return setPhase(ScanPhase::Unsupported, ScanIssue::Protocol);
        featuresVerifiedDevice = device; bindRoots(id);
    }, {});
}
void VideoLibrary::bindRoots(quint64 id) {
    const QPointer<VideoLibrary> self(this);
    cancel = read(device, sharedRootCommand(), 10000, [this, self, id](ToolResult data) {
        if (!self || id != request) return;
        cancel = {};
        const auto err = shellDiagnostics(data.err);
        if (data.timedOut) return setPhase(ScanPhase::Timeout);
        if (adbLinkLost(err)) return setPhase(ScanPhase::Disconnected);
        if (data.normal && data.code == 23) return setPhase(ScanPhase::Unsupported, ScanIssue::Protocol);
        if (!data.ok()) return setPhase(ScanPhase::RootUnavailable, adbPermissionDenied(err) ? ScanIssue::Permission : ScanIssue::Unreadable);
        const auto fields = data.out.split('\0');
        if (fields.size() < 3 || fields.size() % 2 != 1 || !fields.last().isEmpty()) return setPhase(ScanPhase::Unsupported, ScanIssue::Protocol);
        QSet<QByteArray> seen; QSet<std::pair<quint64, quint64>> boundIds;
        for (qsizetype i = 0; i + 1 < fields.size(); i += 2) {
            const auto &path = fields[i];
            const auto attrs = fields[i + 1].trimmed();
            if (seen.contains(path)) continue;
            seen.insert(path);
            const bool primary = i == 0;
            if (!primary && (path == "/storage/enc_emulated" || path == "/storage/knox-emulated" ||
                             path == "/storage/container" || path.startsWith("/storage/.")))
                continue;
            const bool recognized = primary ? path.startsWith("/storage/") : publicVolumePath(path);
            if (!primary && !recognized && path != "/sdcard" && path != "/storage" && attrs == "unknown")
                continue;
            VolumeScan vol{{path, 0, primary}, ScanPhase::RootUnavailable, ScanIssue::Unreadable};
            if (const auto st = recognized ? parseStat(path, path, attrs) : std::nullopt; st && st->directory) {
                if (boundIds.contains({st->dev, st->inode})) continue;
                boundIds.insert({st->dev, st->inode});
                vol.root.dev = st->dev; vol.phase = ScanPhase::Waiting; vol.issue = ScanIssue::None;
                if (scan.root.path.isEmpty()) scan.root = vol.root;
            } else if (attrs == "unknown" || (!recognized && path != "/sdcard" && path != "/storage")) vol.phase = ScanPhase::Unsupported;
            else if (attrs == "unreadable") vol.issue = ScanIssue::Permission;
            scan.volumes.append(std::move(vol));
        }
        inspectReplacements(); nextVolume(id);
    }, {});
}
void VideoLibrary::nextVolume(quint64 id) {
    scan.waitingForTransfer = false;
    for (qsizetype i = volumeIndex + 1; i < scan.volumes.size(); ++i) {
        auto &vol = scan.volumes[i];
        if (vol.phase != ScanPhase::Waiting) continue;
        if (preferTransfer) { scan.waitingForTransfer = true; if (scan.phase == ScanPhase::Scanning) emit changed(); else setPhase(ScanPhase::Scanning); return; }
        volumeIndex = i; vol.phase = ScanPhase::Scanning;
        volumeStartRows = view(MediaKind::Video).volumeCounts.value(vol.root.path) + view(MediaKind::Image).volumeCounts.value(vol.root.path);
        if (scan.phase == ScanPhase::Scanning) emit changed(); else setPhase(ScanPhase::Scanning);
        if (id == request) enumerate(id);
        return;
    }
    volumeIndex = -1;
    const VolumeScan *gap = nullptr; bool scanned = false;
    for (const auto &v : std::as_const(scan.volumes)) {
        if (v.phase == ScanPhase::Complete || v.phase == ScanPhase::Empty) scanned = true;
        else if (!gap || v.issue == ScanIssue::Permission) gap = &v;
    }
    const bool any = !view(MediaKind::Video).observations.isEmpty() || !view(MediaKind::Image).observations.isEmpty();
    if (!gap) setPhase(any ? ScanPhase::Complete : ScanPhase::Empty);
    else if (scanned || any) setPhase(ScanPhase::Partial, gap->issue);
    else setPhase(gap->phase, gap->issue);
}
void VideoLibrary::enumerate(quint64 id) {
    const auto &root = scan.volumes[volumeIndex].root.path;
    frames.emplace(root, root, true, std::nullopt); streamValid = true;
    const QPointer<VideoLibrary> self(this);
    cancel = read(device, libraryScanCommand(root, std::nullopt), 90000, [this, self, id](ToolResult r) {
        if (!self || id != request) return;
        cancel = {};
        const bool valid = streamValid, complete = frames && frames->complete();
        abandon(); finish(std::move(r), valid, complete);
    }, [this, self, id](QByteArray data) {
        if (!self || id != request || !streamValid || data.isEmpty() || !frames) return;
        streamValid = frames->feed(std::move(data), [this](FileObservation f) { accept(std::move(f)); });
        auto &vol = scan.volumes[volumeIndex];
        scan.omitted += frames->omitted - vol.omitted; vol.omitted = frames->omitted;
        const bool hasDelta = !view(MediaKind::Video).changedFiles.isEmpty() || !view(MediaKind::Image).changedFiles.isEmpty();
        publish();
        if (id != request) return;
        if (hasDelta) emit changed();
        if (id != request) return;
        if (!streamValid) { abandon(); finish({}, false, false); }
    });
}
void VideoLibrary::accept(FileObservation file) {
    const auto &root = scan.volumes[volumeIndex].root;
    if (file.dev != root.dev || excluded(file.path, root.path)) { ++frames->omitted; return; }
    const auto k = mediaKindForPath(file.path);
    if (!k) return;
    auto &p = view(*k);
    if (p.refreshed.contains(file.path) || p.pending.contains(file.path)) return;
    const auto path = file.path;
    if (!upsert(*k, std::move(file))) return;
    p.changedFiles.insert(path); p.changedGroups.insert(path.left(path.lastIndexOf('/')));
}
bool VideoLibrary::upsert(MediaKind k, FileObservation file) {
    auto &p = view(k);
    const auto path = file.path; const auto bytes = file.bytes;
    const auto parent = path.left(path.lastIndexOf('/'));
    auto &group = p.directories[parent];
    if (auto it = p.observations.find(path); it == p.observations.end()) {
        group.parent = parent; ++group.items; ++p.volumeCounts[file.root];
        p.members[parent].append(path); p.observations.insert(path, std::move(file));
    } else {
        if (*it == file) return false;
        group.bytes -= it->bytes; *it = std::move(file);
    }
    group.bytes += bytes; return true;
}
bool VideoLibrary::removeEntry(Projection &p, const QByteArray &parent, const QByteArray &path, bool pruneMember) {
    const auto obs = p.observations.find(path);
    if (obs == p.observations.end()) return false;
    auto &g = p.directories[parent]; g.bytes -= obs->bytes; --g.items; --p.volumeCounts[obs->root];
    p.refreshed.remove(path); p.observations.erase(obs);
    if (pruneMember) {
        if (auto list = p.members.find(parent); list != p.members.end()) {
            list->removeAll(path);
            if (list->isEmpty()) { p.members.erase(list); p.directories.remove(parent); }
        }
    }
    return true;
}
void VideoLibrary::applyFolder(const BoundRoot &root, const QByteArray &parent, QHash<QByteArray, FileObservation> rows, bool complete) {
    const auto stamp = scan.token;
    struct Changes { QVector<FileObservation> files; QVector<QByteArray> removed; };
    std::array<Changes, 2> changes;
    for (const auto k : mediaKinds) {
        auto &p = view(k); auto &out = changes[mediaSlot(k)];
        for (auto i = p.pending.begin(); i != p.pending.end();) {
            if (i.key().lastIndexOf('/') != parent.size() || !i.key().startsWith(parent + '/') ||
                (!complete && !rows.contains(i.key()))) { ++i; continue; }
            if (i->id == activeReplacement) activeReplacement = 0;
            auto s = std::move(i->cancel); i = p.pending.erase(i); if (s) s();
        }
        if (complete) {
            if (auto list = p.members.find(parent); list != p.members.end()) {
                list->removeIf([&](const QByteArray &path) {
                    if (rows.contains(path)) return false;
                    removeEntry(p, parent, path, false); out.removed << path; return true;
                });
                if (list->isEmpty()) { p.members.erase(list); p.directories.remove(parent); }
            }
        }
    }
    for (auto i = rows.begin(); i != rows.end(); ++i)
        if (const auto k = mediaKindForPath(i.key()); k && upsert(*k, i.value())) changes[mediaSlot(*k)].files << std::move(i.value());
    for (const auto k : mediaKinds) {
        auto &out = changes[mediaSlot(k)];
        if (out.files.isEmpty() && out.removed.isEmpty()) continue;
        auto token = stamp; token.kind = k;
        emit folderDelta(token, root, view(k).directories.value(parent, DirectoryGroup{parent}), out.files, out.removed);
        if (stamp.generation != scan.token.generation) return;
    }
}
void VideoLibrary::publish() {
    for (const auto k : mediaKinds) {
        auto &p = view(k);
        if (p.changedFiles.isEmpty()) continue;
        QVector<FileObservation> files; QVector<DirectoryGroup> groups;
        files.reserve(p.changedFiles.size()); groups.reserve(p.changedGroups.size());
        for (const auto &path : std::as_const(p.changedFiles)) files.append(p.observations[path]);
        for (const auto &path : std::as_const(p.changedGroups)) groups.append(p.directories[path]);
        p.changedFiles.clear(); p.changedGroups.clear();
        auto token = scan.token; token.kind = k;
        emit delta(token, scan.volumes[volumeIndex].root, files, groups);
        if (token.generation != scan.token.generation) return;
    }
}
void VideoLibrary::finish(ToolResult r, bool valid, bool complete) {
    const auto err = shellDiagnostics(r.err);
    auto &vol = scan.volumes[volumeIndex];
    if (adbLinkLost(err)) { vol.phase = ScanPhase::Disconnected; setPhase(ScanPhase::Disconnected); return; }
    if (r.timedOut) vol.phase = ScanPhase::Timeout;
    else if (!valid || (r.ok() && !complete) || (r.normal && r.code == 23)) { vol.phase = ScanPhase::Partial; vol.issue = ScanIssue::Protocol; }
    else if (r.normal && r.code >= 20 && r.code <= 22) vol.phase = ScanPhase::RootUnavailable;
    else if (!r.ok() || adbPermissionDenied(err)) vol.phase = ScanPhase::Partial;
    else {
        const auto rows = view(MediaKind::Video).volumeCounts.value(vol.root.path) + view(MediaKind::Image).volumeCounts.value(vol.root.path);
        vol.phase = rows == volumeStartRows ? ScanPhase::Empty : ScanPhase::Complete;
    }
    if (vol.phase != ScanPhase::Complete && vol.phase != ScanPhase::Empty && vol.issue == ScanIssue::None)
        vol.issue = adbPermissionDenied(err) ? ScanIssue::Permission : ScanIssue::Unreadable;
    nextVolume(request);
}
QVector<DirectoryGroup> VideoLibrary::groupsIn(const BoundRoot &root) const {
    QVector<DirectoryGroup> out;
    if (!root.dev) return out;
    const auto &p = view(kind);
    for (auto it = p.members.cbegin(); it != p.members.cend(); ++it)
        if (const auto f = p.observations.constFind(it->first()); f != p.observations.cend() && f->root == root.path && f->dev == root.dev)
            out.append(p.directories.value(it.key()));
    return out;
}
QVector<FileObservation> VideoLibrary::filesIn(const QByteArray &parent) const {
    QVector<FileObservation> out;
    const auto &p = view(kind);
    if (const auto it = p.members.constFind(parent); it != p.members.cend()) {
        out.reserve(it->size());
        for (const auto &path : *it) out.append(p.observations.value(path));
    }
    return out;
}
bool VideoLibrary::fresh(const ScanToken &token, const QVector<FileObservation> &files) const {
    auto expected = scan.token; expected.kind = token.kind;
    if (!canRefresh() || !sameLink(device, token.device) || token != expected ||
        scan.phase == ScanPhase::Disconnected || scan.phase == ScanPhase::RootUnavailable || files.isEmpty()) return false;
    const auto &p = view(token.kind);
    for (const auto &f : files) {
        const auto it = p.observations.constFind(f.path);
        if (it == p.observations.cend() || *it != f || p.pending.contains(f.path) ||
            (folderRead && f.path.left(f.path.lastIndexOf('/')) == folderRead->parent)) return false;
    }
    return true;
}
const BoundRoot *VideoLibrary::bound(const FileObservation &f) const {
    for (const auto &v : scan.volumes) if (v.root.path == f.root && v.root.dev == f.dev && v.root.dev) return &v.root;
    return nullptr;
}
void VideoLibrary::refreshReplaced(MediaKind k, const DeviceRef &from, const FileObservation &before) {
    if (!canRefresh() || !sameLink(from, device) || scan.phase == ScanPhase::Disconnected || before.directory ||
        !inRoot(before.path, before.root) || before.path == before.root || mediaKindForPath(before.path) != k || excluded(before.path, before.root)) return;
    if (folderRead && before.path.left(before.path.lastIndexOf('/')) == folderRead->parent) cancelFolder(true);
    auto &pending = view(k).pending[before.path];
    auto s = std::move(pending.cancel);
    if (pending.id == activeReplacement) activeReplacement = 0;
    pending = {before, 0, {}, 0};
    if (s) s();
    inspectReplacements(); emit changed();
}
void VideoLibrary::refreshPath(MediaKind k, const DeviceRef &from, const QByteArray &root, const QByteArray &path) {
    if (!canRefresh() || !sameLink(from, device) || scan.phase == ScanPhase::Disconnected) return;
    quint64 dev = 0;
    for (const auto &v : std::as_const(scan.volumes))
        if (v.root.path == root && v.root.dev) { dev = v.root.dev; break; }
    if (!dev) return;
    refreshReplaced(k, from, FileObservation{root, path, 0, dev, 0, 0, {}, false});
}
void VideoLibrary::applyObserved(MediaKind k, const DeviceRef &from, const FileObservation &file) {
    if (!canRefresh() || !sameLink(from, device) || scan.phase == ScanPhase::Disconnected || file.directory || !file.inode ||
        !inRoot(file.path, file.root) || file.path == file.root || mediaKindForPath(file.path) != k || excluded(file.path, file.root)) return;
    const BoundRoot *root = bound(file);
    if (!root) return;
    auto &p = view(k);
    if (auto it = p.pending.find(file.path); it != p.pending.end()) {
        if (it->id == activeReplacement) activeReplacement = 0;
        auto s = std::move(it->cancel);
        p.pending.erase(it);
        if (s) s();
    }
    if (busy()) p.refreshed.insert(file.path);
    const auto parent = file.path.left(file.path.lastIndexOf('/'));
    if (upsert(k, file)) {
        auto token = scan.token; token.kind = k;
        emit delta(token, *root, {file}, {p.directories.value(parent)});
    }
    emit changed();
}
void VideoLibrary::inspectReplacements() {
    if (activeReplacement || preferTransfer || !canRefresh() || scan.phase == ScanPhase::Disconnected) return;
    for (const auto k : mediaKinds)
        for (const auto &job : std::as_const(view(k).pending))
            if (!job.id && bound(job.before)) { inspectReplacement(k, job.before); return; }
}
void VideoLibrary::inspectReplacement(MediaKind k, const FileObservation &before) {
    auto &p = view(k);
    const auto id = activeReplacement = ++replacementSequence;
    auto token = scan.token; token.kind = k;
    p.pending[before.path].id = id;
    const QPointer<VideoLibrary> self(this);
    auto cancelRead = read(device, inspectCommand(before.path), 10000, [this, self, token, id, before](ToolResult data) {
        if (!self || activeReplacement != id || token.generation != scan.token.generation || !sameLink(token.device, device) ||
            scan.phase == ScanPhase::Disconnected) return;
        activeReplacement = 0;
        auto &p = view(token.kind);
        const auto entry = p.pending.find(before.path);
        if (entry == p.pending.end() || entry->id != id) return;
        entry->cancel = {};
        const auto err = shellDiagnostics(data.err);
        if (data.timedOut || data.cancelled || adbLinkLost(err)) {
            entry->id = 0;
            if (data.timedOut && entry->retries < 2) {
                ++entry->retries;
                QTimer::singleShot(1500, this, [this] { inspectReplacements(); });
            }
            emit changed();
            return;
        }
        p.pending.erase(entry);
        const auto parent = before.path.left(before.path.lastIndexOf('/'));
        auto actual = data.ok() ? parseStat(before.root, before.path, data.out) : std::nullopt;
        const bool confirmedMissing = data.normal && (data.code == 20 || data.code == 21 || data.code == 22) &&
                                      !adbLinkLost(err) && !adbPermissionDenied(err);
        if (actual && !actual->directory && actual->inode && bound(*actual)) {
            if (busy()) p.refreshed.insert(before.path);
            if (upsert(token.kind, *actual)) emit delta(token, *bound(*actual), {*actual}, {p.directories.value(parent)});
        } else if (const auto *root = bound(before); root && confirmedMissing &&
                   removeEntry(p, parent, before.path, true)) {
            emit folderDelta(token, *root, p.directories.value(parent, DirectoryGroup{parent}), {}, {before.path});
        }
        emit changed(); inspectReplacements();
    }, {});
    if (auto entry = p.pending.find(before.path); entry != p.pending.end() && entry->id == id) entry->cancel = std::move(cancelRead);
}
}
