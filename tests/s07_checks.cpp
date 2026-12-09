#include "catalog/preview.h"
#include "catalog/thumbnail.h"
#include "media/adapters.h"
#include "media/desk.h"
#include "media/presets.h"
#include <QApplication>
#include <QBuffer>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QProcessEnvironment>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QStringDecoder>
#include <QTextDocument>
#include <QThread>
#include <QTimer>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <thread>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

using namespace phoneshrink;
namespace {
void require(bool ok, const QString &what) {
    if (!ok) throw std::runtime_error(what.toStdString());
}

bool until(const std::function<bool()> &done, int ms = 6000) {
    QElapsedTimer elapsed;
    elapsed.start();
    do {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (done()) return true;
        QThread::msleep(2);
    } while (elapsed.elapsed() < ms);
    return false;
}

QByteArray run(const QString &program, const QStringList &args) {
    QProcess p;
    p.setStandardInputFile(QProcess::nullDevice());
    p.start(program, args);
    const bool finished = p.waitForFinished(12000);
    require(finished && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0,
            "fixture command failed: " + program + " " + args.join(' ') + " " +
            QString::fromUtf8(p.readAllStandardError()));
    return p.readAllStandardOutput();
}

struct Frame {
    QImage image;
    qint64 bytesRead = 0;
};

Frame thumb(const QString &helper, const QString &path, const QString &mode) {
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "open local range fixture");
    QProcess p;
    p.start(helper, {QString::number(file.size()), mode});
    Frame frame;
    require(p.waitForStarted(5000), "start the real thumbnail range helper");
    for (;;) {
        while (!p.canReadLine() && p.waitForReadyRead(5000)) {}
        require(p.canReadLine(), "thumbnail helper did not deliver a header: " + path + " " +
                QString::fromUtf8(p.readAllStandardError()));
        const auto fields = p.readLine().trimmed().split(' ');
        if (fields.size() == 3 && fields[0] == "R") {
            bool posOk = false, sizeOk = false;
            const auto pos = fields[1].toLongLong(&posOk);
            const int size = fields[2].toInt(&sizeOk);
            require(posOk && sizeOk && pos >= 0 && size > 0 && size <= 65536 &&
                    pos <= file.size() - size && file.seek(pos), "bounded range request");
            const auto data = file.read(size);
            require(data.size() == size && p.write(data) == size, "answer exact range");
            frame.bytesRead += size;
        } else {
            require(fields.size() == 4 && fields[0] == "F", "expected RGB24 frame");
            const auto w = fields[1].toInt(), h = fields[2].toInt();
            require(w > 0 && w <= 320 && h > 0 && h <= 180 && fields[3].toInt() == w*h*3, "bounded RGB header");
            require((p.state() == QProcess::NotRunning || p.waitForFinished(5000)) &&
                    p.exitCode() == 0 && p.exitStatus() == QProcess::NormalExit,
                    "thumbnail helper completed");
            const auto rgb = p.readAllStandardOutput();
            require(rgb.size() == w*h*3, "exact RGB length");
            frame.image = QImage(reinterpret_cast<const uchar *>(rgb.constData()), w, h, w*3, QImage::Format_RGB888).copy();
            return frame;
        }
    }
}

void orientation(const QDir &work, const QString &ffmpeg, const QString &ffprobe, const QString &helper) {
    const QString colors = "color=c=black:s=192x108:r=25:d=0.2,"
        "drawbox=x=0:y=0:w=96:h=54:c=red:t=fill,drawbox=x=96:y=0:w=96:h=54:c=green:t=fill,"
        "drawbox=x=0:y=54:w=96:h=54:c=blue:t=fill,drawbox=x=96:y=54:w=96:h=54:c=yellow:t=fill";
    const QStringList ff{"-hide_banner", "-v", "error", "-nostdin", "-n"};
    const auto base = work.filePath("base.mp4"), sar = work.filePath("sar.mp4");
    for (const auto &path : {base, sar})
        run(ffmpeg, ff + QStringList{"-f", "lavfi", "-i", colors, "-vf", path == sar ? "setsar=2/1" : "setsar=1",
                                   "-c:v", "libx264", "-pix_fmt", "yuv420p", path});
    struct Case { const char *name; int angle; bool widePixels; const char *flip; QSize size; };
    const Case cases[]{
        {"0", 0, false, "", {192,108}},
        {"90", 90, false, "", {101,180}},
        {"180", 180, false, "", {192,108}},
        {"270", 270, false, "", {101,180}},
        {"sar", 0, true, "", {320,90}},
        {"sar90", 90, true, "", {51,180}},
        {"hflip", 0, false, "h", {192,108}},
        {"vflip", 0, false, "v", {192,108}},
        {"90hflip", 90, false, "h", {101,180}},
        {"90vflip", 90, false, "v", {101,180}},
    };
    for (const auto &c : cases) {
        auto path = c.widePixels ? sar : base;
        const QString name = QString::fromLatin1(c.name), flip = QString::fromLatin1(c.flip);
        if (c.angle || !flip.isEmpty()) {
            const auto angle = QString::number(c.angle);
            QStringList args{"-display_rotation:v:0", angle};
            if (!flip.isEmpty()) args << ("-display_" + flip + "flip:v:0");
            const auto target = work.filePath("matrix-" + name + ".mp4");
            // FFmpeg 9.1 no longer synthesizes a track matrix from rotate
            // metadata alone. Use the input-side matrix option on the remux.
            run(ffmpeg, ff + args + QStringList{"-i", path, "-c", "copy", "-metadata:s:v:0", "rotate=" + angle, target});
            path = target;
            const auto matrix = run(ffprobe, {"-v", "error", "-show_entries", "stream_side_data=rotation",
                                              "-of", "csv=p=0", path}).trimmed();
            require(!matrix.isEmpty(), name + ": fixture must have a track rotation matrix");
            if (flip.isEmpty()) {
                bool valid = false;
                const auto degrees = matrix.toInt(&valid);
                require(valid && (degrees+360)%360 == c.angle, name + ": fixture rotation must match");
            }
        }
        const auto image = thumb(helper, path, "small").image;
        require(image.size() == c.size, name + ": expected displayed size " +
                QString("%1x%2, got %3x%4").arg(c.size.width()).arg(c.size.height()).arg(image.width()).arg(image.height()));
        const auto filter = QString("scale=%1:%2:flags=bilinear,setsar=1").arg(c.size.width()).arg(c.size.height());
        const auto raw = run(ffmpeg, ff + QStringList{"-i", path, "-an", "-frames:v", "1", "-vf", filter,
                                                     "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1"});
        const int w = c.size.width(), h = c.size.height();
        require(raw.size() == w*h*3, "FFmpeg reference RGB size");
        const QImage reference(reinterpret_cast<const uchar *>(raw.constData()), w, h, w*3, QImage::Format_RGB888);
        // Stay away from chroma interpolation along the quadrant boundaries.
        for (const auto x : {w/8, w-1-w/8}) for (const auto y : {h/8, h-1-h/8}) {
            const auto a = image.pixelColor(x,y), b = reference.pixelColor(x,y);
            require(qAbs(a.red()-b.red()) <= 8 && qAbs(a.green()-b.green()) <= 8 && qAbs(a.blue()-b.blue()) <= 8,
                    name + ": corner at " + QString("%1,%2").arg(x).arg(y) + " expected " + b.name() + ", got " + a.name());
        }
        require(image.save(work.filePath("thumb-" + name + ".png")), "save observed frame");
    }
}

