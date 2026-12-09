#include "catalog/preview.h"
#include "device/protocol.h"
#include "mtp/library.h"
#include "queue/queue.h"
#include "queue/nonroot_replace.h"
#include "queue/window.h"
#include <QApplication>
#include <QMessageBox>
#include <QPushButton>
#include <QTimer>
#include <QProcess>
#include "runtime/local_path.h"
#include <windows.h>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QThread>
#include <QThreadPool>
#include <QSemaphore>
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <cstdlib>
#include <thread>

using namespace phoneshrink;
namespace q=phoneshrink::queue;
namespace m=phoneshrink::media;
namespace {
const DeviceRef adbNow{"session-new","fake-serial",2,Connection::Ready,"Fixture model"};
const DeviceRef adbOld{"session-old","fake-serial",1,Connection::Ready,"Fixture model"};
const MtpDeviceRef mtpNow{{"fake-mtp","fake-pnp","Fixture model"},"mtp-current",Connection::Ready};
constexpr quint64 oldTime=126227808000000000ULL; // 2001-01-01T00:00:00Z
constexpr quint64 adbTime=133590411960000000ULL; // 2024-05-01T12:46:36Z
const QString finalTimeCheck="导出文件修改时间（MTP）";
const QString adbTimeCheck="导出文件修改时间（ADB）";
const m::Cancel never{false};

void check(bool okay,const QString &why) {
    if (!okay) { fprintf(stderr,"FAIL: %s\n",why.toUtf8().constData()); std::exit(1); }
}
void pass(const char *what) { puts(what); fflush(stdout); }
bool until(const std::function<bool()> &ready,int timeout=30000) {
    QElapsedTimer t; t.start();
    while (!ready() && t.elapsed()<timeout) {
        QCoreApplication::processEvents();
        QThread::msleep(4);
    }
    return ready();
}
quint64 diskTime(const QString &path,bool requireNtfs=false) {
    const auto native=QDir::toNativeSeparators(path);
    const auto handle=CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()),FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
    if (handle==INVALID_HANDLE_VALUE) return 0;
    FILETIME stamp{};
    wchar_t fs[20]{};
    const auto ok=(!requireNtfs || (GetVolumeInformationByHandleW(handle,nullptr,0,nullptr,nullptr,nullptr,fs,20) &&
        wcscmp(fs,L"NTFS")==0)) && GetFileTime(handle,nullptr,nullptr,&stamp);
    CloseHandle(handle);
    return ok ? (quint64(stamp.dwHighDateTime)<<32)|stamp.dwLowDateTime : 0;
}
qint64 liveSize(const QString &path) {
    const auto native = runtime::fileApiPath(path);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER size{};
    const auto ok = GetFileSizeEx(handle, &size);
    CloseHandle(handle);
    return ok ? size.QuadPart : -1;
}
bool setTime(const QString &path,const QDateTime &time) {
    QFile file(path);
    return file.open(QIODevice::ReadWrite) && file.setFileTime(time,QFileDevice::FileModificationTime);
}
QDateTime adbFixtureTime() { return QDateTime::fromString("2024-05-01T12:46:36Z",Qt::ISODate); }
QByteArray adbStatTime(const QByteArray &name) {
    if (name.contains("fraction-time.mp4") || name.contains("disabled-time.mp4"))
        return "2024-05-01 18:31:36.123456789 +0545";
    if (name.contains("ambiguous-time.mp4"))
        return "2024-05-01 12:46:36.123456789";
    return "2024-05-01 12:46:36 +0000";
}
QByteArray get(const QString &path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
}
FileObservation adbFile(const QByteArray &leaf,quint64 size) {
    return {"/storage/emulated/0","/storage/emulated/0/DCIM/"+leaf,size,100,23,1714567596,adbStatTime(leaf)};
}
} // namespace

