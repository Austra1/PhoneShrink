#include "queue/files.h"
#include "runtime/local_path.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTemporaryFile>
#include <QTextBoundaryFinder>
#include <QUuid>
#include <cmath>
#include <vector>
#include <windows.h>

namespace phoneshrink::queue {
namespace {
using runtime::fileApiPath;
constexpr qint64 Block = 1024 * 1024;
LPCWSTR wide(const QString &p) { return reinterpret_cast<LPCWSTR>(p.utf16()); }
bool absent(DWORD e) { return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND; }
FILETIME nativeTime(quint64 ticks) { return {DWORD(ticks), DWORD(ticks >> 32)}; }

struct WinHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    WinHandle(const QString &path, DWORD access, DWORD share = FILE_SHARE_READ, DWORD create = OPEN_EXISTING)
        : h(CreateFileW(wide(fileApiPath(path)), access, share, nullptr, create, FILE_FLAG_SEQUENTIAL_SCAN, nullptr)) {}
    ~WinHandle() { close(); }
    WinHandle(const WinHandle &) = delete;
    bool open() const { return h != INVALID_HANDLE_VALUE; }
    void close() { if (open()) { CloseHandle(h); h = INVALID_HANDLE_VALUE; } }
    qint64 size() const { LARGE_INTEGER s{}; return open() && GetFileSizeEx(h, &s) ? qint64(s.QuadPart) : -1; }
};

Stamp hashHandle(HANDLE h, qint64 bytes, const media::Cancel &cancel, const CopyProgress &progress = {}) {
    if (bytes <= 0 || cancel) return {};
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    const qint64 step = qBound<qint64>(64 * 1024, bytes / 16, 8 * Block);
    QByteArray buf(int(qMin<qint64>(Block, step)), Qt::Uninitialized);
    qint64 done = 0;
    while (done < bytes && !cancel) {
        DWORD n = 0;
        if (!ReadFile(h, buf.data(), DWORD(qMin<qint64>(buf.size(), bytes - done)), &n, nullptr) || !n) return {};
        hash.addData(QByteArrayView(buf.constData(), qsizetype(n)));
        done += n;
        if (progress && (done == bytes || done / step != (done - n) / step)) progress(done);
    }
    return (!cancel && done == bytes) ? Stamp{bytes, hash.result()} : Stamp{};
}
bool transientMoveError(DWORD err) {
    return err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED || err == ERROR_LOCK_VIOLATION;
}
bool moveFileWithRetry(const QString &from, const QString &to, DWORD flags,
                       const media::Cancel *cancel, DWORD *lastErr = nullptr) {
    const auto srcW = fileApiPath(from), dstW = fileApiPath(to);
    static constexpr DWORD kBackoffMs[] = {30, 60, 120, 200, 300};
    for (int attempt = 0; attempt <= 5; ++attempt) {
        if (cancel && *cancel) { if (lastErr) *lastErr = ERROR_CANCELLED; return false; }
        if (MoveFileExW(wide(srcW), wide(dstW), flags) != FALSE) return true;
        const DWORD err = GetLastError();
        if (lastErr) *lastErr = err;
        if (attempt == 5 || !transientMoveError(err)) return false;
        const DWORD delay = kBackoffMs[attempt];
        for (DWORD slept = 0; slept < delay; slept += 15) {
            if (cancel && *cancel) { if (lastErr) *lastErr = ERROR_CANCELLED; return false; }
            Sleep(qMin<DWORD>(15, delay - slept));
        }
    }
    return false;
}
bool isFat32Volume(const QString &dirPath) {
    const auto apiDir = fileApiPath(dirPath);
    std::vector<wchar_t> rootBuf(size_t(qMax<qsizetype>(MAX_PATH, apiDir.size() + 16)), L'\0');
    if (!GetVolumePathNameW(wide(apiDir), rootBuf.data(), DWORD(rootBuf.size()))) return false;
    wchar_t fsName[64]{};
    if (!GetVolumeInformationW(rootBuf.data(), nullptr, 0, nullptr, nullptr, nullptr, fsName, _countof(fsName))) return false;
    const auto fs = QString::fromWCharArray(fsName);
    return fs.compare(QStringLiteral("FAT32"), Qt::CaseInsensitive) == 0 ||
           fs.compare(QStringLiteral("FAT"), Qt::CaseInsensitive) == 0;
}
} // namespace

