#include "ui/appearance/theme.h"
#include "ui/browser.h"
#include "ui/gallery.h"
#include "ui/product.h"
#include "mtp/transaction.h"
#include "queue/image_backend.h"
#include "media/desk.h"
#include "photo_fixture.h"
#include "core_video_fixtures.h"
#include <QApplication>
#include <QBuffer>
#include <QComboBox>
#include <QCheckBox>
#include <QDesktopServices>
#include <QUrl>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QSpinBox>
#include <QImageReader>
#include <QTransform>
#include <QLineEdit>
#include <QListView>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTabBar>
#include <QTableView>
#include <QTest>
#include <sqlite3.h>
#include <algorithm>
#include <stdexcept>

using namespace phoneshrink;
using namespace phoneshrink::queue;
namespace {
void check(bool ok,const char *why) { if (!ok) throw std::runtime_error(why); }
void check(bool ok,const QString &why) { if (!ok) throw std::runtime_error(why.toStdString()); }
template<class T> T &part(QObject &w,const char *id) {
    auto *item=w.findChild<T *>(id); check(item,id); return *item;
}
bool until(const std::function<bool()> &f,int timeout=7000) {
    QElapsedTimer clock; clock.start();
    do { QTest::qWait(20); if (f()) return true; } while (clock.elapsed()<timeout);
    return false;
}
void click(QObject &w,const char *id) {
    auto &b=part<QPushButton>(w,id);
    check(b.isVisible() && b.isEnabled(),id);
    QTest::mouseClick(&b,Qt::LeftButton);
}
void clickCard(QListView &cards,int row) {
    const auto index=cards.model()->index(row,0);
    cards.scrollTo(index);
    check(until([&] {return index.isValid() && cards.viewport()->rect().contains(cards.visualRect(index).center());}),
          "visible card");
    QTest::mouseClick(cards.viewport(),Qt::LeftButton,Qt::NoModifier,cards.visualRect(index).center());
}
void snapshot(QWidget &w,const QString &out,const char *name) {
    QTest::qWait(35);
    check(w.grab().save(out+'/'+name),name);
}
QByteArray readFile(const QString &path) {
    QFile f(path); check(f.open(QIODevice::ReadOnly),"read synthetic input"); return f.readAll();
}

const QString primary="volume-opaque", parent="parent-opaque";
const QString mp4="{B9820000-AE6C-4804-98BA-C57B46965FE7}", jpg="{38080000-AE6C-4804-98BA-C57B46965FE7}";
struct MtpData {
    MtpDeviceRef device;
    QVector<mtp::Entry> entries;
    QHash<QString,QByteArray> data;
    QHash<QString,QByteArray> nativeThumbnails;
    QByteArray thumb;
    std::atomic<int> inventories=0, scans=0, folderReads=0, exports=0, thumbs=0, picks=0, writes=0;
    std::atomic<int> previewChecks=0;
    std::atomic<quint64> gifStreamBytes=0;
    std::atomic<quint64> nativeBitmapStreamBytes=0;
    std::atomic<bool> changedPreview=false;
    std::atomic<bool> secondModified=false;
    std::atomic_int streamHoldMs=0;
    bool holdImageTrialStream=false; // Set before opening the fixture session.
    bool transactions=false;
    std::atomic_int writeFault=0; // 1: mismatched visible readback, 2: disconnect after one chunk, 3: write error, 4: truncate error.
    std::atomic_int editBegins=0, editEnds=0, editAborts=0;
    std::atomic_int copies=0;
    std::atomic_int copyFault=0; // 1: mismatched readback, 2: disconnect during readback, 3: fail before Commit, 4: fail after Commit before receipt.
    std::atomic_bool changedCopyFolder=false,changedCopySource=false;
    void add(QString id,QString folder,QString name,const QString &format,const QByteArray &bytes) {
        const auto size=quint64(bytes.size());
        data.insert(id,bytes);
        entries << mtp::Entry{id,folder,primary,format==mp4 ? mtp::EntryType::Video : mtp::EntryType::Image,
            {{"volume-puid",folder+"-puid",id+"-puid",{}},name,"2020-02-03T04:05:06Z",format,size},{}};
    }
};
class MemoryEdit final : public mtp::Edit {
public:
    MemoryEdit(MtpData &fixture,MtpSnapshot snapshot,QByteArray &file)
        : data(fixture),item(std::move(snapshot)),contents(file) {}
    quint64 freeBytes() override { return 64*1024*1024; }
    MtpSnapshot observe() override { item.bytes=contents.size(); return item; }
    QByteArray read(quint64 at,int n) override { return contents.mid(qsizetype(at),n); }
    void streamVisible(const mtp::Chunk &take) override {
        for(qsizetype at=0;at<contents.size();at+=MaxChunk) {
            auto block=contents.mid(at,MaxChunk);
            if (!at && data.writeFault==1) block[0]=char(block[0]^1);
            take(block);
        }
    }
    void begin() override {
        if (openSession) throw mtp::Failure{{mtp::Code::Io,"fixture edit session already open (missing EndEditObject)"}};
        openSession=true;
        ++data.editBegins;
    }
    bool write(quint64 at,QByteArray bytes) override {
        if (!openSession) throw mtp::Failure{{mtp::Code::Identity,"fixture write without begin"}};
        if (at>0 && data.writeFault==2) throw mtp::Failure{{mtp::Code::Disconnected,"fixture unplugged during write"}};
        if (data.writeFault==3) throw mtp::Failure{{mtp::Code::Io,"fixture write failure after begin"}};
        contents.replace(qsizetype(at),bytes.size(),bytes);
        return false;
    }
    void truncate(quint64 n) override {
        if (!openSession) throw mtp::Failure{{mtp::Code::Identity,"fixture truncate without begin"}};
        if (data.writeFault==4) throw mtp::Failure{{mtp::Code::Io,"fixture truncate failure after begin"}};
        contents.resize(qsizetype(n));
    }
    void end() override {
        if (!openSession) throw mtp::Failure{{mtp::Code::Identity,"fixture end without begin"}};
        openSession=false;
        ++data.editEnds;
    }
    void abort() noexcept override {
        if (!openSession) return;
        openSession=false;
        ++data.editAborts;
    }
private:
    MtpData &data;
    MtpSnapshot item;
    QByteArray &contents;
    bool openSession=false;
};
class Driver final : public mtp::Driver {
public:
    explicit Driver(MtpData &d): data(d) {}
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override { ++data.inventories; return {data.device}; }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &,const mtp::Ticket &,const std::function<void(mtp::Batch)> &send) override {
        ++data.scans;
        send({{{primary,"volume-puid","内部共享存储",mtp::Storage::Internal,{},{}}},{}});
        send({{},{{parent,primary,primary,mtp::EntryType::Directory,{{"volume-puid","volume-puid",parent+"-puid",{}},"DCIM",{}, {},0},{}},
                  {"folder-B",primary,primary,mtp::EntryType::Directory,{{},"下载",{}, {},0},{}}}});
        send({{},data.entries});
        return {};
    }
    mtp::Status scanFolder(const MtpDeviceRef &device,const mtp::Folder &dir,const mtp::Ticket &,
                           QVector<mtp::Entry> &rows) override {
        if (device!=data.device || dir.id!=parent || dir.puid!=parent+"-puid" ||
            dir.volumeId!=primary || dir.volumePuid!="volume-puid") return {mtp::Code::Identity,"wrong test folder"};
        const auto call=++data.folderReads;
        if (call<=2) {
            auto renamed=data.entries.at(0);
            renamed.view.originalName=call==1 ? "新视频.mp4" : "partial.mp4";
            auto moved=data.entries.at(1); // Same object ID was previously seen in the untouched sibling folder.
            moved.parentId=dir.id;
            moved.view.object.parentPuid=dir.puid;
            moved.view.originalName="移入视频.mp4";
            auto photo=data.entries.at(2);
            photo.id="new-image";
            photo.view.object.wpdPuid="new-image-puid";
            photo.view.originalName="新图片.jpg";
            rows={renamed,moved,photo};
        }
        return call==2 ? mtp::Status{mtp::Code::Partial,"fixture partially read folder"} : mtp::Status{};
    }
    MtpSnapshot identify(const MtpDeviceRef &,const mtp::Entry &e,const mtp::Ticket &) override {
        ++data.picks;
        if (e.id=="two" && data.secondModified && e.view.modified!="time-2")
            throw mtp::Failure{{mtp::Code::Identity,"修改时间已变化，无法核验对象身份"}};
        auto snap=e.view; snap.object.nativePuid=QByteArray(16,e.id[0].toLatin1());
        if (data.transactions) {
            snap.object.nativePuid=e.id.toUtf8().leftJustified(16,'\0',true);
            snap.object.nativeParentPuid=QByteArray(16,'p');
        }
        return snap;
    }
    void checkPreview(const MtpDeviceRef &device,const mtp::Entry &e,const mtp::Ticket &) override {
        ++data.previewChecks;
        if (device!=data.device || data.changedPreview || !std::any_of(data.entries.cbegin(),data.entries.cend(),[&](const auto &row) {
            return row.id==e.id && row.view==e.view;
        })) throw mtp::Failure{{mtp::Code::Identity,"原片快照已变化"}};
    }
    MtpSnapshot rebind(const MtpOrigin &o,const mtp::Ticket &) override { return o.file; }
    void stream(const MtpDeviceRef &,const mtp::Entry *row,const MtpSnapshot *frozen,const mtp::Ticket &ticket,
                const mtp::Chunk &send) override {
        ++data.exports;
        for (int i=data.streamHoldMs.load(); i>0 && !*ticket; i-=5) QThread::msleep(5);
        if (*ticket) throw mtp::Failure{{mtp::Code::Cancelled,"fixture cancelled"}};
        if (data.holdImageTrialStream) {
            QElapsedTimer timer; timer.start();
            while (!*ticket && timer.elapsed()<5000) QThread::msleep(5);
            if (*ticket) throw mtp::Failure{{mtp::Code::Cancelled,"fixture unplug during image read"}};
            throw mtp::Failure{{mtp::Code::Io,"fixture stream gate expired"}};
        }
        const auto key=row ? row->id : frozen->object.wpdPuid.chopped(5);
        auto bytes=data.data.value(key);
        if (key.startsWith("new-copy-")) {
            if (data.copyFault==2) throw mtp::Failure{{mtp::Code::Disconnected,"模拟副本回读时断线"}};
            if (data.copyFault==1 && !bytes.isEmpty()) bytes[0]=char(bytes[0]^1);
        }
        for (qsizetype offset=0;offset<bytes.size();offset+=64000) {
            const auto chunk=bytes.mid(offset,64000);
            if (row && row->view.originalName.endsWith(".gif",Qt::CaseInsensitive)) data.gifStreamBytes+=quint64(chunk.size());
            if (row && row->id=="large-bitmap-native") data.nativeBitmapStreamBytes+=quint64(chunk.size());
            send(chunk);
        }
    }
    QByteArray thumbnail(const MtpDeviceRef &,const mtp::Entry &entry,const mtp::Ticket &) override {
        ++data.thumbs;
        if (auto it=data.nativeThumbnails.constFind(entry.id); it!=data.nativeThumbnails.cend()) return *it;
        if (entry.id=="large") return "invalid WPD thumbnail";
        if (entry.view.originalName.endsWith(".gif",Qt::CaseInsensitive))
            throw mtp::Failure{{mtp::Code::Unavailable,"fixture has no WPD GIF thumbnail"}};
        return data.thumb;
    }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &origin,const mtp::Ticket &) override {
        ++data.writes;
        if (data.transactions && origin.device==data.device) {
            const auto i=data.data.find(origin.file.object.wpdPuid.chopped(5));
            if (i!=data.data.end()) return std::make_unique<MemoryEdit>(data,origin.file,i.value());
        }
        throw mtp::Failure{{mtp::Code::Permission,"unexpected write in UI fixture"}};
    }
    MtpSnapshot createCopy(const MtpOrigin &origin,const QString &name,VerifiedFile &candidate,const mtp::Ticket &ticket) override {
        return createCopy(origin,name,candidate,ticket,{});
    }
    MtpSnapshot createCopy(const MtpOrigin &origin,const QString &name,VerifiedFile &candidate,const mtp::Ticket &ticket,
                           const BeforeCreate &beforeCreate) override {
        if (*ticket || data.changedCopyFolder || data.changedCopySource)
            throw mtp::Failure{{mtp::Code::Identity,data.changedCopyFolder?"模拟原目录身份变化":"模拟原件身份变化"}};
        if (origin.device!=data.device || origin.file.object.nativeParentPuid!=QByteArray(16,'p') ||
            std::any_of(data.entries.cbegin(),data.entries.cend(),[&](const auto &row){
                return row.view.originalName.compare(name,Qt::CaseInsensitive)==0;
            })) throw mtp::Failure{{mtp::Code::Identity,"模拟目标撞名，未覆盖"}};
        if (beforeCreate && !beforeCreate())
            throw mtp::Failure{{mtp::Code::Cancelled,"已停止或无法登记新建意图；未新建手机文件"}};
        if (data.copyFault==3)
            throw mtp::Failure{{mtp::Code::Disconnected,"模拟 Commit 前写入流中断"}};
        const auto id="new-copy-"+QString::number(++data.copies);
        QByteArray bytes;
        for (qint64 at=0;at<candidate.stamp().bytes;) {
            const auto block=candidate.read(at,int(qMin<qint64>(4096,candidate.stamp().bytes-at)));
            check(!block.isEmpty(),"locked MTP candidate");
            bytes+=block; at+=block.size();
        }
        data.add(id,parent,name,name.endsWith(".mp4",Qt::CaseInsensitive)?mp4:jpg,bytes);
        if (data.copyFault==4)
            throw mtp::Failure{{mtp::Code::Disconnected,"模拟 Commit 后取回对象 ID 前断线"}};
        return identify(origin.device,data.entries.back(),ticket);
    }
