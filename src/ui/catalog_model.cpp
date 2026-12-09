#include "ui/catalog_model.h"
#include "device/protocol.h"
#include <QTextDocument>
#include <QtConcurrentRun>
#include <algorithm>

namespace phoneshrink {
namespace {
using namespace Qt::StringLiterals;
constexpr qsizetype kSyncFilterThreshold = 2000;

template<class T, class F> QString cell(const Field<T> &field, F fmt) {
    return field.state == FieldState::Known ? fmt(field.value)
         : field.state == FieldState::Failed ? u"读取失败"_s
         : field.state == FieldState::Unavailable ? u"未提供"_s : u"待读取"_s;
}

bool accepts(const CatalogRow &row, const CatalogFilter &f) {
    if (f.hidden || row.empty() || (!f.parentRaw.isEmpty() && row.parent() != f.parentRaw)) return false;
    if ((f.hideProcessed && row.processed != Processed::No) || row.bytes() < f.minBytes) return false;
    if (!f.search.isEmpty() && !(row.libraryPath.isEmpty() ? row.pathForSearch : row.libraryPath).contains(f.search, Qt::CaseInsensitive))
        return false;
    const bool hasCodec = row.media && row.media->codec.state == FieldState::Known;
    const bool hasDims = row.media && row.media->dimensions.state == FieldState::Known;
    if (f.minShortEdge && (f.minShortEdge < 0 ? hasDims
            : (!hasDims || qMin(row.media->dimensions.value.width(), row.media->dimensions.value.height()) < f.minShortEdge)))
        return false;
    return f.codec.isEmpty() || (f.codec == u"#unread"_s ? !hasCodec : (hasCodec && row.media->codec.value == f.codec));
}

template<class T> int cmp(const T &a, const T &b) { return a < b ? -1 : b < a ? 1 : 0; }

bool hasValue(const CatalogRow &row, int col) {
    if (col < CatalogModel::Duration || col == CatalogModel::Modified) return true;
    if (!row.media) return false;
    const auto &m = *row.media;
    switch (col) {
    case CatalogModel::Duration: return m.seconds.state == FieldState::Known;
    case CatalogModel::Dimensions: return m.dimensions.state == FieldState::Known;
    case CatalogModel::Codec: return m.codec.state == FieldState::Known;
    case CatalogModel::Fps: return m.averageFps.state == FieldState::Known;
    case CatalogModel::Bitrate: return m.bitsPerSecond.state == FieldState::Known;
    case CatalogModel::Capture: return m.captured.state == FieldState::Known;
    default: return false;
    }
}

int compareRows(const CatalogRow &a, const CatalogRow &b, int col) {
    switch (col) {
    case CatalogModel::Name: return QString::compare(a.title, b.title, Qt::CaseInsensitive);
    case CatalogModel::Directory: return QString::compare(a.directory, b.directory, Qt::CaseInsensitive);
    case CatalogModel::Size: return cmp(a.bytes(), b.bytes());
    case CatalogModel::Modified:
        if (a.mtp && b.mtp) return cmp(a.mtp->source.modified, b.mtp->source.modified);
        if (const int s = cmp(a.file.mtimeSeconds, b.file.mtimeSeconds)) return s;
        return cmp(a.file.mtimeText, b.file.mtimeText);
    case CatalogModel::Duration: return cmp(a.media->seconds.value, b.media->seconds.value);
    case CatalogModel::Dimensions: {
        const auto aa = a.media->dimensions.value, bb = b.media->dimensions.value;
        return cmp(qint64(aa.width()) * aa.height(), qint64(bb.width()) * bb.height());
    }
    case CatalogModel::Codec: return cmp(a.media->codec.value, b.media->codec.value);
    case CatalogModel::Fps: return cmp(a.media->averageFps.value, b.media->averageFps.value);
    case CatalogModel::Bitrate: return cmp(a.media->bitsPerSecond.value, b.media->bitsPerSecond.value);
    case CatalogModel::Capture: return cmp(a.media->captured.value, b.media->captured.value);
    default: return 0;
    }
}
} // namespace

CatalogRow makeRow(FileObservation file, QString localFile) {
    const auto split = file.path.lastIndexOf('/');
    auto title = displayPath(file.path.mid(split + 1));
    auto dir = displayPath(file.path.left(split));
    auto full = displayPath(file.path);
    return {std::move(file), std::move(title), std::move(dir), std::move(full), std::move(localFile), {}, {}};
}

QString sizeLabel(quint64 n) {
    if (n >= 1073741824) return QStringLiteral("%1 GiB").arg(double(n) / 1073741824., 0, 'f', 2);
    if (n >= 1048576) return QStringLiteral("%1 MiB").arg(double(n) / 1048576., 0, 'f', 1);
    if (n >= 1024) return QStringLiteral("%1 KiB").arg(double(n) / 1024., 0, 'f', 1);
    return QStringLiteral("%1 B").arg(n);
}

QString mediaLabel(MediaKind kind) { return kind == MediaKind::Image ? u"图片"_s : u"视频"_s; }

QString mediaCell(const BrowseMedia *m, CatalogModel::Col col) {
    if (!m) return u"待读取"_s;
    switch (col) {
    case CatalogModel::Duration: return cell(m->seconds, [](double d) {
        const auto s = qint64(d); return QStringLiteral("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QLatin1Char('0'));
    });
    case CatalogModel::Dimensions: return cell(m->dimensions, [](QSize s) { return QStringLiteral("%1 × %2").arg(s.width()).arg(s.height()); });
    case CatalogModel::Codec: return cell(m->codec, [](const QString &s) { return s.toUpper(); });
    case CatalogModel::Fps: return cell(m->averageFps, [](double v) { return QString::number(v, 'f', 2); });
    case CatalogModel::Bitrate: return cell(m->bitsPerSecond, [m](qint64 v) {
        return QStringLiteral("%1%2 Mb/s").arg(m->bitsPerSecond.source.startsWith(u"文件"_s) ? u"约 "_s : QString{}).arg(v / 1000000., 0, 'f', 2);
    });
    case CatalogModel::Capture: return cell(m->captured, [](const QString &s) { return s; });
    default: return {};
    }
}

CatalogModel::CatalogModel(QObject *parent) : QAbstractTableModel(parent) {
    connect(&watcher, &QFutureWatcher<Sorted>::finished, this, [this] {
        auto res = watcher.result(); computing = false;
        if (res.generation == generation) commitResult(std::move(res));
        else if (dirty) schedule();
        emit resultChanged();
    });
}

void CatalogModel::commitResult(Sorted result) {
    bool appended = false;
    for (int i = result.scanned; i < entries.size(); ++i)
        if (accepts(entries[i], wanted)) { result.ids << i; appended = true; }
    emit viewBefore();
    beginResetModel();
    active = wanted; visible = std::move(result.ids); matches = visible.size();
    positions = QVector<int>(entries.size(), -1);
    for (int i = 0; i < visible.size(); ++i) positions[visible[i]] = i;
    endResetModel();
    emit viewAfter();
    if (appended && sortCol >= 0) settleOrder();
}

int CatalogModel::rowCount(const QModelIndex &p) const { return p.isValid() ? 0 : visible.size(); }
int CatalogModel::columnCount(const QModelIndex &p) const { return p.isValid() ? 0 : 1; }
int CatalogModel::idAt(int row) const { return row >= 0 && row < visible.size() ? visible[row] : -1; }
int CatalogModel::rowFor(int id) const { return id >= 0 && id < positions.size() ? positions[id] : -1; }
Match CatalogModel::verdict(int id) const { return accepts(entries[id], active) ? Match::Match : Match::No; }

QVariant CatalogModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() >= visible.size()) return {};
    const auto id = visible[index.row()];
    return role == Qt::UserRole ? QVariant(id)
         : role == Qt::ToolTipRole ? QVariant(Qt::convertFromPlainText(displayIdentity(entries[id].pathForSearch)))
         : role == Qt::DisplayRole ? QVariant(displayIdentity(entries[id].title)) : QVariant{};
}