QJsonObject Stamp::json() const { return {{QStringLiteral("bytes"), bytes}, {QStringLiteral("sha256"), QString::fromLatin1(digest.toHex())}}; }
Stamp Stamp::read(const QJsonObject &o) { return {o[QStringLiteral("bytes")].toInteger(), QByteArray::fromHex(o[QStringLiteral("sha256")].toString().toLatin1())}; }
QString freshId() { return QUuid::createUuid().toString(QUuid::Id128); }
QString newExportPart(const QString &target) { return QDir(QFileInfo(target).absolutePath()).filePath(QStringLiteral(".phoneshrink-") + freshId() + QStringLiteral(".part")); }
bool localDirectory(const QString &path) { return runtime::plainDirectory(path); }
bool validWorkPath(const QString &p) {
    static const QRegularExpression absRoot(QStringLiteral("^(?:[A-Za-z]:/.+|//[^/]+/[^/]+/.+)"));
    return p.size() <= 140 && absRoot.match(p).hasMatch() && QDir::cleanPath(p) == p && !p.contains(u'\\') && !p.contains(QChar(0));
}
QString validateWorkDirectory(const QString &path, const QString &defaultWorkspace,
                              const QString &defaultRuntimeDir, const QStringList &knownRoots) {
    if (path.trimmed().isEmpty()) return {};
    const QString clean = runtime::canonicalLocalPath(path);
    const QString defWs = runtime::canonicalLocalPath(defaultWorkspace);
    const QString defRt = runtime::canonicalLocalPath(defaultRuntimeDir);
    if ((!defWs.isEmpty() && clean.compare(defWs, Qt::CaseInsensitive) == 0) ||
        (!defRt.isEmpty() && clean.compare(defRt, Qt::CaseInsensitive) == 0)) {
        return writableLocalDirectory(clean) ? QString{} : QStringLiteral("默认缓存目录不可写，请检查磁盘权限。");
    }
    if (clean.isEmpty() || !QDir::isAbsolutePath(clean) || clean.contains(QChar(0)))
        return QStringLiteral("所选缓存目录路径格式无效，请选择本机磁盘上的文件夹。");
    if (QDir(clean).isRoot())
        return QStringLiteral("不能直接选择盘符根目录作为缓存目录，请新建或选择一个子文件夹（如 D:\\PhoneShrinkCache）。");
    if (clean.startsWith(QStringLiteral("//")) && clean.sliced(2).split(u'/', Qt::SkipEmptyParts).size() <= 2)
        return QStringLiteral("不能直接选择网络共享根目录作为缓存目录，请新建或选择一个空子文件夹（如 \\\\server\\share\\PhoneShrinkCache）。");
    if (!validWorkPath(clean)) {
        if (clean.size() > 140)
            return QStringLiteral("所选缓存目录路径过长（不能超过 140 个字符，需为缩略图和任务缓存预留安全路径余量），请选择更短的路径。");
        return QStringLiteral("所选缓存目录路径格式无效，请选择本机磁盘上的普通文件夹。");
    }
    const auto isSameOrUnder = [](const QString &cand, const QString &base) {
        const QString c = runtime::canonicalLocalPath(cand);
        const QString b = runtime::canonicalLocalPath(base);
        if (c.isEmpty() || b.isEmpty()) return false;
        if (c.compare(b, Qt::CaseInsensitive) == 0) return true;
        const QString prefix = b.endsWith(u'/') ? b : (b + u'/');
        return c.startsWith(prefix, Qt::CaseInsensitive);
    };
    const auto nestingMsg = QStringLiteral("不能选择已有缓存目录下的 jobs 或 thumbs-v1 子目录，以免造成目录套娃；请选择独立文件夹。");
    const QString leaf = QFileInfo(clean).fileName();
    if (leaf.compare(QStringLiteral("jobs"), Qt::CaseInsensitive) == 0 ||
        leaf.compare(QStringLiteral("thumbs-v1"), Qt::CaseInsensitive) == 0) {
        return nestingMsg;
    }
    const auto segments = clean.split(u'/', Qt::SkipEmptyParts);
    for (const auto &seg : segments) {
        if (seg.compare(QStringLiteral("thumbs-v1"), Qt::CaseInsensitive) == 0) return nestingMsg;
    }
    QString probe = clean;
    while (!probe.isEmpty()) {
        const QFileInfo fi(probe);
        if (fi.fileName().compare(QStringLiteral("jobs"), Qt::CaseInsensitive) == 0) {
            const QString parent = runtime::canonicalLocalPath(fi.absolutePath());
            if (!parent.isEmpty() &&
                (QFileInfo::exists(fileApiPath(parent + QStringLiteral("/queue.sqlite"))) ||
                 QFileInfo::exists(fileApiPath(parent + QStringLiteral("/thumbs-v1"))) ||
                 QFileInfo::exists(fileApiPath(parent + QStringLiteral("/desktop-settings.json"))) ||
                 runtime::hasCacheMarker(parent))) {
                return nestingMsg;
            }
        }
        const QString parent = runtime::canonicalLocalPath(fi.absolutePath());
        if (parent.isEmpty() || parent.compare(probe, Qt::CaseInsensitive) == 0) break;
        probe = parent;
    }
    QStringList allRoots = knownRoots;
    if (!defWs.isEmpty()) allRoots << defWs;
    if (!defRt.isEmpty()) allRoots << defRt;
    for (const auto &r : allRoots) {
        if (r.isEmpty()) continue;
        if (isSameOrUnder(clean, r + QStringLiteral("/jobs")) ||
            isSameOrUnder(clean, r + QStringLiteral("/thumbs-v1"))) {
            return nestingMsg;
        }
    }
    if (!runtime::driveOnline(clean) || !localDirectory(clean))
        return QStringLiteral("所选文件夹不存在或所在磁盘不可访问，请先创建文件夹并检查磁盘连接。");
    if (!writableLocalDirectory(clean))
        return QStringLiteral("所选文件夹不可写或为只读目录，请选择具备读写权限的文件夹。");
    for (const auto &reservedSub : {QStringLiteral("jobs"), QStringLiteral("thumbs-v1")}) {
        const QString subPath = QDir(clean).filePath(reservedSub);
        const QFileInfo subFi(fileApiPath(subPath));
        if ((subFi.exists() || subFi.isSymLink()) && (!subFi.isDir() || runtime::isReparseLink(subPath))) {
            return QStringLiteral("所选文件夹内存在与缓存子目录同名的文件或符号链接（%1），请新建或选择其他空文件夹。").arg(reservedSub);
        }
    }
    if (!runtime::hasCacheMarker(clean)) {
        static const QRegularExpression kScratchDirRe(
            QStringLiteral("^(?:view|mtp-view|trial-input|image-trial|media-job)-[A-Za-z0-9]{6}$"));
        const QDir dir(fileApiPath(clean));
        const auto entries = dir.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        for (const auto &entry : entries) {
            const QString name = entry.fileName();
            const QString childPath = runtime::canonicalLocalPath(entry.absoluteFilePath());
            const bool isOwnedDir = entry.isDir() && !runtime::isReparseLink(childPath) &&
                (name.compare(QStringLiteral("jobs"), Qt::CaseInsensitive) == 0 ||
                 name.compare(QStringLiteral("thumbs-v1"), Qt::CaseInsensitive) == 0 ||
                 kScratchDirRe.match(name).hasMatch());
            if (!isOwnedDir) {
                return QStringLiteral("所选文件夹包含其他文件或子文件夹，为避免误删您的个人数据，请新建或选择一个空子文件夹（如 D:\\PhoneShrinkCache）作为缓存目录。");
            }
        }
    }
    return {};
}
bool writableLocalDirectory(const QString &path) {
    if (!localDirectory(path)) return false;
    QTemporaryFile probe(fileApiPath(QDir(path).filePath(QStringLiteral(".phoneshrink-space-XXXXXX"))));
    return probe.open();
}