struct P1TransferTag {};
template<> struct phoneshrink::TestAccess<P1TransferTag> {
static void inject(AdbService &adb,const RunPaths &paths,const QString &fixture) {
    adb.listening=true;
    adb.session=adbNow.sessionId;
    adb.devices={adbNow};
    auto env=paths.environment();
    // The mock client is this Qt test EXE, not the bundled standalone ADB.
    env.insert("PATH",qEnvironmentVariable("PATH"));
    env.insert("PS_P1_FAKE_ADB",fixture);
    adb.server.setProcessEnvironment(env);
}
static void writeBytes(const QString &path,const QByteArray &bytes,QIODevice::OpenMode mode=QIODevice::NewOnly) {
    QFile f(path);
    check(f.open(QIODevice::WriteOnly|mode) && f.write(bytes)==bytes.size(),"write "+path);
}
static int recoveryClient(const QStringList &args,const QString &bash) {
    if (args.size()<7 || args[1]!="-L" || !args[2].startsWith("tcp:localhost:") || args[3]!="-t" || args[4]!="2" ||
        !QFileInfo::exists("s09-fake-device") || QFileInfo(bash).fileName()!="bash.exe") return 92;
    if (args[5]=="push" && args.size()==9 && args[6]=="-Z") {
        const QString localPath = args[7], remotePath = args[8];
        if (!remotePath.startsWith("/data/local/tmp/phoneshrink-nr-")) return 93;
        const QString leaf = remotePath.section('/', -1);
        if (leaf!="replace.next" && leaf!="replace" && leaf!="upload") return 93;
        if (leaf=="upload" && QFileInfo::exists("s06-nr-upload-fail")) return 74;
        QFile in(localPath);
        if (!in.open(QIODevice::ReadOnly)) return 93;
        QByteArray data = in.readAll();
        if (leaf=="replace.next" && QFileInfo::exists("tamper") && !data.isEmpty()) data[0]='!';
        QFile staged("remote/"+leaf);
        if (!staged.open(QIODevice::WriteOnly|QIODevice::Truncate)) return 93;
        if (staged.write(data)!=data.size() || !staged.flush()) return 93;
        return 0;
    }
    if (args[5]=="pull" && args.size()==9 && args[6]=="-Z" && args[7].endsWith("/recover.mp4")) {
        writeBytes(args[8],get("partial"),QIODevice::ExistingOnly|QIODevice::Truncate);
        return 0;
    }
    if (args[5]!="shell" || args.size()!=9) return 94;
    auto script=args[8].toUtf8();
    if (script.contains("exec ./replace inspect")) {
        if (QFileInfo::exists("s06-nr")) {
            if (QFileInfo::exists("s06-nr-inspect-13")) return 13;
            puts("OLD");
            return 0;
        }
        if (get("remote/replace")!=get("helper-new") || get("remote/intent")!="original-intent" ||
            get("remote/upload")!="new-data") return 95;
        const auto digest=QCryptographicHash::hash(get("partial"),QCryptographicHash::Sha256).toHex();
        printf("PARTIAL %s\n",digest.constData());
        return 0;
    }
    if (script.contains("exec ./replace write")) {
        if (QFileInfo::exists("s06-nr-upload-fail")) writeBytes("unexpected-write","1",QIODevice::Truncate);
        if (QFileInfo::exists("s06-nr-write-13")) return 13;
        if (QFileInfo::exists("s06-nr-write-40")) return 40;
        if (QFileInfo::exists("s06-nr-write-6")) return 6;
        puts("DONE");
        return 0;
    }
    if (script.contains("am broadcast")) {
        if (QFileInfo::exists("s06-nr")) writeBytes("am-broadcast.txt",script,QIODevice::Truncate);
        const auto data=get("remote/upload");
        if (data.isEmpty()) return 95;
        const char *tag=QFileInfo::exists("s06-nr-scan-fail") ? "CHECKED_NO_SCAN" : "CHECKED";
        printf("%lld|1714567596|100|23|81a4|2024-05-01 12:46:36.000000000 +0000\n%s\n",
               static_cast<long long>(data.size()),tag);
        return 0;
    }
    if (QFileInfo::exists("s06-nr") && script.contains("echo CLEANED")) {
        if (QDir("remote").exists()) QDir("remote").removeRecursively();
        puts("CLEANED");
        return 0;
    }
    if (QFileInfo::exists("s06-nr-discard-fail") && script.contains("echo GONE")) return 42;
    if (!script.startsWith("d='/data/local/tmp/phoneshrink-nr-") ||
        !(script.contains("echo RESUME") || script.contains("sha \"$d/upload\"") ||
          (QFileInfo::exists("s06-nr") && (script.contains("echo GONE") || script.contains("chmod 700 \"$d/replace\""))))) return 96;
    // Run the production prepare/discard shell on an isolated filesystem. Substitute only
    // the workstation's test directory, UID, df probe, and Android ABI/SDK probes.
    script.replace(0,script.indexOf('\n'),"d=$(pwd -P)/remote");
    script.replace("export PATH=/system/bin LC_ALL=C",
        "export PATH=/usr/bin LC_ALL=C\n"
        "getprop() { case \"$1\" in ro.product.cpu.abilist|ro.product.cpu.abi) echo arm64-v8a;; *) echo 30;; esac; }\n"
        "df() { if [ -e s06-nr-low-space ]; then echo 'fs 1000 0 100 90% /data/local/tmp'; else echo 'fs 9999999 0 9999999 0% /data/local/tmp'; fi; }");
    script.replace("= 2000 ]","= \"$(id -u)\" ]");
    script.replace("= \"$uid:700\"","= \"$(id -u):700\"");
    script.replace("= \"$uid:1\"","= \"$(id -u):1\"");
    QProcess shell;
    shell.setProcessChannelMode(QProcess::ForwardedChannels);
    shell.start(bash,{"--noprofile","--norc","-s"});
    if (!shell.waitForStarted(3000)) return 97;
    shell.write(script);
    shell.closeWriteChannel();
    return shell.waitForFinished(5000) && shell.exitStatus()==QProcess::NormalExit ? shell.exitCode() : 98;
}

static void nonRootRecovery(const QString &base,const QString &bash) {
    auto dev=adbNow;
    dev.model="Test Phone";
    auto path=adbFile("recover.mp4",16);
    auto allowedMedia=path; allowedMedia.path="/storage/emulated/0/Android/media/com.whatsapp/recover.mp4";
    auto allowedNested=path; allowedNested.path="/storage/emulated/0/DCIM/aNdRoId/recover.mp4";
    auto rejectedData=path; rejectedData.path="/storage/emulated/0/Android/data/com.app/recover.mp4";
    auto rejectedObb=path; rejectedObb.path="/storage/emulated/0/Android/obb/com.app/recover.mp4";
    auto rejectedSandbox=path; rejectedSandbox.path="/storage/emulated/0/Android/sandbox/com.app/recover.mp4";
    check(q::phoneCandidate(dev,allowedMedia) && q::phoneCandidate(dev,allowedNested) && q::phoneCandidate(dev,path) &&
          !q::phoneCandidate(dev,rejectedData) && !q::phoneCandidate(dev,rejectedObb) && !q::phoneCandidate(dev,rejectedSandbox),
          "allow Android/media and non-root Android segment while rejecting Android/data|obb|sandbox");
    for (const bool cancel : {false,true}) {
        RunPaths paths=RunPaths::locate();
        paths.work=base+(cancel ? "/cancel" : "/resume");
        paths.adb=QCoreApplication::applicationFilePath();
        const auto local=paths.work+"/runtime";
        const auto remote=local+"/remote";
        for (const auto &dir:{remote,paths.work+"/home",paths.work+"/tmp"}) check(QDir().mkpath(dir),"isolated recovery folder");
        QProcess chmod;
        chmod.setWorkingDirectory(local);
        chmod.start(bash,{"--noprofile","--norc","-c","/usr/bin/chmod 700 remote"});
        check(chmod.waitForFinished(5000) && !chmod.exitCode(),"prepare owned fixture remote directory");
        writeBytes(local+"/s09-fake-device","test");
        writeBytes(local+"/helper-new","new executable");
        writeBytes(remote+"/replace","new executable");
        writeBytes(remote+"/intent","original-intent");
        writeBytes(remote+"/upload","new-data");
        writeBytes(local+"/source.bin","old-data-original");
        writeBytes(local+"/partial","new-data-original");
        auto env=paths.environment();
        env.insert("PATH",qEnvironmentVariable("PATH"));
        env.insert("PS_S09_NR_BASH",bash);
        AdbService adb(paths);
        adb.listening=true;
        adb.session=dev.sessionId;
        adb.devices={dev};
        adb.server.setProcessEnvironment(env);
        auto job=q::Job{};
        job.device=dev; job.source=path; job.mode=q::OutputMode::PhoneReplace; job.writePhase=1;
        job.attempt=q::freshId();
        job.original=q::observe(local+"/source.bin",never).stamp;
        job.asset=q::observe(remote+"/upload",never).stamp;
        job.source.bytes=quint64(job.original.bytes);
        const auto output=local+"/output";
        writeBytes(output,"new-data");
        auto runner=std::make_unique<q::NonRootReplace>(adb,local+"/helper-new");
        std::optional<q::PullResult> done;
        const auto run=[&]{runner->run(job,output,[&](q::PullResult r){done=std::move(r);});};
        auto *pool=QThreadPool::globalInstance();
        QSemaphore entered,release;
        const auto oldLimit=pool->maxThreadCount();
        if (cancel) {
            pool->setMaxThreadCount(1);
            pool->start([&]{entered.release(); release.acquire();});
            check(entered.tryAcquire(1,2000),"hold the recovery worker deterministically");
        }
        run();
        check(until([&]{return (runner->command && !runner->command->pullTarget.isEmpty()) || done.has_value();},9000) &&
              !done && runner->command->pullTarget.contains("recover-"),QString("partial recovery uses growth-aware pull: ")+
              (done ? done->error : QString{}));
        if (cancel) {
            check(until([&]{return runner->recoveryCancel || done.has_value();}) && !done,"local recovery future queued");
            auto future=runner->recoveryCheck;
            auto token=runner->recoveryCancel;
            const auto recovered=runner->recovery->fileName();
            std::jthread unblock([&]{QThread::msleep(150); release.release();});
            runner.reset();
            unblock.join();
            pool->waitForDone();
            pool->setMaxThreadCount(oldLimit);
            check(*token && future.isFinished() && !future.result() && !QFileInfo::exists(recovered) && !done,
                  "destruction cancels and joins local recovery before removing temp or dispatching a write");
        } else {
            check(until([&]{return done.has_value();},9000) && done->error.isEmpty() &&
                  done->adbResult && done->adbResult->bytes==quint64(job.asset.bytes),
                  "verified partial recovery returns a matching ordinary-view observation");
        }
        check(get(remote+"/replace")==get(local+"/helper-new") && get(remote+"/intent")=="original-intent" &&
              get(remote+"/upload")=="new-data" && !adb.active(),
              "recovery completes cleanly with no real ADB server");
    }

    // R6-35 + B05 Bug #4: 64-bit host-computed needKiB + awk comparison avoids Android mksh 32-bit overflow (>= 2 GiB),
    // and dynamic shellTimeoutMs() scales cleanly for large 4K files.
    {
        RunPaths paths=RunPaths::locate();
        paths.work=base+"/r6-35-space";
        for (const auto &dir:{paths.work+"/runtime",paths.work+"/home",paths.work+"/tmp"}) check(QDir().mkpath(dir),"R6-35 dir");
        AdbService adb(paths);
        q::NonRootReplace nr(adb);
        const struct { qint64 bytes; qint64 expectedKiB; } cases[] = {
            {qint64(2684354560LL), 2883584LL}, // 2.5 GiB (overflows 32-bit signed b+1023 in mksh)
            {qint64(4831838208LL), 4980736LL}, // 4.5 GiB (overflows 32-bit unsigned too)
        };
        const auto runSpaceCheck=[&](const QByteArray &ctx,const QByteArray &dfOut) {
            QProcess sh;
            sh.start(bash,{"--noprofile","--norc"});
            check(sh.waitForStarted(5000),"R6-35 start bash");
            QByteArray script = ctx;
            script.replace("export PATH=/system/bin LC_ALL=C",
                "export PATH=/usr/bin LC_ALL=C\n"
                "id() { echo 2000; }\n"
                "getprop() { case \"$1\" in ro.product.cpu.abilist|ro.product.cpu.abi) echo arm64-v8a;; *) echo 30;; esac; }\n"
                "df() { printf '%s\\n' " + quotePath(dfOut) + "; }");
            script += "\ndf_info /data/local/tmp || exit 42\nge_uint \"$df_free\" \"$need\" || exit 44\n";
            sh.write(script);
            sh.closeWriteChannel();
            check(sh.waitForFinished(5000) && sh.exitStatus()==QProcess::NormalExit,"R6-35 finish bash");
            return sh.exitCode();
        };
        for (const auto &c : cases) {
            q::Job j;
            j.device=dev; j.source=path; j.mode=q::OutputMode::PhoneReplace; j.attempt=q::freshId();
            j.original={c.bytes+1024,QByteArray(32,'o')};
            j.asset={c.bytes,QByteArray(32,'a')};
            nr.job=j; nr.directory="/data/local/tmp/phoneshrink-nr-test"; nr.helperDigest=QByteArray(64,'1');
            const auto nrCtx=nr.context();
            const QByteArray expectedNeed="need='"+QByteArray::number(c.expectedKiB)+"'\n";
            check(nrCtx.contains(expectedNeed),
                  "R6-35 host computes exact 64-bit needKiB for NonRootReplace");
            check(!nrCtx.contains("$(("),
                  "R6-35 generated context contains no 32-bit mksh arithmetic");
            check(!nrCtx.contains("awk") && nrCtx.contains("df -P -k"),
                  "F-P0-06: NonRootReplace context uses df -P -k and zero awk (Android 8 compatible)");
            check(nr.shellTimeoutMs()>300000 && nr.shellTimeoutMs()<=3600000,
                  "B05+F-P0-07 dynamic shellTimeoutMs scales above 5 min for >2 GiB videos");
            // Test BOTH normal POSIX single-line df AND wrapped 2-line OEM df output!
            check(runSpaceCheck(nrCtx,"Filesystem 1024-blocks Used Available Capacity Mounted on\n/dev/block/dm-5 999999 899999 100000 90% /data")==44,
                  "R6-35 low free space (100000 KiB) must exit 44");
            check(runSpaceCheck(nrCtx,"Filesystem 1024-blocks Used Available Capacity Mounted on\n/dev/block/platform/soc/1d84000.ufshc/by-name/userdata\n  9999999 100000 " + QByteArray::number(c.expectedKiB-1) + " 1% /data")==44,
                  "F-P0-06 wrapped df 1 KiB short must exit 44");
            check(runSpaceCheck(nrCtx,"Filesystem 1024-blocks Used Available Capacity Mounted on\n/dev/block/platform/soc/1d84000.ufshc/by-name/userdata\n  9999999 100000 " + QByteArray::number(c.expectedKiB) + " 1% /data")==0,
                  "F-P0-06 wrapped df exact needKiB must pass");
            check(runSpaceCheck(nrCtx,"Filesystem 1024-blocks Used Available Capacity Mounted on\n/dev/block/dm-5 9000000000 4000000000 5000000000 45% /data")==0,
                  "F-P0-06 >2TiB free space (exceeds 32-bit KiB) must pass in pure POSIX ge_uint");
            check(runSpaceCheck(nrCtx,"Filesystem 1024-blocks Used Available Capacity Mounted on\n/dev/block/dm-5 999 100 notanumber 10% /data")==42,
                  "R6-35 non-numeric free space rejected with 42");
        }
        // F-P0-07: shellTimeoutMs() accounts for large original.bytes even when compressed asset is small!
        {
            q::Job bigOrig;
            bigOrig.original = {qint64(4ULL * 1024ULL * 1024ULL * 1024ULL), QByteArray(32, 'o')}; // 4 GiB original
            bigOrig.asset = {qint64(50ULL * 1024ULL * 1024ULL), QByteArray(32, 'a')};            // 50 MiB asset
            nr.job = bigOrig;
            check(nr.shellTimeoutMs() > 2000000, "F-P0-07: shellTimeoutMs includes large original.bytes");
        }
        pass("S10+F1 PASS: pure POSIX df -P -k (wrapped + >2TiB), ge_uint without awk, and original+3*asset timeout.");
    }

    // R6-36: Read-only PhoneSource must reject savePhone() BEFORE mutating/persisting writePhase=1,
    // leaving forged writeback jobs cancellable.
    {
        const auto roRoot=base+"/r6-36-ro";
        const auto roDb=roRoot+"/db";
        check(QDir().mkpath(roRoot+"/runtime"),"R6-36 runtime dir");
        RunPaths paths=RunPaths::locate();
        paths.work=roRoot;
        AdbService adb(paths);
        adb.listening=true;
        adb.session=dev.sessionId;
        adb.devices={dev};
        q::PhoneSource roSource(adb,q::PhoneSource::Access::ReadOnly);
        check(!roSource.supportsReplace(),"R6-36 read-only source denies writes");
        const auto makeForged=[&](const char *leaf) {
            q::Job j;
            j.id=q::freshId(); j.attempt=q::freshId(); j.runs=1;
            j.device=dev; j.source=adbFile(leaf,32); j.target=QString::fromUtf8(j.source.path);
            j.mode=q::OutputMode::PhoneReplace; j.writePhase=0; j.keep=true; j.state=q::State::Paused;
            const auto assetFile=q::assetPath(roDb,j), origFile=q::inputPath(roDb,j);
            check(QDir().mkpath(QFileInfo(assetFile).absolutePath()),"R6-36 attempt dir");
            writeBytes(origFile,QByteArray(32,'o'));
            writeBytes(assetFile,QByteArray(16,'a'));
            j.original=q::observe(origFile,never).stamp;
            j.backup=j.original;
            j.asset=q::observe(assetFile,never).stamp;
            j.report={{"mediaValid",true},{"sizePass",true},{"fullValidationPassed",true},{"sourceCfr",true},{"needsReview",false},{"outputBytes",j.asset.bytes}};
            return j;
        };
        const auto forgedNoRoot=makeForged("forged-noroot.mp4");
        {
            q::Store store(roDb);
            check(store.open() && store.write({forgedNoRoot}),"R6-36 seed forged job");
        }
        const auto findRow=[](const q::Queue &q,const QString &id) -> q::Job {
            for (const auto &item : q.jobs()) if (item.id==id) return item;
            check(false,"R6-36 missing row "+id);
            return {};
        };
        m::Tools tools=m::Tools::locate();
        tools.workRoot=roRoot; tools.workspace=roRoot+"/runtime";
        q::Queue queue(roDb,tools,roSource);
        check(queue.selectConnectionMode(ConnectionMode::Adb) && queue.resume().ok(),
              "R6-36 resume forged phone job under read-only source");
        check(until([&] {
            const auto cur=findRow(queue,forgedNoRoot.id);
            return cur.state==q::State::Failed && !queue.busy();
        }),"R6-36 read-only source stops at Failed");
        const auto cur=findRow(queue,forgedNoRoot.id);
        check(cur.writePhase==0,"R6-36 savePhone must NOT set writePhase=1 before write permission check");
        check(queue.cancel(forgedNoRoot.id).ok() && findRow(queue,forgedNoRoot.id).state==q::State::Cancelled,
              "R6-36 unpolluted writePhase=0 allows clean cancellation");
        pass("S10 PASS: R6-36 read-only savePhone preserves writePhase=0 and cancellability.");
    }

    // S06 Window 1 & Window 5A:
    // 1. Fresh NonRootReplace pre-mutation failure (exit 13 EACCES / exit 44 low space) cleans uncommitted
    //    /data/local/tmp/phoneshrink-nr-* scratch, restores phonePhase=0 (PhoneEffect::None), and lets the user
    //    cancel() or saveInstead() cleanly without phone writes.
    // 2. Legacy phonePhase=1 NonRootReplace hitting exit 13 NEVER demotes phonePhase back to 0.
    // 3. NonRootReplace::visible() percent-encodes file:// URI (#, %, ?, space) for gallery refresh.
    {
        const auto s06Root=base+"/s06-nr";
        const auto local=s06Root+"/runtime", dbDir=s06Root+"/db", outDir=s06Root+"/export";
        for (const auto &d:{local,s06Root+"/home",s06Root+"/tmp",outDir}) check(QDir().mkpath(d),"S06 NR dir");
        writeBytes(local+"/s09-fake-device","test");
        writeBytes(local+"/s06-nr","test");
        writeBytes(local+"/helper-bin","fake-nonroot-helper");
        RunPaths paths=RunPaths::locate();
        paths.work=s06Root;
        paths.adb=QCoreApplication::applicationFilePath();
        auto env=paths.environment();
        env.insert("PATH",qEnvironmentVariable("PATH"));
        env.insert("PS_S09_NR_BASH",bash);
        AdbService adb(paths);
        adb.listening=true;
        adb.session=dev.sessionId;
        adb.devices={dev};
        adb.server.setProcessEnvironment(env);

        class NonRootQueueSource final : public q::Source {
        public:
            AdbService &adb;
            DeviceRef dev;
            QString helperPath;
            std::unique_ptr<q::NonRootReplace> runner;
            NonRootQueueSource(AdbService &a,DeviceRef d,QString h) : adb(a),dev(std::move(d)),helperPath(std::move(h)) {}
            bool current(const DeviceRef &d) const override { return adb.current(d); }
            bool supportsReplace() const override { return true; }
            bool bindForReplace(DeviceRef &d) const override { if (!adb.current(dev)) return false; d=dev; return true; }
            void pull(const q::Job &,const QString &,Done cb) override { cb({"unexpected pull"}); }
            void stop() override { runner.reset(); }
            void replace(const q::Job &j,const QString &candidate,Done cb,Phase phase) override {
                runner=std::make_unique<q::NonRootReplace>(adb,helperPath);
                runner->run(j,candidate,std::move(cb),std::move(phase));
            }
        };
        NonRootQueueSource nrSource(adb,dev,local+"/helper-bin");
        const auto makeJob=[&](const QString &db,const QByteArray &relPath,int initialPhase) {
            q::Job j;
            j.id=q::freshId(); j.attempt=q::freshId(); j.runs=1;
            j.device=dev;
            j.source={"/storage/emulated/0",relPath,32,100,23,1714567596,adbStatTime("a.mp4")};
            j.target=QString::fromUtf8(relPath);
            j.mode=q::OutputMode::PhoneReplace; j.writePhase=initialPhase; j.keep=true;
            j.state=q::State::Paused; j.approvedReview=true;
            const auto assetFile=q::assetPath(db,j), origFile=q::inputPath(db,j);
            check(QDir().mkpath(QFileInfo(assetFile).absolutePath()),"S06 NR attempt dir");
            writeBytes(origFile,QByteArray(32,'o'));
            writeBytes(assetFile,QByteArray(16,'a'));
            j.original=q::observe(origFile,never).stamp;
            j.backup=j.original;
            j.asset=q::observe(assetFile,never).stamp;
            j.report={{"mediaValid",true},{"sizePass",true},{"fullValidationPassed",true},{"sourceCfr",true},{"needsReview",false},{"outputBytes",j.asset.bytes}};
            return j;
        };
        m::Tools tools=m::Tools::locate();
        tools.workRoot=s06Root; tools.workspace=local;
        const auto seedDb=[](const QString &db,const QList<q::Job> &jobs) {
            q::Store store(db);
            check(store.open() && store.write(jobs),"S06 NR seed: "+store.error);
        };
        const auto findJob=[](const q::Queue &q,const QString &id) -> q::Job {
            for (const auto &item : q.jobs()) if (item.id==id) return item;
            check(false,"S06 NR missing job "+id);
            return {};
        };
        const auto waitState=[&](const q::Queue &q,const QString &id,q::State expected) {
            check(until([&]{ return !q.busy() && findJob(q,id).state==expected; },15000),
                  "S06 NR expected state "+QString::number(int(expected))+", got "+findJob(q,id).detail);
            return findJob(q,id);
        };

        // 1. Fresh job hitting exit 13 -> uncommitted scratch removed, writePhase restored to 0, cancel() succeeds!
        {
            const auto db1=dbDir+"-1";
            const auto freshCancel=makeJob(db1,"/storage/emulated/0/DCIM/fresh-cancel.mp4",0);
            seedDb(db1,{freshCancel});
            writeBytes(local+"/s06-nr-write-13","1",QIODevice::Truncate);
            q::Queue queue(db1,tools,nrSource);
            check(queue.selectConnectionMode(ConnectionMode::Adb) && queue.resume().ok(),
                  "S06 NR resume freshCancel");
            const auto r1=waitState(queue,freshCancel.id,q::State::Failed);
            check(r1.writePhase==0 && queue.canCancel(r1) && r1.canSaveInstead() &&
                  !QFileInfo::exists(local+"/remote"),
                  "S06 NR fresh exit 13 discards uncommitted scratch, restores writePhase=0, allows cancel/saveInstead");
            check(queue.cancel(r1.id).ok() && findJob(queue,r1.id).state==q::State::Cancelled,
                  "S06 NR fresh exit 13 cancels cleanly");
            QFile::remove(local+"/s06-nr-write-13");
        }

        // 2. Fresh job hitting low space exit 44 before mkdir -> writePhase=0 -> saveInstead() succeeds!
        {
            const auto db2=dbDir+"-2";
            const auto freshSave=makeJob(db2,"/storage/emulated/0/DCIM/fresh-save.mp4",0);
            seedDb(db2,{freshSave});
            writeBytes(local+"/s06-nr-low-space","1",QIODevice::Truncate);
            q::Queue queue(db2,tools,nrSource);
            check(queue.selectConnectionMode(ConnectionMode::Adb) && queue.resume().ok(),
                  "S06 NR resume freshSave low-space");
            const auto r2=waitState(queue,freshSave.id,q::State::Failed);
            check(r2.writePhase==0 && r2.canSaveInstead() && !QFileInfo::exists(local+"/remote"),
                  "S06 NR low-space exit 44 fails before mkdir and leaves writePhase=0");
            const auto altPath=outDir+"/saved-instead.mp4";
            check(queue.saveInstead(r2.id,altPath).ok(),"S06 NR saveInstead after fresh preflight failure");
            waitState(queue,freshSave.id,q::State::Completed);
            check(get(altPath)==QByteArray(16,'a') && !findJob(queue,r2.id).isPhone(),
                  "S06 NR saveInstead exports verified asset to computer");
            QFile::remove(local+"/s06-nr-low-space");
        }

        // 3. Legacy job seeded with writePhase=1 hitting exit 13 MUST NEVER demote writePhase to 0!
        {
            const auto db3=dbDir+"-3";
            const auto legacyUnknown=makeJob(db3,"/storage/emulated/0/DCIM/legacy-phase1.mp4",1);
            seedDb(db3,{legacyUnknown});
            writeBytes(local+"/s06-nr-write-13","1",QIODevice::Truncate);
            q::Queue queue(db3,tools,nrSource);
            check(queue.selectConnectionMode(ConnectionMode::Adb) && queue.resume().ok(),
                  "S06 NR resume legacy phase=1");
            const auto r3=waitState(queue,legacyUnknown.id,q::State::Failed);
            check(r3.writePhase==1,
                  "S06 NR legacy writePhase=1 never demotes to 0 on exit 13");
            QFile::remove(local+"/s06-nr-write-13");
        }

        // A failed first upload cannot execute the helper against the original.
        {
            writeBytes(local+"/s06-nr-upload-fail","1");
            auto j=makeJob(dbDir,"/storage/emulated/0/DCIM/upload-failure.mp4",1);
            q::NonRootReplace runner(adb,local+"/helper-bin");
            std::optional<q::PullResult> stopped;
            runner.run(j,q::assetPath(dbDir,j),[&](q::PullResult r){stopped=std::move(r);});
            check(until([&]{return stopped.has_value();},9000) && !stopped->error.isEmpty() &&
                  stopped->noRemoteMutation && !QFileInfo::exists(local+"/unexpected-write") &&
                  q::observe(q::inputPath(dbDir,j),never).stamp==j.original,"failed first upload never invoked write");
            QFile::remove(local+"/s06-nr-upload-fail");
        }

        // 4. Window 5A: NonRootReplace::visible() percent-encodes #, %, ?, space in file:// URI
        {
            const auto db4=dbDir+"-4";
            const QByteArray specialPath="/storage/emulated/0/DCIM/Folder #1 50%?x/clip #2%.mp4";
            auto specialJob=makeJob(db4,specialPath,1);
            q::NonRootReplace uriRunner(adb,local+"/helper-bin");
            std::optional<q::PullResult> uriDone;
            uriRunner.run(specialJob,q::assetPath(db4,specialJob),[&](q::PullResult r){uriDone=std::move(r);});
            check(until([&]{return uriDone.has_value();},9000) && uriDone->error.isEmpty() &&
                  uriDone->galleryRefresh==q::GalleryRefresh::Requested,"S06 NR special URI write+visible succeeds");
            const auto broadcastScript=get(local+"/am-broadcast.txt");
            const QByteArray expectedUri="file:///storage/emulated/0/DCIM/Folder%20%231%2050%25%3Fx/clip%20%232%25.mp4";
            check(broadcastScript.contains(expectedUri),
                  "S06 NR gallery refresh URI must percent-encode #, %, ?, space: "+QString::fromUtf8(broadcastScript));

            // F-P0-08 #5: Execute actual generated mediaScanCmd in MSYS bash with fake `content` exiting 0
            // but printing "Error while accessing provider:media" -> MUST fall back to `am broadcast`!
            // And when `content` prints "Result: Bundle[...]" -> MUST NOT call `am broadcast`!
            const int ifPos = broadcastScript.indexOf("if (out=$(content call");
            check(ifPos >= 0, "F-P0-08: visible() uses Result:-checked content call");
            const QByteArray scanBranch = broadcastScript.mid(ifPos);
            const auto runMediaScan = [&](const QByteArray &contentStdout) {
                const QString markerFile = local + "/am-called-marker.txt";
                QFile::remove(markerFile);
                QProcess sh;
                sh.start(bash, {"--noprofile", "--norc", "-c",
                    QString::fromUtf8("export PATH=/usr/bin LC_ALL=C\n"
                        "p='/storage/emulated/0/DCIM/a.mp4'; uri='file:///storage/emulated/0/DCIM/a.mp4'\n"
                        "marker=" + quotePath(QDir::fromNativeSeparators(markerFile).toUtf8()) + "\n"
                        "content() { printf '%s\\n' " + quotePath(contentStdout) + "; return 0; }\n"
                        "am() { printf '%s\\n' \"$*\" > \"$marker\"; return 0; }\n" + scanBranch)});
                check(sh.waitForFinished(5000) && sh.exitStatus() == QProcess::NormalExit && sh.exitCode() == 0,
                      "F-P0-08 mediaScanCmd bash run");
                return std::pair{sh.readAllStandardOutput(), QFileInfo::exists(markerFile)};
            };
            const auto [errOut, errCalledAm] = runMediaScan("Error while accessing provider:media");
            check(errCalledAm && errOut.contains("CHECKED"),
                  "F-P0-08: exit-0 content error must fall back to am broadcast");
            const auto [okOut, okCalledAm] = runMediaScan("Result: Bundle[{uri=content://media/external/video/media/42}]");
            check(!okCalledAm && okOut.contains("CHECKED"),
                  "F-P0-08: Result: output skips deprecated am broadcast");
            // F6-P2-7: Result: null must fall back to am broadcast!
            const auto [nullOut, nullCalledAm] = runMediaScan("Result: null");
            check(nullCalledAm && nullOut.contains("CHECKED"),
                  "F6-P2-7: Result: null falls back to am broadcast");
        }

        // F-P0-08 #1: prepare() RESUME_STAGE (intent exists + valid helper, but upload missing -> re-uploads & completes!)
        {
            const auto rsRoot = base + "/f1-resume-stage";
            const auto rsLocal = rsRoot + "/runtime";
            const auto rsRemote = rsLocal + "/remote";
            for (const auto &d : {rsRemote, rsRoot + "/home", rsRoot + "/tmp"}) check(QDir().mkpath(d), "mkpath resume-stage");
            QProcess ch; ch.setWorkingDirectory(rsLocal);
            ch.start(bash, {"--noprofile", "--norc", "-c", "/usr/bin/chmod 700 remote"});
            check(ch.waitForFinished(5000) && ch.exitCode() == 0, "chmod resume-stage remote");
            writeBytes(rsLocal + "/s09-fake-device", "test");
            writeBytes(rsLocal + "/helper-new", "new executable");
            writeBytes(rsRemote + "/replace", "new executable");
            writeBytes(rsRemote + "/intent", "original-intent");
            // Intentionally DO NOT create rsRemote/upload!
            writeBytes(rsLocal + "/source.bin", "old-data-original");
            writeBytes(rsLocal + "/partial", "new-data-original");
            writeBytes(rsLocal + "/output", "new-data");

            RunPaths rsPaths = RunPaths::locate();
            rsPaths.work = rsRoot; rsPaths.adb = QCoreApplication::applicationFilePath();
            auto rsEnv = rsPaths.environment();
            rsEnv.insert("PATH", qEnvironmentVariable("PATH"));
            rsEnv.insert("PS_S09_NR_BASH", bash);
            AdbService rsAdb(rsPaths);
            rsAdb.listening = true; rsAdb.session = dev.sessionId; rsAdb.devices = {dev};
            rsAdb.server.setProcessEnvironment(rsEnv);

            q::Job rj;
            rj.device = dev; rj.source = path; rj.mode = q::OutputMode::PhoneReplace; rj.writePhase = 1;
            rj.attempt = q::freshId();
            rj.original = q::observe(rsLocal + "/source.bin", never).stamp;
            rj.asset = q::observe(rsLocal + "/output", never).stamp;
            rj.source.bytes = quint64(rj.original.bytes);
            q::NonRootReplace rsRunner(rsAdb, rsLocal + "/helper-new");
            std::optional<q::PullResult> rsDone;
            bool sawRestagePhase = false;
            rsRunner.run(rj, rsLocal + "/output", [&](q::PullResult r) { rsDone = std::move(r); },
                         [&](const QString &ph) { if (ph.contains("重新回传成品暂存")) sawRestagePhase = true; });
            check(until([&] { return rsDone.has_value(); }, 9000) && rsDone->error.isEmpty() && sawRestagePhase &&
                  get(rsRemote + "/upload") == "new-data",
                  "F-P0-08 #1: missing $d/upload with $d/intent triggers RESUME_STAGE and completes recovery");
        }

        // F-P0-08 #3: Video exit code 6 sets sourceConflict=true & noRemoteMutation=true, demoting writePhase back to 0!
        {
            const auto db6 = dbDir + "-exit6";
            const auto vidConflict = makeJob(db6, "/storage/emulated/0/DCIM/video-exit6.mp4", 0);
            seedDb(db6, {vidConflict});
            writeBytes(local + "/s06-nr-write-6", "1", QIODevice::Truncate);
            q::Queue queue(db6, tools, nrSource);
            check(queue.selectConnectionMode(ConnectionMode::Adb) && queue.resume().ok(), "F-P0-08 #3 resume video exit 6");
            const auto r6 = waitState(queue, vidConflict.id, q::State::Failed);
            check(r6.writePhase == 0 && queue.canCancel(r6) && r6.canSaveInstead() && !QFileInfo::exists(local + "/remote"),
                  "F-P0-08 #3: video exit 6 cleans scratch, sets noRemoteMutation=true, restores writePhase=0");
            QFile::remove(local + "/s06-nr-write-6");
        }

        // F-P0-08 #6: Pre-write stagingCancelable() is true immediately during prepare() and cancels cleanly!
        {
            const auto dbC = dbDir + "-precancel";
            auto cj = makeJob(dbC, "/storage/emulated/0/DCIM/precancel.mp4", 1);
            q::NonRootReplace preRunner(adb, local + "/helper-bin");
            std::optional<q::PullResult> preDone;
            bool cancelledInPrepare = false;
            preRunner.run(cj, q::assetPath(dbC, cj), [&](q::PullResult r) { preDone = std::move(r); },
                          [&](const QString &ph) {
                              if (ph.contains("检查手机权限与暂存空间") && preRunner.stagingCancelable()) {
                                  cancelledInPrepare = preRunner.cancelStaging();
                              }
                          });
            check(until([&] { return preDone.has_value(); }, 5000) && cancelledInPrepare && preDone->noRemoteMutation,
                  "F-P0-08 #6: cancelStaging() during prepare() cancels before any write and reports noRemoteMutation");
        }
        // F6-P0-05: Post-commit failure (exit 40) AND failed discardUncommittedScratch (non-GONE) keep writePhase=1 locked!
        {
            const auto db40 = dbDir + "-exit40";
            const auto postFail = makeJob(db40, "/storage/emulated/0/DCIM/post-commit-40.mp4", 0);
            seedDb(db40, {postFail});
            writeBytes(local + "/s06-nr-write-40", "1", QIODevice::Truncate);
            q::Queue q40(db40, tools, nrSource);
            check(q40.selectConnectionMode(ConnectionMode::Adb) && q40.resume().ok(), "F6-P0-05 resume post-commit 40");
            const auto r40 = waitState(q40, postFail.id, q::State::Failed);
            check(r40.writePhase == 1 && !q40.canCancel(r40) && !r40.canSaveInstead() &&
                  QFileInfo::exists(q::inputPath(db40, r40)),
                  "F6-P0-05: post-commit exit 40 keeps writePhase=1 and protects source.bin");
            QFile::remove(local + "/s06-nr-write-40");

            const auto dbDf = dbDir + "-discard-fail";
            const auto discFail = makeJob(dbDf, "/storage/emulated/0/DCIM/discard-fail.mp4", 0);
            seedDb(dbDf, {discFail});
            writeBytes(local + "/s06-nr-write-13", "1", QIODevice::Truncate);
            writeBytes(local + "/s06-nr-discard-fail", "1", QIODevice::Truncate);
            q::Queue qDf(dbDf, tools, nrSource);
            check(qDf.selectConnectionMode(ConnectionMode::Adb) && qDf.resume().ok(), "F6-P0-05 resume discard-fail");
            const auto rDf = waitState(qDf, discFail.id, q::State::Failed);
            check(rDf.writePhase == 1 && !qDf.canCancel(rDf) && QFileInfo::exists(q::inputPath(dbDf, rDf)),
                  "F6-P0-05: failed discardUncommittedScratch (no GONE) returns noRemoteMutation=false and keeps writePhase=1");
            QFile::remove(local + "/s06-nr-write-13");
            QFile::remove(local + "/s06-nr-discard-fail");
        }

        // F6-P1-B1 & F6-P1-B5: heartbeat newline preserves adbLinkLost(), and primary ABI x86_64 wins over abilist arm64-v8a!
        {
            check(adbLinkLost(".\n.\nadb.exe: error: device 'x' not found\n"),
                  "F6-P1-B1: newline-delimited heartbeat does not mask adbLinkLost()");
            check(!adbLinkLost(".\n.\n"), "F6-P1-B1: heartbeat alone is not link loss");
            q::NonRootReplace abiNr(adb);
            abiNr.job = makeJob(dbDir + "-abi", "/storage/emulated/0/DCIM/abi.mp4", 1);
            abiNr.directory = "/data/local/tmp/phoneshrink-nr-abi";
            abiNr.helperArm64 = {"a", QByteArray(64, '1')};
            abiNr.helperArmv7 = {"b", QByteArray(64, '2')};
            abiNr.helperX86_64 = {"c", QByteArray(64, '3')};
            abiNr.helperDigest = abiNr.helperArm64.digest;
            QByteArray abiScript = abiNr.context();
            abiScript.replace("export PATH=/system/bin LC_ALL=C",
                "export PATH=/usr/bin LC_ALL=C\n"
                "id() { echo 2000; }\n"
                "getprop() { case \"$1\" in ro.product.cpu.abi) echo x86_64;; ro.product.cpu.abilist) echo x86_64,arm64-v8a,armeabi-v7a;; *) echo 33;; esac; }");
            abiScript += "\nprintf '%s:%s\\n' \"$arch\" \"$tool\"\n";
            QProcess sh;
            sh.start(bash, {"--noprofile", "--norc", "-s"});
            check(sh.waitForStarted(5000), "start x86_64 ABI check bash");
            sh.write(abiScript);
            sh.closeWriteChannel();
            check(sh.waitForFinished(5000) && sh.exitStatus() == QProcess::NormalExit && sh.exitCode() == 0,
                  "run x86_64 ABI check");
            const auto abiOut = sh.readAllStandardOutput().trimmed();
            check(abiOut == "x86_64:" + QByteArray(64, '3'),
                  "F6-P1-B5: primary ABI x86_64 selected ahead of arm64-v8a in abilist, got: " + QString::fromUtf8(abiOut));
        }

        pass("S06+F1+F6 PASS: NonRootReplace pre/post-commit safety, discard GONE check, x86_64 primary ABI, heartbeat, mediaScanCmd.");
    }
}
static int fakeClient(const QStringList &args,const QString &fixture) {
    if (args.size()<7 || args[1]!="-L" || args[3]!="-t" || args[4]!="2") return 92;
    const auto marker=QDir::current().filePath("mock-post-stat");
    if (args[5]=="shell" && args.size()==9 && args[6]=="-T" && args[7]=="-n") {
        const auto &script=args[8];
        const auto newInode=script.contains("changed-before.mp4") ||
            (script.contains("changed-after.mp4") && QFileInfo::exists(marker));
        printf("%lld|1714567596|100|%d|81a4|%s\n",
            static_cast<long long>(QFileInfo(fixture).size()),newInode?24:23,adbStatTime(script.toUtf8()).constData());
        return 0;
    }
    const bool keepAttr=args[6]=="-a";
    const auto options=keepAttr?7:6;
    if (args[5]!="pull" || args.size()!=options+3 || args[options]!="-Z") return 93;
    const auto leaf=args[options+1].section('/',-1);
    const auto target=args.last();
    if (leaf=="offline.mp4") { fputs("adb: device offline\n",stderr); return 1; }
    const auto data=get(fixture);
    if (data.isEmpty()) return 94;
    QFile out(target);
    if (!out.open(QIODevice::WriteOnly|QIODevice::Truncate)) return 95;
    const auto write=[&](QByteArrayView bytes) {
        return out.write(bytes.data(),bytes.size())==bytes.size() && out.flush();
    };
    if (leaf=="stalled.mp4" || leaf=="cancel.mp4") {
        if (!write(QByteArrayView(data).first(256))) return 96;
        for (int i=0; i<80; ++i) {
            if (leaf=="stalled.mp4") { fputs("diagnostic, not data\n",stderr); fflush(stderr); }
            QThread::msleep(100);
        }
    } else if (leaf=="slow.mp4") {
        const auto step=(data.size()+9)/10;
        for (qsizetype at=0; at<data.size(); at+=step) {
            if (!write(QByteArrayView(data).sliced(at,qMin(step,data.size()-at)))) return 97;
            if (at+step<data.size()) QThread::msleep(155);
        }
    } else if (!write(data)) return 98;
    out.close();
    if (keepAttr && !setTime(target,adbFixtureTime())) return 99;
    if (leaf=="changed-after.mp4") {
        QFile flag(marker);
        if (!flag.open(QIODevice::WriteOnly|QIODevice::NewOnly)) return 100;
    }
    return 0;
}

class Driver final : public mtp::Driver {
public:
    struct EvidenceFixture {
        std::atomic_bool changed=false, shortRead=false;
        std::atomic_int reads=0;
    };
    explicit Driver(QByteArray bytes,std::shared_ptr<EvidenceFixture> fixture={})
        : data(std::move(bytes)),fixture(std::move(fixture)) {}
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override { return {mtpNow}; }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &,const mtp::Ticket &,const std::function<void(mtp::Batch)> &) override { return {}; }
    MtpSnapshot identify(const MtpDeviceRef &,const mtp::Entry &entry,const mtp::Ticket &) override { return entry.view; }
    MtpSnapshot rebind(const MtpOrigin &origin,const mtp::Ticket &) override { return origin.file; }
    void stream(const MtpDeviceRef &device,const mtp::Entry *,const MtpSnapshot *snap,const mtp::Ticket &,
                const mtp::Chunk &chunk) override {
        check(device==mtpNow && snap && snap->bytes==quint64(data.size()),"driver receives frozen MTP identity");
        if (!fixture) { chunk(data); return; }
        ++fixture->reads;
        auto bytes=data;
        if (fixture->shortRead) bytes.chop(1);
        if (fixture->changed && snap->originalName=="changed.mp4") bytes[bytes.size()-1]^=1;
        chunk(bytes.first(bytes.size()/2));
        chunk(bytes.sliced(bytes.size()/2));
    }
    QByteArray thumbnail(const MtpDeviceRef &,const mtp::Entry &,const mtp::Ticket &) override { return {}; }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &,const mtp::Ticket &) override {
        check(false,"read-only fixture must never open MTP edit");
        return {};
    }
