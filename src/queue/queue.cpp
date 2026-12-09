#include "queue/queue.h"
#include "contracts/media_types.h"
#include "image/photo.h"
#include "runtime/local_path.h"
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <algorithm>
#include <limits>

namespace phoneshrink::queue {
namespace {
using namespace Qt::StringLiterals;
bool isHexLen(const QString &s, qsizetype len) {
    if (s.size() != len) return false;
    for (QChar ch : s) {
        const ushort u = ch.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F'))) return false;
    }
    return true;
}
void walkFilesNoFollow(const QString &dirPath, const std::function<void(const QFileInfo &)> &visit) {
    if (runtime::isReparseLink(dirPath)) return;
    const QDir dir(runtime::fileApiPath(dirPath));
    if (!dir.exists()) return;
    for (const auto &entry : dir.entryInfoList(QDir::Dirs | QDir::Files | QDir::Hidden | QDir::NoSymLinks | QDir::NoDotAndDotDot)) {
        const QString child = runtime::canonicalLocalPath(entry.absoluteFilePath());
        if (runtime::isReparseLink(child)) continue;
        if (entry.isDir()) walkFilesNoFollow(child, visit);
        else visit(entry);
    }
}
QString normalizeFolder(QString s) {
    s = QDir::fromNativeSeparators(s).trimmed();
    while (s.startsWith(u'/')) s.remove(0, 1);
    while (s.endsWith(u'/')) s.chop(1);
    s = s.toLower();
    static const QStringList kVolPrefixes{
        u"内部共享存储"_s, u"内部存储设备"_s, u"内部存储"_s, u"手机存储"_s, u"存储卷"_s,
        u"internal shared storage"_s, u"internal storage"_s, u"phone"_s, u"shared storage"_s,
        u"sd card"_s, u"sd 卡"_s, u"sd卡"_s, u"sdcard"_s, u"external storage"_s, u"removable storage"_s
    };
    const auto slash = s.indexOf(u'/');
    const auto head = slash >= 0 ? s.left(slash) : s;
    static const QRegularExpression kUuidVol(QStringLiteral(
        R"(^(?:[0-9a-f]{4}-[0-9a-f]{4}|[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12})$)"));
    if (kVolPrefixes.contains(head) || kUuidVol.match(head).hasMatch())
        return slash >= 0 ? s.mid(slash + 1) : QString{};
    return s;
}
QString relativeFolder(const FileObservation &f) {
    if (!inRoot(f.path, f.root)) return {};
    const auto rel = QString::fromUtf8(f.path.mid(f.root.size() + 1));
    const auto slash = rel.lastIndexOf(u'/');
    return slash > 0 ? rel.left(slash) : QString{};
}
QString jobDedupKey(const Job &j) {
    const auto leaf = QString::fromUtf8(j.inputName()).section(u'/', -1).toLower();
    const auto folder = normalizeFolder(j.sourceFolder.isEmpty() && !j.mtp ? relativeFolder(j.source) : j.sourceFolder);
    return folder + u'|' + leaf + u'|' + QString::number(j.inputBytes());
}
QString trimSafeStem(QString stem, qsizetype room) {
    if (room < 1) return {};
    if (stem.size() > room) stem.truncate(room);
    if (!stem.isEmpty() && QChar(stem.back()).isHighSurrogate()) stem.chop(1);
    while (stem.endsWith(u' ') || stem.endsWith(u'.')) stem.chop(1);
    return stem.isEmpty() ? QStringLiteral("_") : stem;
}
QString makeLeafWithExt(const QString &sourceName, const QString &fallback, const QString &ext) {
    const auto dot = sourceName.lastIndexOf(u'.');
    const auto rawStem = dot > 0 ? sourceName.left(dot) : sourceName;
    const auto base = safeName(rawStem, fallback, false);
    const auto room = MaxSafeName - ext.size();
    if (room < 1) return {};
    const auto cand = trimSafeStem(base, room) + ext;
    return cand == safeName(cand, fallback, false) ? cand : QString{};
}
QString uniqueTarget(const QString &directory, const QString &leaf, QSet<QString> &claimed) {
    const auto dot = leaf.lastIndexOf(u'.');
    const auto stem = dot > 0 ? leaf.left(dot) : leaf, ext = dot > 0 ? leaf.mid(dot) : QString{};
    const auto dir = QDir(directory).absolutePath();
    const auto dirRoom = MaxTargetPath - dir.size() - (dir.endsWith(u'/') ? 0 : 1);
    const auto maxLeaf = qMin(MaxSafeName, dirRoom);
    for (int i = 0; i < 10000; ++i) {
        const auto suffix = i == 0 ? QString{} : QStringLiteral(" (%1)").arg(i);
        const auto room = maxLeaf - suffix.size() - ext.size();
        if (room < 1) return {};
        const auto name = (i == 0 && leaf.size() <= maxLeaf) ? leaf : (trimSafeStem(stem, room) + suffix + ext);
        const auto path = QDir(directory).filePath(name), key = targetKey(path);
        if (validTargetName(path) && !claimed.contains(key) && presence(path) == Presence::Missing) { claimed.insert(key); return path; }
    }
    return {};
}
QString resolveComputerTarget(const QString &baseDir, const QString &sourceFolder, const QString &leaf,
                              QSet<QString> &claimed, QStringList &dirsToCreate, QSet<QString> &checkedDirs) {
    QString targetDir = baseDir;
    if (!sourceFolder.isEmpty()) {
        QStringList cleanParts;
        for (const auto &raw : QDir::fromNativeSeparators(sourceFolder).split(u'/', Qt::SkipEmptyParts)) {
            if (raw == u"." || raw == u"..") continue;
            const auto seg = safeName(raw, u"文件夹"_s, false);
            if (!seg.isEmpty() && seg != u"." && seg != u"..") cleanParts << seg;
        }
        QString built = baseDir;
        for (const auto &seg : cleanParts) {
            const auto next = QDir(built).filePath(seg);
            QString err;
            if (next.size() > MaxTargetDirectory || !ensureExportDirectory(baseDir, next, false, err)) break;
            built = next;
        }
        if (built != baseDir) {
            targetDir = built;
            const auto key = targetKey(targetDir);
            if (!checkedDirs.contains(key)) {
                checkedDirs.insert(key);
                dirsToCreate << targetDir;
            }
        }
    }
    return uniqueTarget(targetDir, leaf, claimed);
}
QString uniquePhoneCopyName(const QString &sourceName, const QString &ext, QSet<QString> &claimed, bool sameStemFirst = false) {
    const auto dot = sourceName.lastIndexOf(u'.');
    const auto base = safeName(dot > 0 ? sourceName.left(dot) : sourceName, u"media"_s, false);
    auto tryName = [&](const QString &suffix) -> QString {
        const auto room = MaxSafeName - suffix.size() - ext.size();
        if (room < 1) return {};
        const auto cand = trimSafeStem(base, room) + suffix + ext;
        if (cand == safeName(cand, u"file"_s, false) && cand.compare(sourceName, Qt::CaseInsensitive) != 0 &&
            !claimed.contains(cand.toLower())) {
            claimed.insert(cand.toLower());
            return cand;
        }
        return {};
    };
    if (sameStemFirst) if (auto d = tryName({}); !d.isEmpty()) return d;
    for (int i = 0; i < 1000; ++i)
        if (auto c = tryName(i == 0 ? u"_PhoneShrink"_s : QStringLiteral("_PhoneShrink_%1").arg(i + 1)); !c.isEmpty()) return c;
    return {};
}
QJsonObject videoReportJson(const media::Report &r) {
    auto o = r.toJson();
    o[u"mediaValid"_s] = r.mediaValid(); o[u"sizePass"_s] = r.sizePass;
    o[u"savingPassed"_s] = r.sizePass; o[u"needsReview"_s] = r.needsReview();
    return o;
}
QJsonObject videoPlanJson(const media::Plan &p) {
    QJsonObject o{{u"encoder"_s, p.encoder}, {u"codec"_s, p.codec},
                  {u"width"_s, p.dimensions.width()}, {u"height"_s, p.dimensions.height()}, {u"deinterlace"_s, p.deinterlace}};
    if (!p.notes.isEmpty()) o[u"notes"_s] = QJsonArray::fromStringList(p.notes);
    if (!p.changes.isEmpty()) o[u"changes"_s] = QJsonArray::fromStringList(p.changes);
    if (!p.reviewChanges.isEmpty()) o[u"confirmedTrackDetails"_s] = QJsonArray::fromStringList(p.reviewChanges);
    return o;
}
void removeEmptyParents(const QString &attemptDir, const QString &jobsRoot) {
    if (QDir(attemptDir).exists()) QDir().rmdir(runtime::fileApiPath(attemptDir));
    const auto jobDir = QFileInfo(attemptDir).absolutePath();
    if (QDir::cleanPath(jobDir).compare(QDir::cleanPath(jobsRoot), Qt::CaseInsensitive) != 0)
        QDir().rmdir(runtime::fileApiPath(jobDir));
}
} // namespace

QString SourceItem::dedupKey() const {
    const auto folder = normalizeFolder(sourceFolder.isEmpty() && adbFile ? relativeFolder(*adbFile) : sourceFolder);
    return folder + u'|' + name().toLower() + u'|' + QString::number(bytes());
}
QList<SourceItem> toSourceItems(const BrowseSelection &scope, MediaKind kind) {
    QList<SourceItem> out; out.reserve(scope.files.size());
    for (const auto &f : scope.files) out.push_back({kind, scope.sourceFolders.value(f.path), scope.device, f, std::nullopt});
    return out;
}
QList<SourceItem> toSourceItems(const MtpSelection &scope, MediaKind kind) {
    QList<SourceItem> out; out.reserve(scope.files.size());
    for (const auto &f : scope.files) out.push_back({kind, scope.sourceFolders.value(f.object.wpdPuid), std::nullopt, std::nullopt, MtpOrigin{scope.device, f}});
    return out;
}
QString reviewDeviceLabel(const Job &j) {
    if (j.mtp) return j.mtp->device.key.model.isEmpty() ? u"文件传输设备"_s : j.mtp->device.key.model;
    return j.device.model.isEmpty() ? QString::fromUtf8(j.device.serial) : j.device.model;
}

Queue::Queue(QString root, media::Tools t, Source &s, std::shared_ptr<const ImageProcessor> img, MtpSource *mtp, MtpWriter *writer)
    : store(std::move(root)), tools(std::move(t)), source(s),
      images(img ? std::move(img) : std::make_shared<LocalImageProcessor>()), mtpSource(mtp), mtpWriter(writer) {
    workers.setMaxThreadCount(2);
    if (!store.open()) return;
    items = store.load();
    if (!store.open()) { items.clear(); return; }
    QList<Job> recovered;
    for (auto &j : items) {
        if (j.state == State::Running) {
            j.state = State::Paused;
            if (j.detail.isEmpty()) j.detail = u"上次运行已中断，点击“继续任务”可恢复"_s;
            recovered << j;
        }
    }
    if (!recovered.isEmpty()) store.write(recovered);
    rebuildIndices();
    sweepOrphanAttempts();
}
Queue::~Queue() {
    closing = true;
    if (discoverCancel) *discoverCancel = true;
    requestStop(Stop::Pause);
    source.stop();
    if (mtpSource) mtpSource->stop();
    if (mtpWriter) mtpWriter->stop();
    workers.waitForDone();
}

void Queue::rebuildIndices() {
    positions.clear(); successfulAdb.clear(); successfulMtp.clear();
    for (int i = 0; i < items.size(); ++i) { positions.insert(items[i].id, i); indexSuccess(i); }
}
void Queue::indexSuccess(int i) {
    const auto &j = items[i];
    if (j.state != State::Completed || j.restore()) return;
    if (j.mtp) {
        successfulMtp.insert(j.mtp->file.object.wpdPuid, i);
        if (j.mtpResult && !j.mtpResult->object.wpdPuid.isEmpty() && j.mtpResult->object.wpdPuid != j.mtp->file.object.wpdPuid)
            successfulMtp.insert(j.mtpResult->object.wpdPuid, i);
    } else {
        successfulAdb.insert(j.source.path, i);
        if (j.adbResult && !j.adbResult->path.isEmpty() && j.adbResult->path != j.source.path)
            successfulAdb.insert(j.adbResult->path, i);
    }
}
int Queue::index(const QString &id) const { return positions.value(id, -1); }
bool Queue::write(Job job) { return write(QList<Job>{std::move(job)}); }
bool Queue::write(const QList<Job> &batch) {
    if (batch.isEmpty()) return true;
    if (!store.write(batch)) return false;
    bool successChanged = false;
    for (const auto &j : batch) {
        if (const int i = index(j.id); i >= 0) {
            const bool wasDone = items[i].state == State::Completed;
            items[i] = j;
            if (j.state == State::Completed && !wasDone) { indexSuccess(i); successChanged = true; }
        } else {
            positions.insert(j.id, items.size());
            items.push_back(j);
            if (j.state == State::Completed) { indexSuccess(items.size() - 1); successChanged = true; }
        }
    }
    emit changed();
    if (successChanged) emit processedChanged();
    return true;
}

Processed Queue::processed(const DeviceRef &d, const FileObservation &f) const {
    Processed out = Processed::No;
    for (auto it = successfulAdb.constFind(f.path); it != successfulAdb.cend() && it.key() == f.path; ++it) {
        const auto &j = items[it.value()];
        if (j.device.serial != d.serial) continue;
        if (j.mode == OutputMode::PhoneReplace && (j.source == f || (j.adbResult && *j.adbResult == f)))
            return Processed::Replaced;
        if (j.source == f || (j.adbResult && *j.adbResult == f)) out = Processed::Saved;
    }
    return out;
}
Processed Queue::processed(const MtpDeviceRef &d, const MtpSnapshot &f) const {
    Processed out = Processed::No;
    for (auto it = successfulMtp.constFind(f.object.wpdPuid); it != successfulMtp.cend() && it.key() == f.object.wpdPuid; ++it) {
        const auto &j = items[it.value()];
        if (!j.mtp || !sameMtpDeviceKey(j.mtp->device.key, d.key)) continue;
        if (j.mode == OutputMode::PhoneReplace && (j.mtp->file.sameLocation(f) || (j.mtpResult && j.mtpResult->sameLocation(f))))
            return Processed::Replaced;
        if (j.mtp->file.sameLocation(f) || (j.mtpResult && j.mtpResult->sameLocation(f))) out = Processed::Saved;
    }
    return out;
}

void Queue::discover(bool refresh) {
    if (discovering || (!refresh && capsKnown)) return;
    discovering = true;
    discoverCancel = std::make_shared<media::Cancel>(false);
    const auto cancel = discoverCancel;
    emit changed();
    work([t = tools, cancel] { return media::Engine(t).detect(*cancel); }, [this, cancel](media::Capabilities found) {
        if (!*cancel) { caps = std::move(found); capsKnown = true; }
        discovering = false;
        emit changed();
    });
}
void Queue::rememberWorkDirectory(const QString &dir) {
    const QString clean = runtime::canonicalLocalPath(dir);
    const QString ws = runtime::canonicalLocalPath(workspace());
    if (clean.isEmpty() || !validWorkPath(clean) || clean.compare(ws, Qt::CaseInsensitive) == 0) return;
    for (const auto &existing : knownWorkDirs)
        if (existing.compare(clean, Qt::CaseInsensitive) == 0) return;
    knownWorkDirs << clean;
}
void Queue::setKnownWorkDirectories(const QStringList &dirs) {
    knownWorkDirs.clear();
    for (const auto &d : dirs) rememberWorkDirectory(d);
    if (!newWork.isEmpty()) rememberWorkDirectory(newWork);
}
QStringList Queue::allCacheRoots() const {
    QStringList out;
    QSet<QString> seen;
    auto add = [&](const QString &raw) {
        const QString clean = runtime::canonicalLocalPath(raw);
        if (clean.isEmpty()) return;
        const QString key = clean.toLower();
        if (seen.contains(key)) return;
        seen.insert(key);
        out << clean;
    };
    add(workspace());
    add(newWorkDirectory());
    for (const auto &d : knownWorkDirs) add(d);
    for (const auto &j : items) add(workPath(workspace(), j));
    return out;
}
bool Queue::pruneEmptyHistoryDirectories(const std::function<bool(const QString &)> &hasExternalCache) {
    const QString wsKey = runtime::canonicalLocalPath(workspace()).toLower();
    const QString curKey = runtime::canonicalLocalPath(newWorkDirectory()).toLower();
    QSet<QString> referencedWorkKeys;
    for (const auto &j : items)
        referencedWorkKeys.insert(runtime::canonicalLocalPath(workPath(workspace(), j)).toLower());
    QStringList kept;
    kept.reserve(knownWorkDirs.size());
    bool removedAny = false;
    for (const auto &d : std::as_const(knownWorkDirs)) {
        const QString key = d.toLower();
        if (key == wsKey) { removedAny = true; continue; }
        if (key == curKey || referencedWorkKeys.contains(key)) { kept << d; continue; }
        // Keep offline drives so reconnecting later still detects their cache; prune online dirs deleted by user.
        if (!runtime::driveOnline(d)) { kept << d; continue; }
        if (!localDirectory(d)) { removedAny = true; continue; }
        const QString jobsDir = QDir::cleanPath(QDir(d).filePath(u"jobs"_s));
        bool hasFiles = false;
        if (localDirectory(jobsDir) && !runtime::isReparseLink(jobsDir)) {
            const QDir rootDir(runtime::fileApiPath(jobsDir));
            for (const auto &jobEntry : rootDir.entryList(QDir::Dirs | QDir::NoSymLinks | QDir::NoDotAndDotDot)) {
                if (!isHexLen(jobEntry, 32)) continue;
                const QString jobDir = QDir(jobsDir).filePath(jobEntry);
                if (runtime::isReparseLink(jobDir)) continue;
                walkFilesNoFollow(jobDir, [&](const QFileInfo &) { hasFiles = true; });
                if (hasFiles) break;
            }
        }
        const QString thumbsDir = QDir::cleanPath(QDir(d).filePath(u"thumbs-v1"_s));
        bool hasThumbs = false;
        if (!hasFiles && localDirectory(thumbsDir) && !runtime::isReparseLink(thumbsDir)) {
            for (const auto &f : QDir(runtime::fileApiPath(thumbsDir)).entryInfoList({u"*.png"_s}, QDir::Files | QDir::NoSymLinks)) {
                if (isHexLen(f.baseName(), 64)) { hasThumbs = true; break; }
            }
        }
        const bool hasExt = !hasFiles && !hasThumbs && hasExternalCache && hasExternalCache(d);
        if (hasFiles || hasThumbs || hasExt) {
            kept << d;
            continue;
        }
        if (localDirectory(jobsDir)) QDir().rmdir(runtime::fileApiPath(jobsDir));
        if (localDirectory(thumbsDir)) QDir().rmdir(runtime::fileApiPath(thumbsDir));
        removedAny = true;
    }
    if (!removedAny) return false;
    knownWorkDirs = std::move(kept);
    emit changed();
    return true;
}
bool Queue::setNewWorkDirectory(const QString &p) {
    const QString ws = runtime::canonicalLocalPath(workspace());
    const QString prev = newWork;
    QString next;
    if (!p.isEmpty()) {
        const QString clean = runtime::canonicalLocalPath(p);
        if (clean.compare(ws, Qt::CaseInsensitive) != 0) {
            if (!validWorkPath(clean)) return false;
            next = clean;
        }
    }
    if (!next.isEmpty() && localDirectory(next)) runtime::ensureCacheMarker(next);
    if (!prev.isEmpty()) rememberWorkDirectory(prev);
    newWork = next;
    if (!newWork.isEmpty()) rememberWorkDirectory(newWork);
    if (store.open()) {
        auto isUnmaterialized = [&](const Job &j) {
            if (j.restore() || j.inFlight() || j.final()) return false;
            if (j.state != State::Queued && j.state != State::Paused && j.state != State::Failed) return false;
            if (j.writePhase != 0 || j.asset.valid() || j.backup.valid()) return false;
            if (j.attempt.isEmpty()) return true;
            const QString attDir = attemptPath(workspace(), j);
            const QDir d(runtime::fileApiPath(attDir));
            return !d.exists() || d.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).isEmpty();
        };
        QList<Job> updated;
        for (auto j : items) {
            if (isUnmaterialized(j) && j.workDirectory.compare(newWork, Qt::CaseInsensitive) != 0) {
                if (!j.attempt.isEmpty()) {
                    cleanup(j, true);
                    j.attempt.clear();
                    j.original = {};
                }
                j.workDirectory = newWork;
                updated << std::move(j);
            }
        }
        if (!updated.isEmpty() && write(updated)) return true;
    }
    emit changed();
    return true;
}
bool Queue::restoringBackup() const { const int i = index(current.id); return i >= 0 && items[i].restore(); }
bool Queue::usesTransport() const { return !current.id.isEmpty() && current.usingUsb(); }
bool Queue::activeMode(const Job &j) const { return j.restore() || j.connectionMode() == selectedMode; }
bool Queue::currentSource(const Job &j) const { return j.mtp ? (mtpSource && mtpSource->current(j.mtp->device)) : source.current(j.device); }
void Queue::stopSource(const Job &j) {
    if (j.mtp) {
        if (mtpSource) mtpSource->stop();
        if (mtpWriter) mtpWriter->stop();
    } else {
        source.stop();
    }
}
bool Queue::mtpWriteAccepted(const MtpOrigin &entry, MediaKind kind) const { return mtpWriter && mtpWriter->accepts(entry.device, entry.file, kind); }
bool Queue::canSelectConnectionMode(ConnectionMode mode) const { return mode == selectedMode || !busy(); }
bool Queue::selectConnectionMode(ConnectionMode mode) {
    if (!canSelectConnectionMode(mode)) return false;
    if (selectedMode != mode) halted = true;
    selectedMode = mode; emit changed(); return true;
}
void Queue::selectDraftDevice(const DeviceRef &adb, const MtpDeviceRef &mtp) {
    selectedDraftAdb = adb.serial.isEmpty() ? std::nullopt : std::optional{adb};
    selectedDraftMtp = mtp; emit changed();
}
bool Queue::draftCandidate(const Job &j) const {
    if (!j.draft || j.state != State::Queued || !activeMode(j)) return false;
    return j.mtp ? (!selectedDraftMtp.key.valid() || sameMtpDeviceKey(j.mtp->device.key, selectedDraftMtp.key))
                 : (!selectedDraftAdb || j.device.serial == selectedDraftAdb->serial);
}
bool Queue::bindDraft(Job &j) const {
    if (j.mtp) {
        if (!mtpSource) return false;
        if (mtpSource->current(j.mtp->device)) return true;
        if (auto live = mtpSource->reconnect(j.mtp->device.key)) { j.mtp->device = *live; return true; }
        return false;
    }
    return j.isPhone() ? source.bindForReplace(j.device) : source.bindForRead(j.device);
}
bool Queue::matchingPhone(Job &j) const {
    if (j.restore()) return true;
    if (j.mtp) return bindDraft(j);
    return (j.isPhone() && source.supportsReplace()) ? source.bindForReplace(j.device) : source.bindForRead(j.device);
}
bool Queue::matchingPhonesReady(bool drafts) const {
    bool any = false;
    for (auto j : items) {
        if (drafts ? !draftCandidate(j) : !j.batchWork()) continue;
        any = true;
        if (!j.restore() && !matchingPhone(j)) return false;
    }
    return any;
}
qsizetype Queue::draftCount(bool allModes) const {
    qsizetype n = 0;
    for (const auto &j : items) if (j.draft && j.state == State::Queued && (allModes || draftCandidate(j))) ++n;
    return n;
}
qsizetype Queue::draftsWaitingForDevice() const {
    qsizetype n = 0;
    for (const auto &j : items) if (j.draft && j.state == State::Queued && activeMode(j) && !draftCandidate(j)) ++n;
    return n;
}
bool Queue::hasBatchWork() const {
    for (const auto &j : items) if (j.batchWork() && (!j.needsPhone() || activeMode(j))) return true;
    return false;
}
Queue::BatchCounts Queue::batchCounts(bool continuing) const {
    BatchCounts c;
    for (const auto &j : items) {
        if (continuing ? !(j.batchWork() && activeMode(j)) : !draftCandidate(j)) continue;
        if (j.mode == OutputMode::Computer) ++c.exports;
        else if (j.mode == OutputMode::PhoneCopy) ++c.copies;
        else { ++c.writes; if (!j.keep) ++c.withoutBackup; }
    }
    return c;
}
bool Queue::canReplace(const BrowseSelection &scope, OutputMode mode) const {
    if (mode == OutputMode::Computer) return true;
    if (!canReplaceDevice(scope.device, mode) || scope.files.isEmpty()) return false;
    return std::all_of(scope.files.cbegin(), scope.files.cend(), publicStorageSource);
}
bool Queue::canReplace(const MtpSelection &scope, OutputMode mode) const {
    if (mode == OutputMode::Computer) return true;
    if (!mtpWriter || scope.files.isEmpty()) return false;
    for (const auto &f : scope.files) {
        const MtpOrigin o{scope.device, f};
        const auto extView = nameExtension(f.originalName);
        if (mode == OutputMode::PhoneCopy) {
            if (!mtpWriter->copyIssue(o, isImageExtension(extView) ? u"."_s + extView.toString() : u".mp4"_s).isEmpty()) return false;
        } else if (!mtpWriteAccepted(o, isImageExtension(extView) ? MediaKind::Image : MediaKind::Video)) return false;
    }
    return true;
}

