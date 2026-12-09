#pragma once
#include "catalog/thumbnail.h"
#include "ui/gallery.h"
#include <QCache>
#include <QDateTime>
#include <QMutex>
#include <QSet>
#include <QThreadPool>
#include <atomic>

namespace phoneshrink {
class CatalogModel;
struct CatalogRow;
struct MtpDeviceKey;
struct MtpSnapshot;

// Shared memory + async disk LRU cache for ADB and MTP thumbnails (all disk/PNG I/O runs off GUI thread).
class ThumbnailCache final : public QObject {
    Q_OBJECT
public:
    explicit ThumbnailCache(QString diskDir = {}, QObject *parent = nullptr);
    ~ThumbnailCache() override;
    struct DiskUsage { qint64 bytes = 0; qsizetype count = 0; };
    QString diskDirectory() const;
    void setDiskDirectory(QString diskDir);
    DiskUsage diskUsage() const;
    qint64 clearDiskSync();
    static DiskUsage scanDirectoryUsage(const QString &diskDir);
    static qint64 clearDirectorySync(const QString &diskDir, bool removeEmptyDir = false);
    QImage memoryImage(const QByteArray &key) const;
    bool containsInMemory(const QByteArray &key) const { return memory.contains(key); }
    bool hasDiskEntry(const QByteArray &key) const;
    bool isLoading(const QByteArray &key) const { return loading.contains(key); }
    void requestFromDisk(const QByteArray &key, std::function<void(QImage)> onDone);
    void store(const QByteArray &key, const QImage &image);
    void evict(const QByteArray &key);
    void clearMemory() { memory.clear(); }
    void setMemoryLimit(qsizetype bytes) { memory.setMaxCost(bytes); }
    static QByteArray adbKey(const DeviceRef &, const FileObservation &, MediaKind);
    static QByteArray mtpKey(const MtpDeviceKey &, const MtpSnapshot &, MediaKind);
signals:
    void diskUsageChanged();
private:
    struct DiskEntry { qint64 bytes = 0; QDateTime accessed; };
    struct DiskState {
        QMutex mutex;
        QString dir;
        QHash<QByteArray, DiskEntry> entries;
        qint64 totalBytes = 0;
        bool initialized = false, indexing = false, closed = false;
        std::atomic<quint64> generation{0};
    };
    static QString filePath(const QString &dir, const QByteArray &key);
    static void ensureIndexed(DiskState &);
    static void trimLocked(DiskState &);

    mutable QCache<QByteArray, QImage> memory{16 * 1024 * 1024};
    QSet<QByteArray> loading;
    std::shared_ptr<DiskState> disk;
    QThreadPool pool;
};

class GalleryThumbnails final : public QObject {
    Q_OBJECT
public:
    GalleryThumbnails(const RunPaths &, Gallery &, CatalogModel &, const VideoLibrary &,
                      VideoLibrary::Read, std::function<bool(const DeviceRef &)>, QObject *parent,
                      QString diskDir = {});
    ~GalleryThumbnails() override;
    void pause(bool);
    bool idle() const { return active.isEmpty(); }
    QImage image(const FileObservation &) const;
    ThumbnailState lookup(const CatalogRow &) const;
    void remember(const DeviceRef &, const FileObservation &, const QImage &);
    ThumbnailCache &sharedCache() { return cache; }
signals:
    void settled(const FileObservation &, ThumbResult, quint64 reserved, quint64 received);
protected:
    bool eventFilter(QObject *, QEvent *) override;
private:
    struct Card { FileObservation file; QByteArray key; bool visible = false; };
    struct Attempt { std::shared_ptr<ThumbBudget> budget; bool failed = false; };
    struct Active { ThumbTask *task; bool cancelled = false; };
    void schedule();
    void scheduleFirstScreen();
    void invalidate(bool reset);
    void update();
    void cancel(Active &);
    bool unavailable(const Card &) const;

    RunPaths paths;
    Gallery &gallery;
    CatalogModel &model;
    const VideoLibrary &library;
    VideoLibrary::Read read;
    std::function<bool(const DeviceRef &)> current;
    ThumbnailCache cache;
    QTimer timer;
    quint64 epoch = 0;
    bool paused = false;
    QHash<QByteArray, Card> targets;
    QHash<QByteArray, Attempt> attempts;
    QHash<QByteArray, Active> active;
};
}