void audioPrefix(const QDir &work, const QString &ffmpeg, const QString &ffprobe, const QString &helper) {
    const auto clip = work.filePath("audio-before-video.mp4");
    run(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-n",
        "-f", "lavfi", "-i", "anoisesrc=r=48000:d=13.5:seed=8",
        "-itsoffset", "13.5", "-f", "lavfi", "-i", "color=c=blue:s=192x108:r=25:d=0.2",
        "-map", "1:v", "-map", "0:a", "-c:v", "libx264", "-c:a", "aac", "-b:a", "128k", clip});
    const auto types = run(ffprobe, {"-v", "error", "-show_entries", "packet=codec_type",
                                     "-of", "csv=p=0", clip}).split('\n');
    int before = 0;
    for (const auto &packet : types) {
        if (packet.trimmed().startsWith("video")) break;
        if (packet.trimmed().startsWith("audio")) ++before;
    }
    require(before >= 600 && before < types.size(), "fixture must contain at least 600 leading audio packets");
    const auto frame = thumb(helper, clip, "mp4");
    require(frame.image.size() == QSize(192,108) && frame.image.pixelColor(40,20).blue() > 240,
            "decoded the first video frame despite the audio preroll");
    require(frame.bytesRead < QFileInfo(clip).size(), "helper skipped audio data in the range protocol");
    require(thumb(helper, clip, "small").image == frame.image, "the small-file demux path also finds the video");
    std::printf("%d leading audio packets; range mode read %lld of %lld bytes\n", before,
                frame.bytesRead, QFileInfo(clip).size());
}

void thumbLifecycle(const QDir &work) {
    RunPaths paths;
    paths.work = work.absolutePath();
    require(work.mkdir("runtime"), "isolated runtime");
    const QByteArray root = "/storage/emulated/0";
    constexpr quint64 chunkBytes = 8 * ThumbBudget::MiB;
    constexpr quint64 size = 24 * ThumbBudget::MiB;
    static_assert(size > ThumbBudget::Small && size <= ThumbTask::ImagePreviewBytes);

    const FileObservation first{root, root + "/cancel-first.png", size, 70, 100, 7, "stamp", false};
    const ToolResult ok{0, true, false, false, {}, {}};
    const auto firstChunk0 = thumbnailReadCommand(first, 0, chunkBytes);
    const auto firstChunk1 = thumbnailReadCommand(first, chunkBytes, chunkBytes);
    const QByteArray trailer(kThumbnailReadTrailer.data(), kThumbnailReadTrailer.size());
    const QByteArray chunk0Raw = QByteArray(qsizetype(chunkBytes), 'a') + trailer;

    // 1. Destructor cancellation during chunk 0 and mid-stream chunk 1 (inline cancel callback).
    int cancelled = 0, deliveries = 0;
    for (const int stopStage : {0, 1}) {
        int stageReads = 0;
        QObject owner, dispatch;
        const VideoLibrary::Read read = [&](const DeviceRef &, const QByteArray &s, int idle, Command::Done done, Command::Chunk chunk) {
            require(idle == 4000, "existing idle guard remains in effect during cancel checks");
            ++stageReads;
            if (stopStage == 1 && s == firstChunk0) {
                QTimer::singleShot(0, &dispatch, [done, chunk, &chunk0Raw, ok] { chunk(chunk0Raw); done(ok); });
                return VideoLibrary::Cancel{};
            }
            const auto expected = stopStage == 0 ? firstChunk0 : firstChunk1;
            require(s == expected, "hold the expected chunked read");
            // A transport can call back inline while the owner is destructing.
            return VideoLibrary::Cancel([&, done] { ++cancelled; auto result = ok; result.cancelled = true; done(result); });
        };
        auto *task = new ThumbTask(&owner, paths, read, {}, first, [&](ThumbResult, ImagePreview) { ++deliveries; });
        const int expectedReads = stopStage + 1;
        require(until([&] { return stageReads == expectedReads; }), "pending chunked read to cancel");
        delete task;
        require(cancelled == stopStage + 1 && deliveries == 0, "destructor cancels exactly once without delivery");
    }

    // 2. Explicit cancel() during an in-flight chunked fetch: late chunk + late done(ok) must be discarded.
    {
        QObject owner, dispatch;
        int cancelCalls = 0, cancelDeliveries = 0, readCalls = 0;
        ThumbResult cancelResult = ThumbResult::Ready;
        QImage cancelImage;
        Command::Done heldDone;
        Command::Chunk heldChunk;
        const VideoLibrary::Read read = [&](const DeviceRef &, const QByteArray &s, int idle, Command::Done done, Command::Chunk chunk) {
            require(idle == 4000, "idle guard on explicit cancel read");
            ++readCalls;
            if (s == firstChunk0) {
                QTimer::singleShot(0, &dispatch, [done, chunk, &chunk0Raw, ok] { chunk(chunk0Raw); done(ok); });
                return VideoLibrary::Cancel{};
            }
            require(s == firstChunk1, "hold in-flight second chunk for explicit cancellation");
            heldDone = std::move(done);
            heldChunk = std::move(chunk);
            // Transport does not complete inline; it will emit late bytes + ok after cancel().
            return VideoLibrary::Cancel([&] { ++cancelCalls; });
        };
        auto *task = new ThumbTask(&owner, paths, read, {}, first, [&](ThumbResult r, ImagePreview preview) {
            ++cancelDeliveries;
            cancelResult = r;
            cancelImage = std::move(preview.image);
        });
        require(until([&] { return bool(heldDone); }), "reached in-flight chunk 1 before explicit cancel");
        task->cancel();
        require(cancelCalls == 1 && cancelDeliveries == 0, "cancel requested once; waiting for transport completion");
        // Late chunk + late ok completion from the cancelled transport must be discarded.
        heldChunk(chunk0Raw.first(1024));
        heldDone(ok);
        require(until([&] { return cancelDeliveries == 1; }), "cancelled task delivers once after late completion");
        // Additional duplicate/late transport signals after completion must be ignored safely.
        heldChunk(chunk0Raw.first(512));
        heldDone(ok);
        QCoreApplication::processEvents();
        require(cancelDeliveries == 1 && cancelResult == ThumbResult::Cancelled && cancelImage.isNull() &&
                readCalls == 2, "late bytes/completion discarded without decode or double delivery");
    }

    // 3. Immediately read the next item using the real chunked protocol (3 x 8 MiB = 24 MiB)
    // and verify slow streaming (> 12 s) completes without extra stat roundtrips.
    const FileObservation next{root, root + "/next-item.png", size, 70, 101, 7, "stamp", false};
    QByteArray bytes;
    QBuffer buffer(&bytes);
    require(buffer.open(QIODevice::WriteOnly), "make large synthetic preview");
    QImage expected(64, 48, QImage::Format_RGB32);
    expected.fill(Qt::cyan);
    require(expected.save(&buffer, "PNG"), "encode synthetic preview");
    bytes.resize(qsizetype(size), '\0');
    const QList<QByteArray> expectedCommands{
        thumbnailReadCommand(next, 0, chunkBytes),
        thumbnailReadCommand(next, chunkBytes, chunkBytes),
        thumbnailReadCommand(next, 2 * chunkBytes, chunkBytes),
    };
    const QList<QByteArray> rawChunks{
        bytes.mid(0, qsizetype(chunkBytes)) + trailer,
        bytes.mid(qsizetype(chunkBytes), qsizetype(chunkBytes)) + trailer,
        bytes.mid(qsizetype(2 * chunkBytes), qsizetype(chunkBytes)) + trailer,
    };
    constexpr int partsPerChunk = 5, interval = 850; // 15 * 850 ms = 12,750 ms > 12,000 ms old deadline
    QObject owner, dispatch;
    QElapsedTimer transfer;
    int chunkIndex = 0;
    const VideoLibrary::Read read = [&](const DeviceRef &, const QByteArray &s, int idle, Command::Done done, Command::Chunk chunk) {
        require(idle == 4000, "existing idle guard remains in effect");
        require(chunkIndex < expectedCommands.size() && s == expectedCommands[chunkIndex],
                QString("unexpected chunked still read #%1").arg(chunkIndex));
        if (chunkIndex == 0) transfer.start();
        const int idx = chunkIndex++;
        const auto &partBytes = rawChunks[idx];
        auto stopped = std::make_shared<bool>(false);
        for (int part = 0; part < partsPerChunk; ++part) {
            QTimer::singleShot((part + 1) * interval, &dispatch, [&, partBytes, part, done, chunk, stopped] {
                if (*stopped) return;
                const auto begin = partBytes.size() * part / partsPerChunk;
                const auto end = partBytes.size() * (part + 1) / partsPerChunk;
                chunk(partBytes.mid(begin, end - begin));
                if (part + 1 == partsPerChunk) done(ok);
            });
        }
        return VideoLibrary::Cancel([&, stopped, done] {
            ++cancelled;
            *stopped = true;
            auto result = ok;
            result.cancelled = true;
            done(result);
        });
    };
    ThumbResult result = ThumbResult::Unavailable;
    QImage output;
    new ThumbTask(&owner, paths, read, {}, next, [&](ThumbResult r, ImagePreview preview) {
        ++deliveries;
        result = r;
        output = std::move(preview.image);
    });
    require(until([&] { return deliveries != 0; }, 22000) &&
            result == ThumbResult::Ready && chunkIndex == 3 && cancelled == 2 &&
            output.size() == expected.size() && output.pixelColor(0, 0) == expected.pixelColor(0, 0),
            "next item after cancel completes chunked 24 MiB preview");
    require(transfer.elapsed() > 12000, "chunked transfer exceeded the old absolute deadline");
    std::printf("24 MiB chunked preview (3 x 8 MiB) completed in %lld ms after cancelled first item\n",
                transfer.elapsed());
}