void CatalogModel::reset() {
    ++generation; dirty = false;
    beginResetModel();
    entries.clear(); visible.clear(); positions.clear(); paths.clear();
    hiddenEntries.clear(); hiddenPaths.clear(); active = wanted; matches = 0;
    endResetModel();
    emit resultChanged();
}

void CatalogModel::setMediaKind(MediaKind kind) {
    if (mediaKind == kind) return;
    mediaKind = kind;
    beginResetModel();
    entries.swap(hiddenEntries); paths.swap(hiddenPaths);
    visible.clear(); positions = QVector<int>(entries.size(), -1); matches = 0;
    endResetModel();
    settleOrder();
}

void CatalogModel::setProcessed(std::function<Processed(const CatalogRow &)> lookup) { processedLookup = std::move(lookup); refreshProcessed(); }

void CatalogModel::refreshProcessed() {
    if (!processedLookup) return;
    bool changed = false;
    for (auto &r : entries) if (!r.empty()) if (const auto s = processedLookup(r); r.processed != s) { r.processed = s; changed = true; }
    for (auto &r : hiddenEntries) if (!r.empty()) r.processed = processedLookup(r);
    if (!changed) return;
    if (active.hideProcessed) settleOrder();
    else if (!visible.isEmpty()) emit dataChanged(index(0, 0), index(visible.size() - 1, 0));
}

