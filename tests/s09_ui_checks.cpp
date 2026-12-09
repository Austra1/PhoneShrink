#include "runtime/layout.h"
#include "ui/browser.h"
#include "ui/gallery.h"
#include "ui/product.h"
#include "ui/video_trial_launcher.h"
#include "media/desk.h"
#include "queue/window.h"
#include "common/photo_fixtures.h"
#include "catalog/thumbnail.h"
#include <QApplication>
#include <QBuffer>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QPushButton>
#include <QSemaphore>
#include <QSignalBlocker>
#include <QTabBar>
#include <QTextDocument>
#include <QThread>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace phoneshrink;
namespace {
const QByteArray root="/storage/emulated/0";
const FileObservation photo{root,root+"/DCIM/<b>&.jpg",100,70,3,1714566896,"2024-05-01 12:34:56 +0000"};
const FileObservation video{root,root+"/DCIM/<b>&.mp4",101,70,4,1714566896,photo.mtimeText};
const DeviceRef phone{"fixture","fake-device",7,Connection::Ready,"Synthetic Android"};
const MtpDeviceRef mtpPhone{{"fixture","USB-fixture","Synthetic MTP"},"session",Connection::Ready};
const mtp::Entry clip{"clip","dcim","volume",mtp::EntryType::Video,
    {{"volume-puid","folder-puid","clip-puid",{}},"<b>&.mp4","filetime:126227808000000000","mp4",100},{}};
const mtp::Entry newestClip{"newest","dcim","volume",mtp::EntryType::Video,
    {{"volume-puid","folder-puid","newest-puid",{}},"newest.mp4","filetime:133000000000000000","mp4",200},{}};
mtp::Entry makeHeicImg() {
    mtp::Entry e{"heic","dcim","volume",mtp::EntryType::Image,
        {{"volume-puid","folder-puid","heic-puid",{}},"photo.heic","filetime:126227808000000000","heic",32},{}};
    return e;
}
mtp::Entry makeBrokenHeicImg() {
    mtp::Entry e{"broken-heic","dcim","volume",mtp::EntryType::Image,
        {{"volume-puid","folder-puid","broken-heic-puid",{}},"broken.heic","filetime:126227808000000000","heic",32},{}};
    e.media.dimensions={FieldState::Known,{4000,3000},"WPD"};
    return e;
}
const mtp::Entry heicImg=makeHeicImg();
const mtp::Entry brokenHeicImg=makeBrokenHeicImg();
const mtp::Entry gifImg{"gif","dcim","volume",mtp::EntryType::Image,
    {{"volume-puid","folder-puid","gif-puid",{}},"anim.gif","filetime:126227808000000000","gif",35},{}};
const mtp::Entry fakeJpg{"fakejpg","dcim","volume",mtp::EntryType::Image,
    {{"volume-puid","folder-puid","fakejpg-puid",{}},"fake.jpg","filetime:126227808000000000","jpg",100},{}};

QByteArray tinyPngBytes() { return test_fixtures::tinyPngBytes(2, 2); }
QByteArray tinyHeicBytes() {
    static const QByteArray cached=[] {
        QFile f(runtime::installRoot() + "/tests/fixtures/heif/tiny.heic");
        if (!f.open(QIODevice::ReadOnly)) throw std::runtime_error("missing tiny.heic test fixture");
        const auto out = f.readAll();
        if (out.isEmpty()) throw std::runtime_error("empty tiny.heic test fixture");
        return out;
    }();
    return cached;
}
QByteArray tinyGifBytes() { return test_fixtures::tinyGifBytes(); }

void check(bool pass,const char *why) { if (!pass) throw std::runtime_error(why); }
bool until(const std::function<bool()> &ready,int ms=6500) {
    QElapsedTimer clock; clock.start();
    do {
        QCoreApplication::processEvents();
        if (ready()) return true;
        QThread::msleep(5);
    } while (clock.elapsed()<ms);
    return false;
}
void file(const QString &path,QByteArray bytes) {
    QFile f(path);
    check(f.open(QIODevice::WriteOnly|QIODevice::NewOnly) && f.write(bytes)==bytes.size(),"isolated input file");
}
RunPaths fixturePaths(const QString &work) {
    auto paths=RunPaths::locate();
    paths.work=work;
    paths.adb=work+"/never-launch/adb.exe";
    paths.adbHome=work+"/home";
    check(QDir().mkpath(paths.adbHome) && QDir().mkpath(work+"/tmp") &&
          QDir().mkpath(work+"/runtime"),"isolated desktop paths");
    return paths;
}
class Source final : public queue::Source {
public:
    bool current(const DeviceRef &) const override { return false; }
    void stop() override {}
    void pull(const queue::Job &,const QString &,Done done) override { done({"test forbids device transfers"}); }
};
class Driver : public mtp::Driver {
public:
    Driver(std::atomic_int &polls,std::atomic_int &problem) : polls(polls),problem(problem) {}
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override { return {mtpPhone}; }
    mtp::Inventory probeInventory(const mtp::Ticket &) override { ++polls; return {{mtpPhone},{.unavailable=problem}}; }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &,const mtp::Ticket &,const std::function<void(mtp::Batch)> &send) override {
        auto fake=fakeJpg;
        fake.view.bytes=quint64(tinyPngBytes().size());
        auto validHeic=heicImg;
        validHeic.view.bytes=quint64(tinyHeicBytes().size());
        send({{{"volume","volume-puid","Local volume",mtp::Storage::Internal,{},{}}},
            {{"dcim","volume","volume",mtp::EntryType::Directory,
             {{"volume-puid","volume-puid","folder-puid",{}},"DCIM",{}, {},0},{}},clip,validHeic,brokenHeicImg,gifImg,fake}});
        return {};
    }
    mtp::Status scanFolder(const MtpDeviceRef &,const mtp::Folder &,const mtp::Ticket &,
                           QVector<mtp::Entry> &entries) override {
        auto fake=fakeJpg;
        fake.view.bytes=quint64(tinyPngBytes().size());
        auto validHeic=heicImg;
        validHeic.view.bytes=quint64(tinyHeicBytes().size());
        entries={clip,newestClip,validHeic,brokenHeicImg,gifImg,fake};
        return {};
    }
    MtpSnapshot identify(const MtpDeviceRef &,const mtp::Entry &r,const mtp::Ticket &t) override {
        for (int i=0;i<20 && !*t;++i) QThread::msleep(10);
        auto found=r.view; found.object.nativePuid=QByteArray(16,'n'); return found;
    }
    MtpSnapshot rebind(const MtpOrigin &,const mtp::Ticket &) override { return {}; }
    void stream(const MtpDeviceRef &,const mtp::Entry *entry,const MtpSnapshot *,const mtp::Ticket &t,
                const mtp::Chunk &chunk) override {
        if (!entry) return;
        if (entry->id=="heic") {
            chunk(tinyHeicBytes());
            return;
        }
        if (entry->id=="broken-heic") { chunk(QByteArray(32,'\x01')); return; }
        if (entry->id=="gif") { chunk(tinyGifBytes()); return; }
        if (entry->id=="fakejpg") { chunk(tinyPngBytes()); return; }
        if (holdStream) {
            streamStarted=true;
            for (int i=0;i<300 && !*t && !releaseStream;++i) QThread::msleep(10);
            if (*t) { streamCancelled=true; return; }
        }
        chunk(QByteArray(int(entry->view.bytes),'v'));
    }
    QByteArray thumbnail(const MtpDeviceRef &,const mtp::Entry &,const mtp::Ticket &) override { return {}; }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &,const mtp::Ticket &) override { return {}; }
    std::atomic_bool holdStream{false}, streamStarted{false}, streamCancelled{false}, releaseStream{false};