QString safeName(QString source, const QString &fallback, bool compressed) {
    const qsizetype limit = compressed ? 125 : MaxSafeName;
    const auto trim = [](QString &name, qsizetype room) {
        if (name.size() > room) name.truncate(room);
        if (!name.isEmpty() && QChar(name.back()).isHighSurrogate()) name.chop(1);
        while (name.endsWith(u' ') || name.endsWith(u'.')) name.chop(1);
    };
    const auto sanitize = [&](QString name) {
        for (qsizetype i = 0; i < name.size(); ++i) {
            if (name[i].isHighSurrogate() && i + 1 < name.size() && name[i + 1].isLowSurrogate()) ++i;
            else if (name[i].isSurrogate()) name[i] = u'_';
        }
        static const QRegularExpression invalid(QStringLiteral(R"([<>:"/\\|?*\x00-\x1f])"));
        name.replace(invalid, QStringLiteral("_"));
        trim(name, limit);
        return name;
    };
    auto name = source.section(u'/', -1);
    if (compressed && name.lastIndexOf(u'.') > 0) name.truncate(name.lastIndexOf(u'.'));
    name = sanitize(name);
    if (name.isEmpty()) name = sanitize(fallback);
    if (name.isEmpty()) name = QStringLiteral("_");
    static const QRegularExpression reserved(
        QString::fromUtf16(u"^(CON|PRN|AUX|NUL|CONIN\\$|CONOUT\\$|COM[0-9¹²³]|LPT[0-9¹²³])\\s*(\\.|$)"),
        QRegularExpression::CaseInsensitiveOption);
    if (reserved.match(name).hasMatch()) { trim(name, limit - 1); name.prepend(u'_'); }
    return compressed ? name + QStringLiteral(".mp4") : name;
}