int playerChild(bool noisy) {
    if (noisy) {
        const QByteArray block(4096, 'x');
        for (int i = 0; i < 512; ++i)
            if (std::fwrite(block.constData(), 1, block.size(), stderr) != size_t(block.size())) return 90;
    }
    const bool eof = std::getchar() == EOF;
    std::fputs(noisy ? "\nlast-noisy-error\n" : "quiet-error\n", stderr);
    return eof ? 17 : 91;
}

void playerPipe(const QDir &work) {
    media::Tools tools;
    tools.workspace = work.absolutePath();
    bool unread = false;
    int signalsSeen = 0, finishes = 0;
    const std::unique_ptr<QWidget> desk(media::createTrialDesk(nullptr, tools, {}, {}, "synthetic",
                                                              work.filePath("nonexistent.mp4"), {}, {}));
    auto *p = desk->findChild<QProcess *>("trialPlayer");
    auto *status = desk->findChild<QLabel *>("trialStatus");
    require(p && status && until([&] { return status->text() == QStringLiteral("无法打开原片"); }), "idle trial desk");
    p->setReadChannel(QProcess::StandardError);
    QObject::connect(p, &QProcess::readyReadStandardError, desk.get(), [&, p] {
        ++signalsSeen;
        unread |= p->bytesAvailable() != 0;
    });
    QObject::connect(p, &QProcess::finished, desk.get(), [&] { ++finishes; });
    p->start(QCoreApplication::applicationFilePath(), {"--player-child", "noisy"});
    require(until([&] { return finishes == 1; }) && p->exitCode() == 17 && signalsSeen > 0 && !unread,
            "stderr was drained during playback and stdin was EOF");
    const auto tooltipText=[status] {
        QTextDocument text;
        text.setHtml(status->toolTip());
        return text.toPlainText();
    };
    auto detail = tooltipText().section('\n', 1);
    require(detail.endsWith("last-noisy-error") && detail.size() > 32000 && detail.size() <= 32*1024,
            "2 MiB output keeps only the latest 32 KiB of diagnostics");
    p->start(QCoreApplication::applicationFilePath(), {"--player-child", "quiet"});
    require(until([&] { return finishes == 2; }) && p->exitCode() == 17 && !unread &&
            tooltipText().section('\n', 1) == "quiet-error", "a new play has no previous error text");
}

int cudaProbeChild() {
    const QByteArray before = qgetenv("CUDA_VISIBLE_DEVICES");
    const QByteArray orderBefore = qgetenv("CUDA_DEVICE_ORDER");
    std::atomic_bool stop{false};
    std::atomic_int mutations{0};
    std::atomic_int polls{0};
    const auto readWinEnv = [](const wchar_t *name) -> std::pair<bool, std::wstring> {
        wchar_t buf[256]{};
        SetLastError(0);
        const DWORD n = GetEnvironmentVariableW(name, buf, 256);
        if (n == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return {false, {}};
        return {true, std::wstring(buf, n)};
    };
    const auto expectVisible = readWinEnv(L"CUDA_VISIBLE_DEVICES");
    const auto expectOrder = readWinEnv(L"CUDA_DEVICE_ORDER");
    std::thread observer([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            if (readWinEnv(L"CUDA_VISIBLE_DEVICES") != expectVisible ||
                readWinEnv(L"CUDA_DEVICE_ORDER") != expectOrder)
                mutations.fetch_add(1, std::memory_order_relaxed);
            polls.fetch_add(1, std::memory_order_relaxed);
        }
    });
    QList<media::Adapter> adapters;
    for (int i = 0; i < 3; ++i) adapters = media::videoAdapters();
    stop.store(true, std::memory_order_relaxed);
    observer.join();
    const QByteArray after = qgetenv("CUDA_VISIBLE_DEVICES");
    const QByteArray orderAfter = qgetenv("CUDA_DEVICE_ORDER");
    if (before != after || orderBefore != orderAfter) {
        std::fprintf(stderr, "CUDA env not preserved: '%s'->'%s' / '%s'->'%s'\n",
                     before.constData(), after.constData(), orderBefore.constData(), orderAfter.constData());
        return 21;
    }
    if (mutations.load() != 0 || polls.load() == 0) {
        std::fprintf(stderr, "S04: host process CUDA env mutated during videoAdapters() (mutations=%d, polls=%d)\n",
                     mutations.load(), polls.load());
        return 22;
    }
    for (const auto &a : adapters) {
        if (a.kind == media::AdapterKind::Nvidia)
            std::printf("NV|%d|%s\n", a.deviceIndex, qPrintable(a.id));
    }
    return 0;
}

