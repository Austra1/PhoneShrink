#include "device/adb.h"
#include "queue/queue.h"
#include "queue/window.h"
#include "runtime/local_path.h"
#include "runtime/startup.h"
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHideEvent>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QScopeGuard>
#include <QTabBar>
#include <QTableView>
#include <QThread>
#include <QTimer>
#include <sqlite3.h>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>

using namespace phoneshrink;
using namespace phoneshrink::queue;
using namespace Qt::StringLiterals;

namespace {
void require(bool ok, const QString &msg) {
    if (!ok) throw std::runtime_error(msg.toStdString());
}

bool until(const std::function<bool()> &pred, int ms = 12000) {
    QElapsedTimer t;
    t.start();
    while (!pred() && t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return pred();
}

void writeFile(const QString &path, const QByteArray &data) {
    QFile f(runtime::fileApiPath(path));
    require(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(data) == data.size(), "write file");
}

QString makeSampleJpeg(const QString &path) {
    QImage img(640, 480, QImage::Format_RGB32);
    for (int y = 0; y < img.height(); ++y)
        for (int x = 0; x < img.width(); ++x)
            img.setPixel(x, y, qRgb((x * 3 + y) % 256, (x + y * 2) % 256, (x * 5 + y * 3) % 256));
    require(img.save(path, "JPEG", 100), "save sample jpeg");
    return path;
}

class FakeSource final : public Source, public MtpSource {
public:
    DeviceRef adbDev{u"sess-q"_s, "SER-Q", 1, Connection::Ready, u"TestPhone"_s};
    MtpDeviceRef mtpDev{{"SER-Q", "PNP-Q", "TestPhone"}, u"mtp-q"_s, Connection::Ready};
    QString fixturePath;
    int pulls = 0, replaces = 0, publishes = 0;
    bool failNextReplace = false;

    bool current(const DeviceRef &d) const override { return d.serial == adbDev.serial; }
    bool current(const MtpDeviceRef &d) const override { return d.key == mtpDev.key; }
    std::optional<MtpDeviceRef> reconnect(const MtpDeviceKey &k) const override {
        return k == mtpDev.key ? std::optional{mtpDev} : std::nullopt;
    }
    bool supportsReplace() const override { return true; }
    bool bindForRead(DeviceRef &d) const override { if (d.serial == adbDev.serial) { d = adbDev; return true; } return false; }
    bool bindForReplace(DeviceRef &d) const override { return bindForRead(d); }
    bool imageWriteAccepted(const DeviceRef &d, const FileObservation &, image::Format) const override { return current(d); }
    QString placementIssue(const DeviceRef &, const FileObservation &, const QString &, bool) const override { return {}; }
    void freezeDirectory(const DeviceRef &, const FileObservation &, AnchorDone cb) override { cb({}, "70:12"); }

    void pull(const Job &, const QString &local, Source::Done cb) override {
        ++pulls;
        QTimer::singleShot(0, [p = fixturePath, local, cb = std::move(cb)] {
            QFile::remove(local);
            cb(QFile::copy(p, local) ? PullResult{} : PullResult{u"copy failed"_s});
        });
    }
    void pull(MtpOrigin, const QString &local, MtpSource::Done cb) override {
        ++pulls;
        QTimer::singleShot(0, [p = fixturePath, local, cb = std::move(cb)] {
            QFile::remove(local);
            cb(QFile::copy(p, local) ? PullResult{} : PullResult{u"copy failed"_s});
        });
    }
    void replace(const Job &j, const QString &, Source::Done cb, Phase) override {
        ++replaces;
        const bool fail = failNextReplace;
        failNextReplace = false;
        QTimer::singleShot(0, [j, fail, cb = std::move(cb)] {
            if (fail) cb({u"simulated phone write error"_s, false, GalleryRefresh::NotAttempted, false, {}, {}, true});
            else {
                auto obs = j.source;
                obs.bytes = quint64(j.asset.bytes);
                cb({{}, false, GalleryRefresh::Requested, false, obs});
            }
        });
    }
    void publish(const Job &, const QString &, MtpWriter::PublishRecord, Source::Done cb, Phase, MtpWriter::PublishIntent) override {
        ++publishes;
        QTimer::singleShot(0, [cb = std::move(cb)] { cb({{}, false, GalleryRefresh::Requested}); });
    }
    void stop() override {}
};

void runQueueCore(const QString &root) {
    FakeSource src;
    src.fixturePath = makeSampleJpeg(root + u"/photo.jpg"_s);
    const quint64 jpgBytes = quint64(QFileInfo(src.fixturePath).size());
    const QByteArray storageRoot = "/storage/emulated/0";
    const FileObservation f1{storageRoot, storageRoot + "/DCIM/Camera/IMG_001.jpg", jpgBytes, 70, 101, 1715000000, "1715000000", false};
    const FileObservation f2{storageRoot, storageRoot + "/DCIM/Camera/IMG_002.jpg", jpgBytes, 70, 102, 1715000000, "1715000000", false};
    const FileObservation f3{storageRoot, storageRoot + "/DCIM/Camera/IMG_003.jpg", jpgBytes, 70, 103, 1715000000, "1715000000", false};

    const QString queueDir = root + u"/queue"_s;
    const QString exportDir = root + u"/exports"_s;
    require(QDir().mkpath(exportDir), "mkpath exports");

    // Seed an orphan attempt directory before Queue opens to verify sweepOrphanAttempts()!
    const QString orphanDir = queueDir + u"/jobs/00000000000000000000000000000099/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"_s;
    require(QDir().mkpath(orphanDir), "mkpath orphan dir");
    writeFile(orphanDir + u"/source.bin"_s, "orphan-waste");

    Queue q(queueDir, media::Tools{}, src, std::make_shared<LocalImageProcessor>(), &src);
    require(q.error().isEmpty(), "Queue opens cleanly");
    require(!QFileInfo::exists(orphanDir), "sweepOrphanAttempts reclaimed orphan directory on startup");

    // 1. Cross-transport (ADB + MTP) deduplication!
    const BrowseSelection adbSel{src.adbDev, {f1}, MediaKind::Image, 1, {{f1.path, u"DCIM/Camera"_s}}};
    const MtpSnapshot mtpDup{{"vol", "dir", "puid-1", QByteArray(16, '1')}, u"IMG_001.jpg"_s, u"2026-01-01T00:00:00Z"_s, u"jpeg"_s, jpgBytes};
    const MtpSelection mtpSel{src.mtpDev, {mtpDup}, MediaKind::Image, 1, {{u"puid-1"_s, u"DCIM/Camera"_s}}};
    const auto r1 = q.enqueueImages(toSourceItems(adbSel, MediaKind::Image), image::Preset::Balanced, exportDir, OutputMode::Computer);
    require(r1.code == ActionCode::Queued && q.jobs().size() == 1, "ADB image enqueued as draft");
    const auto rDup = q.enqueueImages(toSourceItems(mtpSel, MediaKind::Image), image::Preset::Balanced, exportDir, OutputMode::Computer);
    require(rDup.code == ActionCode::Rejected && q.jobs().size() == 1, "cross-transport MTP duplicate rejected");

    // 2. Run computer export -> Completed & attempt cache auto-cleaned!
    require(q.startBatch().code == ActionCode::Started, "start computer batch");
    require(until([&] { return !q.busy() && q.jobs()[0].state == State::Completed; }), "computer export completed");
    require(QFileInfo(q.jobs()[0].target).size() > 0 && quint64(QFileInfo(q.jobs()[0].target).size()) < jpgBytes,
            "computer export file smaller than source");
    require(q.cachedBytes() == 0, "computer export left 0 cached bytes");

    // 3. PhoneReplace with keep=false -> must NOT silently override keep to true; source.bin auto-deleted after verify!
    const BrowseSelection sel2{src.adbDev, {f2}, MediaKind::Image, 1, {{f2.path, u"DCIM/Camera"_s}}};
    const auto r2 = q.enqueueImages(toSourceItems(sel2, MediaKind::Image), image::Preset::Balanced, exportDir, OutputMode::PhoneReplace, false);
    require(r2.code == ActionCode::Queued && !q.jobs().last().keep, "keep=false respected at enqueue");
    require(q.startBatch().code == ActionCode::Started, "start PhoneReplace keep=false");
    require(until([&] { return !q.busy() && q.jobs().last().state == State::Completed; }), "PhoneReplace keep=false completed");
    require(src.replaces == 1 && !q.jobs().last().keep && q.cachedBytes() == 0,
            "PhoneReplace keep=false cleaned temporary source.bin and verified.* leaving 0 cached bytes");

    // 4. PhoneReplace with previewBeforeWrite=true + keep=true -> NeedsReview -> saveInstead direct single-track export!
    const BrowseSelection sel3{src.adbDev, {f3}, MediaKind::Image, 1, {{f3.path, u"DCIM/Camera"_s}}};
    const auto r3 = q.enqueueImages(toSourceItems(sel3, MediaKind::Image), image::Preset::Balanced, exportDir, OutputMode::PhoneReplace, true);
    require(r3.code == ActionCode::Queued && q.jobs().last().keep, "keep=true recorded");
    require(q.startBatch(true).code == ActionCode::Started, "start previewBeforeWrite batch");
    require(until([&] { return !q.busy() && q.jobs().last().state == State::NeedsReview; }), "landed in NeedsReview");
    const auto reviewId = q.jobs().last().id;
    require(q.jobs().last().canSaveInstead() && q.jobs().last().hasLocalBackup(), "NeedsReview allows saveInstead and has backup");

    const QString insteadPath = exportDir + u"/instead-saved.jpg"_s;
    require(q.saveInstead(reviewId, insteadPath).code == ActionCode::Started, "saveInstead converts directly to Computer export");
    require(until([&] { return !q.busy() && q.jobs().last().state == State::Completed; }), "saveInstead completed");
    require(QFileInfo::exists(insteadPath) && q.jobs().last().mode == OutputMode::Computer, "saveInstead wrote output");

    // 5. Failed writeback with backup -> discardCache cleans all local cache with zero orphan files!
    const FileObservation f4{storageRoot, storageRoot + "/DCIM/Camera/IMG_004.jpg", jpgBytes, 70, 104, 1715000000, "1715000000", false};
    const BrowseSelection sel4{src.adbDev, {f4}, MediaKind::Image, 1, {{f4.path, u"DCIM/Camera"_s}}};
    src.failNextReplace = true;
    require(q.enqueueImages(toSourceItems(sel4, MediaKind::Image), image::Preset::Balanced, exportDir, OutputMode::PhoneReplace, true).code == ActionCode::Queued,
            "enqueue f4");
    require(q.startBatch().code == ActionCode::Started, "start f4");
    require(until([&] { return !q.busy() && q.jobs().last().state == State::Failed; }), "f4 failed on simulated write error");
    const auto failedId = q.jobs().last().id;
    require(q.canDiscardCache(q.jobs().last()) && q.cachedBytes() > 0, "failed job has reclaimable cache");
    require(q.discardCache(failedId).ok(), "discardCache succeeds");
    require(q.jobs().last().state == State::Cancelled && q.cachedBytes() == 0,
            "discardCache transitions to Cancelled and leaves 0 cached bytes / 0 orphan files");

    // 6. Window UI smoke: selecting history rows must NOT block GUI thread or touch disk; previewPool cleans up cleanly!
    {
        Window win(q, nullptr, root, root + u"/prefs.json"_s);
        win.showHistory();
        auto *tbl = win.findChild<QTableView *>(u"queueTable"_s);
        require(tbl != nullptr && tbl->model()->rowCount() >= 3, "History tab shows completed/cancelled rows");
        QElapsedTimer uiTimer;
        uiTimer.start();
        for (int row = 0; row < tbl->model()->rowCount(); ++row) {
            tbl->selectRow(row);
            QCoreApplication::processEvents();
        }
        require(uiTimer.elapsed() < 500, "GUI selection across history rows completed instantaneously with 0 sync I/O");
    }

    // 7. H2 P0-9, P0-10, P1-3, P1-5, P1-6, P1-7, P2-1, P2-4, P2-5 regression suite.
    {
        const QString h2Dir = root + u"/h2-queue"_s;
        const QString h2Out = root + u"/h2-exports"_s;
        require(QDir().mkpath(h2Out), "mkpath h2Out");

        // P0-9: Seed writePhase==1 Failed PhoneReplace + Completed PhoneReplace(keep=true) + Completed PhoneCopy.
        const media::Cancel never{false};
        const auto seedStamp = [&](const QString &p, const QByteArray &data) {
            require(QDir().mkpath(QFileInfo(p).absolutePath()), "mkpath seed");
            writeFile(p, data);
            return observe(p, never).stamp;
        };
        Job halfOverwritten;
        halfOverwritten.id = freshId(); halfOverwritten.attempt = freshId(); halfOverwritten.runs = 1;
        halfOverwritten.kind = MediaKind::Image; halfOverwritten.mode = OutputMode::PhoneReplace;
        halfOverwritten.state = State::Failed; halfOverwritten.keep = true; halfOverwritten.writePhase = 1;
        halfOverwritten.device = src.adbDev;
        halfOverwritten.source = {storageRoot, storageRoot + "/DCIM/Camera/HALF.jpg", 100, 70, 201, 1715000000, "1715000000", false};
        halfOverwritten.original = seedStamp(inputPath(h2Dir, halfOverwritten), QByteArray(100, 'O'));
        halfOverwritten.backup = halfOverwritten.original;
        halfOverwritten.asset = seedStamp(assetPath(h2Dir, halfOverwritten), QByteArray(50, 'C'));

        Job doneReplace;
        doneReplace.id = freshId(); doneReplace.attempt = freshId(); doneReplace.runs = 1;
        doneReplace.kind = MediaKind::Video; doneReplace.mode = OutputMode::PhoneReplace;
        doneReplace.state = State::Completed; doneReplace.keep = true; doneReplace.writePhase = 2;
        doneReplace.device = src.adbDev;
        doneReplace.source = {storageRoot, storageRoot + "/DCIM/Camera/VID_DONE.mp4", 200, 70, 202, 1715000000, "1715000000", false};
        auto replacedObs = doneReplace.source; replacedObs.bytes = 110; replacedObs.mtimeSeconds = 1715000099;
        doneReplace.adbResult = replacedObs;
        doneReplace.original = seedStamp(inputPath(h2Dir, doneReplace), QByteArray(200, 'V'));
        doneReplace.backup = doneReplace.original;
        doneReplace.asset = {110, QByteArray(32, 'r')};
        doneReplace.plan = QJsonObject{{u"encoder"_s, u"libx264"_s}, {u"width"_s, 1920}, {u"height"_s, 1080}};
        doneReplace.report = QJsonObject{{u"checks"_s, QJsonArray{QJsonObject{{u"name"_s, u"封装"_s}, {u"detail"_s, u"MP4 有效"_s}, {u"verdict"_s, int(media::Verdict::Pass)}}}}};

        Job doneCopy;
        doneCopy.id = freshId(); doneCopy.attempt = freshId(); doneCopy.runs = 1;
        doneCopy.kind = MediaKind::Image; doneCopy.mode = OutputMode::PhoneCopy;
        doneCopy.state = State::Completed; doneCopy.keep = false; doneCopy.writePhase = 2;
        doneCopy.device = src.adbDev;
        doneCopy.source = {storageRoot, storageRoot + "/DCIM/Camera/COPY_DONE.jpg", 120, 70, 203, 1715000000, "1715000000", false};
        {
            Store st(h2Dir);
            require(st.open() && st.write({halfOverwritten, doneReplace, doneCopy}), "seed H2 jobs");
        }

        Queue q2(h2Dir, media::Tools{}, src, std::make_shared<LocalImageProcessor>(), &src);
        require(q2.error().isEmpty(), "open H2 queue");

        // P0-9 assertions on writePhase==1 PhoneReplace:
        const auto &hw = q2.jobs()[0];
        require(!q2.canCancel(hw) && q2.cancel(hw.id).code == ActionCode::Blocked, "P0-9 writePhase==1 blocks cancel");
        require(!q2.canDiscardCache(hw) && q2.discardCache(hw.id).code == ActionCode::Rejected, "P0-9 writePhase==1 blocks discardCache");
        require(q2.removeBackup(hw.id).code == ActionCode::Rejected, "P0-9 writePhase==1 blocks removeBackup");
        require(q2.removeJob(hw.id).code == ActionCode::Blocked, "P0-9 writePhase==1 blocks removeJob");
        require(QFileInfo::exists(inputPath(h2Dir, hw)) && QFileInfo::exists(assetPath(h2Dir, hw)),
                "P0-9 writePhase==1 source.bin and asset untouched");

        // P0-9 assertions on Completed PhoneReplace with explicit backup:
        const auto &dr = q2.jobs()[1];
        require(!q2.canDiscardCache(dr), "P0-9 completed backup is not cleanable temp cache");
        require(q2.removeJob(dr.id).code == ActionCode::Blocked && QFileInfo::exists(inputPath(h2Dir, dr)),
                "P0-9 removeJob without includeBackup refuses to delete explicit backup");

        // P2-4 processed(): PhoneReplace matches adbResult; PhoneCopy is Saved (not Replaced).
        require(q2.processed(src.adbDev, replacedObs) == Processed::Replaced, "P2-4 processed recognizes adbResult");
        require(q2.processed(src.adbDev, doneCopy.source) == Processed::Saved, "P2-4 PhoneCopy is Saved not Replaced");

        // P1-3: PhoneCopy forces keep=false even if caller passes keep=true.
        const FileObservation fCopyA{storageRoot, storageRoot + "/DCIM/Camera/IMG_SAME.jpg", jpgBytes, 70, 301, 1715000000, "1715000000", false};
        const FileObservation fCopyB{storageRoot, storageRoot + "/DCIM/Other/IMG_SAME.jpg", jpgBytes, 70, 302, 1715000000, "1715000000", false};
        QString emojiName;
        for (int k = 0; k < 62; ++k) emojiName += u"\U0001F600"_s; // 62*4=248 UTF-8 bytes (<=255) & 124 UTF-16 code units -> +_PhoneShrink.jpg > 130 MaxSafeName!
        const FileObservation fEmoji{storageRoot, (storageRoot + "/DCIM/Camera/" + emojiName + ".jpg").toUtf8(), jpgBytes, 70, 303, 1715000000, "1715000000", false};
        const BrowseSelection copyBatch{src.adbDev, {fCopyA, fCopyB, fEmoji}, MediaKind::Image, 1, {}};
        const auto beforeCopy = q2.jobs().size();
        const auto rCopy = q2.enqueueImages(toSourceItems(copyBatch, MediaKind::Image), image::Preset::Balanced, h2Out, OutputMode::PhoneCopy, true);
        require(rCopy.code == ActionCode::Queued && q2.jobs().size() == beforeCopy + 3, "enqueue PhoneCopy batch");
        const auto &jA = q2.jobs()[beforeCopy];
        const auto &jB = q2.jobs()[beforeCopy + 1];
        const auto &jE = q2.jobs()[beforeCopy + 2];
        require(!jA.keep && !jB.keep && !jE.keep, "P1-3 PhoneCopy forces keep=false");
        require(jA.phoneTarget && jB.phoneTarget && jA.phoneTarget->name.compare(jB.phoneTarget->name, Qt::CaseInsensitive) != 0,
                "P1-7 intra-batch phoneTarget->name deduplicated");
        require(jE.phoneTarget && jE.phoneTarget->name.size() <= MaxSafeName && validPhoneTarget(jE),
                "P1-7 long surrogate-pair phoneTarget truncated cleanly within MaxSafeName");

        // P1-6: enqueueVideos dryRun=true returns NeedsConflictChoice with 0 side effects.
        const FileObservation fVid{storageRoot, storageRoot + "/DCIM/Dry/clip.mp4", 5000, 70, 304, 1715000000, "1715000000", false};
        const auto jobsBeforeDry = q2.jobs().size();
        const auto dry = q2.enqueueVideos(toSourceItems({src.adbDev, {fVid}, MediaKind::Video, 1, {{fVid.path, u"DCIM/Dry"_s}}}, MediaKind::Video),
                                          media::Settings{}, h2Out, OutputMode::Computer, true, {}, {}, nullptr, true);
        require(dry.code == ActionCode::NeedsConflictChoice && dry.exportChoices && dry.exportChoices->eligible == 1 &&
                q2.jobs().size() == jobsBeforeDry && !QFileInfo::exists(h2Out + u"/DCIM/Dry"_s),
                "P1-6 dryRun produces preview choices without enqueueing or creating folders");

        // P2-5: setDraftPreset preserves ruleVersion==3 PhotoOptions and updates target ext when format switches back.
        const FileObservation fV3{storageRoot, storageRoot + "/DCIM/Camera/v3.png", jpgBytes, 70, 305, 1715000000, "1715000000", false};
        image::PhotoOptions opts{image::PhotoEffort::Smaller, 1024, true};
        const auto v3Plan = image::makePhotoPlan(image::Format::Png, image::Format::WebP, false, 85, {}, 0, opts);
        require(v3Plan && v3Plan->ruleVersion == 3, "construct v3 plan");
        FrozenPhotos frozen{{fV3.path, v3Plan->toJson()}};
        require(q2.enqueueImages(toSourceItems({src.adbDev, {fV3}, MediaKind::Image, 1, {}}, MediaKind::Image),
                                 image::Preset::Balanced, h2Out, OutputMode::Computer, false, {}, &frozen).code == ActionCode::Queued,
                "enqueue v3 draft");
        const auto v3Id = q2.jobs().last().id;
        require(q2.setDraftPreset(v3Id, image::Preset::Compact).ok(), "update v3 WebP draft to Compact");
        const auto updatedV3 = image::Plan::fromJson(q2.jobs().last().plan);
        require(updatedV3 && updatedV3->ruleVersion == 3 && updatedV3->options == opts && updatedV3->jpegQuality == 75,
                "P2-5 setDraftPreset preserves ruleVersion==3 PhotoOptions");
        const FileObservation fJpgToPng{storageRoot, storageRoot + "/DCIM/Camera/switch.jpg", jpgBytes, 70, 306, 1715000000, "1715000000", false};
        const auto jpgToPngPlan = image::makePhotoPlan(image::Format::Jpeg, image::Format::Png, true, 0, {}, 0, opts);
        require(jpgToPngPlan.has_value(), "construct jpg->png v3 plan");
        FrozenPhotos frozen2{{fJpgToPng.path, jpgToPngPlan->toJson()}};
        require(q2.enqueueImages(toSourceItems({src.adbDev, {fJpgToPng}, MediaKind::Image, 1, {}}, MediaKind::Image),
                                 image::Preset::Balanced, h2Out, OutputMode::Computer, false, {}, &frozen2).code == ActionCode::Queued,
                "enqueue jpg->png draft");
        const auto swId = q2.jobs().last().id;
        require(q2.jobs().last().target.endsWith(u".png"_s, Qt::CaseInsensitive), "initial target is .png");
        require(q2.setDraftPreset(swId, image::Preset::Balanced).ok(), "switch jpg->png draft to Balanced (JPEG)");
        require(q2.jobs().last().target.endsWith(u".jpg"_s, Qt::CaseInsensitive),
                "P2-5 switching draft back to source format updates target extension to .jpg");

        // P0-10, P1-5, P2-1, P2-2: Window UI regressions.
        Window win2(q2, nullptr, h2Dir, h2Dir + u"/prefs.json"_s);
        win2.showHistory();
        auto *tbl2 = win2.findChild<QTableView *>(u"queueTable"_s);
        auto *cancelBtn = win2.findChild<QPushButton *>(u"queueCancel"_s);
        auto *previewBtn = win2.findChild<QPushButton *>(u"queuePreview"_s);
        auto *reportBtn = win2.findChild<QPushButton *>(u"queueReport"_s);
        auto *startBtn = win2.findChild<QPushButton *>(u"queueStart"_s);
        auto *tabs2 = win2.findChild<QTabBar *>(u"queueViews"_s);
        for (int r = 0; r < tbl2->model()->rowCount(); ++r) {
            tbl2->selectRow(r);
            QCoreApplication::processEvents();
            if (tbl2->model()->index(r, 0).data().toString() == u"VID_DONE.mp4"_s) break;
        }
        require(cancelBtn->text() == u"删除记录"_s && !previewBtn->isEnabled(),
                "P0-9/P2-2 completed history row shows 删除记录 and disables previewBtn");
        reportBtn->click();
        QCoreApplication::processEvents();
        auto *repDlg = win2.findChild<QDialog *>(u"queueReportWindow"_s);
        auto *repText = repDlg ? repDlg->findChild<QPlainTextEdit *>(u"queueReportText"_s) : nullptr;
        require(repText && repText->toPlainText().contains(u"[通过]"_s) && repText->toPlainText().contains(u"libx264"_s),
                "P2-1 video report renders Verdict::Pass as [通过] and displays encoder from plan");
        if (repDlg) repDlg->close();

        // P1-5: Switching tab back to Drafts refreshes startBtn to enabled "开始任务".
        tabs2->setCurrentIndex(0);
        QCoreApplication::processEvents();
        require(startBtn->text() == u"开始任务"_s && startBtn->isEnabled(),
                "P1-5 switching back to Drafts tab enables 开始任务 button");

        // P0-10: Cross-modal editDraftPreset survives QList<Job> reallocation (50 new jobs enqueued mid-modal).
        tbl2->selectRow(0);
        QCoreApplication::processEvents();
        const QString targetDraftId = jA.id;
        QTimer::singleShot(20, &win2, [&] {
            if (auto *dlg = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                QList<SourceItem> flood;
                for (int k = 0; k < 50; ++k) {
                    FileObservation fx{storageRoot, QByteArray("/storage/emulated/0/DCIM/Flood/f_") + QByteArray::number(k) + ".jpg",
                                       jpgBytes, 70, quint64(500 + k), 1715000000, "1715000000", false};
                    flood.push_back({MediaKind::Image, u"DCIM/Flood"_s, src.adbDev, fx, std::nullopt});
                }
                q2.enqueueImages(flood, image::Preset::Balanced, h2Out, OutputMode::Computer);
                if (auto *box = dlg->findChild<QComboBox *>(u"queuePresetChoice"_s))
                    box->setCurrentIndex(box->findData(int(image::Preset::High)));
                if (auto *save = dlg->findChild<QPushButton *>(u"queuePresetSave"_s)) save->click();
            }
        });
        win2.findChild<QPushButton *>(u"queueRetry"_s)->click();
        const auto itA = std::find_if(q2.jobs().cbegin(), q2.jobs().cend(), [&](const Job &x) { return x.id == targetDraftId; });
        require(itA != q2.jobs().cend() && itA->plan[u"jpegQuality"_s].toInt() == 92,
                "P0-10 cross-modal editDraftPreset survives Queue::jobs() reallocation without UAF");
    }
}

class TrackedVideoSource final : public Source {
public:
    DeviceRef adbDev{u"sess-f2"_s, "SER-F2", 1, Connection::Ready, u"F2Phone"_s};
    QString fixturePath;
    bool connected = true;
    int pulls = 0, replaces = 0, publishes = 0;
    std::function<void()> onAfterPull;

    bool current(const DeviceRef &d) const override { return connected && d.serial == adbDev.serial; }
    bool supportsReplace() const override { return true; }
    bool bindForRead(DeviceRef &d) const override {
        if (!connected || d.serial != adbDev.serial) return false;
        d = adbDev;
        return true;
    }
    bool bindForReplace(DeviceRef &d) const override { return bindForRead(d); }
    bool imageWriteAccepted(const DeviceRef &d, const FileObservation &, image::Format) const override { return current(d); }
    QString placementIssue(const DeviceRef &, const FileObservation &, const QString &, bool) const override { return {}; }
    void freezeDirectory(const DeviceRef &, const FileObservation &, AnchorDone cb) override {
        QTimer::singleShot(45, [cb = std::move(cb)] { cb({}, "70:88"); });
    }
    void pull(const Job &j, const QString &local, Done cb) override { pullTracked(j, local, std::move(cb), {}); }
    void pullTracked(const Job &, const QString &local, Done cb, Progress prog) override {
        ++pulls;
        QFile in(fixturePath);
        require(in.open(QIODevice::ReadOnly), "open tracked pull fixture");
        const QByteArray bytes = in.readAll();
        const quint64 total = quint64(bytes.size());
        QFile::remove(local);
        QFile out(local);
        require(out.open(QIODevice::WriteOnly | QIODevice::Truncate) && out.write(bytes) == bytes.size(), "write pulled local");
        out.close();
        if (prog) prog(0, total);
        QTimer::singleShot(25, [prog, total] { if (prog) prog(total / 4, total); });
        QTimer::singleShot(50, [prog, total] { if (prog) prog(total / 2, total); });
        QTimer::singleShot(75, [prog, total] { if (prog) prog((total * 3) / 4, total); });
        QTimer::singleShot(100, [this, prog, total, cb = std::move(cb)] {
            if (prog) prog(total, total);
            cb(PullResult{});
            if (onAfterPull) {
                auto hook = std::move(onAfterPull);
                hook();
            }
        });
    }
    void replace(const Job &j, const QString &file, Done cb, Phase phase) override {
        replaceTracked(j, file, std::move(cb), std::move(phase), {});
    }
    void replaceTracked(const Job &j, const QString &file, Done cb, Phase phase, Progress prog) override {
        ++replaces;
        const quint64 total = quint64(QFileInfo(file).size());
        if (phase) phase(u"写回手机"_s);
        if (prog) prog(0, total);
        QTimer::singleShot(25, [prog, total] { if (prog) prog(total / 3, total); });
        QTimer::singleShot(50, [prog, total] { if (prog) prog((total * 2) / 3, total); });
        QTimer::singleShot(80, [j, total, prog, cb = std::move(cb)] {
            if (prog) prog(total, total);
            auto obs = j.source;
            obs.bytes = total;
            cb({{}, false, GalleryRefresh::Requested, false, obs});
        });
    }
    void publish(const Job &j, const QString &file, MtpWriter::PublishRecord rec, Done cb, Phase phase, MtpWriter::PublishIntent intent) override {
        publishTracked(j, file, std::move(rec), std::move(cb), std::move(phase), std::move(intent), {});
    }
    void publishTracked(const Job &j, const QString &file, MtpWriter::PublishRecord, Done cb, Phase phase, MtpWriter::PublishIntent intent, Progress prog) override {
        ++publishes;
        if (intent && !intent()) { cb({u"intent failed"_s, true}); return; }
        const quint64 total = quint64(QFileInfo(file).size());
        if (phase) phase(u"写入手机副本"_s);
        if (prog) prog(0, total);
        QTimer::singleShot(25, [prog, total] { if (prog) prog(total / 3, total); });
        QTimer::singleShot(50, [prog, total] { if (prog) prog((total * 2) / 3, total); });
        QTimer::singleShot(80, [j, total, prog, cb = std::move(cb)] {
            if (prog) prog(total, total);
            auto obs = j.source;
            obs.bytes = total;
            cb({{}, false, GalleryRefresh::Requested, false, obs});
        });
    }
    void stop() override {}
};

void runF2Regressions(const QString &root) {
    const QString f2Root = root + u"/f2"_s;
    require(QDir().mkpath(f2Root + u"/.work/runtime"_s) &&
            QDir().mkpath(f2Root + u"/.work/home"_s) &&
            QDir().mkpath(f2Root + u"/.work/tmp"_s), "mkpath f2 work dirs");

    const RunPaths paths = RunPaths::locate();
    require(QFileInfo::exists(paths.ffmpeg) && QFileInfo::exists(paths.ffprobe) && QFileInfo::exists(paths.ffplay),
            "F2 bundled ffmpeg/ffprobe/ffplay must exist for real video & ffplay regressions");

    // Generate a real 4-second audio+video MP4 (~1.2 MB) used by both Suite 1 (full pipeline progress) and Suite 3 (real ffplay >3s).
    const QString sampleMp4 = f2Root + u"/sample-4s.mp4"_s;
    {
        QProcess gen;
        gen.setWorkingDirectory(f2Root);
        gen.setProcessEnvironment(paths.environment());
        gen.start(paths.ffmpeg, {
            u"-hide_banner"_s, u"-v"_s, u"error"_s, u"-nostdin"_s, u"-y"_s,
            u"-f"_s, u"lavfi"_s, u"-i"_s, u"testsrc2=size=640x360:rate=24:duration=4"_s,
            u"-f"_s, u"lavfi"_s, u"-i"_s, u"sine=frequency=440:duration=4"_s,
            u"-c:v"_s, u"libx264"_s, u"-preset"_s, u"ultrafast"_s, u"-crf"_s, u"10"_s,
            u"-pix_fmt"_s, u"yuv420p"_s, u"-c:a"_s, u"aac"_s, u"-b:a"_s, u"128k"_s,
            u"-movflags"_s, u"+faststart"_s, sampleMp4
        });
        require(gen.waitForFinished(25000) && gen.exitStatus() == QProcess::NormalExit && gen.exitCode() == 0,
                u"generate real 4s sample mp4: "_s + QString::fromUtf8(gen.readAllStandardError()));
    }
    const quint64 sampleBytes = quint64(QFileInfo(sampleMp4).size());
    require(sampleBytes > 256 * 1024, "generated 4s sample mp4 must be >256 KiB for multi-chunk SHA-256 progress");

    const media::Tools tools{f2Root, f2Root + u"/.work/runtime"_s, paths.ffmpeg, paths.ffprobe, paths.ffplay};
    const QByteArray storageRoot = "/storage/emulated/0";
    media::Settings fastVideo;
    fastVideo.encoder = u"libx264"_s;
    fastVideo.encoderPreset = u"ultrafast"_s;
    fastVideo.qualityLevel = media::PresetCompact;
    fastVideo.audio = media::Audio::Copy;
    fastVideo.metadata = true;
    fastVideo.phone = media::Phone::Preserve;

    // === F2 Suite 1: Full-pipeline Queue progress + progressCaption() ===
    {
        TrackedVideoSource src;
        src.fixturePath = sampleMp4;
        const QString qDir = f2Root + u"/suite1-queue"_s;
        const QString outDir = f2Root + u"/suite1-out"_s;
        require(QDir().mkpath(outDir), "mkpath suite1 out");
        Queue q(qDir, tools, src, std::make_shared<LocalImageProcessor>());
        require(q.error().isEmpty(), "suite1 Queue open");

        const FileObservation vReplace{storageRoot, storageRoot + "/DCIM/Camera/f2_replace.mp4", sampleBytes, 70, 601, 1715000000, "1715000000", false};
        const FileObservation vCopy{storageRoot, storageRoot + "/DCIM/Camera/f2_copy.mp4", sampleBytes, 70, 602, 1715000000, "1715000000", false};
        require(q.enqueueVideos(toSourceItems({src.adbDev, {vReplace}, MediaKind::Video, 1, {}}, MediaKind::Video),
                                fastVideo, outDir, OutputMode::PhoneReplace, false).code == ActionCode::Queued,
                "suite1 enqueue replace");
        require(q.enqueueVideos(toSourceItems({src.adbDev, {vCopy}, MediaKind::Video, 1, {}}, MediaKind::Video),
                                fastVideo, outDir, OutputMode::PhoneCopy, false).code == ActionCode::Queued,
                "suite1 enqueue copy");
        const QString repId = q.jobs()[0].id;
        const QString copyId = q.jobs()[1].id;

        bool sawPullPartial = false, sawOrigHashPartial = false, sawEncode = false;
        bool sawValidationIndeterminate = false, sawValidationRegression = false;
        bool sawOutHash = false, sawReplaceWritePartial = false, sawFreezeDir = false, sawCopyWritePartial = false;
        auto sampleProgress = [&] {
            const auto p = q.progress();
            if (p.phase.isEmpty()) return;
            const QString id = p.id;
            if ((p.phase.contains(u"读取"_s) || p.phase.contains(u"拉取"_s)) && p.unit == u"B"_s && p.done > 0 && p.done < p.total)
                sawPullPartial = true;
            if (p.phase == u"校验原文件"_s && p.unit == u"B"_s && p.done > 0 && p.done < p.total)
                sawOrigHashPartial = true;
            if (p.unit == u"s"_s && p.total > 0 && p.done > 0)
                sawEncode = true;
            if (p.phase.contains(u"校验输出"_s) || p.phase.contains(u"快速校验"_s) || p.phase.contains(u"校验视频"_s)) {
                if (p.total == 0.0) sawValidationIndeterminate = true;
                else if (p.done == 0.0 && p.total > 0.0) sawValidationRegression = true;
            }
            if (p.phase == u"校验压缩成品"_s && p.unit == u"B"_s && p.done > 0 && p.done <= p.total)
                sawOutHash = true;
            if (id == repId && p.phase.contains(u"写回"_s) && p.unit == u"B"_s && p.done > 0 && p.done < p.total)
                sawReplaceWritePartial = true;
            if (id == copyId && p.phase == u"绑定手机原目录"_s && p.total == 0.0)
                sawFreezeDir = true;
            if (id == copyId && p.phase.contains(u"副本"_s) && p.unit == u"B"_s && p.done > 0 && p.done < p.total)
                sawCopyWritePartial = true;
        };
        QObject::connect(&q, &Queue::advanced, &q, sampleProgress);
        QObject::connect(&q, &Queue::changed, &q, sampleProgress);
        QTimer poll;
        QObject::connect(&poll, &QTimer::timeout, &q, sampleProgress);
        poll.start(10);
        require(q.startBatch().code == ActionCode::Started, "suite1 startBatch");
        require(until([&] {
            sampleProgress();
            return !q.busy() && q.jobs()[0].state != State::Queued && q.jobs()[1].state != State::Queued;
        }, 40000), "suite1 queue settled");
        poll.stop();
        require(q.jobs()[0].state == State::Completed && q.jobs()[1].state == State::Completed,
                QStringLiteral("suite1 expected Completed; job0=(%1,%2) job1=(%3,%4)")
                    .arg(int(q.jobs()[0].state)).arg(q.jobs()[0].detail)
                    .arg(int(q.jobs()[1].state)).arg(q.jobs()[1].detail));

        require(sawPullPartial, "F-P0-01: ADB pullTracked emitted intermediate 0 < done < total progress");
        require(sawOrigHashPartial, "F-P0-02: original SHA-256 verification emitted 0 < done < total progress (not stuck at 0%)");
        require(sawEncode && !sawValidationRegression, "F-P0-02: video encode progressed and Validation never regressed 100%->0%");
        (void)sawValidationIndeterminate;
        require(sawOutHash, "F-P0-02: compressed output SHA-256 verification emitted byte progress");
        require(sawReplaceWritePartial && sawFreezeDir && sawCopyWritePartial,
                "F-P0-03: replace/freezeDirectory/publish emitted real byte & stage progress");

        // progressCaption() formatting & NaN/Inf safety:
        Progress bp;
        bp.phase = u"拉取视频"_s; bp.unit = u"B"_s;
        bp.done = 1.24 * 1024 * 1024 * 1024; bp.total = 3.40 * 1024 * 1024 * 1024;
        bp.speed = 42.5 * 1024 * 1024; bp.eta = 52.0;
        const QString bc = progressCaption(bp);
        require(bc.contains(u"拉取视频"_s) && bc.contains(u"36%"_s) && bc.contains(u"/s"_s) && bc.contains(u"剩余 00:52"_s),
                u"F-P0-01 progressCaption(B) formats bytes, percent, rate, and ETA: "_s + bc);

        Progress sp;
        sp.phase = u"压缩视频"_s; sp.unit = u"s"_s; sp.encoder = u"libx264"_s;
        sp.done = 64.0; sp.total = 100.0; sp.speed = 3.2; sp.eta = 18.0;
        const QString sc = progressCaption(sp);
        require(sc.contains(u"压缩视频"_s) && sc.contains(u"libx264"_s) && sc.contains(u"64%"_s) &&
                sc.contains(u"3.20x"_s) && sc.contains(u"剩余 00:18"_s),
                u"F-P0-01 progressCaption(s) formats encoder, percent, speed, and ETA: "_s + sc);

        Progress nanP;
        nanP.phase = u"异常样本"_s; nanP.unit = u"B"_s;
        nanP.done = std::numeric_limits<double>::quiet_NaN();
        nanP.total = std::numeric_limits<double>::infinity();
        nanP.speed = std::numeric_limits<double>::quiet_NaN();
        nanP.eta = std::numeric_limits<double>::infinity();
        const QString nc = progressCaption(nanP);
        require(nc == u"异常样本"_s && !nc.contains(u"nan"_s, Qt::CaseInsensitive) && !nc.contains(u"inf"_s, Qt::CaseInsensitive),
                u"F-P0-01 progressCaption guards NaN/Inf safely: "_s + nc);
    }

    // === F2 Suite 2: F-P0-10 Restart backup default regression ===
    {
        TrackedVideoSource src;
        const QString qDir = f2Root + u"/suite2-queue"_s;
        Queue q(qDir, tools, src, std::make_shared<LocalImageProcessor>());
        const QString prefPath = f2Root + u"/desktop-settings.json"_s;
        require(runtime::writeConnectionMode(prefPath, u"adb"_s), "writeConnectionMode creates minimal settings json");
        {
            QFile f(prefPath); require(f.open(QIODevice::ReadOnly), "read settings json");
            const auto obj = QJsonDocument::fromJson(f.readAll()).object();
            require(obj.value(u"connectionMode"_s).toString() == u"adb"_s && !obj.contains(u"keepBackup"_s) && !obj.contains(u"backup"_s),
                    "F-P0-10 fixture contains only connectionMode");
        }
        {
            Window win(q, nullptr, f2Root, prefPath, tools, true);
            require(win.keepsBackupByDefault(), "F-P0-10 missing keepBackup/backup keys must preserve defaultBackup=true");
        }
        writeFile(prefPath, R"({"connectionMode":"adb","keepBackup":false})");
        {
            Window win(q, nullptr, f2Root, prefPath, tools, true);
            require(!win.keepsBackupByDefault(), "explicit keepBackup=false respected");
        }
        writeFile(prefPath, R"({"connectionMode":"adb","backup":false})");
        {
            Window win(q, nullptr, f2Root, prefPath, tools, true);
            require(!win.keepsBackupByDefault(), "explicit legacy backup=false respected");
        }
    }

    // === F2 Suite 3: F-P0-11 REAL ffplay.exe >3s preview without ~2s pipe deadlock ===
    {
        const QString prevVideo = qEnvironmentVariable("SDL_VIDEODRIVER");
        const QString prevAudio = qEnvironmentVariable("SDL_AUDIODRIVER");
        qputenv("SDL_VIDEODRIVER", "dummy");
        qputenv("SDL_AUDIODRIVER", "dummy");
        const auto restoreEnv = qScopeGuard([&] {
            if (prevVideo.isEmpty()) qunsetenv("SDL_VIDEODRIVER"); else qputenv("SDL_VIDEODRIVER", prevVideo.toUtf8());
            if (prevAudio.isEmpty()) qunsetenv("SDL_AUDIODRIVER"); else qputenv("SDL_AUDIODRIVER", prevAudio.toUtf8());
        });

        TrackedVideoSource src;
        const QString playDir = f2Root + u"/suite3-ffplay"_s;
        Job reviewJob;
        reviewJob.id = freshId(); reviewJob.attempt = freshId(); reviewJob.runs = 1;
        reviewJob.kind = MediaKind::Video; reviewJob.mode = OutputMode::PhoneReplace;
        reviewJob.state = State::NeedsReview; reviewJob.keep = true;
        reviewJob.device = src.adbDev;
        reviewJob.source = {storageRoot, storageRoot + "/DCIM/Camera/review4k.mp4", sampleBytes * 2, 70, 610, 1715000000, "1715000000", false};
        reviewJob.plan = QJsonObject{{u"encoder"_s, u"libx264"_s}, {u"width"_s, 3840}, {u"height"_s, 2160}};
        const QString assetFile = assetPath(playDir, reviewJob);
        require(QDir().mkpath(QFileInfo(assetFile).absolutePath()), "mkpath suite3 asset");
        require(QFile::copy(sampleMp4, assetFile), "copy 4s mp4 to assetPath");
        const media::Cancel never{false};
        reviewJob.asset = observe(assetFile, never).stamp;
        {
            Store st(playDir);
            require(st.open() && st.write({reviewJob}), "seed suite3 NeedsReview job");
        }

        Queue playQ(playDir, tools, src, std::make_shared<LocalImageProcessor>());
        Window win(playQ, nullptr, f2Root, f2Root + u"/suite3-prefs.json"_s, tools, true);
        win.showQueue();
        auto *tbl = win.findChild<QTableView *>(u"queueTable"_s);
        auto *previewBtn = win.findChild<QPushButton *>(u"queuePreview"_s);
        auto *retryBtn = win.findChild<QPushButton *>(u"queueRetry"_s);
        require(tbl && previewBtn && retryBtn && tbl->model()->rowCount() == 1, "suite3 review row visible");
        tbl->selectRow(0);
        QCoreApplication::processEvents();
        require(previewBtn->isEnabled() && !retryBtn->isEnabled(),
                "F-P0-11/F-P0-12: NeedsReview enables preview and disables invalid Retry");

        auto *player = win.findChild<QProcess *>();
        require(player != nullptr, "locate Window reviewPlayer QProcess");
        QElapsedTimer playClock;
        playClock.start();
        previewBtn->click();
        require(until([&] { return player->state() == QProcess::Running; }, 4000),
                "F-P0-11: real ffplay.exe started cleanly");
        // Verify hideEvent when minimized does NOT kill the running ffplay process!
        QThread::msleep(400);
        QCoreApplication::processEvents();
        require(player->state() == QProcess::Running, "ffplay still running before minimize hideEvent");
        win.setWindowState(Qt::WindowMinimized);
        QHideEvent hideEv;
        QCoreApplication::sendEvent(&win, &hideEv);
        QCoreApplication::processEvents();
        require(player->state() == QProcess::Running, "F-P0-11: minimizing Queue::Window does not kill ffplay preview");

        // Must play through the entire 4s video and auto-exit cleanly (never deadlocking at ~2s stderr buffer full)!
        require(until([&] { return player->state() == QProcess::NotRunning; }, 14000),
                "F-P0-11: real ffplay.exe played 4s video past 2s and exited cleanly without pipe deadlock");
        require(playClock.elapsed() >= 2500 && player->exitStatus() == QProcess::NormalExit && player->exitCode() == 0,
                QStringLiteral("F-P0-11: real ffplay exitStatus=%1 exitCode=%2 elapsed=%3ms")
                    .arg(int(player->exitStatus())).arg(player->exitCode()).arg(playClock.elapsed()));
    }

    // === F2 Suite 4: F-P0-12 Queue data safety & P1 regressions ===
    {
        const QString jpgFile = makeSampleJpeg(f2Root + u"/suite4.jpg"_s);
        const quint64 jpgBytes = quint64(QFileInfo(jpgFile).size());
        const media::Cancel never{false};

        // 4a. removeBackup refuses NeedsReview & active restore() reference; removeJob(id, true) refuses active restore() reference.
        // 4b. discardCache on writePhase==1 PhoneCopy -> retry() rejected & queueRetry disabled.
        {
            TrackedVideoSource src;
            const QString qDir = f2Root + u"/suite4a-queue"_s;
            const auto seedFile = [&](const QString &p, const QByteArray &data) {
                require(QDir().mkpath(QFileInfo(p).absolutePath()), "mkpath 4a");
                writeFile(p, data);
                return observe(p, never).stamp;
            };

            Job nrJob;
            nrJob.id = freshId(); nrJob.attempt = freshId(); nrJob.runs = 1;
            nrJob.kind = MediaKind::Image; nrJob.mode = OutputMode::PhoneReplace;
            nrJob.state = State::NeedsReview; nrJob.keep = true; nrJob.device = src.adbDev;
            nrJob.source = {storageRoot, storageRoot + "/DCIM/Camera/nr_bkp.jpg", 128, 70, 701, 1715000000, "1715000000", false};
            nrJob.original = seedFile(inputPath(qDir, nrJob), QByteArray(128, 'N'));
            nrJob.backup = nrJob.original;
            nrJob.asset = seedFile(assetPath(qDir, nrJob), QByteArray(64, 'C'));

            Job doneWithRestore;
            doneWithRestore.id = freshId(); doneWithRestore.attempt = freshId(); doneWithRestore.runs = 1;
            doneWithRestore.kind = MediaKind::Image; doneWithRestore.mode = OutputMode::PhoneReplace;
            doneWithRestore.state = State::Completed; doneWithRestore.keep = true; doneWithRestore.writePhase = 2;
            doneWithRestore.device = src.adbDev;
            doneWithRestore.source = {storageRoot, storageRoot + "/DCIM/Camera/done_bkp.jpg", 128, 70, 702, 1715000000, "1715000000", false};
            doneWithRestore.original = seedFile(inputPath(qDir, doneWithRestore), QByteArray(128, 'D'));
            doneWithRestore.backup = doneWithRestore.original;

            Job activeRestore;
            activeRestore.id = freshId(); activeRestore.attempt = freshId();
            activeRestore.kind = MediaKind::Image; activeRestore.mode = OutputMode::Computer;
            activeRestore.state = State::Paused; activeRestore.backupJob = doneWithRestore.id;
            activeRestore.backupAttempt = doneWithRestore.attempt;
            activeRestore.target = f2Root + u"/restored-out.jpg"_s;
            activeRestore.source = doneWithRestore.source;
            activeRestore.original = doneWithRestore.original;

            Job copyPhase1;
            copyPhase1.id = freshId(); copyPhase1.attempt = freshId(); copyPhase1.runs = 1;
            copyPhase1.kind = MediaKind::Image; copyPhase1.mode = OutputMode::PhoneCopy;
            copyPhase1.state = State::Paused; copyPhase1.writePhase = 1; copyPhase1.device = src.adbDev;
            copyPhase1.source = {storageRoot, storageRoot + "/DCIM/Camera/copy_p1.jpg", 128, 70, 703, 1715000000, "1715000000", false};
            copyPhase1.phoneTarget = PhoneTarget{u"copy_p1_PhoneShrink.jpg"_s, {}, {}, false};
            copyPhase1.original = seedFile(inputPath(qDir, copyPhase1), QByteArray(128, 'P'));
            copyPhase1.asset = seedFile(assetPath(qDir, copyPhase1), QByteArray(64, 'Q'));

            { Store st(qDir); require(st.open() && st.write({nrJob, doneWithRestore, activeRestore, copyPhase1}), "seed 4a"); }
            Queue q(qDir, tools, src, std::make_shared<LocalImageProcessor>());
            require(q.removeBackup(nrJob.id).code == ActionCode::Rejected && QFileInfo::exists(inputPath(qDir, nrJob)),
                    "F-P0-12: removeBackup refuses NeedsReview job and preserves source.bin");
            require(q.retry(nrJob.id).code == ActionCode::Rejected, "F-P0-12: retry refuses NeedsReview job");
            require(q.removeBackup(doneWithRestore.id).code == ActionCode::Rejected && QFileInfo::exists(inputPath(qDir, doneWithRestore)),
                    "F-P0-12: removeBackup refuses Completed backup referenced by active restore job");
            require(q.removeJob(doneWithRestore.id, true).code == ActionCode::Blocked && QFileInfo::exists(inputPath(qDir, doneWithRestore)),
                    "F-P0-12: removeJob(id, true) refuses Completed backup referenced by active restore job");

            require(q.discardCache(copyPhase1.id).ok(), "discardCache succeeds on writePhase==1 PhoneCopy");
            const auto itCp = std::find_if(q.jobs().cbegin(), q.jobs().cend(), [&](const Job &x) { return x.id == copyPhase1.id; });
            require(itCp != q.jobs().cend() && itCp->state == State::Cancelled && itCp->writePhase == 1,
                    "discardCache preserves writePhase==1 on Cancelled PhoneCopy");
            require(q.retry(copyPhase1.id).code == ActionCode::Rejected,
                    "F-P0-12: retry rejects Cancelled writePhase==1 job (no infinite loop)");
            Window win(q, nullptr, f2Root, f2Root + u"/s4a-prefs.json"_s, tools, true);
            win.showHistory();
            auto *tbl = win.findChild<QTableView *>(u"queueTable"_s);
            auto *retryBtn = win.findChild<QPushButton *>(u"queueRetry"_s);
            for (int r = 0; r < tbl->model()->rowCount(); ++r) {
                tbl->selectRow(r);
                QCoreApplication::processEvents();
                if (tbl->model()->index(r, 0).data().toString() == u"copy_p1.jpg"_s) break;
            }
            require(!retryBtn->isEnabled(), "F-P0-12: Window disables queueRetry for Cancelled writePhase==1 job");
        }

        // 4c. USB disconnect during local encode does NOT kill Computer encode; resume reuses valid source.bin & recovers corrupt source.bin!
        {
            TrackedVideoSource src;
            src.fixturePath = sampleMp4;
            const QString qDir = f2Root + u"/suite4c-queue"_s;
            const QString outDir = f2Root + u"/suite4c-out"_s;
            require(QDir().mkpath(outDir), "mkpath 4c out");
            Queue q(qDir, tools, src, std::make_shared<LocalImageProcessor>());

            const FileObservation vid{storageRoot, storageRoot + "/DCIM/Camera/disconnect_safe.mp4", sampleBytes, 70, 710, 1715000000, "1715000000", false};
            require(q.enqueueVideos(toSourceItems({src.adbDev, {vid}, MediaKind::Video, 1, {}}, MediaKind::Video),
                                    fastVideo, outDir, OutputMode::Computer, false).code == ActionCode::Queued,
                    "enqueue disconnect-safe video");
            src.onAfterPull = [&] {
                src.connected = false;
                q.transportChanged();
            };
            require(q.startBatch().code == ActionCode::Started, "start disconnect-safe encode");
            require(until([&] { return !q.busy() && q.jobs().first().state == State::Completed; }, 30000),
                    "F-P0-12: USB disconnect after pull does NOT kill local video encode / Computer save");
            require(QFileInfo::exists(q.jobs().first().target), "Computer output saved cleanly despite USB disconnect during encode");

            // Resume with valid cached source.bin -> skips re-pull (pulls count unchanged)!
            src.connected = true;
            src.fixturePath = jpgFile;
            q.transportChanged();
            const FileObservation imgReuse{storageRoot, storageRoot + "/DCIM/Camera/reuse_src.jpg", jpgBytes, 70, 711, 1715000000, "1715000000", false};
            const FileObservation imgCorrupt{storageRoot, storageRoot + "/DCIM/Camera/corrupt_src.jpg", jpgBytes, 70, 712, 1715000000, "1715000000", false};
            const QString reuseDir = f2Root + u"/suite4c-reuse"_s;
            Job jReuse;
            jReuse.id = freshId(); jReuse.attempt = freshId(); jReuse.runs = 1;
            jReuse.kind = MediaKind::Image; jReuse.mode = OutputMode::Computer; jReuse.state = State::Paused;
            jReuse.device = src.adbDev; jReuse.source = imgReuse;
            jReuse.target = outDir + u"/reused.jpg"_s;
            jReuse.plan = image::makePlan(image::Format::Jpeg, image::Preset::Balanced)->toJson();
            const QString reuseIn = inputPath(reuseDir, jReuse);
            require(QDir().mkpath(QFileInfo(reuseIn).absolutePath()) && QFile::copy(jpgFile, reuseIn), "seed valid source.bin");
            jReuse.original = observe(reuseIn, never).stamp;

            Job jCorrupt;
            jCorrupt.id = freshId(); jCorrupt.attempt = freshId(); jCorrupt.runs = 1;
            jCorrupt.kind = MediaKind::Image; jCorrupt.mode = OutputMode::Computer; jCorrupt.state = State::Paused;
            jCorrupt.device = src.adbDev; jCorrupt.source = imgCorrupt;
            jCorrupt.target = outDir + u"/repulled.jpg"_s;
            jCorrupt.plan = image::makePlan(image::Format::Jpeg, image::Preset::Balanced)->toJson();
            jCorrupt.original = jReuse.original; // Stale stamp, but disk file intentionally missing/corrupted!
            jCorrupt.backup = jReuse.original;
            const QString corruptIn = inputPath(reuseDir, jCorrupt);
            require(QDir().mkpath(QFileInfo(corruptIn).absolutePath()), "mkpath corrupt dir");
            writeFile(corruptIn, "corrupted-short-bytes");

            { Store st(reuseDir); require(st.open() && st.write({jReuse, jCorrupt}), "seed reuse/corrupt jobs"); }
            const int pullsBefore = src.pulls;
            Queue qReuse(reuseDir, tools, src, std::make_shared<LocalImageProcessor>());
            require(qReuse.resume().code == ActionCode::Started, "resume reuse/corrupt queue");
            require(until([&] {
                return !qReuse.busy() && qReuse.jobs()[0].state == State::Completed && qReuse.jobs()[1].state == State::Completed;
            }, 15000), "both reuse and corrupt jobs completed");
            require(src.pulls == pullsBefore + 1,
                    "F-P0-12: valid source.bin skipped re-pull (0 pulls), while corrupt source.bin cleared stale stamp and re-pulled once");
        }

        // 4d. begin() non-fatal SQLite write error halts immediately (no tight infinite loop) and recovers via storeOpen()!
        {
            TrackedVideoSource src;
            src.fixturePath = jpgFile;
            const QString qDir = f2Root + u"/suite4d-sqlite"_s;
            const QString outDir = f2Root + u"/suite4d-out"_s;
            require(QDir().mkpath(outDir), "mkpath 4d out");
            Job j;
            j.id = freshId(); j.kind = MediaKind::Image; j.mode = OutputMode::Computer;
            j.state = State::Queued; j.draft = false; j.device = src.adbDev;
            j.source = {storageRoot, storageRoot + "/DCIM/Camera/sql_halt.jpg", jpgBytes, 70, 720, 1715000000, "1715000000", false};
            j.target = outDir + u"/sql_halt.jpg"_s;
            j.plan = image::makePlan(image::Format::Jpeg, image::Preset::Balanced)->toJson();
            { Store st(qDir); require(st.open() && st.write({j}), "seed 4d job"); }

            Queue q(qDir, tools, src, std::make_shared<LocalImageProcessor>());
            sqlite3 *aux = nullptr;
            const auto dbPath = (qDir + u"/queue.sqlite"_s).toUtf8();
            require(sqlite3_open(dbPath.constData(), &aux) == SQLITE_OK, "open 4d sqlite");
            require(sqlite3_exec(aux, "CREATE TRIGGER f2_begin_abort BEFORE UPDATE ON jobs BEGIN SELECT RAISE(ABORT, 'f2-begin-fail'); END;",
                                 nullptr, nullptr, nullptr) == SQLITE_OK, "install BEFORE UPDATE abort trigger");
            require(q.resume().code == ActionCode::Started, "trigger begin() against aborting SQLite");
            require(until([&] { return q.paused() && !q.busy() && !q.error().isEmpty(); }, 3000),
                    "F-P0-12: begin() SQLite write failure immediately halts queue without infinite loop");
            require(q.storeOpen() && src.pulls == 0, "transient SQLite error keeps storeOpen()==true and starts 0 pulls");

            Window win(q, nullptr, f2Root, f2Root + u"/s4d-prefs.json"_s, tools, true);
            auto *startBtn = win.findChild<QPushButton *>(u"queueStart"_s);
            require(startBtn && startBtn->isEnabled(), "F2 Window keeps startBtn enabled after transient SQLite error");

            require(sqlite3_exec(aux, "DROP TRIGGER f2_begin_abort;", nullptr, nullptr, nullptr) == SQLITE_OK, "drop trigger");
            sqlite3_close(aux);
            require(q.resume().code == ActionCode::Started, "resume after transient SQLite error clears");
            require(until([&] { return !q.busy() && q.jobs().first().state == State::Completed; }, 10000),
                    "queue recovers and completes cleanly after transient SQLite write error");
        }

        // 4e. assessImages(BrowseSelection) preserves sourceFolders/kind/generation/writeAnchors;
        //     resolveComputerTarget sanitizes illegal segments without flattening;
        //     ADB<->MTP dedup normalizes volume prefixes; cancel() preserves keep; non-Computer enqueueImages NeedsConflictChoice.
        {
            TrackedVideoSource src;
            const QString qDir = f2Root + u"/suite4e-queue"_s;
            const QString outDir = f2Root + u"/suite4e-out"_s;
            require(QDir().mkpath(outDir), "mkpath 4e out");
            Queue q(qDir, tools, src, std::make_shared<LocalImageProcessor>());

            const FileObservation fImg{storageRoot, storageRoot + "/DCIM/Trip/a.jpg", jpgBytes, 70, 730, 1715000000, "1715000000", false};
            const FileObservation fGif{storageRoot, storageRoot + "/DCIM/Trip/b.gif", 1024, 70, 731, 1715000000, "1715000000", false};
            BrowseSelection sel;
            sel.device = src.adbDev;
            sel.files = {fImg, fGif};
            sel.kind = MediaKind::Image;
            sel.generation = 42;
            sel.sourceFolders.insert(fImg.path, u"DCIM/Trip:2026?/CON/Sub"_s);
            sel.writeAnchors.insert(fImg.path, "70:999");
            const auto adm = q.assessImages(sel, true, true);
            require(adm.eligible.files.size() == 1 && adm.excluded.size() == 1 &&
                    adm.eligible.kind == MediaKind::Image && adm.eligible.generation == 42 &&
                    adm.eligible.sourceFolders.value(fImg.path) == u"DCIM/Trip:2026?/CON/Sub"_s &&
                    adm.eligible.writeAnchors.value(fImg.path) == "70:999",
                    "F2 P1: assessImages(BrowseSelection) preserves sourceFolders, kind, generation, and writeAnchors");

            const auto items = toSourceItems(adm.eligible, MediaKind::Image);
            require(q.enqueueImages(items, image::Preset::Balanced, outDir, OutputMode::Computer).code == ActionCode::Queued,
                    "enqueue image with illegal subfolder segment");
            const QString target = q.jobs().last().target;
            require(target.contains(u"/DCIM/"_s) && target.contains(u"/Sub/"_s) && target.contains(u"/_CON/"_s),
                    u"F2 P1: resolveComputerTarget sanitizes illegal/reserved segments without flattening tree: "_s + target);

            // Cross-transport dedup normalizes Chinese/English volume prefixes ("内部共享存储/" == "Internal shared storage/"):
            const FileObservation fVol{storageRoot, storageRoot + "/DCIM/Camera/vol_norm.jpg", jpgBytes, 70, 732, 1715000000, "1715000000", false};
            const BrowseSelection adbVol{src.adbDev, {fVol}, MediaKind::Image, 1, {{fVol.path, u"内部共享存储/DCIM/Camera"_s}}};
            require(q.enqueueImages(toSourceItems(adbVol, MediaKind::Image), image::Preset::Balanced, outDir, OutputMode::PhoneReplace, true).code == ActionCode::Queued,
                    "enqueue ADB PhoneReplace with Chinese volume prefix");
            const QString volJobId = q.jobs().last().id;
            const MtpDeviceRef mtpDev{{"SER-F2", "PNP-F2", "F2Phone"}, u"mtp-f2"_s, Connection::Ready};
            const MtpSnapshot mtpVol{{"vol", "dir", "puid-vol", QByteArray(16, 'v')}, u"vol_norm.jpg"_s, u"2026-01-01T00:00:00Z"_s, u"jpeg"_s, jpgBytes};
            const MtpSelection mtpVolSel{mtpDev, {mtpVol}, MediaKind::Image, 1, {{u"puid-vol"_s, u"Internal shared storage/DCIM/Camera"_s}}};
            require(q.enqueueImages(toSourceItems(mtpVolSel, MediaKind::Image), image::Preset::Balanced, outDir, OutputMode::Computer).code == ActionCode::Rejected,
                    "F2 P1: ADB<->MTP dedup normalizes 内部共享存储 vs Internal shared storage prefixes");

            // non-Computer enqueueImages returns NeedsConflictChoice when queue-side issues arise (duplicate in multi-select):
            const FileObservation fNew{storageRoot, storageRoot + "/DCIM/Camera/fresh_copy.jpg", jpgBytes, 70, 733, 1715000000, "1715000000", false};
            const BrowseSelection dupBatch{src.adbDev, {fVol, fNew}, MediaKind::Image, 1, {}};
            const auto nonCompChoice = q.enqueueImages(toSourceItems(dupBatch, MediaKind::Image), image::Preset::Balanced, outDir, OutputMode::PhoneCopy, false);
            require(nonCompChoice.code == ActionCode::NeedsConflictChoice && nonCompChoice.exportChoices &&
                    nonCompChoice.exportChoices->eligible == 1 && nonCompChoice.exportChoices->issues.size() == 1,
                    "F2 P1: non-Computer enqueueImages returns NeedsConflictChoice on queue-side issues");

            // cancel() on a non-draft PhoneReplace job preserves j.keep == true (so retry still retains backup):
            q.pause();
            require(q.startBatch().code == ActionCode::Started, "admit PhoneReplace draft before cancel");
            q.pause();
            require(until([&] { return !q.busy(); }, 4000), "pause admitted batch");
            require(q.cancel(volJobId).ok(), "cancel non-draft PhoneReplace job");
            const auto itVol = std::find_if(q.jobs().cbegin(), q.jobs().cend(), [&](const Job &x) { return x.id == volJobId; });
            require(itVol != q.jobs().cend() && itVol->state == State::Cancelled && itVol->keep,
                    "F2 P1: cancel() preserves j.keep on PhoneReplace job");
        }
        // Cache usage breakdown & safe bulk cleanup (cleanable backups/temp/orphans vs protected NeedsReview & writePhase==1):
        {
            TrackedVideoSource src;
            const QString cacheWs = f2Root + u"/suite-cache-clean"_s;
            QDir().mkpath(cacheWs);
            auto mkBlob = [](const QString &p, int sz) {
                QDir().mkpath(QFileInfo(p).absolutePath());
                QFile f(p);
                require(f.open(QIODevice::WriteOnly), "create cache fixture file");
                f.write(QByteArray(sz, 'C'));
            };

            // 1. Completed PhoneReplace backup (cleanable backup: 8192 B)
            const QString idDone = freshId(), attDone = freshId();
            Job jDone;
            jDone.id = idDone; jDone.mode = OutputMode::PhoneReplace; jDone.state = State::Completed;
            jDone.attempt = attDone; jDone.keep = true; jDone.writePhase = 2; jDone.workDirectory = cacheWs;
            jDone.device = src.adbDev; jDone.source = {storageRoot, storageRoot + "/DCIM/done.mp4", 8192, 1, 1, 1, "1"};
            jDone.backup = Stamp{8192, QByteArray(32, 'a')};
            const QString doneBkp = cacheWs + u"/jobs/"_s + idDone + u'/' + attDone + u"/source.bin"_s;
            mkBlob(doneBkp, 8192);

            // 2. Failed writePhase==0 job (cleanable temp: 4096 + 2048 = 6144 B)
            const QString idFail = freshId(), attFail = freshId();
            Job jFail;
            jFail.id = idFail; jFail.mode = OutputMode::Computer; jFail.state = State::Failed;
            jFail.attempt = attFail; jFail.writePhase = 0; jFail.workDirectory = cacheWs;
            jFail.device = src.adbDev; jFail.source = {storageRoot, storageRoot + "/DCIM/fail.mp4", 4096, 1, 2, 1, "1"};
            mkBlob(cacheWs + u"/jobs/"_s + idFail + u'/' + attFail + u"/source.bin"_s, 4096);
            mkBlob(cacheWs + u"/jobs/"_s + idFail + u'/' + attFail + u"/output.mp4"_s, 2048);

            // 3. Protected NeedsReview job (16384 + 3072 = 19456 B)
            const QString idRev = freshId(), attRev = freshId();
            Job jRev;
            jRev.id = idRev; jRev.mode = OutputMode::PhoneReplace; jRev.state = State::NeedsReview;
            jRev.attempt = attRev; jRev.keep = true; jRev.previewBeforeWrite = true; jRev.writePhase = 0; jRev.workDirectory = cacheWs;
            jRev.device = src.adbDev; jRev.source = {storageRoot, storageRoot + "/DCIM/rev.mp4", 16384, 1, 3, 1, "1"};
            jRev.backup = Stamp{16384, QByteArray(32, 'b')};
            const QString revSrc = cacheWs + u"/jobs/"_s + idRev + u'/' + attRev + u"/source.bin"_s;
            const QString revOut = cacheWs + u"/jobs/"_s + idRev + u'/' + attRev + u"/output.mp4"_s;
            mkBlob(revSrc, 16384);
            mkBlob(revOut, 3072);

            // 4. Protected mid-replace writePhase==1 job (12288 B)
            const QString idMid = freshId(), attMid = freshId();
            Job jMid;
            jMid.id = idMid; jMid.mode = OutputMode::PhoneReplace; jMid.state = State::Paused;
            jMid.attempt = attMid; jMid.keep = true; jMid.writePhase = 1; jMid.workDirectory = cacheWs;
            jMid.device = src.adbDev; jMid.source = {storageRoot, storageRoot + "/DCIM/mid.mp4", 12288, 1, 4, 1, "1"};
            jMid.backup = Stamp{12288, QByteArray(32, 'c')};
            const QString midSrc = cacheWs + u"/jobs/"_s + idMid + u'/' + attMid + u"/source.bin"_s;
            mkBlob(midSrc, 12288);

            {
                Store s(cacheWs);
                require(s.open(), "open cache clean store");
                require(s.write({jDone, jFail, jRev, jMid}), "seed cache usage jobs");
            }
            Queue qCache(cacheWs, tools, src);
            // 5. Unreferenced orphan file created after startup sweep (1024 B)
            const QString orphanFile = cacheWs + u"/jobs/"_s + freshId() + u'/' + freshId() + u"/stray.bin"_s;
            mkBlob(orphanFile, 1024);

            const auto u0 = qCache.cacheUsage();
            require(u0.backupCount == 1 && u0.backupBytes == 8192, "cacheUsage counts completed backup");
            require(u0.tempJobCount == 1 && u0.orphanBytes == 1024 && u0.tempBytes == 6144 + 1024,
                    "cacheUsage counts failed temp + orphan bytes");
            require(u0.protectedCount == 2 && u0.protectedBytes == 19456 + 12288,
                    "cacheUsage protects NeedsReview and writePhase==1 replace files");
            require(u0.totalBytes() == qCache.cachedBytes(), "cacheUsage total matches cachedBytes()");

            // Clean ONLY temp+orphans first: completed backup & protected jobs stay untouched.
            const auto rTemp = qCache.cleanCache(false, true);
            require(rTemp.freedBytes == 6144 + 1024 && rTemp.tempJobsCleared == 1 && rTemp.backupsRemoved == 0 && rTemp.failedItems == 0,
                    "cleanCache(false, true) removes failed temp + orphan only");
            require(QFileInfo::exists(doneBkp), "completed backup preserved");
            require(!QFileInfo::exists(orphanFile), "orphan removed");

            // Clean backups next: completed backup removed, NeedsReview & writePhase==1 remain intact!
            const auto rBkp = qCache.cleanCache(true, false);
            require(rBkp.freedBytes == 8192 && rBkp.backupsRemoved == 1 && rBkp.failedItems == 0,
                    "cleanCache(true, false) removes completed backup");
            require(!QFileInfo::exists(doneBkp), "completed backup deleted");
            require(QFileInfo::exists(revSrc) && QFileInfo::exists(revOut) && QFileInfo::exists(midSrc),
                    "protected NeedsReview and writePhase==1 files untouched by cleanCache");
            const auto u1 = qCache.cacheUsage();
            require(u1.backupBytes == 0 && u1.tempBytes == 0 && u1.protectedBytes == 19456 + 12288,
                    "post-clean cacheUsage leaves only protected bytes");
        }

        // Cross-directory cache accounting, orphan blind-spot, offline history tolerance, validation & crash sweep:
        {
            TrackedVideoSource src;
            const QString multiBase = f2Root + u"/suite-multi-cache"_s;
            const QString workRoot = multiBase + u"/work"_s;
            const QString runtimeDir = workRoot + u"/runtime"_s;
            const QString defaultWs = runtimeDir + u"/queue"_s;
            const QString histDir = multiBase + u"/cache-hist"_s;
            const QString histThumbOnly = multiBase + u"/cache-thumb-only"_s;
            const QString newDir = multiBase + u"/cache-new"_s;
            const QString offlineDir = u"Z:/phoneshrink-offline-drive-missing"_s;
            require(QDir().mkpath(defaultWs) && QDir().mkpath(workRoot + u"/tmp"_s) &&
                    QDir().mkpath(histDir) && QDir().mkpath(histThumbOnly) && QDir().mkpath(newDir),
                    "mkpath multi-cache dirs");

            // 1. Validate work directory rules: reject root, >140 chars, jobs/thumbs-v1 nesting, missing dir.
            require(!validateWorkDirectory(u"C:/"_s, defaultWs, runtimeDir).isEmpty(), "reject drive root");
            const QString over140 = multiBase + u'/' + QString(qMax<qsizetype>(145 - multiBase.size(), 10), u'a');
            require(!validateWorkDirectory(over140, defaultWs, runtimeDir).isEmpty(), "reject >140 char work dir");
            const QString nestedJobs = newDir + u"/jobs"_s;
            const QString nestedSub = nestedJobs + u"/sub"_s;
            const QString nestedThumbs = newDir + u"/thumbs-v1"_s;
            require(QDir().mkpath(nestedSub) && QDir().mkpath(nestedThumbs), "mkpath nesting probes");
            require(!validateWorkDirectory(nestedJobs, defaultWs, runtimeDir, {newDir}).isEmpty(), "reject jobs dir");
            require(!validateWorkDirectory(nestedSub, defaultWs, runtimeDir, {newDir}).isEmpty(), "reject subdir under jobs");
            require(!validateWorkDirectory(nestedThumbs, defaultWs, runtimeDir, {newDir}).isEmpty(), "reject thumbs-v1 dir");
            require(!validateWorkDirectory(runtimeDir + u"/thumbs-v1"_s, defaultWs, runtimeDir).isEmpty(), "reject default thumbs-v1");
            require(!validateWorkDirectory(multiBase + u"/does-not-exist"_s, defaultWs, runtimeDir).isEmpty(), "reject missing dir");
            require(validateWorkDirectory(newDir, defaultWs, runtimeDir, {histDir}).isEmpty(), "accept valid clean dir");
            require(validateWorkDirectory(defaultWs, defaultWs, runtimeDir).isEmpty(), "accept default workspace");
            require(validateWorkDirectory(runtimeDir, defaultWs, runtimeDir).isEmpty(), "F6-P1-A2: accept default runtime dir");
            require(!validateWorkDirectory(u"//server/share"_s, defaultWs, runtimeDir).isEmpty(),
                    "F6-P0-02: reject UNC share root without subdirectory");
            {
                const QString dirtyDir = multiBase + u"/user-work-folder"_s;
                require(QDir().mkpath(dirtyDir), "mkpath dirty user dir");
                writeFile(dirtyDir + u"/personal-doc.txt"_s, "important user file");
                require(!validateWorkDirectory(dirtyDir, defaultWs, runtimeDir).isEmpty(),
                        "F6-P0-02: reject non-empty directory containing unrelated user files");
                require(runtime::ensureCacheMarker(dirtyDir), "stamp .phoneshrink-cache marker");
                require(validateWorkDirectory(dirtyDir, defaultWs, runtimeDir).isEmpty(),
                        "F6-P0-02: accept directory carrying .phoneshrink-cache ownership marker");
                const QString fileJobsDir = multiBase + u"/jobs-as-file-dir"_s;
                require(QDir().mkpath(fileJobsDir), "mkpath fileJobsDir");
                writeFile(fileJobsDir + u"/jobs"_s, "not a directory");
                require(!validateWorkDirectory(fileJobsDir, defaultWs, runtimeDir).isEmpty(),
                        "F6-P0-02: reject directory where jobs is a regular file");
                const QString fileThumbsDir = multiBase + u"/thumbs-as-file-dir"_s;
                require(QDir().mkpath(fileThumbsDir), "mkpath fileThumbsDir");
                writeFile(fileThumbsDir + u"/thumbs-v1"_s, "not a directory");
                require(!validateWorkDirectory(fileThumbsDir, defaultWs, runtimeDir).isEmpty(),
                        "F6-P0-02: reject directory where thumbs-v1 is a regular file");
            }
            QDir(nestedJobs).removeRecursively();
            QDir(nestedThumbs).removeRecursively();

            auto mkBlob = [](const QString &p, int sz) {
                QDir().mkpath(QFileInfo(p).absolutePath());
                QFile f(p);
                require(f.open(QIODevice::WriteOnly), "create multi-cache fixture file");
                f.write(QByteArray(sz, 'M'));
            };

            // 2. Seed jobs across defaultWs and histDir (newDir has NO DB jobs at all!).
            const QString defBkpId = freshId(), defBkpAtt = freshId();
            const QString defProtId = freshId(), defProtAtt = freshId();
            const QString histBkpId = freshId(), histBkpAtt = freshId();
            const QString histFailId = freshId(), histFailAtt = freshId();
            const QString defBkpFile = defaultWs + u"/jobs/"_s + defBkpId + u'/' + defBkpAtt + u"/source.bin"_s;
            const QString defProtFile = defaultWs + u"/jobs/"_s + defProtId + u'/' + defProtAtt + u"/source.bin"_s;
            const QString histBkpFile = histDir + u"/jobs/"_s + histBkpId + u'/' + histBkpAtt + u"/source.bin"_s;
            const QString histFailFile = histDir + u"/jobs/"_s + histFailId + u'/' + histFailAtt + u"/source.bin"_s;
            mkBlob(defBkpFile, 8192);
            mkBlob(defProtFile, 4096);
            mkBlob(histBkpFile, 6144);
            mkBlob(histFailFile, 3072);
            {
                Store s(defaultWs);
                require(s.open(), "open multi-cache store");
                Job jDefBkp; jDefBkp.id = defBkpId; jDefBkp.mode = OutputMode::PhoneReplace; jDefBkp.state = State::Completed;
                jDefBkp.attempt = defBkpAtt; jDefBkp.keep = true; jDefBkp.writePhase = 2;
                jDefBkp.device = src.adbDev; jDefBkp.source = {storageRoot, storageRoot + "/DCIM/m1.mp4", 8192, 1, 11, 1, "1"};
                jDefBkp.backup = Stamp{8192, QByteArray(32, '1')};

                Job jDefProt; jDefProt.id = defProtId; jDefProt.mode = OutputMode::PhoneReplace; jDefProt.state = State::NeedsReview;
                jDefProt.attempt = defProtAtt; jDefProt.keep = true; jDefProt.previewBeforeWrite = true; jDefProt.writePhase = 0;
                jDefProt.device = src.adbDev; jDefProt.source = {storageRoot, storageRoot + "/DCIM/m2.mp4", 4096, 1, 12, 1, "1"};
                jDefProt.backup = Stamp{4096, QByteArray(32, '2')};

                Job jHistBkp; jHistBkp.id = histBkpId; jHistBkp.mode = OutputMode::PhoneReplace; jHistBkp.state = State::Completed;
                jHistBkp.attempt = histBkpAtt; jHistBkp.keep = true; jHistBkp.writePhase = 2; jHistBkp.workDirectory = histDir;
                jHistBkp.device = src.adbDev; jHistBkp.source = {storageRoot, storageRoot + "/DCIM/m3.mp4", 6144, 1, 13, 1, "1"};
                jHistBkp.backup = Stamp{6144, QByteArray(32, '3')};

                Job jHistFail; jHistFail.id = histFailId; jHistFail.mode = OutputMode::Computer; jHistFail.state = State::Failed;
                jHistFail.attempt = histFailAtt; jHistFail.writePhase = 0; jHistFail.workDirectory = histDir;
                jHistFail.device = src.adbDev; jHistFail.source = {storageRoot, storageRoot + "/DCIM/m4.mp4", 3072, 1, 14, 1, "1"};

                require(s.write({jDefBkp, jDefProt, jHistBkp, jHistFail}), "seed multi-cache jobs");
            }

            Queue qMulti(defaultWs, tools, src);
            qMulti.setKnownWorkDirectories({histDir, histThumbOnly, offlineDir});
            require(qMulti.setNewWorkDirectory(newDir) && qMulti.usingCustomWorkDirectory(), "switch newWorkDirectory to newDir");

            // 3. Plant orphans in newDir (NO DB jobs!), histDir, and histThumbOnly (+ thumb in histThumbOnly).
            const QString newOrphan = newDir + u"/jobs/"_s + freshId() + u'/' + freshId() + u"/stray.bin"_s;
            const QString histOrphan = histDir + u"/jobs/"_s + freshId() + u'/' + freshId() + u"/stray.bin"_s;
            const QString thumbOnlyOrphan = histThumbOnly + u"/jobs/"_s + freshId() + u'/' + freshId() + u"/stray.bin"_s;
            const QString thumbOnlyPng = histThumbOnly + u"/thumbs-v1/"_s + QString(64, u'f') + u".png"_s;
            mkBlob(newOrphan, 2048);
            mkBlob(histOrphan, 1024);
            mkBlob(thumbOnlyOrphan, 1024);
            mkBlob(thumbOnlyPng, 512);

            const auto uAll = qMulti.cacheUsage();
            require(uAll.backupCount == 2 && uAll.backupBytes == 8192 + 6144,
                    "cacheUsage aggregates backups across default + historical dirs");
            require(uAll.tempJobCount == 1 && uAll.orphanBytes == 2048 + 1024 + 1024 &&
                    uAll.tempBytes == 3072 + 2048 + 1024 + 1024,
                    "cacheUsage counts newDir orphan (zero DB jobs!) + hist temp + hist orphans");
            require(uAll.protectedCount == 1 && uAll.protectedBytes == 4096,
                    "cacheUsage counts protected NeedsReview job");
            require(uAll.directories.size() == 4, "cacheUsage lists all 4 non-zero online directories and skips offline dir");

            // 4. Clean temp+orphans across all dirs: newDir orphan & hist temp/orphans removed; backups & protected stay.
            const auto cTemp = qMulti.cleanCache(false, true);
            require(cTemp.freedBytes == 3072 + 2048 + 1024 + 1024 && cTemp.tempJobsCleared == 1 && cTemp.failedItems == 0,
                    "cleanCache(false, true) sweeps temp & orphans across newDir + hist dirs");
            require(!QFileInfo::exists(newOrphan) && !QFileInfo::exists(histOrphan) &&
                    !QFileInfo::exists(thumbOnlyOrphan) && !QFileInfo::exists(histFailFile),
                    "all temp/orphan files across all dirs deleted");
            require(QFileInfo::exists(defBkpFile) && QFileInfo::exists(histBkpFile) && QFileInfo::exists(defProtFile),
                    "backups and protected files untouched during temp-only clean");
            // histThumbOnly STILL has thumbs-v1 png -> must NOT be pruned yet; offlineDir must NOT be pruned!
            require(qMulti.knownWorkDirectories().contains(runtime::canonicalLocalPath(histThumbOnly), Qt::CaseInsensitive),
                    "history dir with remaining thumbnail stays tracked");
            require(qMulti.knownWorkDirectories().contains(runtime::canonicalLocalPath(offlineDir), Qt::CaseInsensitive),
                    "offline history dir preserved for later reconnect");

            // 5. Remove thumbnail from histThumbOnly and prune -> auto-removed while offline & active remain!
            require(QFile::remove(thumbOnlyPng), "remove histThumbOnly png");
            require(qMulti.pruneEmptyHistoryDirectories(), "pruneEmptyHistoryDirectories removes empty online history dir");
            require(!qMulti.knownWorkDirectories().contains(runtime::canonicalLocalPath(histThumbOnly), Qt::CaseInsensitive),
                    "empty unreferenced history dir pruned automatically");
            require(qMulti.knownWorkDirectories().contains(runtime::canonicalLocalPath(offlineDir), Qt::CaseInsensitive),
                    "offline history dir still preserved after prune");

            // 6. Clean backups across default + historical dirs; protected NeedsReview stays untouched!
            const auto cBkp = qMulti.cleanCache(true, false);
            require(cBkp.freedBytes == 8192 + 6144 && cBkp.backupsRemoved == 2 && cBkp.failedItems == 0,
                    "cleanCache(true, false) deletes completed backups in both default & historical dirs");
            require(!QFileInfo::exists(defBkpFile) && !QFileInfo::exists(histBkpFile) && QFileInfo::exists(defProtFile),
                    "multi-dir backups deleted while NeedsReview remains protected");

            // 7. Startup crash-orphan sweep across runtime/, newDir, and marked histDir without touching jobs/, thumbs-v1/,
            //    unmarked directories, regular files, non-6-char dirs, or NTFS junctions!
            require(runtime::ensureCacheMarker(histDir), "mark histDir as owned PhoneShrink cache");
            const QString unmarkedDir = multiBase + u"/unmarked-user-dir"_s;
            require(QDir().mkpath(unmarkedDir), "mkpath unmarked dir");
            const QString prefsPath = runtimeDir + u"/desktop-settings.json"_s;
            {
                QJsonObject cfg;
                cfg[u"workDirectory"_s] = newDir;
                cfg[u"knownWorkDirectories"_s] = QJsonArray{histDir, newDir, offlineDir, unmarkedDir};
                writeFile(prefsPath, QJsonDocument(cfg).toJson());
            }
            const QStringList sweepTargets{runtimeDir, newDir, histDir};
            const QStringList crashNames{u"view-abc123"_s, u"mtp-view-def456"_s, u"trial-input-ghi789"_s,
                                         u"image-trial-jkl012"_s, u"media-job-mno345"_s};
            for (const auto &rootDir : sweepTargets) {
                for (const auto &cn : crashNames) mkBlob(rootDir + u'/' + cn + u"/tmp.bin"_s, 64);
                mkBlob(rootDir + u"/jobs/keep.dat"_s, 32);
                mkBlob(rootDir + u"/thumbs-v1/keep.png"_s, 32);
                mkBlob(rootDir + u"/user-keep.txt"_s, 32);
            }
            // Plant F6-P0-02 protected probes: regular file matching prefix, non-6-char dir, unmarked dir scratch!
            writeFile(newDir + u"/view-111111"_s, "regular-file-not-a-dir");
            mkBlob(newDir + u"/view-project/keep.txt"_s, 24);
            mkBlob(unmarkedDir + u"/view-abc123/keep.txt"_s, 24);
            mkBlob(workRoot + u"/tmp/adb-pull-xyz"_s, 16);
            runtime::sweepCrashOrphans(workRoot, prefsPath);
            for (const auto &rootDir : sweepTargets) {
                for (const auto &cn : crashNames)
                    require(!QFileInfo::exists(rootDir + u'/' + cn), "sweepCrashOrphans removes crash dir in all cache roots");
                require(QFileInfo::exists(rootDir + u"/jobs/keep.dat"_s) &&
                        QFileInfo::exists(rootDir + u"/thumbs-v1/keep.png"_s) &&
                        QFileInfo::exists(rootDir + u"/user-keep.txt"_s),
                        "sweepCrashOrphans never deletes jobs/, thumbs-v1/, or user files");
            }
            require(QFileInfo::exists(newDir + u"/view-111111"_s),
                    "F6-P0-02: sweepCrashOrphans never deletes regular files matching view-XXXXXX");
            require(QFileInfo::exists(newDir + u"/view-project/keep.txt"_s),
                    "F6-P0-02: sweepCrashOrphans never deletes non-6-char view-project/ directory");
            require(QFileInfo::exists(unmarkedDir + u"/view-abc123/keep.txt"_s),
                    "F6-P0-02: sweepCrashOrphans never touches unmarked directory without .phoneshrink-cache");
            require(!QFileInfo::exists(workRoot + u"/tmp/adb-pull-xyz"_s), "sweepCrashOrphans still cleans work/tmp");

            // 8. F6-P0-02: sweepOrphanAttempts & cacheUsage ignore non-UUID dirs/files and NEVER follow NTFS junctions!
            {
                const QString nonUuidFile = newDir + u"/jobs/MyPersonalDir/sub/precious.dat"_s;
                const QString strayTop = newDir + u"/jobs/readme.txt"_s;
                const QString extTarget = multiBase + u"/external-junction-target"_s;
                const QString extFile = extTarget + u"/precious-external.dat"_s;
                const QString juncJobId = freshId(), juncAttId = freshId();
                const QString juncLink = newDir + u"/jobs/"_s + juncJobId + u'/' + juncAttId;
                mkBlob(nonUuidFile, 128);
                writeFile(strayTop, "user-note");
                mkBlob(extFile, 256);
                require(QDir().mkpath(newDir + u"/jobs/"_s + juncJobId), "mkpath junction parent");
                QProcess mkJunc;
                mkJunc.start(u"cmd.exe"_s, {u"/c"_s, u"mklink"_s, u"/J"_s,
                    QDir::toNativeSeparators(juncLink), QDir::toNativeSeparators(extTarget)});
                require(mkJunc.waitForFinished(5000) && mkJunc.exitCode() == 0, "create NTFS directory junction");
                const auto uGuard = qMulti.cacheUsage();
                require(uGuard.orphanBytes == 0 && uGuard.tempBytes == 0,
                        "F6-P0-02: cacheUsage ignores non-UUID folders, stray files, and NTFS junctions");
                qMulti.cleanCache(false, true);
                require(QFileInfo::exists(nonUuidFile) && QFileInfo::exists(strayTop) && QFileInfo::exists(extFile),
                        "F6-P0-02: sweepOrphanAttempts preserves non-UUID folders, stray files, and junction targets");
                QDir().rmdir(juncLink);
            }

            // 9. F6-P0-03: Queue::encodeImage() through an NTFS directory junction + drive-case difference does NOT self-delete output!
            {
                const QString realQ = multiBase + u"/real-img-q"_s;
                const QString juncQ = multiBase + u"/junc-img-q"_s;
                const QString imgOutDir = multiBase + u"/junc-img-out"_s;
                require(QDir().mkpath(realQ) && QDir().mkpath(imgOutDir), "mkpath junction image test");
                QProcess mkJ;
                mkJ.start(u"cmd.exe"_s, {u"/c"_s, u"mklink"_s, u"/J"_s,
                    QDir::toNativeSeparators(juncQ), QDir::toNativeSeparators(realQ)});
                require(mkJ.waitForFinished(5000) && mkJ.exitCode() == 0, "create junction for Queue::encodeImage");
                QString flippedJuncQ = juncQ;
                if (flippedJuncQ.size() >= 2 && flippedJuncQ[1] == u':')
                    flippedJuncQ[0] = flippedJuncQ[0].isUpper() ? flippedJuncQ[0].toLower() : flippedJuncQ[0].toUpper();
                const QString sampleJpg = multiBase + u"/junc-sample.jpg";
                {
                    QImage im(128, 128, QImage::Format_RGB888);
                    for (int y = 0; y < 128; ++y)
                        for (int x = 0; x < 128; ++x)
                            im.setPixelColor(x, y, QColor((x * 3) % 256, (y * 5) % 256, ((x + y) * 2) % 256));
                    require(im.save(sampleJpg, "JPEG", 98), "save junction test sample JPEG");
                }
                FakeSource jSrc;
                jSrc.fixturePath = sampleJpg;
                const FileObservation jf{storageRoot, storageRoot + "/DCIM/junc.jpg",
                    quint64(QFileInfo(sampleJpg).size()), 70, 501, 1715000000, "1715000000", false};
                Queue jQueue(flippedJuncQ, tools, jSrc, std::make_shared<LocalImageProcessor>());
                const BrowseSelection jsel{jSrc.adbDev, {jf}, MediaKind::Image};
                require(jQueue.enqueueImages(toSourceItems(jsel, MediaKind::Image), image::Preset::Balanced,
                        imgOutDir, OutputMode::Computer).code == ActionCode::Queued, "enqueue junction image");
                require(jQueue.startBatch().code == ActionCode::Started, "start junction image batch");
                require(until([&] { return !jQueue.busy() && jQueue.jobs().first().state == State::Completed; }, 8000),
                        "F6-P0-03: Queue::encodeImage() over junction + case-diff path completes cleanly without self-deleting output");
                require(QFileInfo(jQueue.jobs().first().target).size() > 0, "F6-P0-03: exported image exists and is non-empty");
                QDir().rmdir(juncQ);
            }

            // 10. F6 P1-C2, P1-C3, P1-C4, P1-A4, P2-3, P2-4 state-machine & MTP regressions!
            {
                const QString smDir = multiBase + u"/f6-state-machine"_s;
                const QString smExp = multiBase + u"/f6-sm-exports"_s;
                const QString smNew = multiBase + u"/f6-sm-new-work"_s;
                require(QDir().mkpath(smDir) && QDir().mkpath(smExp) && QDir().mkpath(smNew), "mkpath F6 SM dirs");
                // P2-4: extreme OLE date does not UB / returns nullopt.
                require(!mtpModificationTime(u"date:1e300"_s).has_value() &&
                        !mtpModificationTime(u"date:-1e100"_s).has_value(),
                        "F6-P2-4: extreme OLE date safely rejected");

                const MtpDeviceKey mtpPort1{u"USB-SER-777"_s, u"\\\\?\\usb#port1"_s, u"Pixel 9"_s};
                const MtpDeviceKey mtpPort2{u"USB-SER-777"_s, u"\\\\?\\usb#port2"_s, u"Pixel 9"_s};
                const MtpDeviceRef devPort1{mtpPort1, u"sess-1"_s, Connection::Ready};
                const MtpDeviceRef devPort2{mtpPort2, u"sess-2"_s, Connection::Ready};
                const MtpSnapshot snapDone{{"vol1", "dir1", "puid-done", QByteArray(16, '2')}, u"clip.mp4"_s, u"2026-01-01T00:00:00Z"_s, u"mp4"_s, 4096};
                const MtpSnapshot snapDraft{{"vol1", "dir1", "puid-draft", QByteArray(16, '3')}, u"draft.mp4"_s, u"2026-01-01T00:00:00Z"_s, u"mp4"_s, 8192};

                const QString saveId = freshId(), saveAtt = freshId();
                const QString midId = freshId(), midAtt = freshId();
                const QString mtpRepId = freshId(), mtpRepAtt = freshId();
                const QString mtpRestId = freshId(), mtpRestAtt = freshId();
                const QString failMigrateId = freshId();
                const QString doneMtpId = freshId(), draftMtpId = freshId();
                const QString saveSrcFile = smDir + u"/jobs/"_s + saveId + u'/' + saveAtt + u"/source.bin"_s;
                const QString saveOutFile = smDir + u"/jobs/"_s + saveId + u'/' + saveAtt + u"/verified.mp4"_s;
                mkBlob(saveSrcFile, 2048);
                mkBlob(saveOutFile, 1024);
                {
                    Store st(smDir);
                    require(st.open(), "open F6 SM store");
                    Job jSave; jSave.id = saveId; jSave.attempt = saveAtt; jSave.mode = OutputMode::PhoneReplace;
                    jSave.state = State::NeedsReview; jSave.keep = true; jSave.previewBeforeWrite = true; jSave.writePhase = 0;
                    jSave.device = src.adbDev; jSave.source = {storageRoot, storageRoot + "/DCIM/save.mp4", 2048, 1, 21, 1, "1"};
                    jSave.original = observe(saveSrcFile, media::Cancel{false}).stamp; jSave.backup = jSave.original;
                    jSave.asset = observe(saveOutFile, media::Cancel{false}).stamp;
                    jSave.report = {{u"mediaValid"_s, true}, {u"outputBytes"_s, jSave.asset.bytes}};

                    Job jMid; jMid.id = midId; jMid.attempt = midAtt; jMid.mode = OutputMode::PhoneReplace;
                    jMid.state = State::Paused; jMid.keep = true; jMid.writePhase = 1;
                    jMid.device = src.adbDev; jMid.source = {storageRoot, storageRoot + "/DCIM/mid.mp4", 2048, 1, 22, 1, "1"};
                    jMid.original = jSave.original; jMid.backup = jSave.original;

                    Job jDoneMtp; jDoneMtp.id = doneMtpId; jDoneMtp.mode = OutputMode::PhoneReplace; jDoneMtp.state = State::Completed;
                    jDoneMtp.writePhase = 2; jDoneMtp.mtp = MtpOrigin{devPort1, snapDone};

                    Job jDraftMtp; jDraftMtp.id = draftMtpId; jDraftMtp.mode = OutputMode::Computer; jDraftMtp.state = State::Queued;
                    jDraftMtp.draft = true; jDraftMtp.target = smExp + u"/draft.mp4"_s; jDraftMtp.mtp = MtpOrigin{devPort1, snapDraft};

                    const Stamp mtpOrig{4096, QByteArray(32, 'a')};
                    const Stamp mtpCand{2048, QByteArray(32, 'b')};
                    MtpSnapshot snapRestObs = snapDone;
                    snapRestObs.bytes = 2048;

                    Job jMtpRep; jMtpRep.id = mtpRepId; jMtpRep.attempt = mtpRepAtt; jMtpRep.mode = OutputMode::PhoneReplace;
                    jMtpRep.state = State::Paused; jMtpRep.writePhase = 1; jMtpRep.mtpRollback = true;
                    jMtpRep.original = mtpOrig; jMtpRep.asset = mtpCand;
                    jMtpRep.mtp = MtpOrigin{devPort1, snapDone};
                    jMtpRep.mtpCheckpoint = MtpCheckpoint{snapDone, 512, MtpCheckpointKind::Replacing, 0, 0, false};

                    Job jMtpRest; jMtpRest.id = mtpRestId; jMtpRest.attempt = mtpRestAtt; jMtpRest.mode = OutputMode::PhoneReplace;
                    jMtpRest.state = State::Paused; jMtpRest.writePhase = 1; jMtpRest.mtpRollback = true;
                    jMtpRest.original = mtpOrig; jMtpRest.asset = mtpCand;
                    jMtpRest.mtp = MtpOrigin{devPort1, snapDone};
                    jMtpRest.mtpCheckpoint = MtpCheckpoint{snapRestObs, 512, MtpCheckpointKind::RestoringCandidate, 0, 0, false};

                    Job jFailMig; jFailMig.id = failMigrateId; jFailMig.mode = OutputMode::Computer; jFailMig.state = State::Failed;
                    jFailMig.writePhase = 0; jFailMig.target = smExp + u"/mig.mp4"_s;
                    jFailMig.device = src.adbDev; jFailMig.source = {storageRoot, storageRoot + "/DCIM/mig.mp4", 2048, 1, 23, 1, "1"};

                    require(st.write({jSave, jMid, jDoneMtp, jDraftMtp, jMtpRep, jMtpRest, jFailMig}), "seed F6 SM jobs");
                }
                struct Port2MtpSrc final : MtpSource {
                    MtpDeviceRef dev;
                    explicit Port2MtpSrc(MtpDeviceRef d) : dev(std::move(d)) {}
                    bool current(const MtpDeviceRef &d) const override { return sameMtpDeviceKey(d.key, dev.key); }
                    std::optional<MtpDeviceRef> reconnect(const MtpDeviceKey &k) const override {
                        return sameMtpDeviceKey(k, dev.key) ? std::optional{dev} : std::nullopt;
                    }
                    void pull(MtpOrigin, const QString &, Done cb) override { cb({u"stop"_s}); }
                    void stop() override {}
                } port2Src(devPort2);
                Queue smQ(smDir, tools, src, {}, &port2Src);
                // P1-C2: restoreBackup rejects non-terminal / writePhase==1 phone jobs; saveInstead clears j.backup!
                require(smQ.restoreBackup(saveId, smExp + u"/r1.mp4"_s).code == ActionCode::Rejected,
                        "F6-P1-C2: restoreBackup rejects NeedsReview non-terminal phone job");
                require(smQ.restoreBackup(midId, smExp + u"/r2.mp4"_s).code == ActionCode::Rejected,
                        "F6-P1-C2: restoreBackup rejects writePhase==1 phone job");
                smQ.pause();
                const auto siRes = smQ.saveInstead(saveId, smExp + u"/instead.mp4"_s);
                smQ.pause();
                require(siRes.ok(), "saveInstead succeeds");
                const auto findSm = [&](const QString &id) -> Job {
                    for (const auto &j : smQ.jobs()) if (j.id == id) return j;
                    throw std::runtime_error("missing job");
                };
                require(!findSm(saveId).backup.valid() && !findSm(saveId).hasLocalBackup(),
                        "F6-P1-C2: saveInstead() clears j.backup");

                // P1-C3: MTP device moved to another USB port (new pnpInstance, same usbSerial+model)
                require(smQ.selectConnectionMode(ConnectionMode::Mtp), "switch to MTP mode");
                smQ.selectDraftDevice({}, devPort2);
                require(smQ.processed(devPort2, snapDone) == Processed::Replaced,
                        "F6-P1-C3: processed() matches MTP device after USB port change");
                require(smQ.draftCount() == 1,
                        "F6-P1-C3: draftCandidate() matches MTP draft after USB port change");

                // P1-C4: retry() resets mtpRollback=false on Replacing, preserves true on RestoringCandidate!
                smQ.pause();
                require(smQ.retry(mtpRepId).ok(), "retry Replacing job");
                smQ.pause();
                require(!findSm(mtpRepId).mtpRollback,
                        "F6-P1-C4: retry() resets mtpRollback=false when checkpoint is Replacing");
                require(smQ.retry(mtpRestId).ok(), "retry RestoringCandidate job");
                smQ.pause();
                require(findSm(mtpRestId).mtpRollback,
                        "F6-P1-C4: retry() keeps mtpRollback=true when checkpoint is RestoringCandidate");

                // P1-A4: setNewWorkDirectory migrates unmaterialized Failed job!
                require(smQ.setNewWorkDirectory(smNew), "switch SM work dir");
                require(findSm(failMigrateId).workDirectory == runtime::canonicalLocalPath(smNew),
                        "F6-P1-A4: setNewWorkDirectory auto-migrates unmaterialized Failed job");

                // P2-3: Same-channel ADB files with same name/size on internal vs SD card are NOT deduplicated!
                require(smQ.selectConnectionMode(ConnectionMode::Adb), "switch back to ADB");
                const FileObservation intFile{storageRoot, storageRoot + "/DCIM/same.mp4", 4096, 70, 601, 1, "1"};
                const FileObservation sdFile{"/storage/1A2B-3C4D", "/storage/1A2B-3C4D/DCIM/same.mp4", 4096, 71, 602, 1, "1"};
                require(smQ.enqueueVideos(toSourceItems({src.adbDev, {intFile}, MediaKind::Video, 1, {{intFile.path, u"DCIM"_s}}}, MediaKind::Video),
                                          media::Settings{}, smExp, OutputMode::Computer, false).code == ActionCode::Queued,
                        "enqueue internal same.mp4");
                require(smQ.enqueueVideos(toSourceItems({src.adbDev, {sdFile}, MediaKind::Video, 1, {{sdFile.path, u"DCIM"_s}}}, MediaKind::Video),
                                          media::Settings{}, smExp, OutputMode::Computer, false).code == ActionCode::Queued,
                        "F6-P2-3: same-channel SD card file with identical name+size is NOT falsely deduplicated");
            }
        }
    }
    std::printf("F2 queue & real ffplay regression checks PASS.\n");
}
} // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.size() != 2 && (args.size() != 3 || args[1] != u"queue")) return 2;
    try {
        const auto root = QFileInfo(args.last()).absoluteFilePath();
        require(QDir().mkpath(root), "mkpath root");
        runQueueCore(root);
        runF2Regressions(root);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "queue_checks failed: %s\n", e.what());
        return 1;
    }
    return 0;
}
