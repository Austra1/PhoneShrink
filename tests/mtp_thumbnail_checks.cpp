#include "ui/catalog_model.h"
#include "ui/gallery.h"
#include "ui/mtp_browse.h"
#include <QApplication>
#include <QBuffer>
#include <QElapsedTimer>
#include <QListView>
#include <QMutex>
#include <QScrollBar>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

using namespace phoneshrink;
namespace {
const MtpDeviceRef device{{"synthetic","synthetic-usb","Thumbnail test"},"fixture",Connection::Ready};
constexpr QRgb oldInk=qRgb(253,17,181), newInk=qRgb(13,221,167);
constexpr int roundMs=20000, quietMs=1200;
using Keys=QSet<QByteArray>;
using Counts=QHash<QByteArray,int>;

void require(bool ok,const char *message) {
    if (!ok) throw std::runtime_error(message);
}

template<class F> bool until(F ready,int ms) {
    QElapsedTimer timer;
    timer.start();
    do {
        QCoreApplication::processEvents();
        if (ready()) return true;
        QThread::msleep(5);
    } while (timer.elapsed()<ms);
    return false;
}

QByteArray png(QRgb ink) {
    QImage image(40,24,QImage::Format_RGB32);
    image.fill(ink);
    QByteArray data;
    QBuffer out(&data);
    require(out.open(QIODevice::WriteOnly) && image.save(&out,"PNG"),"make PNG fixture");
    return data;
}

class Requests {
public:
    void record(const QByteArray &key) { const QMutexLocker lock(&mutex); ++counts[key]; }
    Counts snapshot() { const QMutexLocker lock(&mutex); return counts; }
private:
    QMutex mutex;
    Counts counts;
};

class Driver final : public mtp::Driver {
public:
    Driver(Requests &requests,int count,bool images,bool mixed)
        : requests(requests),count(count),images(images),mixed(mixed),
          firstImage(images ? png(oldInk) : QByteArray{}), newImage(images ? png(newInk) : QByteArray{}) {}
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override { return {device}; }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &,const mtp::Ticket &,const std::function<void(mtp::Batch)> &send) override {
        send({{{"volume","v-puid","Fixture",mtp::Storage::Internal,{},{}}},
            {{"dcim","volume","volume",mtp::EntryType::Directory,{{"v-puid","v-puid","d-puid",{}},"DCIM",{},{},0},{}}}});
        send({{},rows()});
        return {};
    }
    mtp::Status scanFolder(const MtpDeviceRef &,const mtp::Folder &,const mtp::Ticket &,QVector<mtp::Entry> &out) override {
        refreshed=true;
        out=rows(); // No new metadata: the explicit refresh still has to fetch new pixels.
        return {};
    }
    mtp::Entry locateEdited(const MtpOrigin &origin,const mtp::Ticket &) override {
        modified.insert(origin.file.originalName.chopped(4),origin.file);
        return makeRow(origin.file.originalName.chopped(4));
    }
    QByteArray thumbnail(const MtpDeviceRef &,const mtp::Entry &entry,const mtp::Ticket &) override {
        requests.record(entry.parentId.toUtf8()+'\0'+entry.id.toUtf8());
        if (!images) return {};
        if (refreshed || modified.contains(entry.id)) return newImage;
        return mixed && entry.id.mid(4).toInt()%4==0 ? QByteArray{} : firstImage;
    }
    MtpSnapshot identify(const MtpDeviceRef &,const mtp::Entry &,const mtp::Ticket &) override { return {}; }
    MtpSnapshot rebind(const MtpOrigin &,const mtp::Ticket &) override { return {}; }
    void stream(const MtpDeviceRef &,const mtp::Entry *,const MtpSnapshot *,const mtp::Ticket &,const mtp::Chunk &) override {}
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &,const mtp::Ticket &) override { return {}; }
private:
    mtp::Entry makeRow(const QString &id) const {
        const MtpSnapshot initial{{"v-puid","d-puid",id+"-puid",{}},id+".mp4",
                                "filetime:126227808000000000","mp4",100};
        return {id,"dcim","volume",mtp::EntryType::Video,modified.value(id,initial),{}};
    }
    QVector<mtp::Entry> rows() const {
        QVector<mtp::Entry> result;
        for (int i=0;i<count;++i) result << makeRow(QString("clip%1").arg(i,3,10,QChar('0')));
        return result;
    }
    Requests &requests;
    const int count;
    const bool images, mixed;
    const QByteArray firstImage, newImage;
    QHash<QString,MtpSnapshot> modified;
    bool refreshed=false;
};

