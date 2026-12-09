#include "common/test_access.h"
#include "device/adb.h"
#include "image/preview.h"
#include "media/media.h"
#include "queue/files.h"
#include "queue/store.h"
#include "runtime/local_path.h"
#include "runtime/startup.h"
#include "s01_paths.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QProcess>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>
#include <qt_windows.h>
#include <winioctl.h>
#include <cstddef>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool ok,const char *message) {
    if (!ok) throw std::runtime_error(message);
}

QByteArray read(const QString &path) {
    QFile file(path);
    require(file.open(QIODevice::ReadOnly),"read fixture");
    return file.readAll();
}

LPCWSTR wide(const QString &path) { return reinterpret_cast<LPCWSTR>(path.utf16()); }

class Junction {
public:
    Junction(const QString &path,const QString &target): path(path) {
        // A local directory junction does not require Developer Mode or a symlink privilege.
        const auto print=QDir::toNativeSeparators(target);
        const auto substitute=QStringLiteral(R"(\??\)")+print;
        struct {
            DWORD tag;
            WORD length, reserved, substituteOffset, substituteLength, printOffset, printLength;
            wchar_t names[2*MAX_PATH];
        } data{};
        const auto total=(substitute.size()+print.size()+2)*sizeof(wchar_t);
        require(total<=sizeof(data.names) && QDir().mkdir(path),"empty junction directory");
        data.tag=IO_REPARSE_TAG_MOUNT_POINT;
        data.substituteLength=substitute.size()*sizeof(wchar_t);
        data.printOffset=data.substituteLength+sizeof(wchar_t);
        data.printLength=print.size()*sizeof(wchar_t);
        data.length=8+total;
        substitute.toWCharArray(data.names);
        print.toWCharArray(data.names+substitute.size()+1);
        const auto handle=CreateFileW(wide(QDir::toNativeSeparators(path)),GENERIC_WRITE,0,nullptr,
            OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr);
        DWORD ignored=0;
        const auto ok=handle!=INVALID_HANDLE_VALUE &&
            DeviceIoControl(handle,FSCTL_SET_REPARSE_POINT,&data,data.length+8,nullptr,0,&ignored,nullptr);
        if (handle!=INVALID_HANDLE_VALUE) CloseHandle(handle);
        if (!ok) QDir().rmdir(path);
        require(ok,"create junction");
    }
    ~Junction() { QDir().rmdir(path); }
private:
    QString path;
};

