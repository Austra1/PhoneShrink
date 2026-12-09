#pragma once
#include <QJsonObject>
#include <QString>
#include <functional>
#include <memory>
#include <optional>
#include "media/media.h"

namespace phoneshrink::queue {
struct Stamp {
    qint64 bytes = 0;
    QByteArray digest; // 32-byte SHA-256
    bool valid() const { return bytes > 0 && digest.size() == 32; }
    QJsonObject json() const;
    static Stamp read(const QJsonObject &);
    bool operator==(const Stamp &) const = default;
};

enum class Presence { Missing, Present, Unknown };
struct Observation {
    Presence presence = Presence::Missing;
    Stamp stamp;
};
using CopyProgress = std::function<void(qint64)>;

inline constexpr qsizetype MaxTargetPath = 244, MaxTargetDirectory = 209, MaxSafeName = 130;

QString freshId();
QString newExportPart(const QString &target);
bool validWorkPath(const QString &path);
QString validateWorkDirectory(const QString &path, const QString &defaultWorkspace = {},
                              const QString &defaultRuntimeDir = {}, const QStringList &knownRoots = {});
bool localDirectory(const QString &path);
bool writableLocalDirectory(const QString &path);
bool validTargetName(const QString &path);
bool validTarget(const QString &path);
bool ensureExportDirectory(const QString &root, const QString &parent, bool create, QString &error);
QString targetKey(const QString &path);
QString backupRestoreName(const QString &directory, const QString &source);
QString safeName(QString source, const QString &fallback, bool compressed);

qint64 reserveFor(qint64 bytes);
bool fits(qint64 available, qint64 bytes);
qint64 available(const QString &path);
Presence presence(const QString &path);
std::optional<quint64> mtpModificationTime(const QString &frozen);
bool setModificationTime(const QString &path, quint64 ticks);
Observation observe(const QString &path, const media::Cancel &cancel, CopyProgress progress = {});

// Read-locked local file handle used during phone writeback.
class VerifiedFile {
public:
    static std::shared_ptr<VerifiedFile> open(const QString &path, const Stamp &expected,
                                              const media::Cancel &cancel, CopyProgress progress = {});
    static std::shared_ptr<VerifiedFile> openTrusted(const QString &path, const Stamp &expected);
    ~VerifiedFile();
    const Stamp &stamp() const;
    QByteArray read(qint64 offset, int length);
private:
    struct Locked;
    explicit VerifiedFile(std::unique_ptr<Locked>);
    std::unique_ptr<Locked> file;
};

// Stream-copy asset to a temp .part file beside target, then atomically rename without overwriting target.
bool atomicCopyAndPublish(const QString &asset, const Stamp &expected, const QString &target,
                          const media::Cancel &cancel, QString &error, CopyProgress progress = {},
                          std::optional<quint64> mtime = {}, bool verifySourceHash = false);
bool removeFile(const QString &path);
bool moveWorkFile(const QString &from, const QString &to);
}
