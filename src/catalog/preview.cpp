#include "catalog/preview.h"
#include "device/protocol.h"
#include "runtime/local_path.h"
#include "ui/catalog_model.h"
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScreen>
#include <QSignalBlocker>
#include <QUuid>
#include <QWidget>
#include <cmath>
#include <limits>
#include <utility>

namespace phoneshrink {
namespace {
QJsonObject primaryVideoStream(const QJsonDocument &doc) {
    QJsonObject video;
    for (const auto &entry : doc.object().value("streams").toArray()) {
        const auto s = entry.toObject(), disp = s.value("disposition").toObject();
        if (s.value("codec_type") != "video" || disp.value("attached_pic").toInt()) continue;
        if (video.isEmpty() || disp.value("default").toInt()) video = s;
        if (disp.value("default").toInt()) break;
    }
    return video;
}
double parseRatio(const QString &text, QChar sep) {
    const auto at = text.indexOf(sep);
    if (at <= 0) return 0;
    bool a = false, b = false;
    const auto num = text.left(at).toLongLong(&a), den = text.mid(at + 1).toLongLong(&b);
    return a && b && num > 0 && den > 0 ? double(num) / double(den) : 0;
}
bool swappedByRotation(const QJsonObject &vs) {
    auto quarter = [](double d) {
        if (!std::isfinite(d)) return false;
        const double rem = std::fmod(std::abs(d), 180.0);
        return rem >= 45.0 && rem <= 135.0;
    };
    for (const auto &entry : vs.value("side_data_list").toArray()) {
        const auto o = entry.toObject();
        if (o.value("side_data_type").toString() == "Display Matrix" && o.contains("rotation")) {
            const auto v = o.value("rotation");
            if (v.isDouble()) return quarter(v.toDouble());
            bool ok = false; const auto p = v.toString().toDouble(&ok); if (ok) return quarter(p);
        }
    }
    bool ok = false; const auto p = vs.value("tags").toObject().value("rotate").toString().toDouble(&ok);
    return ok && quarter(p);
}
QSizeF displayDimensions(const QJsonObject &vs) {
    const int cw = vs.value("width").toInt(), ch = vs.value("height").toInt();
    if (cw <= 0 || ch <= 0) return {};
    const auto sarText = vs.value("sample_aspect_ratio").toString();
    double sar = parseRatio(sarText, ':');
    if (sar <= 0) sar = parseRatio(sarText, '/');
    if (sar <= 0) sar = 1.0;
    double w = sar >= 1.0 ? double(cw) * sar : double(cw), h = sar >= 1.0 ? double(ch) : double(ch) / sar;
    if (swappedByRotation(vs)) std::swap(w, h);
    return {w, h};
}
template<class T> Field<T> known(T v, QString s) { return {FieldState::Known, v, std::move(s)}; }
BrowseMedia emptyMedia(FieldState s) { return {{s, {}, {}}, {s, {}, {}}, {s, {}, {}}, {s, {}, {}}, {s, {}, {}}, {s, {}, {}}}; }
QString jsonText(const QJsonObject &o, const QString &k) { return o.value(k).toVariant().toString(); }
QString uniqueCaptureStamp(const QString &raw) {
    const auto s = raw.trimmed();
    if (s.isEmpty() || !s.contains(u';')) return s;
    const auto parts = s.split(u';'); const auto first = parts.first().trimmed();
    if (first.isEmpty()) return s;
    for (qsizetype i = 1; i < parts.size(); ++i) if (parts[i].trimmed() != first) return s;
    return first;
}
std::optional<BrowseMedia> parseMediaDoc(const QJsonDocument &doc, const QJsonObject &video, quint64 bytes) {
    if (video.isEmpty()) return std::nullopt;
    const auto format = doc.object().value("format").toObject();
    auto m = emptyMedia(FieldState::Unavailable);
    bool ok = false;
    if (const auto d = jsonText(format, "duration").toDouble(&ok); ok && std::isfinite(d) && d > 0) m.seconds = known(d, QStringLiteral("容器时长"));
    else if (const auto s = jsonText(video, "duration").toDouble(&ok); ok && std::isfinite(s) && s > 0) m.seconds = known(s, QStringLiteral("主视频流时长"));
    if (const double fps = parseRatio(jsonText(video, "avg_frame_rate"), '/'); fps > 0) m.averageFps = known(fps, "avg_frame_rate");
    if (const auto c = jsonText(video, "codec_name"); !c.isEmpty() && c != "unknown") m.codec = known(c, QStringLiteral("FFprobe"));
    if (const QSize dim(video["width"].toInt(), video["height"].toInt()); dim.width() > 0 && dim.height() > 0) m.dimensions = known(dim, QStringLiteral("编码尺寸"));
    if (const auto br = jsonText(format, "bit_rate").toLongLong(&ok); ok && br > 0) m.bitsPerSecond = known(br, QStringLiteral("FFprobe 容器总码率"));
    else if (m.seconds.state == FieldState::Known)
        if (const double est = double(bytes) * 8.0 / m.seconds.value; est > 0 && est < double(std::numeric_limits<qint64>::max()))
            m.bitsPerSecond = known(qint64(est), QStringLiteral("文件字节数 ÷ 时长估算"));
    const auto tags = format["tags"].toObject();
    for (const auto &k : {"com.apple.quicktime.creationdate", "creation_time"})
        if (auto stamp = uniqueCaptureStamp(jsonText(tags, k)); !stamp.isEmpty()) { m.captured = known(stamp, QStringLiteral("容器标签 %1").arg(k)); break; }
    return m;
}
QStringList forbidReferences() {
    return {"-protocol_whitelist", "file", "-format_whitelist", "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,avi,mpeg,mpegts,flv,asf,ogg,rm"};
}
}
BrowseMedia failedMedia() { return emptyMedia(FieldState::Failed); }
QSize previewPlayWindowSize(const QSizeF &disp, const QSize &scr) {
    const int maxW = scr.width() > 0 ? qMin(960, qMax(1, int(std::floor(scr.width() * 0.85)))) : 960;
    const int maxH = scr.height() > 0 ? qMin(640, qMax(1, int(std::floor(scr.height() * 0.85)))) : 640;
    if (disp.width() <= 0 || disp.height() <= 0) return {maxW, qMin(maxH, qMax(1, maxW * 9 / 16))};
    const double scale = qMin(double(maxW) / disp.width(), double(maxH) / disp.height());
    return {qBound(1, int(std::lround(disp.width() * scale)), maxW), qBound(1, int(std::lround(disp.height() * scale)), maxH)};
}
QSize previewPlayWindowSize(const QByteArray &json, const QSize &scr) { return previewPlayWindowSize(displayDimensions(primaryVideoStream(QJsonDocument::fromJson(json))), scr); }
std::optional<BrowseMedia> parseMedia(const QByteArray &json, quint64 bytes) { const auto doc = QJsonDocument::fromJson(json); return parseMediaDoc(doc, primaryVideoStream(doc), bytes); }
Preview::Preview(RunPaths p, AdbService *a, QObject *parent) : QObject(parent), paths(std::move(p)), adb(a) {}
Preview::~Preview() { const QSignalBlocker block(this); close(); }
bool Preview::live(const Item &item) const { return selected && item->id == sequence; }
bool Preview::cached(const DeviceRef &d, const FileObservation &s) const {
    return selected && selected->source == s && selected->device.sessionId == d.sessionId && selected->device.transportId == d.transportId && (reading || selected->media);
}
std::optional<PreviewCopy> Preview::completedCopy(const DeviceRef &d, const FileObservation &f) const {
    if (!selected || reading || selected->device != d || selected->source != f || !selected->cache ||
        QFileInfo(runtime::fileApiPath(selected->local)).size() != qint64(f.bytes)) return {};
    return PreviewCopy{selected->local, selected->cache};
}
void Preview::readState(bool v) { reading = v; emit stateChanged(); }
QString Preview::resolvedScratchDirectory() const {
    return runtime::resolveWritableScratchDir(scratchDir, paths.work + QStringLiteral("/runtime"));
}
void Preview::openLocal(const QString &local, quint64 bytes, std::shared_ptr<QTemporaryDir> owned, bool shouldPlay) {
    if (selected && selected->local == local) { if (reading) wantsPlay |= shouldPlay; else if (shouldPlay) play(selected); return; }
    close();
    selected = std::make_shared<Input>(Input{sequence, {}, {}, local, std::move(owned), {}, bytes});
    wantsPlay = shouldPlay; readState(true); probe(selected);
}
void Preview::close() {
    ++sequence;
    auto dying = std::exchange(selected, {});
    wantsPlay = false;
    if (auto p = work) { work = nullptr; p->cancelAndWait(2000); }
    if (auto p = player) { player = nullptr; p->cancelAndWait(2000); }
    dying.reset();
    readState(false);
}
void Preview::open(const DeviceRef &device, const FileObservation &source, const QString &fixtureFile, bool shouldPlay, bool explicitRead) {
    if (cached(device, source)) { if (reading) { wantsPlay |= shouldPlay; return; } if (selected->media) { if (shouldPlay && !player) play(selected); return; } }
    close();
    if (fixtureFile.isEmpty() && !explicitRead && !shouldPlay && source.bytes > AutoBytes) { emit message(QStringLiteral("此视频较大。点「读取信息」或「播放」后再复制到电脑。")); return; }
    selected = std::make_shared<Input>(Input{sequence, source, device, fixtureFile, {}, {}});
    auto item = selected; wantsPlay = shouldPlay;
    if (!paths.ready()) return fail(item, QStringLiteral("项目工作目录不可用。"));
    readState(true);
    if (!fixtureFile.isEmpty()) return probe(item);
    if (!inRoot(source.path, source.root) || source.directory) return fail(item, QStringLiteral("文件不在当前共享存储范围内。"));
    const QString fallback = runtime::canonicalLocalPath(paths.work + QStringLiteral("/runtime"));
    QString targetDir = resolvedScratchDirectory();
    auto avail = runtime::availableDiskBytes(targetDir);
    if (avail < 64LL * 1024 * 1024 || source.bytes > quint64(avail) - 64ULL * 1024 * 1024) return fail(item, QStringLiteral("电脑剩余空间不足，无法准备预览副本。"));
    auto cache = std::make_shared<QTemporaryDir>(targetDir + QStringLiteral("/view-XXXXXX"));
    if (!cache->isValid() && targetDir != fallback) {
        avail = runtime::availableDiskBytes(fallback);
        if (avail < 64LL * 1024 * 1024 || source.bytes > quint64(avail) - 64ULL * 1024 * 1024) return fail(item, QStringLiteral("电脑剩余空间不足，无法准备预览副本。"));
        cache = std::make_shared<QTemporaryDir>(fallback + QStringLiteral("/view-XXXXXX"));
    }
    if (!cache->isValid()) return fail(item, QStringLiteral("无法创建电脑预览临时目录。"));
    const auto dot = source.path.lastIndexOf('.'), slash = source.path.lastIndexOf('/');
    const auto suffix = dot > slash + 1 ? source.path.mid(dot).toLower() : QByteArray{};
    item->local = cache->filePath(QUuid::createUuid().toString(QUuid::WithoutBraces) + QString::fromLatin1(suffix));
    item->cache = std::move(cache);
    if (!adb) return fail(item, QStringLiteral("内置 ADB 服务不可用。"));
    emit message(QStringLiteral("正在将此视频复制到电脑供预览…"));
    const QPointer<Preview> self(this);
    work = adb->pull(item->device, QString::fromUtf8(item->source.path), item->local, false, [self, item](ToolResult t) {
        if (!self || !self->live(item)) return;
        self->work = nullptr;
        const auto actual = QFileInfo(runtime::fileApiPath(item->local)).size();
        if (!t.ok() || actual < 0 || quint64(actual) != item->source.bytes) return self->fail(item, QStringLiteral("未能完整读取此视频。请检查 USB 连接后重试。"));
        self->probe(item);
    }, 300000, [self, item](quint64 doneBytes) {
        if (!self || !self->live(item)) return;
        const quint64 total = item->source.bytes;
        const quint64 shown = total ? qMin(doneBytes, total) : doneBytes;
        const int pct = total ? qBound(0, int((shown * 100ULL) / total), 100) : 0;
        emit self->message(QStringLiteral("复制到电脑 · %1 / %2 · %3%").arg(sizeLabel(shown), sizeLabel(total)).arg(pct));
    });
}
void Preview::fail(Item item, const QString &reason) {
    if (!live(item)) return;
    selected.reset(); wantsPlay = false; emit metadata(failedMedia()); emit message(reason); readState(false);
}
void Preview::probe(Item item) {
    emit message(QStringLiteral("正在读取视频信息…"));
    auto args = QStringList{"-v", "error"} + forbidReferences() + QStringList{"-show_format", "-show_streams", "-of", "json", "-i", item->local};
    const QPointer<Preview> self(this);
    work = new Command(this, paths, paths.environment(), paths.ffprobe, args, 20000, [self, item](ToolResult r) {
        if (!self || !self->live(item)) return;
        self->work = nullptr;
        const auto doc = r.ok() ? QJsonDocument::fromJson(r.out) : QJsonDocument{};
        const auto video = primaryVideoStream(doc);
        const auto media = r.ok() ? parseMediaDoc(doc, video, item->localBytes ? item->localBytes : item->source.bytes) : std::nullopt;
        if (!media) return self->fail(item, QStringLiteral("无法读取视频信息：文件无有效视频流，或格式、工具不可用。"));
        item->media = media; item->displaySize = displayDimensions(video);
        item->videoStreamIndex = video.contains("index") ? video.value("index").toInt(-1) : -1;
        emit self->metadata(*media);
        const auto time = media->seconds.state == FieldState::Known ? qMin(0.8, media->seconds.value / 5.0) : 0.;
        self->grabFrame(item, time, time > 0.0);
    });
}
void Preview::grabFrame(Item item, double seekSeconds, bool allowFallback) {
    auto targs = QStringList{"-v", "error", "-nostdin"} + forbidReferences();
    if (seekSeconds > 0.0) targs << "-ss" << QString::number(seekSeconds);
    targs << "-i" << item->local << "-map"
          << (item->videoStreamIndex >= 0 ? QStringLiteral("0:%1").arg(item->videoStreamIndex) : QStringLiteral("0:V:0"))
          << "-frames:v" << "1"
          << "-vf" << "scale='max(2,trunc(iw*sar/2)*2):ih',scale=640:360:force_original_aspect_ratio=decrease:reset_sar=1"
          << "-an" << "-f" << "image2pipe" << "-c:v" << "bmp" << "pipe:1";
    const QPointer<Preview> self(this);
    work = new Command(this, paths, paths.environment(), paths.ffmpeg, targs, 20000, [self, item, allowFallback, seekSeconds](ToolResult thumb) {
        if (!self || !self->live(item)) return;
        self->work = nullptr;
        auto image = thumb.ok() ? QImage::fromData(thumb.out, "BMP") : QImage{};
        if (image.isNull() && allowFallback && seekSeconds > 0.0) {
            self->grabFrame(item, 0.0, false);
            return;
        }
        if (!image.isNull()) { emit self->frame(image); emit self->message(QStringLiteral("信息已读取 · 可播放检查画面与声音")); }
        else emit self->message(QStringLiteral("信息已读取，但未能生成缩略图；可尝试播放。"));
        self->readState(false);
        if (self->wantsPlay) self->play(item);
    });
}
void Preview::play(Item item) {
    if (!live(item) || player || !item->media) return;
    const auto *w = qobject_cast<QWidget *>(parent());
    const auto *scr = w && w->screen() ? w->screen() : QGuiApplication::primaryScreen();
    const auto disp = item->displaySize.width() > 0 && item->displaySize.height() > 0 ? item->displaySize
        : (item->media->dimensions.state == FieldState::Known ? QSizeF(item->media->dimensions.value) : QSizeF{});
    const auto win = previewPlayWindowSize(disp, scr ? scr->availableGeometry().size() : QSize{});
    auto args = QStringList{"-loglevel", "error", "-autoexit", "-x", QString::number(win.width()), "-y", QString::number(win.height()),
                            "-window_title", QStringLiteral("视频预览 · 空格暂停 / 方向键跳转 / Esc 关闭")} + forbidReferences();
    if (item->videoStreamIndex >= 0) args << "-vst" << QString::number(item->videoStreamIndex);
    args << "-i" << item->local;
    const QPointer<Preview> self(this);
    player = new Command(this, paths, paths.environment(), paths.ffplay, args, 0, [self, item](ToolResult r) {
        if (!self || !self->live(item)) return;
        self->player = nullptr; self->wantsPlay = false;
        emit self->message(r.ok() ? QStringLiteral("播放窗口已关闭") : QStringLiteral("播放器未能正常结束。请检查预览工具和视频格式。"));
        emit self->stateChanged();
    });
    emit message(QStringLiteral("正在打开播放器 · 空格暂停，方向键跳转，Esc 关闭")); emit stateChanged();
}
}