private:
    MtpData &data;
};
class AdbSource final : public Source {
public:
    DeviceRef device;
    int pulls=0;
    bool paired=false;
    QHash<QByteArray,QByteArray> privatePayloads;
    bool current(const DeviceRef &d) const override { return d==device; }
    bool bindForReplace(DeviceRef &d) const override {
        if (d.serial!=device.serial || d.model!=device.model) return false;
        d=device; return true;
    }
    bool supportsReplace() const override {return true;}
    bool imageWriteAccepted(const DeviceRef &,const FileObservation &,image::Format) const override {return paired;}
    void pull(const Job &j,const QString &dest,Done done) override {
        ++pulls;
        const auto it=privatePayloads.constFind(j.source.path);
        if (it==privatePayloads.cend()) { done({"fixture leaves old job pending"}); return; }
        QFile::remove(dest);
        QFile f(dest);
        if (!f.open(QIODevice::WriteOnly|QIODevice::Truncate) || f.write(*it)!=it->size() || !f.flush()) {
            done({"无法写入模拟临时照片"}); return;
        }
        f.close();
        done({});
    }
    void stop() override {}
};
VideoLibrary::Read adbIndex(QObject &owner,const FileObservation &video,quint64 jpegBytes) {
    const auto root=video.root;
    const auto photo=root+"/DCIM/M05-样图.jpg";
    return [&owner,root,photo,video,jpegBytes](const DeviceRef &,const QByteArray &script,int,
                                             Command::Done done,Command::Chunk chunk) {
        const auto cancel=std::make_shared<bool>(false);
        QTimer::singleShot(10,&owner,[=] {
            const auto ok=[&](QByteArray out={}) {done({0,true,*cancel,false,std::move(out),{}});};
            if (*cancel) {ok(); return;}
            if (script.isEmpty()) {ok("shell_v2\n"); return;}
            if (script==sharedRootCommand()) {
                ok(root+'\0'+"4096|1714566896|70|2|41ff|stamp"+'\0'); return;
            }
            if (script==libraryScanCommand(root,std::nullopt)) {
                QByteArray msg="2"; msg+='\0'; msg+=video.path+'\0'+photo+'\0';
                msg+=QByteArray::number(video.bytes)+"|1714566896|70|3|81a4|2024-05-01 12:34:56.123456789 +0000\n";
                msg+=QByteArray::number(jpegBytes)+"|1714566896|70|4|81a4|2024-05-01 12:34:56.123456789 +0000"+'\0';
                chunk(msg); ok(); return;
            }
            done({1,true,false,false,{},"only local synthetic ADB catalog"});
        });
        return [cancel] {*cancel=true;};
    };
}
void runR68Photo(const QString &out,const QString &samples,QJsonObject &report) {
    auto paths=RunPaths::locate();
    paths.work=out+"/scratch";
    paths.adb=out+"/never-launch-adb.exe";
    paths.adbHome=paths.work+"/home";
    for (const auto &dir:{paths.adbHome,paths.work+"/tmp",paths.work+"/runtime",out+"/exports"}) check(QDir().mkpath(dir),"isolated paths");
    {
        QFile pf(paths.work+"/runtime/desktop-settings.json");
        check(pf.open(QIODevice::WriteOnly|QIODevice::Truncate),"seed isolated photo export folder");
        pf.write(QJsonDocument(QJsonObject{{"version",1},{"folder",out+"/exports"},{"backup",true}}).toJson());
    }
    const media::Tools tools{paths.base,paths.work+"/runtime",paths.ffmpeg,paths.ffprobe,paths.ffplay,paths.work};
    const auto gif=twoFrameGif();
    const auto jpeg=readFile(samples+"/jpeg-orientation-icc/source.bin");
    const auto png=readFile(samples+"/png-rgba16-metadata/source.bin");
    MtpData fixture;
    fixture.transactions=true;
    fixture.device={{"synthetic-r68","USB\\VID_FA00&PID_1001\\synthetic-r68","Android Phone"},"session-1",Connection::Ready};
    fixture.add("gif",parent,"Together-GIF.gif",jpg,gif);
    fixture.add("jpg",parent,"Together-JPEG.jpg",jpg,jpeg);
    fixture.add("png",parent,"Transparent-PNG.png",jpg,png);
    fixture.add("trial",parent,"OfflineTrial.jpg",jpg,jpeg);
    fixture.add("renamed",parent,"RenamedGIF.jpg",jpg,gif);
    fixture.add("large",parent,"LargeGIF.gif",jpg,previewGif(28,false));
    fixture.add("delayed",parent,"DelayedGIF.gif",jpg,previewGif(14,true));
    mtp::Library io(nullptr,[&]{return std::make_unique<Driver>(fixture);});
    mtp::TransactionWriter writer(io,true);
    Browser browser(paths);
    PhoneSource source(browser.readService(),PhoneSource::Access::ReadOnly);
    auto codec=std::make_shared<LocalImageProcessor>();
    Queue queue(tools.workspace+"/queue",tools,source,codec,&io,&writer);
    Product product(browser,queue,source,tools,tools.workspace+"/desktop-settings.json",codec,&writer);
    QObject::connect(&io,&mtp::Library::devicesChanged,&queue,&Queue::transportChanged);
    browser.enableConnections(io,[&](auto mode){return product.selectConnectionMode(mode);},{},false);
    browser.resize(1260,825); browser.show();
    click(browser,"chooseMtp");
    check(until([&]{return browser.mtpDevice().ready() && !browser.scanning();}),"mock MTP ready");
    click(browser,"mediaImage");
    auto &search=part<QLineEdit>(browser,"gallerySearch");
    auto &cards=part<QListView>(browser,"videoCards");
    auto &window=part<QDialog>(browser,"queueWindow");
    auto &purpose=part<QComboBox>(browser,"productImagePurpose");
    auto &enqueue=part<QPushButton>(browser,"productImageComputer");
    auto &hint=part<QLabel>(browser,"productImageWriteHint");
    auto &frame=part<QLabel>(browser,"previewFrame");
    auto &message=part<QLabel>(browser,"clipMessage");
    auto &preset=part<QComboBox>(browser,"productImagePreset");
    const auto find=[&](const QString &name,int count) {
        window.hide(); search.setText(name);
        check(until([&]{return cards.isVisible() && cards.model()->rowCount()==count && !browser.catalog()->updating();}),name);
    };
    const auto select=[&](const QString &name) { find(name,1); clickCard(cards,0); };
    select("Together-GIF");
    check(purpose.currentText()=="保存到电脑" && enqueue.text()=="加入队列" && !enqueue.isEnabled() &&
        !part<QPushButton>(browser,"productImageTrialOpen").isEnabled() && !preset.isEnabled() &&
        hint.text().contains("只可浏览") && !part<QPushButton>(browser,"productAdvanced").isVisible(),
        "GIF can be browsed but cannot be trialed, compressed or replaced; no video-only controls");
    // The mock has no WPD thumbnail. Its small default stream must be decoded and
    // painted in the card before the explicit read button is pressed.
    const auto colors=[](const QImage &image) {
        int red=0,blue=0;
        for (int y=0;y<image.height();++y) for (int x=0;x<image.width();++x) {
            const auto c=image.pixelColor(x,y);
            red+=(c.red()>220 && c.green()<40 && c.blue()<40);
            blue+=(c.blue()>220 && c.red()<40 && c.green()<40);
        }
        return red>30 && blue>30;
    };
    check(until([&]{return colors(cards.viewport()->grab(cards.visualRect(cards.model()->index(0,0))).toImage());}),
        "GIF thumbnail appears even without a WPD thumbnail resource");
    check(until([&]{return part<QPushButton>(browser,"read").isEnabled();}),"explicit GIF preview available");
    click(browser,"read");
    check(until([&]{return colors(frame.pixmap().toImage()) && message.text().contains("第一帧") &&
        message.text().contains("只可浏览");}),"GIF displays its first frame in the photo inspector");
    snapshot(browser,out,"01-gif-preview.png");
    for (const auto &example : {"LargeGIF","DelayedGIF"}) {
        const bool delayed=QString::fromLatin1(example)=="DelayedGIF";
        const auto before=fixture.gifStreamBytes.load();
        find(example,1);
        check(until([&]{return colors(cards.viewport()->grab(cards.visualRect(cards.model()->index(0,0))).toImage());}),
            "large GIF automatically loads a real bitmap even without a usable WPD thumbnail");
        const auto automatic=fixture.gifStreamBytes.load()-before;
        check(automatic>0 && automatic<=(delayed ? 2*1024*1024+64000 : 192000),"MTP closes the original stream without copying its tail");
        clickCard(cards,0);
        click(browser,"read");
        check(until([&]{return colors(frame.pixmap().toImage()) && message.text().contains(delayed ? "第 2 帧" : "第一帧");}),
            "large GIF inspector reads only a prefix and skips transparent frames");
        const auto explicitRead=fixture.gifStreamBytes.load()-before-automatic;
        check(explicitRead==automatic,"auto and explicit use the same bounded MTP read");
        qInfo() << example << "MTP bytes (automatic, explicit)" << automatic << explicitRead;
        snapshot(browser,out,delayed ? "01c-gif-skips-transparent.png" : "01b-large-gif-preview.png");
    }
    find("Together-",2); click(browser,"selectAllMedia");
    check(enqueue.isEnabled() && preset.isEnabled(),"including a GIF does not disable the JPEG");
    bool excluded=false;
    QTimer answer;
    QObject::connect(&answer,&QTimer::timeout,&browser,[&] {
        auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog) return;
        if (dialog->objectName()!="imageExportChoices") {dialog->reject(); return;}
        const auto text=part<QPlainTextEdit>(*dialog,"imageExportIssues").toPlainText();
        excluded=text.contains("Together-GIF.gif") && text.contains("只可浏览") && queue.jobs().isEmpty();
        part<QPushButton>(*dialog,"addEligibleImages").click();
    });
    answer.start(20); click(browser,"productImageComputer");
    check(until([&]{return window.isVisible() && queue.draftCount()==1;}) && excluded,"partial admission lists the GIF without starting the JPEG");
    answer.stop();
    const auto draft=queue.jobs().back();
    check(draft.draft && !draft.isPhone() && draft.runs==0 && !QFileInfo::exists(draft.target) && fixture.writes==0,
        "normal image action remains a draft until Start batch");
    select("Together-JPEG");
    click(browser,"productImageComputer");
    check(until([&]{return window.isVisible() && enqueue.isEnabled();}) &&
        queue.jobs().size()==1 && queue.jobs().front().id==draft.id && queue.jobs().front().draft,
        "re-adding the same JPEG locates the existing draft without duplicating it");
    click(window,"queueStart");
    check(until([&]{return queue.jobs().back().state==State::Completed;},20000),queue.jobs().back().detail);
    const auto saved=queue.jobs().back();
    const auto valid=[&](const Job &j) {
        return verifiedImageReport(j) && !j.report.contains("quickCheck") && !j.report.contains("phoneSpecPassed");
    };
    check(valid(saved) && QFileInfo(saved.target).size()<jpeg.size(),"JPEG save requires actual smaller, verified full image");
    select("RenamedGIF");
    QTest::qWait(180); // Settle background MTP thumbnail fallback before measuring enqueue USB pulls.
    const auto exportsBeforeRenamed=fixture.exports.load();
    click(browser,"productImageComputer");
    check(until([&]{return queue.draftCount()==1;}) && fixture.exports==exportsBeforeRenamed &&
        !queue.jobs().back().asset.valid(),
        "B06 zero-USB-pull enqueue queues misnamed .jpg without pre-pulling");
    click(window,"queueStart");
    check(until([&]{return !queue.busy() && queue.jobs().back().state==State::Skipped;},20000),
        "misnamed GIF is detected and skipped on execution in a single USB pull");
    const bool renamedExcluded=queue.jobs().back().state==State::Skipped && !QFileInfo::exists(queue.jobs().back().target);
    check(renamedExcluded && fixture.writes==0,"skipped misnamed GIF leaves no target file or phone write");
    select("Transparent-PNG");
    check(!preset.isEnabled() && enqueue.isEnabled(),"PNG always uses a lossless plan, not the JPEG control");
    select("Together-JPEG");
    check((purpose.model()->flags(purpose.model()->index(2,0))&Qt::ItemIsEnabled),"paired device can replace JPEG");
    purpose.setCurrentIndex(2);
    QTimer confirm;
    QObject::connect(&confirm,&QTimer::timeout,&browser,[&] {
        if (auto *dialog=QApplication::activeModalWidget())
            for (auto *b:dialog->findChildren<QPushButton *>()) if (b->text()=="加入替换队列") { b->click(); return; }
    });
    confirm.start(20); click(browser,"productImageComputer");
    check(until([&]{return window.isVisible() && queue.draftCount()==1;}),"explicit image replacement is a draft");
    confirm.stop();
    check(queue.jobs().back().isPhone() && queue.jobs().back().keep && purpose.currentIndex()==2 && fixture.writes==0,
        "replacement requires opt-in and keeps original image backup");
    part<QCheckBox>(window,"queueReviewBatch").setChecked(true);
    click(window,"queueStart");
    check(until([&]{return queue.jobs().back().state==State::NeedsReview;},20000),queue.jobs().back().detail);
    const auto reviewed=queue.jobs().back();
    check(reviewed.canSaveInstead() && valid(reviewed) && fixture.writes==0,
        "replacement waits for user to view the already verified image");
    snapshot(window,out,"02-photo-before-replace.png");
    check(queue.approve(reviewed.id).ok(),"approve existing verified image");
    check(until([&]{return queue.jobs().back().state==State::Completed;},20000),queue.jobs().back().detail);
    const auto replaced=queue.jobs().back();
    check(replaced.report==reviewed.report && readFile(inputPath(queue.workspace(),replaced))==jpeg &&
        fixture.data["jpg"].size()<jpeg.size() && fixture.writes==1,"mock write-back uses verified bytes and keeps original backup");
    select("OfflineTrial");
    click(browser,"productImageTrialOpen");
    auto &trial=part<QDialog>(browser,"productImageTrial");
    auto &save=part<QPushButton>(trial,"imageTrialSave");
    check(until([&]{return save.isVisible() && save.isEnabled();},20000),"verified whole-image trial ready");
    io.disconnect(fixture.device);
    check(until([&]{return !browser.mtpDevice().ready();}),"simulated MTP disconnected");
    const auto readCount=fixture.exports.load();
    check(save.text()=="另存已验证成品","image trial intentionally saves the verified whole image immediately");
    const auto offlineOut=out+"/offline-trial.jpg";
    QTimer::singleShot(30,&trial,[&] {
        if (auto *d=QApplication::activeModalWidget(); d && d->objectName()=="mediaPicker") {
            part<QLineEdit>(*d,"pickerPath").setText(offlineOut);
            part<QPushButton>(*d,"pickerAccept").click();
        }
    });
    click(trial,"imageTrialSave");
    check(until([&]{return QFileInfo::exists(offlineOut);},5000) &&
        queue.draftCount()==0 && fixture.exports==readCount && fixture.writes==1,
        "offline trial save directly exports verified file without queuing or rereading phone media");
    check(!browser.readService().active(),"no real ADB used");
    report={{"status","pass"},{"gifThumbnail",true},{"gifExplicitPreview",true},{"largeGifAutomatic",true},{"transparentGifSkipped",true},
        {"mixedAdmission",true},{"duplicateDraftLocated",true},{"misnamedGifRejectedBeforeDraft",renamedExcluded},{"jpegExport",saved.report},
        {"mockImageReplacement",replaced.report},{"offlineTrialSave",true}};
}

