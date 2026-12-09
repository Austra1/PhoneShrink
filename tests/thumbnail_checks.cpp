#include "ui/browser.h"
#include "ui/appearance/theme.h"
#include "ui/gallery.h"
#include "ui/gallery_thumbnails.h"
#include "ui/product.h"
#include <QApplication>
#include <QBuffer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QImageWriter>
#include <QJsonDocument>
#include <QJsonObject>
#include <QListView>
#include <QProcess>
#include <QPushButton>
#include <QScrollBar>
#include <QTemporaryDir>
#include <QThread>
#include <QtEndian>
#include <algorithm>
#include <stdexcept>

using namespace phoneshrink;
namespace {
using namespace Qt::StringLiterals;
const QByteArray root = "/storage/emulated/0";
constexpr auto MiB = ThumbBudget::MiB;
void require(bool yes, const char *note) { if (!yes) throw std::runtime_error(note); }

template<class F> bool until(F ready, int ms = 8000) {
    QElapsedTimer time;
    time.start();
    do {
        QApplication::processEvents(QEventLoop::AllEvents, 8);
        if (ready()) return true;
        QThread::msleep(1);
    } while (time.elapsed() < ms);
    return false;
}

void button(Browser &browser, const char *name) {
    auto *control = browser.findChild<QPushButton *>(name);
    require(control && control->isEnabled(), name);
    control->click();
}

void activateFolder(Browser &browser, const QByteArray &parent) {
    auto *grid = browser.findChild<QListView *>("folderCards");
    for (int i = 0; i < grid->model()->rowCount(); ++i) {
        const auto item = grid->model()->index(i, 0);
        if (item.data(Qt::UserRole).toByteArray() == parent) {
            emit grid->activated(item);
            return;
        }
    }
    throw std::runtime_error("fixture folder missing");
}

void folder(Browser &browser, const QByteArray &parent) {
    activateFolder(browser, parent);
    require(until([&] {
        return browser.directory() == parent && !browser.catalog()->updating() &&
               browser.videoGallery()->videoView()->isVisible();
    }), "folder opens");
}

ToolResult ok(QByteArray data = {}) { return {0, true, false, false, std::move(data), {}}; }

void runFfmpeg(const QString &ffmpeg, const QStringList &args) {
    QProcess proc;
    proc.start(ffmpeg, args);
    require(proc.waitForFinished(30000) && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0,
            "synthetic ffmpeg fixture generation failed");
}

struct Wire : QObject {
    struct Input { FileObservation file; QString local; };
    QMap<QByteArray, Input> inputs;
    bool hold = false;
    int calls = 0, reads = 0, cancels = 0, active = 0, peak = 0;
    QVector<quint64> offsets;

    static QByteArray stat(const FileObservation &f) {
        return QByteArray::number(f.bytes) + '|' + QByteArray::number(f.mtimeSeconds) + '|' +
               QByteArray::number(f.dev) + '|' + QByteArray::number(f.inode) + "|81a4|" + f.mtimeText;
    }

    FileObservation add(QByteArray relative, const QString &local) {
        const QFileInfo source(local);
        require(source.size() > 0, "synthetic sample file must be non-empty");
        FileObservation file{root, root + '/' + relative, quint64(source.size()), 70,
                             quint64(inputs.size()) + 100, 7, "2026-11-27 08:00:00.000000007 +0000", false};
        inputs.insert(file.path, {file, local});
        return file;
    }

    VideoLibrary::Read index() {
        return [this](const DeviceRef &, const QByteArray &script, int, Command::Done done, Command::Chunk chunk) {
            auto cancelled = std::make_shared<bool>(false);
            QTimer::singleShot(1, this, [this, script, done, chunk, cancelled] {
                if (*cancelled) return;
                if (script.isEmpty()) return done(ok("shell_v2"));
                if (script == sharedRootCommand())
                    return done(ok(root + '\0' + "4096|7|70|2|41ff|stamp" + '\0'));
                require(script == libraryScanCommand(root, std::nullopt), "single metadata scan");
                auto payload = QByteArray::number(inputs.size()) + '\0';
                for (const auto &input : inputs) payload += input.file.path + '\0';
                for (const auto &input : inputs) payload += stat(input.file) + '\n';
                payload.back() = '\0';
                chunk(payload);
                done(ok());
            });
            return [cancelled] { *cancelled = true; };
        };
    }

