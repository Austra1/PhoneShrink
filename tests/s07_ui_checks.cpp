#include "catalog/preview.h"
#include "catalog/thumbnail.h"
#include "image/photo.h"
#include "common/photo_fixtures.h"
#include "media/desk.h"
#include "mtp/transaction.h"
#include "queue/files.h"
#include "queue/image_backend.h"
#include "queue/store.h"
#include "queue/window.h"
#include "ui/appearance/theme.h"
#include "ui/browser.h"
#include "ui/dialogs.h"
#include "ui/gallery.h"
#include "ui/product.h"
#include <QApplication>
#include <QAction>
#include <QBuffer>
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QSemaphore>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTableView>
#include <QTabWidget>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <QtTest/QTest>
#include <atomic>
#include <cstdio>
#include <stdexcept>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

using namespace phoneshrink;
namespace {
void check(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}
bool until(const std::function<bool()> &ready, int ms = 8000) {
    QElapsedTimer clock;
    clock.start();
    do {
        QCoreApplication::processEvents();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        if (ready()) return true;
        QThread::msleep(5);
    } while (clock.elapsed() < ms);
    return false;
}
void writeBytes(const QString &path, const QByteArray &bytes) {
    check(QDir().mkpath(QFileInfo(path).absolutePath()), "mkdir for fixture");
    QFile f(path);
    check(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes) == bytes.size() && f.flush(),
          "write fixture file");
}
QByteArray makeJpegBytes(int w = 96, int h = 72) { return test_fixtures::makeJpegBytes(w, h, 95); }
QByteArray makeRgbaPngBytes(int w = 64, int h = 48, bool sixteenBit = false) { return test_fixtures::makeRgbaPngBytes(w, h, sixteenBit); }
struct WebpFixture {
    QByteArray sourcePng;
    QByteArray bytes;
    QJsonObject plan;
    QJsonObject report;
};
WebpFixture makeWebpFixture(const QString &work) {
    const auto pngPath = work + "/seed-webp-src.png";
    const auto outDir = work + "/seed-webp-out";
    check(QDir().mkpath(outDir), "webp seed dir");
    QImage im(120, 80, QImage::Format_RGB32);
    quint32 state = 0x12345678u;
    for (int y = 0; y < 80; ++y) {
        for (int x = 0; x < 120; ++x) {
            state = state * 1664525u + 1013904223u;
            const int r = (x * 2 + int((state >> 16) & 63)) & 255;
            const int g = (y * 3 + int((state >> 20) & 63)) & 255;
            const int b = ((x + y) + int((state >> 24) & 63)) & 255;
            im.setPixelColor(x, y, QColor(r, g, b));
        }
    }
    QByteArray png;
    QBuffer buf(&png);
    check(buf.open(QIODevice::WriteOnly) && im.save(&buf, "PNG"), "encode noisy png for webp");
    writeBytes(pngPath, png);
    image::Cancel cancel{false};
    const auto info = image::inspectPhotoFile(pngPath, cancel);
    const auto losses = image::photoLosses(info, image::Format::WebP);
    const auto plan = image::makePhotoPlan(image::Format::Png, image::Format::WebP, false, 67, losses, 0);
    check(plan.has_value(), "webp plan");
    queue::LocalImageProcessor codec;
    const auto res = codec.compress(pngPath, *plan, outDir, cancel);
    check(res.report.status == image::Status::Verified && QFileInfo::exists(res.path), "encode verified webp");
    QFile f(res.path);
    check(f.open(QIODevice::ReadOnly), "read verified webp");
    return {png, f.readAll(), plan->toJson(), res.report.toJson()};
}
QByteArray tinyGifBytes() { return test_fixtures::tinyGifBytes(); }
RunPaths isolatedPaths(const QString &work, const QString &ffmpeg = {}, const QString &ffprobe = {}, const QString &ffplay = {}) {
    auto p = RunPaths::locate();
    p.work = work;
    p.adb = work + "/never-launch/adb.exe";
    p.adbHome = work + "/home";
    if (!ffmpeg.isEmpty()) p.ffmpeg = ffmpeg;
    if (!ffprobe.isEmpty()) p.ffprobe = ffprobe;
    if (!ffplay.isEmpty()) p.ffplay = ffplay;
    check(QDir().mkpath(p.adbHome) && QDir().mkpath(work + "/tmp") && QDir().mkpath(work + "/runtime"),
          "isolated runtime paths");
    return p;
}
media::Tools isolatedTools(const RunPaths &p) {
    return {p.base, p.work + "/runtime", p.ffmpeg, p.ffprobe, p.ffplay, p.work};
}
void runFfmpeg(const QString &ffmpeg, const QStringList &args) {
    QProcess proc;
    proc.start(ffmpeg, args);
    const bool ok = proc.waitForStarted(5000) && proc.waitForFinished(20000) && proc.exitCode() == 0;
    if (!ok) {
        const auto err = QString::fromUtf8(proc.readAllStandardError());
        throw std::runtime_error(("ffmpeg fixture failed (exit " + QString::number(proc.exitCode()) + "): " + err).toStdString());
    }
}

// Controllable ADB source for async pull, freezeDirectory, cancel, disconnect & late callbacks.
class ControlledAdbSource final : public queue::Source {
public:
    DeviceRef device{"s07", "serial-s07", 7, Connection::Ready, "Android Phone"};
    bool online = true;
    bool pairedPlace = true;
    bool holdPull = false;
    bool holdFreeze = false;
    bool allowReplace = true;
    int pullStarts = 0;
    int pullStops = 0;
    int freezeStarts = 0;
    QHash<QByteArray, QByteArray> payloads;
    Done heldPullDone;
    QString heldPullPath;
    QByteArray heldPullSource;
    AnchorDone heldFreezeDone;

    bool current(const DeviceRef &d) const override { return online && d == device; }
    bool supportsReplace() const override { return allowReplace; }
    bool imageWriteAccepted(const DeviceRef &d, const FileObservation &, image::Format) const override {
        return allowReplace && current(d);
    }
    QString placementIssue(const DeviceRef &d, const FileObservation &, const QString &, bool) const override {
        return pairedPlace && current(d) ? QString{} : QString("未配对");
    }
    void pull(const queue::Job &j, const QString &local, Done cb) override {
        ++pullStarts;
        if (holdPull) {
            heldPullDone = std::move(cb);
            heldPullPath = local;
            heldPullSource = j.source.path;
            return;
        }
        deliverPull(j.source.path, local, std::move(cb));
    }
    void deliverPull(const QByteArray &src, const QString &local, Done cb) {
        const auto bytes = payloads.value(src);
        if (bytes.isEmpty()) { cb({"missing fixture payload"}); return; }
        QFile f(local);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(bytes) != bytes.size() || !f.flush()) {
            cb({"failed writing fixture payload"}); return;
        }
        f.close();
        cb({});
    }
    void releaseHeldPull(bool ok = true) {
        if (auto cb = std::exchange(heldPullDone, {})) {
            if (ok) deliverPull(heldPullSource, heldPullPath, std::move(cb));
            else cb({"模拟拉取中断"});
        }
    }
    void freezeDirectory(const DeviceRef &, const FileObservation &, AnchorDone cb) override {
        ++freezeStarts;
        if (holdFreeze) {
            heldFreezeDone = std::move(cb);
            return;
        }
        cb({}, "70:42");
    }
    void fireHeldFreeze(const QByteArray &anchor = "70:42") {
        if (auto cb = std::exchange(heldFreezeDone, {})) cb({}, anchor);
    }
    void stop() override {
        ++pullStops;
        if (auto cb = std::exchange(heldPullDone, {})) cb({"已中止拉取"});
    }
};

class CountingImageCodec final : public queue::ImageProcessor {
public:
    queue::LocalImageProcessor local;
    mutable std::atomic_int compressCalls{0};
    image::Result compress(const QString &s, const image::Plan &p, const QString &d, const image::Cancel &c) const override {
        ++compressCalls;
        return local.compress(s, p, d, c);
    }
};

VideoLibrary::Read makeAdbCatalog(QObject &owner, const QByteArray &root, const QVector<FileObservation> &files) {
    return [&owner, root, files](const DeviceRef &, const QByteArray &script, int,
                                 Command::Done done, Command::Chunk chunk) {
        const auto cancel = std::make_shared<bool>(false);
        QTimer::singleShot(5, &owner, [=] {
            if (*cancel) { done({0, true, true, false, {}, {}}); return; }
            if (script.isEmpty()) { done({0, true, false, false, "shell_v2\n", {}}); return; }
            if (script == sharedRootCommand()) {
                done({0, true, false, false, root + '\0' + "4096|1714566896|70|2|41ff|stamp" + '\0', {}});
                return;
            }
            if (script == libraryScanCommand(root, std::nullopt)) {
                QByteArray msg = QByteArray::number(files.size()) + '\0';
                for (const auto &f : files) msg += f.path + '\0';
                for (qsizetype i = 0; i < files.size(); ++i) {
                    const auto &f = files[i];
                    msg += QByteArray::number(f.bytes) + "|1714566896|70|" + QByteArray::number(f.inode)
                         + "|81a4|" + f.mtimeText;
                    if (i + 1 < files.size()) msg += '\n';
                }
                msg += '\0';
                chunk(msg);
                done({0, true, false, false, {}, {}});
                return;
            }
            done({1, true, false, false, {}, "unexpected command"});
        });
        return [cancel] { *cancel = true; };
    };
}

class NullMtpDriver final : public mtp::Driver {
public:
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override { return {}; }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &, const mtp::Ticket &, const std::function<void(mtp::Batch)> &) override { return {}; }
    MtpSnapshot identify(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return {}; }
    MtpSnapshot rebind(const MtpOrigin &, const mtp::Ticket &) override { return {}; }
    void stream(const MtpDeviceRef &, const mtp::Entry *, const MtpSnapshot *, const mtp::Ticket &, const mtp::Chunk &) override {}
    QByteArray thumbnail(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return {}; }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &, const mtp::Ticket &) override { return {}; }
};

// =========================================================================
// Case 1: Modal ownership (P0-3) & Scan/Trial/Anchor mutual exclusion (P0-4)
// =========================================================================
} // namespace

