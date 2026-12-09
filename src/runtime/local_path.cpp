#include "runtime/local_path.h"
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QRegularExpression>
#include <QTemporaryFile>
#include <chrono>
#include <future>
#include <limits>
#include <thread>
#include <windows.h>

namespace phoneshrink::runtime {
namespace {
QString uncShareRoot(const QString &clean) {
    if (!clean.startsWith(QStringLiteral("//"))) return {};
    const auto parts = clean.sliced(2).split(u'/', Qt::SkipEmptyParts);
    if (parts.size() < 2) return {};
    return QStringLiteral("//") + parts[0] + u'/' + parts[1];
}

bool probeUncShareBounded(const QString &shareRoot) {
    struct Entry { bool online = false; qint64 checkedMs = 0; };
    static QMutex cacheMutex;
    static QHash<QString, Entry> cache;
    static QElapsedTimer clock;
    const QString key = shareRoot.toLower();
    {
        QMutexLocker lock(&cacheMutex);
        if (!clock.isValid()) clock.start();
        const qint64 now = clock.elapsed();
        if (const auto it = cache.constFind(key); it != cache.cend() && now - it->checkedMs < 5000)
            return it->online;
    }
    const QString nativeShare = QDir::toNativeSeparators(shareRoot);
    auto promise = std::make_shared<std::promise<bool>>();
    auto future = promise->get_future();
    std::thread([nativeShare, promise]() {
        const DWORD attrs = GetFileAttributesW(reinterpret_cast<LPCWSTR>(nativeShare.utf16()));
        const bool ok = (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
        try { promise->set_value(ok); } catch (...) {}
    }).detach();
    const bool online = (future.wait_for(std::chrono::milliseconds(400)) == std::future_status::ready)
        ? future.get() : false;
    {
        QMutexLocker lock(&cacheMutex);
        cache.insert(key, {online, clock.elapsed()});
    }
    return online;
}
} // namespace

QString canonicalLocalPath(const QString &path) {
    QString s = path.trimmed();
    if (s.startsWith(QStringLiteral(R"(\\?\UNC\)"), Qt::CaseInsensitive) ||
        s.startsWith(QStringLiteral("//?/UNC/"), Qt::CaseInsensitive)) {
        s = QStringLiteral("//") + s.sliced(8);
    } else if (s.startsWith(QStringLiteral(R"(\\?\)")) || s.startsWith(QStringLiteral("//?/"))) {
        s = s.sliced(4);
    }
    return s.isEmpty() ? QString{} : QDir::cleanPath(QDir::fromNativeSeparators(s));
}

bool driveOnline(const QString &path) {
    const auto clean = canonicalLocalPath(path);
    if (clean.size() >= 2 && clean[1] == u':') {
        const QChar ch = clean[0].toUpper();
        if (ch >= u'A' && ch <= u'Z') {
            const DWORD mask = GetLogicalDrives();
            if ((mask & (1u << (ch.unicode() - u'A'))) == 0) return false;
        }
        return true;
    }
    if (clean.startsWith(QStringLiteral("//"))) {
        const QString share = uncShareRoot(clean);
        return !share.isEmpty() && probeUncShareBounded(share);
    }
    return true;
}

bool hasCacheMarker(const QString &directory) {
    const QString clean = canonicalLocalPath(directory);
    if (clean.isEmpty() || !driveOnline(clean)) return false;
    const QFileInfo fi(fileApiPath(QDir(clean).filePath(QString(kCacheMarkerName))));
    return fi.exists() && fi.isFile() && !fi.isSymLink();
}

bool ensureCacheMarker(const QString &directory) {
    const QString clean = canonicalLocalPath(directory);
    if (clean.isEmpty() || !plainDirectory(clean)) return false;
    const QString markerApi = fileApiPath(QDir(clean).filePath(QString(kCacheMarkerName)));
    const QFileInfo fi(markerApi);
    if (fi.exists()) return fi.isFile() && !fi.isSymLink();
    QFile f(markerApi);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    static constexpr char kBody[] = "PhoneShrink cache directory marker\n";
    return f.write(kBody, sizeof(kBody) - 1) == qint64(sizeof(kBody) - 1) && f.flush();
}

qint64 availableDiskBytes(const QString &path) {
    QString probe = canonicalLocalPath(path);
    if (probe.isEmpty() || !driveOnline(probe)) return -1;
    while (!probe.isEmpty() && !QFileInfo(fileApiPath(probe)).exists()) {
        const auto next = canonicalLocalPath(QFileInfo(probe).absolutePath());
        if (next.isEmpty() || next.compare(probe, Qt::CaseInsensitive) == 0) break;
        probe = next;
    }
    if (probe.isEmpty()) return -1;
    if (QFileInfo(fileApiPath(probe)).isFile()) probe = canonicalLocalPath(QFileInfo(probe).absolutePath());
    if (probe.isEmpty() || !driveOnline(probe)) return -1;
    const QString api = fileApiPath(probe);
    ULARGE_INTEGER freeAvail{};
    if (!GetDiskFreeSpaceExW(reinterpret_cast<LPCWSTR>(api.utf16()), &freeAvail, nullptr, nullptr)) return -1;
    return freeAvail.QuadPart > quint64(std::numeric_limits<qint64>::max())
        ? std::numeric_limits<qint64>::max() : qint64(freeAvail.QuadPart);
}

bool isSamePhysicalFile(const QString &a, const QString &b) {
    const QString ca = canonicalLocalPath(a);
    const QString cb = canonicalLocalPath(b);
    if (ca.isEmpty() || cb.isEmpty()) return false;
    if (ca.compare(cb, Qt::CaseInsensitive) == 0) return true;
    const QString apiA = fileApiPath(ca);
    const QString apiB = fileApiPath(cb);
    if (QFileInfo(apiA) == QFileInfo(apiB)) return true;
    const HANDLE ha = CreateFileW(reinterpret_cast<LPCWSTR>(apiA.utf16()), 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (ha == INVALID_HANDLE_VALUE) return false;
    const HANDLE hb = CreateFileW(reinterpret_cast<LPCWSTR>(apiB.utf16()), 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (hb == INVALID_HANDLE_VALUE) { CloseHandle(ha); return false; }
    BY_HANDLE_FILE_INFORMATION ia{}, ib{};
    const bool same = GetFileInformationByHandle(ha, &ia) != 0 &&
                      GetFileInformationByHandle(hb, &ib) != 0 &&
                      ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
                      ia.nFileIndexHigh == ib.nFileIndexHigh &&
                      ia.nFileIndexLow == ib.nFileIndexLow;
    CloseHandle(hb);
    CloseHandle(ha);
    return same;
}

bool isReparseLink(const QString &path) {
    const QString clean = canonicalLocalPath(path);
    if (clean.isEmpty()) return false;
    const QString api = fileApiPath(clean);
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW(reinterpret_cast<LPCWSTR>(api.utf16()), &fd);
    if (h == INVALID_HANDLE_VALUE) return QFileInfo(api).isSymLink();
    FindClose(h);
    return (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
           (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
}

bool removeDirectorySafe(const QString &path) {
    const QString clean = canonicalLocalPath(path);
    if (clean.isEmpty()) return true;
    const QString api = fileApiPath(clean);
    const DWORD attrs = GetFileAttributesW(reinterpret_cast<LPCWSTR>(api.utf16()));
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
    }
    if (isReparseLink(clean)) {
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)
            return RemoveDirectoryW(reinterpret_cast<LPCWSTR>(api.utf16())) != FALSE;
        return DeleteFileW(reinterpret_cast<LPCWSTR>(api.utf16())) != FALSE;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return QFile::remove(api) || GetFileAttributesW(reinterpret_cast<LPCWSTR>(api.utf16())) == INVALID_FILE_ATTRIBUTES;
    }
    bool ok = true;
    const QDir dir(api);
    for (const auto &entry : dir.entryInfoList(QDir::Dirs | QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
        const QString child = canonicalLocalPath(entry.absoluteFilePath());
        const QString childApi = fileApiPath(child);
        if (isReparseLink(child)) {
            if (entry.isDir())
                ok &= (RemoveDirectoryW(reinterpret_cast<LPCWSTR>(childApi.utf16())) != FALSE);
            else
                ok &= (DeleteFileW(reinterpret_cast<LPCWSTR>(childApi.utf16())) != FALSE);
        } else if (entry.isDir()) {
            ok &= removeDirectorySafe(child);
        } else {
            ok &= (QFile::remove(childApi) || !QFileInfo::exists(childApi));
        }
    }
    if (ok) {
        if (RemoveDirectoryW(reinterpret_cast<LPCWSTR>(api.utf16())) == FALSE) {
            const DWORD e = GetLastError();
            if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) ok = false;
        }
    }
    return ok;
}

QString fileApiPath(const QString &path) {
    const auto p = QDir::fromNativeSeparators(path);
    const auto n = QDir::toNativeSeparators(p);
    if (p.startsWith(QStringLiteral("//?/"))) return n;
    constexpr qsizetype kExtendedPathThreshold = 240;
    if (p.size() < kExtendedPathThreshold) return n;
    static const QRegularExpression drive(QStringLiteral("^[A-Za-z]:/"));
    static const QRegularExpression invalid(QStringLiteral(R"([<>:"|?*\x00-\x1f]|[. ](?:/|$))"));
    if (p.startsWith(QStringLiteral("//")) && !p.startsWith(QStringLiteral("//?/"))) {
        if (QDir::cleanPath(p) != p || invalid.match(p.sliced(2)).hasMatch()) return n;
        return QStringLiteral(R"(\\?\UNC\)") + n.sliced(2);
    }
    if (!drive.match(p).hasMatch() || QDir::cleanPath(p) != p || invalid.match(p.sliced(3)).hasMatch()) return n;
    return QStringLiteral(R"(\\?\)") + n;
}

bool processDirectoryFits(const QString &path) {
    const auto native = QDir::toNativeSeparators(path);
    return native.size() + 1 + (native.endsWith(u'\\') ? 0 : 1) <= MAX_PATH;
}

bool plainDirectory(const QString &path) {
    if (path.isEmpty() || !QDir::isAbsolutePath(path) || !driveOnline(path)) return false;
    return QFileInfo(fileApiPath(path)).isDir();
}

bool writableDirectory(const QString &absolutePath) {
    if (!plainDirectory(absolutePath)) return false;
    QTemporaryFile probe(fileApiPath(QDir(canonicalLocalPath(absolutePath)).filePath(QStringLiteral(".phoneshrink-write-XXXXXX"))));
    return probe.open();
}

QString resolveWritableScratchDir(const QString &preferred, const QString &fallback) {
    const auto cleanPref = canonicalLocalPath(preferred);
    if (!cleanPref.isEmpty() && writableDirectory(cleanPref)) return cleanPref;
    return canonicalLocalPath(fallback);
}
}