private:
    std::atomic_int &polls,&problem;
};

} // namespace

struct S09UiTag {};
template<> struct phoneshrink::TestAccess<S09UiTag> {
static void adbUi(const QString &work) {
    const auto paths=fixturePaths(work);
    int replacements=0, imageCancelled=0;
    auto b=std::make_unique<Browser>(paths);
    const auto bytes=[](const FileObservation &f) {
        return QByteArray::number(f.bytes)+"|1714566896|70|"+QByteArray::number(f.inode)+"|81a4|"+f.mtimeText;
    };
    VideoLibrary::Read read=[&](const DeviceRef &,const QByteArray &script,int,Command::Done done,Command::Chunk chunk) {
        if (script==inspectCommand(photo.path)) {
            ++replacements;
            return VideoLibrary::Cancel([]{});
        }
        QTimer::singleShot(0,b.get(),[=] {
            const auto wire=script.isEmpty() ? QByteArray("shell_v2\n") :
                root+'\0'+"4096|1714566896|70|2|41ff|stamp"+'\0';
            if (script==libraryScanCommand(root,std::nullopt)) {
                chunk(QByteArray("2")+'\0'+photo.path+'\0'+video.path+'\0'+bytes(photo)+'\n'+bytes(video)+'\0');
                done({0,true,false,false,{},{}});
            } else done({0,true,false,false,wire,{}});
        });
        return VideoLibrary::Cancel([]{});
    };
    b->startLibrary(std::make_unique<VideoLibrary>(read));
    b->readService().devices={phone};
    emit b->readService().changed();
    b->show();
    check(until([&]{return !b->scanning() && b->library->fileCount(MediaKind::Video)==1;}),"synthetic ADB index");
    Gallery::View view;
    view.page=Gallery::Page::Folder;
    view.directory=photo.path.left(photo.path.lastIndexOf('/'));
    b->gallery->restoreView(view);
    auto &model=*b->catalog();
    check(until([&]{return !model.updating() && model.rowCount()==1;}),"visible ADB card");
    QTextDocument tooltip;
    tooltip.setHtml(model.data(model.index(0,0),Qt::ToolTipRole).toString());
    check(tooltip.toPlainText().contains("<b>&.mp4"),"HTML-like filename renders literally as tooltip");
    const auto filter= b->codec->findData("h264");
    check(filter>=0,"H264 filter exists");
    b->codec->setCurrentIndex(filter);
    check(until([&]{return !model.updating() && model.rowCount()==0 &&
          b->findChild<QLabel *>("galleryEmpty")->text().contains("尚未读取");}),"empty ADB filter explains missing metadata");
    b->codec->setCurrentIndex(0);
    check(until([&]{return !model.updating() && model.rowCount()==1;}),"clear filter restores video");

    // Under "编码·未读取" (#unread), receiving Preview::metadata updates metadata and drops the now-read clip from #unread.
    {
        const auto unreadIdx=b->codec->findData("#unread");
        check(unreadIdx>=0,"unread codec filter exists");
        b->codec->setCurrentIndex(unreadIdx);
        check(until([&]{return !model.updating() && model.rowCount()==1;}),"unread codec shows unread ADB video");
        auto *grid=b->gallery->videoView();
        grid->selectionModel()->setCurrentIndex(model.index(0,0),QItemSelectionModel::ClearAndSelect);
        b->focusVideo();
        const int focusedId=b->focused;
        check(focusedId==model.idAt(0),"ADB video focused under unread filter");
        b->preview.reading=true;
        BrowseMedia readMeta;
        readMeta.codec={FieldState::Known,"hevc","FFprobe"};
        readMeta.dimensions={FieldState::Known,{1920,1080},"编码尺寸"};
        readMeta.seconds={FieldState::Known,9.0,{}};
        emit b->preview.metadata(readMeta);
        check(until([&]{return !model.updating() && model.rowCount()==0;}),"reading metadata drops clip from #unread");
        b->codec->setCurrentIndex(0);
        check(until([&]{return !model.updating() && model.rowCount()==1;}),"restore all videos");
        grid->selectionModel()->setCurrentIndex(model.index(0,0),QItemSelectionModel::ClearAndSelect);
        b->focusVideo();
        check(b->clipStats->text().contains("HEVC") && b->clipStats->text().contains("1920 × 1080"),
              "ADB video metadata persists in inspector after clearing #unread");
        b->preview.reading=false;
    }

    // R6-26: ADB video preview buttons & readFocused() are gated by queuePriority/trialPriority,
    // and queueHasPriority(true) aborts an in-flight ADB video preview.
    {
        auto *grid=b->gallery->videoView();
        grid->selectionModel()->setCurrentIndex(model.index(0,0),QItemSelectionModel::ClearAndSelect);
        b->focusVideo();
        b->adb.listening=true;
        b->adb.session=phone.sessionId;
        b->libraryFixture=false;
        b->alarms();
        check(b->read->isEnabled() && b->play->isEnabled(),"ADB video read/play enabled when idle");
        b->preview.reading=true;
        const auto seqBefore=b->preview.sequence;
        b->queueHasPriority(true);
        check(!b->preview.busy() && b->preview.sequence!=seqBefore && !b->read->isEnabled() && !b->play->isEnabled() &&
              b->clipMessage->text().contains("已让出 USB"),
              "R6-26 queueHasPriority(true) stops in-flight ADB video preview and disables read/play");
        const auto seqBlocked=b->preview.sequence;
        b->readFocused(false,true);
        check(!b->preview.busy() && b->preview.sequence==seqBlocked,"R6-26 readFocused blocked during queuePriority");
        b->queueHasPriority(false);
        check(b->read->isEnabled() && b->play->isEnabled(),"ADB video read/play re-enabled after queue yields");
        b->trialHasPriority(true);
        check(!b->read->isEnabled() && !b->play->isEnabled(),"R6-26 trialHasPriority(true) disables ADB video read/play");
        b->readFocused(false,true);
        check(!b->preview.busy(),"R6-26 readFocused blocked during trialPriority");
        b->trialHasPriority(false);
        b->libraryFixture=true;
        b->adb.listening=false;
        b->adb.session.clear();
    }

    // R6-29: Destroying a standalone Preview while an ADB command is in flight must not crash/UAF.
    {
        auto early=std::make_unique<Preview>(paths,&b->adb);
        early->open(phone,video,{},false,true);
        check(early->busy(),"standalone Preview started async verifySource");
        early.reset();
        until([]{return false;},180);
    }

    int first=-1,last=-1;
    QObject::connect(&model,&CatalogModel::dataChanged,b.get(),[&](const QModelIndex &a,const QModelIndex &z) {
        first=a.column(); last=z.column();
    });
    BrowseMedia meta;
    meta.seconds={FieldState::Known,9.0,{}};
    meta.dimensions={FieldState::Known,{1280,720},{}};
    model.applyMedia(model.idAt(0),meta);
    check(first==0 && last==0 && model.entry(model.idAt(0)).media->dimensions.value.width()==1280,
          "video delegate column invalidated when metadata arrives");

    b->setMediaKind(MediaKind::Image);
    b->gallery->restoreView(view);
    check(until([&]{return !model.updating() && model.rowCount()==1;}),"visible ADB image");
    // Image unread-resolution filter (-1) updates when dimensions arrive.
    {
        const auto unreadRes=b->resolution->findData(-1);
        check(unreadRes>=0,"unread resolution filter exists");
        b->resolution->setCurrentIndex(unreadRes);
        check(until([&]{return !model.updating() && model.rowCount()==1;}),"unread resolution shows ADB image");
        auto *grid=b->gallery->videoView();
        grid->selectionModel()->setCurrentIndex(model.index(0,0),QItemSelectionModel::ClearAndSelect);
        b->focusVideo();
        const int focusedImg=b->focused;
        BrowseMedia imgMeta;
        imgMeta.codec={FieldState::Known,"JPEG","文件内容"};
        imgMeta.dimensions={FieldState::Known,{4000,3000},"原始像素"};
        model.applyMedia(focusedImg,imgMeta);
        check(until([&]{return !model.updating() && model.rowCount()==0;}),"reading dimensions drops image from unread-resolution filter");
        b->resolution->setCurrentIndex(0);
        check(until([&]{return !model.updating() && model.rowCount()==1;}),"reset resolution filter");
        grid->selectionModel()->setCurrentIndex(model.index(0,0),QItemSelectionModel::ClearAndSelect);
        b->focusVideo();
        check(b->clipStats->text().contains("4000 × 3000"),"ADB image inspector shows updated dimensions");
    }
    b->focused=model.idAt(0);
    b->libraryMediaRead=read;
    // Keep the gallery row visible while its identity is being rechecked.
    b->library->prioritizeTransfer(true);
    b->library->refreshReplaced(MediaKind::Image,phone,photo);
    check(!b->library->fresh(b->library->state().token,{photo}),"source marked stale while preview is queued");
    b->read->setEnabled(false);
    b->startImagePreview();
    check(b->read->isEnabled() && b->clipMessage->text().contains("已变化"),
          "stale preview gives feedback and restores read button");
    // A replacement already awaiting USB must not start when destroying an active image preview.
    replacements=0;
    b->library->prioritizeTransfer(true);
    {
        const QSignalBlocker block(b->library.get());
        b->library->refreshReplaced(MediaKind::Image,phone,photo);
    }
    int imageReads=0;
    const VideoLibrary::Read previewRead=[&](const DeviceRef &,const QByteArray &,int,Command::Done,Command::Chunk) {
        ++imageReads;
        return [&]{++imageCancelled;};
    };
    b->imageTask=new ThumbTask(b.get(),paths,previewRead,phone,photo,[](ThumbResult,ImagePreview){});
    check(until([&]{return imageReads==1;}) && b->imageTask->cancelShell,"explicit preview has a cancellable in-flight read");
    b.reset();
    std::fprintf(stderr,"cancelled image reads=%d, newly started replacement checks=%d\n",imageCancelled,replacements);
    check(imageCancelled==1 && replacements==0,"destructor cancels image task without restarting ADB work");
}

static void inventoryRetry(const QString &work) {
    struct Fixture {
        std::atomic_int sessions=0,polls=0,problem=0;
        std::atomic_bool oldEntered=false,oldReturned=false;
        QSemaphore releaseOld;
    };
    struct InventoryDriver final : Driver {
        std::shared_ptr<Fixture> state;
        const int generation;
        InventoryDriver(std::shared_ptr<Fixture> s) : Driver(s->polls,s->problem),state(std::move(s)),
            generation(++state->sessions) {}
        mtp::Inventory probeInventory(const mtp::Ticket &) override {
            ++state->polls;
            auto device=mtpPhone;
            device.sessionId=QString::number(generation);
            device.key.model=generation==1 ? "Old blocked phone" : "New phone";
            if (generation==1) {
                state->oldEntered=true;
                state->releaseOld.tryAcquire(1,6000); // A failing test still unwinds the simulated COM call.
                state->oldReturned=true;
            }
            return {{device},{}};
        }
    };
    auto state=std::make_shared<Fixture>();
    mtp::Library lib(nullptr,[state]{return std::make_unique<InventoryDriver>(state);});
    Browser browser(fixturePaths(work));
    browser.enableConnections(lib,[](auto){return true;},{},true,
        std::make_unique<VideoLibrary>(VideoLibrary::Read{}));
    browser.show();
    auto *choice=browser.findChild<QComboBox *>("connectionMode");
    check(choice!=nullptr,"connection selector");
    choice->activated(2);
    check(until([&]{return state->oldEntered.load();},1200),"first inventory entered");
    const auto first=browser.mtpInventory;
    choice->activated(1);
    check(first && *first && !browser.isMtp(),"switching off MTP cancels inventory");
    choice->activated(2);
    check(until([&]{return browser.mtpDevice().sessionId=="2" && !browser.mtpInventory &&
          !browser.scanning();},4500) && !state->oldReturned && state->sessions==2,
          "new inventory and library scan finish while old probe is still blocked");
    const auto fresh=browser.mtpDevice();
    const auto firstPoll=state->polls.load();
    check(until([&]{return state->polls>firstPoll && !browser.mtpInventory;},2200) && !state->oldReturned &&
          browser.mtpDevice()==fresh && state->sessions==2,"periodic refresh reuses the new worker while old inventory is blocked");
    state->releaseOld.release();
    check(until([&]{return state->oldReturned.load();},1000),"release the blocked inventory");
    const auto lastPoll=state->polls.load();
    check(until([&]{return state->polls>lastPoll && !browser.mtpInventory;},2300) &&
          lib.devices()==QVector<MtpDeviceRef>{fresh} && browser.mtpDevice()==fresh &&
          browser.devices->currentText()=="New phone" && state->sessions==2,
          "late old result cannot overwrite the new device; normal polling continues");
    std::printf("MTP inventory: fresh device and periodic polling before old release; old result discarded; %d probes, %d workers\n",
        state->polls.load(),state->sessions.load());
}

static void mtpUi(const QString &work) {
    const auto paths=fixturePaths(work);
    std::atomic_int polls=0,problem=0;
    Driver *driverPtr=nullptr;
    mtp::Library mtp(nullptr,[&]{
        auto d=std::make_unique<Driver>(polls,problem);
        driverPtr=d.get();
        return d;
    });
    Browser browser(paths);
    Source source;
    queue::Queue jobs(work+"/queue",{},source,{},&mtp);
    Product product(browser,jobs,source,{},QString{});
    browser.enableConnections(mtp,[&](auto mode){return product.selectConnectionMode(mode);},ConnectionMode::Mtp,true,
                              std::make_unique<VideoLibrary>(VideoLibrary::Read{}));
    browser.mtpInventoryTimer.stop();
    browser.show();
    check(until([&]{return browser.mtpBrowse->live() && !browser.mtpBrowse->busy() && !browser.mtpInventory &&
          !jobs.checking() && !browser.catalog()->updating();}),"synthetic MTP browse");
    until([]{return false;},350); // Settle pending gallery and focus timers before observing only inventory.
    auto *marker=browser.connectHelp;
    marker->setText("sentinel");
    browser.refreshMtpDevices();
    const bool noStartRefresh=marker->text()=="sentinel";
    const bool idleInventory=until([&]{return !browser.mtpInventory;});
    std::fprintf(stderr,"poll count=%d, no start refresh=%d, final text=%s\n",polls.load(),noStartRefresh,qPrintable(marker->text()));
    check(noStartRefresh && idleInventory && marker->text()=="sentinel" && polls==2,
          "steady online inventory causes no UI refresh at start or completion");
    problem=1;
    browser.refreshMtpDevices();
    check(until([&]{return !browser.mtpInventory;}) && marker->text().contains("暂时打不开手机存储"),
          "changed inventory hints still refresh");
    Gallery::View view; view.page=Gallery::Page::Folder; view.directory="dcim";
    browser.gallery->restoreView(view);
    auto &model=*browser.catalog();
    check(until([&]{return !model.updating() && model.rowCount()==1;}),"visible MTP video");
    auto *grid=browser.gallery->videoView();
    grid->selectionModel()->setCurrentIndex(model.index(0,0),QItemSelectionModel::ClearAndSelect);
    check(until([&]{return browser.mtpPick(false).has_value();}),"real MTP selection");
    // Run the real identify path, then invalidate the callback before it can open the export flow.
    product.enqueueMtp(queue::OutputMode::Computer,false);
    check(product.identifying && product.videoWriteHint->isVisible() &&
          product.videoWriteHint->text().contains("正在核对"),"read-only identification gives visible feedback");
    ++product.identifyingSequence;
    mtp::Library::cancel(std::exchange(product.identifying,{}));
    product.refreshConnectionActions();
    check(product.videoWriteHint->isHidden(),"identification feedback clears");

    // R6-26: Queue turning busy during video trial pull must cancel the pull and never open TrialDesk.
    {
        grid->selectionModel()->setCurrentIndex(model.index(0,0),QItemSelectionModel::ClearAndSelect);
        browser.focusVideo();
        jobs.caps={{"libx264","CPU","fixture",true,false}};
        product.tools=media::Tools::locate();
        product.tools.workRoot=work;
        product.tools.workspace=work+"/runtime";
        product.videoTrial->tools=product.tools;
        driverPtr->holdStream=true;
        driverPtr->streamStarted=false;
        driverPtr->streamCancelled=false;
        driverPtr->releaseStream=false;
        product.startTrial();
        check(product.videoTrial->pulling() && product.videoTrial->widget() &&
              product.videoTrial->widget()->objectName()=="trialTransfer",
              "R6-26 video trial pull dialog opened");
        check(until([&]{return driverPtr->streamStarted.load();},3000),"R6-26 mock MTP trial stream entered");
        jobs.current.id="simulated-active-job";
        product.progress();
        check(until([&]{return !product.videoTrial->pulling() && !product.videoTrial->active() && driverPtr->streamCancelled.load();},3000),
              "R6-26 Product::progress() cancelled pullingTrial when queue became busy");
        check(!browser.trialPriority,"R6-26 trialPriority cleared after abort");
        // Second guard: even if pull finishes after jobs.busy() turns true (without progress() cancelling first),
        // startTrial()'s open callback must refuse to open TrialDesk.
        jobs.current.id.clear();
        driverPtr->holdStream=true;
        driverPtr->streamStarted=false;
        driverPtr->streamCancelled=false;
        driverPtr->releaseStream=false;
        product.startTrial();
        check(until([&]{return driverPtr->streamStarted.load();},3000),"R6-26 second trial pull entered");
        jobs.current.id="simulated-race-job";
        driverPtr->releaseStream=true;
        check(until([&]{return !product.videoTrial->pulling();},3000),"R6-26 second trial pull callback completed");
        check(!product.videoTrial->active() && !browser.trialPriority,"R6-26 open callback refused to open TrialDesk while queue busy");
        jobs.current.id.clear();
        driverPtr->holdStream=false;
    }

    // R6-28: MTP refreshFolder must sort newly added files by current sort order (Modified descending -> top).
    {
        model.sort(CatalogModel::Modified,Qt::DescendingOrder);
        check(until([&]{return !model.updating() && model.rowCount()==1;}),"sorted MTP folder before refresh");
        bool refreshed=false;
        check(browser.mtpBrowse->refreshFolder("dcim",[&](mtp::Status s){ refreshed=s.ok(); }),
              "start MTP refreshFolder");
        check(until([&]{return refreshed && !model.updating() && model.rowCount()==2;}),
              "MTP refreshFolder completed with newly added file");
        check(model.entry(model.idAt(0)).title=="newest.mp4",
              "R6-28 newly added MTP file sorted to top under Modified descending");
    }

    // R6-28 / S07: Separate decodable HEIC from undecodable content (which retains WPD 4000x3000 dimensions
    // and explicit decode failure), verify GIF settles Pending with browse-only notice, and verify content-sniffed PNG.
    {
        browser.setMediaKind(MediaKind::Image);
        browser.gallery->restoreView(view);
        check(until([&]{return !model.updating() && model.rowCount()==4;}),"MTP image folder has 4 fixtures");
        const auto focusByTitle=[&](const QString &name) {
            for (int r=0;r<model.rowCount();++r) {
                if (model.entry(model.idAt(r)).title==name) {
                    grid->selectionModel()->setCurrentIndex(model.index(r,0),QItemSelectionModel::ClearAndSelect);
                    browser.focusVideo();
                    return model.idAt(r);
                }
            }
            return -1;
        };
        const int brokenId=focusByTitle("broken.heic");
        check(brokenId>=0,"focused undecodable broken.heic fixture");
        browser.readMtp(false);
        check(until([&]{return !browser.mtpPreviewTicket && !model.updating() && !browser.clipMessage->text().isEmpty() &&
              (browser.clipMessage->text().contains("无法识别") || browser.clipMessage->text().contains("无法预览") ||
               browser.clipMessage->text().contains("损坏"));}),
              "undecodable broken.heic preview finished with explicit decode error");
        check(model.entry(brokenId).media && model.entry(brokenId).media->dimensions.state==FieldState::Known &&
              model.entry(brokenId).media->dimensions.value==QSize(4000,3000) &&
              model.entry(brokenId).media->codec.state==FieldState::Unavailable,
              "undecodable broken.heic retained WPD 4000x3000 dimensions and settled codec");

        const int heicId=focusByTitle("photo.heic");
        check(heicId>=0,"focused valid photo.heic fixture");
        browser.readMtp(false);
        check(until([&]{return !browser.mtpPreviewTicket && !model.updating() &&
              model.entry(heicId).media && model.entry(heicId).media->codec.state==FieldState::Known;}),
              "valid photo.heic decoded cleanly");
        check(model.entry(heicId).media->codec.value=="HEIF" &&
              model.entry(heicId).media->dimensions.state==FieldState::Known &&
              model.entry(heicId).media->dimensions.value==QSize(16,16) &&
              !browser.frameView->pixmap().isNull() &&
              !browser.clipMessage->text().contains("此格式只可浏览，不支持压缩。"),
              "decodable HEIC renders preview with HEIF 16x16 metadata and is not marked browse-only");

        const int gifId=focusByTitle("anim.gif");
        check(gifId>=0,"focused GIF fixture");
        browser.readMtp(false);
        check(until([&]{return !browser.mtpPreviewTicket && !model.updating() &&
              browser.clipMessage->text().contains("GIF 只可浏览");}),
              "readable GIF preview retained GIF browse-only notice");
        check(model.entry(gifId).media &&
              model.entry(gifId).media->codec.state==FieldState::Known &&
              model.entry(gifId).media->dimensions.state==FieldState::Known &&
              model.entry(gifId).media->captured.state==FieldState::Unavailable &&
              model.entry(gifId).media->seconds.state==FieldState::Unavailable,
              "GIF preview settled Pending fields");

        const int fakeId=focusByTitle("fake.jpg");
        check(fakeId>=0,"focused fake.jpg (PNG content) fixture");
        browser.readMtp(false);
        check(until([&]{return !browser.mtpPreviewTicket && !model.updating() &&
              model.entry(fakeId).media && model.entry(fakeId).media->codec.state==FieldState::Known;}),
              "fake.jpg preview decoded by actual content");
        check(model.entry(fakeId).media->codec.value=="PNG" &&
              model.entry(fakeId).media->dimensions.value==QSize(2,2) &&
              !browser.frameView->pixmap().isNull(),
              "fake.jpg with PNG payload identified as PNG 2x2 and rendered preview");
        browser.setMediaKind(MediaKind::Video);
        browser.gallery->restoreView(view);
        check(until([&]{return !model.updating() && model.rowCount()==2;}),"returned to MTP video view");
        for (int r=0;r<model.rowCount();++r) {
            if (model.entry(model.idAt(r)).title=="<b>&.mp4") {
                grid->selectionModel()->setCurrentIndex(model.index(r,0),QItemSelectionModel::ClearAndSelect);
                browser.focusVideo();
                break;
            }
        }
    }

    const auto pick=browser.mtpPick(true);
    check(bool(pick),"focused MTP item");
    browser.mtpPreviewSource=pick;
    auto lease=std::make_shared<QTemporaryDir>(work+"/runtime/player-XXXXXX");
    check(lease->isValid(),"isolated preview lease");
    const auto path=lease->filePath("media");
    file(path,QByteArray(100,'p'));
    browser.preview.openLocal(path,100,lease,false);
    check(browser.preview.busy(),"active local playback/probe");
    model.computing=true;
    check(!browser.mtpPick(true),"model reordering makes the current pick unavailable");
    auto changed=clip.view; ++changed.bytes;
    browser.mtpPreviewTicket=std::make_shared<std::atomic_bool>(false);
    browser.mtpBrowse->priority(true);
    browser.mtpMediaUpdated(MediaKind::Video,mtpPhone,clip.view,changed);
    model.computing=false;
    check(!browser.preview.busy() && !browser.preview.playing() && !browser.mtpPreviewSource &&
          !browser.mtpPreviewTicket && !browser.mtpBrowse->yielding &&
          !browser.readService().active(),
          "edit closes retained preview even during model reordering and restores thumbnail priority");

    // R6-27: ADB -> MTP switch must clear stale ADB devices from devices combo box;
    // failed saved connection.ini restore must update main card & bottom queue strip.
    {
        browser.selectConnection(ConnectionMode::Adb,false);
        browser.devices->addItem("Stale ADB Phone");
        check(browser.devices->count()>0,"populated stale ADB device");
        browser.selectConnection(ConnectionMode::Mtp,false);
        check(browser.devices->count()==0 && !browser.devices->isVisible() &&
              browser.connectTitle->text()!="选择要浏览的手机",
              "R6-27 ADB->MTP cleared stale devices combo box");

        Browser b2(paths);
        Source s2;
        queue::Queue q2(work+"/queue-r627",{},s2,{},&mtp);
        Product p2(b2,q2,s2,{},QString{});
        b2.enableConnections(mtp,[](ConnectionMode){ return false; },ConnectionMode::Adb,false,
                             std::make_unique<VideoLibrary>(VideoLibrary::Read{}));
        check(!b2.connectionChosen() && p2.queueStatus->text().contains("选择连接方式后可开始或继续") &&
              b2.connectTitle->text()=="先选择连接方式",
              "R6-27 failed saved connection restore updated queue status strip and connect card");
    }

    // Desktop polish: unified history labels, generic player labels, adaptive cards, compact toolbar & tab order.
    auto *historyBtn=browser.findChild<QPushButton *>("productHistory");
    check(historyBtn && historyBtn->text()=="历史与备份","unified toolbar uses history & backup label");
    check(!media::playerLabel(media::Player::Modern).contains("K20") &&
          !media::playerLabel(media::Player::Compatible).contains("K20"),"player labels stay device-neutral");
    auto *tabs=product.window.findChild<QTabBar *>();
    check(tabs && tabs->count()>=3 && tabs->tabText(2)=="历史与备份","queue uses history & backup tab");
    auto *searchBox=browser.findChild<QLineEdit *>("gallerySearch");
    auto *backBtn=browser.findChild<QPushButton *>("galleryBack");
    check(searchBox && searchBox->minimumWidth()<=136 && browser.devices->minimumWidth()<=120,
          "compact toolbar minimums fit narrow window");
    check(backBtn && backBtn->nextInFocusChain()==browser.connectionBox,
          "connection selector sits in toolbar tab order");
    auto *folders=browser.gallery->groups;
    const int baseVideoH=grid->gridSize().height(), baseFolderH=folders->gridSize().height();
    QFont big=grid->font();
    big.setPointSize(22);
    grid->setFont(big);
    folders->setFont(big);
    QCoreApplication::processEvents();
    check(grid->gridSize().height()>baseVideoH && folders->gridSize().height()>baseFolderH,
          "gallery cards expand vertically for large fonts");
}
};

int main(int argc,char **argv) {
    QApplication app(argc,argv);
    const auto args=app.arguments();
    if (args.size()!=3) return 2;
    try {
        if (args[1]=="s09-adb-ui") TestAccess<S09UiTag>::adbUi(args[2]);
        else if (args[1]=="s09-mtp-ui") TestAccess<S09UiTag>::mtpUi(args[2]);
        else if (args[1]=="s09-inventory-retry") TestAccess<S09UiTag>::inventoryRetry(args[2]);
        else return 2;
    } catch (const std::exception &e) {
        std::fprintf(stderr,"%s\n",e.what());
        return 1;
    }
}