struct S07UiTag {};
template<> struct phoneshrink::TestAccess<S07UiTag> {
static void testPresetEditor(const QString &work,const QString &ffmpeg,const QString &ffprobe,const QString &fakeMedia) {
    const auto paths=isolatedPaths(work,ffmpeg,ffprobe,fakeMedia);
    const auto tools=isolatedTools(paths);
    const auto videoFile=tools.workspace+"/media-presets.json";
    const auto photoFile=tools.workspace+"/photo-presets.json";
    media::Settings old;
    old.encoder="hevc_nvenc"; old.encoderPreset="p7";
    old.adapter="dxgi:1234567890abcdef";
    old.cudaDecode=false; old.peakFps=47; old.frameBox=720; old.qualityValue=27;
    writeBytes(videoFile,QJsonDocument(QJsonObject{{"旧视频预设",old.toJson()}}).toJson());
    const auto codec=std::make_shared<CountingImageCodec>();
    ControlledAdbSource adb;
    mtp::Library lib(nullptr,[]{ return std::make_unique<NullMtpDriver>(); });
    mtp::TransactionWriter writer(lib,false);
    queue::Queue jobs(tools.workspace+"/queue",tools,adb,codec,&lib,&writer);
    Browser browser(paths);
    auto product=std::make_unique<Product>(browser,jobs,adb,tools,tools.workspace+"/prefs.json",codec,&writer);
    browser.resize(1180,790);
    browser.show();
    auto *entry=browser.findChild<QAction *>("productManage");
    check(entry && entry->isVisible(),"manage presets available offline");
    const auto widget=[]<class W>(QObject &owner,const char *id) -> W & {
        auto *target=owner.findChild<W *>(id);
        check(target,id);
        return *target;
    };
    const auto choose=[](QComboBox &box,const QVariant &data) {
        const int row=box.findData(data);
        check(row>=0,"requested choice exists");
        box.setCurrentIndex(row);
        emit box.activated(row);
    };
    const auto answer=[](QWidget *context,bool yes) {
        QTimer::singleShot(0,context,[yes] {
            if (auto *box=qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
                box->button(yes?QMessageBox::Yes:QMessageBox::No)->click();
        });
    };
    const auto manage=[&](int tab,const std::function<void(QDialog &,QWidget &)> &test) {
        bool seen=false;
        std::exception_ptr error;
        QTimer::singleShot(0,&browser,[&] {
            auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!dialog || dialog->objectName()!="mediaPresets") return;
            seen=true;
            try {
                auto &tabs=widget.operator()<QTabWidget>(*dialog,"presetKinds");
                check(tabs.count()==2 && tabs.currentIndex()==tab,"correct media tab opens");
                test(*dialog,*tabs.currentWidget());
            } catch (...) { error=std::current_exception(); if (dialog->isVisible()) dialog->done(QDialog::Rejected); }
        });
        entry->trigger();
        check(seen,"opened management from action");
        if (error) std::rethrow_exception(error);
    };
    const QString name="旅行归档";
    const auto activeVideo=product->settings.toJson();
    manage(0,[&](QDialog &dialog,QWidget &pane) {
        auto &pick=widget.operator()<QComboBox>(pane,"presetSaved");
        choose(pick,"旧视频预设");
        check(widget.operator()<QComboBox>(pane,"advancedEncoder").currentData()==old.encoder &&
              widget.operator()<QComboBox>(pane,"advancedSpeed").currentData()==old.encoderPreset &&
              widget.operator()<QComboBox>(pane,"advancedFps").currentData()==old.peakFps &&
              widget.operator()<QComboBox>(pane,"presetVideoResolution").currentData()==old.frameBox,
              "unavailable encoder settings are shown without fallback");
        widget.operator()<QLineEdit>(pane,"presetName").setText("旧参数副本");
        widget.operator()<QPushButton>(pane,"presetSave").click();
        check(media::readPresets(tools.workspace).value("旧参数副本").toObject()==old.toJson(),
              "preset settings make a lossless round trip");
        widget.operator()<QPushButton>(pane,"presetNew").click();
        choose(widget.operator()<QComboBox>(pane,"presetVideoResolution"),720);
        choose(widget.operator()<QComboBox>(pane,"advancedFps"),60);
        choose(widget.operator()<QComboBox>(pane,"presetVideoQualityLevel"),4);
        choose(widget.operator()<QComboBox>(pane,"presetVideoPhone"),int(media::Phone::Preserve));
        widget.operator()<QSpinBox>(pane,"advancedAudioKbps").setValue(160);
        widget.operator()<QLineEdit>(pane,"presetName").setText(name);
        check(dialog.grab().save(work+"/video-presets.png"),"capture video preset dialog");
        widget.operator()<QPushButton>(pane,"presetSave").click();
        check(pick.currentText()==name,"newly saved preset stays selected");
        check(product->settings.toJson()==activeVideo,"save alone does not apply");
        dialog.reject();
    });
    const auto video=media::Settings::fromJson(media::readPresets(tools.workspace).value(name).toObject());
    check(video && video->frameBox==720 && video->peakFps==60 && video->qualityLevel==4 &&
          video->audioKbps==160 && video->phone==media::Phone::Preserve,"saved full video settings");
    browser.enableConnections(lib,[&](auto mode){ return product->selectConnectionMode(mode); },ConnectionMode::Adb,false,
                              std::make_unique<VideoLibrary>(makeAdbCatalog(browser,"/storage/emulated/0",{})));
    browser.setMediaKind(MediaKind::Image);
    check(browser.mediaKind()==MediaKind::Image,"switch offline image page");
    check(entry->isVisible(),"manage presets stays in image menu");
    const auto activePhoto=product->photoFields->value().toJson();
    manage(1,[&](QDialog &dialog,QWidget &pane) {
        auto &format=widget.operator()<QComboBox>(pane,"presetPhotoFormat");
        auto &mode=widget.operator()<QComboBox>(pane,"presetPhotoMode");
        auto &quality=widget.operator()<QSpinBox>(pane,"presetPhotoQuality");
        choose(format,int(image::Format::WebP));
        check(mode.count()==2 && !quality.isVisible(),"WebP default lossless has no quality control");
        choose(mode,false);
        check(quality.isVisible(),"WebP lossy shows quality");
        quality.setValue(71);
        widget.operator()<QToolButton>(pane,"presetPhotoAdvanced").setChecked(true);
        auto &effort=widget.operator()<QComboBox>(pane,"presetPhotoEffort");
        check(effort.isVisible(),"advanced WebP shows the speed and size choice");
        choose(effort,int(image::PhotoEffort::Smaller));
        check(dialog.grab().save(work+"/webp-advanced.png"),"capture advanced WebP preset dialog");
        widget.operator()<QLineEdit>(pane,"presetName").setText("小份 WebP");
        widget.operator()<QPushButton>(pane,"presetSave").click();
        widget.operator()<QPushButton>(pane,"presetNew").click();
        choose(widget.operator()<QComboBox>(pane,"presetPhotoFormat"),int(image::Format::Jpeg));
        auto &jpegQuality=widget.operator()<QSpinBox>(pane,"presetPhotoQuality");
        auto &jpegMatte=widget.operator()<QComboBox>(pane,"presetPhotoMatte");
        check(widget.operator()<QComboBox>(pane,"presetPhotoMode").count()==1 && jpegMatte.isVisible(),
              "JPEG is lossy and can set transparency matte");
        jpegQuality.setValue(64);
        choose(jpegMatte,QVariant::fromValue(0xff000000u));
        widget.operator()<QToolButton>(pane,"presetPhotoAdvanced").setChecked(true);
        check(!widget.operator()<QComboBox>(pane,"presetPhotoEffort").isVisible(),"JPEG has no misleading effort control");
        choose(widget.operator()<QComboBox>(pane,"presetPhotoLongEdge"),1280);
        widget.operator()<QCheckBox>(pane,"presetPhotoStripCapture").setChecked(true);
        widget.operator()<QLineEdit>(pane,"presetName").setText(name);
        auto &tabs=widget.operator()<QTabWidget>(dialog,"presetKinds");
        answer(&dialog,false);
        tabs.setCurrentIndex(0);
        check(tabs.currentIndex()==1 && jpegQuality.value()==64,"cancel tab switch preserves draft");
        check(dialog.grab().save(work+"/photo-presets.png"),"capture photo preset dialog");
        widget.operator()<QPushButton>(pane,"presetSave").click();
        check(product->photoFields->value().toJson()==activePhoto,"photo save alone does not apply");
        widget.operator()<QPushButton>(pane,"presetApply").click();
    });
    check(product->photoFields->value().quality==64 && product->photoFields->value().matte==0xff000000u &&
          product->savedPhoto->currentText()==name,"apply supplies the actual image panel");

    // New Product instance loads both files without copying or migrating any workspace.
    product.reset();
    browser.hide();
    // The browser owns the product panels; construct a fresh browser below rather than installing a second set.
    QImage im(600,400,QImage::Format_RGBA8888);
    quint32 random=0x19817332u;
    for (int y=0;y<im.height();++y) for (int x=0;x<im.width();++x) {
        random=random*1664525u+1013904223u;
        im.setPixelColor(x,y,QColor((random>>24)&255,(random>>16)&255,(random>>8)&255,x<100?128:255));
    }
    QByteArray png;
    { QBuffer out(&png); check(out.open(QIODevice::WriteOnly) && im.save(&out,"PNG"),"transparent fixture"); }
    const QByteArray root="/storage/emulated/0";
    const FileObservation file{root,root+"/DCIM/alpha.png",quint64(png.size()),70,13,1714566896,"2024-05-01 12:00:00 +0000"};
    adb.payloads.insert(file.path,png);
    const auto clipPath=work+"/video.mp4";
    runFfmpeg(ffmpeg,{"-y","-hide_banner","-v","error","-f","lavfi","-i","testsrc2=s=640x360:r=30:d=1",
                      "-c:v","libx264","-pix_fmt","yuv420p",clipPath});
    QFile clip(clipPath);
    check(clip.open(QIODevice::ReadOnly),"read generated video");
    const auto bytes=clip.readAll();
    const FileObservation movie{root,root+"/DCIM/video.mp4",quint64(bytes.size()),70,14,1714566896,"2024-05-01 12:00:00 +0000"};
    adb.payloads.insert(movie.path,bytes);
    Browser next(paths);
    Product reopened(next,jobs,adb,tools,tools.workspace+"/prefs.json",codec,&writer);
    next.enableConnections(lib,[&](auto mode){ return reopened.selectConnectionMode(mode); },ConnectionMode::Adb,false,
                           std::make_unique<VideoLibrary>(makeAdbCatalog(next,root,{file,movie})));
    next.show();
    auto &reopenedVideo=widget.operator()<QComboBox>(next,"quickSavedPreset");
    choose(reopenedVideo,name);
    check(reopened.settings.toJson()==video->toJson(),
          "reopen and apply the saved video preset cleanly");
    choose(*reopened.savedPhoto,"小份 WebP");
    check(reopened.photoFields->value().format==image::Format::WebP &&
          !reopened.photoFields->value().lossless && reopened.photoFields->value().quality==71 &&
          reopened.photoFields->value().options.effort==image::PhotoEffort::Smaller,
          "WebP format, mode, effort and quality survive reopen");
    choose(*reopened.savedPhoto,name);

    // A cancelled overwrite and a commit blocked by an existing reader must both keep the previous JSON.
    entry=next.findChild<QAction *>("productManage");
    next.setMediaKind(MediaKind::Image);
    manage(1,[&](QDialog &dialog,QWidget &pane) {
        choose(widget.operator()<QComboBox>(pane,"presetSaved"),name);
        widget.operator()<QSpinBox>(pane,"presetPhotoQuality").setValue(52);
        auto &save=widget.operator()<QPushButton>(pane,"presetSave");
        answer(&dialog,false);
        save.click();
        const auto deny=CreateFileW(reinterpret_cast<LPCWSTR>(photoFile.utf16()),GENERIC_READ,FILE_SHARE_READ,
                                    nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        check(deny!=INVALID_HANDLE_VALUE,"lock photo preset against atomic replacement");
        answer(&dialog,true);
        save.click();
        CloseHandle(deny);
        check(widget.operator()<QLabel>(pane,"presetFeedback").text().contains("没能保存"),
              "write failure is reported without discarding the draft");
        answer(&dialog,true);
        dialog.reject();
    });
    check(!reopened.photoPresets.isEmpty() &&
          PhotoCompression::fromJson(reopened.photoPresets.value(name).toObject())->quality==64 &&
          media::readPresets(tools.workspace).value(name).toObject()==video->toJson(),
          "cancel and failed write preserve both preset files");

    // Exercise the same saved JPEG rule through real image trial and a frozen computer draft.
    next.readService().devices={adb.device};
    emit next.readService().changed();
    check(until([&]{ return !next.scanning() && !jobs.checking() && next.videoLibrary()->fileCount(MediaKind::Image)==1; },15000),
          "isolated ADB catalog ready");
    next.setMediaKind(MediaKind::Image);
    Gallery::View view;
    view.page=Gallery::Page::Folder; view.directory=root+"/DCIM";
    next.gallery->restoreView(view);
    check(until([&]{ return !next.catalog()->updating() && next.catalog()->rowCount()==1; }),"show transparent PNG");
    next.gallery->videoView()->selectionModel()->setCurrentIndex(next.catalog()->index(0,0),QItemSelectionModel::ClearAndSelect);
    next.focusVideo();
    next.syncSelection();
    reopened.startImageTrial();
    bool unexpectedColor=false;
    QTimer colorWatch;
    QObject::connect(&colorWatch,&QTimer::timeout,&next,[&] {
        if (auto *ask=qobject_cast<QColorDialog *>(QApplication::activeModalWidget())) {
            unexpectedColor=true;
            ask->reject();
        }
    });
    colorWatch.start(10);
    const bool confirmation=until([&]{ return (reopened.imageTrial && reopened.imageTrial->activePrompt()) || unexpectedColor; });
    colorWatch.stop();
    check(confirmation && reopened.imageTrial && reopened.imageTrial->activePrompt() && !unexpectedColor,
          "saved matte avoids a second choice but not the loss confirmation");
    reopened.imageTrial->activePrompt()->button(QMessageBox::Yes)->click();
    check(until([&]{ return reopened.imageTrial && reopened.imageTrial->hasVerifiedOutput(); },15000),"verified JPEG trial completes");
    const auto trialPlan=reopened.imageTrial->verifiedPlan();
    check(trialPlan.value("jpegQuality").toInt()==64,"trial uses exact quality");
    check(trialPlan.value("matte").toInteger()==0xff000000u,"trial uses saved black matte");
    check(trialPlan.value("ruleVersion")==3 && trialPlan.value("longEdge")==1280 &&
          trialPlan.value("stripCapture").toBool(),"trial freezes both computer-only choices");
    reopened.imageTrial->reject();
    check(until([&]{ return reopened.imageTrial.isNull(); }),"close verified trial before adding");
    bool reviewed=false;
    QTimer timer;
    QObject::connect(&timer,&QTimer::timeout,&next,[&] {
        auto *dlg=qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dlg || dlg->objectName()!="productPhotoBatch") return;
        timer.stop();
        reviewed=dlg->findChild<QComboBox *>("photoItemMatte")->currentData().toUInt()==0xff000000u;
        dlg->findChild<QPushButton *>("confirmPhotoBatch")->click();
    });
    reopened.photoIndividual->setChecked(true);
    timer.start(15);
    reopened.enqueuePhotos(queue::OutputMode::Computer);
    timer.stop();
    reopened.photoIndividual->setChecked(false);
    check(reviewed && jobs.draftCount()==1,"entry review and draft created cleanly");
    {
        const auto draft=jobs.jobs().last();
        const auto reopenedRoot=tools.workspace+"/readback-queue";
        check(QDir().mkpath(reopenedRoot) && QFile::copy(jobs.workspace()+"/queue.sqlite",reopenedRoot+"/queue.sqlite"),
              "copy committed SQLite fixture without sharing the active queue lock");
        queue::Store readback(reopenedRoot);
        const auto rows=readback.load();
        check(rows.size()==1 && rows.front().plan==draft.plan &&
              draft.plan.value("ruleVersion")==3 && draft.plan.value("longEdge")==1280 &&
              draft.plan.value("stripCapture").toBool(),"real SQLite retains advanced flags");
        // B06: advanced photo options (longEdge/stripCapture) are now allowed on PhoneCopy!
        check(jobs.destinationIssue(draft,queue::OutputMode::PhoneCopy).isEmpty(),"B06: advanced plan allowed for PhoneCopy");
    }
    choose(*reopened.savedPhoto,"小份 WebP");
    check(jobs.jobs().last().plan.value("longEdge")==1280 && !jobs.busy(),"switching preset leaves the existing draft frozen");
    next.setMediaKind(MediaKind::Video);
    next.gallery->restoreView(view);
    check(until([&]{ return !next.catalog()->updating() && next.catalog()->rowCount()==1; }),"show video fixture");
    next.gallery->videoView()->selectionModel()->setCurrentIndex(next.catalog()->index(0,0),QItemSelectionModel::ClearAndSelect);
    next.focusVideo();
    next.syncSelection();
    jobs.caps={{"libx264","CPU","simulated detection result",true,false}};
    reopened.refreshSettings();
    reopened.startTrial();
    check(until([&]{ return reopened.videoTrial->widget() && reopened.videoTrial->widget()->findChild<QComboBox *>("quickResolution") &&
                            !media::trialDeskBusy(reopened.videoTrial->widget()); },12000),"video opens the real trial desk");
    check(widget.operator()<QComboBox>(*reopened.videoTrial->widget(),"quickResolution").currentData()==720 &&
          widget.operator()<QComboBox>(*reopened.videoTrial->widget(),"quickFps").currentData()==60 &&
          widget.operator()<QComboBox>(*reopened.videoTrial->widget(),"quickQuality").currentData()==4,
          "video trial receives the named video settings");
    reopened.videoTrial->closeWindow();
    check(until([&]{ return !reopened.videoTrial->active(); }),"close video trial");
    reopened.enqueue(queue::OutputMode::Computer);
    check(jobs.draftCount()==2 && jobs.jobs().last().settings.frameBox==720 &&
          jobs.jobs().last().settings.peakFps==60 && jobs.jobs().last().settings.audioKbps==160 &&
          jobs.jobs().last().settings.validation==media::Validation::Quick && !jobs.busy(),
          "video queue freezes the preset but keeps the default quick validation");
    choose(reopenedVideo,"旧视频预设");
    check(jobs.jobs().last().settings.frameBox==720,"changing video preset also leaves existing drafts frozen");
    check(adb.freezeStarts==0,"no phone write authorization or source directory binding used");
    std::puts("s07_ui_preset-editor: PASS");
}

static void testModalAndExclusion(const QString &work, const QString &ffmpeg, const QString &ffprobe, const QString &fakeMedia) {
    // 1A. phoneshrink::confirm() heap ownership: destroying parent inside exec() must NOT double-free and must return false.
    {
        QPointer<QDialog> parent(new QDialog);
        parent->show();
        QTimer::singleShot(15, parent.data(), [parent] { if (parent) parent->deleteLater(); });
        const bool approved = phoneshrink::confirm(parent.data(), "测试", "父窗口将销毁", "批准");
        check(!approved && parent.isNull(), "phoneshrink::confirm returns false and does not double-free when parent dies");
    }

    const auto paths = isolatedPaths(work + "/modal", ffmpeg, ffprobe, fakeMedia);
    const auto tools = isolatedTools(paths);
    const QByteArray root = "/storage/emulated/0";
    const auto png16Bytes = makeRgbaPngBytes(64, 48, true);
    const auto pngAlphaBytes = makeRgbaPngBytes(64, 48, false);
    const auto jpegBytes = makeJpegBytes(96, 72);
    const auto videoPath = work + "/modal/sample.mp4";
    runFfmpeg(ffmpeg, {"-y", "-hide_banner", "-v", "error", "-f", "lavfi", "-i", "color=c=blue:s=320x180:d=1",
                       "-c:v", "libx264", "-pix_fmt", "yuv420p", videoPath});
    QFile vf(videoPath);
    check(vf.open(QIODevice::ReadOnly), "read sample video");
    const auto videoBytes = vf.readAll();

    const FileObservation fPng16{root, root + "/DCIM/p16.png", quint64(png16Bytes.size()), 70, 10, 1714566896, "2024-05-01 12:00:00 +0000"};
    const FileObservation fAlpha{root, root + "/DCIM/alpha.png", quint64(pngAlphaBytes.size()), 70, 11, 1714566896, "2024-05-01 12:00:00 +0000"};
    const FileObservation fJpeg{root, root + "/DCIM/pic.jpg", quint64(jpegBytes.size()), 70, 12, 1714566896, "2024-05-01 12:00:00 +0000"};
    const FileObservation fVid{root, root + "/DCIM/clip.mp4", quint64(videoBytes.size()), 70, 13, 1714566896, "2024-05-01 12:00:00 +0000"};

    ControlledAdbSource adbSrc;
    adbSrc.payloads.insert(fPng16.path, png16Bytes);
    adbSrc.payloads.insert(fAlpha.path, pngAlphaBytes);
    adbSrc.payloads.insert(fJpeg.path, jpegBytes);
    adbSrc.payloads.insert(fVid.path, videoBytes);

    mtp::Library mtpLib(nullptr, [] { return std::make_unique<NullMtpDriver>(); });
    mtp::TransactionWriter writer(mtpLib, false);
    const auto codec = std::make_shared<CountingImageCodec>();
    queue::Queue jobs(tools.workspace + "/queue", tools, adbSrc, codec, &mtpLib, &writer);
    Browser browser(paths);
    Product product(browser, jobs, adbSrc, tools, tools.workspace + "/prefs.json", codec, &writer);
    browser.enableConnections(mtpLib, [&](auto m) { return product.selectConnectionMode(m); }, ConnectionMode::Adb, false,
                              std::make_unique<VideoLibrary>(makeAdbCatalog(browser, root, {fPng16, fAlpha, fJpeg, fVid})));
    browser.show();
    browser.readService().devices = {adbSrc.device};
    emit browser.readService().changed();
    check(until([&] { return !browser.scanning() && !jobs.checking() && browser.videoLibrary()->fileCount(MediaKind::Image) == 3; }, 15000),
          "ADB fixture catalog ready");
    jobs.caps = {{"libx264", "CPU", "fixture", true, false}};
    product.refreshSettings();

    const auto openFolder = [&](MediaKind kind) {
        browser.setMediaKind(kind);
        Gallery::View v;
        v.page = Gallery::Page::Folder;
        v.directory = root + "/DCIM";
        browser.gallery->restoreView(v);
        check(until([&] { return !browser.catalog()->updating() && browser.catalog()->rowCount() > 0; }), "open DCIM");
    };
    const auto focusFile = [&](const QString &title) {
        auto *grid = browser.gallery->videoView();
        auto &m = *browser.catalog();
        for (int r = 0; r < m.rowCount(); ++r) {
            if (m.entry(m.idAt(r)).title == title) {
                grid->selectionModel()->setCurrentIndex(m.index(r, 0), QItemSelectionModel::ClearAndSelect);
                browser.focusVideo();
                browser.syncSelection();
                return;
            }
        }
        check(false, "file not found in DCIM");
    };

    // 1B. Async acceptPhotoLoss: parent imageTrial closes/disconnects while confirmation box is open.
    openFolder(MediaKind::Image);
    focusFile("p16.png");
    product.photoFields->format->setCurrentIndex(product.photoFields->format->findData(int(image::Format::WebP)));
    product.photoFields->mode->setCurrentIndex(product.photoFields->mode->findData(false));
    codec->compressCalls = 0;
    product.startImageTrial();
    check(until([&] { return product.imageTrial && product.imageTrial->activePrompt() && product.imageTrial->activePrompt()->isVisible(); }),
          "async loss confirmation opened");
    check(product.imageTrial->prompting() && qobject_cast<QMessageBox *>(QApplication::activeModalWidget()) == product.imageTrial->activePrompt(),
          "async loss confirmation is modal and sets prompting");
    const QPointer<QDialog> oldTrial = product.imageTrial;
    const QPointer<QMessageBox> oldPrompt = product.imageTrial->activePrompt();
    product.imageTrial->reject();
    check(until([&] { return oldTrial.isNull() && oldPrompt.isNull(); }),
          "parent imageTrial & async confirm destroyed safely without double-free");
    until([] { return false; }, 120);
    check(codec->compressCalls == 0, "no compression started after parent closed mid-confirmation");

    // 1C. User cancels async acceptPhotoLoss -> clean status, no compression, reusable for next trial.
    product.startImageTrial();
    check(until([&] { return product.imageTrial && product.imageTrial->activePrompt() && product.imageTrial->activePrompt()->isVisible(); }),
          "second async loss confirmation opened");
    product.imageTrial->activePrompt()->button(QMessageBox::No)->click();
    check(until([&] {
        return product.imageTrial && !product.imageTrial->prompting() &&
               product.imageTrial->findChild<QLabel *>("imageTrialStatus")->text().contains("未确认属性变化");
    }), "cancelling async confirmation settles cleanly");
    check(codec->compressCalls == 0, "no compression after user cancels confirmation");
    product.imageTrial->reject();
    check(until([&] { return product.imageTrial.isNull(); }), "close cancelled image trial");

    // 1D. Chinese matte color picker dialog (transparent PNG -> JPEG): cancel AND parent-disappear cleanup (F6-P1-D3).
    focusFile("alpha.png");
    product.photoFields->format->setCurrentIndex(product.photoFields->format->findData(int(image::Format::Jpeg)));
    codec->compressCalls = 0;
    {
        bool sawColor = false, chineseButtons = false;
        QTimer closer;
        QObject::connect(&closer, &QTimer::timeout, &browser, [&] {
            if (auto *cd = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                cd && cd->objectName() == "imageMatteColorDialog") {
                sawColor = true;
                auto *okBtn = cd->findChild<QPushButton *>("matteAccept");
                auto *cancelBtn = cd->findChild<QPushButton *>("matteCancel");
                chineseButtons = okBtn && okBtn->text() == QStringLiteral("确定") &&
                                 cancelBtn && cancelBtn->text() == QStringLiteral("取消");
                closer.stop(); cd->reject();
            }
        });
        closer.start(15);
        product.startImageTrial();
        check(until([&] {
            return sawColor && chineseButtons && product.imageTrial && !product.imageTrial->prompting() &&
                   product.imageTrial->findChild<QLabel *>("imageTrialStatus")->text().contains("未选择底色");
        }), "F6-P1-D3: Chinese matte color dialog cancel settles cleanly with Chinese buttons");
        closer.stop();
        check(codec->compressCalls == 0, "no compression after matte color dialog cancel");
        product.imageTrial->reject();
        check(until([&] { return product.imageTrial.isNull(); }), "close after color cancel");
    }
    {
        bool closedParent = false;
        QPointer<QDialog> dyingTrial;
        QTimer killer;
        QObject::connect(&killer, &QTimer::timeout, &browser, [&] {
            if (auto *cd = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                cd && cd->objectName() == "imageMatteColorDialog" && product.imageTrial && !closedParent) {
                closedParent = true; dyingTrial = product.imageTrial; killer.stop(); product.imageTrial->reject();
            }
        });
        killer.start(15);
        product.startImageTrial();
        check(until([&] { return closedParent && dyingTrial.isNull(); }),
              "matte color dialog handles parent deletion cleanly without crash");
        killer.stop();
        until([] { return false; }, 120);
        check(codec->compressCalls == 0 && !product.transferBusy(), "no compression or leaked state after color parent death");
    }

    // 1E. Verified image trial direct offline save still works after disconnect!
    focusFile("pic.jpg");
    product.photoFields->format->setCurrentIndex(product.photoFields->format->findData(int(image::Format::Unknown)));
    product.startImageTrial();
    check(until([&] {
        return product.imageTrial && product.imageTrial->findChild<QPushButton *>("imageTrialSave")->isVisible();
    }, 12000), "verified image trial ready");
    adbSrc.online = false;
    browser.readService().devices.clear();
    emit browser.readService().changed();
    check(until([&] {
        return product.imageTrial && product.imageTrial->findChild<QLabel *>("imageTrialLocalNotice")->isVisible();
    }), "verified image trial survives disconnect");
    const auto offlineSaveTarget = work + "/modal/offline-trial.jpg";
    QTimer::singleShot(30, product.imageTrial, [&] {
        if (auto *dlg = QApplication::activeModalWidget(); dlg && dlg->objectName() == "mediaPicker") {
            dlg->findChild<QLineEdit *>("pickerPath")->setText(offlineSaveTarget);
            dlg->findChild<QPushButton *>("pickerAccept")->click();
        }
    });
    product.imageTrial->findChild<QPushButton *>("imageTrialSave")->click();
    check(until([&] { return QFileInfo::exists(offlineSaveTarget); }, 5000),
          "verified image trial direct save succeeds offline without enqueuing");
    product.imageTrial->reject();
    check(until([&] { return product.imageTrial.isNull(); }), "close verified image trial");

    // Reconnect phone for B06 zero-USB-pull enqueue & trial mutual exclusion checks.
    adbSrc.online = true;
    browser.readService().devices = {adbSrc.device};
    emit browser.readService().changed();
    check(until([&] { return !browser.scanning() && browser.videoLibrary()->fileCount(MediaKind::Image) == 3; }, 12000),
          "reconnected ADB for mutual exclusion tests");
    openFolder(MediaKind::Image);
    focusFile("pic.jpg");

    {
        adbSrc.pullStarts = 0;
        product.enqueuePhotos(queue::OutputMode::Computer);
        check(adbSrc.pullStarts == 0 && jobs.draftCount() == 1,
              "B06: photo enqueue performs zero USB pulls before starting the queue");
        jobs.clearDrafts();
        product.window.hide();

        adbSrc.holdPull = true;
        adbSrc.pullStarts = 0;
        adbSrc.pullStops = 0;
        product.startImageTrial();
        check(until([&] { return product.transferBusy() && adbSrc.heldPullDone; }),
              "image trial pull claims USB transfer");
        QTimer::singleShot(0, &browser, [] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) box->accept();
        });
        check(!product.selectConnectionMode(ConnectionMode::Mtp),
              "selectConnectionMode blocked while image trial is pulling");
        const int startsBefore = adbSrc.pullStarts;
        product.startTrial();
        check(!product.videoTrial->active() && adbSrc.pullStarts == startsBefore,
              "video trial blocked while image trial is pulling");
        product.imageTrial->reject();
        check(until([&] { return product.imageTrial.isNull() && !product.transferBusy() && !browser.trialPriority; }),
              "cancelling image trial releases USB priority cleanly");

        adbSrc.holdPull = false;
        openFolder(MediaKind::Video);
        focusFile("clip.mp4");
        product.startTrial();
        check(until([&] {
            return product.videoTrial->widget() && product.videoTrial->widget()->objectName() == "productTrial" &&
                   product.videoTrial->widget()->findChild<QPushButton *>("trialRun")->isEnabled();
        }, 12000), "new video trial starts cleanly after image trial cancel");
        product.videoTrial->closeWindow();
        check(until([&] { return !product.videoTrial->active() && !product.transferBusy(); }), "close new video trial");
    }

    std::printf("s07_ui_modal-exclusion: PASS\n");
}

