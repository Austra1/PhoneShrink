#include "common/test_access.h"
#include "device/adb.h"
#include "device/protocol.h"
#include "mtp/read_cancellation.h"
#include "mtp/transaction.h"
#include "queue/files.h"
#include "queue/queue.h"
#include "queue/source.h"
#include "queue/store.h"
#include "runtime/local_path.h"
#include "runtime/startup.h"
#include "ui/browser.h"
#include "ui/catalog_model.h"
#include "ui/gallery.h"
#include "ui/mtp_browse.h"
#include "ui/product.h"
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QProcess>
#include <QPushButton>
#include <QSemaphore>
#include <sqlite3.h>
#include <windows.h>
#include <winioctl.h>
#include <cstdio>
#include <cstdlib>

using namespace phoneshrink;
namespace {
void check(bool ok,const char *why) {
    if (!ok) { std::fprintf(stderr,"FAIL %s\n",why); std::exit(1); }
}
bool until(const std::function<bool()> &ready,int budget=3000) {
    QElapsedTimer clock;
    clock.start();
    while (!ready() && clock.elapsed()<budget) {
        QCoreApplication::processEvents();
        QThread::msleep(4);
    }
    return ready();
}
struct Fixture {
    std::atomic_int sessions=0, inventories=0, full=0, folders=0, thumbs=0, nativelyCancelled=0, edits=0;
    std::atomic_bool block=false, blockThumb=false, responds=false, inRead=false, returned=false, allowEdit=false;
    QSemaphore release;
};
class Edit final : public mtp::Edit {
public:
    quint64 freeBytes() override { return 0; }
    MtpSnapshot observe() override { return {}; }
    QByteArray read(quint64,int) override { return {}; }
    void streamVisible(const mtp::Chunk &) override {}
    void begin() override {}
    bool write(quint64,QByteArray) override { return false; }
    void truncate(quint64) override {}
    void end() override {}
};
MtpOrigin mockOrigin(const MtpDeviceRef &device) {
    return {device,{{"v","d","f",QByteArray(16,'n'),QByteArray(16,'p')},"x.mp4","mtime","mp4",10}};
}
class Driver final : public mtp::Driver {
public:
    explicit Driver(std::shared_ptr<Fixture> s) : state(std::move(s)) {
        ref.sessionId=QString::number(++state->sessions);
    }
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override { ++state->inventories; return {ref}; }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &,const mtp::Ticket &ticket,const std::function<void(mtp::Batch)> &send) override {
        ++state->full;
        if (state->block) waitForDriver(ticket);
        QVector<mtp::Entry> rows;
        if (state->blockThumb) {
            rows << mtp::Entry{"clip0","vol","vol",mtp::EntryType::Video,
                {{"puid","puid","clip0-puid",{}},"clip0.mp4","filetime:126227808000000000","mp4",100},{}};
        }
        send({{{"vol","puid","Synthetic volume",mtp::Storage::Internal,{},{}}},rows});
        return {};
    }
    mtp::Status scanFolder(const MtpDeviceRef &,const mtp::Folder &,const mtp::Ticket &ticket,QVector<mtp::Entry> &rows) override {
        ++state->folders;
        if (state->block) waitForDriver(ticket);
        rows << mtp::Entry{};
        return {};
    }
    MtpSnapshot identify(const MtpDeviceRef &,const mtp::Entry &,const mtp::Ticket &) override { return {}; }
    MtpSnapshot rebind(const MtpOrigin &,const mtp::Ticket &) override { return {}; }
    void stream(const MtpDeviceRef &,const mtp::Entry *,const MtpSnapshot *,const mtp::Ticket &,const mtp::Chunk &) override {}
    QByteArray thumbnail(const MtpDeviceRef &,const mtp::Entry &,const mtp::Ticket &ticket) override {
        ++state->thumbs;
        if (state->blockThumb) waitForDriver(ticket);
        return {};
    }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &,const mtp::Ticket &) override {
        ++state->edits;
        if (state->allowEdit) return std::make_unique<Edit>();
        throw mtp::Failure{{mtp::Code::Io,"fixture must never edit"}};
    }