Keys visible(const Gallery &gallery) {
    const auto list=gallery.visibleMediaKeys();
    return Keys(list.cbegin(),list.cend());
}

int total(const Counts &counts) {
    int sum=0;
    for (const auto n:counts) sum+=n;
    return sum;
}

Counts plusOne(Counts expected,const Keys &keys) {
    for (const auto &key:keys) ++expected[key];
    return expected;
}

void hold(Requests &requests,const Counts &expected,const char *stage) {
    const auto before=requests.snapshot();
    const bool grew=until([&]{return requests.snapshot()!=before;},quietMs);
    const auto after=requests.snapshot();
    std::fprintf(stderr,"%s: driver calls %d -> %d (quiet window: %d ms)\n",stage,total(before),total(after),quietMs);
    require(!grew && after==expected,"wrong per-key counts or another request in stationary viewport");
}

void round(Requests &requests,const Counts &expected,const char *stage) {
    const int goal=total(expected);
    require(until([&]{return total(requests.snapshot())>=goal;},roundMs),"thumbnail round timed out");
    hold(requests,expected,stage);
}

// Read the actual delegate output, not the driver's bytes or private cache.
QHash<QByteArray,QRgb> painted(Gallery &gallery,const CatalogModel &model,const Keys &keys) {
    const auto *grid=gallery.videoView();
    const auto image=grid->viewport()->grab().toImage();
    const qreal scale=image.devicePixelRatio();
    QHash<QByteArray,QRgb> result;
    for (int row=0;row<model.rowCount();++row) {
        const auto key=model.entry(model.idAt(row)).key();
        if (!keys.contains(key)) continue;
        const auto cell=grid->visualRect(model.index(row,0));
        const auto pixels=QRectF(QPointF(cell.topLeft())*scale,QSizeF(cell.size())*scale).toAlignedRect().intersected(image.rect());
        for (int y=pixels.top();y<=pixels.bottom() && !result.contains(key);++y)
            for (int x=pixels.left();x<=pixels.right();++x) {
                const auto rgb=image.pixel(x,y);
                if (rgb==oldInk || rgb==newInk) { result.insert(key,rgb); break; }
            }
    }
    return result;
}