QString Queue::destinationIssue(const Job &j, OutputMode mode) const {
    if (mode == OutputMode::Computer) return {};
    if (j.mtp) {
        if (!mtpWriter) return u"当前连接不支持写回手机"_s;
        if (mode == OutputMode::PhoneCopy) return mtpWriter->copyIssue(*j.mtp, phoneExtension(j));
        if (needsNewPhoneName(j)) return u"文件传输模式不支持跨格式原位替换，请改选“保存副本到手机原目录”或“保存到电脑”"_s;
        return mtpWriteAccepted(*j.mtp, j.kind) ? QString{} : u"当前文件传输设备或格式不支持原位替换"_s;
    }
    if (!source.supportsReplace()) return u"当前 USB 调试连接为只读模式，无法写回手机"_s;
    if (!phoneDevice(j.device) || !publicStorageSource(j.source)) return u"当前手机或目录不在受支持的公共存储目录内"_s;
    if (mode == OutputMode::PhoneReplace && j.isImage() && imageSourceFormat(j) == image::Format::Raw)
        return u"RAW 原图仅支持保存副本到手机或电脑，不支持原位替换"_s;
    if (mode == OutputMode::PhoneCopy || needsNewPhoneName(j))
        return source.placementIssue(j.device, j.source, phoneExtension(j), mode == OutputMode::PhoneReplace);
    if (j.isImage() && !source.imageWriteAccepted(j.device, j.source, imageOutputFormat(j)))
        return u"当前设备或图片格式不支持写回手机"_s;
    return {};
}
VideoReview Queue::reviewVideo(const media::Info &info, const media::Settings &settings, OutputMode) const {
    const auto plan = media::Engine(tools).makePlan(info, settings, caps);
    return plan.valid() ? VideoReview{videoPlanJson(plan), {}} : VideoReview{{}, plan.error.isEmpty() ? u"无法生成有效的视频压缩方案"_s : plan.error};
}

