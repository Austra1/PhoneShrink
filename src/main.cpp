#include "mtp/transaction.h"
#include "queue/image_backend.h"
#include "runtime/layout.h"
#include "runtime/local_path.h"
#include "runtime/startup.h"
#include "ui/appearance/theme.h"
#include "ui/browser.h"
#include "ui/dialogs.h"
#include "ui/product.h"
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QImageReader>
#include <QMessageBox>
#include <QTimer>

using namespace Qt::StringLiterals;
namespace {
QString ensureWorkspaceDirectories(const phoneshrink::RunPaths &paths) {
    if (const auto issue = phoneshrink::runtime::startupPathIssue(QCoreApplication::applicationDirPath(), paths.work + u"/runtime"_s); !issue.isEmpty())
        return issue;
    for (const auto &dir : {paths.work, paths.work + u"/home"_s, paths.work + u"/tmp"_s, paths.work + u"/runtime"_s})
        if (!QDir().mkpath(phoneshrink::runtime::fileApiPath(dir)) || !phoneshrink::runtime::plainDirectory(dir))
            return u"无法创建或访问数据目录，请检查写入权限：\n"_s + QDir::toNativeSeparators(dir);
    return {};
}
} // namespace

int main(int argc, char **argv) {
#ifdef PHONESHRINK_PORTABLE_RELEASE
    for (const auto *name : {"QT_PLUGIN_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH", "QT_QPA_PLATFORM",
                             "QT_QPA_GENERIC_PLUGINS", "QT_STYLE_OVERRIDE", "QT_QPA_PLATFORMTHEME"}) qunsetenv(name);
#endif
    QApplication app(argc, argv);
    QImageReader::setAllocationLimit(640);
    app.setApplicationName(u"PhoneShrink"_s);
    app.setApplicationVersion(QStringLiteral(PHONESHRINK_VERSION));
    phoneshrink::appearance::install(app);
    QIcon icon;
    for (const int sz : {16, 24, 32, 48, 64, 128, 256}) icon.addFile(u":/phoneshrink/app-icon/%1.png"_s.arg(sz), {sz, sz});
    app.setWindowIcon(icon);

    const auto args = app.arguments();
    auto ws = phoneshrink::runtime::resolveWorkspace(args, {});
    if (!ws.requested && ws.error.isEmpty())
        ws = phoneshrink::runtime::resolveWorkspace(args, phoneshrink::runtime::defaultDataDirectory(app.applicationDirPath()));
    if (!ws.ok()) { phoneshrink::showMessage(nullptr, QMessageBox::Critical, u"无法启动 PhoneShrink"_s, ws.error); return 2; }

    auto paths = phoneshrink::RunPaths::locate();
    paths.work = ws.path;
    paths.adbHome = paths.work + u"/runtime/adb/usb-identity"_s;
    if (const auto issue = ensureWorkspaceDirectories(paths); !issue.isEmpty()) {
        phoneshrink::showMessage(nullptr, QMessageBox::Critical, u"无法启动 PhoneShrink"_s, issue); return 2;
    }

    QLockFile::LockError lockError = QLockFile::NoError;
    auto appLock = phoneshrink::runtime::lockApplicationDirectory(paths.work, lockError);
    if (!appLock) {
        phoneshrink::showMessage(nullptr, QMessageBox::Critical, u"无法启动 PhoneShrink"_s, lockError == QLockFile::LockFailedError
            ? u"PhoneShrink 已在当前数据目录运行。"_s : u"无法锁定数据目录，请检查写入权限：\n"_s + QDir::toNativeSeparators(paths.work));
        return 2;
    }

    const auto prefsPath = paths.work + u"/runtime/desktop-settings.json"_s;
    phoneshrink::runtime::sweepCrashOrphans(paths.work, prefsPath);

    // Apply saved appearance preferences before constructing windows so first frame matches theme/backdrop.
    if (const auto savedBackdrop = phoneshrink::runtime::readAppearanceBackdrop(prefsPath); !savedBackdrop.isEmpty()) {
        phoneshrink::appearance::setBackdropPreference(phoneshrink::appearance::backdropPreferenceFromString(savedBackdrop));
    }
    if (const auto savedTheme = phoneshrink::runtime::readAppearanceTheme(prefsPath); !savedTheme.isEmpty()) {
        phoneshrink::appearance::setThemePreference(phoneshrink::appearance::themePreferenceFromString(savedTheme));
    }

    phoneshrink::mtp::Library mtp(nullptr, phoneshrink::mtp::makeWpdDriver);
    phoneshrink::Browser browser(paths);
    using Access = phoneshrink::queue::PhoneSource::Access;
    phoneshrink::queue::PhoneSource source(browser.readService(), Access::ReadWrite), trial(browser.readService(), Access::ReadOnly);
    const phoneshrink::media::Tools tools{paths.base, paths.work + u"/runtime"_s, paths.ffmpeg, paths.ffprobe, paths.ffplay, paths.work};
    const auto images = std::make_shared<phoneshrink::queue::LocalImageProcessor>();
    phoneshrink::mtp::TransactionWriter writer(mtp, true);
    phoneshrink::queue::Queue queue(paths.work + u"/runtime/queue"_s, tools, source, images, &mtp, &writer);
    QObject::connect(&browser.readService(), &phoneshrink::AdbService::changed, &queue, &phoneshrink::queue::Queue::transportChanged);
    QObject::connect(&mtp, &phoneshrink::mtp::Library::devicesChanged, &queue, &phoneshrink::queue::Queue::transportChanged);

    phoneshrink::Product product(browser, queue, trial, tools, prefsPath, images, &writer);
    const auto selected = phoneshrink::runtime::readConnectionMode(prefsPath);
    const auto saved = selected == u"mtp"_s ? std::optional{phoneshrink::ConnectionMode::Mtp}
                     : selected == u"adb"_s ? std::optional{phoneshrink::ConnectionMode::Adb} : std::nullopt;

    browser.show();
    const bool autoStart = !args.contains(u"--no-auto-usb"_s);
    QTimer::singleShot(0, &browser, [&browser, &product, &paths, &mtp, prefsPath, saved, autoStart] {
        browser.enableConnections(mtp, [&browser, &product, &paths, prefsPath](phoneshrink::ConnectionMode mode) {
            if (mode == phoneshrink::ConnectionMode::Adb) {
                if (!QFileInfo(paths.adb).isFile()) {
                    phoneshrink::showMessage(&browser, QMessageBox::Warning, u"USB 调试不可用"_s,
                        u"未找到内置 adb.exe（%1）。请使用「文件传输（MTP）」或重新解压完整安装包。"_s.arg(QDir::toNativeSeparators(paths.adb)));
                    return false;
                }
            }
            if (!product.selectConnectionMode(mode)) return false;
            phoneshrink::runtime::writeConnectionMode(prefsPath, mode == phoneshrink::ConnectionMode::Mtp ? u"mtp"_s : u"adb"_s);
            return true;
        }, saved, autoStart);
    });
    return app.exec();
}
