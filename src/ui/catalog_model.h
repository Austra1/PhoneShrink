#pragma once
#include "contracts/mtp.h"
#include <QAbstractTableModel>
#include <QFutureWatcher>
#include <QHash>
#include <functional>

namespace phoneshrink {
template<class> struct TestAccess;
enum class Match { Match, No };

struct CatalogFilter {
    QString search, codec;
    quint64 minBytes = 0;
    int minShortEdge = 0;
    QByteArray parentRaw;
    bool hidden = false, hideProcessed = false;
    bool operator==(const CatalogFilter &) const = default;
};

struct CatalogRow {
    FileObservation file;
    QString title, directory, pathForSearch, localFile;
    std::shared_ptr<const BrowseMedia> media;
    QString libraryPath;
    struct MtpRow {
        QByteArray key, parent;
        MtpSnapshot source;
        bool operator==(const MtpRow &) const = default;
    };
    std::optional<MtpRow> mtp{};
    Processed processed = Processed::No;
    quint64 bytes() const { return mtp ? mtp->source.bytes : file.bytes; }
    QByteArray key() const { return mtp ? mtp->key : file.path; }
    QByteArray parent() const { return mtp ? mtp->parent : file.path.left(file.path.lastIndexOf('/')); }
    QByteArray mediaName() const { return mtp ? title.toUtf8() : file.path; }
    bool empty() const { return !mtp && file.path.isEmpty(); }
    bool sameSource(const CatalogRow &r) const {
        return file == r.file && mtp == r.mtp && (!mtp || pathForSearch == r.pathForSearch);
    }
};

class CatalogModel final : public QAbstractTableModel {
    Q_OBJECT
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    enum Col { Name, Directory, Size, Duration, Dimensions, Codec, Fps, Bitrate, Capture, Columns, Modified };
    explicit CatalogModel(QObject *parent = nullptr);
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &, int role) const override;
    void sort(int column, Qt::SortOrder order) override;
    void setFilter(CatalogFilter filter);
    void reset();
    void setMediaKind(MediaKind);
    void append(MediaKind, QVector<CatalogRow> batch);
    void append(QVector<CatalogRow> batch, bool updateExisting = false);
    void remove(MediaKind, const QVector<QByteArray> &keys);
    void applyMedia(int id, BrowseMedia);
    bool emptyBecauseVideoMetadataUnread() const;
    bool emptyBecauseImageDimensionsUnread() const;
    void settleOrder();
    void setProcessed(std::function<Processed(const CatalogRow &)>);
    void refreshProcessed();
    int idAt(int row) const;
    int rowFor(int id) const;
    const CatalogRow &entry(int id) const { return entries[id]; }
    Match verdict(int id) const;
    int count() const { return paths.size(); }
    int definitive() const { return matches; }
    bool updating() const { return computing || dirty; }
    bool ordered() const { return sortCol >= 0; }
signals:
    void viewBefore();
    void viewAfter();
    void resultChanged();
private:
    struct Sorted { QVector<int> ids; int scanned = 0; quint64 generation = 0; };
    void schedule();
    void commitResult(Sorted result);
    static Sorted computeOrder(const QVector<CatalogRow> &rows, const CatalogFilter &f, int col, Qt::SortOrder dir, quint64 gen);

    QVector<CatalogRow> entries, hiddenEntries;
    QHash<QByteArray, int> paths, hiddenPaths;
    QVector<int> visible, positions;
    CatalogFilter wanted, active;
    std::function<Processed(const CatalogRow &)> processedLookup;
    QFutureWatcher<Sorted> watcher;
    quint64 generation = 0;
    int sortCol = -1, matches = 0;
    Qt::SortOrder order = Qt::AscendingOrder;
    bool dirty = false, computing = false;
    MediaKind mediaKind = MediaKind::Video;
};

CatalogRow makeRow(FileObservation file, QString localFile = {});
QString sizeLabel(quint64);
QString mediaLabel(MediaKind);
QString mediaCell(const BrowseMedia *, CatalogModel::Col);
}