void cudaEnv(const QDir &work) {
    // R6-17: Host CUDA_VISIBLE_DEVICES / CUDA_DEVICE_ORDER must not desync videoAdapters() from Tools::environment().
    auto probeWith = [&](const QHash<QString, QString> &overrides) {
        QProcess p;
        auto env = QProcessEnvironment::systemEnvironment();
        for (const auto &key : env.keys())
            if (key.toUpper().startsWith("CUDA_")) env.remove(key);
        for (auto it = overrides.cbegin(); it != overrides.cend(); ++it) env.insert(it.key(), it.value());
        p.setProcessEnvironment(env);
        p.start(QCoreApplication::applicationFilePath(), {"--cuda-probe"});
        require(p.waitForFinished(15000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0,
                "cuda probe child failed: " + QString::fromUtf8(p.readAllStandardError()));
        return QString::fromUtf8(p.readAllStandardOutput()).trimmed();
    };
    const auto clean = probeWith({});
    const auto hidden = probeWith({{"CUDA_VISIBLE_DEVICES", ""}, {"CUDA_DEVICE_ORDER", "PCI_BUS_ID"}});
    const auto bogus = probeWith({{"CUDA_VISIBLE_DEVICES", "99"}, {"CUDA_DEVICE_ORDER", "PCI_BUS_ID"}});
    require(clean == hidden && clean == bogus,
            QString("R6-17: CUDA adapter order diverged under CUDA_VISIBLE_DEVICES: clean=[%1] hidden=[%2] bogus=[%3]")
                .arg(clean, hidden, bogus));
    const QRegularExpression pciRe(QStringLiteral(R"(\Apci:[0-9a-f]{4}:[0-9a-f]{4}:[0-9a-f]{8}:[0-9a-f]{2}:\d+\z)"));
    for (const auto &line : clean.split('\n', Qt::SkipEmptyParts)) {
        const auto id = line.trimmed().section('|', 2);
        require(pciRe.match(id).hasMatch(), "F-P0-15: cuda probe adapter must use pci:..., got: " + id);
    }

    media::Tools tools;
    tools.root = work.absolutePath();
    tools.workRoot = work.filePath("work");
    tools.workspace = work.filePath("work/runtime");
    qputenv("CUDA_VISIBLE_DEVICES", "99");
    qputenv("CUDA_DEVICE_ORDER", "PCI_BUS_ID");
    const auto childEnv = tools.environment();
    qunsetenv("CUDA_VISIBLE_DEVICES");
    qunsetenv("CUDA_DEVICE_ORDER");
    const auto expectedTmp = QDir::toNativeSeparators(QDir::cleanPath(tools.workRoot + "/tmp"));
    const auto expectedHome = QDir::toNativeSeparators(QDir::cleanPath(tools.workRoot + "/home"));
    require(!childEnv.contains("CUDA_VISIBLE_DEVICES") && !childEnv.contains("CUDA_DEVICE_ORDER") &&
            childEnv.value("CUDA_CACHE_PATH") == expectedTmp &&
            childEnv.value("TEMP") == expectedTmp && childEnv.value("TMP") == expectedTmp &&
            childEnv.value("HOME") == expectedHome &&
            !childEnv.value("CUDA_CACHE_PATH").contains('/') && !childEnv.value("HOME").contains('/'),
            "Tools::environment strips host CUDA overrides and uses native separators for HOME/TEMP/TMP/CUDA_CACHE_PATH");
}

void trialDeskChecks(const QDir &work) {
    // R6-18: playWindowSize() keeps portrait / rotated / non-square SAR videos inside screen bounds with exact aspect.
    const auto makeStream = [](int w, int h, const QString &sar = "1:1", std::optional<double> matrixRot = {},
                               const QString &tagRot = {}) {
        QJsonObject s{{"width", w}, {"height", h}, {"sample_aspect_ratio", sar}};
        if (matrixRot) {
            s["side_data_list"] = QJsonArray{QJsonObject{
                {"side_data_type", "Display Matrix"}, {"rotation", *matrixRot}}};
        }
        if (!tagRot.isEmpty()) s["tags"] = QJsonObject{{"rotate", tagRot}};
        return s;
    };
    const QSize fhd(1920, 1040);
    const auto portrait = media::playWindowSize(makeStream(1080, 1920), fhd);
    require(portrait == QSize(360, 640), QString("portrait 1080x1920 -> %1x%2").arg(portrait.width()).arg(portrait.height()));
    const auto tallPhone = media::playWindowSize(makeStream(1080, 2400), fhd);
    require(tallPhone == QSize(288, 640), QString("tall 1080x2400 -> %1x%2").arg(tallPhone.width()).arg(tallPhone.height()));
    const auto rotMatrix = media::playWindowSize(makeStream(1920, 1080, "1:1", -90.0), fhd);
    require(rotMatrix == QSize(360, 640), QString("90deg Display Matrix -> %1x%2").arg(rotMatrix.width()).arg(rotMatrix.height()));
    const auto rotTag = media::playWindowSize(makeStream(1920, 1080, "1:1", {}, "90"), fhd);
    require(rotTag == QSize(360, 640), QString("90deg tag rotate -> %1x%2").arg(rotTag.width()).arg(rotTag.height()));
    const auto landscape = media::playWindowSize(makeStream(1920, 1080), fhd);
    require(landscape == QSize(960, 540), QString("landscape 1920x1080 -> %1x%2").arg(landscape.width()).arg(landscape.height()));
    const auto wideSar = media::playWindowSize(makeStream(320, 180, "2:1"), fhd);
    require(wideSar == QSize(960, 270), QString("SAR 2:1 -> %1x%2").arg(wideSar.width()).arg(wideSar.height()));
    const auto smallScreen = media::playWindowSize(makeStream(1080, 1920), {1024, 600});
    require(smallScreen.width() <= int(1024 * 0.85) && smallScreen.height() <= int(600 * 0.85) &&
            std::abs(double(smallScreen.width()) / double(smallScreen.height()) - 9.0 / 16.0) < 0.01,
            QString("small screen portrait -> %1x%2").arg(smallScreen.width()).arg(smallScreen.height()));

    // R6-19: CompareView minimumSizeHint() stays fixed after large pixmap; clearTrial() resets pixelDetail.
    media::Tools tools;
    tools.workspace = work.absolutePath();
    media::Capabilities cpuCaps{{"libx264", "CPU", {}, true, false}};
    media::Settings initial;
    initial.player = media::Player::Local;
    initial.encoder = "libx264";
    const std::unique_ptr<QWidget> desk(media::createTrialDesk(nullptr, tools, cpuCaps, initial, "synthetic",
                                                              work.filePath("nonexistent.mp4"), {}, {}));
    auto *status = desk->findChild<QLabel *>("trialStatus");
    require(status && until([&] { return status->text() == QStringLiteral("无法打开原片"); }), "trial desk settled");
    const auto previews = desk->findChildren<QLabel *>("preview");
    require(previews.size() == 2, "two CompareView panes present");
    QPixmap huge(2000, 2000);
    huge.fill(Qt::darkBlue);
    previews[0]->setPixmap(huge);
    require(previews[0]->minimumSizeHint() == QSize(140, 112) && previews[0]->sizeHint() == QSize(320, 200),
            "R6-19: CompareView minimumSizeHint/sizeHint must not inflate with large pixmap");

    auto *pixelDetail = desk->findChild<QPushButton *>("trialPixelDetail");
    auto *compactBtn = desk->findChild<QPushButton *>("quickCompact");
    require(pixelDetail && compactBtn, "trial controls present");
    pixelDetail->setChecked(true);
    require(pixelDetail->isChecked() && pixelDetail->text() == QStringLiteral("返回全画面"), "pixelDetail toggled on");
    compactBtn->click();
    QCoreApplication::processEvents();
    require(!pixelDetail->isChecked() && pixelDetail->text() == QStringLiteral("原像素细节"),
            "R6-19: clearTrial() must reset pixelDetail state and label");

    // R6-19: editAdvanced() on pure-CPU capabilities disables CUDA decode and omits NVENC p1-p7 presets for "自动".
    media::Settings poisoned;
    poisoned.player = media::Player::Modern;
    poisoned.encoder = ""; // 自动 -> falls back to libx264 on CPU-only host
    poisoned.encoderPreset = "p5";
    poisoned.cudaDecode = true;
    bool decodeDisabled = false;
    bool noNvencPresets = false;
    QTimer::singleShot(0, [&] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog) return;
        auto *decode = dialog->findChild<QComboBox *>("advancedDecode");
        auto *speed = dialog->findChild<QComboBox *>("advancedSpeed");
        auto *ok = dialog->findChild<QPushButton *>("advancedApply");
        if (decode) decodeDisabled = !decode->isEnabled() && decode->currentData().toInt() == 0;
        if (speed) {
            noNvencPresets = speed->findData("p5") < 0 && speed->findData("p1") < 0 && speed->findData("medium") >= 0;
        }
        if (ok) ok->click();
        else dialog->reject();
    });
    const auto edited = media::editAdvanced(nullptr, poisoned, cpuCaps, true);
    require(edited.has_value() && decodeDisabled && noNvencPresets &&
            !edited->cudaDecode && edited->encoderPreset.isEmpty() &&
            media::settingsIssue(*edited, cpuCaps).isEmpty(),
            "R6-19: pure-CPU editAdvanced() blocks auto+p5/CUDA and yields valid settings");

    // F-P0-15: videoSettingsEditor() rejects missing adapter consistent with settingsIssue(), and migrates unique dxgi: -> pci:.
    {
        const media::Capabilities pciCaps{
            {"h264_nvenc", "RTX", {}, true, true, "pci:10de:2783:12345678:a1:0"},
            {"h264_amf", "Radeon", {}, true, false, "pci:1002:744c:00000000:c8:0", false, true},
            {"hevc_qsv", "Arc", {}, true, false, "pci:8086:56a0:00000000:08:0", true, false},
            {"libx264", "CPU", {}, true, false},
        };
        media::Settings badGpu;
        badGpu.player = media::Player::Compatible;
        badGpu.encoder = "h264_nvenc";
        badGpu.adapter = "pci:10de:2783:12345678:a1:1";
        bool applyDisabled = false;
        QTimer::singleShot(0, [&] {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                if (auto *ok = dialog->findChild<QPushButton *>("advancedApply")) applyDisabled = !ok->isEnabled();
                dialog->reject();
            }
        });
        media::editAdvanced(nullptr, badGpu, pciCaps, true);
        require(applyDisabled, "F-P0-15: editAdvanced() disables Apply when pinned adapter fails encoderCapability()");

        media::Settings legacyGpu = badGpu;
        legacyGpu.adapter = "dxgi:0000000012345678";
        bool legacyEnabled = false;
        QTimer::singleShot(0, [&] {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                if (auto *ok = dialog->findChild<QPushButton *>("advancedApply")) {
                    legacyEnabled = ok->isEnabled();
                    if (legacyEnabled) ok->click();
                    else dialog->reject();
                } else dialog->reject();
            }
        });
        const auto migrated = media::editAdvanced(nullptr, legacyGpu, pciCaps, true);
        require(legacyEnabled && migrated && migrated->adapter == "pci:10de:2783:12345678:a1:0",
                "F-P0-15: editAdvanced() migrates unique dxgi: adapter to stable pci: ID");

        // P1-5: AMF & QSV manual quality spinbox sets minimum=1 with empty specialValueText.
        for (const auto &hwEnc : {QStringLiteral("h264_amf"), QStringLiteral("hevc_qsv")}) {
            media::Settings qSet;
            qSet.player = media::Player::Local;
            qSet.encoder = hwEnc;
            qSet.adapter = hwEnc == "h264_amf" ? "pci:1002:744c:00000000:c8:0" : "pci:8086:56a0:00000000:08:0";
            qSet.qualityValue = 0;
            int minSeen = -1;
            QString specialSeen = "unset";
            QTimer::singleShot(0, [&] {
                if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                    if (auto *sp = dialog->findChild<QSpinBox *>("advancedQuality")) {
                        minSeen = sp->minimum();
                        specialSeen = sp->specialValueText();
                    }
                    dialog->reject();
                }
            });
            media::editAdvanced(nullptr, qSet, pciCaps, true);
            require(minSeen == 1 && specialSeen.isEmpty(),
                    "P1-5: " + hwEnc + " manual quality spinbox must enforce minimum=1 and clear specialValueText");
        }

        // P1-5: libx264 CRF 0 in Compatible mode disables Apply even with Phone::Preserve and Audio::Copy.
        media::Settings crf0;
        crf0.player = media::Player::Compatible;
        crf0.phone = media::Phone::Preserve;
        crf0.audio = media::Audio::Copy;
        crf0.encoder = "libx264";
        crf0.qualityValue = 0;
        bool crf0Blocked = false;
        QTimer::singleShot(0, [&] {
            if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                if (auto *ok = dialog->findChild<QPushButton *>("advancedApply")) crf0Blocked = !ok->isEnabled();
                dialog->reject();
            }
        });
        media::editAdvanced(nullptr, crf0, pciCaps, true);
        require(crf0Blocked, "P1-5: editAdvanced() blocks libx264 CRF 0 in Compatible mode even under Preserve/Copy");
    }

    // P1-5: choosePath() auto-generates localized save filters from extension (.jpg/.png/.webp/.tif/.mov/.mp4) and supports custom filter.
    {
        struct FilterCase { QString file, mustContain, customFilter; };
        const QList<FilterCase> cases{
            {"photo.jpg", "*.jpg *.jpeg", {}},
            {"shot.png", "*.png", {}},
            {"pic.webp", "*.webp", {}},
            {"scan.tiff", "*.tif *.tiff", {}},
            {"clip.mov", "*.mov", {}},
            {"movie.mp4", "*.mp4", {}},
            {"custom.bin", "Custom (*.bin)", "Custom (*.bin);;所有文件 (*.*)"},
        };
        for (const auto &fc : cases) {
            QString seenFilter;
            QTimer::singleShot(0, [&] {
                if (auto *dlg = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                    seenFilter = dlg->property("pickerFilter").toString();
                    dlg->reject();
                }
            });
            media::choosePath(nullptr, work.filePath(fc.file), work.absolutePath(),
                              media::PathMode::SaveFile, {}, {}, fc.customFilter);
            require(seenFilter.contains(fc.mustContain),
                    QString("P1-5 choosePath filter for %1 expected '%2', got '%3'").arg(fc.file, fc.mustContain, seenFilter));
        }
    }

    // P1-5: PresetPane skips disk entries colliding with built-ins and selects newly saved preset cleanly.
    {
        const QString presetWork = work.filePath("preset-pane-check");
        require(QDir().mkpath(presetWork), "create preset check dir");
        QFile pf(presetWork + "/media-presets.json");
        require(pf.open(QIODevice::WriteOnly | QIODevice::Truncate), "write colliding preset file");
        pf.write(QJsonDocument(QJsonObject{{"均衡", initial.toJson()}}).toJson());
        pf.close();
        bool builtInBlocked = false, savedSelected = false, customApplyLabel = false;
        QTimer::singleShot(0, [&] {
            if (auto *dlg = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                auto *combo = dlg->findChild<QComboBox *>("presetSaved");
                auto *name = dlg->findChild<QLineEdit *>("presetName");
                auto *save = dlg->findChild<QPushButton *>("presetSave");
                auto *apply = dlg->findChild<QPushButton *>("presetApply");
                if (combo && name && save && apply) {
                    customApplyLabel = apply->text() == QStringLiteral("应用到当前试压");
                    // Only built-ins (3) + "当前设置 · 新预设" (1) = 4 items; disk collision "均衡" was skipped!
                    const bool noCollision = combo->count() == 4;
                    name->setText("均衡");
                    builtInBlocked = noCollision && !save->isEnabled();
                    name->setText("安全新预设");
                    if (save->isEnabled()) save->click();
                    savedSelected = combo->currentIndex() == 4 && combo->currentText() == QStringLiteral("安全新预设");
                }
                dlg->reject();
            }
        });
        media::managePresetSections(nullptr, presetWork,
            {media::videoPresetSection(initial, cpuCaps, [](media::Settings) {}, "应用到当前试压")});
        require(customApplyLabel && builtInBlocked && savedSelected,
                "P1-5: PresetPane skips built-in collision, disables saving built-in name, and selects saved entry");
    }
}

