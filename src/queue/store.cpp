#include "queue/store.h"
#include "device/protocol.h"
#include "runtime/local_path.h"
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>
#include <sqlite3.h>

namespace phoneshrink::queue {
namespace {
using namespace Qt::StringLiterals;
QString b64(QByteArrayView b) { return QString::fromLatin1(b.toByteArray().toBase64()); }
QByteArray unb64(const QJsonValue &v) { return QByteArray::fromBase64(v.toString().toLatin1()); }
bool idValid(const QString &s) { static const QRegularExpression re(QStringLiteral("^[0-9a-f]{32}$")); return re.match(s).hasMatch(); }
QString modeId(OutputMode m) { return m == OutputMode::PhoneCopy ? u"phone_copy"_s : m == OutputMode::PhoneReplace ? u"phone_replace"_s : u"computer"_s; }
std::optional<OutputMode> parseMode(const QString &s) {
    if (s == u"computer") return OutputMode::Computer;
    if (s == u"phone_copy") return OutputMode::PhoneCopy;
    if (s == u"phone_replace") return OutputMode::PhoneReplace;
    return {};
}
QJsonObject mtpSnapshotJson(const MtpSnapshot &s) {
    QJsonObject out{{u"volume"_s, s.object.volumePuid}, {u"parent"_s, s.object.parentPuid}, {u"wpdPuid"_s, s.object.wpdPuid},
                    {u"nativePuid"_s, QString::fromLatin1(s.object.nativePuid.toHex())}, {u"name"_s, s.originalName},
                    {u"bytes"_s, QString::number(s.bytes)}, {u"modified"_s, s.modified}, {u"format"_s, s.format}};
    if (!s.object.nativeParentPuid.isEmpty()) out[u"nativeParentPuid"_s] = QString::fromLatin1(s.object.nativeParentPuid.toHex());
    return out;
}
std::optional<MtpSnapshot> readMtpSnapshot(const QJsonObject &o) {
    const auto hex = o[u"nativePuid"_s].toString().toLatin1(), parentHex = o[u"nativeParentPuid"_s].toString().toLatin1();
    const auto puid = QByteArray::fromHex(hex), parent = QByteArray::fromHex(parentHex);
    if ((!hex.isEmpty() && (!MtpObjectKey::validPuid(puid) || puid.toHex() != hex)) ||
        (!parentHex.isEmpty() && (!MtpObjectKey::validPuid(parent) || parent.toHex() != parentHex))) return {};
    bool ok = false;
    const auto size = o[u"bytes"_s].toString().toULongLong(&ok);
    MtpSnapshot s{{o[u"volume"_s].toString(), o[u"parent"_s].toString(), o[u"wpdPuid"_s].toString(), puid, parent},
                  o[u"name"_s].toString(), o[u"modified"_s].toString(), o[u"format"_s].toString(), size};
    return ok && s.valid() ? std::optional{std::move(s)} : std::nullopt;
}
image::Format photoId(const QString &name) {
    using F = image::Format;
    if (name == u"JPEG") return F::Jpeg;
    if (name == u"PNG") return F::Png;
    if (name == u"WebP") return F::WebP;
    if (name == u"TIFF") return F::Tiff;
    if (name == u"BMP") return F::Bmp;
    if (name == u"HEIF") return F::Heif;
    if (name == u"AVIF") return F::Avif;
    if (name == u"DNG / RAW") return F::Raw;
    return F::Unknown;
}
} // namespace

QString modeText(OutputMode m) { return m == OutputMode::Computer ? u"保存到电脑"_s : m == OutputMode::PhoneCopy ? u"保存副本到手机原目录"_s : u"替换手机原件"_s; }

bool Job::canSaveInstead() const {
    if (!isPhone() || writePhase || draft || restore() || attempt.isEmpty() || !asset.valid()) return false;
    if (state != State::NeedsReview && state != State::Paused && state != State::Failed) return false;
    return isImage() ? verifiedImageReport(*this) : (report[u"mediaValid"_s].toBool() && report[u"outputBytes"_s].toInteger() == asset.bytes);
}

QJsonObject Job::json() const {
    QJsonObject data{{u"version"_s, 5}, {u"kind"_s, isImage() ? u"image"_s : u"video"_s},
                     {u"origin"_s, mtp ? u"mtp"_s : u"adb"_s}, {u"mode"_s, modeId(mode)},
                     {u"id"_s, id}, {u"attempt"_s, attempt}, {u"target"_s, target}, {u"detail"_s, detail},
                     {u"backupJob"_s, backupJob}, {u"backupAttempt"_s, backupAttempt},
                     {u"state"_s, int(state)}, {u"draft"_s, draft}, {u"runs"_s, runs}, {u"created"_s, created},
                     {u"keep"_s, keep}, {u"previewBeforeWrite"_s, previewBeforeWrite},
                     {u"approvedReview"_s, approvedReview}, {u"writePhase"_s, writePhase},
                     {u"plan"_s, plan}, {u"report"_s, report},
                     {u"asset"_s, asset.json()}, {u"backup"_s, backup.json()}, {u"original"_s, original.json()}};
    if (!workDirectory.isEmpty()) data[u"workDirectory"_s] = workDirectory;
    if (!sourceFolder.isEmpty()) data[u"sourceFolder"_s] = sourceFolder;
    if (galleryRefresh != GalleryRefresh::NotAttempted) data[u"galleryRefresh"_s] = int(galleryRefresh);
    if (phoneTarget)
        data[u"phoneTarget"_s] = QJsonObject{{u"name"_s, phoneTarget->name}, {u"anchor"_s, QString::fromLatin1(phoneTarget->anchor)},
                                             {u"receipt"_s, phoneTarget->receipt}, {u"retire"_s, phoneTarget->retireSource}};
    if (adbResult) {
        QJsonObject ar{{u"dev"_s, QString::number(adbResult->dev)}, {u"inode"_s, QString::number(adbResult->inode)},
                       {u"mtime"_s, adbResult->mtimeSeconds}, {u"text"_s, b64(adbResult->mtimeText)}};
        if (!adbResult->path.isEmpty() && adbResult->path != source.path) ar[u"path"_s] = b64(adbResult->path);
        if (adbResult->bytes && adbResult->bytes != quint64(asset.bytes)) ar[u"bytes"_s] = QString::number(adbResult->bytes);
        data[u"adbResult"_s] = ar;
    }
    if (mtp) {
        const auto &k = mtp->device.key;
        data[u"device"_s] = QJsonObject{{u"usbSerial"_s, k.usbSerial}, {u"pnpInstance"_s, k.pnpInstance}, {u"model"_s, k.model}};
        data[u"source"_s] = mtpSnapshotJson(mtp->file);
        if (mtpCheckpoint) {
            const auto &cp = *mtpCheckpoint;
            QJsonObject pt{{u"observed"_s, mtpSnapshotJson(cp.observed)}, {u"verifiedPrefix"_s, QString::number(cp.verifiedPrefix)},
                           {u"kind"_s, int(cp.kind)}, {u"previousCandidatePrefix"_s, QString::number(cp.previousCandidatePrefix)}};
            if (cp.pendingThrough) pt[u"pendingThrough"_s] = QString::number(cp.pendingThrough);
            if (cp.truncatePending) pt[u"truncatePending"_s] = true;
            data[u"mtpCheckpoint"_s] = pt;
        }
        if (mtpResult) data[u"mtpResult"_s] = mtpSnapshotJson(*mtpResult);
        if (mtpRollback) data[u"mtpRollback"_s] = true;
    } else {
        data[u"device"_s] = QJsonObject{{u"session"_s, device.sessionId}, {u"serial"_s, b64(device.serial)},
                                        {u"transport"_s, QString::number(device.transportId)}, {u"model"_s, device.model}};
        data[u"source"_s] = QJsonObject{{u"root"_s, b64(source.root)}, {u"path"_s, b64(source.path)},
                                        {u"bytes"_s, QString::number(source.bytes)}, {u"dev"_s, QString::number(source.dev)},
                                        {u"inode"_s, QString::number(source.inode)}, {u"mtime"_s, source.mtimeSeconds},
                                        {u"text"_s, b64(source.mtimeText)}};
    }
    if (!isImage()) data[u"settings"_s] = settings.toJson();
    return data;
}

std::optional<Job> Job::read(const QByteArray &raw) {
    QJsonParseError err{};
    const auto doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) return {};
    const auto o = doc.object();
    const auto kindStr = o[u"kind"_s].toString(), originStr = o[u"origin"_s].toString();
    const auto parsedMode = parseMode(o[u"mode"_s].toString());
    if (o[u"version"_s].toInt() != 5 || (kindStr != u"video" && kindStr != u"image") ||
        (originStr != u"adb" && originStr != u"mtp") || !parsedMode) return {};