// =========================================================================
// Case 2: Selection/confirmations/icons/64MiB/reviewPlayer + MTP list + E2E Review->SaveInstead & S06 UI
// =========================================================================
class ControlledMtpDriver final : public mtp::Driver {
public:
    MtpDeviceRef devA{{"s07-a", "USB-S07-A", "Phone A"}, "sess-a", Connection::Ready};
    MtpDeviceRef devB{{"s07-b", "USB-S07-B", "Phone B"}, "sess-b", Connection::Ready};
    std::atomic_bool showB{false};
    std::atomic_int unavailableProblem{0};
    std::atomic_bool holdScanFolder{false};
    std::atomic_bool scanFolderEntered{false};
    QSemaphore releaseScanFolder;
    std::atomic_bool holdLocate{false};
    std::atomic_bool locateEntered{false};
    QSemaphore releaseLocate;
    std::atomic_int scanFolderCalls{0};
    std::atomic_int locateCalls{0};

    std::mutex mu;
    QVector<mtp::Entry> folderEntriesA;
    QVector<mtp::Entry> folderEntriesB;

    ControlledMtpDriver() {
        folderEntriesA = {
            {"v1", "dcim", "volA", mtp::EntryType::Video, {{"vpA", "fpA", "puid-v1", {}}, "a1.mp4", "t1", "mp4", 1000}, {}},
            {"v2", "dcim", "volA", mtp::EntryType::Video, {{"vpA", "fpA", "puid-v2", {}}, "a2.mp4", "t2", "mp4", 2000}, {}}
        };
        folderEntriesB = {
            {"b1", "dcimB", "volB", mtp::EntryType::Video, {{"vpB", "fpB", "puid-b1", {}}, "b1.mp4", "t1", "mp4", 5000}, {}}
        };
    }
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override {
        return showB ? QVector<MtpDeviceRef>{devA, devB} : QVector<MtpDeviceRef>{devA};
    }
    mtp::Inventory probeInventory(const mtp::Ticket &) override {
        return {inventory({}), {.unavailable = unavailableProblem.load()}};
    }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &dev, const mtp::Ticket &, const std::function<void(mtp::Batch)> &send) override {
        std::lock_guard g(mu);
        if (dev == devA) {
            QVector<mtp::Entry> out{{"dcim", "volA", "volA", mtp::EntryType::Directory,
                {{"vpA", "vpA", "fpA", {}}, "DCIM", {}, {}, 0}, {}}};
            out += folderEntriesA;
            send({{{"volA", "vpA", "Internal A", mtp::Storage::Internal, {}, {}}}, std::move(out)});
        } else {
            QVector<mtp::Entry> out{{"dcimB", "volB", "volB", mtp::EntryType::Directory,
                {{"vpB", "vpB", "fpB", {}}, "DCIM", {}, {}, 0}, {}}};
            out += folderEntriesB;
            send({{{"volB", "vpB", "Internal B", mtp::Storage::Internal, {}, {}}}, std::move(out)});
        }
        return {};
    }
    mtp::Status scanFolder(const MtpDeviceRef &dev, const mtp::Folder &, const mtp::Ticket &t, QVector<mtp::Entry> &entries) override {
        ++scanFolderCalls;
        if (holdScanFolder) {
            scanFolderEntered = true;
            while (!*t && !releaseScanFolder.tryAcquire(1, 15)) {}
            if (*t) return {mtp::Code::Cancelled, "cancelled"};
        }
        std::lock_guard g(mu);
        entries = (dev == devA) ? folderEntriesA : folderEntriesB;
        return {};
    }
    mtp::Entry locateEdited(const MtpOrigin &origin, const mtp::Ticket &t) override {
        ++locateCalls;
        if (holdLocate) {
            locateEntered = true;
            while (!*t && !releaseLocate.tryAcquire(1, 15)) {}
            if (*t) throw mtp::Failure{{mtp::Code::Cancelled, "cancelled"}};
        }
        const QString id = origin.file.object.wpdPuid == "puid-v1" ? "v1" : "v2";
        const QString parent = origin.device == devA ? "dcim" : "dcimB";
        const QString vol = origin.device == devA ? "volA" : "volB";
        return {id, parent, vol, mtp::EntryType::Video, origin.file, {}};
    }
    MtpSnapshot identify(const MtpDeviceRef &, const mtp::Entry &r, const mtp::Ticket &) override {
        auto s = r.view; s.object.nativePuid = QByteArray(16, 'n'); return s;
    }
    MtpSnapshot rebind(const MtpOrigin &, const mtp::Ticket &) override { return {}; }
    void stream(const MtpDeviceRef &, const mtp::Entry *, const MtpSnapshot *, const mtp::Ticket &, const mtp::Chunk &) override {}
    QByteArray thumbnail(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return {}; }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &, const mtp::Ticket &) override { return {}; }
};