ImageAdmission Queue::assessImages(const BrowseSelection &scope, bool computer, bool checked) const {
    ImageAdmission out;
    out.eligible.device = scope.device;
    out.eligible.kind = scope.kind;
    out.eligible.generation = scope.generation;
    out.eligible.sourceFolders = scope.sourceFolders;
    out.eligible.writeAnchors = scope.writeAnchors;
    if (scope.files.isEmpty()) { out.message = u"未选择图片"_s; return out; }
    for (const auto &f : scope.files) {
        const auto ext = pathExtension(f.path);
        if (!f.bytes || f.bytes > imageInputMax) out.excluded.push_back({f, u"图片大小超出 256 MiB 上限或为空"_s});
        else if (ext.compare("gif", Qt::CaseInsensitive) == 0) out.excluded.push_back({f, u"GIF 只可浏览，暂不支持压缩"_s});
        else if (!checked && imageFormat(f.path) == image::Format::Unknown && !isImageExtension(ext)) out.excluded.push_back({f, u"不支持的图片格式"_s});
        else if (!computer && !publicStorageSource(f)) out.excluded.push_back({f, u"不在手机公共存储目录，仅可保存到电脑"_s});
        else if (!computer && !source.imageWriteAccepted(scope.device, f, imageFormat(f.path))) out.excluded.push_back({f, u"暂不支持免 Root 同格式替换（当前设备或格式未开放）"_s});
        else out.eligible.files.push_back(f);
    }
    return out;
}
MtpImageAdmission Queue::assessImages(const MtpSelection &scope, bool computer, bool checked) const {
    MtpImageAdmission out;
    out.eligible.device = scope.device;
    out.eligible.kind = scope.kind;
    out.eligible.generation = scope.generation;
    out.eligible.sourceFolders = scope.sourceFolders;
    if (scope.files.isEmpty()) { out.message = u"未选择图片"_s; return out; }
    for (const auto &f : scope.files) {
        const auto ext = nameExtension(f.originalName);
        if (!f.bytes || f.bytes > imageInputMax) out.excluded.push_back({f, u"图片大小超出 256 MiB 上限或为空"_s});
        else if (ext.compare(u"gif"_s, Qt::CaseInsensitive) == 0) out.excluded.push_back({f, u"GIF 只可浏览，暂不支持压缩"_s});
        else if (!checked && imageFormat(f.originalName.toUtf8()) == image::Format::Unknown && !isImageExtension(ext)) out.excluded.push_back({f, u"不支持的图片格式"_s});
        else if (!computer && mtpWriter && !mtpWriteAccepted({scope.device, f}, MediaKind::Image) &&
                 !mtpWriter->copyIssue({scope.device, f}, u"."_s + ext.toString()).isEmpty())
            out.excluded.push_back({f, u"文件传输模式暂不支持写回该格式，请改选保存到电脑"_s});
        else out.eligible.files.push_back(f);
    }
    return out;
}

QString Queue::findActiveDuplicate(const SourceItem &item) const {
    const auto key = item.dedupKey();
    for (const auto &j : items) {
        if (j.final() || j.restore() || j.kind != item.kind) continue;
        if (item.adbFile && !j.mtp) {
            if (item.adbDevice && !item.adbDevice->serial.isEmpty() && !j.device.serial.isEmpty() &&
                j.device.serial != item.adbDevice->serial) continue;
            if (j.source.path == item.adbFile->path) return j.id;
        }
        if (item.mtpOrigin && j.mtp) {
            if (!sameMtpDeviceKey(j.mtp->device.key, item.mtpOrigin->device.key)) continue;
            if (j.mtp->file.object.wpdPuid == item.mtpOrigin->file.object.wpdPuid) return j.id;
        }
        if (item.isMtp() != j.mtp.has_value() && jobDedupKey(j) == key) return j.id;
    }
    return {};
}
QString Queue::freezeDestination(Job &j, OutputMode mode, const QByteArray &anchor, QSet<QString> *batchClaimed) const {
    j.mode = mode;
    if (mode == OutputMode::Computer) { j.phoneTarget.reset(); return {}; }
    if (!j.mtp) j.target = QString::fromUtf8(j.source.path); else j.target.clear();
    if (mode == OutputMode::PhoneCopy || needsNewPhoneName(j)) {
        QSet<QString> claimed;
        for (const auto &row : items) if (!row.final() && row.id != j.id && row.phoneTarget) claimed.insert(row.phoneTarget->name.toLower());
        if (batchClaimed) claimed.unite(*batchClaimed);
        const auto name = uniquePhoneCopyName(QString::fromUtf8(j.inputName()).section(u'/', -1), phoneExtension(j), claimed, mode == OutputMode::PhoneReplace);
        if (name.isEmpty()) return u"无法生成不重名的手机目标文件名"_s;
        if (batchClaimed) batchClaimed->insert(name.toLower());
        j.phoneTarget = PhoneTarget{name, j.mtp ? QByteArray{} : anchor, {}, mode == OutputMode::PhoneReplace};
    } else j.phoneTarget.reset();
    return destinationIssue(j, mode);
}

ActionResult Queue::enqueueVideos(const QList<SourceItem> &sources, const media::Settings &settings,
                                  const QString &directory, OutputMode mode, bool keep,
                                  const std::optional<ExportChoices> &accepted, const QList<ExportIssue> &sourceIssues,
                                  const VideoReviews *reviews, bool dryRun) {
    if (!store.open()) return {ActionCode::Blocked, store.error};
    if (sources.isEmpty() && sourceIssues.isEmpty()) return {ActionCode::Rejected, u"未选择视频文件"_s};
    if (mode == OutputMode::Computer && !writableLocalDirectory(directory)) return {ActionCode::Rejected, u"导出目录不可写，请重新选择文件夹"_s};
    QSet<QString> claimedTargets, claimedPhoneNames, checkedDirs;
    for (const auto &j : items) if (!j.final() && !j.target.isEmpty()) claimedTargets.insert(targetKey(j.target));

    QList<Job> added; QStringList dirsToCreate; QString firstDupId;
    qsizetype skippedDup = 0; QList<ExportIssue> issues = sourceIssues; QList<QPair<QString, QStringList>> videoChanges;
    const auto now = QDateTime::currentMSecsSinceEpoch();
    for (const auto &src : sources) {
        if (const auto dupId = findActiveDuplicate(src); !dupId.isEmpty()) {
            ++skippedDup; if (firstDupId.isEmpty()) firstDupId = dupId;
            if (sources.size() > 1) issues.push_back({src.name(), u"已在队列中，未重复加入"_s});
            continue;
        }
        Job j; j.id = freshId(); j.kind = MediaKind::Video; j.state = State::Queued; j.draft = true;
        j.created = now + added.size(); j.workDirectory = newWork; j.sourceFolder = src.sourceFolder;
        j.settings = settings; j.keep = (mode == OutputMode::PhoneReplace) && keep;
        if (src.mtpOrigin) j.mtp = src.mtpOrigin;
        else if (src.adbDevice && src.adbFile) { j.device = *src.adbDevice; j.source = *src.adbFile; }
        else continue;
        QStringList reviewLines;
        if (reviews) {
            if (const auto it = reviews->constFind(src.idKey()); it != reviews->cend()) {
                if (!it->reason.isEmpty()) { issues.push_back({src.name(), it->reason}); continue; }
                j.plan = it->plan;
                for (const auto &v : it->plan[u"confirmedTrackDetails"_s].toArray()) if (const auto s = v.toString(); !s.isEmpty()) reviewLines << s;
                if (reviewLines.isEmpty()) for (const auto &v : it->plan[u"changes"_s].toArray()) if (const auto s = v.toString(); !s.isEmpty()) reviewLines << s;
            }
        }
        if (mode == OutputMode::Computer) {
            j.mode = OutputMode::Computer;
            j.target = resolveComputerTarget(directory, src.sourceFolder, safeName(src.name(), u"video"_s, true), claimedTargets, dirsToCreate, checkedDirs);
            if (j.target.isEmpty()) { issues.push_back({src.name(), u"导出路径过长或文件名不可用"_s, true}); continue; }
        } else {
            if (const auto err = freezeDestination(j, mode, {}, &claimedPhoneNames); !err.isEmpty()) { issues.push_back({src.name(), err}); continue; }
            if (mode == OutputMode::PhoneReplace && j.phoneTarget && j.phoneTarget->retireSource && reviews)
                reviewLines << QStringLiteral("跨格式替换：新文件「%1」（校验并核对后移除原件「%2」）").arg(j.phoneTarget->name, src.name());
        }
        if (!reviewLines.isEmpty()) videoChanges.push_back({src.name(), std::move(reviewLines)});
        added.push_back(std::move(j));
    }
    if (dryRun || !issues.isEmpty() || !videoChanges.isEmpty()) {
        ExportChoices choices{added.size(), issues, {}, videoChanges};
        if (dryRun || !accepted || *accepted != choices) return {ActionCode::NeedsConflictChoice, u"请确认待加入的视频项"_s, {}, std::move(choices)};
    }
    if (added.isEmpty()) {
        if (skippedDup > 0) return {ActionCode::Rejected, u"所选视频已在队列中，未重复加入"_s, firstDupId};
        return {ActionCode::Rejected, issues.isEmpty() ? u"没有可加入队列的视频"_s : issues.first().reason};
    }
    for (const auto &d : dirsToCreate) { QString err; if (!ensureExportDirectory(directory, d, true, err)) return {ActionCode::Blocked, err}; }
    if (!write(added)) return {ActionCode::Blocked, store.error};
    QString msg = QStringLiteral("已加入 %1 个视频任务").arg(added.size());
    if (!issues.isEmpty()) msg += QStringLiteral("（%1 项未加入）").arg(issues.size());
    if (skippedDup > 0) msg += QStringLiteral("（跳过 %1 个重复项）").arg(skippedDup);
    return {ActionCode::Queued, msg, added.first().id};
}

ActionResult Queue::enqueueImages(const QList<SourceItem> &sources, image::Preset jpegPreset,
                                  const QString &exportDir, OutputMode mode, bool keep,
                                  const std::optional<ExportChoices> &accepted, const FrozenPhotos *checked,
                                  const QList<ExportIssue> &sourceIssues, bool dryRun) {
    if (!store.open()) return {ActionCode::Blocked, store.error};
    if (sources.isEmpty() && sourceIssues.isEmpty()) return {ActionCode::Rejected, u"未选择图片文件"_s};
    if (mode == OutputMode::Computer && !writableLocalDirectory(exportDir)) return {ActionCode::Rejected, u"导出目录不可写，请重新选择文件夹"_s};
    QSet<QString> claimedTargets, claimedPhoneNames, checkedDirs;
    for (const auto &j : items) if (!j.final() && !j.target.isEmpty()) claimedTargets.insert(targetKey(j.target));

    QList<Job> added; QStringList dirsToCreate; QString firstDupId;
    qsizetype skippedDup = 0; QList<ExportIssue> issues = sourceIssues;
    bool queueIssues = false;
    const auto now = QDateTime::currentMSecsSinceEpoch();
    for (const auto &src : sources) {
        if (const auto dupId = findActiveDuplicate(src); !dupId.isEmpty()) {
            ++skippedDup; if (firstDupId.isEmpty()) firstDupId = dupId;
            if (sources.size() > 1) { issues.push_back({src.name(), u"已在队列中，未重复加入"_s}); queueIssues = true; }
            continue;
        }
        Job j; j.id = freshId(); j.kind = MediaKind::Image; j.state = State::Queued; j.draft = true;
        j.created = now + added.size(); j.workDirectory = newWork; j.sourceFolder = src.sourceFolder;
        j.keep = (mode == OutputMode::PhoneReplace) && keep;
        if (src.mtpOrigin) j.mtp = src.mtpOrigin;
        else if (src.adbDevice && src.adbFile) { j.device = *src.adbDevice; j.source = *src.adbFile; }
        else continue;
        if (checked && checked->contains(src.idKey())) {
            j.plan = checked->value(src.idKey());
        } else {
            if (nameExtension(src.name()).compare(u"gif"_s, Qt::CaseInsensitive) == 0) {
                issues.push_back({src.name(), u"GIF 只可浏览，暂不支持压缩"_s}); queueIssues = true; continue;
            }
            const auto fmt = imageFormat(src.name().toUtf8());
            const auto plan = image::makePlan(fmt, fmt == image::Format::Png ? image::Preset::Lossless : jpegPreset);
            if (!plan) { issues.push_back({src.name(), u"无法为此图片生成压缩方案"_s}); queueIssues = true; continue; }
            j.plan = plan->toJson();
        }
        if (mode == OutputMode::Computer) {
            j.mode = OutputMode::Computer;
            const auto leaf = makeLeafWithExt(src.name(), u"photo"_s, imageExtension(j));
            j.target = leaf.isEmpty() ? QString{} : resolveComputerTarget(exportDir, src.sourceFolder, leaf, claimedTargets, dirsToCreate, checkedDirs);
            if (j.target.isEmpty()) { issues.push_back({src.name(), u"导出路径过长或文件名不可用"_s, true}); queueIssues = true; continue; }
        } else if (const auto err = freezeDestination(j, mode, {}, &claimedPhoneNames); !err.isEmpty()) {
            issues.push_back({src.name(), err}); queueIssues = true; continue;
        }
        added.push_back(std::move(j));
    }
    if (dryRun || (mode == OutputMode::Computer ? !issues.isEmpty() : queueIssues)) {
        ExportChoices choices{added.size(), issues};
        if (dryRun || !accepted || *accepted != choices) return {ActionCode::NeedsConflictChoice, u"请确认待加入的图片项"_s, {}, std::move(choices)};
    }
    if (added.isEmpty()) {
        if (skippedDup > 0) return {ActionCode::Rejected, u"所选图片已在队列中，未重复加入"_s, firstDupId};
        return {ActionCode::Rejected, issues.isEmpty() ? u"没有可加入队列的图片"_s : issues.first().reason};
    }
    for (const auto &d : dirsToCreate) { QString err; if (!ensureExportDirectory(exportDir, d, true, err)) return {ActionCode::Blocked, err}; }
    if (!write(added)) return {ActionCode::Blocked, store.error};
    QString msg = QStringLiteral("已加入 %1 个图片任务").arg(added.size());
    if (!issues.isEmpty()) msg += QStringLiteral("（%1 项未加入）").arg(issues.size());
    if (skippedDup > 0) msg += QStringLiteral("（跳过 %1 个重复项）").arg(skippedDup);
    return {ActionCode::Queued, msg, added.first().id};
}