void markerTrial(const QDir &work,const QString &ffmpeg,const QString &ffprobe,const QDir &samples) {
    require(work.mkpath("home") && work.mkpath("tmp"),"isolated media tool directories");
    media::Tools tools{work.absolutePath(),work.absolutePath(),ffmpeg,ffprobe,{},work.absolutePath()};
    const media::Capabilities caps{{"libx264","CPU",{},true,false}};
    media::Settings settings;
    settings.encoder="libx264";
    const auto path=samples.filePath("sequence-end.mp4");
    const auto openDesk=[&](const QString &file) {
        return std::unique_ptr<QWidget>(media::createTrialDesk(nullptr,tools,caps,settings,
            QFileInfo(file).fileName(),file,{},{}));
    };
    auto desk=openDesk(path);
    auto *start=desk->findChild<QDoubleSpinBox *>("trialStart");
    auto *length=desk->findChild<QDoubleSpinBox *>("trialLength");
    auto *trial=desk->findChild<QPushButton *>("trialRun");
    auto *status=desk->findChild<QLabel *>("trialStatus");
    require(start && length && trial && status,"marker trial controls");
    require(until([&]{return trial->isEnabled();}),"marker trial not ready: "+status->text()+" / "+status->toolTip());
    require(start->value()==0 && length->value()==3,"three-second video defaults to its full length");
    const auto compare=[&](double from,double seconds) {
        trial->click();
        const bool settled=until([&]{return trial->isEnabled() && (status->text()=="试压就绪" ||
            status->text()=="试压未完成" || status->text().contains("片段仍可播放"));},12000);
        require(settled && status->text()=="试压就绪",
            QString("trial %1–%2: %3 / %4").arg(from).arg(from+seconds).arg(status->text(),status->toolTip()));
        std::printf("CPU x264 trial %.0f–%.0f s: source and output frames ready\n",from,from+seconds);
    };
    compare(0,3); // Exercise the desk's untouched defaults.
    length->setValue(2);
    compare(0,2);
    start->setValue(2);
    length->setValue(1);
    compare(2,1);

    // P1-5: Desk "管理预设…" uses "应用到当前试压" button label.
    {
        auto *manageBtn = desk->findChild<QPushButton *>("deskPresets");
        require(manageBtn, "deskPresets button present");
        QString applyText;
        QTimer::singleShot(0, [&] {
            if (auto *dlg = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
                if (auto *apply = dlg->findChild<QPushButton *>("presetApply")) applyText = apply->text();
                dlg->reject();
            }
        });
        manageBtn->click();
        require(applyText == QStringLiteral("应用到当前试压"),
                "P1-5: Desk preset dialog apply button must read '应用到当前试压', got: " + applyText);
    }
    desk.reset();

    // P1-5: Desk rotated sourceDetail displays transposed dimensions; <0.24s video gives clear disabled warning;
    // playerProfile auto-family switch clears incompatible encoderPreset / cudaDecode.
    {
        const auto rotPath = work.filePath("f3-rot90.mp4");
        run(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-y", "-display_rotation:v:0", "90",
                     "-i", path, "-c", "copy", "-metadata:s:v:0", "rotate=90", rotPath});
        const auto shortPath = work.filePath("f3-short.mp4");
        run(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-y",
                     "-f", "lavfi", "-i", "color=c=green:s=192x108:r=25:d=0.12",
                     "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", shortPath});

        const media::Capabilities mixedCaps{
            {"hevc_nvenc", "NV", {}, true, true, "pci:10de:2783:00000000:a1:0", true, false},
            {"libx264", "CPU", {}, true, false},
        };
        media::Settings autoNv;
        autoNv.player = media::Player::Modern;
        autoNv.encoder.clear();
        autoNv.encoderPreset = "p5";
        autoNv.cudaDecode = true;
        std::unique_ptr<QWidget> rotDesk(media::createTrialDesk(nullptr, tools, mixedCaps, autoNv, "rot90.mp4", rotPath, {}, {}));
        auto *rotStatus = rotDesk->findChild<QLabel *>("trialStatus");
        auto *rotRun = rotDesk->findChild<QPushButton *>("trialRun");
        require(rotStatus && rotRun && until([&] { return !media::trialDeskBusy(rotDesk.get()); }), "rotated desk settled");
        bool foundRotatedDetail = false;
        for (auto *lbl : rotDesk->findChildren<QLabel *>()) {
            if (lbl->text().contains("×") && lbl->text().contains("条音轨")) {
                const auto dims = lbl->text().section("  ·  ", 0, 0).split("×");
                require(dims.size() == 2 && dims[0].toInt() < dims[1].toInt(),
                        "P1-5: rotated 90deg video sourceDetail must display portrait dims, got: " + lbl->text());
                foundRotatedDetail = true;
            }
        }
        require(foundRotatedDetail, "P1-5: located sourceDetail label");
        // Switch playerProfile from Modern (auto -> hevc_nvenc) to Compatible (auto -> libx264):
        // incompatible p5 + cudaDecode must auto-clear so trialRun becomes valid & enabled!
        QComboBox *profileBox = nullptr;
        for (auto *cb : rotDesk->findChildren<QComboBox *>()) {
            if (cb->findData(int(media::Player::Compatible)) >= 0 && cb->findData(int(media::Player::Modern)) >= 0) {
                profileBox = cb;
                break;
            }
        }
        require(profileBox != nullptr, "locate playerProfile combo");
        profileBox->setCurrentIndex(profileBox->findData(int(media::Player::Compatible)));
        QCoreApplication::processEvents();
        require(rotRun->isEnabled(), "P1-5: switching playerProfile in auto mode clears incompatible p5/CUDA so plan is valid");
        rotDesk.reset();

        std::unique_ptr<QWidget> shortDesk(media::createTrialDesk(nullptr, tools, caps, settings, "short.mp4", shortPath, {}, {}));
        auto *shortStatus = shortDesk->findChild<QLabel *>("trialStatus");
        auto *shortRun = shortDesk->findChild<QPushButton *>("trialRun");
        require(shortStatus && shortRun && until([&] { return !media::trialDeskBusy(shortDesk.get()); }), "short desk settled");
        require(!shortRun->isEnabled() && shortStatus->text().contains("0.24 秒"),
                "P1-5: <0.24s video disables trialRun with explicit warning, got: " + shortStatus->text());
        shortDesk.reset();
    }

    // F-P0-16 + P1-5: Mid-trial close() AND immediate delete of Desk with real ffmpeg.exe:
    // zero ProgressGate UAF crash AND owned QTemporaryDir deleted cleanly with no handle leak!
    {
        const auto slowSrc = work.filePath("f3-slow-src.mp4");
        run(ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-y",
                     "-f", "lavfi", "-i", "testsrc2=s=1280x720:r=30:d=4",
                     "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", slowSrc});
        media::Settings slowSet;
        slowSet.encoder = "libx264";
        slowSet.encoderPreset = "veryslow";
        slowSet.player = media::Player::Local;
        for (const bool directDelete : {false, true}) {
            auto owned = std::make_shared<QTemporaryDir>(work.filePath("f3-owned-XXXXXX"));
            require(owned->isValid(), "create owned trial temp dir");
            const QString ownedPath = owned->path();
            const QString copied = owned->filePath("input.mp4");
            require(QFile::copy(slowSrc, copied), "copy input into owned dir");
            QPointer<QWidget> d(media::createTrialDesk(nullptr, tools, caps, slowSet, "slow.mp4", copied, owned, {}));
            owned.reset(); // Only Desk (and its workers) now own the temp dir!
            auto *runBtn = d->findChild<QPushButton *>("trialRun");
            auto *cancelBtn = d->findChild<QPushButton *>("trialCancel");
            auto *prog = d->findChild<QProgressBar *>("deskProgress");
            require(runBtn && cancelBtn && prog && until([&] { return runBtn->isEnabled(); }), "slow desk ready");
            runBtn->click();
            require(until([&] { return media::trialDeskBusy(d.data()); }, 4000), "trial started");
            // Brief yield so ffmpeg actually starts emitting progress callbacks.
            QElapsedTimer w; w.start();
            while (w.elapsed() < 120) { QCoreApplication::processEvents(QEventLoop::AllEvents, 10); QThread::msleep(5); }
            if (!directDelete) {
                d->close();
                if (d && media::trialDeskBusy(d.data())) {
                    require(!cancelBtn->isEnabled(), "P1-5: closeEvent during active trial disables cancelButton");
                }
                require(until([&] { return d.isNull(); }, 10000), "F-P0-16: Desk closes cleanly after cancelling mid-trial");
            } else {
                delete d.data();
                // Drain queued progress lambdas after Desk destruction (must not UAF!).
                QElapsedTimer drain; drain.start();
                while (drain.elapsed() < 300) { QCoreApplication::processEvents(QEventLoop::AllEvents, 10); QThread::msleep(5); }
            }
            require(until([&] { return !QFileInfo::exists(ownedPath); }, 10000),
                    QString("P1-5: owned temp dir leaked after mid-trial %1: %2")
                        .arg(directDelete ? "delete" : "close", ownedPath));
        }
        std::printf("F-P0-16 mid-trial close + immediate delete: 0 UAF, owned temp dirs cleanly removed\n");
    }

    media::Engine engine(tools);
    media::Cancel cancel=false;
    const auto in=engine.inspect(path,cancel);
    const auto plan=engine.makePlan(in,settings,caps);
    auto full=engine.encode(in,plan,{},cancel);
    require(full.finished() && full.report.mediaValid() && full.report.sizePass,
            "full encode succeeds on sequence-end clip: "+full.error+" "+full.report.error);
    std::printf("CPU x264 full encode: %lld -> %lld bytes\n",
        static_cast<long long>(in.bytes),static_cast<long long>(full.report.outputBytes));
    // H3: after removing residual -xerror -err_detect explode, a minor truncated final EOF slice
    // no longer aborts the entire transcode of consumer phone videos.
    const auto broken=engine.inspect(samples.filePath("broken-slice.mp4"),cancel);
    const auto brokenPlan=engine.makePlan(broken,settings,caps);
    require(broken.ok() && brokenPlan.valid(),"broken sample must reach encoding");
    const auto complete=engine.encode(broken,brokenPlan,{},cancel);
    require(complete.finished() && complete.report.mediaValid(),"minor truncated EOF slice encodes cleanly without -xerror");
    std::printf("broken-slice: EOF slice tolerated cleanly\n");
}

