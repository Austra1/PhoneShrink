#include "core_video_fixtures.h"
#include "image/photo.h"
#include "image/preview.h"
#include "queue/image_backend.h"
#include "queue/queue.h"
#include "queue/window.h"
#include <QApplication>
#include <QBuffer>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QImageWriter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QProcess>
#include <QPushButton>
#include <QTest>
#include <QTimer>
#include <QtEndian>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <tiffio.h>
#include <windows.h>

using namespace phoneshrink;
using namespace phoneshrink::queue;
namespace {
const QByteArray root = "/storage/emulated/0", folder = root + "/DCIM/Synthetic";
const QByteArray stampText = "2024-05-01 12:34:56.123456789 +0000";

void must(bool b, const QString &s) {
    if (!b) throw std::runtime_error(s.toStdString());
}
void put(const QString &path, const QByteArray &data) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    must(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(data) == data.size(), path);
}
QByteArray take(const QString &path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
}
bool until(const std::function<bool()> &f, int ms = 20000) {
    QElapsedTimer t;
    t.start();
    do {
        QTest::qWait(15);
        if (f()) return true;
    } while (t.elapsed() < ms);
    return false;
}

class AdbFixture final : public QObject, public Source {
public:
    explicit AdbFixture(QString path) : disk(std::move(path)) { must(QDir().mkpath(disk), "create fake phone dir"); }
    QString disk;
    DeviceRef device{"fake-adb-session", "fixture-not-a-real-serial", 1, Connection::Ready, "Synthetic Android"};
    bool connected = true, permit = true, breakBeforeRetire = false, failRefresh = false;
    QByteArray anchor = "70:6";
    QHash<QByteArray, FileObservation> built;
    int copies = 0, moved = 0, regularReplaces = 0, pulls = 0;

    QString file(const QByteArray &path) const { return disk + "/" + QString::fromUtf8(path.mid(path.lastIndexOf('/') + 1)); }
    QString target(const Job &j) const { return disk + "/" + j.phoneTarget->name; }
    FileObservation add(const QByteArray &name, const QByteArray &data) {
        const auto path = folder + "/" + name;
        put(file(path), data);
        FileObservation f{root, path, quint64(data.size()), 70, quint64(100 + built.size()), 1714566896, stampText, false};
        built.insert(path, f);
        return f;
    }

    bool current(const DeviceRef &d) const override { return connected && d == device; }
    bool supportsReplace() const override { return true; }
    bool bindForRead(DeviceRef &d) const override {
        if (!connected || d.serial != device.serial) return false;
        d = device;
        return true;
    }
    bool bindForReplace(DeviceRef &d) const override { return bindForRead(d); }
    bool imageWriteAccepted(const DeviceRef &d, const FileObservation &, image::Format) const override { return current(d); }
    void freezeDirectory(const DeviceRef &, const FileObservation &, AnchorDone cb) override { cb({}, anchor); }
    QString placementIssue(const DeviceRef &d, const FileObservation &f, const QString &ext, bool) const override {
        return permit && current(d) && f.path.startsWith(folder + "/") &&
                       QStringList{".mp4", ".png", ".webp", ".jpg", ".jpeg"}.contains(ext.toLower())
                   ? QString{}
                   : QString("模拟设备缺少此目录或目标格式的写权限");
    }
    void pull(const Job &j, const QString &local, Done cb) override {
        ++pulls;
        QTimer::singleShot(5, this, [=, this] {
            QFile::remove(local);
            if (!current(j.device) || built.value(j.source.path) != j.source || !QFile::copy(file(j.source.path), local))
                cb({"模拟源文件快照已变化"});
            else
                cb({});
        });
    }
    void stop() override {}
    void replace(const Job &j, const QString &candidate, Done cb, Phase) override {
        must(!j.phoneTarget && j.writePhase && j.backup == j.original, "same-name replace receives backup & intent");
        QTimer::singleShot(5, this, [=, this] {
            if (!current(j.device)) { cb({"已断开", true}); return; }
            if (j.writePhase == 1) {
                ++regularReplaces;
                put(file(j.source.path), take(candidate));
            }
            cb({{}, false, failRefresh ? GalleryRefresh::RequestFailed : GalleryRefresh::Requested});
        });
    }
    void publish(const Job &j, const QString &candidate, MtpWriter::PublishRecord mark, Done done, Phase phase,
                 MtpWriter::PublishIntent intent = {}) override {
        QTimer::singleShot(5, this, [=, this, mark = std::move(mark), done = std::move(done),
                                     phase = std::move(phase), intent = std::move(intent)] {
            if (!current(j.device)) { done({"已断开", true}); return; }
            if (phase) phase("复查手机原目录与空间");
            const auto p = *j.phoneTarget;
            if (!p.anchor.isEmpty() && p.anchor != anchor) {
                done({"手机原目录身份已变化", false, GalleryRefresh::NotAttempted, true, {}, {}, !j.writePhase});
                return;
            }
            const auto oldPath = file(j.source.path);
            const auto newPath = target(j);
            const bool alreadyVerified = p.receipt.value("verified").toBool();
            if (!alreadyVerified) {
                if (built.value(j.source.path) != j.source || !QFileInfo::exists(oldPath)) {
                    done({"手机原文件身份已变化", false, GalleryRefresh::NotAttempted, true, {}, {}, !j.writePhase});
                    return;
                }
                // Case-insensitive collision check in simulated phone folder
                for (const auto &entry : QDir(disk).entryList(QDir::Files)) {
                    if (entry.compare(p.name, Qt::CaseInsensitive) == 0) {
                        done({"目标名称已被占用；未覆盖已有文件", false, GalleryRefresh::NotAttempted, true, {}, {}, !j.writePhase});
                        return;
                    }
                }
                if (!j.writePhase && intent && !intent()) {
                    done({"无法保存写入意图", false, GalleryRefresh::NotAttempted, false, {}, {}, true});
                    return;
                }
                put(newPath, take(candidate));
                ++copies;
                QJsonObject rcpt = p.receipt;
                rcpt["inode"] = "70:702";
                rcpt["verified"] = true;
                if (!mark(rcpt)) { done({"无法保存回执"}); return; }
            }
            if (p.retireSource && !p.receipt.value("retired").toBool()) {
                if (breakBeforeRetire) {
                    breakBeforeRetire = false;
                    connected = false;
                    done({"模拟移走旧原件前断开", true});
                    return;
                }
                if (QFileInfo::exists(oldPath)) {
                    must(QFile::remove(oldPath), "retire simulated old source");
                    ++moved;
                }
                QJsonObject rcpt = p.receipt;
                rcpt["inode"] = "70:702";
                rcpt["verified"] = true;
                rcpt["retired"] = true;
                if (!mark(rcpt)) { done({"无法保存退休回执"}); return; }
            }
            done({{}, false, failRefresh ? GalleryRefresh::RequestFailed : GalleryRefresh::Requested});
        });
    }
};