void checkRuntime(const QString &root) {
    const auto direct=root+"/plain";
    const auto alias=root+"/alias";
    phoneshrink::RunPaths paths;
    paths.base=root;
    paths.work=phoneshrink::tests::directoryAtLength(direct,265);
    for (const auto &leaf : {"/runtime","/tmp","/home"})
        require(QDir().mkpath(paths.work+leaf),"create long runtime");
    require(paths.ready(),"plain NTFS runtime with paths >=260 should be ready");
    const auto cache=paths.work+"/runtime/thumbs-v1";
    require(paths.thumbnailCache()==cache && QFileInfo(cache).isDir(),"long thumbnail cache unavailable");

    const Junction linked(alias,direct);
    require(QDir().rmdir(cache),"remove the empty plain thumbnail cache");
    paths.work.replace(0,direct.size(),alias);
    require(QFileInfo(paths.work+"/runtime").isDir(),"junction fixture does not resolve");
    // B05: OneDrive/junction/symlink directories are supported as normal desktop paths.
    require(paths.ready() && !paths.thumbnailCache().isEmpty() && QFileInfo(paths.thumbnailCache()).isDir(),
            "junction ancestor should be accepted in B05");

    using namespace phoneshrink::runtime;
    require(!startupPathIssue(root.left(3),root+"/runtime").isEmpty(),"drive root was accepted");
    require(startupPathIssue(root,phoneshrink::tests::directoryAtLength(root,173)).isEmpty() &&
            !startupPathIssue(root,phoneshrink::tests::directoryAtLength(root,174)).isEmpty(),
            "startupPathIssue reserves subpath room (mediaDir <= 173 / work <= 165)");
    require(processDirectoryFits(phoneshrink::tests::directoryAtLength(root,258)) &&
            !processDirectoryFits(phoneshrink::tests::directoryAtLength(root,259)),"media CWD off by one");
    require(!fileApiPath(phoneshrink::tests::directoryAtLength(root,239)).startsWith(QStringLiteral(R"(\\?\)")) &&
            fileApiPath(phoneshrink::tests::directoryAtLength(root,240)).startsWith(QStringLiteral(R"(\\?\)")),
            "fileApiPath extended-length threshold is 240 chars");

    // Offline end-to-end verification of the bundled official ADB binary (ADB_USB=0, zero USB touches):
    // 1. version exits cleanly;
    // 2. AdbService::start(false) starts official adb with -L tcp:localhost:<port>, passes TCP readiness probe,
    //    polls `devices -l` cleanly (listening == true, 0 devices), and leaves no orphan daemon after stop();
    // 3. rapid stop() -> start(false) restarts cleanly without swallowing the reconnect.
    const auto located=phoneshrink::RunPaths::locate();
    require(QFileInfo(located.adb).isFile(),"bundled official adb.exe missing");
    {
        QProcess probe;
        probe.setProcessEnvironment(located.environment());
        probe.setWorkingDirectory(root);
        probe.setStandardInputFile(QProcess::nullDevice());
        probe.start(located.adb,{"version"});
        require(probe.waitForStarted(3000) && probe.waitForFinished(5000) &&
                probe.exitStatus()==QProcess::NormalExit && probe.exitCode()==0,
                "official adb.exe version probe did not exit cleanly");
        const auto out=probe.readAllStandardOutput();
        require(out.contains("Android Debug Bridge"),"unexpected adb version output");
    }
    {
        auto realPaths=located;
        realPaths.work=root+"/real-adb-offline";
        realPaths.adbHome=realPaths.work+"/runtime/adb/usb-identity";
        for (const auto &leaf : {"/runtime","/tmp","/home"})
            require(QDir().mkpath(realPaths.work+leaf),"create isolated real-adb work dir");
        const auto env=realPaths.environment();
        require(!env.value("HOME").contains('/') && !env.value("TEMP").contains('/') &&
                !env.value("TMP").contains('/') && !env.value("CUDA_CACHE_PATH").contains('/'),
                "RunPaths::environment must use native Windows separators");
        if (!realPaths.ffprobe.isEmpty()) {
            const auto ffprobeDir=QDir::toNativeSeparators(QFileInfo(realPaths.ffprobe).absolutePath());
            require(env.value("PATH").contains(ffprobeDir,Qt::CaseInsensitive),
                    "RunPaths::environment must include ffprobe directory in PATH");
        }
        phoneshrink::AdbService adb(realPaths);
        const auto waitFor=[](const auto &pred,int timeoutMs) {
            QElapsedTimer t; t.start();
            while (!pred() && t.elapsed()<timeoutMs) {
                QCoreApplication::processEvents(QEventLoop::AllEvents,20);
                QThread::msleep(10);
            }
            return pred();
        };
        const auto portClosed=[](quint16 port) {
            QTcpSocket sock;
            sock.connectToHost(QHostAddress::LocalHost,port);
            const bool opened=sock.waitForConnected(250);
            sock.abort();
            return !opened;
        };
        adb.start(false);
        require(waitFor([&]{return phoneshrink::TestAccess<>::adbListening(adb);},10000) && adb.active(),
                "real official adb.exe must reach listening state in offline ADB_USB=0 mode");
        const quint16 firstPort=phoneshrink::TestAccess<>::adbPort(adb);
        require(firstPort!=0 && firstPort!=5037 && adb.devices.isEmpty(),
                "real official adb.exe offline mode must bind an ephemeral non-5037 port with 0 devices");
        require(!QFileInfo::exists(realPaths.adbHome),
                "AdbService::start must not create unused usb-identity directory");

        // Rapid stop() -> start(false) verifies P2-4 reconnect handling.
        adb.stop();
        adb.start(false);
        require(waitFor([&]{return phoneshrink::TestAccess<>::adbListening(adb);},10000) && adb.active(),
                "rapid stop()->start(false) must restart official adb cleanly");
        const quint16 secondPort=phoneshrink::TestAccess<>::adbPort(adb);
        require(secondPort!=0 && secondPort!=5037,"restarted adb bound valid ephemeral port");
        adb.stop();
        require(waitFor([&]{return !adb.active();},5000),"official adb stopped cleanly");
        require(portClosed(firstPort) && portClosed(secondPort),
                "no orphan adb daemon may remain listening on either ephemeral port after stop()");
        std::printf("real official adb.exe offline e2e: ports %u -> %u listening=1, orphan=0\n",
                    firstPort,secondPort);
    }
}