private:
    void waitForDriver(const mtp::Ticket &ticket) {
        if ((!state->block && !state->blockThumb) || ref.sessionId!="1") return;
        const mtp::ReadCancellation cancel(cancelDispatcher,ticket,[s=state] {
            if (++s->nativelyCancelled==1 && s->responds) s->release.release();
        });
        state->inRead=true;
        state->release.acquire();
        state->returned=true;
    }
    std::shared_ptr<Fixture> state;
    mtp::CancelDispatcher cancelDispatcher;
    MtpDeviceRef ref{{"fixture","USB-fixture","Fixture"},QString{},Connection::Ready};
};
void activate(QComboBox &combo,int item) {
    combo.setCurrentIndex(item);
    check(QMetaObject::invokeMethod(&combo,"activated",item),"activate real connection combo");
}
void startup(const QString &root,const QString &fakeAdb) {
    check(QFileInfo(fakeAdb).fileName()=="r2_fake_adb.exe" && QFileInfo(fakeAdb).isFile(),"require dedicated fake, never real ADB");
    int n=0;
    using C=ConnectionMode;
    const auto test=[&](std::optional<C> saved,bool autoUsb,C manual,bool button) {
        const auto work=root+QString("/case-%1").arg(++n);
        for (auto *d:{"home","runtime","tmp"}) check(QDir().mkpath(work+"/"+d),"isolated startup workspace");
        const auto home=work+"/home";
        const auto rt=work+"/runtime";
        { QFile marker(rt+"/fixture-only"); check(marker.open(QIODevice::WriteOnly),"ADB fixture marker"); }
        auto state=std::make_shared<Fixture>();
        mtp::Library lib(nullptr,[state]{return std::make_unique<Driver>(state);});
        Browser browser({root,work,fakeAdb,home,{},{},{}});
        browser.show();
        browser.enableConnections(lib,[](C){return true;},saved,autoUsb);
        auto *modes=browser.findChild<QComboBox *>("connectionMode");
        check(modes && modes->currentIndex()==(!saved ? 0 : saved==C::Adb ? 1 : 2),"restore visible choice");
        const auto adbStarted=[&]{return QFileInfo::exists(rt+"/started");};
        const auto adbQueried=[&]{return QFileInfo::exists(rt+"/inventory");};
        if (!autoUsb) {
            check(!until([&]{return state->sessions || state->inventories || state->full || adbStarted() ||
                                  adbQueried() || browser.readService().active();},250),
                "manual startup must not touch MTP or launch ADB automatically");
            std::printf("startup saved=%d before action: MTP inventory=0 open=0 scan=0, ADB start=0 inventory=0\n",
                !saved ? 0 : saved==C::Mtp ? 1 : 2);
            if (button) browser.findChild<QPushButton *>("firstConnect")->click();
            else activate(*modes,manual==C::Adb ? 1 : 2);
        }
        if (manual==C::Mtp)
            check(until([&]{return state->full>0;},8000) && state->inventories>0 && !adbStarted(),"MTP inventory and scan only after allowed start");
        else
            check(until(adbQueried,10000) && adbStarted() && !state->sessions,"fake ADB launch and enumeration only after allowed start");
        std::printf("startup saved=%d auto=%d manual=%d button=%d: MTP inventory=%d scan=%d, ADB start=%d inventory=%d\n",
            !saved ? 0 : saved==C::Mtp ? 1 : 2,autoUsb,manual==C::Mtp ? 1 : 2,button,
            state->inventories.load(),state->full.load(),adbStarted(),adbQueried());
    };
    test({},false,C::Mtp,false);
    test({},false,C::Adb,false);
    test(C::Mtp,false,C::Mtp,false);
    test(C::Mtp,false,C::Mtp,true);
    test(C::Adb,false,C::Adb,false);
    test(C::Adb,false,C::Adb,true);
    test(C::Mtp,true,C::Mtp,false);
    test(C::Adb,true,C::Adb,false);
}
void cancelScan(bool folder,bool responds) {
    auto state=std::make_shared<Fixture>();
    state->block=true;
    state->responds=responds;
    mtp::Library lib(nullptr,[state]{return std::make_unique<Driver>(state);});
    lib.refreshDevices();
    check(until([&]{return lib.devices().size()==1;}),"initial inventory");
    const auto old=lib.devices().first();
    const auto scope=lib.select(old);
    int callbacks=0,late=0;
    mtp::Status completion;
    const auto done=[&](mtp::Status s){++callbacks; completion=s;};
    const auto t=folder ? lib.scanFolder(scope,{"vol","puid","vol","puid"},[&](mtp::Status s,QVector<mtp::Entry> rows){
        late+=rows.size(); done(s);
    }) : lib.scan(scope,[&](mtp::Scope,mtp::Batch){++late;},done);
    check(until([&]{return state->inRead.load();}),"entered blocking directory call");
    QElapsedTimer clock;
    clock.start();
    mtp::Library::cancel(t);
    std::optional<mtp::Status> refresh,edit;
    lib.refreshDevices([&](mtp::Status s){refresh=s;});
    if (!responds)
        lib.edit(mockOrigin(old),
            [](mtp::Edit &,const mtp::Library::OwnerCall &){std::abort();},[&](mtp::Status s){edit=s;});
    check(until([&]{return callbacks && refresh && (responds || edit);},4500),"bounded cancel and pending refresh callback");
    const auto latency=clock.elapsed();
    check(state->nativelyCancelled>0 && !late && callbacks==1,"native cancellation attempted; no cancelled browse data");
    if (responds) {
        check(state->returned && refresh->ok() && completion.code==mtp::Code::Cancelled &&
              lib.live(scope) && state->sessions==1,"responsive scan releases the same worker and keeps the session");
    } else {
        check(!state->returned && completion.code==mtp::Code::ScanStalled && completion.detail.contains("重新连接") &&
            refresh->code==mtp::Code::Disconnected && !lib.live(scope) && lib.scanAvailable() &&
            edit->code==mtp::Code::Disconnected && !state->edits,"stalled read quarantined without permanent scan deadlock; no queued edit started");
        bool found=false;
        lib.refreshDevices([&](mtp::Status s){found=s.ok();});
        check(until([&]{return found && lib.devices().size()==1;}),"new-worker inventory while old read still blocked");
        const auto next=lib.select(lib.devices().first());
        check(next!=scope && next.device!=old,"old session cannot leak into new choice");
        state->block=false;
        int fresh=0;
        bool ready=false;
        lib.scan(next,[&](mtp::Scope who,mtp::Batch){if (who==next) ++fresh;},[&](mtp::Status s){ready=s.ok();});
        check(until([&]{return ready;}) && fresh==1 && callbacks==1 && !late && !state->edits,
            "replacement worker immediately serves new scan while old worker unwinds");
        state->release.release();
        check(until([&]{return state->returned && lib.scanAvailable();}),"retired worker can unwind");
    }
    std::printf("%s cancellation driverResponds=%d: %lld ms, status=%d, sessions=%d\n",
        folder?"folder":"library",responds,latency,int(completion.code),state->sessions.load());
}
void queuedBehindEdit() {
    auto state=std::make_shared<Fixture>();
    state->allowEdit=true;
    mtp::Library lib(nullptr,[state]{return std::make_unique<Driver>(state);});
    lib.refreshDevices();
    check(until([&]{return lib.devices().size()==1;}),"initial edit inventory");
    const auto scope=lib.select(lib.devices().first());
    std::atomic_bool started=false;
    bool committed=false, cancelled=false;
    const auto edit=lib.edit(mockOrigin(scope.device),[state,&started](mtp::Edit &,const mtp::Library::OwnerCall &) {
        started=true;
        state->release.acquire();
    },[&](mtp::Status s){committed=s.ok();});
    check(until([&]{return started.load();}),"fake edit entered");
    const auto scan=lib.scan(scope,{},[&](mtp::Status s){cancelled=s.code==mtp::Code::Cancelled;});
    mtp::Library::cancel(scan);
    check(until([&]{return cancelled;},600) && !*edit && !committed && lib.live(scope) &&
          lib.scanAvailable() && !state->full && !state->nativelyCancelled,"queued scan cancel leaves active edit alone");
    state->release.release();
    check(until([&]{return committed;}) && !*edit && state->sessions==1,"active edit keeps original worker and completes");
    std::puts("reading queued behind active edit: cancels only queued scan, edit completes");
}
void cancelBrowser(const QString &root) {
    auto state=std::make_shared<Fixture>();
    state->block=true;
    mtp::Library lib(nullptr,[state]{return std::make_unique<Driver>(state);});
    Browser browser({root,root,QString{},QString{},{},{},{}});
    browser.show();
    browser.enableConnections(lib,[](ConnectionMode){return true;},ConnectionMode::Mtp);
    auto *first=browser.findChild<QPushButton *>("firstConnect");
    auto *help=browser.findChild<QLabel *>("connectHelp");
    check(first && help && until([&]{return state->inRead.load();}),"browser opened blocking scan");
    first->click();
    check(until([&]{return first->text()=="查找手机" && help->text().contains("驱动尚未结束扫描");},4500),
          "UI exits busy and explains WPD did not finish");
    state->block=false;
    first->click();
    check(until([&]{return state->inventories==2 && state->full==2;}),
          "explicit retry refreshes inventory and completes fresh scan without deadlock");
    state->release.release();
    check(until([&]{return state->returned && lib.scanAvailable();}),"retired scan worker unwinds cleanly");
    std::puts("browser: stop -> reconnect notice -> user retry -> fresh scan");
}
void stalledThumbnail() {
    auto state=std::make_shared<Fixture>();
    state->blockThumb=true;
    mtp::Library lib(nullptr,[state]{return std::make_unique<Driver>(state);});
    CatalogModel model;
    Gallery gallery(model);
    MtpBrowse browse(lib,gallery,model,[]{});
    int lost=0;
    QObject::connect(&lib,&mtp::Library::scanSessionLost,&lib,[&](const QString &detail) {
        if (detail.contains(QStringLiteral("重新连接"))) ++lost;
    });
    lib.refreshDevices();
    check(until([&]{return lib.devices().size()==1;}),"thumbnail stall inventory");
    browse.scan(lib.devices().first());
    check(until([&]{return !browse.busy() && !model.updating() && model.rowCount()==1;}),"thumbnail stall scan");
    gallery.resize(QSize(1200,800));
    gallery.show();
    Gallery::View view;
    view.page=Gallery::Page::Folder;
    view.directory="vol";
    gallery.restoreView(view);
    gallery.updateState(browse.state(),{},false,false);
    check(until([&]{return state->inRead.load();}),"MtpBrowse entered blocking Driver::thumbnail");
    browse.priority(true); // Cancels active thumbnail ticket; driver ignores Cancel().
    check(until([&]{return lost==1 && lib.scanAvailable() && !browse.live();},4500),
          "stalled thumbnail quarantines worker, notifies scanSessionLost, and keeps scanAvailable");
    check(state->nativelyCancelled>0 && state->thumbs==1,"thumbnail attempted native cancel once");
    browse.priority(false);
    // Wait several thumbTimer intervals (65ms) to ensure MtpBrowse never loops/retries while quarantined.
    check(!until([&]{return state->thumbs>1;},300),"MtpBrowse must not retry stalled thumbnail");
    bool refreshed=false;
    lib.refreshDevices([&](mtp::Status s){refreshed=s.ok();});
    check(until([&]{return refreshed && lib.devices().size()==1;}),"new worker stays responsive while old thumbnail hangs");
    state->release.release();
    check(until([&]{return state->returned && lib.scanAvailable();}),"retired thumbnail worker unwinds cleanly");
    std::puts("stalled thumbnail: quarantined -> scanSessionLost -> zero retry storm -> recovered");
}