void previewPlayChecks(const QDir &work, const QString &ffmpeg, const QString &ffprobe) {
    // R6.1 (R6-18): previewPlayWindowSize() mirrors Desk::playWindowSize() with SAR + rotation + 85% screen bounds.
    const auto makeProbeJson = [](int w, int h, const QString &sar = "1:1", std::optional<double> matrixRot = {},
                                  const QString &tagRot = {}) {
        QJsonObject s{{"codec_type", "video"}, {"codec_name", "h264"}, {"width", w}, {"height", h},
                      {"sample_aspect_ratio", sar}};
        if (matrixRot) {
            s["side_data_list"] = QJsonArray{QJsonObject{
                {"side_data_type", "Display Matrix"}, {"rotation", *matrixRot}}};
        }
        if (!tagRot.isEmpty()) s["tags"] = QJsonObject{{"rotate", tagRot}};
        return QJsonDocument(QJsonObject{{"streams", QJsonArray{s}}}).toJson(QJsonDocument::Compact);
    };
    const QSize fhd(1920, 1040);
    require(previewPlayWindowSize(makeProbeJson(1080, 1920), fhd) == QSize(360, 640),
            "previewPlayWindowSize portrait 1080x1920");
    require(previewPlayWindowSize(makeProbeJson(1080, 2400), fhd) == QSize(288, 640),
            "previewPlayWindowSize tall phone 1080x2400");
    require(previewPlayWindowSize(makeProbeJson(1920, 1080, "1:1", -90.0), fhd) == QSize(360, 640),
            "previewPlayWindowSize rotated Display Matrix -90");
    require(previewPlayWindowSize(makeProbeJson(1920, 1080, "1:1", {}, "90"), fhd) == QSize(360, 640),
            "previewPlayWindowSize rotated tag 90");
    require(previewPlayWindowSize(makeProbeJson(1920, 1080), fhd) == QSize(960, 540),
            "previewPlayWindowSize landscape 1920x1080");
    require(previewPlayWindowSize(makeProbeJson(320, 180, "2:1"), fhd) == QSize(960, 270),
            "previewPlayWindowSize SAR 2:1");
    const auto smallScreen = previewPlayWindowSize(makeProbeJson(1080, 1920), {1024, 600});
    require(smallScreen.width() <= int(1024 * 0.85) && smallScreen.height() <= int(600 * 0.85) &&
            std::abs(double(smallScreen.width()) / double(smallScreen.height()) - 9.0 / 16.0) < 0.01,
            "previewPlayWindowSize 85% small-screen portrait cap");

    // End-to-end Preview::openLocal() -> real ffprobe + real ffmpeg + fake ffplay argv capture.
    const QString fakePlayer = QCoreApplication::applicationDirPath() + "/s06_fake_media.exe";
    require(QFileInfo(fakePlayer).isFile(), "s06_fake_media.exe missing beside s07_checks");
    RunPaths paths;
    paths.base = work.absolutePath();
    paths.work = work.filePath("preview-work");
    paths.ffmpeg = ffmpeg;
    paths.ffprobe = ffprobe;
    paths.ffplay = fakePlayer;
    for (const auto *sub : {"/runtime", "/tmp", "/home"})
        require(QDir().mkpath(paths.work + sub), "create isolated preview runtime");
    const QString playerArgsPath = paths.work + "/runtime/player-args.txt";

    const QStringList ff{"-hide_banner", "-v", "error", "-nostdin", "-n"};
    const auto landSrc = work.filePath("land.mp4");
    const auto rotPortrait = work.filePath("rot-portrait.mp4");
    run(ffmpeg, ff + QStringList{"-f", "lavfi", "-i", "color=c=blue:s=192x108:r=25:d=0.4",
                                 "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", landSrc});
    run(ffmpeg, ff + QStringList{"-display_rotation:v:0", "90", "-i", landSrc, "-c", "copy",
                                 "-metadata:s:v:0", "rotate=90", rotPortrait});

    // 5-frame 256x144 AV1 IVF + embedded MJPEG attached_pic cover.
    const auto av1Ivf = work.filePath("av1.ivf");
    {
        QFile f(av1Ivf);
        require(f.open(QIODevice::WriteOnly | QIODevice::NewOnly), "write av1.ivf");
        const auto bytes = QByteArray::fromBase64(
            "REtJRgAAIABBVjAxAAGQABkAAAABAAAABQAAAAAAAAA0AAAAAAAAAAAAAAASAAoLAAAABDv+PAIZgEAyIxABJUEKKKKBIACAGCAQ"
            "nsocQfyt+ggRux65XF9r5sKtZgd4HgAAAAEAAAAAAAAAEgAyGjAECApy7kj8CEUUUQUABADBgABv6+8WFb8nHQAAAAIAAAAAAAAA"
            "EgAyGTAIBCFO7kj8CEUUUQUABADBgACJuC3M03AcAAAAAwAAAAAAAAASADIYMAwCHCruSPwIRRRRBQAEAMGAAJnsVuzoGwAAAAQA"
            "AAAAAAAAEgAyFzAQAROG7kj8CEUUUQUABADBgACjkUwj");
        require(f.write(bytes) == bytes.size(), "write av1.ivf data");
    }
    const auto coverJpg = work.filePath("cover.jpg");
    const auto av1Cover = work.filePath("av1-cover.mp4");
    run(ffmpeg, ff + QStringList{"-f", "lavfi", "-i", "color=c=red:s=64x64:d=1", "-frames:v", "1", "-q:v", "10", coverJpg});
    run(ffmpeg, ff + QStringList{"-i", av1Ivf, "-i", coverJpg, "-map", "0:v", "-map", "1:v", "-c", "copy",
                                 "-disposition:v:1", "attached_pic", av1Cover});

    const auto capturePlay = [&](const QString &videoPath, QImage &gotFrame) {
        QFile::remove(playerArgsPath);
        gotFrame = {};
        Preview preview(paths, nullptr);
        QObject::connect(&preview, &Preview::frame, &preview, [&](QImage img) { gotFrame = std::move(img); });
        preview.openLocal(videoPath, quint64(QFileInfo(videoPath).size()), {}, true);
        require(until([&] {
            return preview.playing() && QFileInfo(playerArgsPath).size() > 0;
        }, 12000), "Preview::play did not invoke ffplay for " + videoPath);
        preview.close();
        QFile f(playerArgsPath);
        require(f.open(QIODevice::ReadOnly), "read player-args.txt");
        QStringDecoder utf16(QStringDecoder::Utf16LE);
        QString text = utf16(f.readAll());
        return text.remove('\r').split('\n', Qt::SkipEmptyParts);
    };
    const auto flagValue = [](const QStringList &args, const QString &flag) {
        const auto idx = args.indexOf(flag);
        return idx >= 0 && idx + 1 < args.size() ? args[idx + 1] : QString{};
    };
    const auto *scr = QGuiApplication::primaryScreen();
    const QSize avail = scr ? scr->availableGeometry().size() : QSize{};

    // 1. Rotated portrait video passes constrained portrait -x and -y (no overflow).
    QImage portraitFrame;
    const auto portraitArgs = capturePlay(rotPortrait, portraitFrame);
    require(!portraitFrame.isNull(), "Preview::probe extracted thumbnail for rotated portrait");
    const auto expectPortrait = previewPlayWindowSize(QSizeF(108, 192), avail);
    require(flagValue(portraitArgs, "-x") == QString::number(expectPortrait.width()) &&
            flagValue(portraitArgs, "-y") == QString::number(expectPortrait.height()) &&
            expectPortrait.width() < expectPortrait.height(),
            QString("R6.1 Preview::play portrait args mismatch: -x=%1 -y=%2 expected %3x%4")
                .arg(flagValue(portraitArgs, "-x"), flagValue(portraitArgs, "-y"))
                .arg(expectPortrait.width()).arg(expectPortrait.height()));

    // 2. AV1 with attached_pic cover extracts real thumbnail AND omits global -vcodec libdav1d.
    QImage av1Frame;
    const auto av1Args = capturePlay(av1Cover, av1Frame);
    require(!av1Frame.isNull(), "R6.1 Preview::probe decodes AV1 with attached_pic cover without global -c:v libdav1d");
    const auto expectAv1 = previewPlayWindowSize(QSizeF(256, 144), avail);
    require(!av1Args.contains("-vcodec") && !av1Args.contains("-c:v") && !av1Args.contains("libdav1d"),
            "R6.1 Preview::play must not pass global -vcodec libdav1d for AV1 with cover");
    require(flagValue(av1Args, "-x") == QString::number(expectAv1.width()) &&
            flagValue(av1Args, "-y") == QString::number(expectAv1.height()),
            "R6.1 Preview::play passes exact -x/-y for AV1 cover clip");
}
}

int main(int argc, char **argv) {
    if (argc == 3 && QByteArrayView(argv[1]) == "--player-child") return playerChild(QByteArrayView(argv[2]) == "noisy");
    if (argc == 2 && QByteArrayView(argv[1]) == "--cuda-probe") return cudaProbeChild();
    QApplication app(argc, argv);
    try {
        const auto args = app.arguments();
        require(args.size() == 6, "usage: s07_checks mode work ffmpeg ffprobe helper");
        const QDir work(args[2]);
        if (args[1] == "s07-orientation") orientation(work, args[3], args[4], args[5]);
        else if (args[1] == "s07-audio_prefix") audioPrefix(work, args[3], args[4], args[5]);
        else if (args[1] == "s07-thumb_lifecycle") thumbLifecycle(work);
        else if (args[1] == "s07-player_pipe") playerPipe(work);
        else if (args[1] == "s07-cuda_env") cudaEnv(work);
        else if (args[1] == "s07-trial_desk") trialDeskChecks(work);
        else if (args[1] == "s07-marker_trial") markerTrial(work,args[3],args[4],QDir(args[5]));
        else if (args[1] == "s07-preview_play") previewPlayChecks(work, args[3], args[4]);
        else require(false, "unknown S07 case");
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