void run(QString out, QString ffmpeg, QString ffprobe) {
    must(QDir().mkpath(out + "/tmp") && QDir().mkpath(out + "/home") && QDir().mkpath(out + "/export"),
         "private test dirs");
    media::Tools t{out, out, ffmpeg, ffprobe, {}, out};
    const auto input = tests::compatibleSdrFixture(t, out + "/samples");
    const auto video = take(input);
    must(!video.isEmpty(), "real SDR fixture");

    const auto png = out + "/samples/source.png";
    QImage picture(640, 480, QImage::Format_ARGB32);
    quint32 noise = 1;
    for (int y = 0; y < picture.height(); ++y)
        for (int x = 0; x < picture.width(); ++x) {
            noise = 1664525U * noise + 1013904223U;
            const int shade = int(noise >> 27);
            picture.setPixel(x, y, qRgba((x + shade) % 255, (y + shade) % 255, (x + y + shade) % 255, x < 80 ? 100 : 255));
        }
    must(picture.save(png, "PNG", 0), "PNG fixture");
    const auto originalPng = take(png);

    AdbFixture phone(out + "/simulated-phone");
    auto codec = std::make_shared<LocalImageProcessor>();
    image::Cancel inspect{false};
    const auto losses = image::photoLosses(image::inspectPhotoFile(png, inspect), image::Format::WebP);
    const auto loss = image::makePhotoPlan(image::Format::Png, image::Format::WebP, false, 67, losses, 0);
    must(loss.has_value(), "chosen WebP plan");

    auto settings = media::Settings{};
    settings.encoder = "libx264";
    settings.player = media::Player::Local;
    settings.qualityLevel = media::PresetCompact;
    settings.sdr4208 = true;
    settings.stereoAac = true;
    settings.omitSubtitles = {2, 3};
    settings.validation = media::Validation::Quick;

    const auto make = [&] {
        auto q = std::make_unique<Queue>(out + "/queue", t, phone, codec);
        q->selectDraftDevice(phone.device);
        q->discover();
        must(until([&] { return !q->checking() && !q->capabilities().isEmpty(); }), "probe CPU encoder fixture");
        return q;
    };
    auto q = make();
    const auto itemsFor = [&](const FileObservation &f, MediaKind kind) {
        return toSourceItems(BrowseSelection{phone.device, {f}, kind, 1}, kind);
    };
    const auto verifyIdle = [&](State expected) {
        const auto done = until([&] { return !q->busy() && q->jobs().back().state == expected; });
        const auto j = q->jobs().back();
        must(done, j.detail + "\n" + QString::fromUtf8(QJsonDocument(j.json()).toJson()));
        must(Job::read(QJsonDocument(j.json()).toJson()).has_value(), "serialized job valid: " + j.detail);
        return j;
    };
    const auto start = [&](bool preview = false) { must(q->startBatch(preview).ok(), "start draft explicitly"); };
    const auto photo = [&](const FileObservation &f, OutputMode mode, bool keep = true) {
        const FrozenPhotos plans{{f.path, loss->toJson()}};
        const auto result = q->enqueueImages(itemsFor(f, MediaKind::Image), image::Preset::Balanced,
                                             mode == OutputMode::Computer ? out + "/export" : QString{}, mode, keep, {},
                                             &plans);
        must(!result.focusId.isEmpty(), result.message);
    };
    const auto movie = [&](const FileObservation &f, OutputMode mode, const media::Settings &s, bool keep = true) {
        const auto result = q->enqueueVideos(itemsFor(f, MediaKind::Video), s, out + "/export", mode, keep);
        must(!result.focusId.isEmpty(), result.message);
    };

    // 1. PC photo leaves phone alone
    const auto original = phone.add("C-photo.png", originalPng);
    photo(original, OutputMode::Computer, false);
    start();
    const auto pcPhoto = verifyIdle(State::Completed);
    must(QFileInfo::exists(pcPhoto.target) && phone.copies == 0, "PC photo leaves phone alone");

    // 2. ADB PhoneCopy keeps PNG and creates verified WebP
    photo(original, OutputMode::PhoneCopy, false);
    must(q->jobs().back().draft && phone.copies == 0, "copy draft does not write");
    start();
    const auto copyPhoto = verifyIdle(State::Completed);
    must(phone.copies == 1 && take(phone.file(original.path)) == originalPng && take(phone.target(copyPhoto)).startsWith("RIFF"),
         "ADB copy kept PNG and created verified WebP");

    // 3. Cross-format video replace with previewBeforeWrite + disconnect before retire + SQLite reopen resume
    const auto source = phone.add("Clip.mov", video);
    movie(source, OutputMode::PhoneReplace, settings, true);
    start(true);
    auto cross = verifyIdle(State::NeedsReview);
    must(cross.report["mediaValid"].toBool() && !QFileInfo::exists(phone.target(cross)) && cross.backup == cross.original,
         "explicit review and local backup before cross replacement");
    phone.breakBeforeRetire = true;
    must(q->approve(cross.id).ok(), "explicit approval");
    cross = verifyIdle(State::Paused);
    must(cross.phoneTarget->receipt["verified"].toBool() && phone.moved == 0 &&
         take(phone.file(source.path)) == video && QFileInfo::exists(phone.target(cross)) &&
         take(inputPath(q->workspace(), cross)) == video,
         "interruption leaves verified new and original plus backup");
    q.reset();
    phone.connected = true;
    q = make();
    must(q->jobs().back().phoneTarget->receipt["verified"].toBool(), "receipt persists after restart");
    must(q->resume().ok(), "resume interrupted retire");
    const auto replaced = verifyIdle(State::Completed);
    must(!QFileInfo::exists(phone.file(source.path)) && phone.moved == 1 && phone.copies == 2 && replaced.runs == 1 &&
         take(inputPath(q->workspace(), replaced)) == video,
         "recovery reuses readback identity and keeps recoverable backup");

    // 4. saveInstead converts NeedsReview to computer export without re-encoding or touching phone
    const auto change = phone.add("Change.mov", video);
    movie(change, OutputMode::PhoneReplace, settings, true);
    start(true);
    const auto pending = verifyIdle(State::NeedsReview);
    const auto destination = out + "/export/switched.mp4";
    must(q->saveInstead(pending.id, destination).ok(), "saveInstead from NeedsReview");
    const auto saved = verifyIdle(State::Completed);
    must(saved.mode == OutputMode::Computer && !saved.phoneTarget && !QFileInfo::exists(phone.target(pending)) &&
         take(phone.file(change.path)) == video && QFileInfo::exists(destination),
         "saveInstead exports locally without writing to phone");

    // 5. Same-format video replace
    const auto same = phone.add("Same.mp4", video);
    movie(same, OutputMode::PhoneReplace, settings, true);
    start(true);
    const auto sameReady = verifyIdle(State::NeedsReview);
    must(take(phone.file(same.path)) == video && q->approve(sameReady.id).ok(), "explicit same-name approval");
    const auto sameDone = verifyIdle(State::Completed);
    must(phone.regularReplaces == 1 && take(phone.file(same.path)).size() < video.size() && sameDone.backup.valid(),
         "same-format replace with backup");

    // 6. Video PhoneCopy keeps MOV and creates verified MP4
    const auto videoCopy = phone.add("VideoCopy.mov", video);
    movie(videoCopy, OutputMode::PhoneCopy, settings, false);
    start();
    const auto resultCopy = verifyIdle(State::Completed);
    must(resultCopy.phoneTarget->name.endsWith(".mp4") && take(phone.file(videoCopy.path)) == video,
         "video copy keeps MOV and creates verified MP4");

    // 7. Precondition failure isolation (collision / source drift)
    {
        const auto shot = phone.add("collision.png", originalPng);
        photo(shot, OutputMode::PhoneCopy, false);
        const auto draft = q->jobs().back();
        put(phone.target(draft), "do not touch");
        const int count = phone.copies;
        start();
        const auto failed = verifyIdle(State::Failed);
        must(failed.writePhase == 0 && take(phone.target(draft)) == "do not touch" && phone.copies == count,
             "target collision never overwrites and keeps writePhase=0");
    }

    // 8. TIFF -> JPEG replace + offline restoreBackup
    const auto tiff = out + "/samples/original.tiff";
    const auto rgb = picture.convertToFormat(QImage::Format_RGB888);
    {
        std::unique_ptr<TIFF, decltype(&TIFFClose)> writer(
            TIFFOpenW(reinterpret_cast<const wchar_t *>(tiff.utf16()), "w"), TIFFClose);
        auto *tw = writer.get();
        must(tw && TIFFSetField(tw, TIFFTAG_IMAGEWIDTH, rgb.width()) && TIFFSetField(tw, TIFFTAG_IMAGELENGTH, rgb.height()) &&
             TIFFSetField(tw, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB) && TIFFSetField(tw, TIFFTAG_SAMPLESPERPIXEL, 3) &&
             TIFFSetField(tw, TIFFTAG_BITSPERSAMPLE, 8) && TIFFSetField(tw, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG) &&
             TIFFSetField(tw, TIFFTAG_ROWSPERSTRIP, 16), "create TIFF fixture");
        QByteArray row(rgb.width() * 3, '\0');
        for (int y = 0; y < rgb.height(); ++y) {
            std::memcpy(row.data(), rgb.constScanLine(y), size_t(row.size()));
            must(TIFFWriteScanline(tw, row.data(), uint32_t(y), 0) == 1, "write TIFF scanline");
        }
    }
    const auto tiffBytes = take(tiff);
    const auto tiffSource = phone.add("RestoreOriginal.tiff", tiffBytes);
    const auto tiffInfo = image::inspectPhotoFile(tiff, inspect);
    const auto jpeg = image::makePhotoPlan(image::Format::Tiff, image::Format::Jpeg, false, 50,
                                           image::photoLosses(tiffInfo, image::Format::Jpeg), 0);
    must(jpeg.has_value(), "freeze TIFF to JPEG");
    const FrozenPhotos tiffPlans{{tiffSource.path, jpeg->toJson()}};
    const auto queued = q->enqueueImages(itemsFor(tiffSource, MediaKind::Image), image::Preset::Balanced, {},
                                         OutputMode::PhoneReplace, true, {}, &tiffPlans);
    must(!queued.focusId.isEmpty(), queued.message);
    start(true);
    const auto toReview = verifyIdle(State::NeedsReview);
    must(q->approve(toReview.id).ok(), "approve TIFF to JPEG");
    const auto replacedTiff = verifyIdle(State::Completed);
    const auto backup = inputPath(q->workspace(), replacedTiff);
    must(!QFileInfo::exists(phone.file(tiffSource.path)) && take(backup) == tiffBytes &&
         take(phone.target(replacedTiff)).startsWith(QByteArray::fromHex("ffd8")),
         "exact TIFF backup, JPEG at target path");

    const auto incorrect = out + "/export/wrong.webp";
    must(!q->restoreBackup(replacedTiff.id, incorrect).ok() && !QFileInfo::exists(incorrect),
         "wrong extension rejected for restore");
    const auto restored = out + "/export/restored.tif";
    QString restoreId;
    phone.connected = false;
    must(q->restoreBackup(replacedTiff.id, restored, &restoreId).ok() && !restoreId.isEmpty(), "offline restore enqueued");
    const auto restoredJob = verifyIdle(State::Completed);
    must(restoredJob.restore() && restoredJob.id == restoreId && take(restored) == tiffBytes, "offline restore is byte-exact");

    // 9. SQLite reopen preserves every row cleanly
    const auto before = q->jobs();
    q.reset();
    q = std::make_unique<Queue>(out + "/queue", t, phone, codec);
    must(q->error().isEmpty() && q->jobs().size() == before.size(), "all rows reopen cleanly");
    for (qsizetype i = 0; i < before.size(); ++i)
        must(q->jobs()[i].json() == before[i].json(), "restart preserved row");
    std::puts("r612_save_workflow_adb: PASS");
}