void switchAdbSession(const QString &root) {
    const DeviceRef a{"fixture-a","A",1,Connection::Ready,"Phone A"};
    const DeviceRef b{"fixture-b","B",2,Connection::Ready,"Phone B"};
    auto unauthorized=a;
    unauthorized.state=Connection::Unauthorized;
    const QByteArray storage="/storage/emulated/0";
    for (const QVector<DeviceRef> &next : {QVector<DeviceRef>{unauthorized}, {b}, {}}) {
        auto state=std::make_shared<Fixture>();
        mtp::Library lib(nullptr,[state]{return std::make_unique<Driver>(state);});
        int cancelled=0;
        Command::Done late;
        Browser browser({root,root,{},{},{},{},{}});
        auto index=std::make_unique<VideoLibrary>([&](const DeviceRef &,const QByteArray &script,int,
                Command::Done done,Command::Chunk) -> VideoLibrary::Cancel {
            if (script==libraryScanCommand(storage,std::nullopt)) {
                late=std::move(done); // Let a retired stream report completion after switching.
                return [&]{++cancelled;};
            }
            QTimer::singleShot(0,&browser,[=] {
                const auto data=script.isEmpty() ? QByteArray("shell_v2\n") :
                    (storage+'\0'+"4096|1714566896|70|2|41ff|stamp"+'\0');
                done({0,true,false,false,data,{}});
            });
            return []{};
        });
        auto *library=index.get();
        browser.enableConnections(lib,[](ConnectionMode){return true;},ConnectionMode::Adb,false,std::move(index));
        browser.show();
        auto *mode=browser.findChild<QComboBox *>("connectionMode");
        auto *card=browser.findChild<QWidget *>("connectCard");
        check(mode && card,"connection controls exist");
        browser.readService().devices={a};
        emit browser.readService().changed();
        check(until([&]{return late && !card->isVisible();}) && library->selectedDevice()==a,
              "phone A bound a root and started scanning");
        const auto token=library->state().token;
        auto oldCompletion=std::exchange(late,{});
        activate(*mode,2);
        check(cancelled==1 && library->selectedRow()==-1 && library->state().phase==ScanPhase::Waiting &&
              library->state().root.path.isEmpty() && library->state().volumes.isEmpty() &&
              library->files().isEmpty() && library->groups().isEmpty(),"switch discards the ADB session and cancels its scan");
        browser.readService().devices=next;
        emit browser.readService().changed();
        activate(*mode,1);
        oldCompletion({0,true,false,false,{},{}});
        if (next.isEmpty())
            check(library->selectedRow()==-1 && library->state().phase==ScanPhase::Waiting && card->isVisible(),
                  "no phone: connection card appears instead of old gallery");
        else if (next.front()==unauthorized)
            check(library->selectedDevice()==unauthorized && library->state().phase==ScanPhase::Unauthorized && card->isVisible(),
                  "unauthorized A: connection card appears instead of old gallery");
        else
            check(until([&]{return late && !card->isVisible();}) && library->selectedDevice()==b &&
                  library->state().token.generation>token.generation,"unique B auto-selects with a new scan generation");
        check(!browser.readService().active(),"no system ADB launched");
    }
}