void runR610Photo(const QString &out,const QString &samples,QJsonObject &report,bool destinations=false) {
    auto paths=RunPaths::locate();
    paths.work=out+"/isolated"; paths.adb=out+"/never-launch-adb.exe"; paths.adbHome=paths.work+"/home";
    for (const auto &dir:{paths.adbHome,paths.work+"/tmp",paths.work+"/runtime",out+"/exports"}) check(QDir().mkpath(dir),"isolated paths");
    {
        QFile pf(paths.work+"/runtime/desktop-settings.json");
        check(pf.open(QIODevice::WriteOnly|QIODevice::Truncate),"seed isolated photo export folder");
        pf.write(QJsonDocument(QJsonObject{{"version",1},{"folder",out+"/exports"},{"backup",true}}).toJson());
    }
    const media::Tools tools{paths.base,paths.work+"/runtime",paths.ffmpeg,paths.ffprobe,paths.ffplay,paths.work};
    MtpData fixture;
    fixture.transactions=true; // Give every object a distinct full native MTP identity.
    fixture.device={{"synthetic-r610","USB\\VID_FA00&PID_1001\\synthetic-r610","R6.10 fixture"},"session-1",Connection::Ready};
    const auto add=[&](QString name) { fixture.add(name,parent,"Batch-"+name,jpg,readFile(samples+'/'+name)); };
    for (const auto &name:{"transparent.png","bitmap.bmp","apng-as-jpeg.jpg","animation-as-png.png",
                          "sequence-heif-as-jpeg.jpg","sequence-avif-as-png.png","motion-as-png.png",
                          "heic-motion-as-jpeg.jpg"}) add(name);
    const auto largeBitmap=readFile(samples+"/large-bitmap.bmp");
    fixture.add("large-bitmap-missing",parent,"LargeBitmapMissing.bmp",jpg,largeBitmap);
    fixture.add("large-bitmap-broken",parent,"LargeBitmapBroken.bmp",jpg,largeBitmap);
    fixture.add("large-bitmap-native",parent,"LargeBitmapNative.bmp",jpg,largeBitmap);
    fixture.add("static-with-motion-tag",parent,"StaticMotionHint.jpg",jpg,readFile(samples+"/jpeg-stale-motion-xmp.jpg"));
    if (destinations) {
        for (const auto &name:{"CopyOne","CopyMismatch","CopyCollision","CopyDirectory","CopySource"})
            fixture.add(name,parent,QString(name)+".png",jpg,readFile(samples+"/transparent.png"));
    }
    QImage thumbnail(90,55,QImage::Format_RGB32);
    thumbnail.fill(QColor("#e27a34"));
    QBuffer thumbBytes;
    check(thumbBytes.open(QIODevice::WriteOnly) && thumbnail.save(&thumbBytes,"PNG"),"native thumbnail fixture");
    fixture.nativeThumbnails.insert("large-bitmap-native",thumbBytes.data());
    fixture.nativeThumbnails.insert("large-bitmap-broken",thumbBytes.data().first(32)); // Nonempty PNG with no pixels.
    mtp::Library io(nullptr,[&]{return std::make_unique<Driver>(fixture);});
    mtp::TransactionWriter writer(io,destinations);
    Browser browser(paths);
    PhoneSource source(browser.readService(),PhoneSource::Access::ReadOnly);
    auto codec=std::make_shared<LocalImageProcessor>();
    Queue queue(tools.workspace+"/queue",tools,source,codec,&io,&writer);
    Product product(browser,queue,source,tools,tools.workspace+"/desktop-settings.json",codec,&writer);
    QObject::connect(&io,&mtp::Library::devicesChanged,&queue,&Queue::transportChanged);
    browser.enableConnections(io,[&](auto mode){return product.selectConnectionMode(mode);},{},false);
    browser.resize(1220,780); browser.show();
    click(browser,"chooseMtp");
    check(until([&]{return browser.mtpDevice().ready() && !browser.scanning() && !queue.checking();},15000),"mock MTP ready");
    click(browser,"mediaImage");
    auto &search=part<QLineEdit>(browser,"gallerySearch");
    auto &cards=part<QListView>(browser,"videoCards");
    auto &window=part<QDialog>(browser,"queueWindow");
    auto &format=part<QComboBox>(browser,"productPhotoFormat");
    auto &mode=part<QComboBox>(browser,"productPhotoMode");
    auto &quality=part<QSpinBox>(browser,"productPhotoQuality");
    const auto findOne=[&](const QString &name) {
        search.setText(name);
        check(until([&]{return cards.isVisible() && cards.model()->rowCount()==1 && !browser.catalog()->updating();}),name);
    };
    const auto painted=[&](const QString &name,const QColor &expected) {
        findOne(name);
        check(until([&] {
            const auto card=cards.viewport()->grab(cards.visualRect(cards.model()->index(0,0))).toImage();
            int hits=0;
            for (int y=0;y<card.height();++y) for (int x=0;x<card.width();++x)
                hits+=card.pixelColor(x,y).rgb()==expected.rgb();
            return hits>300;
        },12000),name+": automatic visible thumbnail");
    };
    // B06: MTP thumbnails prefer WPD native thumbnails and cap raw fallback at 4 MiB so 26 MiB BMPs never saturate USB.
    painted("LargeBitmapNative",QColor("#e27a34"));
    check(fixture.nativeBitmapStreamBytes==0,"valid WPD thumbnail did not read the 26 MiB original");

    findOne("StaticMotionHint");
    clickCard(cards,0);
    click(browser,"productImageTrialOpen");
    auto &jpegTrial=part<QDialog>(browser,"productImageTrial");
    check(until([&]{return part<QPushButton>(jpegTrial,"imageTrialSave").isVisible();},12000),
          "JPEG with residual MotionPhoto=1 reached verified default trial");
    snapshot(jpegTrial,out,"00-tag-only-jpeg-trial.png");
    const QPointer<QDialog> closed=&jpegTrial;
    click(jpegTrial,"imageTrialClose");
    check(until([&]{return closed.isNull();}),"close tag-only JPEG trial before next trial");
    format.setCurrentIndex(format.findData(int(image::Format::WebP)));
    mode.setCurrentIndex(mode.findData(false));
    quality.setValue(51);
    search.setText("transparent.png");
    check(until([&]{return cards.isVisible() && cards.model()->rowCount()==1 && !browser.catalog()->updating();}),"find PNG");
    clickCard(cards,0);
    click(browser,"read");
    check(until([&]{return !part<QLabel>(browser,"previewFrame").pixmap().isNull();}),"read transparent PNG");
    snapshot(browser,out,"01-photo-options.png");
    QTimer confirmPhoto;
    QObject::connect(&confirmPhoto,&QTimer::timeout,&browser,[&] {
        if (auto *dialog=qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            for (auto *button:dialog->findChildren<QPushButton *>())
                if (button->text()=="确认并试压") {button->click(); return;}
    });
    confirmPhoto.start(20);
    click(browser,"productImageTrialOpen");
    auto &trial=part<QDialog>(browser,"productImageTrial");
    auto &save=part<QPushButton>(trial,"imageTrialSave");
    check(until([&]{return save.isVisible() && save.isEnabled();},20000),"lossy trial preview and save");
    confirmPhoto.stop();
    check(part<QLabel>(trial,"imageTrialStatus").text().contains("透明通道") &&
          !part<QLabel>(trial,"imageTrialStatus").text().contains("未能读取完整的对比画面") &&
          !part<QLabel>(trial,"imageTrialOriginal").pixmap().isNull() &&
          !part<QLabel>(trial,"imageTrialCompressed").pixmap().isNull(),"two complete frames and attribute changes");
    snapshot(trial,out,"02-trial-webp.png");
    const auto trialOut=out+"/r610-trial.webp";
    QTimer::singleShot(30,&trial,[&] {
        if (auto *d=QApplication::activeModalWidget(); d && d->objectName()=="mediaPicker") {
            part<QLineEdit>(*d,"pickerPath").setText(trialOut);
            part<QPushButton>(*d,"pickerAccept").click();
        }
    });
    save.click();
    check(until([&]{return QFileInfo::exists(trialOut);},5000) && readFile(trialOut).startsWith("RIFF") &&
          queue.jobs().isEmpty(),"B05: trial saves verified WebP directly to disk without enqueuing");
    click(trial,"imageTrialClose");
    window.hide();
    search.setText("Batch-");
    check(until([&]{return cards.model()->rowCount()==8 && !browser.catalog()->updating();}),"find mixed static and motion");
    click(browser,"selectAllMedia");
    part<QCheckBox>(browser,"productPhotoIndividual").setChecked(true);
    bool saw=false;
    QTimer applyBatch;
    QObject::connect(&applyBatch,&QTimer::timeout,&browser,[&] {
        auto *d=qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!d || d->objectName()!="productPhotoBatch") return;
        const auto combos=d->findChildren<QComboBox *>("photoItemRoute");
        for (auto *c:combos) if (c->isVisible() && c->accessibleName().contains("bitmap.bmp")) {
            const auto idx=c->findData(int(image::Format::Png)*2+1);
            if (idx>=0) {c->setCurrentIndex(idx);break;}
        }
        saw=part<QLabel>(*d,"productPhotoBatchSummary").text().contains("可直接处理 8") &&
            queue.draftCount()==0 && !queue.busy();
        snapshot(*d,out,"03-mixed-photo-review.png");
        auto &accept=part<QPushButton>(*d,"confirmPhotoBatch");
        if (accept.isEnabled()) accept.click(); else d->reject();
    });
    applyBatch.start(20);
    click(browser,"productImageComputer");
    check(until([&]{return saw && queue.draftCount()==8;},20000),"B06: zero-USB-pull batch enqueue creates 8 drafts");
    applyBatch.stop();
    check(!queue.busy() && std::count_if(queue.jobs().cbegin(),queue.jobs().cend(),[](const auto &j) {
        return j.draft && j.plan["output"]=="PNG" && j.plan["preset"]=="lossless";
    })==1,"per-item adjustment freezes a lossless PNG route");
    click(window,"queueStart");
    check(until([&]{return queue.jobs().size()==8 && std::all_of(queue.jobs().cbegin(),queue.jobs().cend(),[](const auto &j){
        return j.state==State::Completed || j.state==State::Skipped;
    });},20000),"started batch completes valid static formats and safely skips dynamic disguised files");
    check(std::count_if(queue.jobs().cbegin(),queue.jobs().cend(),[](const auto &j){ return j.state==State::Completed; })==2 &&
          std::count_if(queue.jobs().cbegin(),queue.jobs().cend(),[](const auto &j){ return j.state==State::Skipped; })==6,
          "2 static photos published and 6 dynamic/disguised photos safely skipped on single pull");
    check(fixture.writes==0 && !browser.readService().active(),"computer-only routes and no real ADB");
    snapshot(window,out,"04-photo-results.png");
    report={{"status","pass"},{"dynamicExcluded",6},{"draftsStarted",2},{"losslessOverride",true},{"largeStillThumbnail",true},
            {"brokenWpdThumbnailFallback",true},{"nativeThumbnailOriginalBytes",qint64(fixture.nativeBitmapStreamBytes.load())},
            {"tagOnlyJpegTrial",true},
            {"lossyTrialSaved",true},{"phoneWrites",fixture.writes.load()}};
    if (!destinations) return;
    auto &purpose=part<QComboBox>(browser,"productImagePurpose");
    check(purpose.count()==3 && purpose.itemText(0)=="保存到电脑" &&
        purpose.itemText(1)=="保存副本到手机原目录" && purpose.itemText(2)=="替换手机原件",
        "same three destinations in documented order");
    part<QCheckBox>(browser,"productPhotoIndividual").setChecked(false);
    format.setCurrentIndex(format.findData(int(image::Format::WebP)));
    mode.setCurrentIndex(mode.findData(false)); quality.setValue(51);
    window.hide(); findOne("CopyOne"); clickCard(cards,0);
    check(purpose.model()->flags(purpose.model()->index(1,0))&Qt::ItemIsEnabled,"explicit MTP new-object permit");
    check(!(purpose.model()->flags(purpose.model()->index(2,0))&Qt::ItemIsEnabled),"MTP cannot silently replace PNG with WebP");
    purpose.setCurrentIndex(1);
    snapshot(browser,out,"05-photo-destinations.png");
    QTimer accept;
    QString refused;
    QObject::connect(&accept,&QTimer::timeout,&browser,[&]{
        if (auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget());
            dialog && dialog->objectName()=="productPhotoBatch")
            part<QPushButton>(*dialog,"confirmPhotoBatch").click();
        else if (auto *message=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            refused=message->text();message->accept();
        }
    });
    accept.start(20);click(browser,"productImageComputer");
    check(until([&]{return queue.draftCount()==1 || !refused.isEmpty();}) &&
        queue.draftCount()==1 && queue.jobs().back().mode==OutputMode::PhoneCopy && fixture.copies==0,
          "phone copy is only a draft until explicitly started: "+refused);
    accept.stop();
    snapshot(window,out,"06-copy-draft.png");
    click(window,"queueStart");
    check(until([&]{return !queue.busy() && queue.jobs().back().state==State::Completed;},20000),queue.jobs().back().detail);
    const auto saved=queue.jobs().back();
    const auto pngBytes=readFile(samples+"/transparent.png");
    check(saved.writePhase==2 && saved.phoneTarget->name.endsWith(".webp") &&
        saved.report["phoneReadback"].toBool() && fixture.copies==1 && fixture.writes==0 &&
        fixture.data["CopyOne"]==pngBytes && fixture.data["new-copy-1"].startsWith("RIFF"),
        "new bytes read back, correct extension, original untouched");
    check(Job::read(QJsonDocument(saved.json()).toJson()).has_value(),"MTP copy result can reopen");
    QFile sample(out+"/PNG-copy-on-simulated-MTP.webp");
    check(sample.open(QIODevice::WriteOnly) && sample.write(fixture.data["new-copy-1"])>0,"representative output");
    sample.close();
    snapshot(window,out,"07-copy-result.png");
    const auto submit=[&](const QString &id) {
        const auto row=std::find_if(fixture.entries.cbegin(),fixture.entries.cend(),[&](const auto &r){return r.id==id;});
        auto file=row->view; file.object.nativeParentPuid=QByteArray(16,'p');
        file.object.nativePuid=row->id.toUtf8().leftJustified(16,'\0',true);
        const MtpSelection scope{fixture.device,{file},MediaKind::Image,42,{}};
        const FrozenPhotos plans{{file.object.wpdPuid.toUtf8(),saved.plan}};
        const auto result=queue.enqueueImages(toSourceItems(scope,MediaKind::Image),image::Preset::Balanced,{},
                                              OutputMode::PhoneCopy,false,{},&plans);
        check(!result.focusId.isEmpty(),result.message);
        return queue.jobs().back();
    };
    for (const auto id:{"CopyCollision","CopyDirectory","CopySource","CopyMismatch"}) {
        const auto draft=submit(id);
        const auto count=fixture.copies.load();
        if (QByteArray(id)=="CopyCollision") fixture.add("already-there",parent,draft.phoneTarget->name,jpg,"unrelated bytes");
        fixture.changedCopyFolder=QByteArray(id)=="CopyDirectory";
        fixture.changedCopySource=QByteArray(id)=="CopySource";
        fixture.copyFault=QByteArray(id)=="CopyMismatch"?1:0;
        check(queue.startBatch().ok(),"explicit start of copy fault");
        check(until([&]{return !queue.busy() && queue.jobs().back().state==State::Failed;},20000),queue.jobs().back().detail);
        const auto failed=queue.jobs().back();
        check(!failed.report["phoneReadback"].toBool() && fixture.data[id]==pngBytes && fixture.writes==0,
            "failed copy does not claim success or mutate source");
        report[QString(id)]=failed.detail;
        if (QByteArray(id)=="CopyCollision") {
            check(fixture.data["already-there"]=="unrelated bytes","never overwrite collision");
            check(failed.writePhase==0 && queue.canCancel(failed) && failed.canSaveInstead(),
                  "S06 preflight collision keeps writePhase=0 and allows cancel/saveInstead");
        }
        if (QByteArray(id)=="CopyMismatch") {
            check(fixture.copies==count+1 && !failed.phoneTarget->receipt.isEmpty(),"persist transport-assigned object before readback");
            check(failed.writePhase==1,"S06 receipted copy keeps writePhase=1");
            fixture.copyFault=0;
            check(queue.retry(failed.id).ok(),"retry exact copy receipt");
            check(until([&]{return !queue.busy() && queue.jobs().back().state==State::Completed;},10000),queue.jobs().back().detail);
            check(fixture.copies==count+1 && queue.jobs().back().runs==1,"retry reads exact object without creating or compressing again");
        } else check(fixture.copies==count,"precondition failure did not create an object");
    }
    // B05: MTP new-copy interrupted after Commit before receipt -> Failed with writePhase=1,
    // discardCache cleans staged local cache without touching phone files.
    {
        fixture.add("CopyUnconfirmed",parent,"CopyUnconfirmed.png",jpg,pngBytes);
        const auto draft=submit("CopyUnconfirmed");
        const auto copiesBefore=fixture.copies.load();
        fixture.copyFault=4; // Commit succeeded on phone, disconnect before GetObjectID / receipt
        check(queue.startBatch().ok(),"start unconfirmed MTP copy fixture");
        check(until([&]{
            const auto st=queue.jobs().back().state;
            return !queue.busy() && (st==State::Paused || st==State::Failed);
        },20000), queue.jobs().back().detail);
        fixture.copyFault=0;
        const auto unconfirmed=queue.jobs().back();
        const QString createdId="new-copy-"+QString::number(copiesBefore+1);
        check(fixture.copies==copiesBefore+1 && fixture.data.contains(createdId) &&
              unconfirmed.writePhase==1 && unconfirmed.phoneTarget->receipt.isEmpty() &&
              queue.canDiscardCache(unconfirmed),
              "B05 post-Commit unreceipted copy enters Failed and allows cache cleanup");
        check(queue.discardCache(unconfirmed.id).ok() &&
              !QFileInfo::exists(assetPath(queue.workspace(),unconfirmed)) &&
              fixture.data.contains(createdId),
              "B05 discardCache cleans local cache without touching phone files");
    }
    report["phoneCopyReadback"]=saved.report;
}

