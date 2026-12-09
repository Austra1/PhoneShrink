#include "ui/mtp_browse.h"
#include "device/protocol.h"
#include "ui/catalog_model.h"
#include "ui/gallery_thumbnails.h"
#include <QEvent>
#include <QFutureWatcher>
#include <QListView>
#include <QPointer>
#include <QScrollBar>
#include <QtConcurrentRun>
#include <algorithm>
#include <utility>

namespace phoneshrink {
namespace {
using namespace Qt::StringLiterals;
constexpr quint64 kMtpImageFallbackThumbBytes = 4ULL << 20;
QByteArray mediaKey(const mtp::Entry &e) { return e.parentId.toUtf8() + '\0' + e.id.toUtf8(); }
MediaKind kindOf(const mtp::Entry &e) { return e.type == mtp::EntryType::Image ? MediaKind::Image : MediaKind::Video; }
} // namespace

MtpBrowse::MtpBrowse(mtp::Library &io, Gallery &g, CatalogModel &m, std::function<void()> notify, ThumbnailCache *sharedCache)
    : library(io), gallery(g), model(m), changed(std::move(notify)), cache(sharedCache) {
    if (!cache) {
        ownedCache = std::make_unique<ThumbnailCache>(QString{}, this);
        cache = ownedCache.get();
        gallery.setThumbnailLookup([this](const CatalogRow &row) { return lookupThumbnail(row); });
    }
    thumbTimer.setSingleShot(true); thumbTimer.setInterval(65);
    connect(&thumbTimer, &QTimer::timeout, this, &MtpBrowse::nextThumb);
    connect(&gallery, &Gallery::contextChanged, this, &MtpBrowse::scheduleThumb);
    connect(&model, &CatalogModel::resultChanged, this, &MtpBrowse::scheduleThumb);
    auto *v = gallery.videoView(); v->viewport()->installEventFilter(this);
    connect(v->verticalScrollBar(), &QScrollBar::valueChanged, this, &MtpBrowse::scheduleThumb);
    connect(v->verticalScrollBar(), &QScrollBar::rangeChanged, this, &MtpBrowse::scheduleThumb);
}

MtpBrowse::~MtpBrowse() { clear(); if (ownedCache) gallery.setThumbnailLookup({}); }

void MtpBrowse::clear() {
    library.clearSelection();
    scope = {}; indexing.reset(); folderIndexing.reset(); refreshingParent.clear();
    if (thumbDecodeCancel) thumbDecodeCancel->store(true);
    thumbDecodeCancel.reset(); thumbnail.reset(); thumbnailKey.clear(); thumbTimer.stop();
    folders.clear(); files.clear(); members.clear(); groups = {};
    for (auto &t : editTickets) mtp::Library::cancel(t);
    editTickets.clear(); editGenerations.clear(); updating.clear(); settledThumbs.clear(); failedThumbs.clear();
    if (ownedCache) ownedCache->clearMemory();
    status = {};
}

void MtpBrowse::scan(const MtpDeviceRef &ref) {
    scope = library.select(ref);
    if (!live()) return;
    const QPointer<MtpBrowse> self(this);
    indexing = library.scan(scope, [self](mtp::Scope, mtp::Batch b) { if (self) self->add(std::move(b)); },
        [self, stamp = scope](mtp::Status res) {
            if (!self || self->scope != stamp) return;
            self->indexing.reset(); self->status = std::move(res);
            self->model.settleOrder(); self->changed(); self->scheduleThumb();
        });
}

bool MtpBrowse::refreshFolder(const QByteArray &parent, mtp::Library::Done done) {
    const auto folder = folders.constFind(parent);
    if (!live() || busy() || folder == folders.cend()) return false;
    refreshingParent = parent; mtp::Library::cancel(thumbnail);
    const QPointer<MtpBrowse> self(this);
    folderIndexing = library.scanFolder(scope, folder->target,
        [self, parent, stamp = scope, done = std::move(done)](mtp::Status s, QVector<mtp::Entry> rows) {
            if (!self || self->scope != stamp || !self->live()) return;
            if (s.ok()) s = self->replaceFolder(parent, std::move(rows));
            self->folderIndexing.reset(); self->refreshingParent.clear();
            done(s); self->changed(); self->scheduleThumb();
        });
    return true;
}

void MtpBrowse::stopScan() { mtp::Library::cancel(indexing); mtp::Library::cancel(folderIndexing); }

LibraryState MtpBrowse::state() const {
    LibraryState s;
    s.phase = !live() ? ScanPhase::Waiting : indexing ? ScanPhase::Scanning :
        status.code == mtp::Code::Cancelled ? ScanPhase::Cancelled :
        !status.ok() ? ScanPhase::Partial : files.isEmpty() ? ScanPhase::Empty : ScanPhase::Complete;
    return s;
}

void MtpBrowse::priority(bool value) {
    if (yielding == value) return;
    yielding = value;
    if (yielding) { mtp::Library::cancel(thumbnail); if (thumbDecodeCancel) thumbDecodeCancel->store(true); }
    else scheduleThumb();
}

void MtpBrowse::showGroups(MediaKind kind) {
    QVector<DirectoryGroup> cards; for (const auto &g : groups[mediaSlot(kind)]) cards << g;
    gallery.upsert({}, cards);
}

QString MtpBrowse::folderLabel(const QByteArray &key) const { const auto r = entry(key); return r ? folders.value(r->parentId.toUtf8()).label : QString{}; }

std::optional<mtp::Entry> MtpBrowse::entry(const QByteArray &key) const {
    const auto it = files.constFind(key);
    return it == files.cend() || updating.contains(key) || (folderIndexing && it->parentId.toUtf8() == refreshingParent) ? std::nullopt : std::optional{*it};
}

bool MtpBrowse::fresh(const MtpPick &pick) const {
    return live() && scope == pick.scope && std::all_of(pick.rows.cbegin(), pick.rows.cend(), [this](const auto &sel) {
        const auto item = entry(sel.first); return item && item->id == sel.second.id && item->view == sel.second.view;
    });
}

CatalogRow MtpBrowse::makeMtpRow(const QByteArray &key, const mtp::Entry &e) const {
    CatalogRow r; r.title = e.view.originalName; r.directory = folders.value(e.parentId.toUtf8()).label;
    r.pathForSearch = r.libraryPath = r.directory + u'/' + r.title;
    r.mtp = CatalogRow::MtpRow{key, e.parentId.toUtf8(), e.view};
    r.media = std::make_shared<const BrowseMedia>(e.media);
    return r;
}

QByteArray MtpBrowse::diskKeyFor(const mtp::Entry &item) const { return ThumbnailCache::mtpKey(scope.device.key, item.view, kindOf(item)); }

void MtpBrowse::add(mtp::Batch batch) {
    for (const auto &v : batch.volumes)
        folders.insert(v.id.toUtf8(), {displayIdentity(v.label.isEmpty() ? u"存储卷"_s : v.label), {v.id, v.puid, v.id, v.puid}});
    std::array<QVector<CatalogRow>, 2> rows;
    std::array<QHash<QByteArray, DirectoryGroup>, 2> changedGroups;
    for (auto &e : batch.entries) {
        const auto parent = e.parentId.toUtf8();
        const auto folder = folders.constFind(parent);
        if (folder == folders.cend()) continue;
        if (e.type == mtp::EntryType::Directory) {
            folders.insert(e.id.toUtf8(), {folder->label + u'/' + displayIdentity(e.view.originalName),
                                           {e.id, e.view.object.wpdPuid, e.volumeId, folder->target.volumePuid}});
            continue;
        }
        const auto key = mediaKey(e);
        if (files.contains(key)) continue;
        const auto slot = mediaSlot(kindOf(e));
        auto &g = groups[slot][parent]; g.parent = parent; g.label = folder->label; ++g.items; g.bytes += e.view.bytes;
        changedGroups[slot][parent] = g;
        rows[slot] << makeMtpRow(key, e); files.insert(key, std::move(e)); members[parent].insert(key);
    }
    QVector<DirectoryGroup> cards; for (const auto &g : changedGroups[mediaSlot(gallery.mediaKind())]) cards << g;
    gallery.upsert({}, cards);
    model.append(MediaKind::Video, std::move(rows[0]));
    model.append(MediaKind::Image, std::move(rows[1]));
    changed();
}

mtp::Status MtpBrowse::replaceFolder(const QByteArray &parent, QVector<mtp::Entry> entries) {
    const auto folder = folders.value(parent);
    QHash<QByteArray, mtp::Entry> found;
    for (auto &e : entries) {
        const auto key = mediaKey(e);
        if (e.id.isEmpty() || e.parentId != folder.target.id || e.volumeId != folder.target.volumeId ||
            e.type == mtp::EntryType::Directory || found.contains(key)) continue;
        found.insert(key, std::move(e));
    }
    std::array<QVector<QByteArray>, 2> removed;
    std::array<QVector<CatalogRow>, 2> changedRows;
    std::array<DirectoryGroup, 2> totals{{{parent, 0, 0, folder.label}, {parent, 0, 0, folder.label}}};
    for (const auto &key : members.take(parent)) {
        const auto prior = files.constFind(key), now = found.constFind(key);
        const bool missing = now == found.cend();
        if (missing || prior->type != now->type) removed[mediaSlot(kindOf(*prior))] << key;
        invalidateThumb(key); updating.remove(key);
        if (auto ticket = editTickets.take(key)) mtp::Library::cancel(ticket);
        editGenerations.remove(key);
        if (missing) files.remove(key);
    }
    for (auto i = found.begin(); i != found.end(); ++i) {
        const auto key = i.key(); const auto slot = mediaSlot(kindOf(*i));
        ++totals[slot].items; totals[slot].bytes += i->view.bytes;
        if (const auto old = files.constFind(key); old == files.cend() || old->view != i->view || old->type != i->type || old->id != i->id) {
            changedRows[slot] << makeMtpRow(key, *i); files.insert(key, std::move(*i));
        }
        members[parent].insert(key);
    }
    for (const auto kind : {MediaKind::Video, MediaKind::Image}) {
        const auto slot = mediaSlot(kind);
        if (totals[slot].items) groups[slot].insert(parent, totals[slot]); else groups[slot].remove(parent);
        if (gallery.mediaKind() == kind) gallery.upsert({}, {totals[slot]});
        model.remove(kind, removed[slot]);
        if (!changedRows[slot].isEmpty()) model.append(kind, std::move(changedRows[slot]));
    }
    model.settleOrder(); gallery.repaintThumbnails();
    return {};
}

void MtpBrowse::edited(MediaKind kind, const MtpDeviceRef &device, const MtpSnapshot &before, const MtpSnapshot &after) {
    if (!live() || scope.device != device) return;
    auto prev = before; prev.object.nativePuid.clear(); prev.object.nativeParentPuid.clear();
    const auto i = std::find_if(files.cbegin(), files.cend(), [&](const auto &r) {
        return r.view == prev || (!before.object.nativeParentPuid.isEmpty() && r.view.object.volumePuid == prev.object.volumePuid &&
            r.view.object.wpdPuid == prev.object.wpdPuid && r.view.originalName == prev.originalName && r.view.format == prev.format);
    });
    if (i == files.cend()) return;
    const auto key = i.key(); const auto visibleBefore = i.value();
    if (visibleBefore.parentId.toUtf8() == refreshingParent) mtp::Library::cancel(folderIndexing);
    if (auto t = editTickets.take(key)) mtp::Library::cancel(t);
    const auto editGen = ++nextEditGeneration;
    editGenerations.insert(key, editGen); updating.insert(key); invalidateThumb(key); changed();
    const QPointer<MtpBrowse> self(this);
    editTickets.insert(key, library.locateEdited(scope, after,
        [self, key, editGen, stamp = scope, kind, visibleBefore](mtp::Status res, mtp::Entry rep) {
            if (!self || self->scope != stamp || !self->live() || self->editGenerations.value(key) != editGen || !self->updating.contains(key)) return;
            self->editTickets.remove(key); self->editGenerations.remove(key); self->updating.remove(key);
            const auto parent = rep.parentId.toUtf8();
            if (res.ok() && rep.parentId == visibleBefore.parentId && self->folders.contains(parent) && self->files.contains(key)) {
                const auto nextKey = mediaKey(rep);
                if (nextKey != key) { self->files.remove(key); self->members[parent].remove(key); self->model.remove(kind, {key}); }
                self->files.insert(nextKey, rep); self->members[parent].insert(nextKey);
                DirectoryGroup g{parent, 0, 0, self->folders.value(parent).label};
                for (const auto &mk : self->members.value(parent))
                    if (const auto it = self->files.constFind(mk); it != self->files.cend() && kindOf(*it) == kind) { ++g.items; g.bytes += it->view.bytes; }
                self->groups[mediaSlot(kind)].insert(parent, g);
                self->model.append(kind, {self->makeMtpRow(nextKey, rep)});
                if (self->gallery.mediaKind() == kind) self->gallery.upsert({}, {g});
            } else {
                self->status = {mtp::Code::Partial, u"写回已核验；无法更新这条浏览记录，请刷新媒体库。"_s};
            }
            self->gallery.repaintThumbnails(); self->changed(); self->scheduleThumb();
        }));
}

void MtpBrowse::settleThumb(const QByteArray &key, const QByteArray &diskKey, const QImage &frame) {
    settledThumbs.insert(key);
    if (!frame.isNull()) { failedThumbs.remove(key); cache->store(diskKey, imageCard(frame)); }
    else failedThumbs.insert(key);
    gallery.repaintThumbnails();
}

void MtpBrowse::invalidateThumb(const QByteArray &key) {
    if (const auto it = files.constFind(key); it != files.cend()) cache->evict(diskKeyFor(*it));
    settledThumbs.remove(key); failedThumbs.remove(key);
    if (thumbnailKey == key) mtp::Library::cancel(thumbnail);
}

void MtpBrowse::scheduleThumb() { if (scope.generation && !thumbTimer.isActive()) thumbTimer.start(); }

bool MtpBrowse::eventFilter(QObject *, QEvent *e) {
    if (e->type() == QEvent::Show || e->type() == QEvent::Resize || e->type() == QEvent::Hide) scheduleThumb();
    return false;
}

ThumbnailState MtpBrowse::lookupThumbnail(const CatalogRow &row) const {
    if (!row.mtp) return {};
    const auto key = row.key();
    const auto it = files.constFind(key);
    if (it == files.cend()) return {};
    const auto img = cache->memoryImage(diskKeyFor(*it));
    return {img, img.isNull() && failedThumbs.contains(key)};
}

void MtpBrowse::rememberThumbnail(const QByteArray &key, const QImage &image) {
    if (image.isNull()) return;
    if (const auto it = files.constFind(key); it != files.cend()) { cache->store(diskKeyFor(*it), imageCard(image)); failedThumbs.remove(key); }
    gallery.repaintThumbnails();
}

mtp::Ticket MtpBrowse::gifPreview(const mtp::Entry &item, bool detail, std::function<void(mtp::Status, ImagePreview)> done) {
    struct Probe { QByteArray bytes; ImagePreview result; };
    const auto probe = std::make_shared<Probe>();
    const auto limit = qMin(item.view.bytes, GifPreviewBytes);
    mtp::Prefix native;
    if (!detail) native = [probe](const QByteArray &data) {
        auto d = decodeStillPreview(data, false);
        if (!imageHasVisiblePixels(d.image)) return false;
        probe->result = std::move(d); return true;
    };
    return library.previewPrefix(scope, item, limit, [probe, limit, detail](const QByteArray &part) {
        for (qsizetype off = 0; off < part.size();) {
            const auto target = gifPreviewNext(quint64(probe->bytes.size()), limit);
            const auto n = qMin(qsizetype(target) - probe->bytes.size(), part.size() - off);
            probe->bytes.append(part.constData() + off, n); off += n;
            if (quint64(probe->bytes.size()) != target) break;
            if (auto p = decodeGifPrefix(probe->bytes, detail, target == limit)) { probe->result = std::move(*p); return false; }
        }
        return true;
    }, [probe, done = std::move(done)](mtp::Status s) { done(std::move(s), s.ok() ? std::move(probe->result) : ImagePreview{}); }, std::move(native));
}

void MtpBrowse::decodeAndStore(const QByteArray &key, const QByteArray &diskKey, const mtp::Scope &stamp, const MtpSnapshot &observed, QByteArray bytes) {
    decodingThumb = true;
    if (thumbDecodeCancel) thumbDecodeCancel->store(true);
    const auto cancel = thumbDecodeCancel = std::make_shared<std::atomic_bool>(false);
    auto *watch = new QFutureWatcher<QImage>(this);
    const QPointer<MtpBrowse> self(this);
    connect(watch, &QFutureWatcher<QImage>::finished, this, [self, watch, cancel, key, diskKey, stamp, observed] {
        auto preview = watch->result(); watch->deleteLater();
        if (!self) return;
        self->decodingThumb = false;
        if (self->thumbDecodeCancel == cancel) self->thumbDecodeCancel.reset();
        if (const auto cur = self->entry(key); !cancel->load() && self->scope == stamp && self->live() &&
            cur && cur->view == observed && self->gallery.visibleMediaKeys().contains(key))
            self->settleThumb(key, diskKey, preview);
        self->scheduleThumb();
    });
    watch->setFuture(QtConcurrent::run([data = std::move(bytes), cancel]() mutable { return decodeStillPreview(std::move(data), false, cancel.get()).image; }));
}

void MtpBrowse::nextThumb() {
    const auto visible = gallery.visibleMediaKeys();
    const QSet<QByteArray> inView(visible.cbegin(), visible.cend());
    settledThumbs.intersect(inView);
    if (thumbnail && !inView.contains(thumbnailKey)) mtp::Library::cancel(thumbnail);
    if (!live() || !library.scanAvailable() || busy() || yielding || thumbnail || decodingThumb || model.updating()) return;

    for (const auto &k : visible) if (const auto it = entry(k); it && cache->containsInMemory(diskKeyFor(*it))) settledThumbs.insert(k);
    for (const auto &key : visible) {
        if (settledThumbs.contains(key)) continue;
        const auto item = entry(key); if (!item) continue;
        const auto diskKey = diskKeyFor(*item);
        if (cache->hasDiskEntry(diskKey)) {
            if (!cache->isLoading(diskKey)) {
                const QPointer<MtpBrowse> self(this);
                cache->requestFromDisk(diskKey, [self, key, stamp = scope](QImage f) {
                    if (!self || self->scope != stamp) return;
                    if (!f.isNull()) { self->settledThumbs.insert(key); self->failedThumbs.remove(key); self->gallery.repaintThumbnails(); }
                    self->scheduleThumb();
                });
            }
            continue;
        }
        const QPointer<MtpBrowse> self(this);
        thumbnailKey = key;
        if (item->type == mtp::EntryType::Image && gifName(item->view.originalName.toUtf8())) {
            thumbnail = gifPreview(*item, false, [self, key, diskKey, stamp = scope, obs = item->view](mtp::Status st, ImagePreview p) {
                if (!self || self->scope != stamp) return;
                self->thumbnail.reset(); self->thumbnailKey.clear();
                if (st.code == mtp::Code::ScanStalled || st.code == mtp::Code::Disconnected) return;
                if (const auto cur = self->entry(key); st.code != mtp::Code::Cancelled && self->live() &&
                    cur && cur->view == obs && self->gallery.visibleMediaKeys().contains(key)) self->settleThumb(key, diskKey, p.image);
                self->scheduleThumb();
            });
            break;
        }
        const bool canFb = item->type == mtp::EntryType::Image && item->view.bytes > 0 && item->view.bytes <= kMtpImageFallbackThumbBytes;
        const auto target = *item;
        thumbnail = library.thumbnail(scope, target, [self, key, diskKey, stamp = scope, target, canFb](mtp::Status st, QByteArray bytes) {
            if (!self || self->scope != stamp) return;
            self->thumbnail.reset(); self->thumbnailKey.clear();
            if (st.code == mtp::Code::ScanStalled || st.code == mtp::Code::Disconnected) return;
            if (st.code == mtp::Code::Cancelled || !self->live()) { self->scheduleThumb(); return; }
            if (!bytes.isEmpty()) { self->decodeAndStore(key, diskKey, stamp, target.view, std::move(bytes)); return; }
            if (!canFb) { self->settleThumb(key, diskKey, {}); self->scheduleThumb(); return; }
            const auto buf = std::make_shared<QByteArray>();
            self->thumbnailKey = key;
            self->thumbnail = self->library.previewPrefix(stamp, target, target.view.bytes,
                [buf](QByteArrayView part) { buf->append(part.data(), part.size()); return true; },
                [self, key, diskKey, stamp, obs = target.view, buf](mtp::Status fbSt) {
                    if (!self || self->scope != stamp) return;
                    self->thumbnail.reset(); self->thumbnailKey.clear();
                    if (fbSt.code == mtp::Code::ScanStalled || fbSt.code == mtp::Code::Disconnected) return;
                    if (fbSt.ok() && !buf->isEmpty() && self->live()) { self->decodeAndStore(key, diskKey, stamp, obs, std::move(*buf)); return; }
                    if (fbSt.code != mtp::Code::Cancelled) self->settleThumb(key, diskKey, {});
                    self->scheduleThumb();
                });
        });
        break;
    }
}
}