private:
    const QByteArray data;
    const std::shared_ptr<EvidenceFixture> fixture;
};
static q::Job paused(const QString &dir,const QByteArray &name,quint64 size) {
    q::Job job;
    job.id=q::freshId(); job.device=adbOld; job.source=adbFile(name,size);
    job.target=dir+'/'+QString::fromUtf8(name);
    job.settings.encoder="libx264"; job.settings.player=m::Player::Local; job.settings.qualityValue=28;
    job.mode=q::OutputMode::Computer; job.state=q::State::Paused; job.runs=1;
    return job;
}
static MtpSnapshot mtpFile(const q::Job &j,const QString &time) {
    return {{"volume","parent",j.id,QByteArray(16,'1')},QFileInfo(j.target).fileName(),time,"mp4",j.source.bytes};
}
static void seed(const QString &db,const QList<q::Job> &jobs) {
    q::Store store(db);
    check(store.write(jobs),"seed independent SQLite: "+store.error);
}
static q::Job row(q::Queue &queue,const QString &id) {
    for (const auto &j:queue.jobs()) if (j.id==id) return j;
    check(false,"stored row missing: "+id+" "+queue.error());
    return {};
}
static void settle(q::Queue &queue,const q::Job &job,q::State state) {
    check(until([&] { return row(queue,job.id).state==state && !queue.busy(); }),
        QString("%1 expected %2, got %3: %4 (%5)").arg(job.target).arg(int(state))
            .arg(q::stateText(row(queue,job.id)),row(queue,job.id).detail,queue.error()));
}
static QString passedTime(const q::Job &j,const QString &name) {
    for (const auto &value:j.report["checks"].toArray()) {
        const auto check=value.toObject();
        if (check["name"].toString()==name && check["verdict"].toInt(-1)==int(m::Verdict::Pass))
            return check["detail"].toString();
    }
    return {};
}
static void adbCalendarTimes(const QString &dir,const QByteArray &data) {
    const auto n=quint64(data.size());
    const auto source=adbFile("second.mp4",n);
    const auto ticks=adbModificationTime(source);
    check(ticks==adbTime,"B04: adbModificationTime computes exact FILETIME from mtimeSeconds");
    auto invalid=source;
    invalid.mtimeSeconds=-11644473600LL;
    check(!adbModificationTime(invalid),"reject FILETIME zero sentinel");
    invalid.mtimeSeconds=-11644473601LL;
    check(!adbModificationTime(invalid),"reject pre-1601 timestamp");
    const auto asset=dir+"/fraction-input.mp4", target=dir+"/fraction-output.mp4";
    {
        QFile out(asset);
        check(out.open(QIODevice::WriteOnly|QIODevice::NewOnly) && out.write(data)==data.size(),"isolated asset");
    }
    check(setTime(asset,adbFixtureTime()) && diskTime(asset)==adbTime,"model locked adb pull -a (seconds)");
    QString error;
    const auto stamp=q::observe(asset,never).stamp;
    check(q::atomicCopyAndPublish(asset,stamp,target,never,error,{},ticks),"atomic publish with timestamp: "+error);
    check(diskTime(target)==*ticks && diskTime(asset)==adbTime,"read actual target handle timestamp");
    printf("04 source ticks=%llu, pull ticks=%llu, target ticks=%llu\n",*ticks,diskTime(asset),diskTime(target));
}
static void adbQueueTimes(const m::Tools &tools,q::PhoneSource &source,const QString &dir,quint64 size) {
    bool success=true;
    for (const auto *name:{"fraction-time.mp4","second.mp4","ambiguous-time.mp4","disabled-time.mp4"}) {
        auto j=paused(dir,name,size);
        const bool disabled=j.source.path.contains("disabled-time");
        const auto expected=disabled ? std::nullopt : adbModificationTime(j.source);
        if (disabled) j.settings.metadata=false;
        const auto db=j.target+".sqlite";
        seed(db,{j});
        q::Queue queue(db,tools,source);
        queue.selectDraftDevice(adbNow);
        queue.resume();
        check(until([&]{
            const auto state=row(queue,j.id).state;
            return !queue.busy() && state!=q::State::Paused && state!=q::State::Queued && state!=q::State::Running;
        }),
              QString("queue terminal state: %1 (%2)").arg(j.target,row(queue,j.id).detail));
        const auto got=row(queue,j.id);
        const auto actual=diskTime(j.target);
        const bool equal=got.state==q::State::Completed && actual &&
            (expected ? actual==*expected : true);
        printf("05 %s expected=%llu actual=%llu state=%d result=%s: %s\n",name,
            expected.value_or(0),actual,int(got.state),equal?"PASS":"FAIL",got.detail.toUtf8().constData());
        success &= equal;
    }
    check(success,"final ADB FILETIME preservation");
}
static void adbResume(const RunPaths &paths,const m::Tools &tools,AdbService &adb,q::PhoneSource &source,
               const QString &dir,quint64 size) {
    const auto good=paused(dir,"slow.mp4",size), before=paused(dir,"changed-before.mp4",size),
        after=paused(dir,"changed-after.mp4",size);
    const auto db=dir+"/adb-db";
    seed(db,{good,before,after});
    QFile::remove(paths.work+"/runtime/mock-post-stat");
    mtp::Library alternate(nullptr,[]{return std::make_unique<Driver>(QByteArray{});});
    QJsonObject report;
    {
        q::Queue queue(db,tools,source,{},&alternate);
        check(queue.jobs().size()==3 && row(queue,good.id).device==adbOld,"V16 queued snapshot loaded");
        const DeviceRef other{adbNow.sessionId,"other-serial",3,Connection::Ready,adbNow.model};
        adb.devices={other};
        queue.selectDraftDevice(other);
        check(!queue.matchingPhonesReady() && !queue.resume().ok(),"different serial rejected");
        adb.devices={adbNow,other};
        check(queue.matchingPhonesReady(),"matching phone online");
        auto duplicate=adbNow; duplicate.transportId=3;
        adb.devices={adbNow,duplicate};
        queue.selectDraftDevice(adbNow);
        check(!queue.matchingPhonesReady() && !queue.resume().ok(),"duplicate identity rejected");
        check(!QFileInfo::exists(good.target) && row(queue,good.id).runs==1,"rejection left existing batch paused");
        adb.devices={adbNow};
        auto missingModel=adbOld; missingModel.model.clear();
        check(source.bindForRead(missingModel) && missingModel == adbNow,
              "F1: bindForRead tolerates devices without model: token when serial uniquely matches");
        auto wrongModel=adbOld; wrongModel.model="Different Phone";
        check(!source.bindForRead(wrongModel),"mismatched non-empty model still rejected");
        auto writeRef=adbOld;
        QString writeError;
        source.replace(good,{},[&](q::PullResult r) { writeError=r.error; });
        check(!source.supportsReplace() && !source.bindForReplace(writeRef) && writeError.contains("不写回"),"preview writeback still denied");
        check(queue.matchingPhonesReady() && queue.resume().ok(),"same phone rebound from SQLite");
        check(row(queue,good.id).device==adbNow,"new session and transport persisted before dispatch");
        settle(queue,after,q::State::Failed);
        const auto saved=row(queue,good.id);
        check(saved.state==q::State::Completed && saved.runs==2 && diskTime(good.target)==adbTime,
            "real queue uses the verified frozen ADB time");
        for (const auto &j:{before,after})
            check(row(queue,j.id).state==q::State::Failed && row(queue,j.id).detail.contains("源文件快照已变化") &&
                  !QFileInfo::exists(j.target),"pre/post-pull snapshot mismatch must not export: "+j.target);
        check(QFileInfo::exists(paths.work+"/runtime/mock-post-stat"),"after-transfer mutation was exercised");
        check(!queue.hasBatchWork() && queue.selectConnectionMode(ConnectionMode::Mtp) &&
              queue.connectionMode()==ConnectionMode::Mtp && queue.selectConnectionMode(ConnectionMode::Adb),
              "01/05 natural drain permits switching");
        report=saved.report;
    }
    QFile::remove(paths.work+"/runtime/mock-post-stat");
    q::Queue reopen(db,tools,source);
    check(row(reopen,good.id).device==adbNow && row(reopen,good.id).state==q::State::Completed,"updated binding survived SQLite reopen");
    auto local=paused(dir,"verified-no-phone.mp4",size);
    local.attempt=q::freshId();
    const auto localDb=dir+"/verified-db";
    {
        q::Store workspace(localDb);
        check(workspace.open() && QDir().mkpath(q::attemptPath(localDb,local)),"verified asset workspace");
        check(QFile::copy(good.target,q::assetPath(localDb,local)),"seed already encoded asset");
        local.asset=q::observe(q::assetPath(localDb,local),never).stamp;
        local.report=report;
        check(local.asset.valid() && workspace.write({local}),"persist verified offline row");
    }
    adb.devices.clear();
    q::Queue offline(localDb,tools,source);
    offline.selectDraftDevice({});
    const auto resumed=offline.resume();
    check(resumed.ok(),"verified asset can resume without an attached phone: "+resumed.message);
    settle(offline,local,q::State::Completed);
    adb.devices={adbNow};
    pass("01 PASS: SQLite session/transport rebound; wrong/selected-other/duplicate/stale identity rejected; pre/post source drift blocked; read only; verified asset saved offline.");
}

