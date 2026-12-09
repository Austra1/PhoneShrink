#include "catalog/thumbnail.h"
#include "device/protocol.h"
#include "image/photo.h"
#include <QBuffer>
#include <QCoreApplication>
#include <QDateTime>
#include <QFutureWatcher>
#include <QImageReader>
#include <QtConcurrentRun>
#include <QtEndian>
#include <cstring>
#include <limits>
#include <utility>
#include <windows.h>

namespace phoneshrink {
namespace {
constexpr quint64 blockSize = ThumbBudget::MiB;
constexpr qsizetype maxFrame = 320 * 180 * 3;
constexpr quint64 gifCheckpoints[] = {128 * 1024, 512 * 1024, 2 * ThumbBudget::MiB, 8 * ThumbBudget::MiB, GifPreviewBytes};
ImagePreview blankImagePreview() {
    ImagePreview r;
    auto &m = r.media;
    m.seconds.state = m.averageFps.state = m.bitsPerSecond.state = m.codec.state = m.dimensions.state = m.captured.state = FieldState::Unavailable;
    return r;
}
QByteArrayView exifBlock(QByteArrayView bytes, bool jpeg) {
    if (jpeg) {
        for (qsizetype pos = 2; pos + 4 <= bytes.size();) {
            if (quint8(bytes[pos++]) != 0xff) break;
            while (pos < bytes.size() && quint8(bytes[pos]) == 0xff) ++pos;
            if (pos + 3 > bytes.size()) break;
            const auto marker = quint8(bytes[pos++]);
            if (marker == 0xda || marker == 0xd9) break;
            const auto size = qFromBigEndian<quint16>(bytes.data() + pos);
            if (size < 2 || size > bytes.size() - pos) break;
            if (marker == 0xe1 && bytes.sliced(pos + 2, size - 2).startsWith(QByteArrayView("Exif\0\0", 6))) return bytes.sliced(pos + 8, size - 8);
            pos += size;
        }
    } else {
        for (qsizetype pos = 8; pos + 12 <= bytes.size();) {
            const auto size = qFromBigEndian<quint32>(bytes.data() + pos);
            if (size > bytes.size() - pos - 12) break;
            if (bytes.sliced(pos + 4, 4) == "eXIf") return bytes.sliced(pos + 8, size);
            pos += 12 + size;
        }
    }
    return {};
}
QString dateTimeOriginal(QByteArrayView tiff) {
    if (tiff.size() < 8 || (!tiff.startsWith("II") && !tiff.startsWith("MM"))) return {};
    const bool le = tiff.startsWith("II");
    const auto nBytes = quint64(tiff.size());
    const auto u16 = [&](quint64 at) { return le ? qFromLittleEndian<quint16>(tiff.data() + at) : qFromBigEndian<quint16>(tiff.data() + at); };
    const auto u32 = [&](quint64 at) { return le ? qFromLittleEndian<quint32>(tiff.data() + at) : qFromBigEndian<quint32>(tiff.data() + at); };
    const auto find = [&](quint64 ifd, quint16 tag, quint16 type, quint32 cnt) -> quint64 {
        if (ifd < 8 || ifd > nBytes - 2) return 0;
        const auto n = u16(ifd);
        if (quint64(n) * 12 > nBytes - ifd - 2) return 0;
        for (quint64 pos = ifd + 2, end = pos + 12 * n; pos < end; pos += 12)
            if (u16(pos) == tag && u16(pos + 2) == type && u32(pos + 4) == cnt) return pos + 8;
        return 0;
    };
    if (u16(2) != 42) return {};
    quint64 exif = find(u32(4), 0x8769, 4, 1);
    if (!exif) exif = find(u32(4), 0x8769, 13, 1);
    const auto field = exif ? find(u32(exif), 0x9003, 2, 20) : 0, at = field ? quint64(u32(field)) : 0;
    if (at < 8 || nBytes - qMin(nBytes, at) < 20 || tiff[at + 19] != '\0') return {};
    const auto stamp = QString::fromLatin1(tiff.sliced(at, 19));
    const auto d = QDate::fromString(stamp.first(10), QStringLiteral("yyyy:MM:dd")); const auto t = QTime::fromString(stamp.last(8), QStringLiteral("HH:mm:ss"));
    return d.isValid() && t.isValid() && stamp[10] == ' ' ? d.toString(Qt::ISODate) + ' ' + t.toString(Qt::ISODate) : QString{};
}
QImage fitted(QImage f, QSize box) {
    if (f.width() <= box.width() && f.height() <= box.height()) return f;
    return f.scaled(f.size().scaled(box, Qt::KeepAspectRatio).expandedTo({1, 1}), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
}
bool movFamilyName(QByteArrayView path) {
    const auto ext = pathExtension(path);
    for (const auto item : {"mp4", "mov", "m4v", "3gp", "3g2"}) if (asciiEqualsIgnoreCase(ext, item)) return true;
    return false;
}
bool autoRangeVideoName(QByteArrayView path) {
    const auto ext = pathExtension(path);
    for (const auto item : {"mkv", "webm", "avi", "flv", "ts", "mts", "m2ts"}) if (asciiEqualsIgnoreCase(ext, item)) return true;
    return false;
}
}
bool imageHasVisiblePixels(const QImage &img) {
    if (img.isNull()) return false;
    if (!img.hasAlphaChannel()) return true;
    const auto px = img.convertToFormat(QImage::Format_ARGB32);
    for (int y = 0; y < px.height(); ++y) {
        const auto *row = reinterpret_cast<const QRgb *>(px.constScanLine(y));
        for (int x = 0; x < px.width(); ++x) if (qAlpha(row[x])) return true;
    }
    return false;
}
bool gifName(QByteArrayView path) { return path.size() >= 4 && path.last(4).compare(".gif", Qt::CaseInsensitive) == 0; }
quint64 gifPreviewNext(quint64 have, quint64 fileBytes) {
    for (const auto cp : gifCheckpoints) if (have < cp) return qMin(cp, fileBytes);
    return have;
}
QImage imageCard(const QImage &frame) { return fitted(frame, {320, 180}); }

std::optional<ImagePreview> decodeGifPrefix(QByteArrayView bytes, bool explicitPreview, bool lastRead) {
    auto r = blankImagePreview();
    const auto bad = [&]() -> std::optional<ImagePreview> { r.message = QStringLiteral("无法预览：GIF 损坏或数据不完整。"); return r; };
    if (bytes.size() < 13 || (!bytes.startsWith("GIF89a") && !bytes.startsWith("GIF87a"))) return bad();
    r.media.codec = {FieldState::Known, QStringLiteral("GIF"), QStringLiteral("文件内容")};
    const auto u16 = [&](qsizetype i) { return qFromLittleEndian<quint16>(bytes.data() + i); };
    const QSize native(u16(6), u16(8));
    if (native.isEmpty()) return bad();
    r.media.dimensions = {FieldState::Known, native, QStringLiteral("原始像素")};
    if (native.width() > 32768 || native.height() > 32768 || quint64(native.width()) * native.height() > 16000000) {
        r.message = QStringLiteral("GIF 画布尺寸超出预览上限。"); return r;
    }
    const auto byte = [&](qsizetype i) { return quint8(bytes[i]); };
    const auto pal = [](quint8 f) { return (f & 0x80) ? (3 << ((f & 7) + 1)) : 0; };
    qsizetype pos = 13 + pal(byte(10)), complete = 0;
    const int maxFrames = qMin(32, 64000000 / (native.width() * native.height()));
    int frames = 0; bool ended = false, malformed = false;
    const auto subBlocks = [&] { while (pos < bytes.size()) { const auto sz = byte(pos++); if (!sz) return true; pos += sz; } return false; };
    while (pos < bytes.size() && frames < maxFrames) {
        const auto tag = byte(pos++);
        if (tag == 0x3b) { ended = true; break; }
        if (tag == 0x21) { if (pos >= bytes.size()) break; ++pos; if (!subBlocks()) break; }
        else if (tag == 0x2c) {
            if (bytes.size() - pos < 9) break;
            const int w = u16(pos + 4), h = u16(pos + 6);
            if (!w || !h || u16(pos) + w > native.width() || u16(pos + 2) + h > native.height()) { malformed = true; break; }
            pos += 9 + pal(byte(pos + 8));
            if (pos >= bytes.size() || (++pos, !subBlocks())) break;
            complete = pos; ++frames;
        } else { malformed = true; break; }
    }
    if (complete) {
        auto gif = bytes.first(complete).toByteArray(); gif += '\x3b';
        QBuffer input(&gif); input.open(QIODevice::ReadOnly);
        QImageReader reader(&input, "gif");
        for (int i = 0; i < frames; ++i) {
            auto frame = reader.read();
            if (frame.isNull() || frame.size() != native) return bad();
            if (!imageHasVisiblePixels(frame)) continue;
            r.image = fitted(std::move(frame), explicitPreview ? QSize(960, 960) : QSize(320, 180));
            if (explicitPreview) r.message = i == 0 ? QStringLiteral("仅显示第一帧静态预览；GIF 只可浏览。")
                : QStringLiteral("已跳过全透明画面，显示第 %1 帧静态预览；GIF 只可浏览。").arg(i + 1);
            return r;
        }
    }
    if (malformed || (ended && !frames)) return bad();
    if (!ended && frames < maxFrames && !lastRead) return std::nullopt;
    r.message = ended ? QStringLiteral("GIF 没有可显示的非透明画面。") : QStringLiteral("在 GIF 预览读取范围内没有找到可显示的完整画面。");
    return r;
}

ImagePreview decodeStillPreview(QByteArray bytes, bool explicitPreview, const std::atomic_bool *cancel) {
    auto r = blankImagePreview();
    if (cancel && cancel->load()) return r;
    const auto actual = image::sniffFormat(bytes);
    if (actual == image::Format::Gif) if (auto gif = decodeGifPrefix(bytes, explicitPreview, true)) return *gif;
    const image::Cancel fallback{false};
    const auto &active = cancel ? *cancel : fallback;
    auto inspected = image::photoPreview(bytes, explicitPreview ? QSize(960, 960) : QSize(320, 180), active);
    if (active.load()) return {};
    const auto &photo = inspected.info;
    if (photo.format != image::Format::Unknown) r.media.codec = {FieldState::Known, image::formatName(photo.format), QStringLiteral("文件内容")};
    if (photo.size.isValid()) r.media.dimensions = {FieldState::Known, photo.size, QStringLiteral("原始像素")};
    r.image = std::move(inspected.frame); r.message = photo.reason;
    if (photo.kind == image::PhotoKind::Collection && r.message.isEmpty()) r.message = QStringLiteral("预览第 1 页 · 共 %1 页").arg(photo.pages);
    if (explicitPreview && !r.image.isNull() && (actual == image::Format::Jpeg || actual == image::Format::Png))
        if (const auto cap = dateTimeOriginal(exifBlock(bytes, actual == image::Format::Jpeg)); !cap.isEmpty())
            r.media.captured = {FieldState::Known, cap, QStringLiteral("EXIF DateTimeOriginal")};
    return r;
}

bool ThumbTask::supports(const FileObservation &f, MediaKind kind, bool) {
    if (!f.bytes || f.bytes > quint64(std::numeric_limits<qint64>::max()) || f.directory ||
        f.path == f.root || !inRoot(f.path, f.root) || !mediaName(f.path, kind)) return false;
    return kind == MediaKind::Image ? (gifName(f.path) || f.bytes <= ImagePreviewBytes)
                                    : (f.bytes <= ThumbBudget::Small || movFamilyName(f.path) || autoRangeVideoName(f.path));
}
ThumbTask::ThumbTask(QObject *o, const RunPaths &p, const VideoLibrary::Read &r, DeviceRef d, FileObservation f, std::shared_ptr<ThumbBudget> b, Done done)
    : ThumbTask(o, p, r, std::move(d), std::move(f), std::move(b), MediaKind::Video, std::move(done), {}) {}
ThumbTask::ThumbTask(QObject *o, const RunPaths &p, const VideoLibrary::Read &r, DeviceRef d, FileObservation f, std::shared_ptr<ThumbBudget> b, MediaKind k, Done done)
    : ThumbTask(o, p, r, std::move(d), std::move(f), std::move(b), k, std::move(done), {}) {}
ThumbTask::ThumbTask(QObject *o, const RunPaths &p, const VideoLibrary::Read &r, DeviceRef d, FileObservation f, ImageDone done)
    : ThumbTask(o, p, r, std::move(d), std::move(f), std::make_shared<ThumbBudget>(), MediaKind::Image, {}, std::move(done)) {}
ThumbTask::ThumbTask(QObject *owner, const RunPaths &p, const VideoLibrary::Read &r, DeviceRef d, FileObservation f,
                     std::shared_ptr<ThumbBudget> b, MediaKind k, Done done, ImageDone details)
    : QObject(owner), paths(p), read(r), device(std::move(d)), source(std::move(f)),
      budget(std::move(b)), deliver(std::move(done)), deliverImage(std::move(details)), kind(k) {
    helper.setProcessEnvironment(paths.environment());
    helper.setWorkingDirectory(paths.work + "/runtime");
    helper.setCreateProcessArgumentsModifier([](auto *a) { a->flags |= CREATE_NO_WINDOW; });
    connect(&helper, &QProcess::readyReadStandardOutput, this, &ThumbTask::output);
    connect(&helper, &QProcess::readyReadStandardError, this, [this] { helper.readAllStandardError(); });
    connect(&helper, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) { decoding = false; stop(ThumbResult::Unavailable); }
    });
    connect(&helper, &QProcess::finished, this, [this](int code, QProcess::ExitStatus s) {
        decoding = false; output();
        if (stopping) return complete();
        stop(!code && s == QProcess::NormalExit && !image.isNull() && pipe.isEmpty() && !waiting ? ThumbResult::Ready : ThumbResult::Unavailable);
    });
    deadline.setSingleShot(true); deadline.setTimerType(Qt::PreciseTimer);
    connect(&deadline, &QTimer::timeout, this, [this] { stop(ThumbResult::Unavailable); });
    QTimer::singleShot(0, this, [this] {
        if (stopping) return;
        if (!supports(source, kind, bool(deliverImage))) return stop(ThumbResult::Unavailable);
        ++budget->attempts;
        countedAttempt = true;
        if (kind == MediaKind::Image && gifName(source.path)) budget->used = 0;
        const bool largeStill = kind == MediaKind::Image && !gifName(source.path) && source.bytes > ThumbBudget::Small;
        const bool slowCard = (kind == MediaKind::Video && source.bytes > ThumbBudget::Small) ||
                              (kind == MediaKind::Image && (gifName(source.path) || isRawExtension(pathExtension(source.path))));
        deadline.start(largeStill ? 90000 : (deliverImage || slowCard) ? 30000 : 12000);
        startTask();
    });
}
ThumbTask::~ThumbTask() {
    if (!stopping && budget) {
        if (reservedBytes) {
            budget->used = budget->used > reservedBytes ? budget->used - reservedBytes : 0;
            reservedBytes = 0;
        }
        if (countedAttempt) {
            if (budget->attempts > 0) --budget->attempts;
            countedAttempt = false;
        }
    }
    stopping = scheduled = true; decodeCancel->store(true);
    if (auto s = std::exchange(cancelShell, {})) s();
    disconnect(&helper, nullptr, this, nullptr);
    if (helper.state() != QProcess::NotRunning) { helper.kill(); helper.waitForFinished(1000); }
}
void ThumbTask::startTask() {
    if (kind == MediaKind::Video && source.bytes > ThumbBudget::Small) return decode();
    if (kind == MediaKind::Image && gifName(source.path)) return readGif();
    if (kind == MediaKind::Image && source.bytes > ThumbBudget::Small) return readStill();
    fetch(0, source.bytes, [this](QByteArray data) { smallFile = std::move(data); decode(); });
}
void ThumbTask::readStill() {
    const auto have = quint64(smallFile.size());
    if (have == source.bytes) return decode();
    fetch(have, qMin(source.bytes - have, 8 * ThumbBudget::MiB), [this](QByteArray part) { smallFile += part; readStill(); });
}
void ThumbTask::readGif() {
    const auto have = quint64(smallFile.size()), target = gifPreviewNext(have, source.bytes);
    fetch(have, target - have, [this, target](QByteArray data) {
        smallFile += data; decoding = true;
        auto *w = new QFutureWatcher<std::optional<ImagePreview>>(this);
        connect(w, &QFutureWatcher<std::optional<ImagePreview>>::finished, this, [this, w] {
            decoding = false; auto pv = w->result(); w->deleteLater();
            if (stopping) return complete();
            if (!pv) return readGif();
            still = std::move(*pv); smallFile.clear();
            stop(still.image.isNull() ? ThumbResult::Unavailable : ThumbResult::Ready);
        });
        const auto last = target == source.bytes || gifPreviewNext(target, source.bytes) == target;
        w->setFuture(QtConcurrent::run([b = smallFile, d = bool(deliverImage), last] { return decodeGifPrefix(b, d, last); }));
    });
}
void ThumbTask::decode() {
    decoding = true;
    if (kind == MediaKind::Image) {
        auto *w = new QFutureWatcher<ImagePreview>(this);
        connect(w, &QFutureWatcher<ImagePreview>::finished, this, [this, w] {
            decoding = false; w->deleteLater();
            if (stopping) return complete();
            still = w->result();
            stop(still.image.isNull() ? ThumbResult::Unavailable : ThumbResult::Ready);
        });
        w->setFuture(QtConcurrent::run([d = std::move(smallFile), det = bool(deliverImage), c = decodeCancel]() mutable {
            return decodeStillPreview(std::move(d), det, c.get());
        }));
        return;
    }
    const QString mode = !smallFile.isEmpty() ? QStringLiteral("small")
                                              : (movFamilyName(source.path) ? QStringLiteral("mp4") : QStringLiteral("auto"));
    helper.start(QCoreApplication::applicationDirPath() + "/phoneshrink-thumb.exe", {QString::number(source.bytes), mode});
}
void ThumbTask::output() {
    auto rec = helper.readAllStandardOutput();
    if (stopping || rec.isEmpty()) return;
    pipe += rec;
    if (frameSize.isValid()) return receiveFrame();
    const auto eol = pipe.indexOf('\n');
    if (eol < 0 && pipe.size() <= 64) return;
    if (eol < 0 || eol > 64) return stop(ThumbResult::Unavailable);
    const auto args = pipe.first(eol).split(' ');
    pipe.remove(0, eol + 1);
    bool a = false, b = false;
    if (args.size() == 3 && args[0] == "R" && pipe.isEmpty() && decoding && !waiting) {
        const auto off = args[1].toULongLong(&a); const auto cnt = args[2].toInt(&b);
        if (a && b && off < source.bytes && cnt > 0 && cnt <= 65536 && quint64(cnt) <= source.bytes - off) return supply(off, cnt);
    } else if (args.size() == 4 && args[0] == "F" && !waiting) {
        const auto w = args[1].toInt(&a), h = args[2].toInt(&b);
        if (a && b && w > 0 && w <= 320 && h > 0 && h <= 180 && args[3] == QByteArray::number(w * h * 3) && pipe.size() <= maxFrame) {
            frameSize = {w, h}; return receiveFrame();
        }
    }
    stop(ThumbResult::Unavailable);
}
void ThumbTask::receiveFrame() {
    const int line = frameSize.width() * 3, size = line * frameSize.height();
    if (!image.isNull() || pipe.size() > size - frameBytes.size()) return stop(ThumbResult::Unavailable);
    frameBytes += std::exchange(pipe, {});
    if (frameBytes.size() != size) return;
    image = QImage(frameSize, QImage::Format_RGB888);
    if (image.isNull()) return stop(ThumbResult::Unavailable);
    for (int y = 0; y < frameSize.height(); ++y) std::memcpy(image.scanLine(y), frameBytes.constData() + y * line, line);
}
void ThumbTask::supply(quint64 offset, int size) {
    if (!smallFile.isEmpty()) { if (helper.write(smallFile.constData() + offset, size) != size) stop(ThumbResult::Unavailable); return; }
    const auto block = offset / blockSize * blockSize, bytes = qMin(source.bytes - block, blockSize), at = offset - block;
    const auto send = [this, at, size, block, bytes](const QByteArray &data) {
        auto resp = data.mid(at, size);
        if (resp.size() == size) { if (helper.write(resp) != size) stop(ThumbResult::Unavailable); return; }
        const auto next = block + bytes;
        auto append = [this, resp = std::move(resp), size](const QByteArray &tail) mutable {
            resp += tail.first(size - resp.size());
            if (helper.write(resp) != size) stop(ThumbResult::Unavailable);
        };
        if (auto it = blocks.constFind(next); it != blocks.cend()) append(*it);
        else fetch(next, qMin(source.bytes - next, blockSize), [this, next, append = std::move(append)](QByteArray part) mutable {
            blocks.insert(next, part); append(part);
        });
    };
    if (auto it = blocks.constFind(block); it != blocks.cend()) send(*it);
    else fetch(block, bytes, [this, block, send](QByteArray part) { blocks.insert(block, part); send(part); });
}
void ThumbTask::fetch(quint64 offset, quint64 size, std::function<void(QByteArray)> next) {
    const auto cap = kind == MediaKind::Image ? (gifName(source.path) ? GifPreviewBytes : ImagePreviewBytes) : budget->maxBytes;
    if (size > cap || budget->used > cap - size) return stop(ThumbResult::Unavailable);
    budget->used += size; reservedBytes += size; waiting = true;
    const quint64 expected = size + quint64(kThumbnailReadTrailer.size());
    const auto data = std::make_shared<QByteArray>(); data->reserve(qsizetype(expected));
    const QPointer<ThumbTask> self(this);
    cancelShell = read(device, thumbnailReadCommand(source, offset, size), 4000, [self, data, expected, next = std::move(next)](ToolResult r) {
        if (!self) return;
        self->waiting = false; self->cancelShell = {};
        if (self->stopping) return self->complete();
        if (!r.ok() || quint64(data->size()) != expected ||
            QByteArrayView(*data).last(kThumbnailReadTrailer.size()) != kThumbnailReadTrailer)
            return self->stop(ThumbResult::Unavailable);
        data->chop(kThumbnailReadTrailer.size());
        next(std::move(*data));
    }, [self, data, expected](QByteArray chunk) {
        if (!self || self->stopping) return;
        if (quint64(chunk.size()) > expected - quint64(data->size())) return self->stop(ThumbResult::Unavailable);
        *data += chunk;
    });
}
void ThumbTask::cancel() { stop(ThumbResult::Cancelled); }
void ThumbTask::stop(ThumbResult why) {
    if (!stopping) {
        stopping = true; result = why; decodeCancel->store(true); deadline.stop();
        if (why == ThumbResult::Cancelled && budget) {
            if (reservedBytes) {
                budget->used = budget->used > reservedBytes ? budget->used - reservedBytes : 0;
                reservedBytes = 0;
            }
            if (countedAttempt) {
                if (budget->attempts > 0) --budget->attempts;
                countedAttempt = false;
            }
        }
        if (auto s = std::exchange(cancelShell, {})) s();
        if (decoding && kind == MediaKind::Video) helper.kill();
    }
    complete();
}
void ThumbTask::complete() {
    if (!stopping || waiting || decoding || scheduled) return;
    scheduled = true;
    QTimer::singleShot(0, this, [this] {
        deleteLater();
        if (deliverImage) deliverImage(result, std::move(still));
        else deliver(result, kind == MediaKind::Image ? std::move(still.image) : std::move(image));
    });
}
}