ActionResult Queue::startBatch(bool previewBeforeWrite) {
    if (!store.open()) return {ActionCode::Blocked, store.error};
    QList<Job> admitted;
    for (auto j : items) {
        if (!draftCandidate(j)) continue;
        if (!bindDraft(j)) return {ActionCode::Blocked, u"目标手机尚未连接，请连接设备后再开始"_s};
        j.draft = false; j.previewBeforeWrite = (j.mode == OutputMode::PhoneReplace) && previewBeforeWrite; j.detail.clear();
        admitted.push_back(std::move(j));
    }
    if (admitted.isEmpty()) return {ActionCode::Rejected, u"当前没有待开始的任务"_s};
    if (!write(admitted)) return {ActionCode::Blocked, store.error};
    halted = false; later();
    return {ActionCode::Started, QStringLiteral("已开始 %1 项任务").arg(admitted.size()), admitted.first().id};
}

ActionResult Queue::resume() {
    if (!store.open()) return {ActionCode::Blocked, store.error};
    QList<Job> resumed; bool runnable = false;
    for (auto j : items) {
        if (j.draft || (j.needsPhone() && !activeMode(j))) continue;
        if (j.state == State::Paused) {
            if (j.needsPhone() && !matchingPhone(j)) continue;
            j.state = State::Queued; j.detail.clear(); resumed.push_back(std::move(j)); runnable = true;
        } else if (j.state == State::Queued) { if (!j.needsPhone() || matchingPhone(j)) runnable = true; }
        else if (j.state == State::Running) runnable = true;
    }
    if (!resumed.isEmpty() && !write(resumed)) return {ActionCode::Blocked, store.error};
    if (!hasBatchWork()) return {ActionCode::Rejected, u"没有可继续的队列任务"_s};
    if (!runnable) return {ActionCode::Blocked, u"目标手机未连接或身份不匹配"_s};
    halted = false; later();
    return {ActionCode::Started, u"已继续执行队列"_s};
}

void Queue::pause() { halted = true; requestStop(Stop::Pause); emit changed(); }

ActionResult Queue::approve(const QString &id) {
    const int i = index(id);
    if (i < 0) return {ActionCode::Rejected, u"任务不存在"_s};
    auto j = items[i];
    if (j.state != State::NeedsReview || !j.isPhone() || !j.asset.valid()) return {ActionCode::Rejected, u"该任务当前无需批准写回"_s};
    if (const auto devIssue = reviewDeviceIssue(j); !devIssue.isEmpty()) return {ActionCode::Blocked, devIssue};
    matchingPhone(j);
    j.approvedReview = true; j.state = State::Queued; j.detail.clear();
    if (!write(j)) return {ActionCode::Blocked, store.error};
    halted = false; later();
    return {ActionCode::Started, u"已批准写回手机"_s, j.id};
}

QString Queue::targetIssue(const Job &j, const QString &target) const {
    if (target.isEmpty() || !validTargetName(target)) return u"保存路径或文件名无效"_s;
    if (!writableLocalDirectory(QFileInfo(target).absolutePath())) return u"保存目录不可写"_s;
    if (presence(target) != Presence::Missing) return u"目标文件已存在，请选择其他名称"_s;
    if (j.restore()) {
        if (j.isImage()) {
            if (const auto srcFmt = imageSourceFormat(j); srcFmt != image::Format::Unknown && imagePathFormat(target.toUtf8()) != srcFmt)
                return u"还原原件的扩展名须与原图格式一致"_s;
        } else {
            const auto leaf = QString::fromUtf8(j.inputName()).section(u'/', -1);
            const auto srcExt = leaf.contains(u'.') ? leaf.section(u'.', -1) : QString{};
            if (!srcExt.isEmpty() && QFileInfo(target).suffix().compare(srcExt, Qt::CaseInsensitive) != 0)
                return u"还原原件的扩展名须与原视频一致"_s;
        }
        return {};
    }
    if (j.isImage() && !imageTargetMatchesOutput(j, target)) return u"目标扩展名与输出图片格式不符"_s;
    if (!j.isImage() && !target.endsWith(u".mp4"_s, Qt::CaseInsensitive)) return u"视频保存目标须为 .mp4"_s;
    return {};
}

ActionResult Queue::saveInstead(const QString &id, const QString &target) {
    const int i = index(id);
    if (i < 0) return {ActionCode::Rejected, u"任务不存在"_s};
    auto j = items[i];
    if (!j.canSaveInstead()) return {ActionCode::Rejected, u"该任务当前无法改存到电脑"_s};
    if (const auto err = targetIssue(j, target); !err.isEmpty()) return {ActionCode::Rejected, err};
    j.mode = OutputMode::Computer; j.target = target; j.phoneTarget.reset();
    j.previewBeforeWrite = false; j.approvedReview = true; j.keep = false; j.backup = {}; j.state = State::Queued; j.detail.clear();
    if (!write(j)) return {ActionCode::Blocked, store.error};
    halted = false; later();
    return {ActionCode::Started, u"已转为保存到电脑"_s, j.id};
}

ActionResult Queue::retry(const QString &id, const QString &newTarget) {
    const int i = index(id);
    if (i < 0) return {ActionCode::Rejected, u"任务不存在"_s};
    auto j = items[i];
    if (j.inFlight() || j.draft ||
        (j.state != State::Failed && j.state != State::Paused && j.state != State::Cancelled) ||
        (j.state == State::Cancelled && j.writePhase == 1))
        return {ActionCode::Rejected, u"当前状态无法重试"_s};
    if (!newTarget.isEmpty() && j.mode == OutputMode::Computer) {
        if (const auto err = targetIssue(j, newTarget); !err.isEmpty()) return {ActionCode::Rejected, err};
        j.target = newTarget;
    }
    if (j.restore()) {
        if (presence(assetPath(workspace(), j)) != Presence::Present)
            return {ActionCode::Rejected, u"本地原件备份文件已缺失，无法还原"_s};
    } else if (j.writePhase == 0) {
        if (j.asset.valid() && presence(assetPath(workspace(), j)) != Presence::Present) j.asset = {};
        if (j.original.valid() && presence(inputPath(workspace(), j)) != Presence::Present) {
            j.original = {};
            j.backup = {};
            if (j.mode == OutputMode::PhoneReplace) j.asset = {};
        }
        if (!j.asset.valid() && !j.original.valid()) {
            cleanup(j, true);
            j.attempt.clear();
            j.original = {};
            j.backup = {};
            j.workDirectory = newWork;
        }
    }
    if (j.mtpCheckpoint) {
        if (j.mtpCheckpoint->kind == MtpCheckpointKind::Replacing) j.mtpRollback = false;
        else if (j.mtpCheckpoint->kind == MtpCheckpointKind::RestoringCandidate ||
                 j.mtpCheckpoint->kind == MtpCheckpointKind::RestoringPartial) j.mtpRollback = true;
    }
    if (j.needsPhone()) {
        if (!activeMode(j)) return {ActionCode::Blocked, u"请先切换回该任务对应的连接方式后再重试"_s};
        if (!matchingPhone(j)) return {ActionCode::Blocked, u"请重新连接原手机后再重试"_s};
    }
    j.state = State::Queued; j.detail.clear();
    if (!write(j)) return {ActionCode::Blocked, store.error};
    halted = false; later();
    return {ActionCode::Started, u"已重新加入执行"_s, j.id};
}

bool Queue::canCancel(const Job &j) const {
    if (j.final()) return false;
    if (j.writePhase == 1 && j.isPhone()) return j.id == current.id && !j.mtp && source.stagingCancelable();
    return j.writePhase == 0 || j.restore() || j.mode == OutputMode::Computer;
}
ActionResult Queue::cancel(const QString &id) {
    const int i = index(id);
    if (i < 0) return {ActionCode::Rejected, u"任务不存在"_s};
    auto j = items[i];
    if (j.final()) return {ActionCode::Rejected, u"任务已结束"_s};
    if (j.writePhase == 1 && j.isPhone()) {
        if (j.id == current.id && !j.mtp && source.stagingCancelable()) {
            current.stop = Stop::Cancel;
            if (current.token) *current.token = true;
            source.cancelStaging();
            return {ActionCode::Ok, u"正在停止手机暂存…"_s, j.id};
        }
        return {ActionCode::Blocked, u"手机写回已进入提交阶段，不可直接取消；请继续恢复或回滚，电脑原件备份将保持完好"_s};
    }
    if (j.id == current.id) {
        requestStop(Stop::Cancel);
        return {ActionCode::Ok, u"正在取消任务…"_s, j.id};
    }
    if (j.draft) {
        if (!store.remove(j.id)) return {ActionCode::Blocked, store.error};
        items.removeAt(i); rebuildIndices(); emit changed();
        return {ActionCode::Ok, u"已从待开始列表移除"_s};
    }
    cleanup(j, true); j.state = State::Cancelled; j.detail = u"已取消"_s; j.asset = {};
    j.original = {}; j.backup = {};
    j.mtpCheckpoint.reset(); j.mtpRollback = false;
    return write(j) ? ActionResult{ActionCode::Ok, u"已取消任务并清理临时缓存"_s, j.id} : ActionResult{ActionCode::Blocked, store.error};
}
ActionResult Queue::clearDrafts() {
    QStringList ids;
    for (const auto &j : items) if (j.draft && j.state == State::Queued) ids << j.id;
    if (ids.isEmpty()) return {ActionCode::Rejected, u"没有可清空的待开始任务"_s};
    if (!store.removeMany(ids)) return {ActionCode::Blocked, store.error};
    items.erase(std::remove_if(items.begin(), items.end(), [&](const Job &j) { return ids.contains(j.id); }), items.end());
    rebuildIndices(); emit changed();
    return {ActionCode::Ok, QStringLiteral("已清空 %1 项待开始任务").arg(ids.size())};
}
bool Queue::hasActiveRestoreFor(const QString &backupJobId) const {
    for (const auto &row : items)
        if (row.restore() && !row.final() && row.backupJob == backupJobId) return true;
    return false;
}
ActionResult Queue::removeJob(const QString &id, bool includeBackup) {
    const int i = index(id);
    if (i < 0) return {ActionCode::Rejected, u"任务不存在"_s};
    if (items[i].inFlight() || items[i].id == current.id) return {ActionCode::Blocked, u"无法删除运行中的任务"_s};
    if (items[i].writePhase == 1 && items[i].mode == OutputMode::PhoneReplace)
        return {ActionCode::Blocked, u"手机原位替换尚未完成，不能删除记录或原件备份"_s};
    if (items[i].hasLocalBackup() && !includeBackup)
        return {ActionCode::Blocked, u"该记录保留了电脑端原件备份；请先在“备份管理”中处理备份，或明确确认一并删除"_s};
    if (includeBackup && hasActiveRestoreFor(items[i].id))
        return {ActionCode::Blocked, u"存在正在进行的还原任务引用该备份，暂不能删除"_s};
    const bool wasCompleted = items[i].state == State::Completed && !items[i].restore();
    cleanup(items[i], includeBackup);
    if (!store.remove(items[i].id)) return {ActionCode::Blocked, store.error};
    items.removeAt(i); rebuildIndices(); emit changed();
    if (wasCompleted) emit processedChanged();
    return {ActionCode::Ok, includeBackup ? u"已删除任务记录与本地原件备份"_s : u"已删除任务记录"_s};
}

ActionResult Queue::restoreBackup(const QString &id, const QString &target, QString *restoreId) {
    const int i = index(id);
    if (i < 0) return {ActionCode::Rejected, u"任务不存在"_s};
    const auto &src = items[i];
    if (!src.hasLocalBackup()) return {ActionCode::Rejected, u"该任务没有本地原件备份"_s};
    if (src.inFlight() || src.id == current.id || (src.isPhone() && !src.final() && src.writePhase != 2))
        return {ActionCode::Rejected, u"任务尚未完成或正处于写回保护期，暂不能从此任务还原原件"_s};
    if (target.isEmpty() || !validTargetName(target) || !writableLocalDirectory(QFileInfo(target).absolutePath()) || presence(target) != Presence::Missing)
        return {ActionCode::Rejected, u"还原目标路径无效或已存在同名文件"_s};
    if (src.isImage()) {
        if (const auto srcFmt = imageSourceFormat(src); srcFmt != image::Format::Unknown && imagePathFormat(target.toUtf8()) != srcFmt)
            return {ActionCode::Rejected, u"还原原件的扩展名须与原图格式一致"_s};
    } else {
        const auto leaf = QString::fromUtf8(src.inputName()).section(u'/', -1);
        const auto srcExt = leaf.contains(u'.') ? leaf.section(u'.', -1) : QString{};
        if (!srcExt.isEmpty() && QFileInfo(target).suffix().compare(srcExt, Qt::CaseInsensitive) != 0)
            return {ActionCode::Rejected, u"还原原件的扩展名须与原视频一致"_s};
    }
    Job r; r.id = freshId(); r.kind = src.kind; r.mode = OutputMode::Computer; r.state = State::Queued;
    r.created = QDateTime::currentMSecsSinceEpoch(); r.workDirectory = src.workDirectory; r.sourceFolder = src.sourceFolder;
    r.device = src.device; r.source = src.source; r.mtp = src.mtp;
    r.backupJob = src.id; r.backupAttempt = src.attempt; r.target = target; r.asset = src.backup;
    if (!write(r)) return {ActionCode::Blocked, store.error};
    if (restoreId) *restoreId = r.id;
    halted = false; later();
    return {ActionCode::Started, u"已开始将原件备份还原到电脑"_s, r.id};
}