static void adbWatchdog(const RunPaths &paths,AdbService &adb,const QString &dir,const QByteArray &data) {
    constexpr int idle=550;
    const auto exercise=[&](const QString &leaf,bool cancel) {
        const auto target=dir+"/pull-"+leaf;
        std::optional<ToolResult> result;
        QElapsedTimer time; time.start();
        const QPointer<Command> command=adb.pull(adbNow,"/fixture/"+leaf,target,false,[&](ToolResult r) { result=std::move(r); },idle);
        if (cancel) {
            check(until([&]{return liveSize(target)>0;},4000) && command && !result,"cancel during actual partial write");
            command->cancel();
        }
        check(until([&]{return result.has_value();},5000),"ADB tool callback");
        const auto bytes=QFileInfo(target).size();
        printf("02 %s elapsed=%lldms bytes=%lld ok=%d timeout=%d cancel=%d\n",leaf.toUtf8().constData(),
               static_cast<long long>(time.elapsed()),static_cast<long long>(bytes),result->ok(),result->timedOut,result->cancelled);
        if (leaf=="slow.mp4")
            check(result->ok() && result->out.isEmpty() && result->err.isEmpty() && time.elapsed()>idle &&
                get(target)==data,"quiet growth survives > 550 ms and completes all bytes");
        else if (cancel)
            check(result->cancelled && !result->timedOut && bytes==256,"cancellation is distinct from stall");
        else if (leaf=="stalled.mp4")
            check(result->timedOut && !result->cancelled && !result->err.isEmpty() && bytes==256 &&
                time.elapsed()<3000,"actual stall killed even with diagnostics");
        else
            check(!result->ok() && !result->timedOut && bytes==0 && result->err.contains("offline"),"disconnect exits without fabricating progress");
    };
    exercise("slow.mp4",false);
    exercise("stalled.mp4",false);
    exercise("cancel.mp4",true);
    exercise("offline.mp4",false);
    // F-P0-01: PhoneSource::pullTracked() emits strictly increasing intermediate (done, total) callbacks and reaches 100%!
    {
        q::PhoneSource trackedSrc(adb, q::PhoneSource::Access::ReadOnly);
        q::Job j;
        j.device = adbNow;
        j.source = adbFile("slow.mp4", quint64(data.size()));
        const QString trackedTarget = dir + "/tracked-slow.mp4";
        QVector<quint64> points;
        std::optional<q::PullResult> res;
        trackedSrc.pullTracked(j, trackedTarget, [&](q::PullResult r) { res = std::move(r); },
            [&](quint64 doneBytes, quint64 totalBytes) {
                check(totalBytes == quint64(data.size()), "pullTracked reports exact source totalBytes");
                check(points.isEmpty() || doneBytes > points.last(), "pullTracked byte progress strictly increases");
                points.append(doneBytes);
            });
        check(until([&] { return res.has_value(); }, 8000) && res->error.isEmpty() && get(trackedTarget) == data,
              "F-P0-01: PhoneSource::pullTracked completes cleanly");
        check(points.size() >= 2 && points.first() > 0 && points.first() < quint64(data.size()) &&
              points.last() == quint64(data.size()),
              "F-P0-01: PhoneSource::pullTracked emitted strictly increasing intermediate callbacks and reached 100%");
    }
    Preview preview(paths,&adb);
    bool frame=false;
    QStringList previewProgressMsgs;
    QObject::connect(&preview,&Preview::frame,&preview,[&](const QImage &im) { frame=!im.isNull(); });
    QObject::connect(&preview,&Preview::message,&preview,[&](const QString &m) {
        if (m.startsWith(QStringLiteral("复制到电脑 · "))) previewProgressMsgs.append(m);
    });
    const auto video=adbFile("slow.mp4",quint64(data.size()));
    preview.open(adbNow,video,{},false,true);
    check(until([&]{return !preview.busy();}) && frame,"real full preview probed and decoded a frame");
    check(previewProgressMsgs.size() >= 2 && previewProgressMsgs.last().endsWith(QStringLiteral("100%")),
          "F-P0-01: Preview::open emitted real live byte progress status messages");
    const auto copy=preview.completedCopy(adbNow,video);
    check(copy && get(copy->path)==data,"full preview obtained the original bytes");
    preview.close();
    frame=false;
    const auto longPull=adbFile("cancel.mp4",quint64(data.size()));
    preview.open(adbNow,longPull,{},false,true);
    const auto hasPartial=[&] {
        for (const auto &view:QDir(paths.work+"/runtime").entryInfoList({"view-*"},QDir::Dirs)) {
            if (copy && QFileInfo(copy->path).absolutePath()==view.absoluteFilePath()) continue;
            for (const auto &file:QDir(view.absoluteFilePath()).entryInfoList(QDir::Files))
                if (liveSize(file.absoluteFilePath())==256) return true;
        }
        return false;
    };
    check(until(hasPartial,5000),"preview has received real partial bytes before cancel");
    preview.close();
    check(until([&]{return !hasPartial();},5000) && !preview.busy() && !preview.completedCopy(adbNow,longPull) && !frame,
          "cancelled preview does not expose a partial result");
    pass("02 PASS: shared ADB pull watchdog and real full-preview decode/close.");
}

