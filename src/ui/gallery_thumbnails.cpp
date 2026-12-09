#include "ui/gallery_thumbnails.h"
#include "runtime/local_path.h"
#include "ui/catalog_model.h"
#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QEvent>
#include <QImageReader>
#include <QListView>
#include <QPointer>
#include <QSaveFile>
#include <QScrollBar>
#include <algorithm>

namespace phoneshrink {
namespace {
constexpr qint64 kDiskLimit = 128LL * 1024 * 1024;
constexpr int kMaxTasks = 2, kNearCards = 4, kMaxAttempts = 4, kViewportIntervalMs = 55;
bool isThumbHex64(const QString &baseName) {
    if (baseName.size() != 64) return false;
    for (QChar ch : baseName) {
        const ushort u = ch.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F'))) return false;
    }
    return true;
}
} // namespace

QByteArray ThumbnailCache::adbKey(const DeviceRef &d, const FileObservation &s, MediaKind k) {
    QByteArray id; QDataStream out(&id, QIODevice::WriteOnly); out.setVersion(QDataStream::Qt_6_0);
    out << quint32(k == MediaKind::Image ? (gifName(s.path) ? 3 : 2) : 1)
        << d.serial << s.root << s.dev << s.path << s.bytes << s.inode << s.mtimeSeconds << s.mtimeText;
    return QCryptographicHash::hash(id, QCryptographicHash::Sha256).toHex();
}

QByteArray ThumbnailCache::mtpKey(const MtpDeviceKey &d, const MtpSnapshot &s, MediaKind k) {
    QByteArray id; QDataStream out(&id, QIODevice::WriteOnly); out.setVersion(QDataStream::Qt_6_0);
    out << quint32(k == MediaKind::Image ? 12 : 11)
        << d.usbSerial << d.pnpInstance << s.object.volumePuid << s.object.parentPuid << s.object.wpdPuid << s.originalName << s.bytes << s.modified;
    return QCryptographicHash::hash(id, QCryptographicHash::Sha256).toHex();
}

QString ThumbnailCache::filePath(const QString &dir, const QByteArray &key) {
    return dir + QLatin1Char('/') + QString::fromLatin1(key) + QStringLiteral(".png");
}

void ThumbnailCache::ensureIndexed(DiskState &st) {
    QMutexLocker lock(&st.mutex);
    if (st.initialized || st.indexing || st.dir.isEmpty()) return;
    st.indexing = true;
    const QString dir = st.dir;
    lock.unlock();
    QHash<QByteArray, DiskEntry> found;
    if (runtime::driveOnline(dir) && runtime::plainDirectory(dir)) {
        for (const auto &f : QDir(runtime::fileApiPath(dir)).entryInfoList({QStringLiteral("*.png")}, QDir::Files | QDir::NoSymLinks))
            if (isThumbHex64(f.baseName())) found.insert(f.baseName().toLatin1(), {f.size(), f.lastModified()});
    }
    lock.relock();
    for (auto it = found.cbegin(); it != found.cend(); ++it)
        if (!st.entries.contains(it.key())) { st.entries.insert(it.key(), it.value()); st.totalBytes += it.value().bytes; }
    trimLocked(st);
    st.initialized = true;
    st.indexing = false;
}

void ThumbnailCache::trimLocked(DiskState &st) {
    if (st.totalBytes <= kDiskLimit || st.dir.isEmpty()) return;
    auto keys = st.entries.keys();
    std::sort(keys.begin(), keys.end(), [&](const auto &a, const auto &b) { return st.entries[a].accessed < st.entries[b].accessed; });
    for (const auto &k : keys) {
        const auto p = runtime::fileApiPath(filePath(st.dir, k));
        if (QFile::remove(p) || !QFileInfo::exists(p)) st.totalBytes -= st.entries.take(k).bytes;
        if (st.totalBytes <= kDiskLimit) break;
    }
}

ThumbnailCache::ThumbnailCache(QString diskDir, QObject *parent) : QObject(parent), disk(std::make_shared<DiskState>()) {
    pool.setMaxThreadCount(1);
    disk->dir = runtime::canonicalLocalPath(diskDir);
    if (!disk->dir.isEmpty()) {
        const QPointer<ThumbnailCache> self(this);
        const quint64 gen = disk->generation.load(std::memory_order_acquire);
        pool.start([self, st = disk, gen] {
            if (st->generation.load(std::memory_order_acquire) != gen) return;
            ensureIndexed(*st);
            if (self && st->generation.load(std::memory_order_acquire) == gen)
                QMetaObject::invokeMethod(self, &ThumbnailCache::diskUsageChanged, Qt::QueuedConnection);
        });
    }
}

ThumbnailCache::~ThumbnailCache() {
    disk->generation.fetch_add(1, std::memory_order_acq_rel);
    { QMutexLocker lock(&disk->mutex); disk->closed = true; }
    pool.waitForDone();
}
QString ThumbnailCache::diskDirectory() const { QMutexLocker l(&disk->mutex); return disk->dir; }
void ThumbnailCache::setDiskDirectory(QString diskDir) {
    const QString target = runtime::canonicalLocalPath(diskDir);
    {
        QMutexLocker l(&disk->mutex);
        if (disk->closed || target.compare(disk->dir, Qt::CaseInsensitive) == 0) return;
    }
    disk->generation.fetch_add(1, std::memory_order_acq_rel);
    pool.waitForDone();
    if (!target.isEmpty()) QDir().mkpath(runtime::fileApiPath(target));
    {
        QMutexLocker l(&disk->mutex);
        if (disk->closed) return;
        disk->dir = target;
        disk->entries.clear();
        disk->totalBytes = 0;
        disk->initialized = false;
        disk->indexing = false;
    }
    if (!target.isEmpty()) {
        const QPointer<ThumbnailCache> self(this);
        const quint64 gen = disk->generation.load(std::memory_order_acquire);
        pool.start([self, st = disk, gen] {
            if (st->generation.load(std::memory_order_acquire) != gen) return;
            ensureIndexed(*st);
            if (self && st->generation.load(std::memory_order_acquire) == gen)
                QMetaObject::invokeMethod(self, &ThumbnailCache::diskUsageChanged, Qt::QueuedConnection);
        });
    } else {
        emit diskUsageChanged();
    }
}
ThumbnailCache::DiskUsage ThumbnailCache::scanDirectoryUsage(const QString &diskDir) {
    const QString clean = runtime::canonicalLocalPath(diskDir);
    if (clean.isEmpty() || !runtime::driveOnline(clean) || !runtime::plainDirectory(clean)) return {};
    DiskUsage u;
    for (const auto &f : QDir(runtime::fileApiPath(clean)).entryInfoList({QStringLiteral("*.png")}, QDir::Files | QDir::NoSymLinks)) {
        if (isThumbHex64(f.baseName())) { u.bytes += f.size(); ++u.count; }
    }
    return u;
}
qint64 ThumbnailCache::clearDirectorySync(const QString &diskDir, bool removeEmptyDir) {
    const QString clean = runtime::canonicalLocalPath(diskDir);
    if (clean.isEmpty() || !runtime::driveOnline(clean) || !runtime::plainDirectory(clean)) return 0;
    qint64 freed = 0;
    for (const auto &f : QDir(runtime::fileApiPath(clean)).entryInfoList({QStringLiteral("*.png")}, QDir::Files | QDir::NoSymLinks)) {
        if (!isThumbHex64(f.baseName())) continue;
        const qint64 sz = f.size();
        const QString apiPath = runtime::fileApiPath(f.absoluteFilePath());
        if (QFile::remove(apiPath) || !QFileInfo::exists(apiPath)) freed += sz;
    }
    if (removeEmptyDir) QDir().rmdir(runtime::fileApiPath(clean));
    return freed;
}
ThumbnailCache::DiskUsage ThumbnailCache::diskUsage() const {
    QMutexLocker l(&disk->mutex);
    if (disk->dir.isEmpty()) return {};
    if (disk->initialized) return {qMax<qint64>(0, disk->totalBytes), disk->entries.size()};
    const QString dir = disk->dir;
    l.unlock();
    return scanDirectoryUsage(dir);
}
qint64 ThumbnailCache::clearDiskSync() {
    disk->generation.fetch_add(1, std::memory_order_acq_rel);
    pool.waitForDone();
    qint64 freed = 0;
    {
        QMutexLocker l(&disk->mutex);
        if (disk->dir.isEmpty() || disk->closed) return 0;
        const QString dir = disk->dir;
        QHash<QByteArray, DiskEntry> remaining;
        qint64 remainingBytes = 0;
        if (runtime::driveOnline(dir) && runtime::plainDirectory(dir)) {
            for (const auto &f : QDir(runtime::fileApiPath(dir)).entryInfoList({QStringLiteral("*.png")}, QDir::Files | QDir::NoSymLinks)) {
                if (!isThumbHex64(f.baseName())) continue;
                const qint64 sz = f.size();
                const QString apiPath = runtime::fileApiPath(f.absoluteFilePath());
                if (QFile::remove(apiPath) || !QFileInfo::exists(apiPath)) {
                    freed += sz;
                } else {
                    remaining.insert(f.baseName().toLatin1(), {sz, f.lastModified()});
                    remainingBytes += sz;
                }
            }
        }
        disk->entries = std::move(remaining);
        disk->totalBytes = remainingBytes;
        disk->initialized = true;
    }
    emit diskUsageChanged();
    return freed;
}
QImage ThumbnailCache::memoryImage(const QByteArray &k) const { const auto *c = memory.object(k); return c ? *c : QImage{}; }
bool ThumbnailCache::hasDiskEntry(const QByteArray &k) const { QMutexLocker l(&disk->mutex); return !disk->dir.isEmpty() && (!disk->initialized || disk->entries.contains(k)); }

void ThumbnailCache::requestFromDisk(const QByteArray &key, std::function<void(QImage)> onDone) {
    if (const auto img = memoryImage(key); !img.isNull()) { if (onDone) onDone(img); return; }
    if (loading.contains(key)) return;
    {
        QMutexLocker lock(&disk->mutex);
        if (disk->dir.isEmpty() || (disk->initialized && !disk->entries.contains(key))) { lock.unlock(); if (onDone) onDone({}); return; }
    }
    loading.insert(key);
    const QPointer<ThumbnailCache> self(this);
    const quint64 gen = disk->generation.load(std::memory_order_acquire);
    pool.start([self, st = disk, gen, key, onDone = std::move(onDone)]() mutable {
        QImage frame;
        if (st->generation.load(std::memory_order_acquire) == gen) {
            ensureIndexed(*st);
            QString path;
            { QMutexLocker l(&st->mutex); if (!st->closed && !st->dir.isEmpty() && st->entries.contains(key)) path = filePath(st->dir, key); }
            if (!path.isEmpty() && st->generation.load(std::memory_order_acquire) == gen) {
                const QString apiPath = runtime::fileApiPath(path);
                const QFileInfo info(apiPath);
                if (info.isFile() && !info.isSymLink() && info.size() <= 512 * 1024) {
                    QImageReader r(apiPath, "png");
                    if (const auto sz = r.size(); sz.isValid() && sz.width() <= 320 && sz.height() <= 180) frame = r.read();
                }
                if (frame.isNull()) {
                    QMutexLocker l(&st->mutex);
                    if (QFile::remove(apiPath) || !QFileInfo::exists(apiPath)) st->totalBytes -= st->entries.take(key).bytes;
                } else {
                    const auto now = QDateTime::currentDateTimeUtc();
                    QFile touch(apiPath); if (touch.open(QIODevice::ReadWrite)) touch.setFileTime(now, QFileDevice::FileModificationTime);
                    QMutexLocker l(&st->mutex); if (auto it = st->entries.find(key); it != st->entries.end()) it->accessed = now;
                }
            }
        }
        QMetaObject::invokeMethod(self, [self, key, frame = std::move(frame), onDone = std::move(onDone)] {
            if (!self) return;
            self->loading.remove(key);
            if (!frame.isNull()) self->memory.insert(key, new QImage(frame), qMax<qsizetype>(1, frame.sizeInBytes()));
            if (onDone) onDone(frame);
        }, Qt::QueuedConnection);
    });
}

void ThumbnailCache::store(const QByteArray &key, const QImage &image) {
    if (image.isNull()) return;
    memory.insert(key, new QImage(image), qMax<qsizetype>(1, image.sizeInBytes()));
    { QMutexLocker l(&disk->mutex); if (disk->dir.isEmpty() || disk->closed) return; }
    const QPointer<ThumbnailCache> self(this);
    const quint64 gen = disk->generation.load(std::memory_order_acquire);
    pool.start([self, st = disk, gen, key, image] {
        if (st->generation.load(std::memory_order_acquire) != gen) return;
        ensureIndexed(*st);
        if (st->generation.load(std::memory_order_acquire) != gen) return;
        QString dir, path;
        { QMutexLocker l(&st->mutex); if (st->closed || st->dir.isEmpty()) return; dir = st->dir; path = filePath(st->dir, key); }
        if (!runtime::driveOnline(dir)) return;
        if (!runtime::plainDirectory(dir) && !QDir().mkpath(runtime::fileApiPath(dir))) return;
        QSaveFile f(runtime::fileApiPath(path));
        if (!f.open(QIODevice::WriteOnly) || !image.save(&f, "PNG")) return;
        const auto bytes = f.size();
        if (st->generation.load(std::memory_order_acquire) != gen) return;
        if (!f.commit()) return;
        {
            QMutexLocker l(&st->mutex);
            if (st->dir.compare(dir, Qt::CaseInsensitive) != 0) return;
            st->totalBytes += bytes - st->entries.value(key).bytes;
            st->entries.insert(key, {bytes, QDateTime::currentDateTimeUtc()});
            trimLocked(*st);
        }
        if (self && st->generation.load(std::memory_order_acquire) == gen)
            QMetaObject::invokeMethod(self, &ThumbnailCache::diskUsageChanged, Qt::QueuedConnection);
    });
}

void ThumbnailCache::evict(const QByteArray &key) {
    memory.remove(key);
    { QMutexLocker l(&disk->mutex); if (disk->dir.isEmpty() || disk->closed) return; }
    const QPointer<ThumbnailCache> self(this);
    const quint64 gen = disk->generation.load(std::memory_order_acquire);
    pool.start([self, st = disk, gen, key] {
        if (st->generation.load(std::memory_order_acquire) != gen) return;
        bool changed = false;
        {
            QMutexLocker l(&st->mutex);
            if (st->closed || st->dir.isEmpty()) return;
            const auto p = runtime::fileApiPath(filePath(st->dir, key));
            if (QFile::remove(p) || !QFileInfo::exists(p)) {
                const auto removed = st->entries.take(key).bytes;
                st->totalBytes = qMax<qint64>(0, st->totalBytes - removed);
                changed = removed > 0;
            }
        }
        if (changed && self && st->generation.load(std::memory_order_acquire) == gen)
            QMetaObject::invokeMethod(self, &ThumbnailCache::diskUsageChanged, Qt::QueuedConnection);
    });
}

GalleryThumbnails::GalleryThumbnails(const RunPaths &p, Gallery &g, CatalogModel &m, const VideoLibrary &index,
                                     VideoLibrary::Read r, std::function<bool(const DeviceRef &)> live, QObject *parent,
                                     QString diskDir)
    : QObject(parent), paths(p), gallery(g), model(m), library(index), read(std::move(r)), current(std::move(live)),
      cache(diskDir.isEmpty() ? p.thumbnailCache() : std::move(diskDir), this) {
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, this, &GalleryThumbnails::update);
    auto *v = gallery.videoView(); v->viewport()->installEventFilter(this);
    connect(v->verticalScrollBar(), &QScrollBar::valueChanged, this, &GalleryThumbnails::schedule);
    connect(v->verticalScrollBar(), &QScrollBar::rangeChanged, this, &GalleryThumbnails::schedule);
    connect(&gallery, &Gallery::contextChanged, this, [this] { invalidate(false); scheduleFirstScreen(); });
    connect(&model, &CatalogModel::viewAfter, this, &GalleryThumbnails::schedule);
    connect(&model, &CatalogModel::resultChanged, this, &GalleryThumbnails::schedule);
    connect(&library, &VideoLibrary::reset, this, [this] { invalidate(true); });
    connect(&library, &VideoLibrary::changed, this, [this] {
        if (library.state().phase == ScanPhase::Disconnected || !current(library.state().token.device))
            for (auto &job : active) cancel(job);
        schedule();
    });
    schedule();
}

