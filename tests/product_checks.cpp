#include "runtime/startup.h"
#include "ui/appearance/theme.h"
#include "ui/browser.h"
#include "ui/dialogs.h"
#include "ui/product.h"
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QTabBar>
#include <QTableView>
#include <QTemporaryDir>
#include "core_video_fixtures.h"
#include <QThread>
#include <cstdio>
#include <stdexcept>
#include <utility>

using namespace phoneshrink;
using namespace phoneshrink::queue;
namespace {
void require(bool ok,const char *what) {
    if (!ok) throw std::runtime_error(what);
}
template<class T> T *part(QObject &w,const char *id) {
    auto *item=w.findChild<T *>(id);
    require(item,id);
    return item;
}
bool until(const std::function<bool()> &ready,int ms=8000) {
    QElapsedTimer t; t.start();
    do {
        QApplication::processEvents(QEventLoop::AllEvents,10);
        QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
        if (ready()) return true;
        QThread::msleep(4);
    } while (t.elapsed()<ms);
    return false;
}
void click(QObject &w,const char *id) {
    auto *b=part<QPushButton>(w,id);
    require(b->isEnabled() && b->isVisible(),id);
    b->click();
}
void answer(QWidget &owner,QMessageBox::StandardButton choice) {
    QTimer::singleShot(20,&owner,[choice] {
        if (auto *d=qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            if (auto *b=d->button(choice)) b->click();
    });
}
bool identical(const QString &a,const QString &b) {
    QFile left(a),right(b);
    if (!left.open(QIODevice::ReadOnly) || !right.open(QIODevice::ReadOnly) || left.size()!=right.size()) return false;
    while (!left.atEnd()) if (left.read(1<<20)!=right.read(1<<20)) return false;
    return left.error()==QFile::NoError && right.error()==QFile::NoError;
}
class LocalSource final : public QObject,public Source {
public:
    explicit LocalSource(QString path) : sample(std::move(path)) {}
    bool current(const DeviceRef &d) const override {return d==device;}
    bool supportsReplace() const override {return true;}
    void pull(const Job &j,const QString &dest,Done callback) override {
        pullTracked(j,dest,std::move(callback),{});
    }
    void pullTracked(const Job &j,const QString &dest,Done callback,Progress onProgress) override {
        ++pulls;
        if (j.mode!=OutputMode::Computer) {
            callback({"replacement execution is outside this fixture"});
            return;
        }
        if (holdPull) {
            heldJob=j;
            heldDest=dest;
            heldDone=std::move(callback);
            heldProgress=std::move(onProgress);
            return;
        }
        pending=std::move(callback);
        QTimer::singleShot(delayMs,this,[this,j,dest] {
            if (!pending) return;
            auto done=std::exchange(pending,{});
            bool copied=false;
            if (current(j.device) && j.source.bytes==quint64(QFileInfo(sample).size())) {
                QFile::remove(dest);
                copied=QFile::copy(sample,dest);
            }
            done(copied ? PullResult{} : PullResult{"local fixture could not copy its source"});
        });
    }
    void stop() override {
        if (auto done=std::exchange(pending,{})) { ++stops; done({"local fixture stopped"}); }
        if (auto done=std::exchange(heldDone,{})) { ++stops; heldProgress={}; done({"local fixture stopped"}); }
    }
    const DeviceRef device{"A05","synthetic",1,Connection::Ready,"Android Phone"};
    int pulls=0, delayMs=50, stops=0;
    bool holdPull=false;
    Job heldJob;
    QString heldDest;
    Done heldDone;
    Progress heldProgress;
private:
    QString sample;
    Done pending;
};

VideoLibrary *installFixture(Browser &browser,const DeviceRef &device,const QByteArray &root,
                    const QList<QByteArray> &files,qint64 bytes) {
    auto read=[=,&browser](const DeviceRef &,const QByteArray &script,int,Command::Done done,Command::Chunk chunk) {
        auto cancelled=std::make_shared<bool>(false);
        QTimer::singleShot(0,&browser,[=] {
            if (*cancelled) return;
            const auto ok=[](QByteArray data) { return ToolResult{0,true,false,false,std::move(data),{}}; };
            if (script.isEmpty()) done(ok("cmd\nshell_v2\n"));
            else if (script==sharedRootCommand())
                done(ok(root + '\0' + "4096|1714566896|70|2|41ff|stamp" + '\0'));
            else if (script==libraryScanCommand(root,std::nullopt) && chunk) {
                QByteArray wire=QByteArray::number(files.size())+'\0';
                for (const auto &file : files) wire+=file+'\0';
                for (qsizetype i=0;i<files.size();++i)
                    wire+=QByteArray::number(bytes)+"|1714566896|70|"+QByteArray::number(800+i)+
                        "|81a4|2024-05-01 12:34:56.123456789 +0000"+(i+1==files.size()?'\0':'\n');
                chunk(wire);
                done(ok({}));
            } else done({1,true,false,false,{},"unexpected local fixture request"});
        });
        return [cancelled]{*cancelled=true;};
    };
    auto library=std::make_unique<VideoLibrary>(read);
    auto *index=library.get();
    browser.startLibrary(std::move(library));
    browser.readService().devices={device};
    emit browser.readService().changed();
    return index;
}

struct S08Desktop {
    explicit S08Desktop(const QString &root) : paths(RunPaths::locate()) {
        paths.work=root+"/desktop";
        paths.adb=root+"/never-launch/adb.exe";
        paths.adbHome=paths.work+"/home";
        for (const auto &dir : {paths.adbHome,paths.work+"/tmp",paths.work+"/runtime"})
            require(QDir().mkpath(dir),"isolated desktop fixture");
        tools={paths.base,paths.work+"/runtime",paths.ffmpeg,paths.ffprobe,paths.ffplay,paths.work};
    }
    RunPaths paths;
    media::Tools tools;
    QString database() const { return tools.workspace+"/queue"; }
    QString preferences() const { return tools.workspace+"/desktop-settings.json"; }
};
void writeFixture(const QString &path,const QByteArray &bytes) {
    QFile file(path);
    require(file.open(QIODevice::WriteOnly|QIODevice::NewOnly) && file.write(bytes)==bytes.size(),"write isolated fixture");
}
QJsonObject preferencesAt(const QString &path) {
    QFile file(path);
    require(file.open(QIODevice::ReadOnly),"read isolated desktop preferences");
    return QJsonDocument::fromJson(file.readAll()).object();
}
void localRecoveryMode(const QString &out) {
    const S08Desktop fixture(out);
    LocalSource source({});
    const auto prefsPath=fixture.preferences();
    require(runtime::writeConnectionMode(prefsPath,"mtp"),"seed saved MTP mode");
    const auto payload=out+"/verified";
    writeFixture(payload,"synthetic verified payload");
    const media::Cancel never{false};

    Job running;
    running.id=freshId(); running.attempt=freshId(); running.runs=1;
    running.device=source.device; running.source={"/fixture","/fixture/running.mp4",100,1,2,-11644473600LL,"fixture"};
    running.mode=OutputMode::Computer; running.state=State::Running; running.target=out+"/running.mp4";
    require(QDir().mkpath(attemptPath(fixture.database(),running)) &&
            QFile::copy(payload,assetPath(fixture.database(),running)),"seed verified running asset");
    running.asset=observe(assetPath(fixture.database(),running),never).stamp;
    running.report={{"mediaValid",true},{"sizePass",true},{"sourceCfr",true},{"outputBytes",running.asset.bytes}};

    Job review=running;
    review.id=freshId(); review.attempt=freshId(); review.mode=OutputMode::PhoneReplace;
    review.state=State::NeedsReview; review.previewBeforeWrite=true;
    review.source.path="/fixture/review.mp4"; review.target=QString::fromUtf8(review.source.path);
    require(QDir().mkpath(attemptPath(fixture.database(),review)) &&
            QFile::copy(payload,assetPath(fixture.database(),review)),"seed verified review asset");
    review.asset=observe(assetPath(fixture.database(),review),never).stamp;
    {
        Store store(fixture.database());
        require(store.open() && store.write({running,review}),"persist both recovery types");
    }
    mtp::Library mtp(nullptr,{});
    Queue jobs(fixture.database(),fixture.tools,source,{},&mtp);
    Browser browser(fixture.paths);
    Product desktop(browser,jobs,source,fixture.tools,fixture.preferences());
    require(jobs.checking() && !jobs.busy() && jobs.jobs().size()==2 &&
            jobs.jobs().front().state==State::Paused && jobs.jobs().back().state==State::NeedsReview,
            "interrupted Running recovers to Paused and NeedsReview reopens cleanly");
    require(runtime::readConnectionMode(prefsPath)=="mtp","restore saved MTP preference");
    bool blocked=false;
    QTimer::singleShot(0,&browser,[&] {
        if (auto *box=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            blocked=true; box->accept();
        }
    });
    browser.enableConnections(mtp,[&](auto mode){return desktop.selectConnectionMode(mode);},ConnectionMode::Mtp,false,
                              std::make_unique<VideoLibrary>(VideoLibrary::Read{}));
    require(browser.isMtp() && jobs.connectionMode()==ConnectionMode::Mtp && !blocked,"saved mode accepted during discovery");
    const auto altOut=out+"/review.mp4";
    require(jobs.saveInstead(review.id,altOut).ok(),"saveInstead converts NeedsReview to local export");
    require(until([&] {
        return !jobs.busy() && jobs.jobs().back().state==State::Completed;
    },20000),"NeedsReview saveInstead completes locally under MTP without phone transfers");
    require(identical(payload,altOut) && !jobs.jobs().back().isPhone() && !source.pulls && !browser.readService().active(),
            "local saveInstead only exports verified asset without phone transfers");
}

void closeAndBackup(const QString &out) {
    const S08Desktop fixture(out);
    const auto sample=tests::videoFixtures(fixture.tools,out+"/inputs",false).roomy;
    LocalSource source(sample),trial(sample);
    const QByteArray root="/storage/emulated/0";
    writeFixture(fixture.preferences(),R"({"version":1,"backup":true})");
    Queue jobs(fixture.database(),fixture.tools,source);
    Browser browser(fixture.paths);
    Product desktop(browser,jobs,trial,fixture.tools,fixture.preferences());
    browser.show();
    installFixture(browser,source.device,root,{root+"/DCIM/stage8.mp4"},QFileInfo(sample).size());
    auto *search=part<QLineEdit>(browser,"gallerySearch");
    auto *cards=part<QListView>(browser,"videoCards");
    search->setText("stage8");
    const auto select=[&] {
        require(until([&]{return !jobs.checking() && cards->isVisible() && cards->model()->rowCount()==1 &&
                                  !browser.catalog()->updating();},20000),"fixture video and encoder ready");
        cards->selectionModel()->setCurrentIndex(cards->model()->index(0,0),QItemSelectionModel::ClearAndSelect);
        cards->setFocus();
        if (!until([&]{return browser.enqueueSelection().has_value();})) {
            std::fprintf(stderr,"selection=%d, focused=%d, enqueue=%d, encoder=%s\n",int(browser.browseSelection().has_value()),
                int(browser.browseFocused().has_value()),int(part<QPushButton>(browser,"productEnqueueComputer")->isEnabled()),
                qPrintable(part<QLabel>(browser,"compressionMeta")->text()));
            require(false,"select fixture video");
        }
    };
    select();
    auto *trialButton=part<QPushButton>(browser,"productTrialOpen");
    auto *keep=part<QCheckBox>(browser,"productKeepBackup");
    require(trialButton->isEnabled() && keep->isChecked(),"backup preference loaded cleanly");
    answer(browser,QMessageBox::Yes);
    click(browser,"productTrialOpen");
    require(until([&] {
        auto *desk=browser.findChild<QWidget *>("productTrial");
        return desk && part<QPushButton>(*desk,"trialRun")->isEnabled();
    }),"real trial Desk is ready");
    auto *desk=part<QWidget>(browser,"productTrial");
    click(*desk,"trialRun");
    bool prompted=false, safe=false;
    QTimer::singleShot(0,&browser,[&] {
        if (auto *box=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            prompted=true;
            safe=box->defaultButton()==box->button(QMessageBox::No);
            box->button(QMessageBox::Yes)->click();
        }
    });
    require(!browser.close() && prompted && safe && browser.isVisible(),"running Desk confirms close and may refuse until its worker stops");
    require(until([&]{return !browser.findChild<QWidget *>("productTrial") && !browser.isVisible();}),
            "Desk cancellation finishes and auto-closes main window");
    browser.show();
    select();

    // F4: VideoTrialLauncher pullTracked real intermediate progress (marquee -> determinate),
    // ADB reload disabled on Search page during trial pull, and disconnect cancels in-flight video trial pull.
    {
        trial.holdPull=true;
        click(browser,"productTrialOpen");
        require(until([&]{return browser.findChild<QDialog *>("trialTransfer") && bool(trial.heldProgress);}),
                "trialTransfer dialog opens and uses pullTracked");
        auto *transfer=part<QDialog>(browser,"trialTransfer");
        auto *bar=transfer->findChild<QProgressBar *>();
        require(bar && bar->minimum()==0 && bar->maximum()==0,"video trial starts with busy marquee progress");
        require(!part<QPushButton>(browser,"reload")->isEnabled(),"ADB reload is disabled on search page during trial pull");
        const quint64 tot=trial.heldJob.source.bytes;
        require(tot>0,"video trial source bytes known");
        trial.heldProgress(tot/2,tot);
        QApplication::processEvents();
        require(bar->maximum()==1000 && bar->value()>=490 && bar->value()<=510 &&
                part<QLabel>(*transfer,"trialTransferStatus")->text().contains("正在复制到电脑") &&
                part<QLabel>(*transfer,"trialTransferStatus")->text().contains("50%"),
                "video trial progress bar updates live from pullTracked");
        const int stopsBefore=trial.stops;
        browser.readService().devices.clear();
        emit browser.readService().changed();
        require(until([&]{return !browser.findChild<QDialog *>("trialTransfer") && trial.stops>stopsBefore;}),
                "device disconnect cancels in-flight video trial pull");
        trial.holdPull=false;
        browser.readService().devices={source.device};
        emit browser.readService().changed();
        select();
    }

    // Computer export forces keep=false so source.bin is never leaked on PC disk (H2 P1-3).
    keep->setChecked(true);
    click(browser,"productEnqueueComputer");
    auto *queueWindow=part<QDialog>(browser,"queueWindow");
    require(jobs.jobs().size()==1 && !jobs.jobs().front().keep,"Computer mode forces keep=false");
    require(part<QPushButton>(browser,"queue")->text().contains("(1)"),"top-bar queue button shows draft/pending badge");
    queueWindow->hide();
    click(browser,"productOpenQueue");
    require(queueWindow->isVisible(),"queueStrip productOpenQueue button opens queueWindow");
    source.delayMs=1600;
    click(*queueWindow,"queueStart");
    require(until([&]{return jobs.busy() && jobs.usesTransport() && source.pulls==1;}),"fixture holds queue in active transfer");
    require(!part<QPushButton>(browser,"reload")->isEnabled(),"ADB reload is disabled on search page during queue transfer");
    require(part<QLabel>(browser,"productStatus")->text().contains("stage8.mp4") &&
            part<QLabel>(browser,"productStatus")->text().contains("1/1"),
            "queueStatus shows active filename and batch count");
    require(!trialButton->isEnabled() && !trialButton->toolTip().isEmpty(),"running queue disables video trial with a reason");
    const auto pulls=trial.pulls;
    QMetaObject::invokeMethod(trialButton,"clicked",false);
    require(trial.pulls==pulls,"direct activation cannot start an extra trial pull");
    prompted=safe=false;
    QTimer::singleShot(0,&browser,[&] {
        if (auto *box=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            prompted=true;
            safe=box->defaultButton()==box->button(QMessageBox::No);
            box->button(QMessageBox::No)->click();
        }
    });
    require(!browser.close() && prompted && safe && browser.isVisible() && queueWindow->isVisible() && jobs.busy(),
            "cancel main window exit keeps the queue running");
    require(until([&]{return !jobs.busy() && jobs.jobs().front().state==State::Completed;},40000) &&
            trial.pulls==pulls && !jobs.jobs().front().backup.valid() && jobs.cachedBytes()==0,
            "Computer export cleans source.bin leaving 0 cached bytes");

    // Status bar cache button + Cache Manager dialog + mandatory verification confirmation box:
    {
        using namespace Qt::StringLiterals;
        auto *cacheBtn=part<QPushButton>(browser,"productCache");
        require(cacheBtn->isVisible() && cacheBtn->text()==u"缓存 0 B"_s,
                "status bar productCache starts at 0 B when no backups/thumbs exist");
        const QString thumbPath=fixture.paths.thumbnailCache()+"/"+QString(64,'a')+".png";
        writeFixture(thumbPath,QByteArray(3072,'T'));
        // Seed one completed PhoneReplace backup + one protected NeedsReview job in a second desktop instance to test live accounting & cleanup.
        const QString cacheOut=out+"/cache-ui";
        const S08Desktop cacheFix(cacheOut);
        const QString bkpId=freshId(), bkpAtt=freshId(), protId=freshId(), protAtt=freshId();
        const QString bkpFile=cacheFix.database()+"/jobs/"+bkpId+"/"+bkpAtt+"/source.bin";
        const QString protFile=cacheFix.database()+"/jobs/"+protId+"/"+protAtt+"/source.bin";
        require(QDir().mkpath(QFileInfo(bkpFile).absolutePath()) && QDir().mkpath(QFileInfo(protFile).absolutePath()),
                "mkpath cache UI fixture job dirs");
        writeFixture(bkpFile,QByteArray(10240,'B'));
        writeFixture(protFile,QByteArray(6144,'P'));
        const QString uiThumb=cacheFix.paths.thumbnailCache()+"/"+QString(64,'b')+".png";
        writeFixture(uiThumb,QByteArray(4096,'T'));
        {
            Store st(cacheFix.database());
            require(st.open(),"open cache UI test store");
            Job jb; jb.id=bkpId; jb.mode=OutputMode::PhoneReplace; jb.state=State::Completed;
            jb.attempt=bkpAtt; jb.keep=true; jb.writePhase=2; jb.workDirectory=cacheFix.database();
            jb.device=source.device; jb.source={root,root+"/DCIM/bkp.mp4",10240,70,901,1,"1"}; jb.backup=Stamp{10240,QByteArray(32,'1')};
            Job jp; jp.id=protId; jp.mode=OutputMode::PhoneReplace; jp.state=State::NeedsReview;
            jp.attempt=protAtt; jp.keep=true; jp.previewBeforeWrite=true; jp.writePhase=0; jp.workDirectory=cacheFix.database();
            jp.device=source.device; jp.source={root,root+"/DCIM/prot.mp4",6144,70,902,1,"1"}; jp.backup=Stamp{6144,QByteArray(32,'2')};
            require(st.write({jb,jp}),"seed cache UI backup and protected jobs");
        }
        LocalSource cacheSrc({});
        Queue cacheJobs(cacheFix.database(),cacheFix.tools,cacheSrc);
        Browser cacheBrowser(cacheFix.paths);
        Product cacheProduct(cacheBrowser,cacheJobs,cacheSrc,cacheFix.tools,cacheFix.preferences());
        cacheBrowser.show();
        auto *btn=part<QPushButton>(cacheBrowser,"productCache");
        require(btn->isVisible() && btn->text()==u"缓存 20.0 KiB"_s && btn->toolTip().contains(u"原件备份"_s) && btn->toolTip().contains(u"缩略图"_s),
                "status bar productCache displays exact total (10 KiB backup + 6 KiB protected + 4 KiB thumb = 20.0 KiB)");

        int modalStep=0;
        bool sawVerifyPrompt=false, defaultWasCancel=false, cancelKeptFiles=false, sawResult=false;
        QTimer modal;
        QObject::connect(&modal,&QTimer::timeout,&cacheBrowser,[&] {
            auto *w=QApplication::activeModalWidget();
            if (!w) return;
            if (auto *dlg=qobject_cast<QDialog *>(w); dlg && dlg->objectName()=="cacheManagerDialog") {
                if (modalStep==0) {
                    ++modalStep;
                    require(part<QLabel>(*dlg,"cacheProtectedNotice")->isVisible(),"protected notice shown");
                    require(part<QLabel>(*dlg,"cacheVerifyHint")->text().contains(u"验证"_s),"dialog shows media verification hint");
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheCleanButton"),&QPushButton::click);
                } else if (modalStep==2) {
                    ++modalStep;
                    cancelKeptFiles=QFileInfo::exists(bkpFile) && QFileInfo::exists(uiThumb);
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheCleanButton"),&QPushButton::click);
                } else if (modalStep==4) {
                    ++modalStep;
                    sawResult=part<QLabel>(*dlg,"cacheResult")->isVisible() && part<QLabel>(*dlg,"cacheResult")->text().contains(u"已释放"_s);
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheCloseButton"),&QPushButton::click);
                }
            } else if (auto *box=qobject_cast<QMessageBox *>(w); box && box->objectName()=="cacheCleanConfirm") {
                if (modalStep==1) {
                    ++modalStep;
                    sawVerifyPrompt=box->text().contains(u"视频与图片均可正常播放"_s);
                    auto *cancelB=box->findChild<QPushButton *>("cacheConfirmCancel");
                    defaultWasCancel=cancelB && box->defaultButton()==cancelB;
                    if (cancelB) QTimer::singleShot(0,cancelB,&QPushButton::click);
                } else if (modalStep==3) {
                    ++modalStep;
                    auto *acceptB=box->findChild<QPushButton *>("cacheConfirmAccept");
                    if (acceptB) QTimer::singleShot(0,acceptB,&QPushButton::click);
                }
            }
        });
        modal.start(15);
        btn->click();
        modal.stop();
        require(modalStep==5 && sawVerifyPrompt && defaultWasCancel && cancelKeptFiles && sawResult,
                "cache cleanup shows verification confirmation with safe Cancel default, preserves files on cancel, and cleans on confirm");
        require(!QFileInfo::exists(bkpFile) && !QFileInfo::exists(uiThumb) && QFileInfo::exists(protFile),
                "confirmed cleanup deletes completed backup & thumbnails while preserving protected NeedsReview file");
        require(btn->text()==u"缓存 6.0 KiB"_s,
                "status bar productCache updates immediately to remaining protected size (6.0 KiB)");
        cacheBrowser.close();
        QFile::remove(thumbPath);
    }

    // Full UI E2E: Cache Manager directory switching, invalid-nesting rejection, multi-dir distribution list,
    // cross-dir verification cleanup + NeedsReview protection, empty history pruning, Settings bidirectional sync,
    // busy-state switch block, and trial scratch directory following custom cache dir.
    {
        using namespace Qt::StringLiterals;
        const QString e2eOut=out+"/cache-switch-e2e";
        const S08Desktop e2eFix(e2eOut);
        const QString dirA=e2eOut+"/cache-a";
        const QString dirB=e2eOut+"/cache-b";
        require(QDir().mkpath(dirA) && QDir().mkpath(dirB),"mkpath E2E custom cache dirs");

        const QString bkpId=freshId(), bkpAtt=freshId(), protId=freshId(), protAtt=freshId();
        const QString defBkp=e2eFix.database()+"/jobs/"+bkpId+"/"+bkpAtt+"/source.bin";
        const QString defProt=e2eFix.database()+"/jobs/"+protId+"/"+protAtt+"/source.bin";
        require(QDir().mkpath(QFileInfo(defBkp).absolutePath()) && QDir().mkpath(QFileInfo(defProt).absolutePath()),
                "mkpath E2E job dirs");
        writeFixture(defBkp,QByteArray(10240,'B'));
        writeFixture(defProt,QByteArray(6144,'P'));
        const QString defThumb=e2eFix.paths.thumbnailCache()+"/"+QString(64,'c')+".png";
        writeFixture(defThumb,QByteArray(4096,'T'));
        {
            Store st(e2eFix.database());
            require(st.open(),"open E2E cache store");
            Job jb; jb.id=bkpId; jb.mode=OutputMode::PhoneReplace; jb.state=State::Completed;
            jb.attempt=bkpAtt; jb.keep=true; jb.writePhase=2;
            jb.device=source.device; jb.source={root,root+"/DCIM/e2e-bkp.mp4",10240,70,951,1,"1"}; jb.backup=Stamp{10240,QByteArray(32,'3')};
            Job jp; jp.id=protId; jp.mode=OutputMode::PhoneReplace; jp.state=State::NeedsReview;
            jp.attempt=protAtt; jp.keep=true; jp.previewBeforeWrite=true; jp.writePhase=0;
            jp.device=source.device; jp.source={root,root+"/DCIM/e2e-prot.mp4",6144,70,952,1,"1"}; jp.backup=Stamp{6144,QByteArray(32,'4')};
            require(st.write({jb,jp}),"seed E2E cache jobs");
        }

        // Prepare a tiny valid JPEG fixture so we can also test ImageTrialDialog scratch dir!
        const QString sampleJpg=e2eOut+"/sample.jpg";
        {
            QImage img(64,64,QImage::Format_RGB32); img.fill(QColor(80,140,200));
            require(img.save(sampleJpg,"JPEG",95),"save E2E sample jpg");
        }
        LocalSource e2eSrc(sampleJpg);
        auto e2eImgProc = std::make_shared<LocalImageProcessor>();
        Queue e2eJobs(e2eFix.database(),e2eFix.tools,e2eSrc,e2eImgProc);
        Browser e2eBrowser(e2eFix.paths);
        Product e2eProduct(e2eBrowser,e2eJobs,e2eSrc,e2eFix.tools,e2eFix.preferences(),e2eImgProc);
        e2eBrowser.show();

        auto *cacheBtn=part<QPushButton>(e2eBrowser,"productCache");
        require(cacheBtn->text()==u"缓存 20.0 KiB"_s,"E2E initial status bar shows 20.0 KiB");

        // Part 1: Reject nested jobs dir, then switch to dirA inside Cache Manager -> verify old-dir distribution shown!
        const QString badNested=e2eFix.database()+"/jobs";
        int step=0;
        bool singleInitiallyHidden=false, rejectedNested=false, sawOldDirDist=false, sawNoMoveFeedback=false;
        QTimer modal;
        QObject::connect(&modal,&QTimer::timeout,&e2eBrowser,[&] {
            auto *w=QApplication::activeModalWidget();
            if (!w) return;
            if (auto *dlg=qobject_cast<QDialog *>(w); dlg && dlg->objectName()=="cacheManagerDialog") {
                if (step==0) {
                    ++step;
                    singleInitiallyHidden=!part<QWidget>(*dlg,"cacheLocationsBox")->isVisible();
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheChangeDir"),&QPushButton::click);
                } else if (step==3) {
                    ++step;
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheChangeDir"),&QPushButton::click);
                } else if (step==5) {
                    ++step;
                    sawOldDirDist=part<QWidget>(*dlg,"cacheLocationsBox")->isVisible() &&
                        dlg->findChildren<QWidget *>("cacheLocationRow").size()==1;
                    sawNoMoveFeedback=part<QLabel>(*dlg,"cacheResult")->isVisible() &&
                        part<QLabel>(*dlg,"cacheResult")->text().contains(u"未自动搬运旧文件"_s);
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheCloseButton"),&QPushButton::click);
                }
            } else if (auto *picker=qobject_cast<QDialog *>(w); picker && picker->objectName()=="mediaPicker") {
                if (step==1) {
                    ++step;
                    part<QLineEdit>(*picker,"pickerPath")->setText(QDir::toNativeSeparators(badNested));
                    click(*picker,"pickerAccept");
                } else if (step==4) {
                    ++step;
                    part<QLineEdit>(*picker,"pickerPath")->setText(QDir::toNativeSeparators(dirA));
                    click(*picker,"pickerAccept");
                }
            } else if (auto *box=qobject_cast<QMessageBox *>(w); box && step==2) {
                ++step;
                rejectedNested=box->windowTitle()==u"缓存目录不可用"_s && box->text().contains(u"套娃"_s);
                box->accept();
            }
        });
        modal.start(15);
        cacheBtn->click();
        modal.stop();
        require(step==6 && singleInitiallyHidden && rejectedNested && sawOldDirDist && sawNoMoveFeedback,
                "Cache Manager rejects nested jobs dir, switches to dirA, keeps old files in place, and shows old-dir distribution");
        require(e2eJobs.newWorkDirectory()==dirA && e2eBrowser.activeScratchDirectory()==dirA &&
                e2eBrowser.previewState()->resolvedScratchDirectory()==dirA &&
                e2eBrowser.activeThumbnailDirectory()==dirA+"/thumbs-v1",
                "Cache dir switch propagates to Queue, Browser scratch, Preview scratch, and ThumbnailCache");
        const auto cfgA=preferencesAt(e2eFix.preferences());
        require(cfgA["workDirectory"].toString()==dirA,"desktop-settings.json persists switched workDirectory");

        // Part 2: Seed cache in dirA (2 KiB thumb + 3 KiB orphan), switch to dirB, seed 1 KiB thumb in dirB ->
        // verify 3-directory distribution (26.0 KiB), cancel preserves all, confirm cleans across all 3 dirs while protecting NeedsReview,
        // and automatically prunes now-empty dirA from knownWorkDirectories & desktop-settings.json!
        const QString thumbA=dirA+"/thumbs-v1/"+QString(64,'d')+".png";
        const QString orphanA=dirA+"/jobs/"+freshId()+"/"+freshId()+"/stray.bin";
        const QString thumbB=dirB+"/thumbs-v1/"+QString(64,'e')+".png";
        require(QDir().mkpath(QFileInfo(thumbA).absolutePath()) && QDir().mkpath(QFileInfo(orphanA).absolutePath()) &&
                QDir().mkpath(QFileInfo(thumbB).absolutePath()),"mkpath E2E multi-dir cache files");
        writeFixture(thumbA,QByteArray(2048,'A'));
        writeFixture(orphanA,QByteArray(3072,'O'));
        writeFixture(thumbB,QByteArray(1024,'B'));
        require(e2eJobs.setNewWorkDirectory(dirB),"switch Queue to dirB");
        require(until([&]{return cacheBtn->text()==u"缓存 26.0 KiB"_s;},3000),
                "status bar reflects cross-directory 26.0 KiB total");

        int step2=0;
        int locationRows=0;
        bool cancelPreservedAll=false;
        QTimer modal2;
        QObject::connect(&modal2,&QTimer::timeout,&e2eBrowser,[&] {
            auto *w=QApplication::activeModalWidget();
            if (!w) return;
            if (auto *dlg=qobject_cast<QDialog *>(w); dlg && dlg->objectName()=="cacheManagerDialog") {
                if (step2==0) {
                    ++step2;
                    locationRows=dlg->findChildren<QWidget *>("cacheLocationRow").size();
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheCleanButton"),&QPushButton::click);
                } else if (step2==2) {
                    ++step2;
                    cancelPreservedAll=QFileInfo::exists(defBkp) && QFileInfo::exists(defThumb) &&
                        QFileInfo::exists(thumbA) && QFileInfo::exists(orphanA) && QFileInfo::exists(thumbB);
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheCleanButton"),&QPushButton::click);
                } else if (step2==4) {
                    ++step2;
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheCloseButton"),&QPushButton::click);
                }
            } else if (auto *box=qobject_cast<QMessageBox *>(w); box && box->objectName()=="cacheCleanConfirm") {
                if (step2==1) {
                    ++step2;
                    if (auto *c=box->findChild<QPushButton *>("cacheConfirmCancel")) QTimer::singleShot(0,c,&QPushButton::click);
                } else if (step2==3) {
                    ++step2;
                    if (auto *a=box->findChild<QPushButton *>("cacheConfirmAccept")) QTimer::singleShot(0,a,&QPushButton::click);
                }
            }
        });
        modal2.start(15);
        cacheBtn->click();
        modal2.stop();
        require(step2==5 && locationRows==3 && cancelPreservedAll,
                "Cache Manager shows all 3 occupied directories, cancels safely, and confirms cross-dir cleanup");
        require(!QFileInfo::exists(defBkp) && !QFileInfo::exists(defThumb) &&
                !QFileInfo::exists(thumbA) && !QFileInfo::exists(orphanA) && !QFileInfo::exists(thumbB) &&
                QFileInfo::exists(defProt),
                "cross-dir cleanup removes backups, orphans, and thumbnails across all 3 dirs while protecting NeedsReview");
        require(!e2eJobs.knownWorkDirectories().contains(dirA,Qt::CaseInsensitive),
                "empty cleaned historical dirA automatically pruned from Queue");
        require(cacheBtn->text()==u"缓存 6.0 KiB"_s,"status bar updates to 6.0 KiB protected remainder");

        // Part 3: Bidirectional sync between Settings window and Cache Manager (reset to default from inside Settings):
        int step3=0;
        bool settingsUpdatedWork=false;
        QTimer modal3;
        QObject::connect(&modal3,&QTimer::timeout,&e2eBrowser,[&] {
            auto *w=QApplication::activeModalWidget();
            if (!w) return;
            if (auto *dlg=qobject_cast<QDialog *>(w); dlg && dlg->objectName()=="queueSettingsWindow") {
                if (step3==0) {
                    ++step3;
                    require(part<QLabel>(*dlg,"settingsCacheSize")->text()==u"6.0 KiB"_s,"Settings shows live 6.0 KiB");
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"settingsManageCache"),&QPushButton::click);
                } else if (step3==3) {
                    ++step3;
                    for (auto *lbl : dlg->findChildren<QLabel *>())
                        if (lbl->text().contains(QDir::toNativeSeparators(e2eFix.tools.workspace),Qt::CaseInsensitive))
                            settingsUpdatedWork=true;
                    QTimer::singleShot(0,dlg,&QDialog::reject);
                }
            } else if (auto *dlg=qobject_cast<QDialog *>(w); dlg && dlg->objectName()=="cacheManagerDialog") {
                if (step3==1) {
                    ++step3;
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheResetDir"),&QPushButton::click);
                } else if (step3==2) {
                    ++step3;
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheCloseButton"),&QPushButton::click);
                }
            }
        });
        modal3.start(15);
        part<QAction>(e2eBrowser,"productSettings")->trigger();
        modal3.stop();
        require(step3==4 && settingsUpdatedWork && !e2eJobs.usingCustomWorkDirectory() &&
                e2eJobs.newWorkDirectory()==e2eJobs.workspace(),
                "Cache Manager reset syncs back to Settings window and default workspace");
        const auto cfgDef=preferencesAt(e2eFix.preferences());
        require(!cfgDef.contains("workDirectory") || cfgDef["workDirectory"].toString().isEmpty(),
                "F6-P1-A1: savePreferences() omits workDirectory when using default workspace (portable safe)");

        // Part 3b (F6-P1-A2): Picking tools.workspace (runtime dir) inside Cache Manager resets cleanly to default with NO duplicate row!
        require(e2eJobs.setNewWorkDirectory(dirB),"switch back to dirB before runtime-default check");
        int step3b=0; int locRowsAfterRt=0;
        QTimer modal3b;
        QObject::connect(&modal3b,&QTimer::timeout,&e2eBrowser,[&] {
            auto *w=QApplication::activeModalWidget();
            if (!w) return;
            if (auto *dlg=qobject_cast<QDialog *>(w); dlg && dlg->objectName()=="cacheManagerDialog") {
                if (step3b==0) { ++step3b; QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheChangeDir"),&QPushButton::click); }
                else if (step3b==2) {
                    ++step3b;
                    locRowsAfterRt=dlg->findChildren<QWidget *>("cacheLocationRow").size();
                    QTimer::singleShot(0,part<QPushButton>(*dlg,"cacheCloseButton"),&QPushButton::click);
                }
            } else if (auto *picker=qobject_cast<QDialog *>(w); picker && picker->objectName()=="mediaPicker" && step3b==1) {
                ++step3b;
                part<QLineEdit>(*picker,"pickerPath")->setText(QDir::toNativeSeparators(e2eFix.tools.workspace));
                click(*picker,"pickerAccept");
            }
        });
        modal3b.start(15);
        cacheBtn->click();
        modal3b.stop();
        require(step3b==3 && !e2eJobs.usingCustomWorkDirectory() && locRowsAfterRt<=1,
                "F6-P1-A2: choosing tools.workspace resets to default without splitting duplicate cache rows");

        // Part 3c (F6-P1-A4): Offline custom workDirectory falls back in runtime without wiping JSON config!
        {
            const QString offPrefs = e2eOut + "/offline-prefs.json";
            const QString offPath = u"Z:/phoneshrink-offline-drive-f6"_s;
            writeFixture(offPrefs, QJsonDocument(QJsonObject{{"version",1},{"workDirectory",offPath},{"backup",true}}).toJson());
            Queue offQ(e2eFix.database(), e2eFix.tools, e2eSrc);
            Window offW(offQ, nullptr, e2eFix.tools.root, offPrefs, e2eFix.tools);
            require(!offQ.usingCustomWorkDirectory() && offW.offlineWorkDirectory()==offPath,
                    "F6-P1-A4: offline custom workDirectory falls back to default in runtime while tracking offline path");
            offW.savePreferences();
            require(preferencesAt(offPrefs)["workDirectory"].toString()==offPath,
                    "F6-P1-A4: savePreferences() preserves offline workDirectory config without silent overwrite");
        }

        // Part 3d (F6-P1-D3): showMessage() produces PlainText QMessageBox with Chinese 确定 button (zero English OK)!
        {
            bool plainAndChinese=false;
            QTimer msgT;
            QObject::connect(&msgT,&QTimer::timeout,&e2eBrowser,[&] {
                if (auto *box=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                    auto *okB=box->button(QMessageBox::Ok);
                    plainAndChinese = (box->textFormat()==Qt::PlainText) && okB && okB->text()==u"确定"_s;
                    box->accept();
                }
            });
            msgT.start(15);
            showMessage(&e2eBrowser, QMessageBox::Information, u"中文提示"_s, u"<b>非富文本</b>"_s);
            msgT.stop();
            require(plainAndChinese, "F6-P1-D3: showMessage() uses Qt::PlainText and Chinese 确定 button");
        }

        // Part 4: Real ImageTrialDialog & VideoTrialLauncher scratch directories follow custom cache dir (dirB) + fallback!
        require(e2eJobs.setNewWorkDirectory(dirB),"switch to dirB for trial scratch check");
        e2eSrc.holdPull=true;
        const FileObservation imgObs{root,root+"/DCIM/trial.jpg",quint64(QFileInfo(sampleJpg).size()),70,960,1,"1"};
        TrialSourceRef trialRef{imgObs.bytes,imgObs.path,BrowseSelection{e2eSrc.device,{imgObs},MediaKind::Image},{}};
        auto *imgDlg=new ImageTrialDialog(e2eBrowser,e2eSrc,e2eFix.tools,std::make_shared<LocalImageProcessor>(),
            e2eOut,trialRef,PhotoCompression{},[](const TrialSourceRef &){return true;},[]{return false;},[]{},dirB);
        require(until([&]{return !e2eSrc.heldDest.isEmpty();},3000),"ImageTrialDialog started pull");
        require(QDir::cleanPath(e2eSrc.heldDest).startsWith(QDir::cleanPath(dirB)+"/image-trial-",Qt::CaseInsensitive),
                "ImageTrialDialog places image-trial-XXXXXX inside custom cache directory");
        imgDlg->reject();
        QCoreApplication::processEvents();
        VideoTrialLauncher vtLauncher(e2eBrowser,e2eSrc,e2eFix.tools);
        vtLauncher.setScratchDirectory(dirB);
        require(vtLauncher.resolvedScratchDirectory()==QDir::cleanPath(dirB),
                "VideoTrialLauncher uses custom cache directory when writable");
        vtLauncher.setScratchDirectory(e2eOut+"/missing-video-trial-dir");
        require(vtLauncher.resolvedScratchDirectory()==QDir::cleanPath(e2eFix.tools.workspace),
                "VideoTrialLauncher falls back safely to runtime when custom dir is unavailable");

        // Part 5: Busy queue disables cache directory switching in Cache Manager with Chinese notice!
        e2eSrc.holdPull=true; e2eSrc.heldDest.clear();
        const FileObservation busyObs{root,root+"/DCIM/busy.mp4",quint64(QFileInfo(sampleJpg).size()),70,961,1,"1"};
        const BrowseSelection busySel{e2eSrc.device,{busyObs},MediaKind::Video};
        const auto enq=e2eJobs.enqueueVideos(toSourceItems(busySel,MediaKind::Video),media::Settings{},e2eOut,OutputMode::Computer,false);
        require(enq.ok() && e2eJobs.startBatch().ok(),"start held job to enter busy state");
        require(until([&]{return e2eJobs.busy();},3000),"queue enters busy state");
        bool changeDisabledWhenBusy=false, busyNoticeVisible=false;
        QTimer modalBusy;
        QObject::connect(&modalBusy,&QTimer::timeout,&e2eBrowser,[&] {
            if (auto *dlg=qobject_cast<QDialog *>(QApplication::activeModalWidget()); dlg && dlg->objectName()=="cacheManagerDialog") {
                changeDisabledWhenBusy=!part<QPushButton>(*dlg,"cacheChangeDir")->isEnabled();
                busyNoticeVisible=part<QLabel>(*dlg,"cacheProtectedNotice")->isVisible() &&
                    part<QLabel>(*dlg,"cacheProtectedNotice")->text().contains(u"队列任务正在运行"_s);
                dlg->reject();
            }
        });
        modalBusy.start(15);
        cacheBtn->click();
        modalBusy.stop();
        require(changeDisabledWhenBusy && busyNoticeVisible,
                "Cache Manager disables directory switching while queue is busy and displays Chinese reason");
        e2eJobs.pause();
        e2eSrc.stop();
        require(until([&]{return !e2eJobs.busy();},3000),"busy queue paused cleanly");

        // Part 6 (F6-P1-D1 & F6-P1-D2): VideoTrialLauncher pull immediately disables productEnqueueComputer,
        // and ImageTrialDialog cancelled mid-pull refreshes buttons cleanly upon destruction!
        {
            const QByteArray trialVid = root + "/DCIM/trial-f6.mp4";
            const QByteArray trialImg = root + "/DCIM/trial-f6.jpg";
            installFixture(e2eBrowser, e2eSrc.device, root, {trialVid, trialImg}, quint64(QFileInfo(sampleJpg).size()));
            auto *searchBox = part<QLineEdit>(e2eBrowser, "gallerySearch");
            auto *vCards = part<QListView>(e2eBrowser, "videoCards");
            searchBox->setText(u"trial-f6"_s);
            require(until([&] { return !e2eJobs.checking() && vCards->isVisible() && vCards->model()->rowCount() >= 1 &&
                                       !e2eBrowser.catalog()->updating(); }, 10000), "F6 video trial fixture ready");
            vCards->selectionModel()->setCurrentIndex(vCards->model()->index(0, 0), QItemSelectionModel::ClearAndSelect);
            vCards->setFocus();
            require(until([&] { return part<QPushButton>(e2eBrowser, "productTrialOpen")->isEnabled(); }, 3000), "video trial button enabled");
            e2eSrc.holdPull = true; e2eSrc.heldDest.clear();
            click(e2eBrowser, "productTrialOpen");
            require(until([&] { return !e2eSrc.heldDest.isEmpty(); }, 3000), "video trial pull started");
            require(!part<QPushButton>(e2eBrowser, "productEnqueueComputer")->isEnabled(),
                    "F6-P1-D1: productEnqueueComputer immediately disabled while VideoTrialLauncher is pulling");
            if (auto *trWin = e2eBrowser.findChild<QDialog *>("trialTransfer")) trWin->reject();
            e2eSrc.stop();
            require(until([&] { return part<QPushButton>(e2eBrowser, "productEnqueueComputer")->isEnabled(); }, 3000),
                    "F6-P1-D1: productEnqueueComputer re-enabled after cancelling video trial pull");

            // Switch to Image mode and verify ImageTrialDialog cancel/destroy unlocks buttons!
            e2eBrowser.setMediaKind(MediaKind::Image);
            searchBox->setText(u"trial-f6"_s);
            require(until([&] { return vCards->isVisible() && vCards->model()->rowCount() >= 1 &&
                                       !e2eBrowser.catalog()->updating(); }, 5000), "F6 image trial fixture ready");
            vCards->selectionModel()->setCurrentIndex(vCards->model()->index(0, 0), QItemSelectionModel::ClearAndSelect);
            vCards->setFocus();
            require(until([&] { return part<QPushButton>(e2eBrowser, "productImageTrialOpen")->isEnabled(); }, 3000), "image trial button enabled");
            e2eSrc.holdPull = true; e2eSrc.heldDest.clear();
            click(e2eBrowser, "productImageTrialOpen");
            require(until([&] { return !e2eSrc.heldDest.isEmpty(); }, 3000), "image trial pull started");
            require(!part<QPushButton>(e2eBrowser, "productImageComputer")->isEnabled(),
                    "F6-P1-D2: productImageComputer disabled during image trial pull");
            if (auto *imgWin = e2eBrowser.findChild<QDialog *>("productImageTrial")) imgWin->reject();
            e2eSrc.stop();
            require(until([&] { return part<QPushButton>(e2eBrowser, "productImageComputer")->isEnabled() &&
                                       part<QPushButton>(e2eBrowser, "productImageTrialOpen")->isEnabled(); }, 3000),
                    "F6-P1-D2: ImageTrialDialog cancel/destroy unlocks buttons cleanly");
        }
        e2eBrowser.close();
    }

    part<QAction>(browser,"productHardware")->trigger();
    QPointer<QDialog> hardware=part<QDialog>(browser,"productHardwareDialog");
    require(hardware->isVisible() && queueWindow->isVisible(),"idle owned windows are open before closing main window");
    require(browser.close() && !browser.isVisible() && !queueWindow->isVisible() &&
            (!hardware || !hardware->isVisible()) && !browser.readService().active(),"idle exit closes owned windows");
}

void settingsAndVideoSelection(const QString &out) {
    const S08Desktop fixture(out);
    LocalSource source({});
    const auto sizedDir=[&](QChar fill,qsizetype size) {
        const auto n=size-out.size()-1;
        require(n>0 && n<=255,"isolated folder size");
        const auto dir=out+'/'+QString(n,fill);
        require(QDir().mkpath(dir) && writableLocalDirectory(dir),"create local boundary directory");
        return dir;
    };
    const auto tooLong=sizedDir('x',MaxTargetDirectory+1);
    const auto limit=sizedDir('y',MaxTargetDirectory);
    const auto canonical=out+"/new-work";
    require(QDir().mkpath(canonical),"create work directory");
    writeFixture(fixture.preferences(),QJsonDocument(QJsonObject{{"version",1},{"folder",tooLong},{"backup",true}}).toJson());
    const QByteArray root="/storage/emulated/0", good=root+"/DCIM/stage8-good.mp4", blocked=root+"/DCIM/stage8-blocked.mp4";
    {
        Store store(fixture.database());
        Job j;
        j.id=freshId(); j.runs=1; j.state=State::Paused; j.device=source.device;
        j.source={root,blocked,64000,70,801,1714566896,"fixture"};
        j.target=out+"/previous.mp4";
        require(store.open() && store.write({j}),"seed one unfinished video to generate a mixed export plan");
    }
    {
        Queue jobs(fixture.database(),fixture.tools,source);
        Browser browser(fixture.paths);
        Product desktop(browser,jobs,source,fixture.tools,fixture.preferences());
        browser.show();
        auto *index=installFixture(browser,source.device,root,{good,blocked},64000);
        auto *settings=part<QAction>(browser,"productSettings");
        QTimer modal;
        int step=0;
        bool tooLongReported=false;
        QObject::connect(&modal,&QTimer::timeout,&browser,[&] {
            auto *d=qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!d) return;
            if (d->objectName()=="queueSettingsWindow" && step==0) {
                ++step;
                auto *save=part<QPushButton>(*d,"defaultsSave");
                QTimer::singleShot(0,save,&QPushButton::click);
            } else if (auto *box=qobject_cast<QMessageBox *>(d); box && step==1) {
                tooLongReported=box->windowTitle()=="成品导出目录过长";
                ++step; box->accept();
            } else if (d->objectName()=="queueSettingsWindow" && step==2) {
                ++step;
                auto *choose=part<QPushButton>(*d,"defaultFolder");
                QTimer::singleShot(0,choose,&QPushButton::click);
            } else if (d->objectName()=="mediaPicker" && step==3) {
                ++step;
                part<QLineEdit>(*d,"pickerPath")->setText(limit);
                click(*d,"pickerAccept");
            } else if (d->objectName()=="queueSettingsWindow" && step==4) {
                ++step;
                auto *choose=part<QPushButton>(*d,"newWorkFolder");
                QTimer::singleShot(0,choose,&QPushButton::click);
            } else if (d->objectName()=="mediaPicker" && step==5) {
                ++step;
                part<QLineEdit>(*d,"pickerPath")->setText(QDir::toNativeSeparators(canonical+"/../new-work/."));
                click(*d,"pickerAccept");
            } else if (d->objectName()=="queueSettingsWindow" && step==6) {
                ++step;
                part<QCheckBox>(*d,"defaultBackup")->setChecked(true);
                click(*d,"defaultsSave");
            } else { d->reject(); }
        });
        modal.start(15);
        settings->trigger();
        modal.stop();
        const auto config=preferencesAt(fixture.preferences());
        require(step==7 && tooLongReported && config["folder"]==limit,"reject 210 and accept 209 character export directory");
        require(config["workDirectory"]==canonical && jobs.newWorkDirectory()==canonical &&
                config["backup"].isBool() && config["backup"].toBool(),"persist canonical work directory and backup=true");

        auto *search=part<QLineEdit>(browser,"gallerySearch");
        auto *cards=part<QListView>(browser,"videoCards");
        search->setText("stage8");
        require(until([&]{return !jobs.checking() && cards->isVisible() && cards->model()->rowCount()==2 &&
                                  !browser.catalog()->updating();},20000),"mixed ADB selection ready");
        click(browser,"selectAllMedia");
        const auto scope=browser.enqueueSelection();
        require(scope && scope->files.size()==2,"both sources selected");
        const auto generation=scope->generation;
        int dialogStep=0;
        bool sameDestination=false, staleReported=false;
        QPointer<QDialog> originalExport;
        QTimer exportDialog;
        QObject::connect(&exportDialog,&QTimer::timeout,&browser,[&] {
            auto *d=qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!d) return;
            if (d->objectName()=="videoExportChoices" && dialogStep==0) {
                ++dialogStep;
                originalExport=d;
                auto *choose=part<QPushButton>(*d,"chooseVideoExportDirectory");
                QTimer::singleShot(0,choose,&QPushButton::click);
            } else if (d->objectName()=="mediaPicker" && dialogStep==1) {
                ++dialogStep; d->reject();
            } else if (d->objectName()=="videoExportChoices" && dialogStep==2) {
                ++dialogStep;
                for (auto *label:d->findChildren<QLabel *>())
                    sameDestination |= label->text().contains(QDir::toNativeSeparators(limit));
                sameDestination &= d==originalExport;
                index->refresh(); // Same device and files, but a different catalog generation.
                click(*d,"addEligibleVideos");
            } else if (auto *box=qobject_cast<QMessageBox *>(d); box && dialogStep==3) {
                ++dialogStep;
                staleReported=box->text().contains("视频库或设备已变化");
                box->accept();
            } else { d->reject(); }
        });
        exportDialog.start(15);
        click(browser,"productEnqueueComputer");
        exportDialog.stop();
        require(dialogStep==4 && sameDestination && staleReported && generation!=browser.libraryGeneration() &&
                jobs.jobs().size()==1 && jobs.jobs().front().state==State::Paused && !source.pulls,
                "cancelled re-picker retains original directory; stale video cannot enter queue");
    }
    require(QDir().rename(canonical,canonical+"-offline"),"simulate an unavailable work directory");
    Queue jobs(fixture.database(),fixture.tools,source);
    Window reopened(jobs,nullptr,fixture.tools.root,fixture.preferences());
    require(jobs.newWorkDirectory()==jobs.workspace() && !QFileInfo::exists(canonical),
            "reopened settings fall back to valid workspace when portable work directory is unavailable");
}