bool Queue::canRemoveBackup(const Job &j) const {
    return j.hasLocalBackup() && !j.inFlight() && j.id != current.id &&
           (!j.isPhone() || j.final() || j.writePhase == 2) && !hasActiveRestoreFor(j.id);
}
ActionResult Queue::removeBackup(const QString &id) {
    const int i = index(id);
    if (i < 0) return {ActionCode::Rejected, u"任务不存在"_s};
    auto j = items[i];
    if (!canRemoveBackup(j))
        return {ActionCode::Rejected, u"当前无法清理原件备份"_s};
    if (!removeFile(inputPath(workspace(), j)))
        return {ActionCode::Blocked, u"无法删除本地原件备份文件，可能正被其他程序占用"_s};
    removeEmptyParents(attemptPath(workspace(), j), QDir(workPath(workspace(), j)).filePath(u"jobs"_s));
    j.backup = {}; j.original = {}; j.keep = false;
    if (j.writePhase != 1) { j.mtpCheckpoint.reset(); j.mtpRollback = false; }
    return write(j) ? ActionResult{ActionCode::Ok, u"已清理本地原件备份"_s, j.id} : ActionResult{ActionCode::Blocked, store.error};
}
bool Queue::canDiscardCache(const Job &j) const {
    if (j.inFlight() || j.id == current.id || j.draft || j.restore() || j.attempt.isEmpty() || j.final()) return false;
    if (j.writePhase == 1) {
        return j.mode == OutputMode::PhoneCopy && (j.state == State::Failed || j.state == State::Paused) &&
               j.phoneTarget && !j.phoneTarget->retireSource && j.phoneTarget->receipt.isEmpty();
    }
    return j.writePhase == 0;
}
ActionResult Queue::discardCache(const QString &id) {
    const int i = index(id);
    if (i < 0) return {ActionCode::Rejected, u"任务不存在"_s};
    auto j = items[i];
    if (!canDiscardCache(j)) return {ActionCode::Rejected, u"该任务没有可清理的临时本地缓存"_s};
    if (!cleanup(j, true)) return {ActionCode::Blocked, u"无法删除本地临时缓存文件，可能正被其他程序占用"_s};
    j.asset = {}; j.original = {}; j.backup = {};
    if (j.writePhase != 1) { j.mtpCheckpoint.reset(); j.mtpRollback = false; }
    if (!j.final()) { j.state = State::Cancelled; j.detail = u"已放弃并清理本机缓存"_s; }
    return write(j) ? ActionResult{ActionCode::Ok, u"已清理该任务的全部本机缓存"_s, j.id} : ActionResult{ActionCode::Blocked, store.error};
}
bool Queue::canBulkCleanTempCache(const Job &j) const {
    return canDiscardCache(j) && (j.state == State::Failed || j.state == State::Paused);
}
Queue::CacheUsage Queue::cacheUsage() const {
    CacheUsage u;
    const QStringList roots = allCacheRoots();
    QSet<QString> corruptJobIds, pinnedAttemptDirs, backupJobIds, tempJobIds, protectedJobIds;
    QHash<QString, int> attemptOwners;
    for (const auto &cid : store.corruptIds) if (!cid.isEmpty()) corruptJobIds.insert(cid.toLower());
    for (int i = 0; i < items.size(); ++i) {
        const auto &j = items[i];
        if (!j.attempt.isEmpty() && !j.restore())
            attemptOwners.insert(QDir::cleanPath(attemptPath(workspace(), j)).toLower(), i);
        if (j.restore() && !j.final())
            pinnedAttemptDirs.insert(QDir::cleanPath(QDir(workPath(workspace(), j)).filePath(u"jobs/"_s + j.backupJob + u'/' + j.backupAttempt)).toLower());
    }
    for (const auto &r : roots) {
        if (!runtime::driveOnline(r)) continue;
        const auto jobsDir = QDir::cleanPath(QDir(r).filePath(u"jobs"_s));
        if (!localDirectory(jobsDir) || runtime::isReparseLink(jobsDir)) continue;
        CacheDirUsage dirUsage;
        dirUsage.directory = r;
        const QDir rootDir(runtime::fileApiPath(jobsDir));
        for (const auto &jobEntry : rootDir.entryList(QDir::Dirs | QDir::NoSymLinks | QDir::NoDotAndDotDot)) {
            const QString jobDir = QDir(jobsDir).filePath(jobEntry);
            if (runtime::isReparseLink(jobDir)) continue;
            if (corruptJobIds.contains(jobEntry.toLower())) {
                walkFilesNoFollow(jobDir, [&](const QFileInfo &fi) {
                    u.protectedBytes += fi.size();
                    dirUsage.protectedBytes += fi.size();
                });
                continue;
            }
            if (!isHexLen(jobEntry, 32)) continue;
            const QDir jDir(runtime::fileApiPath(jobDir));
            for (const auto &attEntry : jDir.entryList(QDir::Dirs | QDir::NoSymLinks | QDir::NoDotAndDotDot)) {
                if (!isHexLen(attEntry, 32)) continue;
                const QString attDir = QDir(jobDir).filePath(attEntry);
                if (runtime::isReparseLink(attDir)) continue;
                const QString attKey = QDir::cleanPath(attDir).toLower();
                const auto ownerIt = attemptOwners.constFind(attKey);
                walkFilesNoFollow(attDir, [&](const QFileInfo &fi) {
                    const qint64 sz = fi.size();
                    const bool isDirect = runtime::canonicalLocalPath(fi.absolutePath()).compare(attDir, Qt::CaseInsensitive) == 0;
                    if (ownerIt != attemptOwners.constEnd()) {
                        const auto &j = items[ownerIt.value()];
                        const bool isSourceBin = isDirect && fi.fileName().compare(u"source.bin"_s, Qt::CaseInsensitive) == 0;
                        if (isSourceBin && canRemoveBackup(j)) {
                            u.backupBytes += sz;
                            dirUsage.backupBytes += sz;
                            backupJobIds.insert(j.id);
                        } else if (canBulkCleanTempCache(j)) {
                            u.tempBytes += sz;
                            dirUsage.tempBytes += sz;
                            tempJobIds.insert(j.id);
                        } else if (j.final() && (!isSourceBin || !j.hasLocalBackup())) {
                            u.tempBytes += sz;
                            u.orphanBytes += sz;
                            dirUsage.tempBytes += sz;
                        } else {
                            u.protectedBytes += sz;
                            dirUsage.protectedBytes += sz;
                            protectedJobIds.insert(j.id);
                        }
                    } else if (pinnedAttemptDirs.contains(attKey)) {
                        u.protectedBytes += sz;
                        dirUsage.protectedBytes += sz;
                    } else {
                        u.tempBytes += sz;
                        u.orphanBytes += sz;
                        dirUsage.tempBytes += sz;
                    }
                });
            }
        }
        if (dirUsage.totalBytes() > 0) u.directories.push_back(std::move(dirUsage));
    }
    u.backupCount = backupJobIds.size();
    u.tempJobCount = tempJobIds.size();
    u.protectedCount = protectedJobIds.size();
    return u;
}
Queue::CacheCleanResult Queue::cleanCache(bool removeBackups, bool discardTempCaches) {
    CacheCleanResult res;
    if (!removeBackups && !discardTempCaches) return res;
    if (busy()) {
        res.error = u"队列任务正在运行，请先暂停或等待完成后再清理缓存"_s;
        return res;
    }
    const auto before = cacheUsage();
    QStringList backupIds, tempIds;
    for (const auto &j : items) {
        if (removeBackups && canRemoveBackup(j)) backupIds << j.id;
        if (discardTempCaches && canBulkCleanTempCache(j)) tempIds << j.id;
    }
    for (const auto &id : backupIds) {
        const auto r = removeBackup(id);
        if (r.ok()) ++res.backupsRemoved;
        else if (r.code == ActionCode::Blocked) { ++res.failedItems; if (res.error.isEmpty()) res.error = r.message; }
    }
    for (const auto &id : tempIds) {
        const auto r = discardCache(id);
        if (r.ok()) ++res.tempJobsCleared;
        else if (r.code == ActionCode::Blocked) { ++res.failedItems; if (res.error.isEmpty()) res.error = r.message; }
    }
    if (discardTempCaches) {
        for (const auto &j : items) {
            if (!j.final() || j.attempt.isEmpty() || j.restore()) continue;
            if (!cleanup(j, !j.hasLocalBackup())) {
                ++res.failedItems;
                if (res.error.isEmpty()) res.error = u"部分临时缓存文件正被占用，未能删除"_s;
            }
        }
        const qsizetype orphanFailed = sweepOrphanAttempts();
        if (orphanFailed > 0) {
            res.failedItems += orphanFailed;
            if (res.error.isEmpty()) res.error = u"部分残留缓存目录正被占用，未能删除"_s;
        }
    }
    const bool pruned = pruneEmptyHistoryDirectories();
    const auto after = cacheUsage();
    res.freedBytes = qMax<qint64>(0, before.totalBytes() - after.totalBytes());
    if (!pruned && res.freedBytes > 0 && res.backupsRemoved == 0 && res.tempJobsCleared == 0) emit changed();
    return res;
}
qint64 Queue::cachedBytes() const { return cacheUsage().totalBytes(); }

bool Queue::canRequestMtpRollback(const Job &j) const {
    return j.mtp && j.mode == OutputMode::PhoneReplace && !j.phoneTarget && j.writePhase == 1 && !j.inFlight() &&
           j.mtpCheckpoint && j.mtpCheckpoint->kind != MtpCheckpointKind::Installed &&
           j.mtpCheckpoint->kind != MtpCheckpointKind::Restored;
}
ActionResult Queue::requestMtpRollback(const QString &id) {
    const int i = index(id);
    if (i < 0) return {ActionCode::Rejected, u"任务不存在"_s};
    auto j = items[i];
    if (!canRequestMtpRollback(j)) return {ActionCode::Rejected, u"该任务不支持恢复手机原件"_s};
    j.mtpRollback = true; j.state = State::Paused; j.detail = u"已选择恢复手机原件，请点击“继续任务”执行"_s;
    return write(j) ? ActionResult{ActionCode::Ok, j.detail, j.id} : ActionResult{ActionCode::Blocked, store.error};
}

ActionResult Queue::setDraftPreset(const QString &id, int qualityLevel) {
    const int i = index(id);
    if (i < 0 || !items[i].draft || items[i].isImage()) return {ActionCode::Rejected, u"仅可修改待开始视频任务的预设"_s};
    auto next = media::withQuickPreset(items[i].settings, qBound(1, qualityLevel, 5));
    if (next.phone == media::Phone::Ask && media::phoneChoiceNeeded(next)) next.phone = media::Phone::Limit;
    return setDraftVideoSettings(id, next);
}
ActionResult Queue::setDraftVideoSettings(const QString &id, const media::Settings &settings) {
    const int i = index(id);
    if (i < 0 || !items[i].draft || items[i].isImage()) return {ActionCode::Rejected, u"仅可修改待开始视频任务的设置"_s};
    if (const auto err = media::settingsIssue(settings, caps); !err.isEmpty()) return {ActionCode::Rejected, err};
    auto j = items[i]; j.settings = settings;
    return write(j) ? ActionResult{ActionCode::Ok, u"已更新视频设置"_s, j.id} : ActionResult{ActionCode::Blocked, store.error};
}
ActionResult Queue::setDraftPreset(const QString &id, image::Preset preset) {
    const int i = index(id);
    if (i < 0 || !items[i].draft || !items[i].isImage()) return {ActionCode::Rejected, u"仅可修改待开始图片任务的预设"_s};
    auto j = items[i];
    const auto oldExt = imageExtension(j);
    const auto oldPlan = image::Plan::fromJson(j.plan);
    std::optional<image::Plan> plan;
    if (oldPlan && (oldPlan->ruleVersion == 2 || oldPlan->ruleVersion == 3)) {
        const bool lossless = (preset == image::Preset::Lossless);
        const int q = lossless ? 0 : (preset == image::Preset::High ? 92 : preset == image::Preset::Compact ? 75 : 85);
        plan = image::makePhotoPlan(oldPlan->format, oldPlan->output, lossless, q,
                                    oldPlan->accommodations, oldPlan->matte, oldPlan->options);
        if (!plan) {
            const auto srcFmt = oldPlan->format;
            if (oldPlan->ruleVersion == 3)
                plan = image::makePhotoPlan(srcFmt, srcFmt, lossless, q, {}, 0, oldPlan->options);
            if (!plan) plan = image::makePlan(srcFmt, preset);
        }
    } else {
        plan = image::makePlan(imageSourceFormat(j), preset);
    }
    if (!plan) return {ActionCode::Rejected, u"该图片格式不支持所选预设"_s};
    j.plan = plan->toJson();
    const auto newExt = imageExtension(j);
    if (oldExt.compare(newExt, Qt::CaseInsensitive) != 0) {
        if (j.mode == OutputMode::Computer && !j.target.isEmpty()) {
            QSet<QString> claimed;
            for (const auto &row : items) if (!row.final() && row.id != j.id && !row.target.isEmpty()) claimed.insert(targetKey(row.target));
            const auto dir = QFileInfo(j.target).absolutePath();
            const auto leaf = makeLeafWithExt(QString::fromUtf8(j.inputName()).section(u'/', -1), u"photo"_s, newExt);
            const auto nextTarget = leaf.isEmpty() ? QString{} : uniqueTarget(dir, leaf, claimed);
            if (nextTarget.isEmpty()) return {ActionCode::Rejected, u"无法为新图片格式生成有效的导出文件名"_s};
            j.target = nextTarget;
        } else if (j.isPhone()) {
            if (const auto err = freezeDestination(j, j.mode); !err.isEmpty()) return {ActionCode::Rejected, err};
        }
    }
    return write(j) ? ActionResult{ActionCode::Ok, u"已更新图片预设"_s, j.id} : ActionResult{ActionCode::Blocked, store.error};
}
QString Queue::reviewDeviceIssue(const Job &j) const {
    if (!j.isPhone()) return {};
    if (!activeMode(j)) return u"请先切换回该任务对应的连接方式后再执行写回"_s;
    auto probe = j;
    return matchingPhone(probe) ? QString{} : u"请重新连接原手机后再执行写回"_s;
}
image::PreviewFrames Queue::reviewImagePreview(const Job &j, QSize fitBox, QSize detailBox, const image::Cancel &cancel) const {
    return (j.isImage() && j.asset.valid()) ? image::readPreview(assetPath(workspace(), j), imageOutputFormat(j), fitBox, detailBox, cancel) : image::PreviewFrames{};
}
void Queue::transportChanged() {
    if (const int i = index(current.id); i >= 0 && current.usingUsb() && !currentSource(items[i])) requestStop(Stop::Disconnect);
    emit changed();
}

