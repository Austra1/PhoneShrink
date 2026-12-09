#include "mtp/library.h"
#include "queue/window.h"
#include "ui/appearance/theme.h"
#include "ui/browser.h"
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QLabel>
#include <QPushButton>
#include <QTimer>
#include <stdexcept>

using namespace phoneshrink;
using namespace phoneshrink::queue;
namespace {
void require(bool ok,const QString &detail) {
    if (!ok) throw std::runtime_error(detail.toStdString());
}
bool waitFor(const std::function<bool()> &condition) {
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed()<8000) { QCoreApplication::processEvents(); QThread::msleep(5); }
    return condition();
}
template<class T> T &part(QWidget &w,const char *name) {
    auto *p=w.findChild<T *>(name);
    require(p!=nullptr,QString("missing widget: ")+name);
    return *p;
}
class LocalSource final : public Source, public MtpSource {
public:
    QString path;
    DeviceRef adb{"adb-fixture","session",1,Connection::Ready,"ADB fixture"};
    MtpDeviceRef mtp{{"internal-serial","internal-PNP","Android fixture"},"session",Connection::Ready};
    bool current(const DeviceRef &d) const override { return d==adb; }
    bool current(const MtpDeviceRef &d) const override { return d==mtp; }
    std::optional<MtpDeviceRef> reconnect(const MtpDeviceKey &key) const override {
        return key==mtp.key ? std::optional{mtp} : std::nullopt;
    }
    void copy(const QString &out,Source::Done done) { done(QFile::copy(path,out) ? PullResult{} : PullResult{"fixture copy failed"}); }
    void pull(const Job &,const QString &out,Source::Done done) override { copy(out,std::move(done)); }
    void pull(MtpOrigin,const QString &out,MtpSource::Done done) override { copy(out,std::move(done)); }
    void stop() override {}
};
void imagePlanning(const QString &base) {
    LocalSource source;
    source.path=base+"/source.jpg";
    QImage image(640,480,QImage::Format_RGB32);
    for (int y=0;y<image.height();++y)
        for (int x=0;x<image.width();++x)
            image.setPixel(x,y,qRgb((x+3*y)%256,(x+y)%256,(2*x+4*y)%256));
    require(image.save(source.path,"JPEG",100),"generate JPEG");
    const auto bytes=quint64(QFileInfo(source.path).size());
    const QByteArray root="/storage/emulated/0";
    const FileObservation good{root,root+"/a.jpg",bytes,1,2,1,"test"}, tooDeep{root,root+"/b.jpg",bytes,1,3,1,"test"};
    const QString longFolder=QString(105,'x')+"/"+QString(105,'y');
    const BrowseSelection adb{source.adb,{good,tooDeep},MediaKind::Image,1,{{good.path,"Trip/Day1"},{tooDeep.path,longFolder}}};
    const MtpSnapshot a{{"vol","folder","good",QByteArray(16,'g')},"a.jpg","test","jpeg",bytes};
    const MtpSnapshot b{{"vol","other","bad",QByteArray(16,'b')},"b.jpg","test","jpeg",bytes};
    const MtpSelection mtp{source.mtp,{a,b},MediaKind::Image,1,{{a.object.wpdPuid,"Trip/Day1"},{b.object.wpdPuid,longFolder}}};
    const auto codec=std::make_shared<LocalImageProcessor>();
    {
        Queue q(base+"/adb",{},source,codec,&source);
        Window window(q);
        const auto dest=base+"/ADB-output";
        require(QDir().mkpath(dest) && writableLocalDirectory(dest),"ADB export directory writable");
        const auto res=q.enqueueImages(toSourceItems(adb,MediaKind::Image),image::Preset::Balanced,dest,OutputMode::Computer);
        require(res.ok() && !res.focusId.isEmpty() && q.jobs().size()==2,"enqueue ADB images");
        require(q.startBatch().code==ActionCode::Started,"start ADB batch");
        require(waitFor([&]{return !q.busy() && q.jobs().first().state==State::Completed;}),"ADB export completed");
        require(QFileInfo(q.jobs().first().target).size()>0 && quint64(QFileInfo(q.jobs().first().target).size())<bytes,
                "confirmed ADB fixture exported and smaller");
    }
    {
        Queue q(base+"/mtp",{},source,codec,&source);
        require(q.selectConnectionMode(ConnectionMode::Mtp),"select simulated MTP queue");
        const auto dest=base+"/MTP-output";
        require(QDir().mkpath(dest),"create chosen export root");
        const auto res=q.enqueueImages(toSourceItems(mtp,MediaKind::Image),image::Preset::Balanced,dest,OutputMode::Computer);
        require(res.ok() && !res.focusId.isEmpty() && q.jobs().size()==2,"confirmed MTP image drafts");
        require(q.startBatch().code==ActionCode::Started,"start MTP batch");
        require(waitFor([&]{return !q.busy() && q.jobs().first().state==State::Completed;}) &&
                QFileInfo(q.jobs().first().target).size()>0,"confirmed MTP fixture export");
    }
}
class InventoryDriver final : public mtp::Driver {
public:
    InventoryDriver(mtp::Inventory result,bool cancelled):result(std::move(result)),cancelled(cancelled) {}
    const mtp::Inventory result;
    const bool cancelled;
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override { return result.devices; }
    mtp::Inventory probeInventory(const mtp::Ticket &) override {
        if (cancelled) throw mtp::Failure{{mtp::Code::Cancelled,{}}};
        return result;
    }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &,const mtp::Ticket &,const std::function<void(mtp::Batch)> &send) override {
        send({{{"volume","puid","Local fixture",mtp::Storage::Internal,{},{}}},{}});
        return {};
    }
    MtpSnapshot identify(const MtpDeviceRef &,const mtp::Entry &,const mtp::Ticket &) override { return {}; }
    MtpSnapshot rebind(const MtpOrigin &,const mtp::Ticket &) override { return {}; }
    void stream(const MtpDeviceRef &,const mtp::Entry *,const MtpSnapshot *,const mtp::Ticket &,const mtp::Chunk &) override {}
    QByteArray thumbnail(const MtpDeviceRef &,const mtp::Entry &,const mtp::Ticket &) override { return {}; }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &,const mtp::Ticket &) override { return {}; }
};
void mtpInventory(const QString &base) {
    const MtpDeviceRef good{{"private-serial","private-pnp","Android fixture"},"live",Connection::Ready};
    const auto test=[&](const mtp::Inventory &state,const QString &text,bool cancelProbe=false) {
        mtp::Library io(nullptr,[state,cancelProbe] { return std::make_unique<InventoryDriver>(state,cancelProbe); });
        auto paths=RunPaths::locate();
        paths.work=base+"/work";
        paths.adbHome=paths.work+"/unused";
        for (const auto &p:{paths.work+"/runtime",paths.work+"/home",paths.work+"/tmp"}) require(QDir().mkpath(p),p);
        Browser browser(paths);
        browser.show();
        browser.enableConnections(io,[](ConnectionMode mode){return mode==ConnectionMode::Mtp;},ConnectionMode::Mtp,true);
        const auto &badge=part<QLabel>(browser,"badge");
        const auto &help=part<QLabel>(browser,"connectHelp");
        const auto &combo=part<QComboBox>(browser,"devices");
        require(waitFor([&]{return badge.toolTip().contains(text);}),"missing MTP diagnostic: "+text+" / "+badge.toolTip());
        require(!badge.toolTip().contains(good.key.usbSerial) && !badge.toolTip().contains(good.key.pnpInstance) &&
                combo.count()==state.devices.size() && (state.devices.isEmpty() ? help.text().contains(text) :
                combo.itemText(0)==good.key.model && waitFor([&]{return browser.mtpDevice()==good;}) &&
                !badge.toolTip().contains("还没检测到手机")), "diagnostics expose only eligible devices and never expose USB identity");
        if (cancelProbe) {
            require(!help.text().contains("还没检测到手机"),"a cancelled probe is not an empty result");
            return;
        }
        if (!state.devices.isEmpty()) {
            require(waitFor([&]{
                const auto &status=part<QLabel>(browser,"galleryStatus");
                return status.isVisible() && status.text().contains(text) && !status.text().contains("正在读取");
            }),
                    "mixed inventory diagnostic is also visible in the working gallery");
            require(browser.grab().save(base+"/mixed-inventory.png"),"capture the mixed inventory UI");
        }
        bool cancelled=false;
        const auto ticket=io.refreshDevices([&](mtp::Status s){cancelled=s.code==mtp::Code::Cancelled;});
        mtp::Library::cancel(ticket);
        require(waitFor([&]{return cancelled;}) && io.devices()==state.devices &&
                io.inventoryProblems().inaccessible==state.problems.inaccessible, "cancellation does not publish a false empty inventory");
    };
    test({{},{}}, "还没检测到手机");
    test({{},{1,0,0}}, "尚未授权读取存储");
    test({{},{0,1,0}}, "未处于文件传输模式");
    test({{good},{1,0,0}}, "尚未授权读取存储");
    test({{},{}}, "已停止查找文件传输设备",true);
}
}
int main(int argc,char **argv) {
    QApplication app(argc,argv);
    appearance::install(app);
    app.setQuitOnLastWindowClosed(false);
    const auto args=app.arguments();
    if (args.size()!=3) return 2;
    try {
        if (args[1]=="mtp-inventory") mtpInventory(args[2]);
        else if (args[1]=="image-planning") imagePlanning(args[2]);
        else return 2;
    } catch (const std::exception &error) { qCritical("%s",error.what()); return 1; }
    return 0;
}
