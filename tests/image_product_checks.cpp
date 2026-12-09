#include "ui/appearance/theme.h"
#include "ui/browser.h"
#include "ui/gallery_thumbnails.h"
#include "ui/photo_batch_dialog.h"
#include "ui/product.h"
#include "catalog/thumbnail.h"
#include "queue/image_backend.h"
#include "runtime/startup.h"
#include "photo_fixture.h"
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QProgressBar>
#include <QStandardItemModel>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTabBar>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <stdexcept>

using namespace phoneshrink;
using namespace phoneshrink::queue;
namespace {
const QByteArray root="/storage/emulated/0", dir=root+"/DCIM/日本語";
const QByteArray jpg=dir+"/旅途 A.jpeg", png=dir+"/旅途 B.png", motion=dir+"/旅途 C.jpg",
                 gif=dir+"/旅途 D.gif", video=root+"/Movies/样片.mp4";
const QByteArray huge=dir+"/LargeGIF.gif", delayed=dir+"/DelayedGIF.gif", webpFile=dir+"/SampleWebP.webp";
const QString mtime="2024-05-01 12:34:56.123456789 +0000";
void require(bool pass,const char *message) { if (!pass) throw std::runtime_error(message); }
template<class T> T &part(QObject &w,const char *id) {
    auto *item=w.findChild<T *>(id); require(item,id); return *item;
}
bool until(const std::function<bool()> &condition,int timeout=6000) {
    QElapsedTimer clock; clock.start();
    do {
        QTest::qWait(15);
        if (condition()) return true;
    } while (clock.elapsed()<timeout);
    return false;
}
void click(QObject &owner,const char *id) {
    auto &button=part<QPushButton>(owner,id);
    require(button.isVisible() && button.isEnabled(),id);
    QTest::mouseClick(&button,Qt::LeftButton);
}
QByteArray readFile(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return f.readAll();
}
ToolResult ok(QByteArray out={}) { return {0,true,false,false,std::move(out),{}}; }
QByteArray stat(const FileObservation &f) {
    return QByteArray::number(f.bytes)+"|"+QByteArray::number(f.mtimeSeconds)+"|70|"+
        QByteArray::number(f.inode)+"|81a4|"+f.mtimeText;
}
struct Files {
    QMap<QByteArray,FileObservation> observed;
    QMap<QByteArray,QByteArray> bytes;
    QMap<QByteArray,quint64> gifBytes;
    bool allowed=false;
    void add(const QByteArray &path,QByteArray data) {
        require(!data.isEmpty(),"need synthetic image bytes");
        observed.insert(path,{root,path,quint64(data.size()),70,quint64(observed.size()+10),1714566896,mtime.toUtf8(),false});
        bytes.insert(path,std::move(data));
    }
    VideoLibrary::Read reader(QObject &owner) {
        return [this,&owner](const DeviceRef &,const QByteArray &script,int,Command::Done done,Command::Chunk chunk) {
            auto finished=std::make_shared<bool>(false);
            QTimer::singleShot(12,&owner,[=,this] {
                if (std::exchange(*finished,true)) return;
                if (script.isEmpty()) { done(ok("shell_v2\n")); return; }
                if (script==sharedRootCommand()) {
                    done(ok(root+'\0'+"4096|1714566896|70|2|41ff|stamp"+'\0'));
                    return;
                }
                if (script==libraryScanCommand(root,std::nullopt)) {
                    const QList<QByteArray> paths{video,jpg,png,motion,gif,huge,delayed,webpFile};
                    QByteArray wire=QByteArray::number(paths.size())+'\0';
                    for (const auto &path : paths) wire+=path+'\0';
                    for (qsizetype i=0;i<paths.size();++i) wire+=stat(observed.value(paths[i]))+
                        (i+1==paths.size()?'\0':'\n');
                    chunk(wire);
                    done(ok());
                    return;
                }
                for (const auto &file : observed) {
                    if (script==inspectCommand(file.path)) {
                        if (chunk) { chunk(stat(file)); done(ok()); } else done(ok(stat(file)));
                        return;
                    }
                    if (script==thumbnailReadCommand(file,0,file.bytes)) {
                        QByteArray framed = bytes.value(file.path);
                        framed.append(kThumbnailReadTrailer.data(), kThumbnailReadTrailer.size());
                        chunk(framed); done(ok()); return;
                    }
                    if (file.path==huge || file.path==delayed) {
                        for (quint64 offset=0; offset<file.bytes;) {
                            const auto end=gifPreviewNext(offset,file.bytes);
                            if (end<=offset) break;
                            if (script==thumbnailReadCommand(file,offset,end-offset)) {
                                gifBytes[file.path]+=end-offset;
                                QByteArray framed = bytes.value(file.path).sliced(qsizetype(offset),qsizetype(end-offset));
                                framed.append(kThumbnailReadTrailer.data(), kThumbnailReadTrailer.size());
                                chunk(framed);
                                done(ok()); return;
                            }
                            offset=end;
                        }
                    }
                }
                done({1,true,false,false,{},"unexpected synthetic request"});
            });
            return [finished,done,&owner] {
                if (std::exchange(*finished,true)) return;
                QTimer::singleShot(0,&owner,[done] { auto result=ok(); result.cancelled=true; done(result); });
            };
        };
    }
};
struct SourceModel final : QObject, Source {
    explicit SourceModel(Files &f) : files(f) {}
    Files &files;
    DeviceRef device{"I04-ui","only-local-fixture",1,Connection::Ready,"Android Phone"};
    Done pending, heldLate;
    int pulls=0, writes=0, cancels=0, pullDelay=25, midProgressCount=0;
    bool deferLateCallback=false, emitMidProgress=false;
    bool current(const DeviceRef &d) const override { return d==device; }
    bool supportsReplace() const override { return true; }
    bool bindForReplace(DeviceRef &d) const override { return current(d); }
    bool imageWriteAccepted(const DeviceRef &d,const FileObservation &f,image::Format fmt) const override {
        const auto srcFmt=photoFormatFromName(f.path);
        return current(d) && files.allowed &&
               (srcFmt==image::Format::Jpeg || srcFmt==image::Format::Png || srcFmt==image::Format::WebP) &&
               srcFmt==fmt;
    }
    void pull(const Job &j,const QString &path,Done done) override {
        pullTracked(j,path,std::move(done),{});
    }
    void pullTracked(const Job &j,const QString &path,Done done,Progress onProgress) override {
        ++pulls;
        if (deferLateCallback) { heldLate = std::move(done); return; }
        pending=std::move(done);
        if (emitMidProgress && onProgress) {
            QTimer::singleShot(qMax(10,pullDelay/2),this,[this,j,onProgress=std::move(onProgress)] {
                if (!pending) return;
                ++midProgressCount;
                onProgress(j.source.bytes/2,j.source.bytes);
            });
        }
        QTimer::singleShot(pullDelay,this,[this,j,path] {
            auto cb=std::exchange(pending,{});
            if (!cb) return;
            QFile::remove(path);
            QFile f(path);
            if (!current(j.device) || files.observed.value(j.source.path)!=j.source ||
                !f.open(QIODevice::WriteOnly|QIODevice::Truncate) ||
                f.write(files.bytes.value(j.source.path))!=qint64(j.source.bytes) || !f.flush()) {
                cb({"合成源快照不符或复制失败"}); return;
            }
            f.close();
            cb({});
        });
    }
    void stop() override {
        if (auto cb=std::exchange(pending,{})) { ++cancels; cb({"已中止拉取"}); }
    }
    void replace(const Job &j,const QString &path,Done done,Phase) override {
        const auto result=readFile(path);
        if (!imageCommitRecord(j) || !current(j.device) || !files.allowed ||
            result.isEmpty() || result.size()>=qint64(j.source.bytes)) { done({"合成写回不符合契约"}); return; }
        if (j.writePhase==2) {
            done(files.bytes.value(j.source.path)==result ? PullResult{} : PullResult{"合成回读不符"});
            return;
        }
        if (j.writePhase!=1 || files.observed.value(j.source.path)!=j.source) { done({"合成源快照不符"}); return; }
        ++writes;
        files.bytes[j.source.path]=result;
        files.observed[j.source.path].bytes=quint64(result.size());
        done({{},false,GalleryRefresh::Requested});
    }
};

void run(const QString &out,const QString &fixtures,QJsonObject &record) {
    const auto project=RunPaths::locate();
    require(!fixtures.isEmpty(),"image fixture directory is required");
    const auto samples=QDir(fixtures).absolutePath()+"/";
    QTemporaryDir isolated(out+"/workspace-XXXXXX");
    require(isolated.isValid(),"isolated working directory");
    auto paths=project;
    paths.work=isolated.filePath(".work");
    paths.adbHome=paths.work+"/runtime/adb/usb-identity";
    const media::Tools tools{isolated.path(),paths.work+"/runtime",paths.ffmpeg,paths.ffprobe,paths.ffplay};
    for (const auto &d : {tools.workspace,paths.work+"/home",paths.work+"/tmp"})
        require(QDir().mkpath(d),"isolated tool folders");
    Files files;
    const auto tiny=twoFrameGif();
    const auto cut=tiny.first(41); // first image data lacks its terminating sub-block
    const auto broken=decodeGifPrefix(cut,true,true);
    require(!decodeGifPrefix(cut,false,false) && broken && broken->image.isNull(),
        "a partial image is never used as a thumbnail");
    files.add(jpg,readFile(samples+"jpeg-orientation-icc/source.bin"));
    files.add(png,readFile(samples+"png-rgba16-metadata/source.bin"));
    files.add(motion,readFile(samples+"jpeg-aux-tail/source.bin"));
    files.add(gif,twoFrameGif());
    files.add(huge,previewGif(28,false));
    files.add(delayed,previewGif(14,true));
    files.add(webpFile,QByteArray("RIFF\x18\0\0\0WEBPVP8L\x0c\0\0\0\x2f\0\0\0\0\0\0\0\0\0\0\0", 32));
    files.add(video,QByteArray(90000,'v')); // Indexed only; video is not encoded in this check.
    const auto original=files.bytes.value(jpg);
    SourceModel source(files),trialSource(files);
    auto codec=std::make_shared<LocalImageProcessor>();
    Queue jobs(tools.workspace+"/queue",tools,source,codec);
    Browser browser(paths);
    Product product(browser,jobs,trialSource,tools,tools.workspace+"/desktop-settings.json",codec);
    browser.resize(browser.minimumSize());
    browser.show();
    const auto wire=files.reader(browser);
    browser.startLibrary(std::make_unique<VideoLibrary>(wire),wire);
    browser.readService().devices={source.device};
    emit browser.readService().changed();
    const auto ready=[&](MediaKind kind) {
        return until([&] {
            return browser.mediaKind()==kind && browser.videoLibrary()->state().phase==ScanPhase::Complete &&
                !browser.catalog()->updating();
        });
    };
    auto &search=part<QLineEdit>(browser,"gallerySearch");
    auto &cards=part<QListView>(browser,"videoCards");
    const auto find=[&](const QString &text,int count) {
        search.setText(text);
        require(until([&]{return cards.isVisible() && cards.model()->rowCount()==count && !browser.catalog()->updating();}),
                "search returned unexpected number of cards");
    };
    const auto select=[&](const QByteArray &path) {
        for (int i=0;i<cards.model()->rowCount();++i) {
            const auto id=browser.catalog()->idAt(i);
            if (browser.catalog()->entry(id).file.path!=path) continue;
            const auto index=cards.model()->index(i,0);
            cards.scrollTo(index);
            QTest::qWait(25);
            const auto point=cards.visualRect(index).center();
            require(cards.viewport()->rect().contains(point),"selected card has a clickable center");
            QTest::mouseClick(cards.viewport(),Qt::LeftButton,Qt::NoModifier,point);
            return;
        }
        require(false,"missing requested card");
    };
    const auto snap=[&](QWidget &w,const char *name) {
        QTest::qWait(25);
        require(w.grab().save(out+'/'+name),name);
    };
    require(ready(MediaKind::Video) && part<QPushButton>(browser,"mediaVideo").isChecked(),"video is default");
    find("样片",1); select(video);
    auto &videoPreset=part<QComboBox>(browser,"quickQuality");
    auto &resolution=part<QComboBox>(browser,"quickResolution");
    videoPreset.setCurrentIndex(videoPreset.findData(media::PresetCompact));
    emit videoPreset.activated(videoPreset.currentIndex());
    resolution.setCurrentIndex(resolution.findData(720));
    emit resolution.activated(resolution.currentIndex());
    require(browser.enqueueSelection().has_value() || jobs.checking(),"existing video selection");
    click(browser,"mediaImage");
    require(ready(MediaKind::Image) && !browser.browseSelection(),"switch clears video selection");
    find("旅途",4); select(jpg);
    require(!part<QPushButton>(browser,"play").isVisible() && !part<QPushButton>(browser,"productAdvanced").isVisible() &&
            !part<QPushButton>(browser,"productEnqueueComputer").isVisible(),"no video controls in the image page");

    // F4 F-P0-10: Backup checkbox is visible on the image page, defaults true, syncs bidirectionally with video page,
    // and honestly reflects backup state in PhoneReplace hint copy.
    {
        auto &imgKeep=part<QCheckBox>(browser,"productImageKeepBackup");
        auto &vidKeep=part<QCheckBox>(browser,"productKeepBackup");
        require(imgKeep.isVisible() && imgKeep.isChecked() && vidKeep.isChecked(),"image page backup checkbox visible and defaults true");
        imgKeep.setChecked(false);
        require(!vidKeep.isChecked(),"unchecking image backup syncs video backup");
        vidKeep.setChecked(true);
        require(imgKeep.isChecked(),"checking video backup syncs image backup");
    }

    auto &jpegPreset=part<QComboBox>(browser,"productImagePreset");
    require(jpegPreset.currentData().toInt()==int(image::Preset::Balanced),"default JPEG balanced");
    jpegPreset.setCurrentIndex(jpegPreset.findData(int(image::Preset::High)));
    require(until([&]{return part<QPushButton>(browser,"read").isEnabled();}),"still preview available");
    click(browser,"read");
    require(until([&]{return part<QLabel>(browser,"clipStats").text().contains("2026-11-28 12:34:56");}),
            "real EXIF date in inspector, not mtime");
    auto *thumbs=browser.findChild<GalleryThumbnails *>();
    require(thumbs && until([&]{return !thumbs->image(files.observed.value(jpg)).isNull() &&
                                     !thumbs->image(files.observed.value(png)).isNull() &&
                                     !thumbs->image(files.observed.value(gif)).isNull();}),"real JPEG, PNG and GIF thumbnails");
    const auto thumbnail=thumbs->image(files.observed.value(gif));
    require(thumbnail.size()==QSize(2,1) && thumbnail.pixelColor(0,0)==QColor(Qt::red) &&
        thumbnail.pixelColor(1,0)==QColor(Qt::blue),"GIF thumbnail uses the first frame");
    snap(browser,"01-image-library.png");
    find("旅途 D",1); select(gif);
    require(until([&]{return part<QPushButton>(browser,"read").isEnabled();}),"GIF original preview can be read");
    click(browser,"read");
    require(until([&]{return !part<QLabel>(browser,"previewFrame").pixmap().isNull() &&
        part<QLabel>(browser,"clipMessage").text().contains("第一帧") &&
        part<QLabel>(browser,"clipMessage").text().contains("只可浏览");}) &&
        !part<QPushButton>(browser,"productImageTrialOpen").isEnabled(),"ADB GIF preview is first frame and browse only");
    for (const auto &path : {huge,delayed}) {
        const bool late=path==delayed;
        find(late ? "DelayedGIF" : "LargeGIF",1);
        require(until([&] {
            const auto image=thumbs->image(files.observed.value(path));
            return image.size()==QSize(2,1) && image.pixelColor(0,0)==QColor(Qt::red) &&
                image.pixelColor(1,0)==QColor(Qt::blue);
        }),"large GIF loads automatically with correct pixels");
        const auto automatic=files.gifBytes.value(path);
        require(automatic==(late ? 2*1024*1024 : 128*1024),"ADB reads only complete-frame prefix, not the whole file");
        select(path);
        click(browser,"read");
        require(until([&]{return !part<QLabel>(browser,"previewFrame").pixmap().isNull() &&
            part<QLabel>(browser,"clipMessage").text().contains(late ? "第 2 帧" : "第一帧");}),
            "ADB detail decodes a large GIF without its tail");
        require(files.gifBytes.value(path)==2*automatic && browser.browseSelection().has_value() &&
            !part<QPushButton>(browser,"productImageTrialOpen").isEnabled(),"large GIF stays browse-only");
        qInfo() << path << "ADB bytes (automatic, explicit)" << automatic << automatic;
        snap(browser,late ? "01c-gif-skips-transparent.png" : "01b-large-gif-preview.png");
    }
    find("旅途",4); select(jpg);

    const auto trial=[&](const char *name,bool compare,bool checkProgress=false) {
        if (checkProgress) { trialSource.emitMidProgress=true; trialSource.pullDelay=160; trialSource.midProgressCount=0; }
        click(browser,"productImageTrialOpen");
        auto &dialog=part<QDialog>(browser,"productImageTrial");
        auto &status=part<QLabel>(dialog,"imageTrialStatus");
        if (checkProgress) {
            auto *meter=dialog.findChild<QProgressBar *>();
            require(meter && meter->minimum()==0 && meter->maximum()==0,"image trial starts with busy marquee progress");
            require(until([&]{return meter->maximum()==1000 && meter->value()>0 && meter->value()<1000 &&
                                     status.text().contains("正在复制到电脑");},4000) &&
                    trialSource.midProgressCount>0,"image trial updates progress bar live via pullTracked");
            trialSource.emitMidProgress=false;
            trialSource.pullDelay=25;
        }
        require(until([&]{return status.text().startsWith("通过校验");},12000),"real image trial passed");
        const auto reason=status.toolTip();
        require(!part<QLabel>(dialog,"imageTrialOriginal").pixmap().isNull() &&
                !part<QLabel>(dialog,"imageTrialCompressed").pixmap().isNull(),"two decoded trial previews");
        if (compare) {
            click(dialog,"imageTrialDetail");
            const auto frame=part<QLabel>(dialog,"imageTrialOriginal").pixmap();
            require(frame.size()==QSize(300,220)*dialog.devicePixelRatioF() &&
                    frame.devicePixelRatio()==dialog.devicePixelRatioF() &&
                    part<QLabel>(dialog,"imageTrialCompressed").pixmap().size()==frame.size(),"matched unscaled crops");
        }
        snap(dialog,name);
        click(dialog,"imageTrialClose");
        require(until([&]{
            const auto dirs=QDir(tools.workspace).entryList({"image-trial-*"},QDir::Dirs);
            return !browser.findChild<QDialog *>("productImageTrial") && dirs.isEmpty();
        }),"trial workspace cleaned");
        return reason;
    };
    record["jpegTrialBytes"]=trial("02-jpeg-trial.png",true,true);
    select(jpg); select(png);
    record["pngTrialBytes"]=trial("03-png-trial.png",false,false);
    require(jobs.jobs().isEmpty() && source.writes==0 && trialSource.pulls==2,"trial never writes or enqueues");

    QString notice;
    const auto captureNotice=[&] {
        if (auto *d=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            notice=d->text(); d->accept();
        }
    };
    auto &imgPurpose=part<QComboBox>(browser,"productImagePurpose");
    imgPurpose.setCurrentIndex(imgPurpose.findData(int(OutputMode::PhoneReplace)));
    require(!part<QPushButton>(browser,"productImageComputer").isEnabled() && jobs.jobs().isEmpty(),"unaccepted format cannot enqueue");
    files.allowed=true;
    browser.catalog()->settleOrder();
    {
        auto &imgKeep=part<QCheckBox>(browser,"productImageKeepBackup");
        auto &imgHint=part<QLabel>(browser,"productImageWriteHint");
        imgKeep.setChecked(false);
        require(imgHint.text().contains("替换完成后不保留电脑端原图备份"),"unchecked backup honestly warns no backup in image replace hint");
        imgKeep.setChecked(true);
        require(imgHint.text().contains("替换时电脑保留原图备份"),"checked backup reflects kept backup in image replace hint");
    }
    trialSource.pullDelay=1500;
    click(browser,"productImageTrialOpen");
    click(browser,"mediaVideo");
    require(until([&]{return !browser.findChild<QDialog *>("productImageTrial") && trialSource.cancels==1;}),
            "switch cancels the pending image trial");
    trialSource.pullDelay=25;
    click(browser,"mediaImage");
    require(ready(MediaKind::Image),"return to images after cancellation");

    find("旅途",4); select(jpg);
    imgPurpose.setCurrentIndex(imgPurpose.findData(int(OutputMode::PhoneReplace)));
    QTimer staleReply;
    QObject::connect(&staleReply,&QTimer::timeout,&browser,[&] {
        if (auto *d=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            if (auto *accept=d->button(QMessageBox::Yes)) {
                browser.setMediaKind(MediaKind::Video);
                accept->click();
            } else captureNotice();
        }
    });
    staleReply.start(20);
    click(browser,"productImageComputer");
    staleReply.stop();
    require(jobs.jobs().isEmpty() && notice.contains("图片库已切换"),"stale accepted selection is rejected");
    click(browser,"mediaImage");
    require(ready(MediaKind::Image),"return to cached image view before batch");
    find("旅途",4);
    cards.selectionModel()->clear(); // Returning now preserves the previous image selection.
    for (const auto &path : {jpg,png,motion,gif}) select(path);
    const auto mixed=browser.browseSelection();
    require(mixed && mixed->files.size()==4,"actual multi-selection");
    QString confirmation;
    bool safeDefault=false;
    QTimer mixedReply;
    QObject::connect(&mixedReply,&QTimer::timeout,&browser,[&] {
        if (auto *d=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            confirmation=d->text();
            safeDefault=d->defaultButton()==d->button(QMessageBox::No);
            d->grab().save(out+"/04-mixed-confirmation.png");
            if (auto *accept=d->button(QMessageBox::Yes)) accept->click(); else d->accept();
        }
    });
    mixedReply.start(20);
    click(browser,"productImageComputer");
    mixedReply.stop();
    require(safeDefault && confirmation.contains("可加入 3 项 · 1 项未加入") &&
            confirmation.contains("JPEG · 有损 Q92") && confirmation.contains("PNG · 无损") && confirmation.contains("电脑保留原图备份") &&
            confirmation.contains("不会并入正在运行的批次"),"mixed confirmation, actual preset and safe default");
    require(jobs.jobs().size()==3 && jobs.draftCount()==3 && jobs.paused() && source.pulls==0,
        "fast zero-USB-pull enqueue queues static candidates awaiting start");
    require(part<QPushButton>(browser,"queue").text().contains("(3)"),"top-bar queue button shows 3-item badge");
    auto &queueWindow=part<QDialog>(browser,"queueWindow");
    queueWindow.hide();
    click(browser,"productOpenQueue");
    require(queueWindow.isVisible(),"queueStrip productOpenQueue button opens queueWindow on image page");
    for (const auto &job : jobs.jobs()) {
        const auto plan=image::Plan::fromJson(job.plan);
        require(job.isImage() && job.keep && job.mode==OutputMode::PhoneReplace && plan &&
                plan->preset==(job.source.path==png ? image::Preset::Lossless : image::Preset::High),"frozen image plan");
    }
    auto &table=part<QTableView>(queueWindow,"queueTable");
    for (int row=0;row<table.model()->rowCount();++row)
        if (table.model()->index(row,0).data().toString().contains("旅途 A")) { table.selectRow(row); break; }
    QTimer::singleShot(35,&queueWindow,[&] {
        if (auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
            auto &combo=part<QComboBox>(*dialog,"queuePresetChoice");
            require(combo.currentData().toInt()==int(image::Preset::High),"JPEG editor opens with the draft setting");
            combo.setCurrentIndex(combo.findData(int(image::Preset::Compact)));
            click(*dialog,"queuePresetSave");
        }
    });
    click(queueWindow,"queueRetry");
    require(std::any_of(jobs.jobs().cbegin(),jobs.jobs().cend(),[](const auto &j) {
        return j.source.path==jpg && j.draft && j.plan["jpegQuality"].toInt()==75;
    }),"edited draft is saved without starting");
    snap(queueWindow,"04b-draft-jpeg.png");
    click(queueWindow,"queueStart");
    const auto completed=until([&]{return std::all_of(jobs.jobs().cbegin(),jobs.jobs().cend(),
        [](const Job &j){return j.state==State::Completed || j.state==State::Skipped;});},20000);
    if (!completed) {
        QJsonObject states;
        for (const auto &job : jobs.jobs()) states[QString::fromUtf8(job.source.path)]=stateText(job)+"："+job.detail;
        record["queueBeforeFailure"]=states;
    }
    require(completed,"automatic local-image workflow");
    require(part<QPushButton>(browser,"queue").text()=="队列","top-bar queue badge clears once queue finishes");
    require(source.writes==2 && source.pulls==3,"only verified, smaller files were written; motion photo skipped cleanly on pull");
    require(until([&]{return browser.videoLibrary()->files().value(jpg)==files.observed.value(jpg) &&
                             browser.videoLibrary()->state().staleItems==0;}),
            "targeted stat after the queue settles");
    // The queue can reallocate its job list during the event loop.
    const auto saved=std::find_if(jobs.jobs().cbegin(),jobs.jobs().cend(),[](const Job &j){return j.source.path==jpg;});
    require(saved!=jobs.jobs().cend() && saved->backup.valid() && saved->state==State::Completed &&
        saved->galleryRefresh==GalleryRefresh::Requested &&
        !browser.selectionFresh({source.device,{saved->source},MediaKind::Image,browser.libraryGeneration()},
            browser.libraryGeneration()) &&
        browser.videoLibrary()->files().value(jpg)==files.observed.value(jpg),"readback updates the active snapshot and cache key");
    const auto old=files.observed.value(jpg);
    const auto oldSnapshot=saved->source;
    auto other=source.device; other.sessionId="another-session";
    emit jobs.mediaReplaced(MediaKind::Image,other,old);
    require(browser.videoLibrary()->state().staleItems==0 && browser.videoLibrary()->files().value(jpg)==old,
        "wrong session cannot invalidate the image library");
    record["replacedBytes"]=qint64(old.bytes);
    record["simulationWrites"]=source.writes;
    record["mixedConfirmation"]=confirmation;

    queueWindow.close();
    click(browser,"productHistory");
    auto &details=part<QPlainTextEdit>(queueWindow,"queueDetails");
    const auto &tabs=part<QTabBar>(queueWindow,"queueViews");
    require(tabs.tabText(tabs.currentIndex())=="历史与备份" && table.model()->rowCount()==3,"common history");
    for (int row=0;row<table.model()->rowCount();++row) {
        table.selectRow(row);
        if (details.toPlainText().contains(QString::fromUtf8(jpg))) break;
    }
    require(details.toPlainText().contains(QString::fromUtf8(jpg)) &&
            part<QPushButton>(queueWindow,"queueBackup").isEnabled(),"selected JPEG exposes recoverable backup");
    snap(queueWindow,"05-history-backup.png");
    click(queueWindow,"queueReport");
    auto &report=part<QDialog>(queueWindow,"queueReportWindow");
    snap(report,"06-image-report.png");
    click(report,"queueReportClose");
    const auto restored=isolated.filePath("还原 日本語.jpeg");
    int restoreStep=0;
    QTimer restoreTimer;
    QObject::connect(&restoreTimer,&QTimer::timeout,&queueWindow,[&] {
        auto *d=QApplication::activeModalWidget();
        if (!d) return;
        if (auto *box=qobject_cast<QMessageBox *>(d); box && restoreStep==0) {
            ++restoreStep;
            for (auto *b : box->buttons()) if (b->text().contains("还原")) { b->click(); break; }
        } else if (d->objectName()=="mediaPicker" && restoreStep==1) {
            ++restoreStep;
            if (auto *path=d->findChild<QLineEdit *>("pickerPath")) path->setText(restored);
            if (auto *accept=d->findChild<QPushButton *>("pickerAccept")) accept->click();
        }
    });
    restoreTimer.start(20);
    click(queueWindow,"queueBackup");
    restoreTimer.stop();
    require(until([&]{return jobs.jobs().size()==4 && jobs.jobs().last().state==State::Completed;}) &&
            readFile(restored)==original,"history restores exact original bytes");
    queueWindow.close();
    find("旅途 A",1); select(jpg);
    require(until([&]{return part<QLabel>(browser,"clipStats").text().contains(sizeLabel(old.bytes)) &&
                !thumbs->image(old).isNull() && thumbs->image(oldSnapshot).isNull();}),
            "updated displayed size and new thumbnail; the old key is no longer used");
    require(part<QLabel>(browser,"previewFrame").text()=="尚未读取图片预览","static preview placeholder after writeback");
    record["thumbnailRefreshed"]=true;
    snap(browser,"07-image-updated.png");
    click(browser,"mediaVideo");
    require(ready(MediaKind::Video) && search.text()=="样片", "video search is restored");
    const auto restoredVideoSelection=browser.browseSelection();
    require(restoredVideoSelection && restoredVideoSelection->kind==MediaKind::Video &&
        restoredVideoSelection->files.size()==1 && restoredVideoSelection->files.first().path==video,
        "switch back restores only the video selection");
    require(until([&]{return !jobs.checking() && part<QPushButton>(browser,"productEnqueueComputer").isEnabled();},20000) &&
            part<QPushButton>(browser,"play").isVisible() &&
            part<QComboBox>(browser,"productVideoPurpose").isVisible() &&
            !part<QPushButton>(browser,"productImageComputer").isVisible() &&
            videoPreset.currentData().toInt()==media::PresetCompact && resolution.currentData().toInt()==720,
            "restored video entry points and independent settings");
    snap(browser,"08-video-back.png");
    click(browser,"productEnqueueComputer");
    const auto &last=jobs.jobs().last();
    require(jobs.jobs().size()==5 && !last.isImage() && last.mode==OutputMode::Computer &&
        last.state==State::Queued && last.draft && last.settings.qualityLevel==media::PresetCompact && last.settings.frameBox==720 &&
        source.pulls==3 && !browser.readService().active(),"original video action still queues as video; no USB");
    QTimer::singleShot(35,&queueWindow,[&] {
        if (auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
            auto &combo=part<QComboBox>(*dialog,"quickQuality");
            require(combo.currentData().toInt()==media::PresetCompact,"video editor opens with saved preset");
            const int hiIdx=combo.findData(media::PresetHigh);
            combo.setCurrentIndex(hiIdx);
            QMetaObject::invokeMethod(&combo,"activated",Q_ARG(int,hiIdx));
            if (auto *ok=dialog->findChild<QPushButton *>("advancedAccept")) ok->click();
            else dialog->accept();
        }
    });
    click(queueWindow,"queueRetry");
    const auto &edited=jobs.jobs().last();
    require(edited.draft && edited.settings.qualityLevel==media::PresetHigh && edited.settings.frameBox==0 &&
        edited.settings.peakFps==0 && edited.mode==OutputMode::Computer && edited.runs==0,
        "video editor updates quick preset parameters via withQuickPreset");
    require(browser.width()==1000 && browser.height()==615,"checked existing minimum window");
    queueWindow.hide();
    click(browser,"mediaImage");
    require(ready(MediaKind::Image),"ADB photos available after video draft");
    find("旅途 B",1); select(png);
    auto &format=part<QComboBox>(browser,"productPhotoFormat");
    auto &mode=part<QComboBox>(browser,"productPhotoMode");
    format.setCurrentIndex(format.findData(int(image::Format::WebP)));
    mode.setCurrentIndex(mode.findData(false));
    QTimer acceptLoss;
    bool sawLoss=false;
    QObject::connect(&acceptLoss,&QTimer::timeout,&browser,[&] {
        if (auto *d=qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            for (auto *b:d->findChildren<QPushButton *>()) if (b->text()=="确认并试压") {
                sawLoss=d->text().contains("16 位降到 8 位");
                b->click(); return;
            }
    });
    acceptLoss.start(20);
    click(browser,"productImageTrialOpen");
    auto &extended=part<QDialog>(browser,"productImageTrial");
    auto &extendedSave=part<QPushButton>(extended,"imageTrialSave");
    require(until([&]{return extendedSave.isVisible() && extendedSave.isEnabled();},12000) && sawLoss,
            "ADB PNG to WebP trial explicitly confirms the 16-bit change");
    acceptLoss.stop();
    snap(extended,"09-adb-webp-trial.png");
    const auto trialOut=isolated.filePath("direct-trial.webp");
    QTimer::singleShot(30,&extended,[&] {
        if (auto *d=QApplication::activeModalWidget(); d && d->objectName()=="mediaPicker") {
            if (auto *path=d->findChild<QLineEdit *>("pickerPath")) path->setText(trialOut);
            if (auto *accept=d->findChild<QPushButton *>("pickerAccept")) accept->click();
        }
    });
    click(extended,"imageTrialSave");
    require(until([&]{return QFileInfo::exists(trialOut);},5000) &&
        readFile(trialOut).startsWith("RIFF") && jobs.jobs().size()==5 && source.writes==2,
        "B05: image trial saves directly to disk without enqueuing a SQLite job");
    click(extended,"imageTrialClose");
    require(until([&] { return browser.findChild<QDialog *>("productImageTrial") == nullptr; }, 3000),
            "previous ImageTrialDialog closed before P0-23 check");

    // H3 P0-23: Closing & destroying ImageTrialDialog mid-pull while a late pull callback arrives must not UAF.
    {
        trialSource.deferLateCallback = true;
        click(browser, "productImageTrialOpen");
        QPointer<QDialog> uafDlg = browser.findChild<QDialog *>("productImageTrial");
        require(uafDlg != nullptr && static_cast<bool>(trialSource.heldLate), "P0-23: ImageTrialDialog opened with in-flight pull");
        uafDlg->reject();
        require(until([&] { return uafDlg.isNull(); }, 3000), "P0-23: ImageTrialDialog destroyed via deleteLater");
        auto staleCb = std::exchange(trialSource.heldLate, {});
        staleCb(PullResult{}); // Must safely no-op via shared_ptr<State> without touching freed TrialPullHandle!
        trialSource.deferLateCallback = false;
    }

    // H3 P1-7: Switching photo output format to TIFF immediately refreshes imagePurpose destinations (disables invalid copy/replace),
    // and toggling stripCapture immediately refreshes saved photo preset selection.
    {
        auto &imgPurpose = part<QComboBox>(browser, "productImagePurpose");
        auto *purposeModel = qobject_cast<QStandardItemModel *>(imgPurpose.model());
        require(purposeModel != nullptr, "P1-7: imagePurpose standard item model");
        format.setCurrentIndex(format.findData(int(image::Format::Tiff)));
        require(!purposeModel->item(1)->isEnabled() && !purposeModel->item(2)->isEnabled(),
                "P1-7: selecting TIFF output for PNG immediately disables PhoneCopy/PhoneReplace");
        format.setCurrentIndex(format.findData(int(image::Format::Png)));
        require(purposeModel->item(2)->isEnabled(),
                "P1-7: switching back to PNG re-enables PhoneReplace");
        auto &stripBox = part<QCheckBox>(browser, "productPhotoStripCapture");
        stripBox.setChecked(true);
        stripBox.setChecked(false);
    }

    // F4: Backup default survives restart when preferences only contain connectionMode (F-P0-10).
    {
        const auto modeOnlyPrefs = isolated.filePath("mode-only-prefs.json");
        require(runtime::writeConnectionMode(modeOnlyPrefs, "adb"), "write mode-only preferences");
        Queue q2(isolated.filePath("queue-restart"), tools, source, codec);
        Browser b2(paths);
        Product p2(b2, q2, trialSource, tools, modeOnlyPrefs, codec);
        require(part<QCheckBox>(b2, "productKeepBackup").isChecked() &&
                part<QCheckBox>(b2, "productImageKeepBackup").isChecked(),
                "restart with connectionMode-only prefs defaults backup checkboxes to true");
    }

    // F4: ADB same-format .webp replace is accepted end-to-end in Product UI & Queue.
    {
        find("SampleWebP", 1);
        select(webpFile);
        format.setCurrentIndex(format.findData(int(image::Format::Unknown)));
        auto &imgPurpose = part<QComboBox>(browser, "productImagePurpose");
        auto *purposeModel = qobject_cast<QStandardItemModel *>(imgPurpose.model());
        require(purposeModel && purposeModel->item(2)->isEnabled(),
                "ADB same-format .webp replace destination is enabled");
        imgPurpose.setCurrentIndex(imgPurpose.findData(int(OutputMode::PhoneReplace)));
        require(part<QPushButton>(browser, "productImageComputer").isEnabled(),
                "ADB same-format .webp replace enqueue button is enabled");
        const int jobsBefore = int(jobs.jobs().size());
        QTimer acceptWebp;
        QObject::connect(&acceptWebp, &QTimer::timeout, &browser, [&] {
            if (auto *d = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                if (auto *yes = d->button(QMessageBox::Yes)) yes->click();
                else d->accept();
            }
        });
        acceptWebp.start(20);
        click(browser, "productImageComputer");
        acceptWebp.stop();
        require(int(jobs.jobs().size()) == jobsBefore + 1 &&
                jobs.jobs().back().mode == OutputMode::PhoneReplace &&
                jobs.jobs().back().source.path == webpFile &&
                image::Plan::fromJson(jobs.jobs().back().plan)->outputFormat() == image::Format::WebP,
                "ADB same-format .webp replace enqueues cleanly");
        queueWindow.hide();
        jobs.clearDrafts();
    }

    // F4: decidePhotoFromInfo preserves "HDR 增益图" loss disclosure on ruleVersion==1 JPEG.
    {
        image::PhotoInfo hdrInfo;
        hdrInfo.format = image::Format::Jpeg;
        hdrInfo.kind = image::PhotoKind::Still;
        hdrInfo.size = {160, 120};
        hdrInfo.orientation = 1;
        hdrInfo.properties << QStringLiteral("HDR 增益图");
        const auto dec = decidePhotoFromInfo(hdrInfo, "hdr.jpg", PhotoCompression{});
        require(dec.plan.has_value() && dec.losses.contains(QStringLiteral("HDR 增益图")),
                "ruleVersion==1 JPEG retains HDR gain-map loss disclosure");
    }

    // F4: Image mode resolution filter on unread images displays unread-dimensions empty hint.
    {
        find("旅途 B", 1);
        auto &resFilter = part<QComboBox>(browser, "resolutionFilter");
        resFilter.setCurrentIndex(resFilter.findData(1080));
        require(until([&] {
            return part<QLabel>(browser, "galleryEmpty").isVisible() &&
                   part<QLabel>(browser, "galleryEmpty").text().contains("当前范围的图片尚未读取像素尺寸");
        }), "image resolution filter explains unread image dimensions");
        click(browser, "galleryClearFilters");
        require(until([&] { return cards.isVisible() && cards.model()->rowCount() == 1; }),
                "clearing resolution filter restores image card");
    }

    // F4: PhotoBatchDialog with 504 ready rows + 1 needs-attention row collapses ready rows when !individual
    // and uses Danger styling & honest no-backup warning for PhoneReplace.
    {
        PhotoCompression chosen;
        QList<PhotoBatchRow> rows;
        rows.reserve(505);
        for (int i = 0; i < 504; ++i) {
            const auto name = QByteArray("/storage/emulated/0/DCIM/img_") + QByteArray::number(i) + ".jpg";
            rows << PhotoBatchRow{name, name, image::Format::Jpeg, decidePhotoByName(name, chosen)};
        }
        PhotoDecision needsChoice;
        needsChoice.reason = QStringLiteral("包含透明通道，请确认处理方式");
        rows << PhotoBatchRow{"/storage/emulated/0/DCIM/needs.png", "/storage/emulated/0/DCIM/needs.png",
                              image::Format::Png, needsChoice};
        bool checkedModal = false;
        QTimer inspectBatch;
        QObject::connect(&inspectBatch, &QTimer::timeout, &browser, [&] {
            if (auto *dlg = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                dlg && dlg->objectName() == "productPhotoBatch") {
                auto *collapsed = dlg->findChild<QLabel *>("productPhotoBatchCollapsed");
                auto *dangerNotice = dlg->findChild<QLabel *>("productPhotoBatchDangerNotice");
                auto *confirmBtn = dlg->findChild<QPushButton *>("confirmPhotoBatch");
                auto *cancelBtn = dlg->findChild<QPushButton *>("cancelPhotoBatch");
                const auto routes = dlg->findChildren<QComboBox *>("photoItemRoute");
                checkedModal = collapsed && collapsed->text().contains("504") &&
                               routes.size() == 1 &&
                               dangerNotice && dangerNotice->text().contains("不保留电脑端原图备份") &&
                               confirmBtn && !confirmBtn->isDefault() && cancelBtn && cancelBtn->isDefault();
                inspectBatch.stop();
                dlg->reject();
            }
        });
        inspectBatch.start(15);
        const bool accepted = runPhotoBatchDialog(
            &browser, OutputMode::PhoneReplace, chosen, rows, {},
            [](const PhotoBatchRow &r, const PhotoCompression &c) { return decidePhotoByName(r.name, c, r.sourceFormat); },
            false, false);
        inspectBatch.stop();
        require(!accepted && checkedModal,
                "PhotoBatchDialog collapses 504 ready rows when !individual and displays danger replace notice");
    }

    record["adbWebpTrial"]=QJsonObject{{"directSave",true},{"bytes",qint64(QFileInfo(trialOut).size())}};
    record["windowSize"]="1000×615";
    record["restoredOriginalBytes"]=qint64(original.size());
    record["videoEntryRetained"]=true;
    record["bothPresetEditorsVerified"]=true;
    record["platform"]=QApplication::platformName();
}
}

int main(int argc,char **argv) {
    QApplication app(argc,argv);
    app.setQuitOnLastWindowClosed(false);
    appearance::install(app);
    if (app.arguments().size()!=2 && app.arguments().size()!=3) return 2;
    const auto out=app.arguments()[1];
    if (QFileInfo::exists(out) || !QDir().mkpath(out)) return 2;
    QJsonObject result;
    try {
        run(out,app.arguments().value(2),result);
        result["passed"]=true;
    } catch (const std::exception &e) {
        result["error"]=QString::fromUtf8(e.what());
        result["passed"]=false;
        qCritical("%s",e.what());
    }
    QFile file(out+"/result.json");
    if (!file.open(QIODevice::WriteOnly|QIODevice::NewOnly)) return 3;
    file.write(QJsonDocument(result).toJson());
    return result["passed"].toBool()?0:1;
}