bool validTargetName(const QString &p) {
    const QFileInfo f(p);
    return f.isAbsolute() && f.absoluteFilePath() == p && p.size() <= MaxTargetPath &&
           f.absolutePath().size() <= MaxTargetDirectory &&
           f.fileName() == safeName(f.fileName(), QStringLiteral("video"), false) &&
           !f.fileName().startsWith(QStringLiteral(".phoneshrink-"), Qt::CaseInsensitive);
}
bool validTarget(const QString &p) { return validTargetName(p) && localDirectory(QFileInfo(p).absolutePath()); }

bool ensureExportDirectory(const QString &root, const QString &parent, bool create, QString &error) {
    const auto reject = [&](const QString &path) {
        error = QStringLiteral("无法使用目标目录（请检查目录存在且有写入权限）：") + QDir::toNativeSeparators(path);
        return false;
    };
    const auto rootClean = QDir::cleanPath(QDir::fromNativeSeparators(root));
    const auto parentClean = QDir::cleanPath(QDir::fromNativeSeparators(parent));
    const auto prefix = rootClean.endsWith(u'/') ? rootClean : rootClean + u'/';
    if (!writableLocalDirectory(rootClean) || (parentClean != rootClean && !parentClean.startsWith(prefix))) return reject(root);
    if (parentClean != rootClean) {
        auto dir = rootClean;
        for (const auto &folder : parentClean.mid(prefix.size()).split(u'/')) {
            dir = QDir(dir).filePath(folder);
            const QFileInfo info(fileApiPath(dir));
            if (folder != safeName(folder, QStringLiteral("文件夹"), false) || (info.exists() && !info.isDir())) return reject(dir);
        }
        if (create && !QDir().mkpath(fileApiPath(parentClean))) return reject(parentClean);
    }
    return !create || writableLocalDirectory(parentClean) || reject(parentClean);
}

QString targetKey(const QString &path) {
    if (path.isEmpty()) return {};
    const QFileInfo file(QDir::cleanPath(QDir::fromNativeSeparators(path)));
    const auto parent = file.absolutePath(), apiParent = fileApiPath(parent);
    QString directory = parent;
    if (const DWORD needed = GetLongPathNameW(wide(apiParent), nullptr, 0); needed > 1) {
        std::vector<wchar_t> buf(needed);
        if (const DWORD len = GetLongPathNameW(wide(apiParent), buf.data(), needed); len > 0 && len < needed) {
            auto longDir = QString::fromWCharArray(buf.data(), int(len));
            if (longDir.startsWith(QStringLiteral(R"(\\?\UNC\)"), Qt::CaseInsensitive))
                longDir = QStringLiteral(R"(\\)") + longDir.sliced(8);
            else if (longDir.startsWith(QStringLiteral(R"(\\?\)")))
                longDir.remove(0, 4);
            directory = QDir::fromNativeSeparators(longDir);
        }
    }
    return QDir(directory).filePath(file.fileName()).toLower();
}