    Job j;
    j.kind = kindStr == u"image" ? MediaKind::Image : MediaKind::Video;
    j.mode = *parsedMode;
    j.id = o[u"id"_s].toString(); j.attempt = o[u"attempt"_s].toString();
    j.target = o[u"target"_s].toString(); j.detail = o[u"detail"_s].toString();
    j.backupJob = o[u"backupJob"_s].toString(); j.backupAttempt = o[u"backupAttempt"_s].toString();
    j.workDirectory = o[u"workDirectory"_s].toString(); j.sourceFolder = o[u"sourceFolder"_s].toString();
    const int st = o[u"state"_s].toInt(-1);
    if (!idValid(j.id) || (!j.attempt.isEmpty() && !idValid(j.attempt)) ||
        (j.restore() && (!idValid(j.backupJob) || !idValid(j.backupAttempt))) ||
        st < 0 || st > int(State::Cancelled) || (!j.workDirectory.isEmpty() && !validWorkPath(j.workDirectory))) return {};
    j.state = State(st); j.draft = o[u"draft"_s].toBool(); j.runs = o[u"runs"_s].toInt();
    j.created = o[u"created"_s].toInteger(); j.keep = o[u"keep"_s].toBool();
    j.previewBeforeWrite = o[u"previewBeforeWrite"_s].toBool(); j.approvedReview = o[u"approvedReview"_s].toBool();
    j.writePhase = qBound(0, o[u"writePhase"_s].toInt(), 2);
    j.plan = o[u"plan"_s].toObject(); j.report = o[u"report"_s].toObject();
    j.asset = Stamp::read(o[u"asset"_s].toObject()); j.backup = Stamp::read(o[u"backup"_s].toObject());
    j.original = Stamp::read(o[u"original"_s].toObject());
    if (const int gr = o[u"galleryRefresh"_s].toInt(0); gr >= 0 && gr <= int(GalleryRefresh::RequestFailed))
        j.galleryRefresh = GalleryRefresh(gr);
    if (!j.isImage()) {
        const auto s = media::Settings::fromJson(o[u"settings"_s].toObject());
        if (!s) return {};
        j.settings = *s;
    }
    if (o[u"phoneTarget"_s].isObject()) {
        const auto p = o[u"phoneTarget"_s].toObject();
        j.phoneTarget = PhoneTarget{p[u"name"_s].toString(), p[u"anchor"_s].toString().toLatin1(), p[u"receipt"_s].toObject(), p[u"retire"_s].toBool()};
    }
    const auto d = o[u"device"_s].toObject(), f = o[u"source"_s].toObject();
    if (originStr == u"mtp") {
        const MtpDeviceKey key{d[u"usbSerial"_s].toString(), d[u"pnpInstance"_s].toString(), d[u"model"_s].toString()};
        const auto snap = readMtpSnapshot(f);
        if (!key.valid() || !snap) return {};
        j.mtp = MtpOrigin{{key, {}, Connection::Unavailable}, *snap};
        j.mtpRollback = o[u"mtpRollback"_s].toBool();
        if (o[u"mtpCheckpoint"_s].isObject() && j.writePhase == 1) {
            const auto cp = o[u"mtpCheckpoint"_s].toObject();
            const auto seen = readMtpSnapshot(cp[u"observed"_s].toObject());
            const int kind = cp[u"kind"_s].toInt(-1);
            if (!seen || kind < 0 || kind > int(MtpCheckpointKind::Restored)) return {};
            const MtpCheckpoint pt{*seen, cp[u"verifiedPrefix"_s].toString().toULongLong(), MtpCheckpointKind(kind),
                                   cp[u"previousCandidatePrefix"_s].toString().toULongLong(),
                                   cp[u"pendingThrough"_s].toString().toULongLong(), cp[u"truncatePending"_s].toBool()};
            if (!validMtpCheckpoint(j, pt)) return {};
            j.mtpCheckpoint = pt;
        }
        if (o[u"mtpResult"_s].isObject()) {
            const auto res = readMtpSnapshot(o[u"mtpResult"_s].toObject());
            if (!res) return {};
            j.mtpResult = *res;
        }
    } else {
        j.device = {d[u"session"_s].toString(), unb64(d[u"serial"_s]), d[u"transport"_s].toString().toULongLong(), Connection::Ready, d[u"model"_s].toString()};
        j.source = {unb64(f[u"root"_s]), unb64(f[u"path"_s]), f[u"bytes"_s].toString().toULongLong(), f[u"dev"_s].toString().toULongLong(),
                    f[u"inode"_s].toString().toULongLong(), f[u"mtime"_s].toInteger(), unb64(f[u"text"_s]), false};
        if (!inRoot(j.source.path, j.source.root)) return {};
    }
    if (o[u"adbResult"_s].isObject()) {
        const auto r = o[u"adbResult"_s].toObject();
        auto obs = j.source;
        if (r.contains(u"path"_s)) {
            const auto p = unb64(r[u"path"_s]);
            if (!p.isEmpty() && inRoot(p, obs.root)) obs.path = p;
        }
        bool bytesOk = false;
        const auto savedBytes = r.contains(u"bytes"_s) ? r[u"bytes"_s].toString().toULongLong(&bytesOk) : 0;
        obs.bytes = bytesOk && savedBytes ? savedBytes : quint64(j.asset.bytes);
        obs.dev = r[u"dev"_s].toString().toULongLong(); obs.inode = r[u"inode"_s].toString().toULongLong();
        obs.mtimeSeconds = r[u"mtime"_s].toInteger(); obs.mtimeText = unb64(r[u"text"_s]);
        if (obs.dev && obs.inode) j.adbResult = obs;
    }
    return (j.isPhone() && j.restore()) ? std::nullopt : std::optional{std::move(j)};
}

