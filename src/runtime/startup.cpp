#include "runtime/startup.h"
#include "runtime/local_path.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <windows.h>

namespace phoneshrink::runtime {
namespace {
using namespace Qt::StringLiterals;
bool dirWritable(const QString &dir) {
    if (!QDir().mkpath(fileApiPath(dir))) return false;
    QTemporaryFile probe(fileApiPath(QDir(dir).filePath(u".write-XXXXXX"_s)));
    return probe.open();
}
void sweepScratchDirs(const QString &dirPath) {
    if (!plainDirectory(dirPath)) return;
    static const QRegularExpression kScratchDirRe(
        u"^(?:view|mtp-view|trial-input|image-trial|media-job)-[A-Za-z0-9]{6}$"_s);
    const QDir dir(fileApiPath(dirPath));
    if (!dir.exists()) return;
    for (const auto &info : dir.entryInfoList(QDir::Dirs | QDir::NoSymLinks | QDir::Hidden | QDir::NoDotAndDotDot)) {
        if (!kScratchDirRe.match(info.fileName()).hasMatch()) continue;
        const QString target = canonicalLocalPath(info.absoluteFilePath());
        if (isReparseLink(target)) continue;
        removeDirectorySafe(target);
    }
}
void sweepAdbTmpEntries(const QString &dirPath) {
    if (!plainDirectory(dirPath)) return;
    static const QRegularExpression kAdbTmpRe(u"^adb-(?:pull|push)-"_s);
    const QDir dir(fileApiPath(dirPath));
    if (!dir.exists()) return;
    for (const auto &info : dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoSymLinks | QDir::Hidden | QDir::NoDotAndDotDot)) {
        if (!kAdbTmpRe.match(info.fileName()).hasMatch()) continue;
        const QString target = canonicalLocalPath(info.absoluteFilePath());
        if (isReparseLink(target)) continue;
        if (info.isDir()) removeDirectorySafe(target);
        else QFile::remove(fileApiPath(target));
    }
}
bool mergeSettingField(const QString &settingsJsonPath, const QString &key, const QString &value) {
    if (settingsJsonPath.isEmpty()) return false;
    QJsonObject obj;
    const auto targetApi = fileApiPath(settingsJsonPath);
    if (QFile in(targetApi); in.open(QIODevice::ReadOnly)) obj = QJsonDocument::fromJson(in.readAll()).object();
    const auto parentDir = QFileInfo(settingsJsonPath).absolutePath();
    if (!parentDir.isEmpty()) QDir().mkpath(fileApiPath(parentDir));
    obj[key] = value;
    const auto data = QJsonDocument(obj).toJson(QJsonDocument::Indented);
    const auto tmpApi = fileApiPath(settingsJsonPath + u".tmp"_s);
    QFile out(tmpApi);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate) || out.write(data) != data.size() || !out.flush()) {
        out.close(); DeleteFileW(reinterpret_cast<LPCWSTR>(tmpApi.utf16())); return false;
    }
    out.close();
    if (MoveFileExW(reinterpret_cast<LPCWSTR>(tmpApi.utf16()), reinterpret_cast<LPCWSTR>(targetApi.utf16()),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileW(reinterpret_cast<LPCWSTR>(tmpApi.utf16()));
    return false;
}
} // namespace

QString defaultDataDirectory(const QString &appDir) {
    const auto local = QDir::cleanPath(QDir(appDir).filePath(u"data"_s));
    if (!QDir(appDir).isRoot() && dirWritable(local)) return local;
    const auto base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    return base.isEmpty() ? local : QDir::cleanPath(QDir(base).filePath(u"PhoneShrink/data"_s));
}

WorkspaceOption resolveWorkspace(const QStringList &args, const QString &defaultDir) {
    QString raw; bool requested = false;
    for (qsizetype i = 1; i < args.size(); ++i) {
        if (args[i] == u"--workspace"_s) {
            if (requested) return {true, {}, u"只能指定一个 --workspace 目录。"_s};
            requested = true;
            if (i + 1 >= args.size()) return {true, {}, u"请在 --workspace 后提供有效目录路径。"_s};
            raw = args[++i];
        } else if (args[i].startsWith(u"--workspace="_s)) {
            if (requested) return {true, {}, u"只能指定一个 --workspace 目录。"_s};
            requested = true; raw = args[i].mid(12);
        }
    }
    if (!requested) return {false, QDir::cleanPath(defaultDir), {}};
    if (raw.isEmpty() || raw.contains(QChar(0))) return {true, {}, u"--workspace 路径无效。"_s};
    const auto abs = QDir::cleanPath(QFileInfo(raw).absoluteFilePath());
    if (QDir(abs).isRoot()) return {true, {}, u"不能直接将盘符根目录作为工作目录。"_s};
    return {true, abs, {}};
}

