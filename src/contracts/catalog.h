#pragma once
#include <QByteArray>
#include <QSize>
#include <QString>
#include <QVector>
#include <QHash>
#include <memory>

namespace phoneshrink {
enum class MediaKind { Video, Image };
enum class Processed { No, Saved, Replaced };
constexpr int mediaSlot(MediaKind kind) { return kind == MediaKind::Image ? 1 : 0; }
enum class Connection { Ready, Unauthorized, Offline, Unavailable };
struct DeviceRef {
    QString sessionId;
    QByteArray serial;
    quint64 transportId = 0;
    Connection state = Connection::Unavailable;
    QString model;
    bool operator==(const DeviceRef &) const = default;
};

struct FileObservation {
    QByteArray root, path;  // Exact absolute UTF-8, compared ordinally; no Windows path semantics.
    quint64 bytes = 0, dev = 0, inode = 0;
    qint64 mtimeSeconds = 0;
    QByteArray mtimeText;   // As observed, including fractional part and offset when present.
    bool directory = false;
    bool operator==(const FileObservation &) const = default;
};

enum class FieldState { Pending, Known, Unavailable, Failed };
template<class T> struct Field {
    FieldState state = FieldState::Pending;
    T value{};
    QString source;
};

// Browse projection; never implies full decode, stream preservation, or replace eligibility.
struct BrowseMedia {
    Field<double> seconds, averageFps;
    Field<qint64> bitsPerSecond;
    Field<QSize> dimensions;
    Field<QString> codec, captured;
};

struct BrowseSelection {
    DeviceRef device;
    QVector<FileObservation> files;
    MediaKind kind = MediaKind::Video;
    quint64 generation = 0; // Active library snapshot; legacy video callers can pass it separately.
    QHash<QByteArray, QString> sourceFolders{}; // Display only; never a device selector.
    QHash<QByteArray, QByteArray> writeAnchors{}; // Exact ADB parent device:inode acquired before queueing.
};
}
