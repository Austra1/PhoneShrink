#include "runtime/layout.h"
#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>

namespace phoneshrink::runtime {
bool isPortable() {
    const QDir appDir(QCoreApplication::applicationDirPath());
    if (QFileInfo(appDir.filePath(QStringLiteral("tools"))).isDir()) return true;
#ifdef PHONESHRINK_PORTABLE_RELEASE
    return true;
#else
    return false;
#endif
}

QString installRoot() {
    if (isPortable()) return QCoreApplication::applicationDirPath();
#ifdef PHONESHRINK_DEV_ROOT_HEX
    const auto path = QString::fromUtf8(QByteArray::fromHex(PHONESHRINK_DEV_ROOT_HEX));
    if (QDir::isAbsolutePath(path) && QFileInfo(path).isDir()) return QDir::cleanPath(path);
#endif
    return QCoreApplication::applicationDirPath();
}
}
