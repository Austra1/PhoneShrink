#pragma once
#include <QString>

namespace phoneshrink::runtime {
inline constexpr QLatin1StringView kCacheMarkerName{".phoneshrink-cache"};
// Verify an absolute path points to an existing directory (allows OneDrive, symlinks, exFAT, and NAS).
bool plainDirectory(const QString &absolutePath);
// Fast check whether a Windows drive letter is currently mounted or a UNC share is reachable without long blocks.
bool driveOnline(const QString &path);
// Normalize a local/UNC path to clean forward-slash form without extended Win32 prefixes.
QString canonicalLocalPath(const QString &path);
// Check or stamp the cache-directory ownership marker (.phoneshrink-cache).
bool hasCacheMarker(const QString &directory);
bool ensureCacheMarker(const QString &directory);
// Query available free disk bytes via Win32 GetDiskFreeSpaceExW (supports both local drives and UNC paths).
qint64 availableDiskBytes(const QString &path);
// Determine whether two paths refer to the same physical file (handles case differences, junctions, symlinks, SUBST).
bool isSamePhysicalFile(const QString &a, const QString &b);
// Check whether path is a Windows symlink or NTFS mount-point/directory junction (allows OneDrive placeholders).
bool isReparseLink(const QString &path);
// Recursively remove a directory without ever following symlinks or NTFS directory junctions; returns true if fully removed.
bool removeDirectorySafe(const QString &path);
// Verify an absolute path is an online, existing, writable directory.
bool writableDirectory(const QString &absolutePath);
// Return preferred if online and writable; otherwise safely fall back to fallback.
QString resolveWritableScratchDir(const QString &preferred, const QString &fallback);
// Add the extended Win32 prefix only to a normalized, drive-absolute long path.
QString fileApiPath(const QString &path);
// CreateProcessW's current directory has a stricter limit than Win32 file paths.
bool processDirectoryFits(const QString &path);
}