void writeFileBytes(const QString &path, const QByteArray &data) {
    QFile f(runtime::fileApiPath(path));
    check(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(data) == data.size() && f.flush(),
          "write synthetic fixture file");
}

QByteArray readFileBytes(const QString &path) {
    QFile f(runtime::fileApiPath(path));
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
}

bool makeJunction(const QString &path, const QString &target) {
    const auto print = QDir::toNativeSeparators(target);
    const auto substitute = QStringLiteral(R"(\??\)") + print;
    struct {
        DWORD tag;
        WORD length, reserved, substituteOffset, substituteLength, printOffset, printLength;
        wchar_t names[2 * MAX_PATH];
    } data{};
    const auto total = (substitute.size() + print.size() + 2) * sizeof(wchar_t);
    if (total > sizeof(data.names) || !QDir().mkdir(path)) return false;
    data.tag = IO_REPARSE_TAG_MOUNT_POINT;
    data.substituteLength = WORD(substitute.size() * sizeof(wchar_t));
    data.printOffset = WORD(data.substituteLength + sizeof(wchar_t));
    data.printLength = WORD(print.size() * sizeof(wchar_t));
    data.length = WORD(8 + total);
    substitute.toWCharArray(data.names);
    print.toWCharArray(data.names + substitute.size() + 1);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(path).utf16()), GENERIC_WRITE,
        0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    DWORD ignored = 0;
    const bool ok = handle != INVALID_HANDLE_VALUE &&
        DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, &data, data.length + 8, nullptr, 0, &ignored, nullptr);
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    if (!ok) QDir().rmdir(path);
    return ok;
}