static void testUiStateAndMtp(const QString &work, const QString &ffmpeg, const QString &ffprobe, const QString &fakeMedia) {
    const auto paths = isolatedPaths(work + "/ui", ffmpeg, ffprobe, fakeMedia);
    const auto tools = isolatedTools(paths);
    const QByteArray root = "/storage/emulated/0";
    const auto jpegBytes = makeJpegBytes(96, 72);
    const auto gifBytes = tinyGifBytes();
    const auto vidPath = work + "/ui/clip.mov";
    runFfmpeg(ffmpeg, {"-y", "-hide_banner", "-v", "error", "-f", "lavfi", "-i", "color=c=green:s=320x180:d=1",
                       "-c:v", "libx264", "-pix_fmt", "yuv420p", vidPath});
    QFile vf(vidPath);
    check(vf.open(QIODevice::ReadOnly), "read clip.mov");
    const auto movBytes = vf.readAll();

    const FileObservation fMp4{root, root + "/DCIM/clip.mp4", quint64(movBytes.size()), 70, 20, 1714566896, "2024-05-01 12:00:00 +0000"};
    const FileObservation fMov{root, root + "/DCIM/camera.mov", quint64(movBytes.size()), 70, 21, 1714566896, "2024-05-01 12:00:00 +0000"};
    const FileObservation fJpg{root, root + "/DCIM/photo.jpg", quint64(jpegBytes.size()), 70, 22, 1714566896, "2024-05-01 12:00:00 +0000"};
    const FileObservation fGif{root, root + "/DCIM/anim.gif", quint64(gifBytes.size()), 70, 23, 1714566896, "2024-05-01 12:00:00 +0000"};

    ControlledAdbSource adbSrc;
    adbSrc.payloads.insert(fMp4.path, movBytes);
    adbSrc.payloads.insert(fMov.path, movBytes);
    adbSrc.payloads.insert(fJpg.path, jpegBytes);
    adbSrc.payloads.insert(fGif.path, gifBytes);

    ControlledMtpDriver *driverPtr = nullptr;
    mtp::Library mtpLib(nullptr, [&] {
        auto d = std::make_unique<ControlledMtpDriver>();
        driverPtr = d.get();
        return d;
    });
    mtp::TransactionWriter writer(mtpLib, false);
    const auto codec = std::make_shared<queue::LocalImageProcessor>();
    queue::Queue jobs(tools.workspace + "/queue", tools, adbSrc, codec, &mtpLib, &writer);
    Browser browser(paths);
    Product product(browser, jobs, adbSrc, tools, tools.workspace + "/prefs.json", codec, &writer);
    browser.enableConnections(mtpLib, [&](auto m) { return product.selectConnectionMode(m); }, {}, false,
                              std::make_unique<VideoLibrary>(makeAdbCatalog(browser, root, {fMp4, fMov, fJpg, fGif})));
    browser.mtpInventoryTimer.stop();
    browser.show();

    // 3D. Connect icon starts non-null on unconnected landing card ("先选择连接方式"),
    // updates to warning on ADB offline/conflict, resets to Phone on healthy MTP, and warns on MTP error!
    check(!browser.connectIcon->pixmap().isNull() &&
          browser.connectIcon->property("glyph").toInt() == int(appearance::Glyph::Phone) + 1,
          "connectIcon shows Phone glyph on initial unconnected screen");
    check(!browser.findChild<QPushButton *>("mediaVideo")->isEnabled() &&
          !browser.findChild<QPushButton *>("mediaImage")->isEnabled(),
          "F4: welcome screen disables video/image mode switch before connection mode is chosen");

    // Switch to ADB:
    browser.selectConnection(ConnectionMode::Adb, false);
    DeviceRef offlineDev = adbSrc.device;
    offlineDev.state = Connection::Offline;
    browser.readService().devices = {offlineDev};
    emit browser.readService().changed();
    check(until([&] { return browser.connectIcon->property("glyph").toInt() == int(appearance::Glyph::Warning) + 1; }),
          "connectIcon switches to Warning on ADB offline");

    // Switch to healthy MTP (without auto-start yet -> unconnected healthy MTP):
    browser.selectConnection(ConnectionMode::Mtp, false);
    check(browser.connectIcon->property("glyph").toInt() == int(appearance::Glyph::Phone) + 1 &&
          !browser.connectIcon->pixmap().isNull(),
          "switching from ADB warning to healthy MTP clears stale warning icon");
    // Trigger MTP inventory problem -> switches to Warning:
    browser.startMtpConnection();
    check(until([&] { return driverPtr && browser.mtpBrowse->live() && !browser.mtpBrowse->busy() && !browser.mtpInventory; }),
          "MTP device A scanned");
    browser.mtpBrowse->clear();
    driverPtr->unavailableProblem = 1;
    browser.refreshMtpDevices();
    check(until([&] { return !browser.mtpInventory && browser.connectIcon->property("glyph").toInt() == int(appearance::Glyph::Warning) + 1; }),
          "connectIcon switches to Warning on MTP inventory problem");
    driverPtr->unavailableProblem = 0;

    // 4. Controlled MTP list fixture: refresh, cancel, edited() during refresh, refresh after edited(),
    // consecutive edited() without byte underflow, and device switch!
    {
        browser.scanMtp(driverPtr->devA);
        check(until([&] { return browser.mtpBrowse->live() && !browser.mtpBrowse->busy(); }), "MTP devA ready");
        Gallery::View v;
        v.page = Gallery::Page::Folder;
        v.directory = "dcim";
        browser.gallery->restoreView(v);
        auto &m = *browser.catalog();
        check(until([&] { return !m.updating() && m.rowCount() == 2; }), "MTP dcim has 2 videos");
        auto *grid = browser.gallery->videoView();
        // Select v1 and check selection survives same-folder refresh!
        int v1Row = -1;
        for (int r = 0; r < m.rowCount(); ++r) if (m.entry(m.idAt(r)).title == "a1.mp4") v1Row = r;
        check(v1Row >= 0, "find a1.mp4");
        grid->selectionModel()->setCurrentIndex(m.index(v1Row, 0), QItemSelectionModel::ClearAndSelect);
        browser.syncSelection();
        check(browser.selectedIds().size() == 1 && browser.mtpBrowse->groups[0]["dcim"].bytes == 3000, "initial group bytes 3000");

        // 4A. Same-folder refresh adding v3 (4000 B) and resizing v2 (2000 -> 2500 B), preserving v1 selection.
        {
            std::lock_guard g(driverPtr->mu);
            driverPtr->folderEntriesA[1].view.bytes = 2500;
            driverPtr->folderEntriesA.push_back({"v3", "dcim", "volA", mtp::EntryType::Video,
                {{"vpA", "fpA", "puid-v3", {}}, "a3.mp4", "t3", "mp4", 4000}, {}});
        }
        bool doneA = false;
        check(browser.mtpBrowse->refreshFolder("dcim", [&](mtp::Status s) { doneA = s.ok(); }), "refreshFolder A");
        check(until([&] { return doneA && !m.updating() && m.rowCount() == 3; }), "refreshFolder added v3");
        check(browser.mtpBrowse->groups[0]["dcim"].items == 3 && browser.mtpBrowse->groups[0]["dcim"].bytes == 7500 &&
              browser.selectedIds().size() == 1 && m.entry(browser.selectedIds().front()).title == "a1.mp4",
              "refreshFolder updated items/bytes accurately and preserved selection on a1.mp4");

        // 4B. Cancelled same-folder refresh preserves list, bytes & selection; follow-up refresh works.
        driverPtr->holdScanFolder = true;
        driverPtr->scanFolderEntered = false;
        mtp::Status cancelStatus;
        bool cancelDone = false;
        check(browser.mtpBrowse->refreshFolder("dcim", [&](mtp::Status s) { cancelStatus = s; cancelDone = true; }), "start held refresh");
        check(until([&] { return driverPtr->scanFolderEntered.load(); }), "scanFolder entered");
        browser.mtpBrowse->stopScan();
        check(until([&] { return cancelDone; }), "cancelled refresh completed");
        driverPtr->holdScanFolder = false;
        check(cancelStatus.code == mtp::Code::Cancelled && m.rowCount() == 3 &&
              browser.mtpBrowse->groups[0]["dcim"].bytes == 7500 &&
              browser.selectedIds().size() == 1, "cancelled refresh kept original rows, bytes and selection");

        // 4C. edited() during active same-folder refresh cancels folderIndexing; post-edit bytes exact.
        driverPtr->holdScanFolder = true;
        driverPtr->scanFolderEntered = false;
        bool editedCancelledRefresh = false;
        check(browser.mtpBrowse->refreshFolder("dcim", [&](mtp::Status s) { editedCancelledRefresh = s.code == mtp::Code::Cancelled; }),
              "start refresh to be interrupted by edit");
        check(until([&] { return driverPtr->scanFolderEntered.load(); }), "held refresh entered");
        auto before1 = driverPtr->folderEntriesA[0].view;
        auto after1 = before1;
        after1.bytes = 600;
        {
            std::lock_guard g(driverPtr->mu);
            driverPtr->folderEntriesA[0].view.bytes = 600;
        }
        browser.mtpBrowse->edited(MediaKind::Video, driverPtr->devA, before1, after1);
        check(until([&] { return editedCancelledRefresh && !browser.mtpBrowse->updating.contains(QByteArray("dcim\0v1", 7)); }),
              "edited() cancelled in-flight folder refresh and applied updated bytes");
        driverPtr->holdScanFolder = false;
        check(browser.mtpBrowse->groups[0]["dcim"].items == 3 && browser.mtpBrowse->groups[0]["dcim"].bytes == 7100,
              "group bytes accurately updated to 600+2500+4000=7100");

        // 4D. Consecutive edited() while first locateEdited is in flight + refreshFolder queued after ->
        // ZERO unsigned underflow, ZERO duplicate cards!
        driverPtr->holdLocate = true;
        driverPtr->locateEntered = false;
        auto before2 = after1;
        before2.object.nativeParentPuid = QByteArray(16, 'p');
        auto mid2 = after1; mid2.bytes = 400;
        auto final2 = after1; final2.bytes = 200;
        {
            std::lock_guard g(driverPtr->mu);
            driverPtr->folderEntriesA[0].view.bytes = 200;
        }
        browser.mtpBrowse->edited(MediaKind::Video, driverPtr->devA, before2, mid2);
        check(until([&] { return driverPtr->locateEntered.load(); }), "first locateEdited entered");
        browser.mtpBrowse->edited(MediaKind::Video, driverPtr->devA, before2, final2);
        bool postEditRefresh = false;
        check(browser.mtpBrowse->refreshFolder("dcim", [&](mtp::Status s) { postEditRefresh = s.ok(); }),
              "queue refreshFolder after consecutive edits");
        driverPtr->holdLocate = false;
        driverPtr->releaseLocate.release(4);
        check(until([&] { return postEditRefresh && !m.updating() && browser.mtpBrowse->updating.isEmpty(); }),
              "consecutive edits + queued refreshFolder settled");
        check(m.rowCount() == 3 && browser.mtpBrowse->groups[0]["dcim"].items == 3 &&
              browser.mtpBrowse->groups[0]["dcim"].bytes == 6700,
              "no underflow and no duplicate cards after consecutive edits + refresh (200+2500+4000=6700)");

        // 4E. Device switch while refreshFolder & locateEdited are in flight -> zero contamination of devB!
        driverPtr->showB = true;
        browser.refreshMtpDevices();
        check(until([&] { return !browser.mtpInventory && mtpLib.devices().size() == 2; }), "devB discovered");
        driverPtr->holdScanFolder = true;
        driverPtr->scanFolderEntered = false;
        check(browser.mtpBrowse->refreshFolder("dcim", [](mtp::Status) {}), "start devA refresh before switch");
        check(until([&] { return driverPtr->scanFolderEntered.load(); }), "devA refresh entered");
        browser.scanMtp(driverPtr->devB);
        driverPtr->holdScanFolder = false;
        driverPtr->releaseScanFolder.release(4);
        check(until([&] { return browser.mtpDevice() == driverPtr->devB && !browser.mtpBrowse->busy(); }),
              "switched cleanly to devB");
        Gallery::View vb; vb.page = Gallery::Page::Folder; vb.directory = "dcimB";
        browser.gallery->restoreView(vb);
        check(until([&] { return !m.updating() && m.rowCount() == 1; }), "devB has only b1.mp4");
        check(browser.mtpBrowse->groups[0].size() == 1 && browser.mtpBrowse->groups[0]["dcimB"].bytes == 5000 &&
              m.entry(m.idAt(0)).title == "b1.mp4",
              "devA late callbacks did not contaminate devB list or bytes");
    }

    // Switch back to ADB for 3A, 3B, 3C, 3E tests.
    browser.selectConnection(ConnectionMode::Adb, false);
    browser.readService().devices = {adbSrc.device};
    emit browser.readService().changed();
    check(until([&] { return !browser.scanning() && browser.videoLibrary()->fileCount(MediaKind::Video) == 2; }, 12000),
          "ADB ready for selection & confirmation tests");

    // 3E. Image preview tooltip reflects actual 64 MiB limit (NOT old 24 MiB).
    browser.setMediaKind(MediaKind::Image);
    check(browser.read->toolTip().contains("64 MiB") && !browser.read->toolTip().contains("24 MiB"),
          "image preview tooltip uses actual 64 MiB limit");

    // 3B. Mixed PhoneCopy photo selection accurately lists excluded GIF and reports 1 excluded!
    {
        Gallery::View vi; vi.page = Gallery::Page::Folder; vi.directory = root + "/DCIM";
        browser.gallery->restoreView(vi);
        check(until([&] { return !browser.catalog()->updating() && browser.catalog()->rowCount() == 2; }), "2 ADB images visible");
        browser.selectMedia->click(); // select photo.jpg + anim.gif
        browser.syncSelection();
        {
            auto *imgPurposeModel = qobject_cast<QStandardItemModel *>(product.imagePurpose->model());
            product.imagePurpose->setCurrentIndex(2); // Replace
            check(imgPurposeModel && imgPurposeModel->item(1)->isEnabled() && imgPurposeModel->item(2)->isEnabled() &&
                      product.imageComputer->isEnabled(),
                  "mixed static photo + GIF enables PhoneCopy and PhoneReplace while ignoring GIF");
        }
        product.imagePurpose->setCurrentIndex(1); // PhoneCopy
        product.photoFields->format->setCurrentIndex(product.photoFields->format->findData(int(image::Format::Unknown)));
        product.photoIndividual->setChecked(false);
        QString copyConfirmText;
        QTimer answerCopy;
        QObject::connect(&answerCopy, &QTimer::timeout, &browser, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                copyConfirmText = box->text();
                box->button(QMessageBox::Yes)->click();
                answerCopy.stop();
            }
        });
        answerCopy.start(15);
        product.enqueuePhotos(queue::OutputMode::PhoneCopy);
        answerCopy.stop();
        check(copyConfirmText.contains("可加入 1 项 · 1 项未加入") && copyConfirmText.contains("anim.gif"),
              "PhoneCopy mixed confirmation accurately lists excluded GIF");
        check(jobs.jobs().size() == 1 && jobs.jobs().back().mode == queue::OutputMode::PhoneCopy &&
              product.window.message->text().contains("1 项未加入"),
              "PhoneCopy queue notice accurately reports 1 excluded item instead of 0");
        product.window.hide();
        jobs.clearDrafts();
    }

    // 3A (P1-14): Selection + destination/enqueue button must immediately enable when encoder discovery completes
    // WITHOUT forcing the user to re-select!
    {
        browser.setMediaKind(MediaKind::Video);
        Gallery::View vv; vv.page = Gallery::Page::Folder; vv.directory = root + "/DCIM";
        browser.gallery->restoreView(vv);
        check(until([&] { return !browser.catalog()->updating() && browser.catalog()->rowCount() == 2; }), "2 ADB videos visible");
        // Simulate encoder probe STILL IN PROGRESS when user selects clip.mp4:
        jobs.discovering = true;
        jobs.caps.clear();
        product.refreshSettings();
        auto *grid = browser.gallery->videoView();
        int mp4Row = -1, movRow = -1;
        for (int r = 0; r < browser.catalog()->rowCount(); ++r) {
            const auto t = browser.catalog()->entry(browser.catalog()->idAt(r)).title;
            if (t == "clip.mp4") mp4Row = r;
            if (t == "camera.mov") movRow = r;
        }
        check(mp4Row >= 0 && movRow >= 0, "found clip.mp4 and camera.mov");
        grid->selectionModel()->setCurrentIndex(browser.catalog()->index(mp4Row, 0), QItemSelectionModel::ClearAndSelect);
        browser.focusVideo();
        browser.syncSelection();
        auto *purposeModel = qobject_cast<QStandardItemModel *>(product.videoPurpose->model());
        check(!browser.enqueueActions->isEnabled() && !purposeModel->item(1)->isEnabled() && !purposeModel->item(2)->isEnabled(),
              "video destinations disabled while probing");
        // Select Replace destination while probing, then complete discovery WITHOUT re-selecting!
        product.videoPurpose->setCurrentIndex(2);
        jobs.caps = {{"libx264", "CPU", "fixture", true, false}};
        jobs.capsKnown = true;
        jobs.discovering = false;
        emit jobs.changed();
        check(browser.enqueueActions->isEnabled() && product.computerEnqueue->isEnabled() &&
              purposeModel->item(1)->isEnabled() && purposeModel->item(2)->isEnabled(),
              "P1-14 destination items and enqueue button immediately enabled on probe completion without re-selecting");

        // 3C. Non-MP4 unified PhoneReplace confirmation (!reviewed AND reviewed):
        grid->selectionModel()->setCurrentIndex(browser.catalog()->index(movRow, 0), QItemSelectionModel::ClearAndSelect);
        browser.focusVideo();
        browser.syncSelection();
        product.videoPurpose->setCurrentIndex(2);
        product.settings.phone = media::Phone::Limit;
        product.settings.sdr4208 = false;
        product.settings.stereoAac = false;
        product.settings.omitSubtitles.clear();
        int confirmCount = 0;
        QString nonMp4ConfirmText;
        QTimer ans1;
        QObject::connect(&ans1, &QTimer::timeout, &browser, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                ++confirmCount;
                nonMp4ConfirmText = box->text();
                box->button(QMessageBox::Yes)->click();
            }
        });
        ans1.start(15);
        product.enqueue(queue::OutputMode::PhoneReplace);
        ans1.stop();
        check(confirmCount == 1 && nonMp4ConfirmText.contains("camera.mov") &&
              jobs.draftCount() == 1 && jobs.jobs().back().phoneTarget && jobs.jobs().back().phoneTarget->retireSource,
              "non-MP4 PhoneReplace shows ONE confirmation with retired original");
        product.window.hide();
        jobs.clearDrafts();
        check(until([&] { return !browser.catalog()->updating(); }), "catalog settled after clearing drafts");

        // Case 3C-3: Mixed multi-format video selection (clip.mp4 + camera.mov) enables unified PhoneReplace!
        browser.selectMedia->click();
        browser.syncSelection();
        product.videoPurpose->setCurrentIndex(2);
        check(product.computerEnqueue->isEnabled(),
              "mixed MP4 + MOV multi-select enables PhoneReplace and enqueue button");
        int nrConfirmCount = 0;
        QString nrConfirmText;
        QTimer ansNr;
        QObject::connect(&ansNr, &QTimer::timeout, &browser, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                ++nrConfirmCount;
                nrConfirmText = box->text();
                box->button(QMessageBox::Yes)->click();
            }
        });
        ansNr.start(15);
        product.enqueue(queue::OutputMode::PhoneReplace);
        ansNr.stop();
        check(nrConfirmCount == 1 && nrConfirmText.contains("camera.mov") && jobs.draftCount() == 2,
              "mixed MP4 + MOV PhoneReplace enqueue confirms cross-ext replace and creates 2 drafts");
        bool sawMp4 = false, sawMovCross = false;
        for (const auto &dj : jobs.jobs()) {
            if (dj.source.path.endsWith("/clip.mp4"))
                sawMp4 = dj.mode == queue::OutputMode::PhoneReplace && !dj.phoneTarget;
            if (dj.source.path.endsWith("/camera.mov"))
                sawMovCross = dj.mode == queue::OutputMode::PhoneReplace && dj.phoneTarget &&
                    dj.phoneTarget->retireSource && dj.phoneTarget->name == "camera.mp4";
        }
        check(sawMp4 && sawMovCross, "mixed PhoneReplace drafts froze same-ext MP4 and cross-ext MOV->MP4");
        product.window.hide();
        jobs.clearDrafts();

        // F4: Product::startTrial() preserves encoder == "" (auto): switching Compatible -> Modern in Desk
        // auto-switches H.264 -> HEVC, and applying back keeps product.settings.encoder == "".
        {
            grid->selectionModel()->setCurrentIndex(browser.catalog()->index(mp4Row, 0), QItemSelectionModel::ClearAndSelect);
            browser.focusVideo();
            browser.syncSelection();
            jobs.caps = {
                {"h264_nvenc", "MockGPU", "fixture", true, false},
                {"hevc_nvenc", "MockGPU", "fixture", true, false},
                {"libx264", "CPU", "fixture", true, false}
            };
            jobs.capsKnown = true;
            jobs.discovering = false;
            product.settings.encoder.clear();
            product.settings.player = media::Player::Compatible;
            product.syncSettings();
            product.startTrial();
            check(until([&] {
                auto *desk = browser.findChild<QWidget *>("productTrial");
                auto *runBtn = desk ? desk->findChild<QPushButton *>("trialRun") : nullptr;
                return runBtn && runBtn->isEnabled();
            }, 12000), "F4: startTrial opened Desk with dual H.264/HEVC caps");
            auto *desk = browser.findChild<QWidget *>("productTrial");
            QComboBox *playerCombo = nullptr;
            for (auto *cb : desk->findChildren<QComboBox *>()) {
                if (cb->count() == 3 && cb->findData(int(media::Player::Modern)) >= 0 &&
                    cb->findData(int(media::Player::Compatible)) >= 0) {
                    playerCombo = cb;
                    break;
                }
            }
            check(playerCombo != nullptr, "F4: located Desk playerProfile combo");
            const auto hasPlanText = [&](const QString &needle) {
                for (auto *lbl : desk->findChildren<QLabel *>())
                    if (lbl->text().contains(needle)) return true;
                return false;
            };
            check(hasPlanText("H.264"), "F4: Compatible initially recommends H.264");
            playerCombo->setCurrentIndex(playerCombo->findData(int(media::Player::Modern)));
            QCoreApplication::processEvents();
            check(hasPlanText("HEVC"), "F4: switching Compatible->Modern in Desk auto-switches to HEVC (encoder not pinned)");
            desk->close();
            check(until([&] { return browser.findChild<QWidget *>("productTrial") == nullptr; }), "F4: closed dual-cap Desk");

            // Now run real libx264 trialRun + trialApply after switching to Modern -> encoder stays "" (auto)!
            jobs.caps = {{"libx264", "CPU", "fixture", true, false}};
            product.settings.encoder.clear();
            product.settings.player = media::Player::Compatible;
            product.syncSettings();
            product.startTrial();
            check(until([&] {
                auto *d = browser.findChild<QWidget *>("productTrial");
                auto *runBtn = d ? d->findChild<QPushButton *>("trialRun") : nullptr;
                return runBtn && runBtn->isEnabled();
            }, 12000), "F4: startTrial opened CPU Desk");
            desk = browser.findChild<QWidget *>("productTrial");
            playerCombo = nullptr;
            for (auto *cb : desk->findChildren<QComboBox *>()) {
                if (cb->count() == 3 && cb->findData(int(media::Player::Modern)) >= 0 &&
                    cb->findData(int(media::Player::Compatible)) >= 0) {
                    playerCombo = cb;
                    break;
                }
            }
            check(playerCombo != nullptr, "F4: located CPU Desk playerProfile combo");
            playerCombo->setCurrentIndex(playerCombo->findData(int(media::Player::Modern)));
            desk->findChild<QPushButton *>("trialRun")->click();
            check(until([&] {
                auto *applyBtn = desk->findChild<QPushButton *>("trialApply");
                return applyBtn && applyBtn->isEnabled();
            }, 20000), "F4: real trialRun finished");
            desk->findChild<QPushButton *>("trialApply")->click();
            check(until([&] { return browser.findChild<QWidget *>("productTrial") == nullptr; }), "F4: Desk applied and closed");
            check(product.settings.player == media::Player::Modern && product.settings.encoder.isEmpty(),
                  "F4: applying Modern back from Desk preserves automatic encoder == \"\"");
        }

        // F4: Product::renderProgress() indeterminate marquee (total==0) + filename + batch count (1/2)
        // + queueStrip productOpenQueue button!
        {
            queue::Job j1, j2;
            j1.id = queue::freshId(); j1.device = adbSrc.device; j1.source = fMp4; j1.state = queue::State::Running;
            j2.id = queue::freshId(); j2.device = adbSrc.device; j2.source = fMov; j2.state = queue::State::Queued;
            jobs.items.push_back(j1);
            jobs.items.push_back(j2);
            jobs.current.id = j1.id;
            queue::Progress prog;
            prog.id = j1.id;
            prog.phase = QStringLiteral("正在压缩图片");
            prog.done = 0;
            prog.total = 0;
            jobs.current.last = prog;
            product.renderProgress();
            check(product.queueBar->isVisible() && product.queueBar->minimum() == 0 && product.queueBar->maximum() == 0,
                  "F4: queueBar switches to setBusyProgress marquee when total <= 0");
            check(product.queueStatus->text().contains("（1/2）") && product.queueStatus->text().contains("clip.mp4"),
                  "F4: queueStatus shows batch count (1/2) and active filename");
            auto *openBtn = browser.findChild<QPushButton *>("productOpenQueue");
            check(openBtn && openBtn->isVisible() && openBtn->isEnabled(), "F4: productOpenQueue button visible in queueStrip");
            product.window.hide();
            openBtn->click();
            check(product.window.isVisible(), "F4: clicking productOpenQueue opens queue window");
            product.window.hide();
            jobs.current.id.clear();
            jobs.current.last = {};
            jobs.items.clear();
            product.renderProgress();
            check(!product.queueBar->isVisible(), "F4: queueBar hides once progress phase clears");
        }
    }

    // 3F. Queue window hide() & close() stop ONLY its own reviewPlayer, leave other players alive,
    // and reopening + playing works again!
    {
        const auto rpRoot = work + "/review-player";
        const auto rpDb = rpRoot + "/db";
        check(QDir().mkpath(rpDb), "rpDb");
        queue::Job rj;
        rj.id = queue::freshId(); rj.attempt = queue::freshId(); rj.runs = 1;
        rj.device = adbSrc.device; rj.source = fMp4;
        rj.mode = queue::OutputMode::Computer;
        rj.state = queue::State::NeedsReview; rj.target = rpRoot + "/out.mp4";
        const auto verified = queue::assetPath(rpDb, rj);
        writeBytes(verified, "verified-video-lock-test");
        const auto otherFile = rpRoot + "/unrelated-player.mp4";
        writeBytes(otherFile, "unrelated-video");
        image::Cancel never{false};
        rj.asset = queue::observe(verified, never).stamp;
        rj.report = {{"mediaValid", true}, {"sizePass", true}, {"needsReview", true}, {"outputBytes", rj.asset.bytes}};
        {
            queue::Store st(rpDb);
            check(st.open() && st.write({rj}), "seed review job");
        }
        // Start an unrelated external player process (must NOT be killed by queue::Window!).
        QProcess unrelated;
        unrelated.setWorkingDirectory(rpRoot);
        unrelated.start(fakeMedia, {"-window_title", "other-player", "-i", otherFile});
        check(unrelated.waitForStarted(3000), "unrelated player started");

        queue::Queue rq(rpDb, tools, adbSrc);
        queue::Window rw(rq, nullptr, rpRoot, {}, tools, false);
        rw.showResult(rj.id, true);
        QCoreApplication::processEvents();
        auto *playBtn = rw.findChild<QPushButton *>("queuePreview");
        check(playBtn && playBtn->isEnabled(), "queuePreview ready");

        const auto locked = [&](const QString &p) {
            const auto native = QDir::toNativeSeparators(p);
            const HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), DELETE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return false; }
            return GetLastError() == ERROR_SHARING_VIOLATION;
        };

        const auto argsFile = tools.workspace + "/player-args.txt";
        QFile::remove(argsFile);
        playBtn->click();
        check(until([&] { return rw.reviewPlayer->state() == QProcess::Running && QFileInfo::exists(argsFile); }),
              "reviewPlayer started first time");
        QThread::msleep(60);
        check(until([&] { return rw.reviewPlayer->state() == QProcess::Running && locked(verified); }),
              "reviewPlayer running and locking verified.mp4");
        // Hide queue window -> stops reviewPlayer, leaves unrelated player running!
        rw.hide();
        check(until([&] { return rw.reviewPlayer->state() == QProcess::NotRunning && !locked(verified); }),
              "hide() stops reviewPlayer cleanly");
        check(unrelated.state() == QProcess::Running, "hide() did not kill unrelated player");

        // Reopen queue window and play again!
        rw.showResult(rj.id, true);
        QCoreApplication::processEvents();
        check(playBtn->isEnabled(), "queuePreview button ready after hide");
        QFile::remove(argsFile);
        playBtn->click();
        check(until([&] { return rw.reviewPlayer->state() == QProcess::Running && QFileInfo::exists(argsFile); }),
              "reviewPlayer started second time");
        QThread::msleep(60);
        check(until([&] { return rw.reviewPlayer->state() == QProcess::Running && locked(verified); }),
              "reopening queue window allows playing again");
        // Close queue window -> stops reviewPlayer again, leaves unrelated player running!
        rw.close();
        check(until([&] { return rw.reviewPlayer->state() == QProcess::NotRunning && !locked(verified); }),
              "close() stops reviewPlayer cleanly");
        check(unrelated.state() == QProcess::Running, "close() did not kill unrelated player");
        unrelated.kill();
        unrelated.waitForFinished(1000);
    }

    // Delivery Run 2 ("待确认照片查看 -> 选择改存") + B05 discardCache UI semantics!
    {
        const auto d2Root = work + "/delivery-review-save";
        const auto d2Db = d2Root + "/db";
        const auto saveDir = d2Root + "/saved-exports";
        check(QDir().mkpath(d2Db) && QDir().mkpath(saveDir), "d2 dirs");
        const auto webpFix = makeWebpFixture(d2Root);
        const auto &webpBytes = webpFix.bytes;
        image::Cancel never{false};

        // Job 1: Real WebP State::NeedsReview (canSaveInstead == true)
        queue::Job jWebp;
        jWebp.id = queue::freshId(); jWebp.attempt = queue::freshId(); jWebp.runs = 1;
        jWebp.kind = MediaKind::Image;
        jWebp.device = adbSrc.device; jWebp.source = fJpg;
        jWebp.source.path = root + "/DCIM/photo.png";
        jWebp.source.bytes = quint64(webpFix.sourcePng.size());
        jWebp.target = QString::fromUtf8(jWebp.source.path);
        jWebp.mode = queue::OutputMode::PhoneCopy; jWebp.keep = false;
        jWebp.previewBeforeWrite = true;
        jWebp.phoneTarget = queue::PhoneTarget{"photo-copy.webp", "70:42", {}, false};
        jWebp.plan = webpFix.plan;
        jWebp.state = queue::State::NeedsReview;
        const auto webpAsset = queue::assetPath(d2Db, jWebp);
        writeBytes(webpAsset, webpBytes);
        const auto srcBin = QFileInfo(webpAsset).dir().filePath("source.bin");
        writeBytes(srcBin, webpFix.sourcePng);
        jWebp.asset = queue::observe(webpAsset, never).stamp;
        jWebp.original = queue::observe(srcBin, never).stamp;
        jWebp.report = webpFix.report;

        // Job 2: Failed phone copy with staged cache -> canDiscardCache -> cleans cache cleanly!
        queue::Job jFailed;
        jFailed.id = queue::freshId(); jFailed.attempt = queue::freshId(); jFailed.runs = 1;
        jFailed.kind = MediaKind::Image;
        jFailed.mtp = MtpOrigin{driverPtr->devA, {{"vpA", "fpA", "puid-u1", QByteArray(16, 'n'), QByteArray(16, 'p')},
                                                  "unconfirmed.png", "t1", "png", quint64(webpFix.sourcePng.size())}};
        jFailed.mode = queue::OutputMode::PhoneCopy; jFailed.keep = false;
        jFailed.writePhase = 1;
        jFailed.phoneTarget = queue::PhoneTarget{"unconfirmed-copy.webp", {}, {}, false};
        jFailed.plan = webpFix.plan;
        jFailed.report = webpFix.report;
        jFailed.state = queue::State::Failed;
        jFailed.detail = "已提交新建请求但未取得对象回执";
        const auto pAsset = queue::assetPath(d2Db, jFailed);
        writeBytes(pAsset, webpBytes);
        const auto pSrc = QFileInfo(pAsset).dir().filePath("source.bin");
        writeBytes(pSrc, webpFix.sourcePng);
        jFailed.asset = queue::observe(pAsset, never).stamp;
        jFailed.original = queue::observe(pSrc, never).stamp;

        {
            queue::Store st(d2Db);
            check(st.open() && st.write({jWebp, jFailed}), "seed delivery jobs");
        }
        queue::Queue dq(d2Db, tools, adbSrc, codec, &mtpLib, &writer);
        queue::Window dw(dq, nullptr, d2Root, {}, tools, true);
        dw.showResult(jWebp.id, true);
        QCoreApplication::processEvents();

        // Step A: Open WebP review viewer ("预览") and verify rendered image!
        auto *playBtn = dw.findChild<QPushButton *>("queuePreview");
        auto *saveBtn = dw.findChild<QPushButton *>("queueSaveInstead");
        check(playBtn && playBtn->isEnabled() && saveBtn && saveBtn->isVisible() && saveBtn->isEnabled(),
              "WebP review row shows queuePreview and queueSaveInstead");
        playBtn->click();
        check(until([&] {
            auto *dlg = dw.findChild<QDialog *>("queueImageReviewDialog");
            auto *canvas = dlg ? dlg->findChild<QLabel *>("queueImageReviewCanvas") : nullptr;
            const qreal dpr = dlg ? qMax<qreal>(1.0, dlg->devicePixelRatioF()) : 1.0;
            return canvas && !canvas->pixmap().isNull() && canvas->pixmap().size() == QSize(120, 80) &&
                   qFuzzyCompare(canvas->pixmap().devicePixelRatio(), dpr);
        }, 5000), "WebP review viewer displayed exact 120x80 pixels with matching HiDPI DPR");
        if (auto *dlg = dw.findChild<QDialog *>("queueImageReviewDialog")) dlg->close();

        // Step B: Click "改存电脑" -> choose computer path -> verify State::Completed & exact bytes!
        const auto savedTarget = saveDir + "/photo-saved-instead.webp";
        QTimer pickTarget;
        QObject::connect(&pickTarget, &QTimer::timeout, &dw, [&] {
            if (auto *dlg = QApplication::activeModalWidget();
                dlg && dlg->objectName() == "mediaPicker") {
                dlg->findChild<QLineEdit *>("pickerPath")->setText(savedTarget);
                dlg->findChild<QPushButton *>("pickerAccept")->click();
                pickTarget.stop();
            }
        });
        pickTarget.start(15);
        saveBtn->click();
        pickTarget.stop();
        check(until([&] {
            const auto &rows = dq.jobs();
            const auto it = std::find_if(rows.cbegin(), rows.cend(), [&](const auto &j) { return j.id == jWebp.id; });
            return it != rows.cend() && it->state == queue::State::Completed;
        }, 10000), "WebP review job saved to computer via queueSaveInstead");
        QFile savedFile(savedTarget);
        check(savedFile.open(QIODevice::ReadOnly) && savedFile.readAll() == webpBytes,
              "saved-instead WebP bytes match verified asset exactly");

        // Step C: Failed row with cached files -> queueCancel discards cache cleanly!
        dw.showResult(jFailed.id, true);
        QCoreApplication::processEvents();
        auto *cancelBtn = dw.findChild<QPushButton *>("queueCancel");
        check(cancelBtn && cancelBtn->isVisible() && cancelBtn->isEnabled(),
              "Failed row exposes cache cleanup / cancel button");
        cancelBtn->click();
        check(!QFileInfo::exists(pAsset) && !QFileInfo::exists(pSrc),
              "B05 discardCache removes staged asset and temp source cleanly");
    }

    std::printf("s07_ui_ui-state-mtp: PASS\n");
}