void CatalogModel::append(MediaKind kind, QVector<CatalogRow> batch) {
    if (mediaKind == kind) { append(std::move(batch), true); return; }
    for (auto &row : batch) {
        if (processedLookup && row.bytes()) row.processed = processedLookup(row);
        if (const auto i = hiddenPaths.constFind(row.key()); i == hiddenPaths.cend()) {
            hiddenPaths.insert(row.key(), hiddenEntries.size()); hiddenEntries << std::move(row);
        } else if (!hiddenEntries[*i].sameSource(row)) hiddenEntries[*i] = std::move(row);
    }
}

void CatalogModel::append(QVector<CatalogRow> batch, bool updateExisting) {
    QVector<int> added;
    bool revised = false;
    for (auto &row : batch) {
        if (processedLookup && row.bytes()) row.processed = processedLookup(row);
        if (auto it = paths.constFind(row.key()); it != paths.cend()) {
            if (updateExisting && !entries[*it].sameSource(row)) { entries[*it] = std::move(row); revised = true; }
            continue;
        }
        const int id = entries.size();
        paths.insert(row.key(), id);
        if (accepts(row, active)) { added << id; ++matches; }
        entries << std::move(row); positions << -1;
    }
    if (!added.isEmpty()) {
        beginInsertRows({}, visible.size(), visible.size() + added.size() - 1);
        for (int id : added) { positions[id] = visible.size(); visible << id; }
        endInsertRows();
    }
    if (revised) settleOrder(); else emit resultChanged();
}

void CatalogModel::remove(MediaKind kind, const QVector<QByteArray> &keys) {
    if (keys.isEmpty()) return;
    if (kind != mediaKind) {
        for (const auto &k : keys) if (auto i = hiddenPaths.find(k); i != hiddenPaths.end()) { hiddenEntries[*i] = {}; hiddenPaths.erase(i); }
        return;
    }
    QVector<int> ids; bool affectsView = false;
    for (const auto &k : keys) if (auto i = paths.find(k); i != paths.end()) { ids << *i; affectsView |= rowFor(*i) >= 0; paths.erase(i); }
    if (ids.isEmpty()) return;
    const bool reordering = computing || dirty;
    if (affectsView) { emit viewBefore(); beginResetModel(); }
    for (int id : ids) { if (accepts(entries[id], active)) --matches; entries[id] = {}; positions[id] = -1; }
    if (affectsView) {
        visible.removeIf([this](int id) { return positions[id] < 0; });
        for (int i = 0; i < visible.size(); ++i) positions[visible[i]] = i;
        endResetModel(); emit viewAfter();
    }
    if (reordering) settleOrder(); else emit resultChanged();
}