bool validMtpCheckpoint(const Job &j, const MtpCheckpoint &cp) {
    if (!j.mtp || j.mode != OutputMode::PhoneReplace || j.phoneTarget || j.writePhase != 1 ||
        !j.original.valid() || !j.asset.valid() || !cp.observed.valid() || !cp.observed.sameLocation(j.mtp->file) ||
        (!cp.verifiedPrefix && !cp.pendingThrough)) return false;
    const auto orig = quint64(j.original.bytes), cand = quint64(j.asset.bytes);
    const auto desired = cp.kind == MtpCheckpointKind::Replacing ? cand : orig;
    if (cp.pendingThrough && (cp.truncatePending || cp.pendingThrough <= cp.verifiedPrefix || cp.pendingThrough > desired)) return false;
    if (cp.truncatePending && (cp.kind != MtpCheckpointKind::Replacing || cp.verifiedPrefix != cand)) return false;
    switch (cp.kind) {
    case MtpCheckpointKind::Replacing: return !cp.previousCandidatePrefix && cp.verifiedPrefix <= cand && cp.observed.bytes == orig;
    case MtpCheckpointKind::RestoringCandidate: return !cp.previousCandidatePrefix && cp.verifiedPrefix <= orig && cp.observed.bytes == qMax(cand, cp.verifiedPrefix);
    case MtpCheckpointKind::RestoringPartial: return cp.previousCandidatePrefix > 0 && cp.previousCandidatePrefix <= cand && cp.verifiedPrefix <= orig && cp.observed.bytes == orig;
    case MtpCheckpointKind::Installed: return !cp.armed() && !cp.previousCandidatePrefix && cp.verifiedPrefix == cand && cp.observed.bytes == cand;
    case MtpCheckpointKind::Restored: return !cp.armed() && !cp.previousCandidatePrefix && cp.verifiedPrefix == orig && cp.observed.bytes == orig;
    }
    return false;
}