static void mtpTime(const m::Tools &tools,q::PhoneSource &source,const QString &dir,const QString &fixture) {
    const auto metadata=dir+"/metadata.txt", video=dir+"/metadata.mp4";
    {
        QFile file(metadata);
        const QByteArray chapters=";FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=1000\ntitle=One\n"
            "[CHAPTER]\nTIMEBASE=1/1000\nSTART=1000\nEND=2000\ntitle=Two\n";
        check(file.open(QIODevice::WriteOnly|QIODevice::NewOnly) && file.write(chapters)==chapters.size(),"synthetic chapters");
    }
    QProcess mux;
    mux.setWorkingDirectory(dir);
    mux.setProcessEnvironment(tools.environment());
    mux.start(tools.ffmpeg,{"-hide_banner","-v","error","-nostdin","-n","-i",fixture,"-i",metadata,
        "-map","0:v","-map","0:a","-map_chapters","1","-c","copy","-movflags","+use_metadata_tags",
        "-metadata","creation_time=2002-02-03T04:05:06Z",
        "-metadata","com.apple.quicktime.location.ISO6709=+35.1234+139.1234/",video});
    check(mux.waitForFinished(15000) && mux.exitStatus()==QProcess::NormalExit && mux.exitCode()==0,
          "synthetic chapter, GPS and capture-time source: "+QString::fromUtf8(mux.readAllStandardError()));
    const auto data=get(video);
    auto iso=q::mtpModificationTime("2001-01-01T09:00:00.1234567+09:00");
    SYSTEMTIME localDate{2001,1,0,1,0,0,0,0}, utcDate{};
    FILETIME dateFt{};
    check(TzSpecificLocalTimeToSystemTime(nullptr,&localDate,&utcDate) && SystemTimeToFileTime(&utcDate,&dateFt),
          "compute expected local->UTC FILETIME for OLE VT_DATE");
    const quint64 expectedLocalDate=(quint64(dateFt.dwHighDateTime)<<32)|dateFt.dwLowDateTime;
    check(iso==oldTime+1234567 && q::mtpModificationTime("2001-01-01T00:00:00Z")==oldTime &&
          q::mtpModificationTime("date:36892")==expectedLocalDate,
        "explicit zone, fractional precision, and OLE VT_DATE local->UTC conversion");
    for (const auto &bad:{"filetime:0","filetime:18446744073709551615","date:nan","date:-200000","2001-01-01T09:00:00",
                          "2001-01-01T09:00:00-00:00","2001-02-29T00:00:00Z","vendor-specific"})
        check(!q::mtpModificationTime(bad),QString("reject ambiguous or malformed time: ")+bad);
    mtp::Library library(nullptr,[data] { return std::make_unique<Driver>(data); });
    std::optional<mtp::Status> ready;
    library.refreshDevices([&](mtp::Status s){ready=s;});
    check(until([&]{return ready.has_value();}) && ready->ok() && library.current(mtpNow),"mock WPD inventory");
    const auto mtpJob=[&](const char *leaf,const QString &modified,bool keep) {
        auto j=paused(dir,leaf,quint64(data.size()));
        j.mtp=MtpOrigin{mtpNow,mtpFile(j,modified)};
        j.settings.metadata=keep;
        return j;
    };
    const auto known=mtpJob("known.mp4","filetime:126227808000000000",true);
    const auto precise=mtpJob("precise.mp4","2001-01-01T09:00:00.1234567+09:00",true);
    const auto noZone=mtpJob("date-no-zone.mp4","date:36892",true);
    const auto text=mtpJob("ambiguous-text.mp4","2001-01-01T09:00:00",true);
    const auto off=mtpJob("metadata-off.mp4","date:36892",false);
    const auto db=dir+"/mtp-db";
    seed(db,{known,precise,noZone,text,off});
    {
        q::Queue queue(db,tools,source,{},&library);
        check(queue.selectConnectionMode(ConnectionMode::Mtp) && queue.resume().ok(),"resume through real MTP Library");
        settle(queue,off,q::State::Completed);
        for (const auto &j:{known,precise,noZone}) {
            const auto expected=*q::mtpModificationTime(j.mtp->file.modified);
            const auto seen=row(queue,j.id);
            const auto ticks=diskTime(j.target);
            check(seen.state==q::State::Completed && ticks==expected &&
                seen.mtp->file.matchesFrozen(j.mtp->file),"MTP export preserves exact frozen timestamp: "+j.target);
        }
        // Ambiguous/zoneless ISO MTP file times silently skip mtime preservation while still preserving container metadata.
        {
            const auto &j=text;
            settle(queue,j,q::State::Completed);
            const m::Engine engine(tools);
            m::Cancel probeCancel{false};
            const auto origInfo=engine.inspect(video,probeCancel), savedInfo=engine.inspect(j.target,probeCancel);
            const auto tags=[](const m::Info &i) { return i.format["tags"].toObject(); };
            for (const auto &key:{"creation_time","com.apple.quicktime.location.ISO6709"})
                check(!tags(origInfo)[key].toString().isEmpty() && tags(origInfo)[key]==tags(savedInfo)[key],
                      QString("exact final container value preserved: ")+key);
            check(savedInfo.chapters.size()==2,"chapters preserved on ambiguous mtime export");
        }
        check(diskTime(off.target)!=0 && diskTime(off.target)!=oldTime,"metadata-off export succeeds");
    }

    // Real computer-export selection and draft admission, not a pre-seeded row.
    {
        auto fake=std::make_shared<Driver::EvidenceFixture>();
        mtp::Library selected(nullptr,[data,fake] { return std::make_unique<Driver>(data,fake); });
        ready.reset();
        selected.refreshDevices([&](mtp::Status s){ready=s;});
        check(until([&]{return ready.has_value();}) && ready->ok(),"select read-only mock device");
        const auto scope=selected.select(mtpNow);
        const auto select=[&](const q::Job &j,bool success=true) {
            std::optional<mtp::Status> status;
            MtpSelection selection;
            QVector<mtp::Library::RejectedEntry> rejected;
            auto file=j.mtp->file;
            file.object.nativePuid=QByteArray(16,file.originalName.front().toLatin1());
            selected.identifyForExport(scope,{{file.object.wpdPuid,"folder","storage",mtp::EntryType::Video,file,{}}},
                MediaKind::Video,[&](mtp::Status s,MtpSelection files,QVector<mtp::Library::RejectedEntry> omissions) {
                    selection=std::move(files); rejected=std::move(omissions); status=s;
                });
            check(until([&]{return status.has_value();}) && status->ok(),"export selection finished");
            if (success) check(selection.files.size()==1 && rejected.isEmpty(),"export selection accepted "+file.originalName);
            return selection;
        };
        const auto missingSpec=mtpJob("missing.mp4",{},true), zoneSpec=mtpJob("zoneless.mp4","date:45500",true),
                   ignoredSpec=mtpJob("omit-metadata.mp4",{},false),
                   validSpec=mtpJob("valid-time.mp4","filetime:126227808000000000",true);
        const auto readBefore=fake->reads.load();
        const auto validPick=select(validSpec);
        const auto zonePick=select(zoneSpec);
        const auto missingPick=select(missingSpec);
        check(fake->reads==readBefore && validPick.files.front().valid() &&
              zonePick.files.front().valid() && zonePick.files.front().modified=="date:45500" &&
              missingPick.files.front().valid() && missingPick.files.front().modified.isEmpty(),
              "B04: export selection never streams full video regardless of timestamp format");
        {
            std::optional<mtp::Status> rebound;
            selected.rebind({mtpNow,zonePick.files.front()},[&](mtp::Status s){rebound=s;});
            check(until([&]{return rebound.has_value();}) && rebound->ok() && fake->reads==readBefore,
                  "R6-04: VT_DATE rebind must not trigger a full stream read");
        }
        const auto selectedDb=dir+"/mtp-selection-db", exportDir=dir+"/mtp-selection-out";
        check(QDir().mkpath(exportDir),"isolated S02 export directory");
        const auto admit=[&](q::Queue &queue,const q::Job &spec,const MtpSelection &selection) {
            const auto result=queue.enqueueVideos(q::toSourceItems(selection,MediaKind::Video),spec.settings,exportDir,q::OutputMode::Computer,false);
            check(!result.focusId.isEmpty(),"enqueue selected video: "+result.message);
            return row(queue,result.focusId);
        };
        q::Job missing,zone,ignored,valid;
        const auto enableCpu=[&](q::Queue &queue) {
            queue.caps={{"libx264",{}, {},true,false,{}}};
            queue.capsKnown=true;
        };
        {
            q::Queue queue(selectedDb,tools,source,{},&selected);
            enableCpu(queue);
            check(queue.selectConnectionMode(ConnectionMode::Mtp),"MTP draft admission");
            missing=admit(queue,missingSpec,missingPick);
            zone=admit(queue,zoneSpec,zonePick);
            ignored=admit(queue,ignoredSpec,select(ignoredSpec));
            valid=admit(queue,validSpec,validPick);
            check(missing.draft && missing.mtp->file.modified.isEmpty() && missing.mtp->file.valid() &&
                  zone.mtp->file.modified=="date:45500" && zone.mtp->file.valid() && fake->reads==readBefore,
                  "B04: draft admission accepts both untimed and VT_DATE with zero stream reads");
        }
        {
            q::Queue queue(selectedDb,tools,source,{},&selected);
            enableCpu(queue);
            check(row(queue,missing.id).mtp->file==missing.mtp->file &&
                  row(queue,zone.id).mtp->file==zone.mtp->file,"persist untimed evidence through SQLite reopen");
            check(queue.selectConnectionMode(ConnectionMode::Mtp) && queue.startBatch().ok(),
                  "start persisted read-only drafts");
            settle(queue,valid,q::State::Completed);
            settle(queue,ignored,q::State::Completed);
            settle(queue,zone,q::State::Completed);
            settle(queue,missing,q::State::Completed);
            check(diskTime(valid.target)==oldTime,"FILETIME is exact on completed export");
            check(queue.processed(mtpNow,zone.mtp->file)==Processed::Saved,
                  "VT_DATE saved video shows Saved badge");
        }
        pass("S02 PASS: stream-free export selection & rebind for FILETIME, VT_DATE, and untimed MTP videos.");

        // R6-34: restoreBackup() from an untimed MTP video export (empty modified) round-trips cleanly.
        {
            const auto restoreDb=dir+"/r6-34-restore-db", restoreOut=dir+"/r6-34-restore-out";
            check(QDir().mkpath(restoreOut),"R6-34 isolated restore dir");
            auto parent=mtpJob("r6-34-untimed.mp4",{},true);
            parent.state=q::State::Completed;
            parent.attempt=q::freshId();
            parent.runs=1;
            parent.keep=true;
            check(parent.mtp->file.valid() && parent.mtp->file.modified.isEmpty(),
                  "R6-34 fixture parent has empty modified");
            const auto backupFile=q::inputPath(restoreDb,parent);
            check(QDir().mkpath(QFileInfo(backupFile).absolutePath()),"R6-34 backup dir");
            check(QFile::copy(video,backupFile),"R6-34 seed computer backup");
            parent.backup=q::observe(backupFile,never).stamp;
            parent.original=parent.backup;
            check(parent.backup.valid(),"R6-34 backup stamp");

            seed(restoreDb,{parent});
            const auto restoredTarget=restoreOut+"/restored-untimed.mp4";
            QString restoreId;
            {
                q::Queue queue(restoreDb,tools,source,{},&selected);
                check(queue.error().isEmpty(),"R6-34 initial queue open");
                const auto msg=queue.restoreBackup(parent.id,restoredTarget,&restoreId);
                check(!restoreId.isEmpty() && msg.ok(),"R6-34 enqueue restoreBackup: "+msg.message);
                settle(queue,row(queue,restoreId),q::State::Completed);
                check(get(restoredTarget)==data,"R6-34 restored file matches backup byte-for-byte");
            }
            {
                q::Store reopenedStore(restoreDb);
                const auto loaded=reopenedStore.load();
                check(reopenedStore.open() && loaded.size()==2,
                      "R6-34 Store::load() reloads untimed restore row without error: "+reopenedStore.error);
            }
            {
                q::Queue reopened(restoreDb,tools,source,{},&selected);
                check(reopened.error().isEmpty() && row(reopened,restoreId).state==q::State::Completed,
                      "R6-34 reopened Queue preserves untimed restore job");
            }
            pass("S10 PASS: R6-34 restoreBackup for untimed MTP video round-trips cleanly through Store::load().");
        }
    }

    const auto localSource=dir+"/local-source.mp4";
    {
        QFile localFile(localSource);
        check(localFile.open(QIODevice::WriteOnly|QIODevice::NewOnly) && localFile.write(data)==data.size(),
            "write local-only synthetic control");
    }
    check(setTime(localSource,adbFixtureTime()),"give local input an independent mtime");
    auto localTools=tools;
    localTools.workspace=dir;
    const m::Engine engine(localTools);
    m::Cancel localCancel{false};
    const auto info=engine.inspect(localSource,localCancel);
    const auto plan=engine.makePlan(info,known.settings,{{"libx264","CPU","fixture",true,false}});
    const auto encoded=engine.encode(info,plan,{},localCancel);
    check(info.ok() && encoded.finished() && encoded.report.mediaValid() && diskTime(encoded.path)==adbTime,
        "local Engine encode keeps its original file time without an MTP snapshot: "+encoded.error);
    pass("03 PASS: MTP snapshot time, container metadata preservation, stream-free admission, and untimed restoreBackup.");
}
};