void Queue::later() {
    if (closing) return;
    const QPointer<Queue> self(this);
    QTimer::singleShot(0, this, [self] { if (self) self->drive(); });
}
void Queue::drive() {
    if (closing || halted || !current.id.isEmpty() || !store.open()) return;
    for (auto j : items) {
        if (j.draft || j.state != State::Queued || (j.needsPhone() && !activeMode(j))) continue;
        if (j.needsPhone() && !matchingPhone(j)) continue;
        begin(std::move(j));
        return;
    }
}

void Queue::begin(Job j) {
    current = {};
    current.id = j.id;
    current.stop = Stop::None;
    current.step = Step::Local;
    current.last = {j.id, u"准备中"_s, {}, {}, 0, 0, 0, {}, -1};
    current.token = std::make_shared<media::Cancel>(false);
    j.state = State::Running;
    if (!j.restore() && j.writePhase == 0 && !j.asset.valid()) j.runs++;
    j.detail.clear();
    if (!j.restore() && j.attempt.isEmpty()) j.attempt = freshId();
    if (!write(j)) { abortWriteFailure(j.id); return; }

    if (j.restore()) { saveComputer(std::move(j)); return; }
    if (j.writePhase >= 1 && j.isPhone()) { j.writeRecovery = true; savePhone(std::move(j)); return; }
    if (j.asset.valid()) {
        if (presence(assetPath(workspace(), j)) == Presence::Present) {
            if (j.mode == OutputMode::Computer) saveComputer(std::move(j));
            else if (j.previewBeforeWrite && !j.approvedReview) complete(std::move(j), State::NeedsReview, u"已完成压缩，等待确认写回手机"_s);
            else savePhone(std::move(j));
            return;
        }
        j.asset = {};
        if (!write(j)) { abortWriteFailure(j.id); return; }
    }
    if (j.original.valid()) {
        const auto localInput = inputPath(workspace(), j);
        const QFileInfo srcInfo(runtime::fileApiPath(localInput));
        if (srcInfo.isFile() && srcInfo.size() == j.original.bytes && quint64(j.original.bytes) == j.inputBytes()) {
            current.step = Step::Local;
            reportBytes(j.id, u"校验原文件"_s, 0, j.inputBytes());
            const auto token = current.token;
            auto prog = meter(j, u"校验原文件"_s, j.original.bytes);
            work([localInput, token, prog = std::move(prog)] { return observe(localInput, *token, prog); },
                 [this, j = std::move(j)](Observation obs) mutable {
                     if (interrupted(j)) return;
                     if (obs.stamp == j.original) {
                         if (j.isImage()) encodeImage(std::move(j)); else encodeVideo(std::move(j));
                         return;
                     }
                     j.original = {}; j.backup = {};
                     if (!write(j)) { abortWriteFailure(j.id); return; }
                     startPull(std::move(j));
                 });
            return;
        }
        j.original = {}; j.backup = {};
        if (!write(j)) { abortWriteFailure(j.id); return; }
    }
    startPull(std::move(j));
}

void Queue::startPull(Job j) {
    if (!currentSource(j)) {
        if (!activeMode(j) || !matchingPhone(j)) {
            complete(std::move(j), State::Paused, u"设备已断开，重连后可继续"_s);
            return;
        }
        if (!write(j)) { abortWriteFailure(j.id); return; }
    }
    const quint64 inBytes = j.inputBytes();
    constexpr quint64 kReserve = 256ULL * 1024 * 1024;
    const quint64 workNeed = inBytes > (std::numeric_limits<quint64>::max() - kReserve) / 2
        ? std::numeric_limits<quint64>::max() : (inBytes * 2 + kReserve);
    const qint64 workFree = available(workPath(workspace(), j));
    if (workFree < 0 || quint64(workFree) < workNeed) {
        complete(std::move(j), State::Paused, u"电脑工作目录空间不足（建议至少预留 2 倍源文件大小 + 256 MiB）"_s); return;
    }
    if (j.mode == OutputMode::Computer && !j.target.isEmpty()) {
        const qint64 dstFree = available(QFileInfo(j.target).absolutePath());
        const quint64 exportNeed = inBytes > std::numeric_limits<quint64>::max() - kReserve
            ? std::numeric_limits<quint64>::max() : (inBytes + kReserve);
        if (dstFree >= 0 && quint64(dstFree) < exportNeed) {
            complete(std::move(j), State::Paused, u"目标导出磁盘可用空间不足，请清理磁盘或更换导出目录"_s); return;
        }
    }
    const auto dir = attemptPath(workspace(), j);
    if (!QDir().mkpath(runtime::fileApiPath(dir))) { complete(std::move(j), State::Failed, u"无法创建本地任务工作目录"_s); return; }

    const auto localInput = inputPath(workspace(), j);
    removeFile(localInput);
    removeFile(assetPath(workspace(), j));
    current.step = Step::Pull;
    reportBytes(j.id, u"从手机拉取原文件"_s, 0, j.inputBytes());
    const QPointer<Queue> self(this);
    auto onProgress = [self, id = j.id](quint64 done, quint64 total) {
        if (self) self->reportBytes(id, u"从手机拉取原文件"_s, done, total);
    };
    if (j.mtp) {
        if (!mtpSource) { complete(std::move(j), State::Failed, u"文件传输来源不可用"_s); return; }
        mtpSource->pullTracked(*j.mtp, localInput,
            [self, j](PullResult r) mutable { if (self) self->pulled(std::move(j), std::move(r)); },
            std::move(onProgress));
    } else {
        source.pullTracked(j, localInput,
            [self, j](PullResult r) mutable { if (self) self->pulled(std::move(j), std::move(r)); },
            std::move(onProgress));
    }
}

void Queue::pulled(Job j, PullResult r) {
    current.step = Step::Local;
    if (interrupted(j)) return;
    if (!r.error.isEmpty()) { complete(std::move(j), r.disconnected ? State::Paused : State::Failed, r.error); return; }
    const auto srcPath = inputPath(workspace(), j);
    if (j.mtp) if (const auto mt = mtpModificationTime(j.mtp->file.modified)) setModificationTime(srcPath, *mt);
    reportBytes(j.id, u"校验原文件"_s, 0, j.inputBytes());
    const auto token = current.token;
    auto prog = meter(j, u"校验原文件"_s, qint64(j.inputBytes()));
    work([srcPath, token, prog = std::move(prog)] { return observe(srcPath, *token, prog); }, [this, j = std::move(j)](Observation obs) mutable {
        if (interrupted(j)) return;
        if (!obs.stamp.valid() || obs.stamp.bytes != qint64(j.inputBytes())) { complete(std::move(j), State::Failed, u"拉取后的原文件大小或校验异常"_s); return; }
        j.original = obs.stamp;
        if (j.keep && j.mode == OutputMode::PhoneReplace) j.backup = obs.stamp;
        if (!write(j)) { abortWriteFailure(j.id); return; }
        if (j.isImage()) encodeImage(std::move(j)); else encodeVideo(std::move(j));
    });
}

void Queue::encodeVideo(Job j) {
    current.step = Step::Local;
    setProgress({j.id, u"分析并编码视频"_s, {}, {}, 0, 0, 0, {}, -1});
    const auto srcPath = inputPath(workspace(), j), outPath = assetPath(workspace(), j), attemptDir = attemptPath(workspace(), j);
    const auto token = current.token; const auto t = tools; const auto c = caps; const auto s = j.settings; const auto id = j.id;
    const QPointer<Queue> self(this);
    struct EncodeOut { media::Info info; media::Plan plan; media::Report report; Stamp stamp; QString error; media::Capabilities detectedCaps; };
    work([self, srcPath, outPath, attemptDir, token, t, c, s, id]() -> EncodeOut {
        media::Engine eng(t);
        const auto activeCaps = c.isEmpty() ? eng.detect(*token) : c;
        if (*token) return {};
        const auto info = eng.inspect(srcPath, *token);
        if (*token) return {};
        if (!info.ok()) return {info, {}, {}, {}, info.error.isEmpty() ? u"无法解析视频信息"_s : info.error, activeCaps};
        const auto plan = eng.makePlan(info, s, activeCaps);
        if (!plan.valid()) return {info, plan, {}, {}, plan.error.isEmpty() ? u"无法生成视频压缩方案"_s : plan.error, activeCaps};
        const auto res = eng.encode(info, plan, {}, *token, [self, id, dur = info.duration, enc = plan.encoder](const media::Progress &p) {
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, id, dur, enc, p] {
                if (!self || id != self->current.id) return;
                const bool isEnc = p.stage == media::Progress::Stage::Encoding;
                const double total = isEnc ? (p.total > 0 ? p.total : dur) : 0.0;
                const double done = isEnc ? p.elapsed : 0.0;
                self->setProgress({id, p.phase.isEmpty() ? (isEnc ? u"编码视频"_s : u"校验视频"_s) : p.phase,
                                   isEnc ? (p.encoder.isEmpty() ? enc : p.encoder) : QString{},
                                   isEnc ? u"s"_s : QString{}, done, total,
                                   isEnc ? p.speed : 0.0, isEnc ? p.eta() : std::nullopt, p.bytes});
            }, Qt::QueuedConnection);
        }, {}, attemptDir);
        if (*token) return {info, plan, res.report, {}, {}, activeCaps};
        if (!res.finished() || !res.report.mediaValid() || !res.report.sizePass)
            return {info, plan, res.report, {}, !res.error.isEmpty() ? res.error : res.report.error, activeCaps};
        if (QDir::cleanPath(res.path) != QDir::cleanPath(outPath)) {
            removeFile(outPath);
            if (!moveWorkFile(res.path, outPath)) return {info, plan, res.report, {}, u"无法保存编码成品到任务目录"_s, activeCaps};
        }
        const qint64 outBytes = QFileInfo(runtime::fileApiPath(outPath)).size();
        if (self) QMetaObject::invokeMethod(self, [self, id, outBytes] {
            if (self) self->reportBytes(id, u"校验压缩成品"_s, 0, quint64(qMax<qint64>(0, outBytes)));
        }, Qt::QueuedConnection);
        const CopyProgress outProg = [self, id, total = quint64(qMax<qint64>(0, outBytes))](qint64 done) {
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, id, total, done = quint64(qMax<qint64>(0, done))] {
                if (self) self->reportBytes(id, u"校验压缩成品"_s, done, total);
            }, Qt::QueuedConnection);
        };
        const auto obs = observe(outPath, *token, outProg);
        return {info, plan, res.report, obs.stamp, obs.stamp.valid() ? QString{} : u"无法校验压缩成品"_s, activeCaps};
    }, [this, j = std::move(j)](EncodeOut out) mutable {
        if (caps.isEmpty() && !out.detectedCaps.isEmpty()) { caps = std::move(out.detectedCaps); capsKnown = true; }
        if (interrupted(j)) return;
        j.plan = videoPlanJson(out.plan); j.report = videoReportJson(out.report);
        if (!out.report.sizePass && out.report.mediaValid()) {
            cleanup(j, true); j.original = {}; j.backup = {}; j.keep = false;
            complete(std::move(j), State::Skipped, out.report.error.isEmpty() ? u"压缩后体积未变小，已跳过"_s : out.report.error); return;
        }
        if (!out.error.isEmpty() || !out.stamp.valid()) { complete(std::move(j), State::Failed, out.error.isEmpty() ? u"视频编码失败"_s : out.error); return; }
        if (j.mode == OutputMode::PhoneReplace && !needsNewPhoneName(j) && j.original.valid() && out.stamp.bytes >= j.original.bytes) {
            cleanup(j, true); j.original = {}; j.backup = {}; j.keep = false;
            complete(std::move(j), State::Skipped, u"压缩后体积未小于原文件，已跳过原位替换"_s); return;
        }
        j.asset = out.stamp; sessionVerified.insert(attemptKey(j));
        if (!write(j)) { abortWriteFailure(j.id); return; }
        if (j.mode == OutputMode::Computer) saveComputer(std::move(j));
        else if (j.previewBeforeWrite && !j.approvedReview) complete(std::move(j), State::NeedsReview, u"编码完成，等待确认写回手机"_s);
        else savePhone(std::move(j));
    });
}