bool validMtpResult(const Job &j, const MtpSnapshot &saved, bool restored) {
    return j.mtp && j.mode == OutputMode::PhoneReplace && !j.phoneTarget && j.writePhase &&
           j.asset.valid() && j.original.valid() && saved.valid() && saved.sameLocation(j.mtp->file) &&
           saved.bytes == quint64(restored ? j.original.bytes : j.asset.bytes);
}

QString stateText(const Job &j) {
    switch (j.state) {
    case State::Queued: return j.draft ? u"待开始"_s : u"等待执行"_s;
    case State::Running: return u"处理中"_s;
    case State::Paused: return u"已暂停"_s;
    case State::NeedsReview: return j.previewBeforeWrite ? u"待确认写回"_s : u"待处理"_s;
    case State::Completed: return j.restore() ? u"已还原至电脑"_s : j.mode == OutputMode::Computer ? u"已保存到电脑"_s : j.mode == OutputMode::PhoneCopy ? u"已保存手机副本"_s : u"已替换"_s;
    case State::Skipped: return (!j.isImage() || j.report[u"code"_s].toString() == u"no_savings") ? u"节省不足，原件未动"_s : u"已跳过"_s;
    case State::Failed: return u"失败"_s;
    case State::Cancelled: return u"已取消"_s;
    }
    return {};
}

