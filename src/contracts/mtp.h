#pragma once
#include "contracts/catalog.h"
#include <limits>

namespace phoneshrink {
enum class ConnectionMode { Adb, Mtp };

// Host/device identifiers are opaque; none of them are ADB selector strings.
struct MtpDeviceKey {
    QString usbSerial, pnpInstance, model;
    bool valid() const { return !pnpInstance.isEmpty(); }
    bool operator==(const MtpDeviceKey &) const = default;
};
inline bool sameMtpDeviceKey(const MtpDeviceKey &a, const MtpDeviceKey &b) {
    if (a == b) return true;
    return !a.usbSerial.isEmpty() && !b.usbSerial.isEmpty() &&
           a.usbSerial == b.usbSerial && a.model == b.model;
}
struct MtpDeviceRef {
    MtpDeviceKey key;
    QString sessionId;
    Connection state = Connection::Unavailable;
    bool ready() const { return key.valid() && !sessionId.isEmpty() && state==Connection::Ready; }
    bool operator==(const MtpDeviceRef &) const = default;
};
struct MtpObjectKey {
    QString volumePuid, parentPuid, wpdPuid;
    QByteArray nativePuid; // Optional 128-bit device value; populated on demand for native edit.
    QByteArray nativeParentPuid{}; // Empty for WPD-only records and storage roots.
    static bool validPuid(const QByteArray &puid) { return puid.size()==16 && puid!=QByteArray(16,'\0'); }
    bool valid() const {
        return !volumePuid.isEmpty() && !parentPuid.isEmpty() && !wpdPuid.isEmpty() &&
            (nativePuid.isEmpty() || validPuid(nativePuid)) &&
            (nativeParentPuid.isEmpty() || validPuid(nativeParentPuid));
    }
    bool sameParent(const MtpObjectKey &other) const {
        if (!nativeParentPuid.isEmpty() && !other.nativeParentPuid.isEmpty())
            return validPuid(nativeParentPuid) && nativeParentPuid == other.nativeParentPuid;
        if ((!nativeParentPuid.isEmpty() && !validPuid(nativeParentPuid)) ||
            (!other.nativeParentPuid.isEmpty() && !validPuid(other.nativeParentPuid)))
            return false;
        return parentPuid == other.parentPuid;
    }
    bool operator==(const MtpObjectKey &) const = default;
};
inline bool isJpegMtpFormat(const QString &format) {
    return format.compare(QStringLiteral("{38010000-AE6C-4804-98BA-C57B46965FE7}"), Qt::CaseInsensitive) == 0 ||
           format.compare(QStringLiteral("{38080000-AE6C-4804-98BA-C57B46965FE7}"), Qt::CaseInsensitive) == 0;
}
inline bool sameMtpFormat(const QString &a, const QString &b) {
    return a.compare(b, Qt::CaseInsensitive) == 0 || (isJpegMtpFormat(a) && isJpegMtpFormat(b));
}
struct MtpSnapshot {
    MtpObjectKey object;
    QString originalName, modified, format; // Observed strings, not a Windows/Android path.
    quint64 bytes = 0;
    bool valid() const {
        return object.valid() && !originalName.isEmpty() && originalName!="." && originalName!=".." &&
            !originalName.contains('/') && !originalName.contains('\\') && !originalName.contains(QChar(0)) &&
            !format.isEmpty() && bytes>0 &&
            bytes<quint64(std::numeric_limits<qint64>::max()/2);
    }
    bool sameLocation(const MtpSnapshot &other) const {
        return object.volumePuid==other.object.volumePuid && object.sameParent(other.object) &&
            originalName==other.originalName && sameMtpFormat(format, other.format);
    }
    bool sameEditIdentity(const MtpSnapshot &saved) const {
        return sameLocation(saved) && object.wpdPuid==saved.object.wpdPuid &&
            (object.nativePuid.isEmpty() || saved.object.nativePuid.isEmpty() ||
             object.nativePuid==saved.object.nativePuid);
    }
    bool matchesFrozen(const MtpSnapshot &saved) const {
        return sameEditIdentity(saved) && modified==saved.modified && bytes==saved.bytes;
    }
    bool operator==(const MtpSnapshot &) const = default;
};
struct MtpOrigin {
    MtpDeviceRef device;
    MtpSnapshot file;
};
struct MtpSelection {
    MtpDeviceRef device;
    QVector<MtpSnapshot> files;
    MediaKind kind = MediaKind::Video;
    quint64 generation = 0;
    QHash<QString, QString> sourceFolders{}; // Keyed by WPD persistent ID; display only.
};
}