void Queue::encodeImage(Job j) {
    current.step = Step::Local;
    setProgress({j.id, u"压缩图片"_s, {}, {}, 0, 0, 0, {}, -1});
    const auto srcPath = inputPath(workspace(), j), outPath = assetPath(workspace(), j), attemptDir = attemptPath(workspace(), j);
    const auto planOpt = image::Plan::fromJson(j.plan);
    if (!planOpt) { complete(std::move(j), State::Failed, u"图片压缩计划无效"_s); return; }
    const auto token = current.token; const auto proc = images; const auto id = j.id;
    const QPointer<Queue> self(this);
    struct ImgOut { image::Result res; Stamp stamp; };
    work([self, id, srcPath, outPath, plan = *planOpt, attemptDir, token, proc]() -> ImgOut {
        auto res = proc->compress(srcPath, plan, attemptDir, *token);
        if (*token || res.report.status != image::Status::Verified || res.path.isEmpty()) return {std::move(res), {}};
        if (!outPath.isEmpty()) {
            if (!runtime::isSamePhysicalFile(res.path, outPath)) {
                removeFile(outPath);
                if (!moveWorkFile(res.path, outPath)) return {std::move(res), {}};
            }
            res.path = outPath;
        }
        const qint64 outBytes = QFileInfo(runtime::fileApiPath(res.path)).size();
        if (self) QMetaObject::invokeMethod(self, [self, id, outBytes] {
            if (self) self->reportBytes(id, u"校验压缩成品"_s, 0, quint64(qMax<qint64>(0, outBytes)));
        }, Qt::QueuedConnection);
        const CopyProgress outProg = [self, id, total = quint64(qMax<qint64>(0, outBytes))](qint64 done) {
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, id, total, done = quint64(qMax<qint64>(0, done))] {
                if (self) self->reportBytes(id, u"校验压缩成品"_s, done, total);
            }, Qt::QueuedConnection);
        };
        const auto obs = observe(res.path, *token, outProg);
        return {std::move(res), obs.stamp};
    }, [this, j = std::move(j)](ImgOut out) mutable {
        if (interrupted(j)) return;
        j.report = out.res.report.toJson();
        if (out.res.report.status == image::Status::Skipped) {
            cleanup(j, true); j.original = {}; j.backup = {}; j.keep = false;
            complete(std::move(j), State::Skipped, out.res.report.detail); return;
        }
        if (out.res.report.status != image::Status::Verified || !out.stamp.valid()) {
            complete(std::move(j), State::Failed, out.res.report.detail.isEmpty() ? u"图片压缩失败"_s : out.res.report.detail); return;
        }
        if (j.mode == OutputMode::PhoneReplace && !needsNewPhoneName(j) && j.original.valid() && out.stamp.bytes >= j.original.bytes) {
            cleanup(j, true); j.original = {}; j.backup = {}; j.keep = false;
            complete(std::move(j), State::Skipped, u"压缩后体积未小于原文件，已跳过原位替换"_s); return;
        }
        j.asset = out.stamp; sessionVerified.insert(attemptKey(j));
        if (!write(j)) { abortWriteFailure(j.id); return; }
        if (j.mode == OutputMode::Computer) saveComputer(std::move(j));
        else if (j.previewBeforeWrite && !j.approvedReview) complete(std::move(j), State::NeedsReview, u"压缩完成，等待确认写回手机"_s);
        else savePhone(std::move(j));
    });
}

void Queue::saveComputer(Job j) {
    current.step = Step::Local;
    const auto phase = j.restore() ? u"还原原件到电脑"_s : u"保存到电脑"_s;
    reportBytes(j.id, phase, 0, quint64(qMax<qint64>(0, j.asset.bytes)));
    const auto srcFile = assetPath(workspace(), j), target = j.target;
    const auto expected = j.asset; const auto token = current.token;
    const bool needHash = !sessionVerified.contains(attemptKey(j));
    std::optional<quint64> mtime;
    if (!j.isImage() && j.settings.metadata) mtime = j.mtp ? mtpModificationTime(j.mtp->file.modified) : adbModificationTime(j.source);
    auto prog = meter(j, phase, expected.bytes);
    work([srcFile, expected, target, token, prog = std::move(prog), mtime, needHash]() -> QString {
        const auto parent = QFileInfo(target).absolutePath();
        if (!parent.isEmpty() && presence(parent) == Presence::Missing)
            QDir().mkpath(runtime::fileApiPath(parent));
        QString err;
        return atomicCopyAndPublish(srcFile, expected, target, *token, err, prog, mtime, needHash) ? QString{} : err;
    }, [this, j = std::move(j)](QString err) mutable {
        if (err.isEmpty()) {
            if (!j.restore()) { cleanup(j, true); j.original = {}; j.backup = {}; j.keep = false; }
            complete(std::move(j), State::Completed, u"已保存到电脑"_s);
            return;
        }
        if (interrupted(j)) return;
        complete(std::move(j), State::Failed, err);
    });
}

void Queue::openLockedPair(Job j, QString failMsg,
                           std::function<void(Job, std::shared_ptr<VerifiedFile>, std::shared_ptr<VerifiedFile>)> onReady,
                           bool needOriginal) {
    current.step = Step::Local;
    const auto origPath = inputPath(workspace(), j), candPath = assetPath(workspace(), j);
    const auto origStamp = j.original, candStamp = j.asset;
    const bool trusted = sessionVerified.contains(attemptKey(j));
    const auto token = current.token;
    const QString phase = needOriginal ? u"核对本地原件与成品"_s : u"核对本地成品"_s;
    const qint64 totalBytes = (needOriginal ? origStamp.bytes : 0) + candStamp.bytes;
    CopyProgress prog;
    if (!trusted) {
        reportBytes(j.id, phase, 0, quint64(qMax<qint64>(0, totalBytes)));
        prog = meter(j, phase, totalBytes);
    }
    struct LockedPair { std::shared_ptr<VerifiedFile> orig, cand; };
    work([origPath, candPath, origStamp, candStamp, trusted, needOriginal, token, prog = std::move(prog)]() -> LockedPair {
        if (trusted) {
            return {needOriginal ? VerifiedFile::openTrusted(origPath, origStamp) : nullptr,
                    VerifiedFile::openTrusted(candPath, candStamp)};
        }
        std::shared_ptr<VerifiedFile> orig;
        if (needOriginal) {
            orig = VerifiedFile::open(origPath, origStamp, *token, prog);
            if (!orig) return {};
        }
        const qint64 base = needOriginal ? origStamp.bytes : 0;
        const CopyProgress candProg = prog ? CopyProgress([prog, base](qint64 done) { prog(base + done); }) : CopyProgress{};
        auto cand = VerifiedFile::open(candPath, candStamp, *token, candProg);
        return {std::move(orig), std::move(cand)};
    }, [this, j = std::move(j), failMsg = std::move(failMsg), onReady = std::move(onReady), needOriginal](LockedPair pair) mutable {
        if (interrupted(j)) return;
        if ((needOriginal && !pair.orig) || !pair.cand) { complete(std::move(j), State::Failed, failMsg); return; }
        onReady(std::move(j), std::move(pair.orig), std::move(pair.cand));
    });
}

void Queue::savePhone(Job j) {
    if (j.phoneTarget) { publishPhoneCopy(std::move(j)); return; }
    if (!currentSource(j)) {
        if (!activeMode(j) || !matchingPhone(j)) {
            complete(std::move(j), State::Paused, u"设备已断开，重连后可继续"_s);
            return;
        }
        if (!write(j)) { abortWriteFailure(j.id); return; }
    }
    if (!j.mtp) {
        if (!source.supportsReplace()) { complete(std::move(j), State::Failed, u"当前连接为只读模式，不写回手机"_s); return; }
        if (j.writePhase == 0) { j.writePhase = 1; if (!write(j)) { abortWriteFailure(j.id); return; } }
        current.step = Step::PhoneWrite;
        const auto outPath = assetPath(workspace(), j);
        const QPointer<Queue> self(this);
        source.replace(j, outPath, [self, j](PullResult r) mutable {
            if (!self) return;
            if (r.error.isEmpty()) {
                j.writePhase = 2; j.galleryRefresh = r.galleryRefresh; j.adbResult = r.adbResult;
                self->cleanup(j);
                const auto before = j.source; const auto dev = j.device; const auto kind = j.kind;
                self->complete(std::move(j), State::Completed, r.notice.isEmpty() ? u"已替换手机原件"_s : r.notice);
                emit self->mediaReplaced(kind, dev, before);
                return;
            }
            if (r.noRemoteMutation) j.writePhase = 0;
            if (j.writePhase == 1 && j.isPhone() && !r.disconnected && !r.error.isEmpty()) {
                self->complete(std::move(j), State::Failed, r.error);
                return;
            }
            if (self->interrupted(j)) return;
            self->complete(std::move(j), r.disconnected ? State::Paused : State::Failed, r.error);
        }, [self, id = j.id](const QString &p) { if (self) self->reportPhase(id, p); },
           [self, id = j.id](quint64 done, quint64 total) {
               if (!self || id != self->current.id) return;
               const auto p = self->current.last.phase.isEmpty() ? u"传回手机"_s : self->current.last.phase;
               self->reportBytes(id, p, done, total);
           });
        return;
    }
    openLockedPair(std::move(j), u"本地原件或成品文件已缺失或校验不通过"_s,
                   [this](Job ready, std::shared_ptr<VerifiedFile> orig, std::shared_ptr<VerifiedFile> cand) {
                       if (!currentSource(ready)) {
                           if (!activeMode(ready) || !matchingPhone(ready)) {
                               complete(std::move(ready), State::Paused, u"设备已断开，重连后可继续"_s);
                               return;
                           }
                           if (!write(ready)) { abortWriteFailure(ready.id); return; }
                       }
                       const bool recovery = ready.writePhase >= 1;
                       commitMtp(std::move(ready), recovery, std::move(orig), std::move(cand));
                   });
}

void Queue::commitMtp(Job j, bool recovery, std::shared_ptr<VerifiedFile> orig, std::shared_ptr<VerifiedFile> cand) {
    if (!mtpWriter || !j.mtp) { complete(std::move(j), State::Failed, u"文件传输写入器不可用"_s); return; }
    current.step = Step::PhoneWrite;
    MtpWriteRequest req{j.id, j.attempt, inputPath(workspace(), j), assetPath(workspace(), j),
                        *j.mtp, j.original, j.asset, j.mtpCheckpoint, recovery, j.mtpRollback, std::move(orig), std::move(cand)};
    const auto id = j.id;
    const QPointer<Queue> self(this);
    auto intent = [self, id]() -> bool {
        if (!self) return false;
        const int i = self->index(id);
        if (i < 0) return false;
        auto updated = self->items[i];
        if (updated.writePhase == 0) updated.writePhase = 1;
        return self->write(std::move(updated));
    };
    mtpWriter->run(std::move(req),
        [self, id](const MtpCheckpoint &cp) {
            if (!self) return false;
            const int i = self->index(id);
            if (i < 0) return false;
            auto updated = self->items[i];
            if (updated.writePhase == 0) updated.writePhase = 1;
            updated.mtpCheckpoint = cp;
            return self->write(std::move(updated));
        },
        [self, id](MtpWriteResult res) {
            if (!self) return;
            const int i = self->index(id);
            if (i < 0) { self->end(id); return; }
            auto j = self->items[i];
            if (res.status == MtpWriteStatus::Verified) {
                j.writePhase = 2; j.mtpResult = res.observed;
                j.mtpCheckpoint.reset(); j.mtpRollback = false;
                const auto before = j.mtp->file; const auto dev = j.mtp->device; const auto kind = j.kind;
                self->cleanup(j); self->complete(std::move(j), State::Completed, u"已通过文件传输替换手机原件"_s);
                if (res.observed) emit self->mtpMediaUpdated(kind, dev, before, *res.observed);
            } else if (res.status == MtpWriteStatus::RolledBack) {
                j.writePhase = 0; j.mtpResult = res.observed;
                j.mtpCheckpoint.reset(); j.mtpRollback = false;
                self->cleanup(j, true); j.original = {}; j.backup = {}; j.keep = false;
                self->complete(std::move(j), State::Cancelled, u"已恢复手机原件"_s);
            } else {
                if (res.noRemoteMutation) { j.writePhase = 0; j.mtpCheckpoint.reset(); j.mtpRollback = false; }
                if (res.noRemoteMutation && self->interrupted(j)) return;
                self->complete(std::move(j), res.status == MtpWriteStatus::Paused ? State::Paused : State::Failed, res.detail);
            }
        },
        [self, id](const QString &p) { if (self) self->reportPhase(id, p); },
        [self, id](quint64 done, quint64 total) {
            if (!self || id != self->current.id) return;
            const auto p = self->current.last.phase.isEmpty() ? u"文件传输写回"_s : self->current.last.phase;
            self->reportBytes(id, p, done, total);
        },
        std::move(intent));
}

