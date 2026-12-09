#pragma once

#include <QLockFile>
#include <QStringList>
#include <memory>

namespace phoneshrink::runtime {
struct WorkspaceOption {
    bool requested = false;
    QString path;
    QString error;
    bool ok() const { return error.isEmpty() && !path.isEmpty(); }
};

QString defaultDataDirectory(const QString &appDirectory);
WorkspaceOption resolveWorkspace(const QStringList &args, const QString &defaultDir);
QString startupPathIssue(const QString &appDirectory, const QString &mediaDirectory);
std::unique_ptr<QLockFile> lockApplicationDirectory(const QString &work, QLockFile::LockError &error);
QString readConnectionMode(const QString &settingsJsonPath);
bool writeConnectionMode(const QString &settingsJsonPath, const QString &mode);
QString readAppearanceTheme(const QString &settingsJsonPath);
bool writeAppearanceTheme(const QString &settingsJsonPath, const QString &theme);
QString readAppearanceBackdrop(const QString &settingsJsonPath);
bool writeAppearanceBackdrop(const QString &settingsJsonPath, const QString &backdrop);
QStringList readConfiguredCacheDirectories(const QString &settingsJsonPath);
void sweepCrashOrphans(const QString &work, const QString &settingsJsonPath = {});
}