QByteArray s03ExifTiff(quint16 orientation) {
    QByteArray tiff("II\x2a\x00\x08\x00\x00\x00", 8);
    auto u16 = [](quint16 v) { QByteArray b(2, Qt::Uninitialized); qToLittleEndian(v, b.data()); return b; };
    auto u32 = [](quint32 v) { QByteArray b(4, Qt::Uninitialized); qToLittleEndian(v, b.data()); return b; };
    tiff += u16(1) + u16(0x0112) + u16(3) + u32(1) + u16(orientation) + u16(0) + u32(0);
    return tiff;
}
QByteArray s03PngChunk(const QByteArray &tag, const QByteArray &data) {
    QByteArray out(4, Qt::Uninitialized);
    qToBigEndian(quint32(data.size()), out.data());
    const QByteArray body = tag + data;
    quint32 crc = 0xffffffffu;
    for (const char ch : body) {
        crc ^= quint8(ch);
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (crc & 1u ? 0xedb88320u : 0u);
    }
    QByteArray tail(4, Qt::Uninitialized);
    qToBigEndian(~crc, tail.data());
    return out + body + tail;
}
QImage s03OrientedScene(int w, int h) {
    QImage img(w, h, QImage::Format_RGB888);
    quint32 rng = 0x533033u;
    for (int y = 0; y < h; ++y) {
        const bool top = y < h / 2;
        uchar *row = img.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const bool left = x < w / 2;
            rng = rng * 1664525u + 1013904223u;
            const int n = int((rng >> 26) & 15);
            uchar r = 0, g = 0, b = 0;
            if (top && left)       { r = uchar(225 + n); g = uchar(15 + n);  b = uchar(15 + n); }
            else if (top && !left) { r = uchar(15 + n);  g = uchar(215 + n); b = uchar(15 + n); }
            else if (!top && left) { r = uchar(15 + n);  g = uchar(35 + n);  b = uchar(225 + n); }
            else                   { r = uchar(230 + n); g = uchar(210 + n); b = uchar(15 + n); }
            row[x * 3] = r; row[x * 3 + 1] = g; row[x * 3 + 2] = b;
        }
    }
    return img;
}
void verifyOrient6ViewerImage(const QImage &img, int srcW, int srcH, const QString &label) {
    must(!img.isNull() && img.size() == QSize(srcH, srcW),
         QString("%1: expected %2x%3, got %4x%5").arg(label).arg(srcH).arg(srcW).arg(img.width()).arg(img.height()));
    const QColor tl = img.pixelColor(img.width() / 4, img.height() / 4);
    const QColor tr = img.pixelColor((img.width() * 3) / 4, img.height() / 4);
    const QColor bl = img.pixelColor(img.width() / 4, (img.height() * 3) / 4);
    const QColor br = img.pixelColor((img.width() * 3) / 4, (img.height() * 3) / 4);
    must(tl.blue() > tl.red() + 100 && tl.blue() > tl.green() + 100, label + " TL must be Blue");
    must(tr.red() > tr.green() + 100 && tr.red() > tr.blue() + 100, label + " TR must be Red");
    must(bl.red() > bl.blue() + 100 && bl.green() > bl.blue() + 100, label + " BL must be Yellow");
    must(br.green() > br.red() + 100 && br.green() > br.blue() + 100, label + " BR must be Green");
}