int main(int argc,char **argv) {
    const auto fake=qEnvironmentVariable("PS_P1_FAKE_ADB");
    const auto recoveryBash=qEnvironmentVariable("PS_S09_NR_BASH");
    std::unique_ptr<QCoreApplication> app;
    if (fake.isEmpty() && argc==3 && QByteArrayView(argv[1])=="03") {
        app=std::make_unique<QApplication>(argc,argv);
        QApplication::setQuitOnLastWindowClosed(false);
    } else app=std::make_unique<QCoreApplication>(argc,argv);
    if (!fake.isEmpty()) return TestAccess<P1TransferTag>::fakeClient(app->arguments(),fake);
    const auto args=app->arguments();
    if (!recoveryBash.isEmpty()) return TestAccess<P1TransferTag>::recoveryClient(args,recoveryBash);
    if (args.size()==4 && args[1]=="s09-nonroot") {
        TestAccess<P1TransferTag>::nonRootRecovery(args[2],args[3]);
        return 0;
    }
    if (args.size()!=3 || !QStringList{"01","02","03","04","05"}.contains(args[1])) return 2;
    const auto fixture=QFileInfo(args[2]).absoluteFilePath();
    const auto data=get(fixture);
    check(!data.isEmpty(),"synthetic MP4 fixture");
    auto paths=RunPaths::locate();
    QTemporaryDir work(QFileInfo(fixture).absolutePath()+"/p1-work-XXXXXX");
    check(work.isValid(),"isolated runtime");
    paths.work=work.path();
    paths.adbHome=paths.work+"/runtime/adb/usb-identity";
    auto tools=m::Tools::locate();
    tools.workRoot=paths.work;
    tools.workspace=paths.work+"/runtime";
    for (const auto &d:{tools.workspace,paths.work+"/home",paths.work+"/tmp"})
        check(QDir().mkpath(d),"isolated runtime directory");
    check(paths.ready() && tools.ready(),"run beside the isolated V16 portable tools and .work");
    QTemporaryDir scratch(paths.work+"/tmp/p1-XXXXXX");
    check(scratch.isValid() && q::writableLocalDirectory(scratch.path()),"temporary workspace");
    paths.adb=QCoreApplication::applicationFilePath();
    AdbService adb(paths);
    TestAccess<P1TransferTag>::inject(adb,paths,fixture);
    q::PhoneSource source(adb,q::PhoneSource::Access::ReadOnly);
    if (args[1]=="01") TestAccess<P1TransferTag>::adbResume(paths,tools,adb,source,scratch.path(),quint64(data.size()));
    if (args[1]=="02") TestAccess<P1TransferTag>::adbWatchdog(paths,adb,scratch.path(),data);
    if (args[1]=="03") TestAccess<P1TransferTag>::mtpTime(tools,source,scratch.path(),fixture);
    if (args[1]=="04") TestAccess<P1TransferTag>::adbCalendarTimes(scratch.path(),data);
    if (args[1]=="05") TestAccess<P1TransferTag>::adbQueueTimes(tools,source,scratch.path(),quint64(data.size()));
    return 0;
}