GalleryThumbnails::~GalleryThumbnails() { for (auto &job : active) cancel(job); }

bool GalleryThumbnails::eventFilter(QObject *, QEvent *e) {
    if (e->type() == QEvent::Hide) invalidate(false);
    else if (e->type() == QEvent::Show) scheduleFirstScreen();
    else if (e->type() == QEvent::Resize) schedule();
    return false;
}

void GalleryThumbnails::schedule() { if (!timer.isActive() && gallery.page() != Gallery::Page::Home && gallery.videoView()->isVisible()) timer.start(kViewportIntervalMs); }
void GalleryThumbnails::scheduleFirstScreen() { if (gallery.page() != Gallery::Page::Home && gallery.videoView()->isVisible()) timer.start(0); }
void GalleryThumbnails::cancel(Active &job) { if (!job.cancelled) { job.cancelled = true; job.task->cancel(); } }

void GalleryThumbnails::invalidate(bool reset) {
    timer.stop(); ++epoch;
    for (auto &job : active) cancel(job);
    targets.clear();
    if (reset) attempts.clear();
}

void GalleryThumbnails::pause(bool value) {
    if (value == paused) return;
    paused = value;
    if (paused) for (auto &job : active) cancel(job);
    schedule();
}

QImage GalleryThumbnails::image(const FileObservation &f) const {
    if (const auto c = targets.constFind(f.path); c != targets.cend() && c->file == f) return cache.memoryImage(c->key);
    const auto found = library.files().constFind(f.path);
    const auto &st = library.state();
    if (found == library.files().cend() || *found != f || st.token.device.serial.isEmpty()) return {};
    return cache.memoryImage(ThumbnailCache::adbKey(st.token.device, f, st.token.kind));
}