// =========================================================================
// Case 3: Standalone Desk (5a, 5b) + GIF Pending & Preview SAR / Cover / Multi-video (5c, 5d, 5e)
// =========================================================================
static void testDeskAndPreview(const QString &work, const QString &ffmpeg, const QString &ffprobe, const QString &fakeMedia) {
    const auto paths = isolatedPaths(work + "/desk", ffmpeg, ffprobe, fakeMedia);
    const auto tools = isolatedTools(paths);

    // 5A/5B. Trial Desk uses QuickPanel; closing WA_DeleteOnClose Desk while managePresets modal is open has no UAF/double-free.
    {
        media::Settings quickSaved;
        quickSaved.frameBox = 1080;
        quickSaved.qualityLevel = 4;
        quickSaved.player = media::Player::Local;
        writeBytes(tools.workspace + "/media-presets.json",
                   QJsonDocument(QJsonObject{{"QuickSaved", quickSaved.toJson()}}).toJson());

        media::Capabilities caps{{"libx264", "CPU", "fixture", true, false}};
        const auto dummyVid = work + "/desk/dummy.mp4";
        runFfmpeg(ffmpeg, {"-y", "-hide_banner", "-v", "error", "-f", "lavfi", "-i", "color=c=blue:s=1920x1080:d=1",
                           "-c:v", "libx264", "-pix_fmt", "yuv420p", dummyVid});
        QPointer<QWidget> deskWidget(media::createTrialDesk(nullptr, tools, caps, quickSaved, "dummy.mp4", dummyVid, {},
            [](media::Settings) {}, true));
        deskWidget->show();
        check(until([&] { return deskWidget && !media::trialDeskBusy(deskWidget); }, 10000), "Desk finished inspecting dummy.mp4");
        auto *resCombo = deskWidget->findChild<QComboBox *>("quickResolution");
        auto *compactBtn = deskWidget->findChild<QPushButton *>("quickCompact");
        check(resCombo && compactBtn && resCombo->currentData().toInt() == 1080, "Desk QuickPanel loaded frameBox=1080");
        compactBtn->click();
        QCoreApplication::processEvents();
        check(resCombo->currentData().toInt() == 720, "quickCompact updated resolution to 720p");
        bool presetDialogObserved = false;
        QTimer closeManage;
        QObject::connect(&closeManage, &QTimer::timeout, deskWidget.data(), [&] {
            if (auto *dlg = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                dlg && dlg->objectName() == "mediaPresets") {
                const auto *frame = dlg->findChild<QComboBox *>("presetVideoResolution");
                const auto *quality = dlg->findChild<QComboBox *>("presetVideoQualityLevel");
                presetDialogObserved = frame && quality && frame->currentData() == 720 && quality->currentData() == media::PresetCompact;
                closeManage.stop();
                deskWidget->close();
            }
        });
        closeManage.start(15);
        deskWidget->findChild<QPushButton *>("deskPresets")->click();
        closeManage.stop();
        check(until([&] { return deskWidget.isNull(); }), "WA_DeleteOnClose Desk closed cleanly while managePresets was open");
        check(presetDialogObserved, "Desk preset editor reflects updated QuickPanel settings");
    }

    // 5C. GIF preview settles Pending fields on BOTH valid and corrupt GIFs!
    {
        const auto validGif = decodeGifPrefix(tinyGifBytes(), true, true);
        check(validGif.has_value() && !validGif->image.isNull() &&
              validGif->media.codec.state == FieldState::Known &&
              validGif->media.dimensions.state == FieldState::Known &&
              validGif->media.captured.state == FieldState::Unavailable &&
              validGif->media.seconds.state == FieldState::Unavailable &&
              validGif->media.averageFps.state == FieldState::Unavailable &&
              validGif->media.bitsPerSecond.state == FieldState::Unavailable,
              "valid GIF preview leaves zero Pending fields");
        const auto badGif = decodeGifPrefix("NOT-A-GIF", true, true);
        check(badGif.has_value() && badGif->image.isNull() &&
              badGif->media.codec.state == FieldState::Unavailable &&
              badGif->media.dimensions.state == FieldState::Unavailable &&
              badGif->media.captured.state == FieldState::Unavailable &&
              badGif->media.seconds.state == FieldState::Unavailable,
              "corrupt GIF preview leaves zero Pending fields");
    }

    // 5D. Non-square SAR preview proportions (SAR 2:1 -> 640x240, SAR 1:2 -> 240x360).
    {
        const auto sarWide = work + "/desk/sar-2-1.mp4";
        const auto sarTall = work + "/desk/sar-1-2.mp4";
        runFfmpeg(ffmpeg, {"-y", "-hide_banner", "-v", "error", "-f", "lavfi", "-i", "color=c=blue:s=320x240:d=1",
                           "-vf", "setsar=2/1", "-c:v", "libx264", "-pix_fmt", "yuv420p", sarWide});
        runFfmpeg(ffmpeg, {"-y", "-hide_banner", "-v", "error", "-f", "lavfi", "-i", "color=c=blue:s=320x240:d=1",
                           "-vf", "setsar=1/2", "-c:v", "libx264", "-pix_fmt", "yuv420p", sarTall});
        const auto probePreview = [&](const QString &file, bool playAfter = false) {
            Preview pv(paths, nullptr);
            QImage gotFrame;
            std::optional<BrowseMedia> gotMeta;
            QObject::connect(&pv, &Preview::frame, &pv, [&](QImage im) { gotFrame = std::move(im); });
            QObject::connect(&pv, &Preview::metadata, &pv, [&](BrowseMedia m) { gotMeta = std::move(m); });
            pv.openLocal(file, quint64(QFileInfo(file).size()), {}, playAfter);
            check(until([&] { return !pv.busy() && !gotFrame.isNull() && gotMeta.has_value(); }, 15000),
                  "Preview::openLocal produced metadata and frame");
            const int chosenIdx = pv.selected ? pv.selected->videoStreamIndex : -1;
            if (playAfter) {
                check(until([&] { return QFileInfo::exists(paths.work + "/runtime/player-args.txt"); }, 5000),
                      "fake ffplay recorded player-args.txt");
            }
            pv.close();
            return std::tuple{gotFrame, *gotMeta, chosenIdx};
        };
        const auto [wideFrame, wideMeta, wideIdx] = probePreview(sarWide);
        check(wideFrame.size() == QSize(640, 240) && wideIdx == 0,
              "SAR 2:1 (320x240) preview renders at display ratio 640x240");
        const auto [tallFrame, tallMeta, tallIdx] = probePreview(sarTall);
        check(tallFrame.size() == QSize(240, 360) && tallIdx == 0,
              "SAR 1:2 (320x240) preview renders at display ratio 240x360");

        // 5E-1. Cover art (MP4 with attached_pic RED 160x160 + real video BLUE 320x180):
        const auto coverJpg = work + "/desk/red-cover.jpg";
        {
            QImage red(160, 160, QImage::Format_RGB32);
            red.fill(QColor(235, 25, 25));
            check(red.save(coverJpg, "JPEG", 95), "save red cover");
        }
        const auto withCover = work + "/desk/cover-art.mp4";
        runFfmpeg(ffmpeg, {"-y", "-hide_banner", "-v", "error",
                           "-i", coverJpg,
                           "-f", "lavfi", "-i", "color=c=0x1e50dc:s=320x180:d=1",
                           "-map", "0:v:0", "-map", "1:v:0",
                           "-c:v:0", "copy", "-disposition:v:0", "attached_pic",
                           "-c:v:1", "libx264", "-pix_fmt:v:1", "yuv420p", "-disposition:v:1", "default",
                           withCover});
        QFile::remove(paths.work + "/runtime/player-args.txt");
        const auto [coverFrame, coverMeta, coverIdx] = probePreview(withCover, true);
        const QColor coverCenter = coverFrame.pixelColor(coverFrame.width() / 2, coverFrame.height() / 2);
        check(coverIdx == 0 && coverMeta.dimensions.value == QSize(320, 180) &&
              coverFrame.size() == QSize(640, 360) && coverCenter.blue() > 160 && coverCenter.red() < 80,
              "cover-art MP4 selects real blue video stream (index 0), not red attached_pic cover");
        const auto readPlayerArgs = [&] {
            QFile pf(paths.work + "/runtime/player-args.txt");
            check(pf.open(QIODevice::ReadOnly), "read player-args");
            const auto raw = pf.readAll();
            return (raw.size() >= 2 && raw[1] == '\0')
                ? QString::fromUtf16(reinterpret_cast<const char16_t *>(raw.constData()), raw.size() / 2)
                : QString::fromUtf8(raw);
        };
        {
            const auto argsText = readPlayerArgs();
            check(argsText.contains("-vst\n0") || argsText.contains("-vst\r\n0"),
                  "ffplay invoked with -vst 0 for cover-art MP4");
        }

        // 5E-2. Multi-video MKV: stream 0 (RED 320x240, default=0) + stream 1 (BLUE 640x360, default=1)!
        const auto multiVid = work + "/desk/multi-video.mkv";
        runFfmpeg(ffmpeg, {"-y", "-hide_banner", "-v", "error",
                           "-f", "lavfi", "-i", "color=c=0xdc2828:s=320x240:d=1",
                           "-f", "lavfi", "-i", "color=c=0x2060e0:s=640x360:d=1",
                           "-map", "0:v:0", "-map", "1:v:0",
                           "-c:v:0", "libx264", "-pix_fmt:v:0", "yuv420p", "-disposition:v:0", "0",
                           "-c:v:1", "libx264", "-pix_fmt:v:1", "yuv420p", "-disposition:v:1", "default",
                           multiVid});
        QFile::remove(paths.work + "/runtime/player-args.txt");
        const auto [multiFrame, multiMeta, multiIdx] = probePreview(multiVid, true);
        const QColor multiCenter = multiFrame.pixelColor(multiFrame.width() / 2, multiFrame.height() / 2);
        check(multiIdx == 1 && multiMeta.dimensions.value == QSize(640, 360) &&
              multiFrame.size() == QSize(640, 360) && multiCenter.blue() > 160 && multiCenter.red() < 80,
              "multi-video MKV selects default stream 1 (blue 640x360) consistently across metadata and thumbnail");
        {
            const auto argsText = readPlayerArgs();
            check(argsText.contains("-vst\n1") || argsText.contains("-vst\r\n1"),
                  "ffplay invoked with -vst 1 for multi-video MKV");
        }
    }

    std::printf("s07_ui_desk-preview: PASS\n");
}
};

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    appearance::install(app);
    const auto args = app.arguments();
    if (args.size() != 6) return 2;
    try {
        if (args[1] == "s07-ui-modal-exclusion") TestAccess<S07UiTag>::testModalAndExclusion(args[2], args[3], args[4], args[5]);
        else if (args[1] == "s07-ui-ui-state-mtp") TestAccess<S07UiTag>::testUiStateAndMtp(args[2], args[3], args[4], args[5]);
        else if (args[1] == "s07-ui-desk-preview") TestAccess<S07UiTag>::testDeskAndPreview(args[2], args[3], args[4], args[5]);
        else if (args[1] == "s07-ui-preset-editor") TestAccess<S07UiTag>::testPresetEditor(args[2],args[3],args[4],args[5]);
        else return 2;
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