void legacyWorkspaceReconnect(const QString &root, const QString &fakeAdb) {
    check(QFileInfo(fakeAdb).fileName() == "r2_fake_adb.exe" && QFileInfo(fakeAdb).isFile(),
          "require dedicated fake ADB for workspace reconnect");
    const QString pkgNew = root + "/pkg-new";
    const QString oldWs = root + "/old-workspace";
    const QString newFakeAdb = pkgNew + "/tools/adb/adb.exe";
    check(QDir().mkpath(pkgNew + "/tools/adb") && QDir().mkpath(oldWs), "create workspace fixture dirs");
    writeFileBytes(oldWs + "/legacy-reconnect-fixture", "1");
    check(QFile::copy(fakeAdb, newFakeAdb), "copy fake ADB into package");

    for (const auto *sub : {"/home", "/tmp", "/runtime/queue", "/runtime/adb/usb-identity"})
        check(QDir().mkpath(oldWs + sub), "create workspace runtime tree");
    const QString queueDir = oldWs + "/runtime/queue";
    const QString backupPath = queueDir + "/legacy-backup.mp4";
    writeFileBytes(backupPath, QByteArray(1024, 'B'));
    media::Cancel never = false;
    const QByteArray backupId = queue::observe(backupPath, never).stamp.digest;
    check(!backupId.isEmpty(), "compute backup digest");
    {
        queue::Job first;
        first.id = queue::freshId();
        first.kind = MediaKind::Video;
        first.state = queue::State::Completed;
        first.mode = queue::OutputMode::PhoneReplace;
        first.device = {"legacy-session", "SYNTH-LEGACY-01", 7, Connection::Ready, "Android Phone"};
        first.source = {"/storage/emulated/0", "/storage/emulated/0/DCIM/legacy.mp4", 1024, 70, 77,
                        1714566896, "2024-05-01 12:34:56 +0000", false};
        first.target = queueDir + "/legacy-export.mp4";
        first.backup = queue::observe(backupPath, never).stamp;

        queue::Job normal;
        normal.id = queue::freshId();
        normal.kind = MediaKind::Video;
        normal.state = queue::State::Paused;
        normal.device = {"legacy-session", "SYNTH-LEGACY-01", 7, Connection::Ready, "Android Phone"};
        normal.source = {"/storage/emulated/0", "/storage/emulated/0/DCIM/normal.mp4", 2048, 70, 78,
                         1714566896, "2024-05-01 12:34:56 +0000", false};
        normal.target = queueDir + "/normal-out.mp4";

        queue::Store store(queueDir);
        check(store.open() && store.write({first, normal}), "seed existing queue rows");
    }

    const QString defaultWork = pkgNew + "/data";
    const auto resolved = runtime::resolveWorkspace({"PhoneShrink.exe", "--workspace", oldWs}, defaultWork);
    check(resolved.ok() && resolved.requested && resolved.path == QDir::cleanPath(oldWs),
          "resolveWorkspace accepted --workspace directory");
    QLockFile::LockError lockErr = QLockFile::NoError;
    auto workLock = runtime::lockApplicationDirectory(resolved.path, lockErr);
    check(bool(workLock) && lockErr == QLockFile::NoError, "lock workspace");
    QLockFile::LockError dupErr = QLockFile::NoError;
    check(!runtime::lockApplicationDirectory(resolved.path, dupErr) && dupErr == QLockFile::LockFailedError,
          "occupied workspace must reject second opener");

    RunPaths paths;
    paths.base = pkgNew;
    paths.work = resolved.path;
    paths.adb = newFakeAdb;
    paths.adbHome = resolved.path + "/runtime/adb/usb-identity";

    auto mtpState = std::make_shared<Fixture>();
    mtp::Library mtpLib(nullptr, [mtpState] { return std::make_unique<Driver>(mtpState); });
    Browser browser(paths);
    queue::PhoneSource source(browser.readService(), queue::PhoneSource::Access::ReadOnly);
    queue::PhoneSource trialSource(browser.readService(), queue::PhoneSource::Access::ReadOnly);
    media::Tools tools{paths.base, paths.work + "/runtime", {}, {}, {}, paths.work};
    queue::Queue legacyQueue(paths.work + "/runtime/queue", tools, source);
    check(legacyQueue.error().isEmpty() && legacyQueue.jobs().size() == 2,
          "existing queue opened in place with both rows intact");
    check(queue::observe(backupPath, never).stamp.digest == backupId,
          "backup digest stayed unchanged in place");

    Product product(browser, legacyQueue, trialSource, tools, tools.workspace + "/desktop-settings.json");
    browser.show();
    browser.enableConnections(mtpLib, [&](ConnectionMode mode) {
        return product.selectConnectionMode(mode);
    }, ConnectionMode::Adb, false);

    // Offline browse period: zero ADB launches, zero MTP scans, zero default data dir created.
    const QString rtDir = resolved.path + "/runtime";
    check(!until([&] {
        return mtpState->sessions || mtpState->inventories || browser.readService().active() ||
               QFileInfo::exists(rtDir + "/started");
    }, 250), "offline workspace open must not auto-connect USB or launch ADB");
    check(!QFileInfo::exists(defaultWork + "/runtime/queue"),
          "default data directory must not be created when --workspace is used");

    // Manual ADB reconnect via toolbar button.
    auto *connectBtn = browser.findChild<QPushButton *>("usb");
    check(connectBtn != nullptr, "USB connect button exists");
    connectBtn->click();
    check(until([&] {
        return browser.readService().active() &&
               browser.readService().devices.size() == 1 &&
               browser.readService().devices.first().serial == "SYNTH-LEGACY-01" &&
               browser.folders() >= 1;
    }, 12000), "fake ADB started, enumerated device, and completed library read callbacks");

    const auto launchLog = QString::fromUtf8(readFileBytes(rtDir + "/launch.log"));
    const auto callbacksLog = readFileBytes(rtDir + "/callbacks.log");
    check(launchLog.contains("cwd=" + QDir::toNativeSeparators(QDir::cleanPath(rtDir)), Qt::CaseInsensitive),
          "fake ADB launched in workspace runtime directory");
    check(callbacksLog.contains("features\n") && callbacksLog.contains("root\n") && callbacksLog.contains("scan\n"),
          "fake ADB completed features, root bind, and scan read callbacks");

    const auto liveDev = browser.readService().devices.first();
    std::optional<FileObservation> inspected;
    browser.readService().shell(liveDev, inspectCommand("/storage/emulated/0/DCIM/legacy.mp4"), 5000,
        [&](ToolResult r) {
            if (r.ok()) inspected = parseStat("/storage/emulated/0", "/storage/emulated/0/DCIM/legacy.mp4", r.out);
        });
    check(until([&] { return inspected.has_value(); }, 5000) &&
          inspected->bytes == 1024 && inspected->inode == 77,
          "explicit ADB read callback succeeded on reconnected workspace");
    check(readFileBytes(rtDir + "/callbacks.log").contains("inspect\n"), "inspect callback reached fake ADB");

    browser.readService().stop();
    check(until([&] { return !browser.readService().active(); }, 5000), "cleanly stopped fake ADB server");

    // Negative & junction boundary checks for --workspace.
    check(!runtime::resolveWorkspace({"app", "--workspace"}, defaultWork).ok(), "missing --workspace value rejected");
    check(!runtime::resolveWorkspace({"app", "--workspace="}, defaultWork).ok(), "empty --workspace= rejected");
    check(!runtime::resolveWorkspace({"app", "--workspace", pkgNew.left(3)}, defaultWork).ok(), "drive root rejected");
    check(!runtime::resolveWorkspace({"app", "--workspace", oldWs, "--workspace", pkgNew}, defaultWork).ok(), "duplicate --workspace rejected");
    const QString juncWs = root + "/ws-junction";
    check(makeJunction(juncWs, oldWs), "create junction to workspace");
    check(runtime::resolveWorkspace({"app", "--workspace", juncWs}, defaultWork).ok(), "junction path accepted by resolveWorkspace");
    QDir().rmdir(juncWs);
    std::puts("workspace --workspace offline open + ADB reconnect + read callbacks: PASS");
}