void checkPreview(const QString &root) {
    const auto directory=phoneshrink::tests::directoryAtLength(root,265);
    require(QDir().mkpath(directory),"create long preview directory");
    QImage scene(36,24,QImage::Format_RGB32);
    scene.fill(qRgb(19,82,171));
    scene.setPixel(18,12,qRgb(253,31,88));
    const phoneshrink::image::Cancel live=false;
    for (const auto &[suffix,format] : {std::pair{"png",phoneshrink::image::Format::Png},
                                       std::pair{"jpg",phoneshrink::image::Format::Jpeg}}) {
        const auto shortPath=root+"/sample."+suffix, longPath=directory+"/sample."+suffix;
        const auto dirtyLongPath=directory+"/.//sample."+suffix;
        require(scene.save(shortPath) && QFile::copy(shortPath,longPath),"save short and long preview fixtures");
        const auto expected=phoneshrink::image::readPreview(shortPath,format,{20,16},{12,10},live);
        const auto actual=phoneshrink::image::readPreview(longPath,format,{20,16},{12,10},live);
        const auto dirtyActual=phoneshrink::image::readPreview(dirtyLongPath,format,{20,16},{12,10},live);
        require(!expected.fit.isNull() && !expected.detail.isNull() && actual.fit==expected.fit &&
                actual.detail==expected.detail && dirtyActual.fit==expected.fit && dirtyActual.detail==expected.detail,
                "long PNG/JPEG preview changed fitted or detail pixels");
    }
}

int lockChild(const QString &work) {
    QLockFile::LockError error;
    const auto lock=phoneshrink::runtime::lockApplicationDirectory(work,error);
    return lock ? 0 : error==QLockFile::LockFailedError ? 3 : 2;
}