QString backupRestoreName(const QString &directory, const QString &source) {
    const QString prefix = QStringLiteral("原件-");
    const auto leaf = source.section(u'/', -1);
    const auto dot = leaf.lastIndexOf(u'.');
    const auto ext = dot > 0 ? leaf.mid(dot) : QString{};
    const auto dir = QDir(directory).absolutePath();
    const auto room = qMin(MaxSafeName, MaxTargetPath - dir.size() - (dir.endsWith(u'/') ? 0 : 1)) - prefix.size() - ext.size();
    if (room < 1) return {};
    auto stem = safeName(dot > 0 ? leaf.left(dot) : leaf, QStringLiteral("file"), false);
    if (stem.size() > room) {
        QTextBoundaryFinder units(QTextBoundaryFinder::Grapheme, stem);
        units.setPosition(room);
        stem.truncate(units.isAtBoundary() ? room : qMax<qsizetype>(0, units.toPreviousBoundary()));
        while (stem.endsWith(u' ') || stem.endsWith(u'.')) stem.chop(1);
    }
    const auto name = prefix + (stem.isEmpty() ? QStringLiteral("_") : stem) + ext;
    return dir.size() <= MaxTargetDirectory && safeName(name, QStringLiteral("file"), false) == name ? name : QString{};
}

qint64 reserveFor(qint64 bytes) { return qMax(256 * Block, bytes / 20); }
bool fits(qint64 free, qint64 bytes) { return bytes >= 0 && free >= bytes && free - bytes >= reserveFor(bytes); }
qint64 available(const QString &p) { return runtime::availableDiskBytes(p); }
Presence presence(const QString &p) {
    if (GetFileAttributesW(wide(fileApiPath(p))) != INVALID_FILE_ATTRIBUTES) return Presence::Present;
    return absent(GetLastError()) ? Presence::Missing : Presence::Unknown;
}

std::optional<quint64> mtpModificationTime(const QString &frozen) {
    static const QRegularExpression filetime(QStringLiteral(R"(\Afiletime:([0-9]{1,20})\z)"));
    static const QRegularExpression oleDateRe(QStringLiteral(R"(\Adate:([+-]?[0-9]+(?:\.[0-9]+)?(?:[eE][+-]?[0-9]+)?)\z)"));
    static const QRegularExpression iso(QStringLiteral(
        R"(\A([0-9]{4})-([0-9]{2})-([0-9]{2})T([0-9]{2}):([0-9]{2}):([0-9]{2})(?:\.([0-9]{1,7}))?(Z|([+-])([0-9]{2}):([0-9]{2}))\z)"));
    quint64 ticks = 0;
    if (const auto m = filetime.match(frozen); m.hasMatch()) {
        bool ok = false; ticks = m.capturedView(1).toULongLong(&ok);
        if (!ok) return {};
    } else if (const auto mDate = oleDateRe.match(frozen); mDate.hasMatch()) {
        bool ok = false;
        const double val = mDate.capturedView(1).toDouble(&ok);
        if (!ok || !std::isfinite(val) || val < -109205.0 || val > 2958466.0) return {};
        const qint64 wholeDays = qint64(std::trunc(val));
        const double frac = std::fabs(val - double(wholeDays));
        const qint64 daysSince1601 = QDate(1601, 1, 1).daysTo(QDate(1899, 12, 30)) + wholeDays;
        if (daysSince1601 < 0 || daysSince1601 > 3067671) return {};
        constexpr qint64 kTicksPerDay = 864000000000LL;
        const qint64 fracTicks = qRound64(frac * double(kTicksPerDay));
        if (daysSince1601 > (std::numeric_limits<qint64>::max() - fracTicks) / kTicksPerDay) return {};
        const quint64 localTicks = quint64(daysSince1601 * kTicksPerDay + fracTicks);
        const auto localFt = nativeTime(localTicks);
        SYSTEMTIME localSt{}, utcSt{};
        FILETIME utcFt{};
        if (!FileTimeToSystemTime(&localFt, &localSt) ||
            !TzSpecificLocalTimeToSystemTime(nullptr, &localSt, &utcSt) ||
            !SystemTimeToFileTime(&utcSt, &utcFt)) return {};
        const quint64 subMsTicks = localTicks % 10000ULL;
        ticks = ((quint64(utcFt.dwHighDateTime) << 32) | utcFt.dwLowDateTime) + subMsTicks;
    } else if (const auto mIso = iso.match(frozen); mIso.hasMatch() && mIso.capturedView(8) != u"-00:00") {
        const auto num = [&](int i) { return mIso.capturedView(i).toInt(); };
        const QDate date(num(1), num(2), num(3));
        const QTime time(num(4), num(5), num(6));
        if (!date.isValid() || !time.isValid() || num(10) > 23 || num(11) > 59) return {};
        const auto offset = (num(10) * 60 + num(11)) * 60 * (mIso.capturedView(9) == u"-" ? -1 : 1);
        const auto seconds = QDate(1601, 1, 1).daysTo(date) * 86400 + time.msecsSinceStartOfDay() / 1000 - offset;
        if (seconds < 0) return {};
        ticks = quint64(seconds) * 10000000 + mIso.captured(7).leftJustified(7, u'0').toUInt();
    } else return {};
    const auto value = nativeTime(ticks);
    SYSTEMTIME utc{};
    return ticks && FileTimeToSystemTime(&value, &utc) ? std::optional{ticks} : std::nullopt;
}