void Queue::publishPhoneCopy(Job j) {
    if (!currentSource(j)) {
        if (!activeMode(j) || !matchingPhone(j)) {
            complete(std::move(j), State::Paused, u"设备已断开，重连后可继续"_s);
            return;
        }
        if (!write(j)) { abortWriteFailure(j.id); return; }
    }
    const auto id = j.id;
    const QPointer<Queue> self(this);
    auto intent = [self, id]() -> bool {
        if (!self) return false;
        const int i = self->index(id); if (i < 0) return false;
        auto u = self->items[i]; u.writePhase = 1; return self->write(std::move(u));
    };
    auto record = [self, id](const QJsonObject &receipt) -> bool {
        if (!self) return false;
        const int i = self->index(id); if (i < 0 || !self->items[i].phoneTarget) return false;
        auto u = self->items[i]; u.phoneTarget->receipt = receipt; return self->write(std::move(u));
    };
    auto onDone = [self, id](PullResult r) {
        if (!self) return;
        const int i = self->index(id); if (i < 0) { self->end(id); return; }
        auto j = self->items[i];
        if (r.error.isEmpty()) {
            j.writePhase = 2; j.report[u"phoneReadback"_s] = true; j.galleryRefresh = r.galleryRefresh;
            if (r.adbResult) j.adbResult = r.adbResult;
            const bool retired = j.phoneTarget && j.phoneTarget->retireSource, isMtp = j.mtp.has_value();
            if (isMtp && j.phoneTarget && !j.phoneTarget->receipt.isEmpty())
                j.mtpResult = fromPhoneObjectReceipt(j.phoneTarget->receipt);
            const auto dev = j.device; const auto before = j.source; const auto kind = j.kind;
            if (j.mode == OutputMode::PhoneCopy) { self->cleanup(j, true); j.original = {}; j.backup = {}; j.keep = false; }
            else self->cleanup(j);
            self->complete(std::move(j), State::Completed, r.notice.isEmpty() ? (retired ? u"已跨格式替换手机原件"_s : u"已在手机原目录保存副本"_s) : r.notice);
            if (!isMtp && retired) emit self->mediaReplaced(kind, dev, before);
            return;
        }
        if (r.noRemoteMutation) j.writePhase = 0;
        if (j.writePhase == 1 && j.isPhone() && !r.disconnected && !r.error.isEmpty()) {
            self->complete(std::move(j), State::Failed, r.error);
            return;
        }
        if (self->interrupted(j)) return;
        self->complete(std::move(j), r.disconnected ? State::Paused : State::Failed, r.error);
    };
    auto onPhase = [self, id](const QString &p) { if (self) self->reportPhase(id, p); };
    auto onProgress = [self, id](quint64 done, quint64 total) {
        if (!self || id != self->current.id) return;
        const auto p = self->current.last.phase.isEmpty() ? u"传回手机"_s : self->current.last.phase;
        self->reportBytes(id, p, done, total);
    };

    if (!j.mtp) {
        if (j.phoneTarget->anchor.isEmpty()) {
            current.step = Step::FreezeDir;
            reportPhase(j.id, u"绑定手机原目录"_s);
            source.freezeDirectory(j.device, j.source,
                [self, id, record = std::move(record), onDone = std::move(onDone), onPhase = std::move(onPhase),
                 onProgress = std::move(onProgress), intent = std::move(intent)](QString err, QByteArray anchor) mutable {
                    if (!self) return;
                    const int i = self->index(id); if (i < 0) { self->end(id); return; }
                    auto u = self->items[i]; if (self->interrupted(u)) return;
                    if (!err.isEmpty() || !validWriteAnchor(anchor)) {
                        self->complete(std::move(u), !self->currentSource(u) ? State::Paused : State::Failed, err.isEmpty() ? u"无法绑定手机原目录身份"_s : err);
                        return;
                    }
                    u.phoneTarget->anchor = anchor;
                    if (!self->write(u)) { self->abortWriteFailure(id); return; }
                    self->current.step = Step::PhoneWrite;
                    self->source.publish(u, assetPath(self->workspace(), u), std::move(record), std::move(onDone), std::move(onPhase), std::move(intent), std::move(onProgress));
                });
            return;
        }
        current.step = Step::PhoneWrite;
        source.publish(j, assetPath(workspace(), j), std::move(record), std::move(onDone), std::move(onPhase), std::move(intent), std::move(onProgress));
        return;
    }
    if (!mtpWriter) { complete(std::move(j), State::Failed, u"文件传输写入器不可用"_s); return; }
    openLockedPair(std::move(j), u"本地成品文件已缺失或校验不通过"_s,
                   [this, record = std::move(record), onDone = std::move(onDone), onPhase = std::move(onPhase),
                    onProgress = std::move(onProgress), intent = std::move(intent)]
                   (Job ready, std::shared_ptr<VerifiedFile> orig, std::shared_ptr<VerifiedFile> cand) mutable {
                       if (!currentSource(ready)) {
                           if (!activeMode(ready) || !matchingPhone(ready)) {
                               complete(std::move(ready), State::Paused, u"设备已断开，重连后可继续"_s);
                               return;
                           }
                           if (!write(ready)) { abortWriteFailure(ready.id); return; }
                       }
                       current.step = Step::PhoneWrite;
                       mtpWriter->publish(ready, std::move(orig), std::move(cand), std::move(record), std::move(onDone), std::move(onPhase), std::move(intent), std::move(onProgress));
                   }, /*needOriginal=*/false);
}

void Queue::requestStop(Stop s) {
    if (current.id.isEmpty()) return;
    if (current.stop == Stop::Cancel && (s == Stop::Pause || s == Stop::Disconnect)) return;
    current.stop = s;
    if (current.token) *current.token = true;
    if (const int i = index(current.id); i >= 0) stopSource(items[i]);
}
bool Queue::interrupted(Job j) {
    if (closing) return true;
    if (current.stop == Stop::None) return false;
    if (current.stop == Stop::Cancel && !(j.writePhase == 1 && j.isPhone())) {
        cleanup(j, true); j.asset = {}; j.original = {}; j.backup = {};
        j.mtpCheckpoint.reset(); j.mtpRollback = false;
        complete(std::move(j), State::Cancelled, u"已取消"_s);
    } else complete(std::move(j), State::Paused, current.stop == Stop::Disconnect ? u"设备已断开，重连后可继续"_s : u"已暂停"_s);
    return true;
}
void Queue::abortWriteFailure(const QString &id) {
    if (const int i = index(id); i >= 0 && items[i].state == State::Running) {
        items[i].state = State::Paused;
        items[i].detail = store.error.isEmpty() ? u"保存任务状态失败，已暂停"_s : store.error;
    }
    halted = true;
    end(id);
}
void Queue::complete(Job j, State state, QString detail) {
    if (state == State::NeedsReview || state == State::Paused || state == State::Failed) sessionVerified.remove(attemptKey(j));
    j.state = state; j.detail = std::move(detail);
    const auto id = j.id;
    if (!write(std::move(j))) { abortWriteFailure(id); return; }
    end(id);
}
bool Queue::cleanup(const Job &j, bool forceRemoveBackup) {
    if (j.attempt.isEmpty() || j.restore()) return true;
    const auto attDir = attemptPath(workspace(), j);
    const bool dropBackup = forceRemoveBackup || !j.keep || j.mode != OutputMode::PhoneReplace;
    bool ok = true;
    if (dropBackup) {
        if (QDir(runtime::fileApiPath(attDir)).exists() || runtime::isReparseLink(attDir))
            ok = runtime::removeDirectorySafe(attDir);
    } else {
        ok &= removeFile(assetPath(workspace(), j));
        QDir dir(runtime::fileApiPath(attDir));
        if (dir.exists() && !runtime::isReparseLink(attDir)) {
            for (const auto &info : dir.entryInfoList(QDir::Dirs | QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot)) {
                if (info.fileName().compare(u"source.bin"_s, Qt::CaseInsensitive) == 0) continue;
                const QString child = runtime::canonicalLocalPath(info.absoluteFilePath());
                if (info.isDir() && !runtime::isReparseLink(child)) ok &= runtime::removeDirectorySafe(child);
                else ok &= removeFile(child);
            }
        }
    }
    removeEmptyParents(attDir, QDir(workPath(workspace(), j)).filePath(u"jobs"_s));
    return ok;
}
qsizetype Queue::sweepOrphanAttempts() {
    if (!store.open()) return 0;
    qsizetype failed = 0;
    QSet<QString> referenced, corruptSet;
    const QStringList roots = allCacheRoots();
    const QString wsKey = runtime::canonicalLocalPath(workspace()).toLower();
    const QString curKey = runtime::canonicalLocalPath(newWorkDirectory()).toLower();
    for (const auto &cid : store.corruptIds) if (!cid.isEmpty()) corruptSet.insert(cid.toLower());
    for (const auto &j : items) {
        if (!j.attempt.isEmpty()) referenced.insert(QDir::cleanPath(attemptPath(workspace(), j)).toLower());
        if (j.restore() && !j.final())
            referenced.insert(QDir::cleanPath(QDir(workPath(workspace(), j)).filePath(u"jobs/"_s + j.backupJob + u'/' + j.backupAttempt)).toLower());
    }
    for (const auto &r : roots) {
        if (!runtime::driveOnline(r)) continue;
        const auto jobsRoot = QDir::cleanPath(QDir(r).filePath(u"jobs"_s));
        if (!localDirectory(jobsRoot) || runtime::isReparseLink(jobsRoot)) continue;
        const QDir rootDir(runtime::fileApiPath(jobsRoot));
        for (const auto &jobEntry : rootDir.entryList(QDir::Dirs | QDir::NoSymLinks | QDir::NoDotAndDotDot)) {
            if (corruptSet.contains(jobEntry.toLower())) continue;
            if (!isHexLen(jobEntry, 32)) continue;
            const auto jobDir = QDir(jobsRoot).filePath(jobEntry);
            if (runtime::isReparseLink(jobDir)) continue;
            const QDir jDir(runtime::fileApiPath(jobDir));
            for (const auto &attEntry : jDir.entryList(QDir::Dirs | QDir::NoSymLinks | QDir::NoDotAndDotDot)) {
                if (!isHexLen(attEntry, 32)) continue;
                const auto attDir = QDir(jobDir).filePath(attEntry);
                if (runtime::isReparseLink(attDir)) continue;
                if (!referenced.contains(QDir::cleanPath(attDir).toLower())) {
                    if (!runtime::removeDirectorySafe(attDir)) ++failed;
                }
            }
            QDir().rmdir(runtime::fileApiPath(jobDir));
        }
        const QString rKey = r.toLower();
        if (rKey != wsKey && rKey != curKey) QDir().rmdir(runtime::fileApiPath(jobsRoot));
    }
    return failed;
}
void Queue::end(const QString &id) {
    if (current.id == id) current = {};
    emit advanced(); emit changed();
    if (!halted && !closing) later();
}
void Queue::setProgress(Progress p) { current.last = std::move(p); emit advanced(); }
void Queue::reportPhase(const QString &id, const QString &phase) {
    if (id != current.id) return;
    current.ratePhase.clear();
    current.lastEmitMs = -1;
    current.window.clear();
    setProgress({id, phase, {}, {}, 0, 0, 0, {}, -1});
}
void Queue::reportBytes(const QString &id, const QString &phase, quint64 done, quint64 total) {
    if (id != current.id) return;
    const bool regressed = !current.window.isEmpty() && done < current.window.last().bytes;
    if (current.ratePhase != phase || !current.clock.isValid() || regressed) {
        current.ratePhase = phase;
        current.clock.restart();
        current.lastEmitMs = -1;
        current.window.clear();
        current.window.push_back({0, done});
    }
    const qint64 nowMs = current.clock.elapsed();
    if (current.window.isEmpty() || done > current.window.last().bytes || nowMs - current.window.last().ms >= 150)
        current.window.push_back({nowMs, done});
    while (current.window.size() > 2 && nowMs - current.window[1].ms > 4000)
        current.window.removeFirst();

    double speed = (!regressed && current.last.phase == phase && current.last.unit == u"B"_s) ? current.last.speed : 0.0;
    std::optional<double> eta = (!regressed && current.last.phase == phase && current.last.unit == u"B"_s) ? current.last.eta : std::nullopt;
    if (!current.window.isEmpty()) {
        const auto &base = current.window.first();
        const qint64 dtMs = nowMs - base.ms;
        if (dtMs >= 150) {
            if (done > base.bytes) {
                speed = double(done - base.bytes) * 1000.0 / double(dtMs);
                if (total > done && speed > 1.0) eta = double(total - done) / speed;
                else if (total > 0 && done >= total) eta = 0.0;
                else eta.reset();
            } else {
                speed = 0.0;
                eta.reset();
            }
        }
    }
    const bool firstEmit = current.lastEmitMs < 0;
    const bool finished = total > 0 && done >= total;
    const bool timeReady = !firstEmit && (nowMs - current.lastEmitMs >= 150);
    const bool pctChanged = total > 0 && current.last.total > 0 &&
        int((double(qMin(done, total)) / double(total)) * 100.0) !=
        int((qMin(current.last.done, current.last.total) / current.last.total) * 100.0);
    if (!firstEmit && !finished && !timeReady && !pctChanged) return;
    current.lastEmitMs = nowMs;
    setProgress({id, phase, {}, u"B"_s, double(done), double(total), speed, eta, -1});
}
CopyProgress Queue::meter(const Job &j, const QString &phase, qint64 bytes) {
    const QPointer<Queue> self(this);
    return [self, id = j.id, phase, total = quint64(qMax<qint64>(0, bytes))](qint64 done) {
        if (!self) return;
        QMetaObject::invokeMethod(self, [self, id, phase, total, done = quint64(qMax<qint64>(0, done))] {
            if (self) self->reportBytes(id, phase, done, total);
        }, Qt::QueuedConnection);
    };
}
}