void run(const QString &out,const QString &appDir,QJsonObject &record,bool cpuOnly,bool core) {
    const auto project=RunPaths::locate();
    QTemporaryDir isolated(out+"/workspace-XXXXXX");
    require(isolated.isValid(),"isolated local workspace");
    const QDir toolsDir(appDir.isEmpty()?project.base:appDir);
    const auto spot=isolated.path();
    media::Tools tools{spot,spot+"/.work/runtime",toolsDir.filePath(".tools/bin/media/ffmpeg.exe"),
        toolsDir.filePath(".tools/bin/media/ffprobe.exe"),toolsDir.filePath(".tools/bin/preview/ffplay.exe")};
    require(QDir().mkpath(tools.workspace) && QDir().mkpath(spot+"/.work/home") &&
        QDir().mkpath(spot+"/.work/tmp"),"isolated media paths");
    auto paths=project;
    paths.work=spot+"/.work"; paths.adbHome=paths.work+"/runtime/adb/usb-identity";
    paths.ffmpeg=tools.ffmpeg; paths.ffprobe=tools.ffprobe; paths.ffplay=tools.ffplay;
    record["mediaTools"]=toolsDir.absolutePath();
    // The CPU-only lab can point playback at a separate package; use the
    // configured full FFmpeg tool to generate the same deterministic sample.
    auto generator=tools;
    generator.ffmpeg=project.ffmpeg;
    const auto sample=tests::videoFixtures(generator,out+"/inputs",false).roomy;
    LocalSource source(sample),trialSource(sample);
    const auto queueDir=tools.workspace+"/queue";
    const QByteArray root="/storage/emulated/0";
    const QList<QByteArray> files{root+"/Download/合成 日本語/样片 A.mp4",
        root+"/Movies/合成 日本語/样片 B.mp4",root+"/Movies/合成 日本語/样片 C.mp4"};
    auto snap=[&](QWidget &w,const char *name) {
        QApplication::processEvents();
        require(w.grab().save(out+'/'+name),name);
    };
    QString savedId;
    {
        Queue jobs(queueDir,tools,source);
        require(jobs.error().isEmpty(),"open SQLite queue");
        Browser browser(paths);
        Product desktop(browser,jobs,trialSource,tools,tools.workspace+"/settings.json");
        const auto dpr=browser.devicePixelRatioF();
        browser.resize(dpr>=1.5 ? browser.minimumSize() : QSize(1240,730));
        browser.show();
        record["devicePixelRatio"]=dpr;
        record["windowWidth"]=browser.width(); record["windowHeight"]=browser.height();
        installFixture(browser,source.device,root,files,QFileInfo(sample).size());
        require(until([&]{return browser.folders()==2 && !browser.scanning() && !jobs.checking();},20000),
            "formal gallery and hardware ready");
        if (cpuOnly) {
            const auto &caps=jobs.capabilities();
            require(std::count_if(caps.cbegin(),caps.cend(),[](const auto &c){return c.available;})==1 &&
                    media::recommendedEncoder(media::Player::Compatible,caps)=="libx264" &&
                    media::recommendedEncoder(media::Player::Modern,caps)=="libx264",
                    "CPU route was not the only detected recommendation");
            require(part<QLabel>(browser,"compressionMeta")->text().contains("无可用硬编"),
                    "CPU fallback not explained before trial or enqueue");
            media::Settings missing;
            missing.encoder="h264_nvenc";
            require(!media::settingsIssue(missing,caps).isEmpty(),"Explicit missing hardware must not fall back");
            auto pinned=media::Settings{};
            pinned.encoder="h264_nvenc";
            pinned.adapter="dxgi:0000000000000002";
            const media::Capabilities other{{"h264_nvenc","另一块卡",{},true,false,"dxgi:0000000000000001"},
                                             {"libx264",{}, {},true,false}};
            require(!media::settingsIssue(pinned,other).isEmpty() && media::Settings::fromJson(pinned.toJson())->adapter==pinned.adapter,
                    "Pinned adapter cannot change or disappear on reload");
            const media::Capabilities hwCaps{{"h264_amf","测试",{},true,false,"dxgi:0000000000000001"},
                                             {"hevc_qsv","测试",{},true,false,"dxgi:0000000000000002"},
                                             {"libx264",{},{},true,false}};
            require(media::recommendedEncoder(media::Player::Local,hwCaps)=="hevc_qsv" &&
                    media::recommendedEncoder(media::Player::Compatible,hwCaps)=="h264_amf",
                    "QSV/AMF are first-class recommendations ahead of CPU");
            media::Cancel token=false;
            const media::Engine engine(tools);
            auto in=engine.inspect(sample,token);
            in.streams[0]["pix_fmt"]="yuv420p10le";
            const auto tenBitPlan=engine.makePlan(in,media::Settings{},caps);
            require(tenBitPlan.valid() && tenBitPlan.outputPixelFormat=="yuv420p","10-bit input cleanly adapts to 8-bit on CPU x264");
            record["cpuOnly"]=true;
        }
        auto *search=part<QLineEdit>(browser,"gallerySearch");
        auto *cards=part<QListView>(browser,"videoCards");
        auto select=[&](const QString &name,const QByteArray &path) {
            search->setFocus();
            search->setText(name);
            require(until([&]{return cards->isVisible() && cards->model()->rowCount()==1 && !browser.catalog()->updating();}),
                "search finds one exact card");
            cards->setCurrentIndex(cards->model()->index(0,0));
            cards->setFocus();
            require(until([&]{auto f=browser.browseFocused(); return f && f->path==path && browser.enqueueSelection();}),
                "visible card selects exact source");
        };
        select("样片 A",files[0]);
        snap(browser,"01-gallery-search.png");

        QTimer::singleShot(30,&browser,[&] {
            if (auto *d=QApplication::activeModalWidget()) {
                snap(*d,"02-advanced.png");
                qobject_cast<QDialog *>(d)->reject();
            }
        });
        click(browser,"productAdvanced");

        answer(browser,QMessageBox::Yes);
        click(browser,"productTrialOpen");
        require(until([&]{return browser.findChild<QWidget *>("productTrial");}),"trial source copied");
        auto *trial=part<QWidget>(browser,"productTrial");
        if (dpr>=1.5) trial->resize(trial->minimumSize());
        require(until([&]{return part<QPushButton>(*trial,"trialRun")->isEnabled();}),"source probe ready");
        click(*trial,"quickCompact");
        part<QDoubleSpinBox>(*trial,"trialStart")->setValue(6);
        click(*trial,"trialRun");
        require(until([&]{return part<QPushButton>(*trial,"trialApply")->isEnabled() &&
            !part<QLabel>(*trial,"preview")->pixmap().isNull() &&
            !trial->findChildren<QLabel *>("preview").back()->pixmap().isNull();},20000),"two comparison frames");
        const auto sampleNote=part<QLabel>(*trial,"trialSampleNote")->text();
        require(sampleNote.contains("原片 8.50 秒") && sampleNote.contains("片段 +2.50 秒"),
            "the same position is shown on both sides");
        record["trialComparison"]=sampleNote;
        snap(*trial,"03-trial.png");
        if (!core) {
            auto *player=part<QProcess>(*trial,"trialPlayer");
            click(*trial,"trialPlayOutput");
            require(until([&]{return player->state()==QProcess::Running;},3000) &&
                until([&]{return player->state()==QProcess::NotRunning;},10000) &&
                player->exitStatus()==QProcess::NormalExit && player->exitCode()==0,"FFplay output clip");
        }
        cards->selectionModel()->clearSelection();
        click(*trial,"trialApply");
        require(until([&]{return !browser.findChild<QWidget *>("productTrial");}) &&
            QDir(tools.workspace).entryList({"trial-input-*"},QDir::Dirs).isEmpty() &&
            part<QComboBox>(browser,"quickQuality")->currentData().toInt()==media::PresetCompact &&
            trialSource.pulls==1 && jobs.jobs().isEmpty() && !part<QPushButton>(browser,"productTrialOpen")->isEnabled(),
            "apply only changes settings; trial input cleaned and the trial button follows the empty selection");
        select("样片 A",files[0]);

        part<QCheckBox>(browser,"productKeepBackup")->setChecked(true);
        click(browser,"productEnqueueComputer");
        auto *queueWindow=part<QDialog>(browser,"queueWindow");
        queueWindow->resize(dpr>=1.5 ? queueWindow->minimumSize() : QSize(1040,700));
        auto *table=part<QTableView>(*queueWindow,"queueTable");
        require(jobs.jobs().size()==1 && jobs.jobs()[0].mode==OutputMode::Computer &&
            jobs.jobs()[0].source.path==files[0] && jobs.jobs()[0].settings.qualityLevel==media::PresetCompact &&
            jobs.jobs()[0].state==State::Queued && jobs.jobs()[0].runs==0 &&
            table->currentIndex().row()==0 && source.pulls==0,"PC route, frozen parameters and explicit start");
        click(browser,"productEnqueueComputer");
        require(jobs.jobs().size()==1,"PC deduplicates the same waiting job");
        snap(*queueWindow,"04-queue-waiting.png");
        click(*queueWindow,"queueStart");
        require(until([&]{return jobs.jobs()[0].state==State::Completed;},40000),"one explicit start saves one verified output");
        const auto saved=jobs.jobs()[0];
        require(!saved.keep && !saved.backup.valid() && jobs.cachedBytes()==0 &&
            saved.report["mediaValid"].toBool() && saved.report["sizePass"].toBool() &&
            QFileInfo(saved.target).size()==saved.report["outputBytes"].toInteger() && source.pulls==1,
            "valid output with zero leaked source.bin cache");
        require(part<QPlainTextEdit>(*queueWindow,"queueDetails")->toPlainText().contains(QString::fromUtf8(files[0])),
            "original path visible separately from export");
        savedId=saved.id;
        record["originalBytes"]=qint64(saved.source.bytes);
        record["outputBytes"]=saved.report["outputBytes"];
        record["saving"]=saved.report["saving"];
        record["settings"]=saved.settings.toJson();
        if (cpuOnly)
            require(saved.settings.encoder=="libx264" && !saved.settings.cudaDecode &&
                saved.plan["encoder"].toString()=="libx264","CPU encoder must be frozen through trial and queue");
        click(*queueWindow,"queueReport");
        auto *reportWindow=part<QDialog>(*queueWindow,"queueReportWindow");
        snap(*reportWindow,"05-technical-report.png");
        click(*reportWindow,"queueReportClose");
        click(browser,"productHistory");
        const auto *tabs=part<QTabBar>(*queueWindow,"queueViews");
        require(tabs->tabText(tabs->currentIndex())=="历史与备份","history opened directly");
        snap(*queueWindow,"06-history.png");
        require(!part<QPushButton>(*queueWindow,"queueBackup")->isEnabled(),"Computer export has no backup to manage");
        if (!cpuOnly) {
            if (!jobs.paused()) jobs.pause();
            require(jobs.paused(),"pause the started queue before checking replacement routing");
            queueWindow->close();

            select("样片 B",files[1]);
            bool cancelled=false, safeDefault=false;
            QTimer::singleShot(30,&browser,[&] {
                if (auto *d=qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                    auto *action=d->button(QMessageBox::Yes);
                    safeDefault=d->defaultButton()==d->button(QMessageBox::No);
                    action->setFocus();
                    snap(*d,"08-replace-confirmation.png");
                    QKeyEvent enter(QEvent::KeyPress,Qt::Key_Return,Qt::NoModifier);
                    QApplication::sendEvent(action,&enter);
                    cancelled=!d->isVisible();
                    if (!cancelled) d->button(QMessageBox::No)->click();
                }
            });
            auto *purpose=part<QComboBox>(browser,"productVideoPurpose");
            purpose->setCurrentIndex(purpose->findData(int(OutputMode::PhoneReplace)));
            click(browser,"productEnqueueComputer");
            require(safeDefault && cancelled && jobs.jobs().size()==1,"enter on focused action cancels");
            answer(browser,QMessageBox::Yes);
            click(browser,"productEnqueueComputer");
            require(jobs.jobs().size()==2 && jobs.jobs()[1].mode==OutputMode::PhoneReplace && jobs.jobs()[1].keep &&
                jobs.jobs()[1].source.path==files[1] &&
                table->currentIndex().siblingAtColumn(0).data().toString()==QString::fromUtf8(files[1].split('/').back()),"correct PhoneReplace route and focus");
            require(source.pulls==1 && !browser.readService().active() && jobs.jobs()[1].runs==0 &&
                jobs.jobs()[1].state==State::Queued,"no USB or replacement execution");
            snap(*queueWindow,"09-replace-waiting.png");
        }
        queueWindow->close();
        browser.close();
    }
    Queue reopened(queueDir,tools,source);
    require(reopened.error().isEmpty() && reopened.jobs().size()==(cpuOnly?1:2) && reopened.jobs()[0].id==savedId &&
        reopened.jobs()[0].state==State::Completed &&
        source.pulls==1,"history and mode bindings survive reopening");
    if (cpuOnly) {
        const auto &row=reopened.jobs()[0];
        require(row.settings.encoder=="libx264" && !row.settings.cudaDecode &&
            row.plan["encoder"].toString()=="libx264","CPU plan survives reopening");
    } else {
        require(reopened.jobs()[1].mode==OutputMode::PhoneReplace &&
            reopened.jobs()[1].source.path==files[1],
            "Replacement job mode survives reopening");
    }
    record["restoreByteEqual"]=true;
    record["phoneJobRuns"]=0;
    record["localQueuePulls"]=source.pulls;
    record["trialPulls"]=trialSource.pulls;
    record["historyAfterReopen"]=reopened.jobs().size();
}
}