QString workPath(const QString &root, const Job &j) { return j.workDirectory.isEmpty() ? root : j.workDirectory; }
QString attemptPath(const QString &root, const Job &j) { return j.attempt.isEmpty() ? QString{} : QDir(workPath(root, j)).filePath(u"jobs/"_s + j.id + u'/' + j.attempt); }
QString inputPath(const QString &root, const Job &j) { const auto dir = attemptPath(root, j); return dir.isEmpty() ? QString{} : dir + u"/source.bin"_s; }
QString assetPath(const QString &root, const Job &j) {
    if (j.restore()) return QDir(workPath(root, j)).filePath(u"jobs/"_s + j.backupJob + u'/' + j.backupAttempt + u"/source.bin"_s);
    const auto dir = attemptPath(root, j);
    if (dir.isEmpty()) return {};
    if (!j.isImage()) return dir + u"/verified.mp4"_s;
    switch (imageOutputFormat(j)) {
    case image::Format::Jpeg: return dir + u"/verified.jpg"_s;
    case image::Format::Png: return dir + u"/verified.png"_s;
    case image::Format::WebP: return dir + u"/verified.webp"_s;
    case image::Format::Tiff: return dir + u"/verified.tiff"_s;
    default: return {};
    }
}

image::Format imageFormat(const QByteArray &path) {
    const auto dot = path.lastIndexOf('.');
    if (dot <= qMax(path.lastIndexOf('/'), path.lastIndexOf('\\'))) return image::Format::Unknown;
    const auto ext = path.mid(dot + 1).toLower();
    return (ext == "jpg" || ext == "jpeg" || ext == "jpe") ? image::Format::Jpeg : ext == "png" ? image::Format::Png : image::Format::Unknown;
}
image::Format imagePathFormat(const QByteArray &path) {
    const auto dot = path.lastIndexOf('.');
    if (dot <= qMax(path.lastIndexOf('/'), path.lastIndexOf('\\')) + 1) return image::Format::Unknown;
    const auto ext = path.mid(dot + 1).toLower();
    if (ext == "jpg" || ext == "jpeg" || ext == "jpe") return image::Format::Jpeg;
    if (ext == "png") return image::Format::Png;
    if (ext == "webp") return image::Format::WebP;
    return (ext == "tif" || ext == "tiff") ? image::Format::Tiff : image::Format::Unknown;
}
bool advancedPhotoPlan(const Job &j) { return j.isImage() && j.plan[u"ruleVersion"_s].toInt() == 3; }
bool extendedPhotoPlan(const Job &j) { return advancedPhotoPlan(j) || (j.isImage() && j.plan[u"ruleVersion"_s].toInt() == 2); }
image::Format imageSourceFormat(const Job &j) { return extendedPhotoPlan(j) ? photoId(j.plan[u"format"_s].toString()) : imageFormat(j.inputName()); }
image::Format imageOutputFormat(const Job &j) { return extendedPhotoPlan(j) ? photoId(j.plan[u"output"_s].toString()) : imageFormat(j.inputName()); }
QString imageExtension(const Job &j) {
    if (!extendedPhotoPlan(j)) return u"."_s + QString::fromUtf8(j.inputName()).section(u'.', -1);
    switch (imageOutputFormat(j)) {
    case image::Format::Jpeg: return u".jpg"_s;
    case image::Format::Png: return u".png"_s;
    case image::Format::Tiff: return u".tiff"_s;
    case image::Format::WebP: return u".webp"_s;
    default: return {};
    }
}
bool imageTargetMatchesOutput(const Job &j, const QString &path) {
    const auto expected = imageOutputFormat(j);
    return j.isImage() && !j.restore() && expected != image::Format::Unknown && imagePathFormat(path.toUtf8()) == expected;
}
bool needsNewPhoneName(const Job &j) {
    if (!j.isImage()) return !j.inputName().toLower().endsWith(".mp4");
    const auto out = imageOutputFormat(j);
    return out == image::Format::Unknown || imagePathFormat(j.inputName()) != out;
}
bool verifiedImageReport(const Job &j) {
    const auto bytes = j.report[u"outputBytes"_s].toInteger();
    const bool sameFormatReplace = j.mode == OutputMode::PhoneReplace && !needsNewPhoneName(j);
    return j.isImage() && j.report[u"status"_s].toString() == u"Verified" && j.report[u"code"_s].toString() == u"verified" &&
           bytes > 0 && (!sameFormatReplace || bytes < qint64(j.inputBytes())) &&
           j.report[u"width"_s].toInt() > 0 && j.report[u"height"_s].toInt() > 0;
}
bool imageCommitRecord(const Job &j) {
    return j.isPhone() && !j.restore() && !j.attempt.isEmpty() && j.inputBytes() <= imageInputMax &&
           verifiedImageReport(j) && j.asset.valid() && j.original.valid() &&
           j.asset.bytes == j.report[u"outputBytes"_s].toInteger() &&
           j.original.bytes == qint64(j.inputBytes()) && j.asset.digest != j.original.digest;
}
QString phoneExtension(const Job &j) { return j.isImage() ? imageExtension(j) : u".mp4"_s; }
bool validWriteAnchor(const QByteArray &anchor) { static const QRegularExpression spec(QStringLiteral("^[1-9][0-9]{0,19}:[1-9][0-9]{0,19}$")); return spec.match(QString::fromLatin1(anchor)).hasMatch(); }
QJsonObject phoneObjectReceipt(const MtpSnapshot &s) { return mtpSnapshotJson(s); }
std::optional<MtpSnapshot> fromPhoneObjectReceipt(const QJsonObject &o) { return o.isEmpty() ? std::nullopt : readMtpSnapshot(o); }