ThumbnailState GalleryThumbnails::lookup(const CatalogRow &row) const {
    if (row.mtp) return {};
    if (const auto img = image(row.file); !img.isNull()) return {img, false};
    const auto c = targets.constFind(row.file.path);
    return {{}, c != targets.cend() && c->file == row.file && unavailable(*c)};
}

void GalleryThumbnails::remember(const DeviceRef &dev, const FileObservation &f, const QImage &frame) {
    cache.store(ThumbnailCache::adbKey(dev, f, MediaKind::Image), imageCard(frame));
    gallery.repaintThumbnails();
}

bool GalleryThumbnails::unavailable(const Card &c) const {
    if (cache.containsInMemory(c.key)) return false;
    if (!ThumbTask::supports(c.file, library.mediaKind())) return true;
    const auto it = attempts.constFind(c.key);
    return it != attempts.cend() && (it->failed || (!active.contains(c.key) && it->budget->attempts >= kMaxAttempts));
}

void GalleryThumbnails::update() {
    if (!gallery.videoView()->isVisible() || gallery.page() == Gallery::Page::Home) return;
    const bool firstScreen = timer.interval() == 0;
    if (firstScreen && model.updating()) { schedule(); return; }
    auto rows = gallery.visibleRows();
    if (rows.isEmpty()) {
        for (auto &job : active) cancel(job);
        targets.clear();
        if (firstScreen) schedule();
        return;
    }
    const int first = rows.first(), last = rows.last();
    const qsizetype shown = rows.size();
    const auto &st = library.state();
    for (int n = 1; st.token.kind == MediaKind::Video && n <= kNearCards / 2; ++n) {
        if (last + n < model.rowCount()) rows.append(last + n);
        if (first - n >= 0) rows.append(first - n);
    }
    const bool live = !paused && st.phase != ScanPhase::Disconnected && current(st.token.device);
    QHash<QByteArray, Card> next; QVector<Card> pending; QSet<QByteArray> desired;
    for (qsizetype i = 0; i < rows.size(); ++i) {
        const int id = model.idAt(rows[i]); if (id < 0) continue;
        const auto &file = model.entry(id).file;
        if (const auto found = library.files().constFind(file.path); found == library.files().cend() || *found != file) continue;
        const auto old = targets.constFind(file.path);
        const auto key = old != targets.cend() && old->file == file ? old->key : ThumbnailCache::adbKey(st.token.device, file, st.token.kind);
        const Card card{file, key, i < shown};
        next.insert(file.path, card);
        if (cache.containsInMemory(key) || unavailable(card)) continue;
        if (cache.hasDiskEntry(key)) {
            if (!cache.isLoading(key)) {
                const QPointer<GalleryThumbnails> self(this);
                cache.requestFromDisk(key, [self, page = epoch](QImage frame) {
                    if (!self || page != self->epoch) return;
                    if (!frame.isNull()) self->gallery.repaintThumbnails(); else self->schedule();
                });
            }
            continue;
        }
        if (live) { pending.append(card); desired.insert(key); }
    }
    targets = std::move(next);
    for (auto job = active.begin(); job != active.end(); ++job) if (!desired.contains(job.key())) cancel(job.value());
    int visibleWaiting = 0;
    for (const auto &c : pending) { if (!c.visible) break; if (!active.contains(c.key)) ++visibleWaiting; }
    auto need = visibleWaiting - (kMaxTasks - active.size());
    for (const auto &c : pending) {
        if (need <= 0) break;
        if (auto it = active.find(c.key); !c.visible && it != active.end() && !it->cancelled) { cancel(*it); --need; }
    }
    for (const auto &c : pending) {
        if (active.size() >= kMaxTasks) break;
        if (active.contains(c.key)) continue;
        auto &att = attempts[c.key]; if (!att.budget) att.budget = std::make_shared<ThumbBudget>();
        auto *task = new ThumbTask(this, paths, read, st.token.device, c.file, att.budget, st.token.kind,
            [this, c, token = st.token, page = epoch, budget = att.budget](ThumbResult r, QImage frame) {
                const auto was = active.take(c.key);
                const auto now = targets.constFind(c.file.path);
                if (was.cancelled) r = ThumbResult::Cancelled;
                if (page == epoch && now != targets.cend() && now->key == c.key && current(token.device) && library.fresh(token, {c.file})) {
                    if (r == ThumbResult::Ready) cache.store(c.key, frame);
                    if (r == ThumbResult::Unavailable) attempts[c.key].failed = true;
                }
                emit settled(c.file, r, budget->used, budget->used);
                schedule();
            });
        active.insert(c.key, {task, false});
    }
    gallery.repaintThumbnails();
}
}