void runTrackReview(const QString &out,const QString &package,QJsonObject &report) {
    auto paths=RunPaths::locate();
    paths.work=out+"/scratch"; paths.adb=out+"/never-launch-adb.exe";
    paths.ffmpeg=package+"/.tools/bin/media/ffmpeg.exe";
    paths.ffprobe=package+"/.tools/bin/media/ffprobe.exe";
    for (const auto &p:{paths.work+"/home",paths.work+"/tmp",paths.work+"/runtime"}) check(QDir().mkpath(p),"isolated folders");
    const media::Tools tools{package,paths.work+"/runtime",paths.ffmpeg,paths.ffprobe,{},paths.work};
    const auto source=tests::compatibleSdrFixture(tools,out+"/samples");
    const auto a=out+"/samples/Mixed-English.mp4", b=out+"/samples/Mixed-Japanese.mp4", c=out+"/samples/Mixed-NoSubtitle.mp4";
    const auto remux=[&](const QString &target,const QString &language,const QString &title) {
        const QStringList map=language.isEmpty()?QStringList{"-sn"}:
            QStringList{"-map","0:s","-metadata:s:s:0","language="+language,
                "-metadata:s:s:0","handler_name="+title,"-metadata:s:s:1","language=fra",
                "-disposition:s:0","0","-disposition:s:1","default"};
        tests::fixtureCommand(tools,tools.ffmpeg,
            QStringList{"-hide_banner","-v","error","-nostdin","-n","-i",source,"-map","0:v","-map","0:a"}+
            map+QStringList{"-c","copy",target});
    };
    remux(a,"eng","English captions");
    remux(b,"jpn","Japanese dialogue");
    remux(c,{},{});
    MtpData fixture;
    fixture.device={{"synthetic-track-review","USB\\VID_FA00&PID_1001\\synthetic-track-review","Synthetic Android"},
        "session-1",Connection::Ready};
    fixture.add("english",parent,QFileInfo(a).fileName(),mp4,readFile(a));
    fixture.add("japanese",parent,QFileInfo(b).fileName(),mp4,readFile(b));
    fixture.add("none",parent,QFileInfo(c).fileName(),mp4,readFile(c));
    fixture.add("broken",parent,"Mixed-Unreadable.mp4",mp4,"nonempty but not a movie");
    mtp::Library io(nullptr,[&]{return std::make_unique<Driver>(fixture);});
    mtp::TransactionWriter writer(io,false);
    Browser browser(paths);
    PhoneSource adb(browser.readService(),PhoneSource::Access::ReadOnly);
    Queue queue(tools.workspace+"/queue",tools,adb,{},&io,&writer);
    Product product(browser,queue,adb,tools,tools.workspace+"/desktop-settings.json",{},&writer);
    browser.enableConnections(io,[&](auto mode){return product.selectConnectionMode(mode);},{},false);
    browser.resize(1240,760);
    browser.show();
    click(browser,"chooseMtp");
    auto &cards=part<QListView>(browser,"videoCards");
    check(until([&]{return browser.mtpDevice().ready() && !browser.scanning() &&
        !queue.checking() && !queue.capabilities().isEmpty();},30000),"MTP session and codec ready");
    part<QLineEdit>(browser,"gallerySearch").setText("Mixed-");
    check(until([&]{return cards.model()->rowCount()==4 && !browser.catalog()->updating();}),
        QString("four MTP media observations, got %1").arg(cards.model()->rowCount()));
    click(browser,"selectAllMedia");
    click(browser,"quickCompact");
    QTimer changeSettings;
    bool configured=false;
    QObject::connect(&changeSettings,&QTimer::timeout,&browser,[&] {
        auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog) return;
        auto &encoder=part<QComboBox>(*dialog,"advancedEncoder");
        encoder.setCurrentIndex(encoder.findData("libx264"));
        part<QCheckBox>(*dialog,"advancedSdr4208").setChecked(true);
        part<QCheckBox>(*dialog,"advancedStereoAac").setChecked(true);
        part<QLineEdit>(*dialog,"advancedOmitSubtitleTracks").setText("2");
        configured=true;
        part<QPushButton>(*dialog,"advancedApply").click();
    });
    changeSettings.start(20); click(browser,"productAdvanced"); changeSettings.stop();
    check(configured && queue.jobs().isEmpty(),"configure common compatibility settings");
    // B06: video enqueue performs zero USB pulls (no pre-enqueue videoExportChoices dialog);
    // track omission and unreadable-file rejection happen in a single USB pull during execution.
    click(browser,"productEnqueueComputer");
    check(until([&]{return queue.draftCount()==4 && fixture.exports==0;},10000),
          "B06 zero-USB-pull enqueue creates all 4 drafts without pre-pulling");
    check(fixture.writes==0 && fixture.copies==0,"no phone writes before execution");
    for (const auto &job:queue.jobs())
        check(job.draft && !job.asset.valid() && !QFileInfo::exists(job.target),
              "queued video drafts persist without pre-pulling or writing target");
    auto &window=part<QDialog>(browser,"queueWindow");
    click(window,"queueStart");
    check(until([&]{return !queue.busy() && std::all_of(queue.jobs().cbegin(),queue.jobs().cend(),
        [](const auto &job){return job.state==State::Completed || job.state==State::Failed || job.state==State::NeedsReview;});},60000),
        "execute mixed video batch");
    media::Cancel inspect{false};
    int completed=0, failed=0;
    for (const auto &job:queue.jobs()) {
        if (job.inputName().contains("Unreadable")) {
            check(job.state==State::Failed,"unreadable video fails cleanly on execution");
            ++failed;
            continue;
        }
        check(job.state==State::Completed && job.report["mediaValid"].toBool(),job.detail);
        ++completed;
        const auto info=media::Engine(tools).inspect(job.target,inspect);
        const auto tracks=info.tracksOf("subtitle");
        const bool none=job.inputName().contains("NoSubtitle");
        check(info.ok() && (none ? tracks.isEmpty() : tracks.size()==1 && tracks.first()["tags"].toObject()["language"]=="fra"),
            "only the configured subtitle was omitted; French subtitle still present");
    }
    check(completed==3 && failed==1,"3 readable videos completed and 1 unreadable failed");
    check(fixture.writes==0 && fixture.copies==0,"MTP source media untouched");
    report={{"status","pass"},{"completed",completed},{"failed",failed}};
}
void runUnified(const QString &out,const QString &package,const QString &input,const QString &encoder,
                bool paired,QJsonObject &report) {
    auto paths=RunPaths::locate();
    paths.work=out+"/scratch"; paths.adb=out+"/never-launch-adb.exe";
    paths.ffmpeg=package+"/.tools/bin/media/ffmpeg.exe";
    paths.ffprobe=package+"/.tools/bin/media/ffprobe.exe";
    paths.ffplay=package+"/.tools/bin/preview/ffplay.exe";
    for (const auto &p:{paths.work+"/home",paths.work+"/tmp",paths.work+"/runtime",out+"/exports"}) check(QDir().mkpath(p),"isolated folders");
    const auto prefs=paths.work+"/runtime/desktop-settings.json";
    {
        QFile pf(prefs);
        check(pf.open(QIODevice::WriteOnly|QIODevice::Truncate),"seed isolated export folder");
        pf.write(QJsonDocument(QJsonObject{{"version",1},{"folder",out+"/exports"},{"backup",true}}).toJson());
    }
    const media::Tools tools{package,paths.work+"/runtime",paths.ffmpeg,paths.ffprobe,paths.ffplay,paths.work};
    const auto video=readFile(input);
    check(video.size()>1000000,"explicit synthetic audiovisual fixture");
    MtpData fixture;
    fixture.transactions=true;
    fixture.device={{"synthetic-r66","USB\\VID_FA00&PID_1001\\synthetic-r66","Android Phone"},"session-1",Connection::Ready};
    for (const auto &name:{"Quick","Full","Replace","Instead","Damage","Mismatch","Disconnect","VideoCopy"})
        fixture.add(name,parent,QString(name)+".mp4",mp4,video);
    mtp::Library io(nullptr,[&]{return std::make_unique<Driver>(fixture);});
    mtp::TransactionWriter writer(io,paired);
    Browser browser(paths);
    PhoneSource source(browser.readService(),PhoneSource::Access::ReadOnly);
    const auto codec=std::make_shared<LocalImageProcessor>();
    Queue queue(tools.workspace+"/queue",tools,source,codec,&io,&writer);
    Product product(browser,queue,source,tools,tools.workspace+"/desktop-settings.json",codec,&writer);
    QObject::connect(&io,&mtp::Library::devicesChanged,&queue,&Queue::transportChanged);
    browser.enableConnections(io,[&](auto mode){return product.selectConnectionMode(mode);},{},false);
    browser.resize(1240,760); browser.show();
    click(browser,"chooseMtp");
    check(until([&]{return browser.mtpDevice().ready() && !browser.scanning() && !queue.checking() && !queue.capabilities().isEmpty();},30000),"fixture and codecs ready");
    auto &cards=part<QListView>(browser,"videoCards");
    auto &search=part<QLineEdit>(browser,"gallerySearch");
    auto &purpose=part<QComboBox>(browser,"productVideoPurpose");
    auto &windows=part<QDialog>(browser,"queueWindow");
    check(purpose.count()==3 && purpose.itemText(1)=="保存副本到手机原目录" &&
        purpose.itemText(2)=="替换手机原件","video and image use the same destinations");
    const auto select=[&](const QString &name) {
        windows.hide();
        search.setFocus(); search.selectAll(); QTest::keyClicks(&search,name);
        check(until([&]{return cards.model()->rowCount()==1 && !browser.catalog()->updating();}),"find exact synthetic media");
        clickCard(cards,0);
        check(until([&]{return part<QPushButton>(browser,"productEnqueueComputer").isEnabled();}),"enqueue ready");
    };
    select("Quick");
    check(purpose.currentIndex()==0 && purpose.currentText()=="保存到电脑" &&
        part<QPushButton>(browser,"productEnqueueComputer").text()=="加入队列" &&
        part<QComboBox>(browser,"quickResolution").currentData()==1080 &&
        part<QComboBox>(browser,"quickFps").currentData()==30 &&
        part<QComboBox>(browser,"quickQuality").currentData()==3,"same quick defaults and safe primary action");
    check(bool(purpose.model()->flags(purpose.model()->index(2,0))&Qt::ItemIsEnabled)==paired,"exact MTP pairing controls replacement");
    if (!paired) {
        const auto labels=browser.findChildren<QLabel *>();
        check(std::any_of(labels.cbegin(),labels.cend(),[](const auto *l){return l->isVisible() && l->text().contains("暂不支持直接写回手机");}),
            "unpaired device displays the reason");
    }
    snapshot(browser,out,"00-purpose.png");
    click(browser,"quickCompact");
    if (!encoder.isEmpty()) {
        bool set=false;
        QTimer edit;
        QObject::connect(&edit,&QTimer::timeout,&browser,[&]{
            auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget()); if (!dialog) return;
            auto &combo=part<QComboBox>(*dialog,"advancedEncoder"); const auto at=combo.findData(encoder);
            if (at<0) { dialog->reject(); return; }
            combo.setCurrentIndex(at); set=true; click(*dialog,"advancedApply");
        });
        edit.start(20); click(browser,"productAdvanced"); edit.stop(); check(set,"chosen backend");
    }
    const auto enqueue=[&](const QString &name,bool phone,bool review=false) {
        purpose.setCurrentIndex(0);
        select(name);
        part<QCheckBox>(browser,"productKeepBackup").setChecked(phone);
        purpose.setCurrentIndex(phone?2:0);
        const auto reads=fixture.exports.load(), writes=fixture.writes.load();
        QTimer accept;
        QObject::connect(&accept,&QTimer::timeout,&browser,[&]{
            if (auto *modal=QApplication::activeModalWidget())
                for (auto *b:modal->findChildren<QPushButton *>()) if (b->text()=="加入替换队列") {b->click(); return;}
        });
        accept.start(20); click(browser,"productEnqueueComputer");
        check(until([&]{return queue.draftCount()==1 && windows.isVisible();}),"selected purpose persisted as draft");
        accept.stop();
        const auto draft=queue.jobs().last();
        check(draft.draft && draft.isPhone()==phone && draft.settings.validation==media::Validation::Quick &&
            fixture.exports==reads && fixture.writes==writes && !queue.busy(),"nothing processed before start");
        part<QCheckBox>(windows,"queueReviewBatch").setChecked(review);
        click(windows,"queueStart");
        check(until([&]{return !queue.busy() && queue.jobs().last().state!=State::Queued;},45000),"job reached a stable state");
        return queue.jobs().last();
    };
    const auto quick=enqueue("Quick",false);
    check(quick.state==State::Completed && quick.report["quickCheck"].toBool() && quick.report["mediaValid"].toBool(),quick.detail);
    report["quick"]=quick.report;
    if (!paired) { report["status"]="pass"; report["writes"]=fixture.writes.load(); return; }
    const auto waiting=enqueue("Replace",true,true);
    check(waiting.state==State::NeedsReview && waiting.canSaveInstead() && fixture.writes==0,waiting.detail);
    snapshot(windows,out,"01-replace-review.png");
    const auto readCount=fixture.exports.load();
    check(queue.approve(waiting.id).ok(),"approve existing candidate");
    check(until([&]{return !queue.busy() && queue.jobs().last().state!=State::Queued;},25000),"replacement completed");
    const auto replacement=queue.jobs().last();
    check(replacement.state==State::Completed && replacement.report["decodeMetrics"]==waiting.report["decodeMetrics"] && fixture.exports==readCount &&
        fixture.data["Replace"].size()<video.size() && replacement.backup.valid(),replacement.detail);
    report["replacement"]=replacement.report;
    const auto instead=enqueue("Instead",true,true);
    check(instead.state==State::NeedsReview && instead.canSaveInstead(),instead.detail);
    const auto writes=fixture.writes.load();
    const auto alternative=out+"/saved-instead-to-computer.mp4";
    check(queue.saveInstead(instead.id,alternative).ok(),"save already verified candidate instead");
    check(until([&]{return !queue.busy() && queue.jobs().last().state==State::Completed;}) &&
        QFileInfo::exists(alternative) && fixture.writes==writes && fixture.data["Instead"]==video,
        "save instead exported verified bytes without writing phone or re-encoding");
    purpose.setCurrentIndex(0);
    select("VideoCopy");
    check(purpose.model()->flags(purpose.model()->index(1,0))&Qt::ItemIsEnabled,"separate video MTP copy permit");
    purpose.setCurrentIndex(1);
    snapshot(browser,out,"02-video-copy-destination.png");
    click(browser,"productEnqueueComputer");
    check(until([&]{return queue.draftCount()==1;}),"video copy enqueue is draft");
    const auto draft=queue.jobs().back();
    check(draft.mode==OutputMode::PhoneCopy && fixture.copies==0,"no phone write on enqueue");
    click(windows,"queueStart");
    check(until([&]{return !queue.busy() && queue.jobs().back().state==State::Completed;},25000),queue.jobs().back().detail);
    const auto copied=queue.jobs().back();
    check(copied.report["phoneReadback"].toBool() && copied.report["mediaValid"].toBool() &&
          fixture.data["VideoCopy"]==video && fixture.copies==1 && fixture.writes==writes,
          "ordinary video MTP copy preserves source and fully verifies candidate");
    report["phoneVideoCopy"]=copied.report;
    const auto damage=enqueue("Damage",true,true);
    check(damage.canSaveInstead(),damage.detail);
    QFile corrupted(assetPath(queue.workspace(),damage));
    check(corrupted.open(QIODevice::ReadWrite) && corrupted.seek(corrupted.size()-2048) &&
        corrupted.write(QByteArray(2048,'\0'))==2048,"damage approved candidate tail in fixture only");
    corrupted.close();
    check(queue.approve(damage.id).ok(),"confirm a formerly verified task");
    check(until([&]{return !queue.busy() && queue.jobs().last().state!=State::Queued;}) &&
        queue.jobs().last().state!=State::Completed && fixture.writes==writes && fixture.data["Damage"]==video,
        "changed candidate cannot reach the simulated transport");
    report["damagedCandidate"]=queue.jobs().last().detail;
    fixture.writeFault=1;
    const auto mismatch=enqueue("Mismatch",true);
    check(mismatch.state!=State::Completed && mismatch.backup.valid() && mismatch.detail.contains("回读"),mismatch.detail);
    report["mismatch"]=mismatch.detail;
    fixture.writeFault=2;
    const auto unplugged=enqueue("Disconnect",true);
    check(unplugged.state!=State::Completed && unplugged.backup.valid() && QFileInfo(inputPath(queue.workspace(),unplugged)).isFile(),unplugged.detail);
    check(fixture.editBegins==fixture.editEnds+fixture.editAborts && fixture.editAborts>=1,
          "S06 MTP edit disconnect pairs begin() with abort()/end()");
    report["disconnect"]=unplugged.detail;
    report["status"]="pass";
}