    VideoLibrary::Read reader() {
        return [this](const DeviceRef &, const QByteArray &script, int, Command::Done done, Command::Chunk chunk) {
            ++calls;
            auto input = inputs.cend();
            for (auto i = inputs.cbegin(); i != inputs.cend(); ++i)
                if (script.contains("p=" + quotePath(i.key()) + ';')) { input = i; break; }
            require(input != inputs.cend(), "thumbnail source is the exact known path");
            const auto span = input->file.bytes <= ThumbBudget::Small ? input->file.bytes : ThumbBudget::MiB;
            quint64 offset = 0, length = 0;
            for (; offset < input->file.bytes; offset += span) {
                length = qMin(span, input->file.bytes - offset);
                if (script == thumbnailReadCommand(input->file, offset, length)) break;
            }
            require(offset < input->file.bytes, "bounded source read with exact snapshot");
            ++reads;
            offsets.append(offset);
            ++active;
            peak = qMax(peak, active);
            QByteArray data;
            if (hold) data = "ABCD";
            else {
                QFile disk(input->local);
                require(disk.open(QIODevice::ReadOnly) && disk.seek(qint64(offset)), "read local fixture range");
                data = disk.read(qint64(length));
                data.append(kThumbnailReadTrailer.data(), kThumbnailReadTrailer.size());
            }
            const auto finished = std::make_shared<bool>(false);
            const auto finish = [this, finished, done](bool cancelled) {
                if (std::exchange(*finished, true)) return;
                --active;
                if (cancelled) ++cancels;
                auto result = ok();
                result.cancelled = cancelled;
                done(result);
            };
            QTimer::singleShot(15, this, [finished, data = std::move(data), chunk, finish, blocked = hold] {
                if (*finished) return;
                chunk(data);
                if (!blocked) finish(false);
            });
            return [this, finish] { QTimer::singleShot(20, this, [finish] { finish(true); }); };
        };
    }
};

class HeldPull final : public queue::Source {
public:
    DeviceRef device{"fixture", "local-media", 1, Connection::Ready, "Synthetic"};
    bool current(const DeviceRef &d) const override { return d == device; }
    void pull(const queue::Job &, const QString &, Done done) override { pending = std::move(done); }
    void stop() override { if (auto done = std::exchange(pending, {})) done({"fixture cancelled"}); }
    Done pending;
};

void local(RunPaths paths, const QString &ffmpeg, QJsonObject &report) {
    const QString samples = paths.work + "/samples/";
    require(QDir().mkpath(samples), "create synthetic sample dir");
    // Synthesize a > 4 MiB tail-moov MP4 (so ThumbBudget triggers range seeking), a faststart copy,
    // a tail-moov MOV copy, plus small MP4 and small MKV clips.
    runFfmpeg(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-y",
        "-f", "lavfi", "-i", "testsrc2=s=1280x720:r=24:d=2",
        "-vf", "noise=alls=80:allf=t",
        "-c:v", "libx264", "-preset", "ultrafast", "-crf", "12", "-pix_fmt", "yuv420p",
        samples + "large-tail.mp4"});
    require(QFileInfo(samples + "large-tail.mp4").size() > qint64(ThumbBudget::Small + MiB),
            "large-tail.mp4 must exceed Small threshold for range-seek test");
    runFfmpeg(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-y",
        "-i", samples + "large-tail.mp4", "-c", "copy", "-movflags", "+faststart",
        samples + "large-head.mp4"});
    runFfmpeg(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-y",
        "-i", samples + "large-tail.mp4", "-c", "copy",
        samples + "large-tail.mov"});
    runFfmpeg(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-y",
        "-i", samples + "large-head.mp4", "-c", "copy",
        samples + "large.mkv"});
    runFfmpeg(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-y",
        "-f", "lavfi", "-i", "testsrc2=s=320x180:r=15:d=1",
        "-c:v", "libx264", "-preset", "ultrafast", "-crf", "24", "-pix_fmt", "yuv420p",
        samples + "small.mp4"});
    runFfmpeg(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-y",
        "-i", samples + "small.mp4", "-c", "copy",
        samples + "small.mkv"});

    Wire wire;
    const auto head = wire.add("Large/头部索引.mp4", samples + "large-head.mp4");
    const auto tail = wire.add("Large/尾部索引 日本語.mp4", samples + "large-tail.mp4");
    const auto mkv = wire.add("Large/小片.mkv", samples + "small.mkv");
    const auto small = wire.add("Large/小片.mp4", samples + "small.mp4");
    const auto largeMkv = wire.add("Large/大文件.mkv", samples + "large.mkv");
    const auto unsupported = wire.add("Large/大文件.rmvb", samples + "large-head.mp4");
    const auto mov = wire.add("Mov/尾索引.mov", samples + "large-tail.mov");
    for (int n = 0; n < 44; ++n)
        wire.add("Scroll/clip-" + QByteArray::number(n + 100) + ".mp4", samples + "large-head.mp4");

    Browser browser(paths);
    HeldPull source;
    auto tools = media::Tools::locate();
    tools.workspace = paths.work;
    tools.root = paths.work;
    require(QDir(tools.root).mkpath(".work/tmp") && QDir(tools.root).mkpath(".work/home"),
            "isolated environment for encoder probe");
    queue::Queue jobs(paths.work + "/queue", tools, source);
    Product product(browser, jobs, source, tools, paths.work + "/desktop.json");
    browser.show();
    browser.startLibrary(std::make_unique<VideoLibrary>(wire.index()), wire.reader());
    auto *thumbs = browser.findChild<GalleryThumbnails *>();
    auto &adb = browser.readService();
    const auto online = [&] {
        adb.devices = {source.device};
        emit adb.changed();
    };
    online();
    const auto *index = browser.videoLibrary();
    require(until([&] { return index->state().phase == ScanPhase::Complete; }), "synthetic directory index");
    require(!until([&] { return wire.calls > 0; }, 150), "home performs no media reads");

    bool leftBeforeDispatch = false;
    const auto leave = QObject::connect(browser.catalog(), &CatalogModel::resultChanged, &browser, [&] {
        if (leftBeforeDispatch || browser.catalog()->updating() ||
            !browser.videoGallery()->videoView()->isVisible()) return;
        leftBeforeDispatch = true;
        button(browser, "galleryBack");
    });
    activateFolder(browser, root + "/Scroll");
    require(until([&] { return leftBeforeDispatch; }) &&
            browser.videoGallery()->page() == Gallery::Page::Home &&
            !until([&] { return wire.calls > 0; }, 100),
            "leaving a visible grid before first-screen dispatch starts no reads");
    QObject::disconnect(leave);

    QMap<QByteArray, quint64> measured;
    QObject::connect(thumbs, &GalleryThumbnails::settled, &browser,
        [&](const FileObservation &f, ThumbResult result, quint64 reserved, quint64) {
            if (result != ThumbResult::Ready) return;
            if (f == head || f == tail || f == mkv || f == small || f == largeMkv) measured.insert(f.path, reserved);
        });
    folder(browser, root + "/Large");
    require(until([&] {
        return measured.size() == 5 && !thumbs->image(mkv).isNull() && !thumbs->image(largeMkv).isNull() &&
               !thumbs->image(head).isNull() && !thumbs->image(tail).isNull() && !thumbs->image(small).isNull();
    }), "visible cards (including >12 MiB MKV via auto mode) decode using phoneshrink-thumb");
    require(thumbs->image(head) == thumbs->image(tail) && measured[tail.path] < 5 * MiB &&
            measured[head.path] < 3 * MiB && std::any_of(wire.offsets.begin(), wire.offsets.end(),
                [](quint64 x) { return x > 2 * MiB; }),
            "tail index seeks, same frame, within budget");
    require(thumbs->image(largeMkv) == thumbs->image(head),
            "F1: >12 MiB MKV decoded exact thumbnail frame via thumb_decode auto mode");
    require(thumbs->image(unsupported).isNull(), "large unsupported container (.rmvb) shows placeholder");

    const auto meter = std::make_shared<ThumbBudget>();
    meter->used = meter->maxBytes - MiB;
    const auto boundedBefore = wire.reads;
    bool rejected = false;
    new ThumbTask(&browser, paths, wire.reader(), index->selectedDevice(), tail, meter,
        [&](ThumbResult status, QImage image) { rejected = status == ThumbResult::Unavailable && image.isNull(); });
    require(until([&] { return rejected; }) && meter->used == meter->maxBytes &&
            wire.reads == boundedBefore + 1, "second range denied before dispatch");

    QImage movImage;
    new ThumbTask(&browser, paths, wire.reader(), index->selectedDevice(), mov, std::make_shared<ThumbBudget>(),
        [&](ThumbResult status, QImage image) { if (status == ThumbResult::Ready) movImage = image; });
    require(until([&] { return !movImage.isNull(); }) && movImage == thumbs->image(tail),
            "mov container supports bounded range thumbnail seeking");

    // P1-1: Cancelling a 10 MiB small video read during scroll must refund budget->used so revisiting succeeds.
    {
        const QString mediumPath = samples + "medium-10m.mp4";
        runFfmpeg(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-y",
            "-i", samples + "small.mp4", "-c", "copy", "-movflags", "+faststart", mediumPath});
        {
            QFile pad(mediumPath);
            require(pad.open(QIODevice::ReadWrite) && pad.resize(10 * MiB), "pad 10 MiB small video fixture");
        }
        const auto medium = wire.add("Large/中片.mp4", mediumPath);
        const auto sharedBudget = std::make_shared<ThumbBudget>();
        wire.hold = true;
        ThumbResult firstStatus = ThumbResult::Ready;
        auto *firstTask = new ThumbTask(&browser, paths, wire.reader(), index->selectedDevice(), medium, sharedBudget,
            [&](ThumbResult s, QImage) { firstStatus = s; });
        require(until([&] { return wire.active == 1; }), "medium task started fetch");
        firstTask->cancel();
        require(until([&] { return firstStatus == ThumbResult::Cancelled && wire.active == 0; }),
                "medium task settled as Cancelled");
        require(sharedBudget->used == 0, "P1-1: cancelled ThumbTask must refund its reserved budget");
        // F1: Cancelling/destroying ThumbTask 6 times on the same card must refund BOTH budget->used AND budget->attempts!
        wire.hold = true;
        for (int round = 0; round < 6; ++round) {
            if (round % 2 == 0) {
                ThumbResult st = ThumbResult::Ready;
                auto *t = new ThumbTask(&browser, paths, wire.reader(), index->selectedDevice(), medium, sharedBudget,
                    [&](ThumbResult s, QImage) { st = s; });
                require(until([&] { return wire.active == 1; }), "cancel-refund round started");
                t->cancel();
                require(until([&] { return st == ThumbResult::Cancelled && wire.active == 0; }), "cancel-refund settled");
            } else {
                auto *t = new ThumbTask(&browser, paths, wire.reader(), index->selectedDevice(), medium, sharedBudget,
                    [](ThumbResult, QImage) {});
                require(until([&] { return wire.active == 1; }), "dtor-refund round started");
                delete t;
                require(until([&] { return wire.active == 0; }), "dtor-refund transport cancelled");
            }
            require(sharedBudget->used == 0 && sharedBudget->attempts == 0,
                    "F1: cancel/early-dtor must refund both budget->used and budget->attempts");
        }
        wire.hold = false;
        ThumbResult secondStatus = ThumbResult::Unavailable;
        QImage secondImage;
        new ThumbTask(&browser, paths, wire.reader(), index->selectedDevice(), medium, sharedBudget,
            [&](ThumbResult s, QImage img) { secondStatus = s; secondImage = std::move(img); });
        require(until([&] { return secondStatus == ThumbResult::Ready; }) && !secondImage.isNull(),
                "F1: card still decodes cleanly after 6 consecutive cancellations");

        // F1: EXIF DateTimeOriginal with TIFF type 13 (IFD) on tag 0x8769
        {
            QByteArray jpg;
            {
                QBuffer b(&jpg); b.open(QIODevice::WriteOnly);
                QImage px(16, 16, QImage::Format_RGB32); px.fill(Qt::red);
                QImageWriter w(&b, "jpeg"); require(w.write(px), "seed exif type13 jpg");
            }
            auto u16 = [](quint16 v) { QByteArray r(2, Qt::Uninitialized); qToLittleEndian(v, r.data()); return r; };
            auto u32 = [](quint32 v) { QByteArray r(4, Qt::Uninitialized); qToLittleEndian(v, r.data()); return r; };
            // TIFF header (8) + IFD0 (2 + 12 + 4 = 18 -> offset 26) + ExifIFD (2 + 12 + 4 = 18 -> offset 44) + DateTimeOriginal (20)
            QByteArray tiff("II\x2a\x00\x08\x00\x00\x00", 8);
            tiff += u16(1) + u16(0x8769) + u16(13) + u32(1) + u32(26) + u32(0); // Type 13 = IFD!
            tiff += u16(1) + u16(0x9003) + u16(2) + u32(20) + u32(44) + u32(0);
            tiff += QByteArray("2026:11:27 09:15:30\0", 20);
            const QByteArray payload = QByteArray("Exif\0\0", 6) + tiff;
            QByteArray app1("\xff\xe1", 2);
            QByteArray len(2, Qt::Uninitialized); qToBigEndian(quint16(payload.size() + 2), len.data());
            app1 += len + payload;
            jpg = jpg.first(2) + app1 + jpg.sliced(2);
            const auto pv = decodeStillPreview(jpg, true);
            require(pv.media.captured.state == FieldState::Known && pv.media.captured.value == "2026-11-27 09:15:30",
                    "F1: EXIF DateTimeOriginal supports TIFF type 13 (IFD) for ExifIFDPointer");
        }

        // P0-2: Missing 8-byte trailer (simulating exec-out exit 0 on remote failure) must be rejected.
        ThumbResult badTrailerStatus = ThumbResult::Ready;
        const VideoLibrary::Read missingTrailer = [](const DeviceRef &, const QByteArray &, int, Command::Done done, Command::Chunk chunk) {
            QTimer::singleShot(1, [done, chunk] { chunk("bad-no-trailer"); done(ok()); });
            return VideoLibrary::Cancel{};
        };
        new ThumbTask(&browser, paths, missingTrailer, index->selectedDevice(), small, std::make_shared<ThumbBudget>(),
            [&](ThumbResult s, QImage) { badTrailerStatus = s; });
        require(until([&] { return badTrailerStatus == ThumbResult::Unavailable; }),
                "P0-2: ThumbTask must reject payload without valid 8-byte trailer even when exit code is 0");
        wire.inputs.remove(medium.path);
    }

    wire.hold = true;
    button(browser, "galleryBack");
    source.device.model = "Synthetic (updated label)";
    online();
    folder(browser, root + "/Scroll");
    require(until([&] { return wire.active == 2; }), "up to two visible reads");
    auto *view = browser.videoGallery()->videoView();
    const auto wideCell = view->gridSize().width();
    browser.resize(browser.minimumSize());
    require(until([&] { return view->gridSize().width() != wideCell && view->verticalScrollBar()->maximum() > 0; }),
            "narrowing client recalculates columns while live reads stay bounded");
    const auto initial = wire.cancels;
    view->verticalScrollBar()->setValue(view->verticalScrollBar()->maximum());
    require(until([&] { return wire.cancels >= initial + 2 && wire.active == 2; }),
            "scroll cancels out-of-view tasks and schedules current cards");

    require(until([&] { return !jobs.checking(); }, 12000), "local encoder discovery completes");
    media::Settings settings;
    settings.encoder = media::recommendedEncoder(settings.player, jobs.capabilities());
    require(!jobs.enqueueVideos(queue::toSourceItems({source.device, {head}}, MediaKind::Video),
                                settings, paths.work, queue::OutputMode::Computer, false).focusId.isEmpty(),
            "queue fixture enqueues in computer mode");
    jobs.startBatch();
    require(until([&] { return source.pending && wire.active == 0; }),
            "start queue holds pull and cancels auto reads");
    const auto paused = wire.calls;
    require(!until([&] { return wire.calls != paused; }, 180), "no background reads while queue has priority");
    jobs.pause();
    require(until([&] { return wire.active == 2; }), "background resumes once queue releases priority");
    button(browser, "galleryBack");
    require(until([&] { return wire.active == 0; }), "leaving video page cancels reads");
    require(wire.peak == 2, "strict two-read concurrency");

    wire.hold = false;
    const auto prev = index->state().token.generation;
    button(browser, "reload");
    require(until([&] { return index->state().phase == ScanPhase::Complete && index->state().token.generation > prev; }),
            "refresh starts a new generation");
    const int cached = wire.calls;
    folder(browser, root + "/Large");
    require(until([&] { return !thumbs->image(tail).isNull(); }) && wire.calls == cached, "fresh matching snapshot reuses image");

    auto &changed = wire.inputs[tail.path].file;
    ++changed.mtimeSeconds;
    changed.mtimeText.replace("000000007", "000000008");
    adb.devices.clear();
    emit adb.changed();
    require(!browser.selectionFresh({index->state().token.device, {tail}}, index->state().token.generation),
            "disconnected index is not an active source");
    online();
    require(until([&] { return index->state().phase == ScanPhase::Complete; }), "reconnect rescan");
    folder(browser, root + "/Large");
    require(thumbs->image(tail).isNull() && until([&] { return !thumbs->image(changed).isNull(); }) &&
            wire.calls > cached && thumbs->image(tail).isNull(), "changed snapshot never reuses old image");
    const auto changedKey = ThumbnailCache::adbKey(source.device, changed, MediaKind::Video);
    require(until([&] { return QFileInfo::exists(paths.thumbnailCache() + "/" + QString::fromLatin1(changedKey) + ".png"); }),
            "changed thumbnail flushed to disk cache before reopening gallery");

    Browser reopened(paths);
    reopened.show();
    reopened.startLibrary(std::make_unique<VideoLibrary>(wire.index()), wire.reader());
    auto &reopenedAdb = reopened.readService();
    reopenedAdb.devices = adb.devices;
    emit reopenedAdb.changed();
    require(until([&] { return reopened.videoLibrary()->state().phase == ScanPhase::Complete; }),
            "new gallery gets a fresh index");
    const auto beforeDisk = wire.calls;
    folder(reopened, root + "/Large");
    require(until([&] { return !reopened.findChild<GalleryThumbnails *>()->image(changed).isNull(); }) &&
            wire.calls == beforeDisk, "reopened gallery gets image from disk cache");

    // H3 P1-5: ThumbnailCache must not mark initialized=true before directory indexing finishes.
    {
        QTemporaryDir cacheDir(paths.work + "/thumb-race-XXXXXX");
        require(cacheDir.isValid(), "P1-5: create thumb cache dir");
        QImage sample(32, 18, QImage::Format_RGBA8888);
        sample.fill(QColor(12, 180, 90));
        QByteArray targetKey;
        for (int i = 0; i < 40; ++i) {
            const QByteArray key = QCryptographicHash::hash("thumb-" + QByteArray::number(i), QCryptographicHash::Sha256).toHex();
            if (i == 39) targetKey = key;
            require(sample.save(cacheDir.filePath(QString::fromLatin1(key) + ".png"), "PNG"), "P1-5: seed cached png");
        }
        ThumbnailCache raceCache(cacheDir.path());
        // Query immediately while constructor background scan is in flight: must NOT report a false miss!
        require(raceCache.hasDiskEntry(targetKey), "P1-5: hasDiskEntry must not false-miss during initial indexing");
        QImage loaded;
        bool done = false;
        raceCache.requestFromDisk(targetKey, [&](QImage img) { loaded = std::move(img); done = true; });
        require(until([&] { return done; }, 5000) && !loaded.isNull() && loaded.size() == QSize(32, 18),
                "P1-5: requestFromDisk loads existing cached thumbnail reliably across indexing race");
    }

    // Dynamic cache directory switch: ThumbnailCache writes to <customDir>/thumbs-v1, Preview/Browser scratch
    // follows customDir (with fallback when unavailable), and Browser accounts & clears across default + custom + history dirs.
    {
        QTemporaryDir customRoot(paths.work + "/custom-cache-XXXXXX");
        QTemporaryDir histRoot(paths.work + "/hist-cache-XXXXXX");
        require(customRoot.isValid() && histRoot.isValid(), "create custom and history cache roots");
        const QString customDir = QDir::cleanPath(customRoot.path());
        const QString histDir = QDir::cleanPath(histRoot.path());

        // Seed thumbnails in default runtime/thumbs-v1 and histDir/thumbs-v1.
        QImage sample(32, 18, QImage::Format_RGBA8888);
        sample.fill(QColor(40, 120, 220));
        const QByteArray defKey = QCryptographicHash::hash("def-thumb-key", QCryptographicHash::Sha256).toHex();
        const QByteArray histKey = QCryptographicHash::hash("hist-thumb-key", QCryptographicHash::Sha256).toHex();
        const QByteArray customKey = QCryptographicHash::hash("custom-thumb-key", QCryptographicHash::Sha256).toHex();
        const QString defPng = paths.thumbnailCache() + "/" + QString::fromLatin1(defKey) + ".png";
        require(QDir().mkpath(histDir + "/thumbs-v1"), "mkpath hist thumbs-v1");
        const QString histPng = histDir + "/thumbs-v1/" + QString::fromLatin1(histKey) + ".png";
        require(sample.save(defPng, "PNG") && sample.save(histPng, "PNG"), "seed default and history thumbnails");

        Browser switched(paths);
        switched.setCacheDirectories(customDir, {histDir, customDir, QStringLiteral("Z:/phoneshrink-offline-thumb")});
        require(switched.activeScratchDirectory() == customDir, "Browser activeScratchDirectory follows custom cache dir");
        require(switched.previewState()->resolvedScratchDirectory() == customDir, "Preview scratch dir follows custom cache dir");
        require(switched.activeThumbnailDirectory() == customDir + "/thumbs-v1", "Browser activeThumbnailDirectory uses <customDir>/thumbs-v1");

        switched.startLibrary(std::make_unique<VideoLibrary>(wire.index()), wire.reader());
        auto *swThumbs = switched.findChild<GalleryThumbnails *>();
        require(swThumbs != nullptr, "GalleryThumbnails created");
        require(swThumbs->sharedCache().diskDirectory() == customDir + "/thumbs-v1",
                "ThumbnailCache starts directly on <customDir>/thumbs-v1");

        // Store a new thumbnail and verify it writes into <customDir>/thumbs-v1 (NOT default runtime/thumbs-v1).
        swThumbs->sharedCache().store(customKey, sample);
        const QString customPng = customDir + "/thumbs-v1/" + QString::fromLatin1(customKey) + ".png";
        require(until([&] { return QFileInfo::exists(customPng) && swThumbs->sharedCache().diskUsage().count >= 1; }, 5000),
                "new thumbnail written to <customDir>/thumbs-v1");
        require(!QFileInfo::exists(paths.thumbnailCache() + "/" + QString::fromLatin1(customKey) + ".png"),
                "new thumbnail NOT written to default runtime/thumbs-v1");

        // Dynamic live switch to a second custom dir while ThumbnailCache is alive:
        QTemporaryDir customRoot2(paths.work + "/custom-cache2-XXXXXX");
        require(customRoot2.isValid(), "create second custom cache root");
        const QString customDir2 = QDir::cleanPath(customRoot2.path());
        switched.setCacheDirectories(customDir2, {histDir, customDir, customDir2});
        require(swThumbs->sharedCache().diskDirectory() == customDir2 + "/thumbs-v1",
                "ThumbnailCache dynamically switches diskDirectory with pool drain");
        const QByteArray customKey2 = QCryptographicHash::hash("custom-thumb-key-2", QCryptographicHash::Sha256).toHex();
        swThumbs->sharedCache().store(customKey2, sample);
        const QString customPng2 = customDir2 + "/thumbs-v1/" + QString::fromLatin1(customKey2) + ".png";
        require(until([&] { return QFileInfo::exists(customPng2) && swThumbs->sharedCache().diskUsage().count >= 1; }, 5000),
                "post-switch thumbnail written to <customDir2>/thumbs-v1");

        // Cross-directory thumbnail accounting sums ALL 4 directories (default + hist + customDir + customDir2).
        const auto usage = switched.thumbnailCacheUsage();
        require(usage.count >= 4 && usage.directories.size() == 4,
                "Browser::thumbnailCacheUsage aggregates across active + default + historical dirs");

        // One-click clear removes disk PNGs across all directories while preserving RAM cache and non-64-hex user PNGs!
        const QString userPng = customDir + "/thumbs-v1/my-user-picture.png";
        {
            QFile uf(userPng);
            require(uf.open(QIODevice::WriteOnly) && uf.write("user-png", 8) == 8, "seed non-64-hex user PNG");
        }
        const qint64 freed = switched.clearThumbnailCache();
        require(freed > 0 && !QFileInfo::exists(defPng) && !QFileInfo::exists(histPng) &&
                !QFileInfo::exists(customPng) && !QFileInfo::exists(customPng2),
                "Browser::clearThumbnailCache removes thumbnails across default + active + all historical dirs");
        require(QFileInfo::exists(userPng),
                "F6-P0-02: clearThumbnailCache / clearDiskSync never deletes non-64-hex user PNG files");
        require(!swThumbs->sharedCache().memoryImage(customKey2).isNull(),
                "clearThumbnailCache preserves transient RAM cache");
        require(!switched.hasThumbnailsInCacheRoot(histDir) && !switched.hasThumbnailsInCacheRoot(customDir),
                "cleared historical dirs report zero remaining thumbnails");
        require(switched.thumbnailCacheUsage().bytes == 0, "post-clear thumbnailCacheUsage is 0 B");

        // Fallback safety when custom cache dir becomes unavailable:
        switched.setCacheDirectories(paths.work + "/missing-custom-cache", {});
        require(switched.activeScratchDirectory() == QDir::cleanPath(paths.work + "/runtime"),
                "Browser activeScratchDirectory falls back to runtime when custom dir unavailable");
        require(switched.previewState()->resolvedScratchDirectory() == QDir::cleanPath(paths.work + "/runtime"),
                "Preview scratch dir falls back to runtime when custom dir unavailable");
    }

    report["peakReadConcurrency"] = wire.peak;
    report["cancelledReadCalls"] = wire.cancels;
}
} // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    appearance::install(app);
    const auto args = app.arguments();
    auto paths = RunPaths::locate();
    const auto at = args.indexOf("--report");
    const auto ffAt = args.indexOf("--ffmpeg");
    if (at < 0 || ffAt < 0) return 2;
    const auto output = args.value(at + 1);
    const auto ffmpeg = args.value(ffAt + 1);
    if (output.isEmpty() || ffmpeg.isEmpty() || !QDir().mkpath(output)) return 2;
    QTemporaryDir isolated(output + "/runtime-XXXXXX");
    if (!isolated.isValid()) return 2;
    paths.work = isolated.path();
    paths.adbHome = paths.work + "/runtime/unused-adb";
    for (const auto *dir : {"runtime", "tmp", "home"})
        if (!QDir(paths.work).mkdir(dir)) return 2;
    QJsonObject report;
    bool pass = true;
    try {
        local(paths, ffmpeg, report);
        report["result"] = "pass";
    } catch (const std::exception &error) {
        report["result"] = "failed";
        report["error"] = error.what();
        pass = false;
    }
    const auto json = QJsonDocument(report).toJson();
    std::fputs(json.constData(), stdout);
    return pass ? 0 : 1;
}