int mockAnchorAdbChild(const QStringList &args, const QString &stateFile) {
    if (args.size() < 9 || args[5] != "shell" || args[6] != "-T" || args[7] != "-n") return 91;
    const QString script = args[8];
    const QByteArray mode = readFileBytes(stateFile).trimmed();
    const QString logFile = stateFile + ".log";
    if (script.startsWith("su -c ")) {
        QFile f(logFile);
        if (f.open(QIODevice::WriteOnly | QIODevice::Append)) { f.write("WRITE\n"); f.close(); }
        if (mode == "ok") {
            if (script.contains("echo SWAPPED")) { std::puts("SWAPPED"); return 0; }
            if (script.contains("echo REQUESTED")) { std::puts("REQUESTED"); return 0; }
            if (script.contains("echo DONE")) { std::puts("DONE"); return 0; }
        }
        return 42;
    }
    if (script.contains("stat -c %s \"$p\" && sha256sum")) {
        // Visible readback for RootReplace::visible() after successful resume.
        if (mode == "ok") {
            const auto assetHash = readFileBytes(stateFile + ".asset_sha").trimmed();
            std::printf("512\n%s -\n512|1714566896|70|77|81a4|2024-05-01 12:34:56 +0000\n", assetHash.constData());
            return 0;
        }
        return 42;
    }
    if (mode == "disconnect-tid") {
        std::fputs("adb.exe: error: no device with transport id '7'\r\n", stderr);
        return 1;
    }
    if (mode == "disconnect-feature") {
        std::fputs("adb.exe: error: failed to get feature set: device offline\r\n", stderr);
        return 1;
    }
    if (mode == "perm-denied") {
        std::fputs("stat: cannot stat '/storage/emulated/0/DCIM/clip.mp4': Permission denied\r\n", stderr);
        return 42;
    }
    if (mode == "conflict-anchor") {
        std::puts("70:99");
        return 0;
    }
    if (mode == "conflict-exit47") {
        return 47;
    }
    if (mode == "ok") {
        std::puts("70:6");
        return 0;
    }
    return 42;
}