void checkLock(const QString &root) {
    using namespace phoneshrink::runtime;
    const auto work=phoneshrink::tests::directoryAtLength(root,250), other=root+"/second";
    require(QDir().mkpath(work+"/runtime") && QDir().mkpath(other+"/runtime"),"create lock fixtures");
    QLockFile::LockError error;
    auto first=lockApplicationDirectory(work,error);
    require(first && error==QLockFile::NoError && first->staleLockTime()==30000,"first lock failed");
    const auto path=work+"/runtime/app.lock";
    const auto owner=read(path);
    const auto contender=[](const QString &work) {
        QProcess child;
        child.start(QCoreApplication::applicationFilePath(),{"lock-child",work});
        require(child.waitForStarted(3000) && child.waitForFinished(5000) &&
                child.exitStatus()==QProcess::NormalExit,"lock contender did not finish");
        return child.exitCode();
    };
    require(contender(work)==3 && first->isLocked() && read(path)==owner,"live lock was lost or modified");
    require(contender(other)==0,"another install was blocked");
    first.reset();
    require(!QFileInfo::exists(path) && contender(work)==0,"runtime did not unlock for the next instance");

    {
        for (const qsizetype rootLen : {245, 256}) {
            const auto queueRoot=phoneshrink::tests::directoryAtLength(root+QString("/store-%1").arg(rootLen),rootLen);
            const auto queueLock=queueRoot+"/queue.lock";
            require(QDir().mkpath(QFileInfo(queueRoot).absolutePath()),
                    "prepare long-path Store fixture");
            if (rootLen==256) require(queueLock.size()>=265,"expected Store queue.lock >= 265 chars");
            {
                phoneshrink::queue::Store store(queueRoot);
                require(store.open() && store.error.isEmpty(),"open Store at long path");
                require(phoneshrink::queue::presence(queueLock)==phoneshrink::queue::Presence::Present,
                        "Store lock missing while open");
                phoneshrink::queue::Store contenderStore(queueRoot);
                require(!contenderStore.open(),"concurrent Store was not blocked by long-path lock");
            }
            require(phoneshrink::queue::presence(queueLock)==phoneshrink::queue::Presence::Missing,
                    "Store destructor leaked long-path queue.lock");
            {
                phoneshrink::queue::Store reopened(queueRoot);
                require(reopened.open() && reopened.error.isEmpty(),"reopen Store after long-path unlock");
            }
            require(phoneshrink::queue::presence(queueLock)==phoneshrink::queue::Presence::Missing,
                    "reopened Store destructor leaked long-path queue.lock");
        }
    }
    {
        const auto prefsDir=phoneshrink::tests::directoryAtLength(root+"/prefs",256);
        require(QDir().mkpath(prefsDir),"create long-path desktop-settings.json directory");
        const auto jsonPath=prefsDir+"/desktop-settings.json";
        require(writeConnectionMode(jsonPath,"mtp"),"write long-path connectionMode");
        require(readConnectionMode(jsonPath)=="mtp","read back long-path connectionMode");
        require(writeConnectionMode(jsonPath,"adb") && readConnectionMode(jsonPath)=="adb",
                "overwrite long-path connectionMode cleanly");
    }

    {
        const auto defDir=root+"/default-data";
        const auto plain=resolveWorkspace({"PhoneShrink"},defDir);
        require(plain.ok() && !plain.requested && plain.path==QDir::cleanPath(defDir),"default workspace");
        const auto custom=resolveWorkspace({"PhoneShrink","--workspace",root+"/custom-ws"},defDir);
        require(custom.ok() && custom.requested && custom.path==QDir::cleanPath(root+"/custom-ws"),"--workspace <dir>");
        const auto eq=resolveWorkspace({"PhoneShrink","--workspace="+root+"/custom-eq"},defDir);
        require(eq.ok() && eq.requested && eq.path==QDir::cleanPath(root+"/custom-eq"),"--workspace=<dir>");
        require(!resolveWorkspace({"PhoneShrink","--workspace",root.left(3)},defDir).ok(),"reject drive root workspace");
        require(!resolveWorkspace({"PhoneShrink","--workspace",root+"/a","--workspace",root+"/b"},defDir).ok(),"reject duplicate --workspace");
    }
}
}

int main(int argc,char **argv) {
    QCoreApplication app(argc,argv);
    const auto args=app.arguments();
    if (args.size()!=3) return 2;
    if (args[1]=="lock-child") return lockChild(args[2]);
    try {
        const auto root=QFileInfo(args[2]).absoluteFilePath();
        require(QDir().mkdir(root),"create isolated test directory");
        if (args[1]=="s01-runtime") checkRuntime(root);
        else if (args[1]=="s01-preview") checkPreview(root);
        else if (args[1]=="s01-lock") checkLock(root);
        else return 2;
    } catch (const std::exception &error) {
        std::fprintf(stderr,"%s\n",error.what());
        return 1;
    }
    return 0;
}