void CatalogModel::applyMedia(int id, BrowseMedia media) {
    if (id < 0 || id >= entries.size()) return;
    entries[id].media = std::make_shared<const BrowseMedia>(std::move(media));
    if (!wanted.codec.isEmpty() || wanted.minShortEdge || (sortCol >= Duration && sortCol < Columns)) settleOrder();
    else if (const int n = rowFor(id); n >= 0) emit dataChanged(index(n, 0), index(n, 0));
}

bool CatalogModel::emptyBecauseVideoMetadataUnread() const {
    if (mediaKind != MediaKind::Video || active.hidden || updating() || !visible.isEmpty()) return false;
    const bool codec = !active.codec.isEmpty() && active.codec != u"#unread"_s, dims = active.minShortEdge > 0;
    if (!codec && !dims) return false;
    auto scope = active; scope.codec.clear(); scope.minShortEdge = 0;
    bool found = false;
    for (const auto &row : entries) {
        if (!accepts(row, scope)) continue;
        found = true;
        if (row.media && (!codec || row.media->codec.state == FieldState::Known) && (!dims || row.media->dimensions.state == FieldState::Known))
            return false;
    }
    return found;
}

bool CatalogModel::emptyBecauseImageDimensionsUnread() const {
    if (mediaKind != MediaKind::Image || active.hidden || updating() || !visible.isEmpty() || active.minShortEdge <= 0)
        return false;
    auto scope = active; scope.minShortEdge = 0;
    bool found = false;
    for (const auto &row : entries) {
        if (!accepts(row, scope)) continue;
        found = true;
        if (row.media && row.media->dimensions.state == FieldState::Known) return false;
    }
    return found;
}

void CatalogModel::sort(int col, Qt::SortOrder dir) { sortCol = col; order = dir; settleOrder(); }
void CatalogModel::setFilter(CatalogFilter f) { if (wanted != f) { wanted = std::move(f); settleOrder(); } }
void CatalogModel::settleOrder() { ++generation; dirty = true; schedule(); }

CatalogModel::Sorted CatalogModel::computeOrder(const QVector<CatalogRow> &rows, const CatalogFilter &f, int col, Qt::SortOrder dir, quint64 gen) {
    Sorted res{{}, int(rows.size()), gen};
    res.ids.reserve(rows.size());
    for (int i = 0; i < rows.size(); ++i) if (accepts(rows[i], f)) res.ids << i;
    if (col >= 0) std::sort(res.ids.begin(), res.ids.end(), [&](int n, int k) {
        const auto &a = rows[n], &b = rows[k];
        const bool ha = hasValue(a, col), hb = hasValue(b, col);
        if (ha != hb) return ha;
        const int c = ha ? compareRows(a, b, col) : 0;
        return c == 0 ? a.key() < b.key() : (dir == Qt::AscendingOrder ? c < 0 : c > 0);
    });
    return res;
}

void CatalogModel::schedule() {
    if (computing || !dirty) return;
    dirty = false;
    if (entries.size() < kSyncFilterThreshold) {
        commitResult(computeOrder(entries, wanted, sortCol, order, generation));
        emit resultChanged();
        return;
    }
    computing = true; emit resultChanged();
    watcher.setFuture(QtConcurrent::run([rows = entries, f = wanted, col = sortCol, dir = order, gen = generation] {
        return computeOrder(rows, f, col, dir, gen);
    }));
}
}
