#pragma once
#include "catalog/library.h"
#include "catalog/thumbnail.h"
#include "mtp/library.h"
#include "ui/gallery.h"
#include <QSet>
#include <QTimer>

namespace phoneshrink {
template<class> struct TestAccess;
class CatalogModel;
class ThumbnailCache;
struct CatalogRow;

struct MtpPick { mtp::Scope scope; MediaKind kind; QVector<QPair<QByteArray, mtp::Entry>> rows; };

class MtpBrowse final : public QObject {
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    MtpBrowse(mtp::Library &, Gallery &, CatalogModel &, std::function<void()> changed, ThumbnailCache *sharedCache = nullptr);
    ~MtpBrowse() override;
    void clear();
    void scan(const MtpDeviceRef &);
    bool refreshFolder(const QByteArray &, mtp::Library::Done);
    bool refreshingFolder() const { return bool(folderIndexing); }
    void stopScan();
    void priority(bool);
    void showGroups(MediaKind);
    bool fresh(const MtpPick &) const;
    QString folderLabel(const QByteArray &key) const;
    std::optional<mtp::Entry> entry(const QByteArray &) const;
    mtp::Ticket gifPreview(const mtp::Entry &, bool detail, std::function<void(mtp::Status, ImagePreview)>);
    ThumbnailState lookupThumbnail(const CatalogRow &) const;
    void rememberThumbnail(const QByteArray &, const QImage &);
    bool busy() const { return bool(indexing) || refreshingFolder(); }
    bool hasVolumes() const { return !folders.isEmpty(); }
    bool live() const { return library.live(scope); }
    LibraryState state() const;
    void edited(MediaKind, const MtpDeviceRef &, const MtpSnapshot &, const MtpSnapshot &);

    mtp::Library &library;
    mtp::Scope scope;
    mtp::Status status;
private:
    void add(mtp::Batch);
    mtp::Status replaceFolder(const QByteArray &, QVector<mtp::Entry>);
    CatalogRow makeMtpRow(const QByteArray &, const mtp::Entry &) const;
    QByteArray diskKeyFor(const mtp::Entry &) const;
    void settleThumb(const QByteArray &key, const QByteArray &diskKey, const QImage &frame);
    void invalidateThumb(const QByteArray &);
    void scheduleThumb();
    void nextThumb();
    void decodeAndStore(const QByteArray &key, const QByteArray &diskKey, const mtp::Scope &, const MtpSnapshot &, QByteArray);
    bool eventFilter(QObject *, QEvent *) override;

    Gallery &gallery;
    CatalogModel &model;
    std::function<void()> changed;
    std::unique_ptr<ThumbnailCache> ownedCache;
    ThumbnailCache *cache = nullptr;
    struct Folder { QString label; mtp::Folder target; };
    QHash<QByteArray, Folder> folders;
    QHash<QByteArray, mtp::Entry> files;
    QHash<QByteArray, QSet<QByteArray>> members;
    std::array<QHash<QByteArray, DirectoryGroup>, 2> groups;
    QSet<QByteArray> updating, settledThumbs, failedThumbs;
    QHash<QByteArray, mtp::Ticket> editTickets;
    QHash<QByteArray, quint64> editGenerations;
    quint64 nextEditGeneration = 0;
    QTimer thumbTimer;
    mtp::Ticket indexing, folderIndexing, thumbnail;
    QByteArray refreshingParent, thumbnailKey;
    std::shared_ptr<std::atomic_bool> thumbDecodeCancel;
    bool yielding = false, decodingThumb = false;
};
}