bool validPhoneTarget(const Job &j) {
    if (!j.isPhone() || !j.phoneTarget || j.restore()) return false;
    const auto &t = *j.phoneTarget;
    const auto ext = phoneExtension(j), leaf = QString::fromUtf8(j.inputName()).section(u'/', -1);
    if (ext.isEmpty() || t.name.isEmpty() || t.name.size() > 160 || t.name.contains(u'/') || t.name.contains(u'\\') ||
        t.name.contains(u'\0') || t.name.compare(leaf, Qt::CaseInsensitive) == 0 ||
        !t.name.endsWith(ext, Qt::CaseInsensitive) || t.name != safeName(t.name, u"file"_s, false)) return false;
    if (j.mtp) {
        if (t.retireSource || !t.anchor.isEmpty()) return false;
        if (!t.receipt.isEmpty()) {
            const auto seen = fromPhoneObjectReceipt(t.receipt);
            if (!seen || !seen->object.sameParent(j.mtp->file.object) ||
                seen->originalName.compare(t.name, Qt::CaseInsensitive) != 0 ||
                (j.asset.valid() && seen->bytes != quint64(j.asset.bytes))) return false;
        }
        return true;
    }
    return t.anchor.isEmpty() || validWriteAnchor(t.anchor);
}

Store::Store(QString folder) : root(std::move(folder)) {
    const auto parent = QFileInfo(root).absolutePath();
    if (!localDirectory(parent) || (presence(root) == Presence::Missing && !QDir().mkpath(runtime::fileApiPath(root))) ||
        !localDirectory(root) || !QDir().mkpath(runtime::fileApiPath(root + u"/jobs"_s)) || !localDirectory(root + u"/jobs"_s)) {
        error = u"队列工作目录不可用，请检查路径与写入权限"_s; return;
    }
    lock = std::make_unique<QLockFile>(runtime::fileApiPath(root + u"/queue.lock"_s));
    lock->setStaleLockTime(30000);
    if (!lock->tryLock()) { error = u"无法锁定队列；请关闭另一个正在使用此队列的窗口"_s; return; }
    const auto sqlitePath = runtime::fileApiPath(root + u"/queue.sqlite-wal"_s).chopped(4);
    if (sqlite3_open_v2(sqlitePath.toUtf8().constData(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK ||
        sqlite3_busy_timeout(db, 5000) != SQLITE_OK) { fail(true); return; }
    if (!exec("PRAGMA temp_store=MEMORY; PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;"
              "CREATE TABLE IF NOT EXISTS jobs(id TEXT PRIMARY KEY, payload BLOB NOT NULL);", true)) return;
    healthy = true;
}
Store::~Store() { if (db) sqlite3_close(db); }
void Store::fail(bool fatal) {
    const int rc = db ? sqlite3_errcode(db) : SQLITE_CANTOPEN;
    const bool corrupt = rc == SQLITE_CORRUPT || rc == SQLITE_NOTADB || rc == SQLITE_CANTOPEN ||
                         rc == SQLITE_FORMAT || rc == SQLITE_PROTOCOL || rc == SQLITE_AUTH;
    if (fatal || corrupt) healthy = false;
    error = u"无法读写队列 SQLite："_s + QString::fromUtf8(db ? sqlite3_errmsg(db) : "无法打开");
}
bool Store::exec(const char *sql, bool fatalOnError) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK) return true;
    fail(fatalOnError);
    return false;
}