void runS03ReviewViewer(const QString &out) {
    must(QDir().mkpath(out + "/samples") && QDir().mkpath(out + "/export") && QDir().mkpath(out + "/queue"),
         "create S03 viewer isolated dirs");
    QStringList qtFormats;
    for (const auto &f : QImageReader::supportedImageFormats()) qtFormats << QString::fromLatin1(f).toLower();
    must(!qtFormats.contains("webp") && !qtFormats.contains("tiff"),
         "S03 viewer test must run without Qt WebP/TIFF plugins; loaded: " + qtFormats.join(','));
    must(qtFormats.contains("jpeg") && qtFormats.contains("png"), "bundled Qt plugins must include JPEG and PNG");

    constexpr int srcW = 320, srcH = 200;
    const QImage base = s03OrientedScene(srcW, srcH);

    QByteArray jpegBytes;
    {
        QBuffer buf(&jpegBytes);
        buf.open(QIODevice::WriteOnly);
        QImageWriter w(&buf, "jpeg");
        w.setQuality(100);
        must(w.write(base), "write S03 JPEG base");
    }
    const QByteArray exifPayload = QByteArray("Exif\0\0", 6) + s03ExifTiff(6);
    QByteArray app1("\xff\xe1", 2);
    {
        QByteArray len(2, Qt::Uninitialized);
        qToBigEndian(quint16(exifPayload.size() + 2), len.data());
        app1 += len + exifPayload;
    }
    jpegBytes = jpegBytes.first(2) + app1 + jpegBytes.sliced(2);
    const QString jpgSample = out + "/samples/orient6.jpg";
    put(jpgSample, jpegBytes);

    QByteArray pngBytes;
    {
        QBuffer buf(&pngBytes);
        buf.open(QIODevice::WriteOnly);
        QImageWriter w(&buf, "png");
        w.setCompression(0);
        must(w.write(base), "write S03 PNG base");
    }
    pngBytes = pngBytes.first(33) + s03PngChunk("eXIf", s03ExifTiff(6)) + pngBytes.sliced(33);
    const QString pngSample = out + "/samples/orient6.png";
    put(pngSample, pngBytes);

    const QString tiffSample = out + "/samples/orient6.tiff";
    {
        std::unique_ptr<TIFF, decltype(&TIFFClose)> tw(
            TIFFOpenW(reinterpret_cast<const wchar_t *>(tiffSample.utf16()), "w"), TIFFClose);
        must(tw != nullptr, "open S03 TIFF sample");
        TIFFSetField(tw.get(), TIFFTAG_IMAGEWIDTH, uint32_t(srcW));
        TIFFSetField(tw.get(), TIFFTAG_IMAGELENGTH, uint32_t(srcH));
        TIFFSetField(tw.get(), TIFFTAG_BITSPERSAMPLE, uint16_t(8));
        TIFFSetField(tw.get(), TIFFTAG_SAMPLESPERPIXEL, uint16_t(3));
        TIFFSetField(tw.get(), TIFFTAG_COMPRESSION, uint16_t(COMPRESSION_NONE));
        TIFFSetField(tw.get(), TIFFTAG_PHOTOMETRIC, uint16_t(PHOTOMETRIC_RGB));
        TIFFSetField(tw.get(), TIFFTAG_PLANARCONFIG, uint16_t(PLANARCONFIG_CONTIG));
        TIFFSetField(tw.get(), TIFFTAG_ORIENTATION, uint16_t(ORIENTATION_RIGHTTOP));
        for (int y = 0; y < srcH; ++y)
            must(TIFFWriteScanline(tw.get(), const_cast<uchar *>(base.constScanLine(y)), uint32_t(y)) > 0, "write TIFF");
        must(TIFFWriteDirectory(tw.get()) > 0, "write TIFF dir");
    }
    const QByteArray tiffBytes = take(tiffSample);

    AdbFixture phone(out + "/simulated-phone");
    auto codec = std::make_shared<LocalImageProcessor>();
    Queue q(out + "/queue", media::Tools{}, phone, codec);
    q.selectDraftDevice(phone.device);

    const auto obsWebpApprove = phone.add("S03-WebP-Approve.jpg", jpegBytes);
    const auto obsWebpSave = phone.add("S03-WebP-SaveInstead.jpg", jpegBytes);
    const auto obsJpegCtrl = phone.add("S03-JPEG-Control.jpg", jpegBytes);
    const auto obsPngCtrl = phone.add("S03-PNG-Control.png", pngBytes);
    const auto obsTiffPc = phone.add("S03-TIFF-Computer.tiff", tiffBytes);

    must(!phone.placementIssue(phone.device, obsTiffPc, ".tiff", false).isEmpty(), "TIFF stays rejected on phone");

    const image::Cancel live{false};
    const auto jpgInfo = image::inspectPhotoFile(jpgSample, live);
    const auto webpPlan = image::makePhotoPlan(image::Format::Jpeg, image::Format::WebP, false, 70,
                                               image::photoLosses(jpgInfo, image::Format::WebP), 0);
    must(webpPlan.has_value(), "freeze WebP plan");

    const auto itemsFor = [&](const FileObservation &f) {
        return toSourceItems(BrowseSelection{phone.device, {f}, MediaKind::Image, 1}, MediaKind::Image);
    };
    const auto waitJob = [&](const QString &id, State expected) {
        must(until([&] {
            if (q.busy()) return false;
            for (const auto &j : q.jobs()) if (j.id == id) return j.state == expected;
            return false;
        }, 20000), "job " + id + " did not reach expected state");
        for (const auto &j : q.jobs()) if (j.id == id) return j;
        throw std::runtime_error("job missing");
    };

    const FrozenPhotos webpApprovePlans{{obsWebpApprove.path, webpPlan->toJson()}};
    const auto rWebp1 = q.enqueueImages(itemsFor(obsWebpApprove), image::Preset::Balanced, {}, OutputMode::PhoneReplace, true, {}, &webpApprovePlans);
    const FrozenPhotos webpSavePlans{{obsWebpSave.path, webpPlan->toJson()}};
    const auto rWebp2 = q.enqueueImages(itemsFor(obsWebpSave), image::Preset::Balanced, {}, OutputMode::PhoneReplace, true, {}, &webpSavePlans);
    const auto rJpeg = q.enqueueImages(itemsFor(obsJpegCtrl), image::Preset::Compact, {}, OutputMode::PhoneReplace, true);
    const auto rPng = q.enqueueImages(itemsFor(obsPngCtrl), image::Preset::Balanced, {}, OutputMode::PhoneReplace, true);
    must(!rWebp1.focusId.isEmpty() && !rWebp2.focusId.isEmpty() && !rJpeg.focusId.isEmpty() && !rPng.focusId.isEmpty(),
         "enqueue S03 review jobs");

    must(q.startBatch(true).ok(), "start S03 review batch");
    const auto jWebp1 = waitJob(rWebp1.focusId, State::NeedsReview);
    const auto jWebp2 = waitJob(rWebp2.focusId, State::NeedsReview);
    const auto jJpeg = waitJob(rJpeg.focusId, State::NeedsReview);
    const auto jPng = waitJob(rPng.focusId, State::NeedsReview);

    must(jWebp1.canSaveInstead() && jWebp2.canSaveInstead() && jJpeg.canSaveInstead() && jPng.canSaveInstead(),
         "all 4 jobs in NeedsReview with canSaveInstead");
    must(QImageReader(assetPath(q.workspace(), jWebp1)).read().isNull(),
         "confirm QImageReader alone cannot read verified.webp without Qt plugin");

    Window win(q, nullptr, out, {}, {}, true);
    win.show();
    QTest::qWait(30);

    const auto openAndInspectViewer = [&](const QString &jobId, const QString &label) {
        win.showResult(jobId, true);
        QTest::qWait(30);
        auto *previewBtn = win.findChild<QPushButton *>("queuePreview");
        auto *approveBtn = win.findChild<QPushButton *>("queueApprove");
        auto *saveBtn = win.findChild<QPushButton *>("queueSaveInstead");
        must(previewBtn && previewBtn->isVisible() && previewBtn->isEnabled(), label + ": preview button ready");
        QTest::mouseClick(previewBtn, Qt::LeftButton);
        QImage captured;
        must(until([&] {
            auto *dlg = win.findChild<QDialog *>("queueImageReviewDialog");
            auto *canvas = dlg ? dlg->findChild<QLabel *>("queueImageReviewCanvas") : nullptr;
            if (!canvas || canvas->pixmap().isNull()) return false;
            captured = canvas->pixmap().toImage();
            dlg->close();
            return true;
        }, 10000), label + ": async viewer dialog opened");
        QTest::qWait(20);
        must(approveBtn && approveBtn->isEnabled() && saveBtn && saveBtn->isEnabled(),
             label + ": approve and saveInstead remain available");
        verifyOrient6ViewerImage(captured, srcW, srcH, label);
    };

    openAndInspectViewer(jWebp1.id, "WebP review viewer (approve)");
    openAndInspectViewer(jWebp2.id, "WebP review viewer (saveInstead)");
    openAndInspectViewer(jJpeg.id, "JPEG review viewer");
    openAndInspectViewer(jPng.id, "PNG review viewer");
    must(phone.copies == 0 && phone.moved == 0 && phone.regularReplaces == 0, "viewing outputs never writes to phone");

    must(q.approve(jWebp1.id).ok(), "approve WebP Job 1");
    const auto replacedWebp = waitJob(jWebp1.id, State::Completed);
    must(!replacedWebp.canSaveInstead() && take(phone.target(replacedWebp)).startsWith("RIFF"), "WebP Job 1 approved");

    const QString savedWebpPath = out + "/export/s03-webp-saved-instead.webp";
    must(q.saveInstead(jWebp2.id, savedWebpPath).ok(), "saveInstead WebP Job 2");
    const auto savedWebp = waitJob(jWebp2.id, State::Completed);
    must(!savedWebp.canSaveInstead() && take(savedWebpPath).startsWith("RIFF"), "WebP Job 2 saved locally");

    const auto tiffPreview = image::readPreview(tiffSample, image::Format::Tiff, {1024, 1024}, {1024, 1024}, live);
    verifyOrient6ViewerImage(tiffPreview.fit, srcW, srcH, "TIFF browse readPreview");
    const auto tiffInfo = image::inspectPhotoFile(tiffSample, live);
    const auto tiffPlan = image::makePhotoPlan(image::Format::Tiff, image::Format::Tiff, true, 0,
                                               image::photoLosses(tiffInfo, image::Format::Tiff), 0);
    must(tiffPlan.has_value(), "TIFF lossless computer plan");
    const FrozenPhotos tiffPlans{{obsTiffPc.path, tiffPlan->toJson()}};
    const auto rTiff = q.enqueueImages(itemsFor(obsTiffPc), image::Preset::Balanced, out + "/export",
                                       OutputMode::Computer, false, {}, &tiffPlans);
    must(!rTiff.focusId.isEmpty() && q.startBatch(false).ok(), "start TIFF computer job");
    const auto savedTiff = waitJob(rTiff.focusId, State::Completed);
    must(QFileInfo::exists(savedTiff.target), "TIFF computer save exists");
    verifyOrient6ViewerImage(image::readPreview(savedTiff.target, image::Format::Tiff, {1024, 1024}, {1024, 1024}, live).fit,
                             srcW, srcH, "TIFF saved readPreview");
    std::puts("s03_review_viewer: PASS");
}