bool setModificationTime(const QString &path, quint64 ticks) {
    WinHandle file(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    const auto ft = nativeTime(ticks);
    return file.open() && SetFileTime(file.h, nullptr, nullptr, &ft) != FALSE;
}

Observation observe(const QString &path, const media::Cancel &cancel, CopyProgress progress) {
    WinHandle f(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE);
    if (!f.open()) return {absent(GetLastError()) ? Presence::Missing : Presence::Unknown, {}};
    const auto sz = f.size();
    return sz > 0 ? Observation{Presence::Present, hashHandle(f.h, sz, cancel, progress)} : Observation{Presence::Present, {}};
}

struct VerifiedFile::Locked {
    WinHandle handle;
    Stamp stamp;
    explicit Locked(const QString &path) : handle(path, GENERIC_READ, FILE_SHARE_READ) {}
};
VerifiedFile::VerifiedFile(std::unique_ptr<Locked> f) : file(std::move(f)) {}
VerifiedFile::~VerifiedFile() = default;
const Stamp &VerifiedFile::stamp() const { return file->stamp; }

std::shared_ptr<VerifiedFile> VerifiedFile::open(const QString &path, const Stamp &expected,
                                                 const media::Cancel &cancel, CopyProgress progress) {
    if (!expected.valid()) return {};
    auto locked = std::make_unique<Locked>(path);
    if (!locked->handle.open() || locked->handle.size() != expected.bytes) return {};
    locked->stamp = hashHandle(locked->handle.h, expected.bytes, cancel, progress);
    return locked->stamp == expected ? std::shared_ptr<VerifiedFile>(new VerifiedFile(std::move(locked))) : nullptr;
}

std::shared_ptr<VerifiedFile> VerifiedFile::openTrusted(const QString &path, const Stamp &expected) {
    if (!expected.valid()) return {};
    auto locked = std::make_unique<Locked>(path);
    if (!locked->handle.open() || locked->handle.size() != expected.bytes) return {};
    locked->stamp = expected;
    return std::shared_ptr<VerifiedFile>(new VerifiedFile(std::move(locked)));
}

QByteArray VerifiedFile::read(qint64 offset, int length) {
    if (offset < 0 || length <= 0 || length > stamp().bytes - offset) return {};
    LARGE_INTEGER pos{}; pos.QuadPart = offset;
    if (!SetFilePointerEx(file->handle.h, pos, nullptr, FILE_BEGIN)) return {};
    QByteArray bytes(length, Qt::Uninitialized);
    DWORD n = 0;
    return ReadFile(file->handle.h, bytes.data(), DWORD(length), &n, nullptr) && n == DWORD(length) ? bytes : QByteArray{};
}

bool atomicCopyAndPublish(const QString &asset, const Stamp &expected, const QString &target,
                          const media::Cancel &cancel, QString &error, CopyProgress progress,
                          std::optional<quint64> mtime, bool verifySourceHash) {
    if (cancel) { error = QStringLiteral("已取消保存"); return false; }
    if (!validTarget(target)) { error = QStringLiteral("保存目标路径无效或目录不可用"); return false; }
    if (presence(target) != Presence::Missing) { error = QStringLiteral("目标文件已存在，未覆盖"); return false; }
    if (!expected.valid() || !fits(available(QFileInfo(target).absolutePath()), expected.bytes)) {
        error = QStringLiteral("目标磁盘可用空间不足"); return false;
    }
    if (expected.bytes > 0xFFFFFFFFLL && isFat32Volume(QFileInfo(target).absolutePath())) {
        error = QStringLiteral("目标磁盘为 FAT32 文件系统，不支持保存超过 4 GiB 的单个文件，请改选 NTFS 或 exFAT 磁盘");
        return false;
    }
    WinHandle in(asset, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE);
    if (!in.open() || in.size() != expected.bytes) { error = QStringLiteral("无法读取本地成品或原件文件"); return false; }
    const auto part = newExportPart(target);
    {
        WinHandle out(part, GENERIC_WRITE, 0, CREATE_NEW);
        if (!out.open()) { error = QStringLiteral("无法在目标目录创建临时文件"); return false; }
        auto abortOut = [&](QString msg) { out.close(); removeFile(part); error = std::move(msg); return false; };
        QCryptographicHash hash(QCryptographicHash::Sha256);
        const qint64 step = qBound<qint64>(64 * 1024, expected.bytes / 16, 8 * Block);
        QByteArray buf(int(qMin<qint64>(Block, step)), Qt::Uninitialized);
        qint64 copied = 0;
        while (copied < expected.bytes && !cancel) {
            DWORD n = 0, wrote = 0;
            if (!ReadFile(in.h, buf.data(), DWORD(qMin<qint64>(buf.size(), expected.bytes - copied)), &n, nullptr) || !n)
                return abortOut(QStringLiteral("读取本地文件失败"));
            if (!WriteFile(out.h, buf.constData(), n, &wrote, nullptr) || wrote != n)
                return abortOut(QStringLiteral("写入目标磁盘失败；请检查磁盘空间与权限"));
            if (verifySourceHash) hash.addData(QByteArrayView(buf.constData(), qsizetype(n)));
            copied += n;
            if (progress && (copied == expected.bytes || copied / step != (copied - n) / step)) progress(copied);
        }
        if (cancel || copied != expected.bytes) return abortOut(cancel ? QStringLiteral("已取消保存") : QStringLiteral("复制未完成"));
        if (verifySourceHash && hash.result() != expected.digest) return abortOut(QStringLiteral("本地文件内容与记录不一致；已停止保存"));
        FILETIME ft{};
        if (mtime) { ft = nativeTime(*mtime); SetFileTime(out.h, nullptr, nullptr, &ft); }
        else if (GetFileTime(in.h, nullptr, nullptr, &ft)) SetFileTime(out.h, nullptr, nullptr, &ft);
        FlushFileBuffers(out.h);
    }
    DWORD err = 0;
    if (!moveFileWithRetry(part, target, MOVEFILE_WRITE_THROUGH, &cancel, &err)) {
        removeFile(part);
        error = err == ERROR_CANCELLED ? QStringLiteral("已取消保存")
            : (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS)
                ? QStringLiteral("目标文件已存在，未覆盖") : QStringLiteral("保存文件就位失败（Windows %1）").arg(err);
        return false;
    }
    return true;
}

bool removeFile(const QString &path) { return path.isEmpty() || QFile::remove(fileApiPath(path)) || presence(path) == Presence::Missing; }
bool moveWorkFile(const QString &from, const QString &to) {
    return moveFileWithRetry(from, to, MOVEFILE_WRITE_THROUGH | MOVEFILE_REPLACE_EXISTING, nullptr);
}
}