bool Store::write(const QList<Job> &jobs) {
    if (!open() || !exec("BEGIN IMMEDIATE")) return false;
    sqlite3_stmt *stmt = nullptr;
    bool ok = sqlite3_prepare_v2(db, "INSERT INTO jobs VALUES(?,?) ON CONFLICT(id) DO UPDATE SET payload=excluded.payload", -1, &stmt, nullptr) == SQLITE_OK;
    for (const auto &job : jobs) {
        if (!ok) break;
        const auto id = job.id.toUtf8(), data = QJsonDocument(job.json()).toJson(QJsonDocument::Compact);
        ok = sqlite3_bind_text(stmt, 1, id.constData(), int(id.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
             sqlite3_bind_blob(stmt, 2, data.constData(), int(data.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
             sqlite3_step(stmt) == SQLITE_DONE && sqlite3_reset(stmt) == SQLITE_OK;
    }
    if (!ok) fail();
    sqlite3_finalize(stmt);
    if (ok && exec("COMMIT")) { error.clear(); sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr); return true; }
    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
}

bool Store::remove(const QString &id) { return removeMany({id}); }
bool Store::removeMany(const QStringList &ids) {
    if (!open() || ids.isEmpty()) return open();
    if (!exec("BEGIN IMMEDIATE")) return false;
    sqlite3_stmt *stmt = nullptr;
    bool ok = sqlite3_prepare_v2(db, "DELETE FROM jobs WHERE id=?", -1, &stmt, nullptr) == SQLITE_OK;
    for (const auto &id : ids) {
        if (!ok) break;
        const auto utf8 = id.toUtf8();
        ok = sqlite3_bind_text(stmt, 1, utf8.constData(), int(utf8.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
             sqlite3_step(stmt) == SQLITE_DONE && sqlite3_reset(stmt) == SQLITE_OK;
    }
    if (!ok) fail();
    sqlite3_finalize(stmt);
    if (ok && exec("COMMIT")) { error.clear(); sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr); return true; }
    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
}

QList<Job> Store::load() {
    QList<Job> jobs; corruptIds.clear();
    if (!open()) return jobs;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id,payload FROM jobs ORDER BY rowid", -1, &stmt, nullptr) != SQLITE_OK) { fail(true); return {}; }
    int step = SQLITE_OK;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        const auto id = QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
        const QByteArray raw(static_cast<const char *>(sqlite3_column_blob(stmt, 1)), sqlite3_column_bytes(stmt, 1));
        if (auto job = Job::read(raw); job && id == job->id) jobs << std::move(*job);
        else { qWarning("Store::load: skipping malformed queue row '%s'", qPrintable(id)); corruptIds << id; }
    }
    if (step != SQLITE_DONE) fail(true);
    sqlite3_finalize(stmt);
    return open() ? jobs : QList<Job>{};
}
}