int main(int argc,char **argv) {
    QApplication app(argc,argv);
    appearance::install(app);
    app.setQuitOnLastWindowClosed(false);
    const auto args=app.arguments();
    if (args.size()==3 && args[1].startsWith("s08-")) {
        try {
            if (args[1]=="s08-startup") localRecoveryMode(args[2]);
            else if (args[1]=="s08-close-backup") closeAndBackup(args[2]);
            else if (args[1]=="s08-settings-adb") settingsAndVideoSelection(args[2]);
            else return 2;
            return 0;
        } catch (const std::exception &e) { std::fprintf(stderr,"%s\n",e.what()); return 1; }
    }
    const bool core=args.size()==3 && args[2]=="--core";
    if (args.size()<2 || args.size()>4 || (args.size()==4 && args[3]!="--cpu-only")) return 2;
    const auto out=args[1];
    QJsonObject result;
    try { run(out,core ? QString{} : args.value(2),result,args.size()==4,core); result["passed"]=true; }
    catch (const std::exception &e) {
        result["passed"]=false; result["error"]=QString::fromUtf8(e.what());
        fprintf(stderr,"%s\n",e.what());
    }
    QFile file(out+"/result.json");
    if (!file.open(QIODevice::WriteOnly|QIODevice::NewOnly)) return 3;
    file.write(QJsonDocument(result).toJson());
    return result["passed"].toBool()?0:1;
}