QString startupPathIssue(const QString &appDir, const QString &mediaDir) {
    if (QDir(appDir).isRoot()) return u"请把软件放在磁盘子文件夹里（如 D:\\PhoneShrink），不要直接放在盘符根目录。"_s;
    // Reserve room for internal subpaths such as <work>/runtime/thumbs-v1/<64-hex>.png (+79 chars)
    // and <work>/tmp/adb-pull-<32-hex> so mediaDir <= 173 (work <= 165) stays safely under MAX_PATH.
    constexpr qsizetype kMaxMediaDirLength = 173;
    const auto nativeMedia = QDir::toNativeSeparators(QDir::cleanPath(mediaDir));
    if (!processDirectoryFits(nativeMedia) || nativeMedia.size() > kMaxMediaDirLength)
        return u"运行目录路径过长，无法启动媒体组件。请移到更短的路径（如 D:\\PhoneShrink）。\n"_s + nativeMedia;
    return {};
}

std::unique_ptr<QLockFile> lockApplicationDirectory(const QString &work, QLockFile::LockError &error) {
    auto lock = std::make_unique<QLockFile>(fileApiPath(QDir(work).filePath(u"runtime/app.lock"_s)));
    lock->setStaleLockTime(30000);
    if (lock->tryLock(0)) { error = QLockFile::NoError; return lock; }
    error = lock->error();
    return {};
}

QString readConnectionMode(const QString &settingsJsonPath) {
    QFile in(fileApiPath(settingsJsonPath));
    if (!in.open(QIODevice::ReadOnly)) return {};
    const auto mode = QJsonDocument::fromJson(in.readAll()).object().value(u"connectionMode"_s).toString();
    return (mode == u"mtp"_s || mode == u"adb"_s) ? mode : QString{};
}

bool writeConnectionMode(const QString &settingsJsonPath, const QString &mode) {
    return mergeSettingField(settingsJsonPath, u"connectionMode"_s, mode);
}

QString readAppearanceTheme(const QString &settingsJsonPath) {
    if (settingsJsonPath.isEmpty()) return {};
    QFile in(fileApiPath(settingsJsonPath));
    if (!in.open(QIODevice::ReadOnly)) return {};
    const auto raw = QJsonDocument::fromJson(in.readAll()).object().value(u"appearanceTheme"_s).toString().trimmed().toLower();
    return (raw == u"system"_s || raw == u"light"_s || raw == u"dark"_s) ? raw : QString{};
}

bool writeAppearanceTheme(const QString &settingsJsonPath, const QString &theme) {
    const auto norm = theme.trimmed().toLower();
    const auto clean = (norm == u"light"_s || norm == u"dark"_s || norm == u"system"_s) ? norm : u"system"_s;
    return mergeSettingField(settingsJsonPath, u"appearanceTheme"_s, clean);
}

QString readAppearanceBackdrop(const QString &settingsJsonPath) {
    if (settingsJsonPath.isEmpty()) return {};
    QFile in(fileApiPath(settingsJsonPath));
    if (!in.open(QIODevice::ReadOnly)) return {};
    const auto raw = QJsonDocument::fromJson(in.readAll()).object().value(u"appearanceBackdrop"_s).toString().trimmed().toLower();
    return (raw == u"auto"_s || raw == u"opaque"_s) ? raw : QString{};
}

bool writeAppearanceBackdrop(const QString &settingsJsonPath, const QString &backdrop) {
    const auto norm = backdrop.trimmed().toLower();
    const auto clean = (norm == u"opaque"_s || norm == u"auto"_s) ? norm : u"auto"_s;
    return mergeSettingField(settingsJsonPath, u"appearanceBackdrop"_s, clean);
}

QStringList readConfiguredCacheDirectories(const QString &settingsJsonPath) {
    QStringList out;
    if (settingsJsonPath.isEmpty()) return out;
    QFile in(fileApiPath(settingsJsonPath));
    if (!in.open(QIODevice::ReadOnly)) return out;
    const auto obj = QJsonDocument::fromJson(in.readAll()).object();
    QSet<QString> seen;
    auto add = [&](const QString &raw) {
        const auto clean = canonicalLocalPath(raw);
        if (clean.isEmpty() || !QDir::isAbsolutePath(clean) || QDir(clean).isRoot()) return;
        const auto key = clean.toLower();
        if (seen.contains(key)) return;
        seen.insert(key);
        out << clean;
    };
    add(obj.value(u"workDirectory"_s).toString());
    for (const auto &v : obj.value(u"knownWorkDirectories"_s).toArray()) add(v.toString());
    return out;
}

void sweepCrashOrphans(const QString &work, const QString &settingsJsonPath) {
    const QString runtimeDir = canonicalLocalPath(work + u"/runtime"_s);
    const QString queueDir = canonicalLocalPath(runtimeDir + u"/queue"_s);
    sweepScratchDirs(runtimeDir);
    sweepScratchDirs(queueDir);
    sweepAdbTmpEntries(canonicalLocalPath(work + u"/tmp"_s));
    const QString prefs = settingsJsonPath.isEmpty() ? (runtimeDir + u"/desktop-settings.json"_s) : settingsJsonPath;
    for (const auto &dir : readConfiguredCacheDirectories(prefs)) {
        if (dir.compare(runtimeDir, Qt::CaseInsensitive) == 0 ||
            dir.compare(queueDir, Qt::CaseInsensitive) == 0) continue;
        if (!driveOnline(dir) || !hasCacheMarker(dir)) continue;
        sweepScratchDirs(dir);
    }
}
}
