#pragma once
#include <QSize>
#include <functional>
#include <optional>
#include "contracts/catalog.h"
#include "contracts/media_types.h"

namespace phoneshrink {
std::optional<QString> decodePath(const QByteArray &raw);
QString displayPath(const QByteArray &raw);
inline QString displayIdentity(const QString &path) { return path; }
bool inRoot(const QByteArray &path, const QByteArray &root);
QByteArray quotePath(const QByteArray &path);
bool videoName(const QByteArray &path);
bool mediaName(const QByteArray &path, MediaKind kind);
std::optional<MediaKind> mediaKindForPath(const QByteArray &path);
QString imageNameFormat(const QByteArray &path);
std::optional<QVector<DeviceRef>> parseDevices(const QByteArray &output, const QString &session);
std::optional<FileObservation> parseStat(const QByteArray &root, const QByteArray &path, const QByteArray &raw);
std::optional<quint64> adbModificationTime(const FileObservation &snapshot);
QByteArray sharedRootCommand();
bool publicVolumePath(const QByteArray &path);
QByteArray libraryScanCommand(const QByteArray &root, std::optional<MediaKind> kind = MediaKind::Video);
QByteArray libraryFolderCommand(const QByteArray &dir, quint64 dev);
inline constexpr auto StatFormat = "'%s|%Y|%d|%i|%f|%y'";
inline constexpr QByteArrayView kThumbnailReadTrailer{"\0PSTOK\x01\n", 8};
QByteArray inspectCommand(const QByteArray &path);
QByteArray thumbnailReadCommand(const FileObservation &, quint64 offset, quint64 bytes);
enum class AdbFailureKind { None, Disconnected, Cancelled, TimedOut, PermissionDenied, IdentityConflict, Other };
QByteArray shellDiagnostics(const QByteArray &toolError);
bool adbLinkLost(const QByteArray &diagnostics);
bool adbPermissionDenied(const QByteArray &diagnostics);

class CatalogFrames {
public:
    CatalogFrames(QByteArray root, QByteArray dir, bool recursive, std::optional<MediaKind> kind = MediaKind::Video);
    bool feed(QByteArray bytes, const std::function<void(FileObservation)> &deliver);
    bool complete() const { return pending.isEmpty() && expected == 0; }
    qsizetype omitted = 0;
private:
    QByteArray root, dir, pending;
    bool recursive;
    std::optional<MediaKind> kind;
    qsizetype expected = 0;
    QVector<QByteArray> paths;
};
}