void run(int count,bool images,bool mixed) {
    Requests requests;
    mtp::Library library(nullptr,[&]{return std::make_unique<Driver>(requests,count,images,mixed);});
    CatalogModel model;
    Gallery gallery(model);
    MtpBrowse browse(library,gallery,model,[]{});
    library.refreshDevices();
    require(until([&]{return library.current(device);},3000),"mock device not found");
    browse.scan(device);
    require(until([&]{return !browse.busy() && !model.updating() && model.rowCount()==count;},3000),"fixture scan incomplete");
    gallery.resize(mixed ? QSize(2940,1450) : QSize(3660,2100));
    gallery.show();
    Gallery::View view;
    view.page=Gallery::Page::Folder;
    view.directory="dcim";
    gallery.restoreView(view);
    gallery.updateState(browse.state(),{},false,false);
    auto *grid=gallery.videoView();
    grid->doItemsLayout();
    const auto top=visible(gallery);
    std::fprintf(stderr,"initial viewport: %lld visible / %d total\n",static_cast<long long>(top.size()),count);
    require(mixed ? top.size()>97 && top.size()<count : top.size()==count,"wrong fixture viewport");
    const auto first=plusOne({},top);
    round(requests,first,"initial");
    if (!mixed) {
        const auto rendered=painted(gallery,model,top).size();
        std::fprintf(stderr,"rendered thumbnails: %lld; remaining cards use placeholders\n",static_cast<long long>(rendered));
        require(rendered==(images ? top.size() : 0),"every available bitmap remains visible, including card 97");
        grid->selectionModel()->select(model.index(0,0),QItemSelectionModel::Select);
        model.settleOrder();
        hold(requests,first,"unchanged viewport after selection and reordering");
        require(visible(gallery)==top,"selection and reordering changed visible keys");
        return;
    }

    auto *scroll=grid->verticalScrollBar();
    require(scroll->maximum()>0,"fixture cannot scroll");
    scroll->setValue(scroll->maximum());
    const auto bottom=visible(gallery);
    const auto newKeys=bottom-top;
    require(!newKeys.isEmpty() && !(top-bottom).isEmpty() && !(bottom&top).isEmpty(),"fixture must scroll to an overlapping viewport");
    std::fprintf(stderr,"scroll: %lld visible, %lld new\n",static_cast<long long>(bottom.size()),static_cast<long long>(newKeys.size()));
    const auto second=plusOne(first,newKeys);
    round(requests,second,"scroll to new keys");

    scroll->setValue(0);
    require(visible(gallery)==top,"did not return to original viewport");
    auto returned=second;
    QElapsedTimer idle;
    require(until([&]{
        auto now=requests.snapshot();
        if (now!=returned) {
            returned=std::move(now);
            idle.start();
        }
        return idle.isValid() && idle.hasExpired(quietMs);
    },roundMs+quietMs),"scroll return did not settle");
    std::fprintf(stderr,"scroll return: driver calls %d -> %d, stationary for %d ms\n",total(second),total(returned),quietMs);
    const auto revisited=top-bottom;
    for (auto i=returned.cbegin();i!=returned.cend();++i) {
        const auto delta=i.value()-second.value(i.key());
        require(delta==0 || (delta==1 && revisited.contains(i.key())),"duplicate or out-of-viewport read on scroll return");
    }

    const auto previousPaint=painted(gallery,model,top);
    require(!previousPaint.isEmpty(),"mixed viewport did not render valid thumbnails");
    const auto keys=previousPaint.keys();
    const auto key=*std::min_element(keys.cbegin(),keys.cend());
    const auto before=browse.entry(key);
    require(before.has_value(),"edited card has no MTP entry");
    auto after=before->view;
    ++after.bytes;
    browse.edited(MediaKind::Video,device,before->view,after);
    const auto edited=plusOne(returned,{key});
    round(requests,edited,"changed file only");
    require(painted(gallery,model,{key}).value(key)==newInk,"changed file did not display new pixels");
    require(visible(gallery)==top,"edit changed visible membership");

    bool refreshed=false;
    mtp::Status refreshResult;
    require(browse.refreshFolder("dcim",[&](mtp::Status status){refreshResult=status; refreshed=true;}),"refresh rejected");
    require(until([&]{return refreshed;},3000) && refreshResult.ok(),"refresh did not complete");
    round(requests,plusOne(edited,top),"explicit folder refresh");
    const auto refreshedPaint=painted(gallery,model,top);
    require(refreshedPaint.size()==top.size() && std::all_of(refreshedPaint.cbegin(),refreshedPaint.cend(),
                [](QRgb rgb){return rgb==newInk;}),"refresh did not replace existing thumbnails");
    std::fprintf(stderr,"rendered after refresh: %lld\n",static_cast<long long>(refreshedPaint.size()));
}
}

int main(int argc,char **argv) {
    QApplication app(argc,argv);
    try {
        const auto args=app.arguments();
        require(args.size()==2,"expected 96_empty, 96_image, 97_empty, 97_image, or scroll_refresh");
        if (args[1]=="96_empty") run(96,false,false);
        else if (args[1]=="96_image") run(96,true,false);
        else if (args[1]=="97_empty") run(97,false,false);
        else if (args[1]=="97_image") run(97,true,false);
        else if (args[1]=="scroll_refresh") run(210,true,true);
        else require(false,"unknown fixture");
    } catch (const std::exception &e) {
        std::fprintf(stderr,"%s\n",e.what());
        return 1;
    }
}