void disconnectVsConflict(const QString &root) {
    // End-to-end Queue + PhoneSource (NonRootReplace) with stale device list: disconnect -> Paused, perm denied -> Failed.
    const QString work = root + "/s05-conflict-work";
    for (const auto *sub : {"/home", "/tmp", "/runtime/queue"})
        check(QDir().mkpath(work + sub), "create disconnect/conflict workspace");
    const QString stateFile = work + "/runtime/mock-mode.txt";

    RunPaths paths;
    paths.base = root;
    paths.work = work;
    paths.adb = QCoreApplication::applicationFilePath();
    AdbService adb(paths);
    const DeviceRef dev{"s05-session", "SYNTH-S05", 7, Connection::Ready, "Android Phone"};
    adb.devices = {dev};
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("PS_S05_PROBE_MOCK", stateFile);
    TestAccess<>::seedAdb(adb, dev.sessionId, &env);

    queue::PhoneSource source(adb, queue::PhoneSource::Access::ReadWrite);
    media::Tools tools{root, work + "/runtime", {}, {}, {}, work};

    const auto makeReadyPhoneJob = [&](const QString &dbDir, const QString &name) {
        queue::Job j;
        j.id = queue::freshId();
        j.attempt = queue::freshId();
        j.kind = MediaKind::Video;
        j.mode = queue::OutputMode::PhoneReplace;
        j.state = queue::State::Paused;
        j.runs = 1;
        j.keep = true;
        j.device = dev;
        j.source = {"/storage/emulated/0", "/storage/emulated/0/DCIM/" + name.toUtf8(), 1024, 70, 77,
                    1714566896, "2024-05-01 12:34:56 +0000", false};
        j.target = QString::fromUtf8(j.source.path);
        check(QDir().mkpath(queue::attemptPath(dbDir, j)), "create attempt dir");
        writeFileBytes(queue::inputPath(dbDir, j), QByteArray(1024, 'A'));
        writeFileBytes(queue::assetPath(dbDir, j), QByteArray(512, 'B'));
        media::Cancel never = false;
        j.original = queue::observe(queue::inputPath(dbDir, j), never).stamp;
        j.backup = j.original;
        j.asset = queue::observe(queue::assetPath(dbDir, j), never).stamp;
        j.report = QJsonObject{{"mediaValid", true}, {"savingPassed", true}, {"needsReview", false}, {"outputBytes", j.asset.bytes}};
        queue::Store s(dbDir);
        check(s.open() && s.write({j}), "seed ready phone job");
        return j;
    };

    // Case A: Stale device list + transport-id disconnect -> Paused (recoverable!)
    {
        const QString dbDir = work + "/runtime/queue-disconnect";
        check(QDir().mkpath(dbDir), "disconnect db dir");
        makeReadyPhoneJob(dbDir, "clip.mp4");
        writeFileBytes(stateFile, "disconnect-tid");
        queue::Queue q(dbDir, tools, source);
        q.selectConnectionMode(ConnectionMode::Adb);
        check(q.resume().code == queue::ActionCode::Started, "start phone replace under stale-device disconnect");
        check(until([&] { return !q.busy() && q.jobs().first().state == queue::State::Paused; }, 8000),
              "disconnect with stale device list transitions to Paused");
        writeFileBytes(stateFile, "disconnect-feature");
        check(q.resume().code == queue::ActionCode::Started, "resume for second disconnect check");
        check(until([&] { return !q.busy() && q.jobs().first().state == queue::State::Paused; }, 8000),
              "feature-set offline stays Paused");
        std::puts("disconnect_vs_conflict Case A (stale-list disconnect -> Paused): PASS");
    }

    // Case B: Permission denied -> Failed, retryable cleanly
    {
        const QString dbDir = work + "/runtime/queue-perm";
        check(QDir().mkpath(dbDir), "perm db dir");
        makeReadyPhoneJob(dbDir, "clip.mp4");
        writeFileBytes(stateFile, "perm-denied");
        queue::Queue q(dbDir, tools, source);
        q.selectConnectionMode(ConnectionMode::Adb);
        check(q.resume().code == queue::ActionCode::Started, "start phone replace under permission denied");
        check(until([&] { return !q.busy() && q.jobs().first().state == queue::State::Failed; }, 8000),
              "permission denied transitions to Failed");
        check(q.jobs().first().hasLocalBackup(), "local backup preserved on failure");
        std::puts("disconnect_vs_conflict Case B (permission denied -> Failed + backup preserved): PASS");
    }
}
}

int main(int argc,char **argv) {
    if (const auto mockState = qEnvironmentVariable("PS_S05_PROBE_MOCK"); !mockState.isEmpty()) {
        QCoreApplication app(argc, argv);
        return mockAnchorAdbChild(app.arguments(), mockState);
    }
    QApplication app(argc,argv);
    const auto args=app.arguments();
    if (args.size()==4 && args[1]=="r2-usb") startup(QDir(args[2]).absolutePath(),args[3]);
    else if (args.size()==4 && args[1]=="r2-legacy-adb") legacyWorkspaceReconnect(QDir(args[2]).absolutePath(),args[3]);
    else if (args.size()==3 && args[1]=="s05-disconnect-conflict") disconnectVsConflict(QDir(args[2]).absolutePath());
    else if (args.size()==3 && args[1]=="r2-scan") {
        for (bool folder:{false,true}) for (bool responds:{true,false}) cancelScan(folder,responds);
        queuedBehindEdit();
        cancelBrowser(QDir(args[2]).absolutePath());
        stalledThumbnail();
    } else if (args.size()==3 && args[1]=="s08-adb-session") switchAdbSession(QDir(args[2]).absolutePath());
    else return 2;
}