void runP2(const QString &out,const QString &jpegPath,QJsonObject &report) {
    auto paths=RunPaths::locate();
    paths.work=out+"/scratch";
    paths.adb=out+"/unavailable-adb.exe";
    paths.adbHome=paths.work+"/runtime/adb/usb-identity";
    for (const auto &p:{paths.work+"/home",paths.work+"/tmp",paths.adbHome,out+"/exports"})
        check(QDir().mkpath(p),"isolated runtime");
    const auto preferences=paths.work+"/runtime/settings.json";
    {
        QFile file(preferences);
        check(file.open(QIODevice::WriteOnly|QIODevice::NewOnly),"isolated preferences");
        file.write(QJsonDocument(QJsonObject{{"version",1},{"folder",out+"/exports"}}).toJson());
    }
    const media::Tools tools{paths.base,paths.work+"/runtime",paths.ffmpeg,paths.ffprobe,paths.ffplay,paths.work};
    const auto jpeg=readFile(jpegPath);
    MtpData fixture;
    fixture.device={{"fixture","USB-fixture","Synthetic Android"},"session-1",Connection::Ready};
    fixture.add("jpg",parent,"旅途.jpg",jpg,jpeg);
    fixture.add("gif",parent,"旅途.gif",jpg,QByteArray::fromHex("47494638396101000100800000000000ffffff21f90401000000002c00000000010001000002024401003b"));
    mtp::Library io(nullptr,[&]{return std::make_unique<Driver>(fixture);});
    mtp::TransactionWriter writer(io,false);
    Browser browser(paths);
    AdbSource adb;
    adb.device={"fake-adb","fake-serial",1,Connection::Ready,"Synthetic"};
    const auto codec=std::make_shared<LocalImageProcessor>();
    Queue jobs(tools.workspace+"/queue",tools,adb,codec,&io,&writer);
    Product product(browser,jobs,adb,tools,preferences,codec,&writer);
    QObject::connect(&io,&mtp::Library::devicesChanged,&jobs,&Queue::transportChanged);
    FileObservation a{"/storage/emulated/0","/storage/emulated/0/DCIM/本地.jpg",quint64(jpeg.size()),4,1,3,"3",false};
    const auto index=adbIndex(browser,a,quint64(jpeg.size()));
    browser.enableConnections(io,[&](auto mode){return product.selectConnectionMode(mode);},{},false,
                              std::make_unique<VideoLibrary>(index));
    browser.resize(1240,730); browser.show();
    click(browser,"chooseMtp");
    check(until([&]{return browser.isMtp() && browser.mtpDevice()==fixture.device && fixture.scans>0 && !browser.scanning() &&
                          !jobs.checking();},15000),
          "MTP fixture ready");
    click(browser,"mediaImage");
    auto &search=part<QLineEdit>(browser,"gallerySearch");
    search.setFocus(); search.insert("旅途");
    auto &cards=part<QListView>(browser,"videoCards");
    check(until([&]{return cards.isVisible() && cards.model()->rowCount()==2 && !browser.catalog()->updating() && !browser.scanning();}),
          "two MTP images found by name");
    click(browser,"selectAllMedia");
    const auto diskCount=[&] {
        sqlite3 *s=nullptr;
        const auto path=jobs.workspace()+"/queue.sqlite";
        if (sqlite3_open_v2(path.toUtf8().constData(),&s,SQLITE_OPEN_READONLY,nullptr)!=SQLITE_OK) {
            sqlite3_close(s); return -1;
        }
        sqlite3_stmt *st=nullptr; int n=-1;
        if (sqlite3_prepare_v2(s,"SELECT count(*) FROM jobs",-1,&st,nullptr)==SQLITE_OK && sqlite3_step(st)==SQLITE_ROW)
            n=sqlite3_column_int(st,0);
        sqlite3_finalize(st); sqlite3_close(s); return n;
    };
    const auto folders=[&] { return QDir(out+"/exports").entryList(QDir::Dirs|QDir::NoDotAndDotDot); };
    auto submit=[&](const std::function<void()> &action,bool accept,int oldCount,const char *shot) {
        const auto previousFolders=folders();
        bool seen=false, right=false, saved=false;
        QTimer answer; answer.setInterval(20);
        QObject::connect(&answer,&QTimer::timeout,&browser,[&] {
            auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!dialog) return;
            if (dialog->objectName()!="imageExportChoices") { dialog->reject(); return; }
            answer.stop(); seen=true;
            const auto details=part<QPlainTextEdit>(*dialog,"imageExportIssues").toPlainText();
            right=diskCount()==oldCount && folders()==previousFolders && details.contains(".gif") && details.contains("只可浏览") &&
                part<QLabel>(*dialog,"imageExportChoiceSummary").text()=="可加入 1 张 · 不可加入 1 张";
            saved=dialog->grab().save(out+'/'+shot);
            part<QPushButton>(*dialog,accept?"addEligibleImages":"cancelImageExports").click();
        });
        answer.start();
        action();
        check(until([&]{return seen;}) && right && saved,"mixed dialog, GIF reason, and zero SQLite changes before confirmation");
        check(diskCount()==oldCount+int(accept) && (accept || folders()==previousFolders),
              "08/14 confirmation gates both directory creation and SQLite drafts");
    };
    const auto mtpSubmit=[&]{click(browser,"productImageComputer");};
    submit(mtpSubmit,false,0,"01-mtp-gif-cancel.png");
    submit(mtpSubmit,true,0,"02-mtp-gif-confirm.png");
    check(jobs.jobs().first().mtp && jobs.jobs().first().mtp->file.originalName=="旅途.jpg","only approved MTP JPEG");
    auto &win=static_cast<Window &>(part<QDialog>(browser,"queueWindow"));
    win.hide();
    fixture.streamHoldMs=850;
    const auto mtpReads=fixture.exports.load();
    check(jobs.startBatch().ok() && until([&]{return jobs.busy() && fixture.exports==mtpReads+1;}),"running MTP transfer");
    auto &mode=part<QComboBox>(browser,"connectionMode");
    const auto choose=[&](Qt::Key key) {mode.setFocus(); QTest::keyClick(&mode,key);};
    bool inhibited=false;
    QTimer::singleShot(25,&browser,[&] {
        if (auto *box=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) { inhibited=true; box->accept(); }
    });
    choose(Qt::Key_Up);
    check(inhibited && browser.isMtp() && jobs.busy(),"active transfer prevents UI connection switch");
    check(until([&]{return !jobs.busy() && jobs.jobs().first().state==State::Completed;},12000) &&
          !jobs.paused() && !jobs.hasBatchWork(),"batch completed and saved without manual pause");
    choose(Qt::Key_Up);
    check(!browser.isMtp() && jobs.connectionMode()==ConnectionMode::Adb && !browser.readService().active(),
          "natural drain allows real UI switch to ADB");
    auto g=a; g.path="/storage/emulated/0/DCIM/本地.gif"; g.inode=2; g.bytes=50;
    BrowseSelection scope{adb.device,{a,g},MediaKind::Image,1,{{a.path,"Trip/Day1"},{g.path,"Trip/Day1"}}};
    const auto adbSubmit=[&]{win.submitImages(toSourceItems(scope,MediaKind::Image),image::Preset::Balanced,OutputMode::Computer);};
    submit(adbSubmit,false,1,"03-adb-gif-cancel.png");
    submit(adbSubmit,true,1,"04-adb-gif-confirm.png");
    check(jobs.jobs().last().source==a && jobs.jobs().last().draft &&
          QFileInfo(out+"/exports/Trip/Day1").isDir(),"only approved ADB JPEG, directories created on commit");
    win.hide(); choose(Qt::Key_Down);
    check(browser.isMtp() && jobs.paused() && jobs.jobs().last().draft && adb.pulls==0 && fixture.writes==0,
          "real UI switch back; no draft dispatch or device writes");
    check(until([&]{return browser.mtpDevice()==fixture.device && io.current(fixture.device);}),"MTP reselection ready");
    auto onlyJpeg=MtpSelection{fixture.device,{jobs.jobs().first().mtp->file},MediaKind::Image,1};
    auto onlyGif=onlyJpeg;
    onlyGif.files[0].originalName="Only.gif";
    const auto none=jobs.enqueueImages(toSourceItems(onlyGif,MediaKind::Image),image::Preset::Balanced,out+"/exports",OutputMode::Computer);
    check(none.exportChoices && !none.exportChoices->eligible && diskCount()==2 &&
          none.exportChoices->issues.first().reason.contains("只可浏览"),"all-ineligible selection lists reason without a row");
    const auto eligible=jobs.enqueueImages(toSourceItems(onlyJpeg,MediaKind::Image),image::Preset::Balanced,out+"/exports",OutputMode::Computer);
    check(!eligible.focusId.isEmpty() && !eligible.exportChoices,"all-eligible selection goes directly to draft");
    fixture.streamHoldMs=1400;
    const auto beforePause=fixture.exports.load();
    check(jobs.startBatch().ok() && until([&]{return jobs.busy() && fixture.exports==beforePause+1;}),"prepare explicit pause");
    win.showQueue();
    check(until([&]{return part<QPushButton>(win,"queueStart").text()=="暂停队列";}),"pause action is available");
    click(win,"queueStart");
    check(until([&]{return !jobs.busy() && jobs.paused();}) && jobs.jobs().last().state==State::Paused,
          "explicit UI pause still works");
    win.hide(); choose(Qt::Key_Up);
    check(!browser.isMtp() && adb.pulls==0 && fixture.writes==0,"explicitly paused batch allows switching");
    report={{"status","pass"},{"naturalDrainSwitch",true},{"runningSwitchDenied",true},{"switchedBack",true},{"explicitPauseSwitch",true},
        {"acceptedAdbJpegs",1},{"acceptedMtpJpegs",1},{"cancelledRows",0},{"phoneWrites",fixture.writes.load()}};
}
void runS08(const QString &out,QJsonObject &report,bool previewPriority) {
    auto paths=RunPaths::locate();
    paths.work=out+"/scratch";
    paths.adb=out+"/never-launch/adb.exe";
    paths.adbHome=paths.work+"/home";
    for (const auto &p : {paths.adbHome,paths.work+"/tmp",paths.work+"/runtime"})
        check(QDir().mkpath(p),"isolated S08 runtime");
    const media::Tools tools{paths.base,paths.work+"/runtime",paths.ffmpeg,paths.ffprobe,paths.ffplay,paths.work};
    MtpData fixture;
    fixture.device={{"stage8","USB-fixture","Synthetic Android"},"session-1",Connection::Ready};
    if (previewPriority) {
        fixture.add("one",parent,"Stage8-preview.mp4",mp4,QByteArray(1024,'s'));
        fixture.entries.back().view.bytes=260ULL<<20; // Exceeds B06 256 MiB large-preview confirm threshold.
    }
    mtp::Library io(nullptr,[&]{return std::make_unique<Driver>(fixture);});
    Browser browser(paths);
    AdbSource source;
    source.device={"fake-adb","fake-serial",1,Connection::Ready,"Synthetic"};
    const auto codec=std::make_shared<LocalImageProcessor>();
    Queue jobs(tools.workspace+"/queue",tools,source,codec,&io);
    Product product(browser,jobs,source,tools,tools.workspace+"/settings.json",codec);
    const QByteArray root="/storage/emulated/0";
    QByteArray syntheticJpeg;
    {
        QImage img(48,36,QImage::Format_RGB32);
        img.fill(QColor(60,120,210));
        QBuffer buf(&syntheticJpeg);
        check(buf.open(QIODevice::WriteOnly) && img.save(&buf,"JPEG",90) && !syntheticJpeg.isEmpty(),
              "synthetic ADB JPEG fixture");
    }
    if (!previewPriority) source.privatePayloads.insert(root+"/DCIM/M05-样图.jpg",syntheticJpeg);
    auto index=std::make_unique<VideoLibrary>(adbIndex(browser,{root,root+"/DCIM/M05-图.gif",50,70,3,3,"fixture"},
                                                       quint64(syntheticJpeg.size())));
    auto *library=index.get();
    browser.enableConnections(io,[&](auto mode){return product.selectConnectionMode(mode);},
        previewPriority ? ConnectionMode::Mtp : ConnectionMode::Adb,previewPriority,std::move(index));
    browser.resize(1240,730); browser.show();
    auto &search=part<QLineEdit>(browser,"gallerySearch");
    auto &cards=part<QListView>(browser,"videoCards");
    if (previewPriority) {
        check(until([&]{return browser.mtpDevice()==fixture.device && !browser.scanning();}),"MTP fixture ready");
        search.setText("Stage8-preview");
        check(until([&]{return cards.isVisible() && cards.model()->rowCount()==1 && !browser.catalog()->updating();}),
              "large MTP video visible");
        clickCard(cards,0);
        const auto &read=part<QPushButton>(browser,"read");
        check(until([&]{return read.isEnabled() && browser.mtpPick(true).has_value();}),"large MTP video focused");
        bool prompt=false;
        QTimer::singleShot(0,&browser,[&] {
            if (auto *box=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                prompt=box->windowTitle()=="读取完整预览";
                browser.queueHasPriority(true);
                box->button(QMessageBox::Yes)->click();
            }
        });
        click(browser,"read");
        QTest::qWait(100);
        check(prompt && fixture.exports==0 && !read.isEnabled() &&
              QDir(tools.workspace).entryList({"mtp-view-*"},QDir::Dirs).isEmpty(),
              "confirm while queue takes USB does not start a read or create a staging directory");
        browser.queueHasPriority(false);
        QTimer::singleShot(0,&browser,[] {
            if (auto *box=qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
                box->button(QMessageBox::Yes)->click();
        });
        click(browser,"read");
        check(until([&]{return fixture.exports==1;}),"same confirmation can stream after queue releases USB");
        check(!source.pulls,"no ADB pulls in MTP priority test");
    } else {
        browser.readService().devices={source.device};
        emit browser.readService().changed();
        check(until([&]{return !browser.scanning() && browser.currentDevice()==source.device;}),"ADB fixture ready");
        click(browser,"mediaImage");
        search.setText("M05-");
        check(until([&]{return cards.isVisible() && cards.model()->rowCount()==2 && !browser.catalog()->updating();}),
              "mixed JPEG and GIF appear in ADB images");
        click(browser,"selectAllMedia");
        const auto scope1=browser.browseSelection();
        check(scope1 && scope1->files.size()==2,"mixed image scope captured");
        // 1. Exercise current photo confirmation UI (productPhotoBatch): library invalidation before confirm
        // must reject without creating any draft, export subdirectory, or output file.
        part<QCheckBox>(browser,"productPhotoIndividual").setChecked(true);
        bool sawBatch=false;
        QTimer batchTimer;
        QObject::connect(&batchTimer,&QTimer::timeout,&browser,[&] {
            auto *d=qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!d) return;
            if (d->objectName()=="productPhotoBatch" && !sawBatch) {
                sawBatch=part<QPushButton>(*d,"confirmPhotoBatch").isEnabled();
                library->refresh();
                part<QPushButton>(*d,"confirmPhotoBatch").click();
            } else d->reject();
        });
        batchTimer.start(15);
        click(browser,"productImageComputer");
        batchTimer.stop();
        check(sawBatch && scope1->generation!=browser.libraryGeneration() && jobs.jobs().isEmpty() &&
              QDir(jobs.workspace()+"/exports").entryList(QDir::Dirs|QDir::Files|QDir::NoDotAndDotDot).isEmpty(),
              "stale image rejected in current productPhotoBatch UI without creating output directory or draft");

        // 2. Exercise export-choices confirmation UI (imageExportChoices) with automatic photo route:
        // library invalidation before confirm must report stale library and create zero drafts/dirs/outputs.
        check(until([&]{return !browser.scanning() && cards.isVisible() && cards.model()->rowCount()==2 &&
                               !browser.catalog()->updating();}),"reloaded ADB images after refresh");
        part<QCheckBox>(browser,"productPhotoIndividual").setChecked(false);
        click(browser,"selectAllMedia");
        const auto scope2=browser.browseSelection();
        check(scope2 && scope2->files.size()==2,"re-captured mixed image scope");
        int step=0;
        bool stale=false;
        QTimer timer;
        QObject::connect(&timer,&QTimer::timeout,&browser,[&] {
            auto *d=qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!d) return;
            if (d->objectName()=="imageExportChoices" && step==0) {
                auto &addBtn=part<QPushButton>(*d,"addEligibleImages");
                if (!addBtn.isEnabled()) { d->reject(); return; }
                ++step;
                library->refresh();
                addBtn.click();
            } else if (auto *box=qobject_cast<QMessageBox *>(d); box && step==1) {
                ++step;
                stale=box->text().contains("图片库或设备已变化");
                box->accept();
            } else d->reject();
        });
        timer.start(15);
        click(browser,"productImageComputer");
        timer.stop();
        check(step==2 && stale && scope2->generation!=browser.libraryGeneration() && jobs.jobs().isEmpty() &&
              QDir(jobs.workspace()+"/exports").entryList(QDir::Dirs|QDir::Files|QDir::NoDotAndDotDot).isEmpty(),
              "stale image is rejected before creating an output directory or draft");
    }
    check(!browser.readService().active() && fixture.writes==0,"no physical device operations");
    report={{"status","pass"}};
}

}
int main(int argc,char **argv) {
    QApplication app(argc,argv);
    appearance::install(app);
    const auto args=app.arguments();
    const bool unified=args.size()==6 && (args[3]=="--r66-unified" || args[3]=="--r66-unpaired");
    const bool trackReview=args.size()==4 && args[3]=="--r613-video-review";
    const bool r68Photo=args.size()==4 && args[3]=="--r68-photo-gallery";
    const bool r612Photo=args.size()==4 && args[3]=="--r612-photo-ui";
    const bool r610Photo=args.size()==4 && (args[3]=="--r610-photo-ui" || r612Photo);
    const bool p2=args.size()==4 && args[3]=="--p2-media-admission";
    const bool s08=args.size()==3 && (args[2]=="--s08-mtp-priority" || args[2]=="--s08-adb-images");
    if ((!s08 && !p2 && !unified && !trackReview && !r68Photo && !r610Photo) ||
        QFileInfo::exists(args[1]) || !QDir().mkpath(args[1])) return 2;
    QJsonObject report;
    try {
        if (trackReview) runTrackReview(args[1],args[2],report);
        else if (r610Photo) runR610Photo(args[1],args[2],report,r612Photo);
        else if (r68Photo) runR68Photo(args[1],args[2],report);
        else if (unified) runUnified(args[1],args[2],args[4],args[5],args[3]=="--r66-unified",report);
        else if (s08) runS08(args[1],report,args[2]=="--s08-mtp-priority");
        else if (p2) runP2(args[1],args[2],report);
    } catch (const std::exception &e) {
        std::fprintf(stderr,"%s\n",e.what());
        report={{"status","fail"},{"error",QString::fromUtf8(e.what())}};
    }
    QFile result(args[1]+"/result.json");
    if (result.open(QIODevice::WriteOnly|QIODevice::NewOnly)) result.write(QJsonDocument(report).toJson());
    return report["status"].toString()=="pass" ? 0 : 1;
}