void runS06AdbTransactions(const QString &out, const QString &bash) {
    must(QDir().mkpath(out + "/samples") && QDir().mkpath(out + "/db"), "create S06 isolated dirs");

    // 1. Legacy v1 uppercase .JPG/.JPEG/.PNG vs v2 lowercase extension semantics
    for (const QString &ext : {QStringLiteral(".JPG"), QStringLiteral(".JPEG"), QStringLiteral(".PNG")}) {
        const QString fmtName = ext == ".PNG" ? "PNG" : "JPEG";
        Job v1;
        v1.kind = MediaKind::Image;
        v1.source.path = "/storage/emulated/0/DCIM/S06/IMG" + ext.toUtf8();
        v1.plan = QJsonObject{{"ruleVersion", 1}, {"format", fmtName}};
        must(!extendedPhotoPlan(v1) && phoneExtension(v1) == ext, "v1 preserves uppercase " + ext);
        Job v2 = v1;
        v2.plan["ruleVersion"] = 2;
        v2.plan["output"] = fmtName;
        must(extendedPhotoPlan(v2) && phoneExtension(v2) == (ext == ".PNG" ? ".png" : ".jpg"), "v2 uses lowercase");
    }

    // 2. End-to-end legacy v1 uppercase .JPG PhoneCopy with case-insensitive collision safety
    const auto jpgFile = out + "/samples/legacy.JPG";
    QImage sampleImg(320, 240, QImage::Format_RGB32);
    quint32 s2 = 29;
    for (int y = 0; y < sampleImg.height(); ++y)
        for (int x = 0; x < sampleImg.width(); ++x) {
            s2 = 1664525U * s2 + 1013904223U;
            sampleImg.setPixel(x, y, qRgb((x * 2 + (s2 >> 26)) % 255, (y * 3 + (s2 >> 24)) % 255, ((x + y) * 2) % 255));
        }
    must(sampleImg.save(jpgFile, "JPEG", 98), "create compressible JPEG sample");
    const auto jpgBytes = take(jpgFile);

    AdbFixture phone(out + "/simulated-phone");
    auto codec = std::make_shared<LocalImageProcessor>();
    Queue q(out + "/db", media::Tools{}, phone, codec);
    q.selectDraftDevice(phone.device);
    const auto upperSrc = phone.add("LEGACY_UPPER.JPG", jpgBytes);
    const auto items = toSourceItems(BrowseSelection{phone.device, {upperSrc}, MediaKind::Image, 1}, MediaKind::Image);
    const auto enqUpper = q.enqueueImages(items, image::Preset::Compact, {}, OutputMode::PhoneCopy, false);
    must(!enqUpper.focusId.isEmpty(), enqUpper.message);
    const auto queuedUpper = q.jobs().back();
    must(!extendedPhotoPlan(queuedUpper) && phoneExtension(queuedUpper) == ".JPG" &&
         queuedUpper.phoneTarget && queuedUpper.phoneTarget->name.endsWith(".JPG"),
         "v1 enqueue preserves uppercase .JPG target name");

    // Put lowercase collision on simulated phone -> fails cleanly with writePhase==0
    const auto lowerCollision = phone.disk + "/" + queuedUpper.phoneTarget->name.toLower();
    put(lowerCollision, "lower-case-collision");
    must(q.startBatch().ok(), "start legacy uppercase .JPG into lowercase collision");
    must(until([&] { return !q.busy() && q.jobs().back().state == State::Failed; }), "collision stopped job");
    must(q.jobs().back().writePhase == 0 && take(lowerCollision) == "lower-case-collision",
         "lowercase .jpg collides case-insensitively before writePhase=1");
    QFile::remove(lowerCollision);
    must(q.retry(enqUpper.focusId).ok(), "retry after removing collision");
    must(until([&] { return !q.busy() && q.jobs().back().state == State::Completed; }), "retry completes cleanly");
    must(QFileInfo::exists(phone.target(q.jobs().back())), "uppercase .JPG published cleanly");

    // 3. Verify pure POSIX sh case-insensitive collision check (no awk, Android 8+ Toybox compatible) via MSYS bash
    QProcess ciCheck;
    ciCheck.start(bash, {"--noprofile", "--norc", "-c",
                         "export PATH=/usr/bin LC_ALL=C\n"
                         "tlow=$(printf '%s' 'photo_compressed.JPG' | tr 'A-Z' 'a-z')\n"
                         "printf 'Photo_Compressed.jpg\\nother.png\\n' | tr 'A-Z' 'a-z' | "
                         "while IFS= read -r line; do [ \"$line\" = \"$tlow\" ] && exit 46; done\n"
                         "[ $? -eq 46 ] && exit 46; exit 0"});
    must(ciCheck.waitForStarted(5000) && ciCheck.waitForFinished(5000) && ciCheck.exitCode() == 46,
         "pure POSIX sh case-insensitive collision returns 46 without awk");

    std::puts("s06_adb_transactions: PASS");
}
} // namespace

int main(int argc, char **argv) {
    if (argc >= 3 && std::strcmp(argv[2], "--s03-review-viewer") == 0) {
        wchar_t modulePath[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            const QString exeDir = QFileInfo(QString::fromWCharArray(modulePath, int(len))).absolutePath();
            qputenv("QT_PLUGIN_PATH", exeDir.toUtf8());
            QCoreApplication::setLibraryPaths({exeDir});
        }
    }
    QApplication app(argc, argv);
    const auto a = app.arguments();
    try {
        if (a.size() == 3 && a[2] == "--s03-review-viewer") {
            runS03ReviewViewer(a[1]);
            return 0;
        }
        if (a.size() == 4 && a[2] == "--s06-adb-transactions") {
            runS06AdbTransactions(a[1], a[3]);
            return 0;
        }
        if (a.size() != 4) return 2;
        run(a[1], a[2], a[3]);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
