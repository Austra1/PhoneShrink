#include "media.h"
#include "adapters.h"
#include "process_run.h"
#include "runtime/layout.h"
#include "runtime/local_path.h"
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace phoneshrink::media {
namespace {
constexpr qint64 FreeReserve = 256 * 1024 * 1024;
const QStringList choices{"hevc_nvenc","h264_nvenc","av1_nvenc","hevc_qsv","h264_qsv","hevc_amf","h264_amf","libx264","libx265"};
const QStringList dispositionKeys{"default","forced","original","comment","dub","hearing_impaired","visual_impaired","descriptions","captions"};

QString str(const QJsonObject &o, const QString &k) { return o.value(k).toString(); }
int trackIndex(const QJsonObject &o) { return o.value("index").toInt(-1); }
QString winPath(const QString &s) { return QDir::toNativeSeparators(s); }
double fraction(QString s) {
    const auto p = s.replace(':', '/').split('/');
    bool ok = false; const double v = p.value(0).toDouble(&ok);
    if (!ok) return 0;
    const double d = p.size() == 1 ? 1.0 : p.value(1).toDouble();
    return d > 0 ? v / d : 0;
}
std::pair<int, int> sampleAspect(const QString &v) {
    static const QRegularExpression re(R"(\A[0-9]+:[0-9]+\z)");
    if (re.match(v).hasMatch()) {
        bool a = false, b = false;
        const int n = v.section(':', 0, 0).toInt(&a), d = v.section(':', 1, 1).toInt(&b);
        if (a && b && n > 0 && d > 0) return {n, d};
    }
    return {1, 1};
}
QString codecOfEncoder(const QString &s) { return (s == "libx264" || s.startsWith("h264_")) ? "h264" : (s == "libx265" || s.startsWith("hevc_")) ? "hevc" : s.section('_', 0, 0); }
bool isCpu(const QString &s) { return s == "libx264" || s == "libx265"; }
bool isNvenc(const QString &s) { return s.endsWith("_nvenc"); }
bool isQsv(const QString &s) { return s.endsWith("_qsv"); }
bool isAmf(const QString &s) { return s.endsWith("_amf"); }
bool hdrTransfer(const QString &s) { return s == "smpte2084" || s == "arib-std-b67"; }
bool dynamicFlag(QString s) { s = s.toLower(); return s.contains("dovi") || s.contains("dolby vision") || s.contains("dynamic hdr") || s.contains("hdr dynamic") || s.contains("smpte2094"); }
bool known(const QString &s) { return !s.isEmpty() && s != "unknown" && s != "unspecified" && s != "N/A"; }
bool isRgbPixelFormat(const QString &pix) {
    return pix.startsWith("rgb") || pix.startsWith("bgr") || pix.startsWith("argb") || pix.startsWith("abgr") ||
           pix.startsWith("rgba") || pix.startsWith("bgra") || pix.startsWith("gbr") || pix.startsWith("0rgb") ||
           pix.startsWith("rgb0") || pix.startsWith("0bgr") || pix.startsWith("bgr0") || pix.startsWith("x2rgb") ||
           pix.startsWith("x2bgr") || pix.startsWith("xyz");
}
bool validColorTag(const QString &key, const QString &value) {
    if (!known(value)) return false;
    if (key == "color_range") {
        static const QStringList kAllowed{"tv", "pc", "mpeg", "jpeg", "limited", "full"};
        return kAllowed.contains(value);
    }
    if (key == "color_space") {
        static const QStringList kAllowed{"bt709", "fcc", "bt470bg", "smpte170m", "smpte240m", "ycgco", "ycocg",
                                          "bt2020nc", "bt2020_ncl", "bt2020c", "bt2020_cl", "smpte2085",
                                          "chroma-derived-nc", "chroma-derived-c", "ictcp", "ipt-c2",
                                          "ycgco-re", "ycgco-ro"};
        return kAllowed.contains(value);
    }
    if (key == "color_primaries") {
        static const QStringList kAllowed{"bt709", "bt470m", "bt470bg", "smpte170m", "smpte240m", "film",
                                          "bt2020", "smpte428", "smpte428_1", "smpte431", "smpte432",
                                          "jedec-p22", "ebu3213"};
        return kAllowed.contains(value);
    }
    if (key == "color_transfer") {
        static const QStringList kAllowed{"bt709", "gamma22", "bt470m", "gamma28", "bt470bg", "smpte170m",
                                          "smpte240m", "linear", "log", "log100", "log_sqrt", "log316",
                                          "iec61966-2-4", "iec61966_2_4", "bt1361e", "bt1361",
                                          "iec61966-2-1", "iec61966_2_1", "bt2020-10", "bt2020_10bit",
                                          "bt2020-12", "bt2020_12bit", "smpte2084", "smpte428", "smpte428_1",
                                          "arib-std-b67"};
        return kAllowed.contains(value);
    }
    if (key == "chroma_location") {
        static const QStringList kAllowed{"left", "center", "topleft", "top", "bottomleft", "bottom"};
        return kAllowed.contains(value);
    }
    return false;
}
bool plain420(const QString &s) { return s == "yuv420p" || s == "yuvj420p" || s == "nv12" || s == "p010le" || s == "yuv420p10le"; }
int bitDepth(const QString &s) { return (s == "p010le" || s.contains("10le") || s.contains("10be")) ? 10 : (s.contains("12le") || s.contains("12be")) ? 12 : (s.contains("16le") || s.contains("16be")) ? 16 : 8; }
AdapterKind adapterKind(const QString &e) { return isNvenc(e) ? AdapterKind::Nvidia : isQsv(e) ? AdapterKind::Intel : AdapterKind::Amd; }
QString tagName(const QString &c) { return c == "hevc" ? "hvc1" : c == "av1" ? "av01" : "avc1"; }
QString cleanLang(const QJsonObject &s) { const auto v = str(s.value("tags").toObject(), "language"); return v == "und" ? QString{} : v; }
QString uniqueValue(QString v) { auto parts = v.split(';'); parts.removeDuplicates(); return parts.size() == 1 ? parts.first() : v; }
QJsonObject streamAt(const Info &in, int idx) { for (const auto &s : in.streams) if (trackIndex(s) == idx) return s; return {}; }
qint64 freeBytes(const QString &path) { return runtime::availableDiskBytes(path); }
double sourceFrameRate(const QJsonObject &vid) {
    const double avg = fraction(str(vid, "avg_frame_rate"));
    if (std::isfinite(avg) && avg > 0 && avg < 240.5) return avg;
    const double r = fraction(str(vid, "r_frame_rate"));
    if (std::isfinite(r) && r > 0 && r < 240.5) return r;
    return (std::isfinite(avg) && avg > 0 && avg < 1000.0) ? avg : 0.0;
}
double parseHmsDuration(const QString &text) {
    const auto trimmed = text.trimmed();
    if (trimmed.isEmpty()) return 0;
    static const QRegularExpression re(R"(\A(\d+):([0-5]?\d):([0-5]?\d(?:\.\d+)?)\z)");
    if (const auto m = re.match(trimmed); m.hasMatch()) {
        bool okH = false, okM = false, okS = false;
        const double total = m.captured(1).toDouble(&okH) * 3600.0 + m.captured(2).toDouble(&okM) * 60.0 + m.captured(3).toDouble(&okS);
        return (okH && okM && okS && std::isfinite(total) && total > 0) ? total : 0;
    }
    if (!trimmed.contains(':')) {
        bool ok = false;
        const double v = trimmed.toDouble(&ok);
        return (ok && std::isfinite(v) && v > 0) ? v : 0;
    }
    return 0;
}
double streamTagDuration(const QJsonObject &stream) {
    const auto tags = stream.value("tags").toObject();
    if (const auto d = parseHmsDuration(str(tags, "DURATION")); d > 0) return d;
    for (auto it = tags.constBegin(); it != tags.constEnd(); ++it) {
        const auto k = it.key().toLower();
        if (k == "duration" || k.startsWith("duration-")) {
            if (const auto d = parseHmsDuration(it.value().toString()); d > 0) return d;
        }
    }
    return 0;
}
QStringList encoderOrder(Player player) {
    return player == Player::Compatible
        ? QStringList{"h264_nvenc", "h264_qsv", "h264_amf", "libx264"}
        : QStringList{"hevc_nvenc", "hevc_qsv", "hevc_amf", "h264_nvenc", "h264_qsv", "h264_amf", "libx264", "libx265"};
}
QString encoderFamily(const QString &enc) {
    if (isNvenc(enc)) return QStringLiteral("nvenc");
    if (isQsv(enc)) return QStringLiteral("qsv");
    if (isAmf(enc)) return QStringLiteral("amf");
    if (isCpu(enc)) return QStringLiteral("cpu");
    return {};
}
QString encoderDimensionIssue(const QString &encoder, QSize dim) {
    if (isCpu(encoder)) return {};
    const int w = dim.width(), h = dim.height();
    if (codecOfEncoder(encoder) == "h264" && (w > 4096 || h > 4096))
        return QString("%1 最高支持 4096×4096（当前目标尺寸 %2×%3）；请启用缩放、改用 HEVC/AV1 或切换到 CPU x264")
            .arg(codecLabel(encoder)).arg(w).arg(h);
    if (isNvenc(encoder) && (w < 145 || h < 49))
        return QString("%1 要求分辨率至少 145×49（当前目标尺寸 %2×%3）；请改用 CPU 编码器")
            .arg(codecLabel(encoder)).arg(w).arg(h);
    if (encoder == "hevc_amf" && (w < 256 || h < 128))
        return QString("%1 要求分辨率至少 256×128（当前目标尺寸 %2×%3）；请改用其他编码器或 CPU")
            .arg(codecLabel(encoder)).arg(w).arg(h);
    return {};
}
QString peakSelectFilter(int fps) {
    return QString("select='if(isnan(t),1,if(isnan(prev_selected_t),st(0,t+1/%1);1,if(gte(t+0.001002,ld(0)),st(0,max(t,ld(0))+1/%1);1,0)))'").arg(fps);
}
QStringList hardwareInput(const QString &enc, const Adapter *a) {
    if (!isQsv(enc) && !isAmf(enc)) return {};
    QStringList args{"-init_hw_device", a ? QString("d3d11va=ps_d3d:%1").arg(a->dxgiIndex) : QString("d3d11va=ps_d3d")};
    if (isQsv(enc)) args << "-init_hw_device" << "qsv=ps_qsv@ps_d3d";
    return args << "-filter_hw_device" << (isQsv(enc) ? "ps_qsv" : "ps_d3d");
}
QStringList uploadFilters(const QString &enc, int outDepth) {
    if (!isQsv(enc) && !isAmf(enc)) return {};
    return {QString("format=%1").arg(outDepth == 10 ? "p010le" : "nv12"),
            isQsv(enc) ? QStringLiteral("hwupload=extra_hw_frames=32") : QStringLiteral("hwupload")};
}
QStringList rateOptions(const Plan &p, const Adapter *a) {
    const QString pix = isQsv(p.encoder) ? "qsv" : isAmf(p.encoder) ? "d3d11" : p.pixelFormat;
    QStringList args{"-pix_fmt", pix, "-c:v", p.encoder, isAmf(p.encoder) ? "-quality" : "-preset", p.encoderPreset};
    const int target = p.targetVideoKbps ? p.targetVideoKbps : p.settings.videoKbps;
    if (isNvenc(p.encoder)) {
        if (a) args << "-gpu" << QString::number(a->deviceIndex);
        args << "-rc" << "vbr";
        if (!target) args << "-cq" << QString::number(p.cq) << "-b:v" << "0";
    } else if (isQsv(p.encoder)) {
        if (!target) {
            args << "-global_quality" << QString::number(qMax(1, p.cq));
            // Upstream qsvenc.c selects MFX_RATECONTROL_QVBR only when global_quality > 0,
            // bit_rate > 0, and bit_rate != rc_max_rate (equal triggers CBR; bit_rate == 0 falls back to CQP 26).
            if (p.maxVideoKbps) {
                const int qvbrTarget = qMax(1, p.maxVideoKbps > 1 ? (p.maxVideoKbps * 9) / 10 : 1);
                args << "-b:v" << QString::number(qvbrTarget < p.maxVideoKbps ? qvbrTarget : qMax(1, p.maxVideoKbps - 1)) + "k";
            }
        }
    } else if (isAmf(p.encoder)) {
        args << "-usage" << "transcoding";
        const int outDepth = p.outputPixelFormat == "yuv420p10le" ? 10 : 8;
        if (!target) {
            if (p.maxVideoKbps > 0) {
                if (outDepth == 8 && p.amfQvbr) {
                    const int qvbrTarget = qMax(1, (p.maxVideoKbps * 9) / 10);
                    args << "-rc" << "qvbr" << "-preanalysis" << "1"
                         << "-qvbr_quality_level" << QString::number(qBound(1, p.cq, 51))
                         << "-b:v" << QString::number(qvbrTarget) + "k";
                } else {
                    const int vbrTarget = qMax(1, (p.maxVideoKbps * 85) / 100);
                    args << "-rc" << "vbr_peak"
                         << "-b:v" << QString::number(vbrTarget) + "k";
                }
            } else {
                const int q = qBound(1, p.cq, 51);
                args << "-rc" << "cqp" << "-qp_i" << QString::number(q) << "-qp_p" << QString::number(q);
            }
        } else {
            args << "-rc" << "vbr_peak";
        }
    } else if (!target) {
        args << "-crf" << QString::number(p.cq);
    }
    if (target) args << "-b:v" << QString::number(target) + "k";
    if (p.maxVideoKbps) {
        args << "-maxrate:v" << QString::number(p.maxVideoKbps) + "k";
        if (!isNvenc(p.encoder) || p.settings.videoKbps)
            args << "-bufsize:v" << QString::number(2 * p.maxVideoKbps) + "k";
    }
    if (p.phoneLevel) {
        const QString profile = (p.encoder == "h264_amf" && p.avcProfile == "baseline")
            ? QStringLiteral("constrained_baseline") : p.avcProfile;
        const QString level = p.encoder == "h264_qsv"
            ? QString::number(p.phoneLevel)
            : (p.phoneLevel == 31 ? QStringLiteral("3.1") : QStringLiteral("4.0"));
        args << "-profile:v" << profile << "-level:v" << level << "-refs:v" << "2";
        if (!isAmf(p.encoder)) args << "-bf:v" << (p.phoneLevel == 31 ? "0" : "2");
        if (isNvenc(p.encoder)) args << "-coder:v" << (p.phoneLevel == 31 ? "cavlc" : "cabac");
    }
    if (p.codec == "hevc") args << "-profile:v" << (p.outputPixelFormat == "yuv420p10le" ? "main10" : "main");
    return args;
}

class Lines {
public:
    bool feed(const QByteArray &chunk, const detail::Consume &consume) {
        buf += chunk;
        qsizetype start = 0;
        for (auto end = buf.indexOf('\n', start); end >= 0; end = buf.indexOf('\n', start)) {
            if (!consume(buf.mid(start, end - start).trimmed())) return false;
            start = end + 1;
        }
        buf.remove(0, start);
        return buf.size() <= 1024 * 1024;
    }
    bool complete() const { return buf.trimmed().isEmpty(); }
private:
    QByteArray buf;
};

int snapFrameBox(int v) {
    if (v <= 0) return 0;
    int best = 480;
    for (int b : {480, 720, 1080, 1440, 2160}) if (std::abs(b - v) < std::abs(best - v)) best = b;
    return best;
}
QSize boxSize(int e) { return e==480 ? QSize{854,480} : e==720 ? QSize{1280,720} : e==1080 ? QSize{1920,1080} : e==1440 ? QSize{2560,1440} : e==2160 ? QSize{3840,2160} : QSize{}; }
double boxScale(QSize box, int w, int h, double sar) {
    if (w * sar < h) box.transpose();
    return std::min({1.0, box.width() / std::max(double(w), w * sar), double(box.height()) / h});
}
bool phoneAudio(const QJsonObject &a) {
    const int rate = str(a, "sample_rate").toInt(), ch = a["channels"].toInt();
    return str(a, "codec_name") == "aac" && str(a, "profile") == "LC" && (rate == 44100 || rate == 48000) && (ch == 1 || ch == 2);
}
bool textSubtitleCodec(const QString &c) { return QStringList{"mov_text","subrip","srt","ass","ssa","webvtt","text"}.contains(c); }
bool encoderAvailable(const QString &enc, const Capabilities &caps) { return std::any_of(caps.cbegin(), caps.cend(), [&](const auto &c) { return c.encoder == enc && c.available; }); }
int presetCeiling(const Info &in, const Plan &p) {
    if (p.settings.videoKbps || p.settings.qualityValue >= 0) return 0;
    double video = fraction(str(in.video(), "bit_rate"));
    const double muxRate = 8.0 * in.bytes / in.duration;
    double copiedAudio = 0, encodedAudio = 0;
    bool unknownCopy = false;
    for (const auto &t : p.audio) {
        if (!t.copy) { encodedAudio += p.settings.audioKbps * 1000.; continue; }
        const double rate = fraction(str(streamAt(in, t.index), "bit_rate"));
        if (rate <= 0) unknownCopy = true; else copiedAudio += rate;
    }
    if (unknownCopy && (video <= 0 || video > muxRate)) return 0;
    if (unknownCopy) copiedAudio = qMax(copiedAudio, muxRate - video);
    const double avail = muxRate * 0.98 - copiedAudio - encodedAudio;
    if (video <= 0 || video > muxRate) video = avail;
    static constexpr double ceilings[]{0.98, 0.90, 0.75};
    const int band = p.settings.qualityLevel >= 4 ? 0 : p.settings.qualityLevel == 3 ? 1 : 2;
    const double kbps = qMin(video, avail) * ceilings[band] / 1000.0;
    return kbps >= 64 && kbps <= 200000 ? int(kbps) : 0;
}
std::optional<qint64> trialTrackBytes(const Tools &tools, const QString &path, const QString &track,
                                      double start, double seconds, const Cancel &cancel) {
    const double end = start + seconds;
    Lines lines;
    qint64 total = 0;
    const auto r = detail::run(tools, tools.ffprobe, QStringList{"-v", "error"} + localInput() + QStringList{
        "-select_streams", track, "-read_intervals", trialReadInterval(start, seconds), "-show_packets",
        "-show_entries", "packet=pts_time,dts_time,size", "-of", "compact=p=0:nk=0", path}, cancel, [&](const QByteArray &chunk) {
        return lines.feed(chunk, [&](const QByteArray &line) {
            if (line.isEmpty()) return true;
            std::optional<double> pts, dts;
            qint64 bytes = 0;
            for (const auto &part : line.split('|')) {
                bool ok = false;
                if (part.startsWith("pts_time=")) { if (const auto n = part.mid(9).toDouble(&ok); ok && std::isfinite(n)) pts = n; }
                else if (part.startsWith("dts_time=")) { if (const auto n = part.mid(9).toDouble(&ok); ok && std::isfinite(n)) dts = n; }
                else if (part.startsWith("size=")) bytes = part.mid(5).toLongLong();
            }
            const auto ts = pts ? pts : dts;
            if (!ts || bytes <= 0 || bytes > std::numeric_limits<qint64>::max() - total) return false;
            if (*ts >= start - 1e-6 && *ts < end - 1e-6) total += bytes;
            return true;
        });
    }, {}, {}, {.watchIo = true});
    return r.normal && lines.complete() && total ? std::optional(total) : std::nullopt;
}
} // namespace

namespace detail {
QString Run::message() const {
    return failure.isEmpty() ? QString::fromUtf8(err).trimmed()
                             : failure + (err.isEmpty() ? QString() : "\n" + QString::fromUtf8(err).trimmed());
}
Run run(const Tools &tools, const QString &program, const QStringList &args, const Cancel &cancel,
        Consume consume, std::function<QString()> guard, Consume consumeErr, RunLimits limits) {
    Run r;
    if (cancel) { r.failure = "已取消"; return r; }
    if (auto issue = tools.launchIssue(); !issue.isEmpty()) { r.failure = std::move(issue); return r; }
    if (!QFileInfo(program).isFile()) { r.failure = "媒体工具不可用：" + program; return r; }
    QProcess proc;
    proc.setProcessEnvironment(tools.environment());
    proc.setWorkingDirectory(tools.workspace);
    proc.setStandardInputFile(QProcess::nullDevice());
    proc.setCreateProcessArgumentsModifier([](auto *a) { a->flags |= CREATE_NO_WINDOW; });
    proc.start(program, args);
    if (!proc.waitForStarted(4000)) { r.failure = "无法启动工具：" + proc.errorString(); return r; }
    const auto pid = limits.watchIo ? proc.processId() : 0;
    const std::unique_ptr<void, decltype(&CloseHandle)> process(
        pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(pid)) : nullptr, &CloseHandle);
    IO_COUNTERS previous{};
    bool ioBaseline = process && GetProcessIoCounters(process.get(), &previous);
    const int ioInterval = qBound(1, limits.idleMs / 4, 1000);
    QElapsedTimer idle, periodic, elapsed, ioClock;
    idle.start(); periodic.start(); elapsed.start(); ioClock.start();
    auto read = [&] {
        const auto bytes = proc.readAllStandardOutput(), err = proc.readAllStandardError();
        if (!bytes.isEmpty() || !err.isEmpty()) idle.restart();
        if (consumeErr) {
            if (!err.isEmpty() && r.failure.isEmpty() && !consumeErr(err)) r.failure = "媒体工具诊断输出不完整";
        } else r.err += err.left(qMax<qsizetype>(0, 32768 - r.err.size()));
        if (bytes.isEmpty() || !r.failure.isEmpty()) return;
        if (consume) { if (!consume(bytes)) r.failure = "媒体工具输出不完整或不符合预期"; }
        else if (r.out.size() + bytes.size() <= 12 * 1024 * 1024) r.out += bytes;
        else r.failure = "媒体工具输出超过读取上限";
    };
    do {
        proc.waitForReadyRead(50);
        read();
        if (process && ioClock.elapsed() >= ioInterval) {
            IO_COUNTERS current{};
            if (GetProcessIoCounters(process.get(), &current)) {
                if (ioBaseline && (current.ReadTransferCount > previous.ReadTransferCount ||
                                   current.WriteTransferCount > previous.WriteTransferCount)) idle.restart();
                previous = current; ioBaseline = true;
            }
            ioClock.restart();
        }
        if (cancel) r.failure = "已取消";
        else if (limits.timeoutMs && elapsed.elapsed() >= limits.timeoutMs) r.failure = "编码探测超时";
        else if (idle.elapsed() > limits.idleMs) r.failure = QString("媒体工具 %1 秒无响应").arg(limits.idleMs / 1000.0);
        else if (guard && periodic.elapsed() >= 150 && r.failure.isEmpty()) { r.failure = guard(); periodic.restart(); }
        if (!r.failure.isEmpty() && proc.state() != QProcess::NotRunning) { proc.kill(); proc.waitForFinished(); }
    } while (proc.state() != QProcess::NotRunning);
    read();
    r.normal = r.failure.isEmpty() && proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
    r.unsuccessfulExit = !r.normal && r.failure.isEmpty();
    if (r.unsuccessfulExit) r.failure = "媒体工具退出 " + QString::number(proc.exitCode());
    return r;
}
} // namespace detail

QString number(double d) { return QString::number(d, 'f', 6); }
QString trialReadInterval(double start, double seconds) {
    const double begin = start - 1.0, stop = qMax(begin > 0.0 ? begin : 0.0, start + seconds + 2.0);
    return begin > 0.0 ? number(begin) + '%' + number(stop) : '%' + number(stop);
}
QStringList localInput() {
    return {"-protocol_whitelist", "file", "-format_whitelist",
            "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,avi,mpeg,mpegts,flv,live_flv,asf,ogg,rm,m4v,mpegvideo,mxf"};
}
QString codecLabel(const QString &enc) {
    const auto codec = codecOfEncoder(enc);
    const QString name = codec == "hevc" ? "HEVC" : (codec == "h264" ? "H.264" : "AV1");
    const QString backend = isNvenc(enc) ? "NVENC" : enc == "libx264" ? "CPU / x264"
        : enc == "libx265" ? "CPU / x265" : isQsv(enc) ? "Intel QSV" : "AMD AMF";
    return name + " · " + backend;
}
QString capabilityLabel(const Capability &cap) {
    return cap.gpu.isEmpty() ? codecLabel(cap.encoder) : codecLabel(cap.encoder) + " · " + cap.gpu;
}
QString summarizeProbeFailure(const QString &message, int maxChars) {
    QString normalized = message;
    normalized.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    normalized.replace(QLatin1Char('\r'), QLatin1Char('\n'));

    QStringList lines;
    for (const auto &part : normalized.split(QLatin1Char('\n'))) {
        const auto line = part.trimmed();
        if (line.isEmpty()) continue;
        if (!lines.isEmpty() && lines.last() == line) continue;
        lines << line;
    }
    if (lines.isEmpty()) return {};

    const QString joined = lines.join(QLatin1Char('\n'));
    if (maxChars <= 0 || joined.size() <= maxChars) return joined;

    const QString sep = QStringLiteral("\n…\n");
    if (maxChars <= int(sep.size()) + 8) return joined.left(maxChars);

    // Reserve ~70% for leading lines (exit status + FFmpeg root-cause errors such as
    // "No capable devices found" or minimum driver version) and ~30% for trailing context.
    const int budget = maxChars - int(sep.size());
    const int headBudget = qMax(1, (budget * 7) / 10);
    const int tailBudget = qMax(1, budget - headBudget);

    QStringList headLines;
    int headLen = 0;
    qsizetype fullHeadLines = 0;
    for (qsizetype i = 0; i < lines.size(); ++i) {
        const int add = int(lines[i].size()) + (headLines.isEmpty() ? 0 : 1);
        if (headLen + add > headBudget) break;
        headLines << lines[i];
        headLen += add;
        fullHeadLines = i + 1;
    }

    bool truncatedNextLine = false;
    if (fullHeadLines < lines.size()) {
        const int extra = headBudget - headLen - (headLines.isEmpty() ? 0 : 1);
        if (extra > 0 && (headLines.isEmpty() || headLen < headBudget / 2)) {
            headLines << lines[fullHeadLines].left(extra);
            headLen += (headLines.size() > 1 ? 1 : 0) + extra;
            truncatedNextLine = true;
        }
    }

    const qsizetype tailStop = fullHeadLines + (truncatedNextLine ? 1 : 0);
    QStringList tailLines;
    int tailLen = 0;
    for (qsizetype i = lines.size() - 1; i >= tailStop; --i) {
        const int add = int(lines[i].size()) + (tailLines.isEmpty() ? 0 : 1);
        if (tailLen + add > tailBudget) break;
        tailLines.prepend(lines[i]);
        tailLen += add;
    }

    const QString head = headLines.join(QLatin1Char('\n'));
    QString tail = tailLines.join(QLatin1Char('\n'));
    if (tail.isEmpty()) {
        const int tailRem = qMin(tailBudget, maxChars - int(head.size()) - int(sep.size()));
        if (tailRem > 0) tail = lines.last().right(tailRem);
    }
    return tail.isEmpty() ? head : (head + sep + tail);
}

Tools Tools::locate() {
    const auto root = runtime::installRoot();
    if (root.isEmpty()) return {};
    const QDir dir(root);
    if (runtime::isPortable()) {
        const auto data = dir.filePath("data");
        return {root, data + "/runtime", dir.filePath("tools/ffmpeg.exe"),
                dir.filePath("tools/ffprobe.exe"), dir.filePath("tools/ffplay.exe"), data};
    }
    const auto sharedBin = dir.filePath(".tools/ffmpeg-shared/bin");
    const bool useShared = QFileInfo::exists(sharedBin + "/ffmpeg.exe");
    return {root, dir.filePath(".work/runtime"),
            useShared ? sharedBin + "/ffmpeg.exe" : dir.filePath(".tools/bin/media/ffmpeg.exe"),
            useShared ? sharedBin + "/ffprobe.exe" : dir.filePath(".tools/bin/media/ffprobe.exe"),
            useShared ? sharedBin + "/ffplay.exe" : dir.filePath(".tools/bin/preview/ffplay.exe")};
}
QString Tools::launchIssue() const {
    if (root.isEmpty() || !runtime::processDirectoryFits(workspace) || !QFileInfo(workspace).isDir())
        return "媒体工具启动目录不可用或过长：" + winPath(workspace) + "。请确保软件目录可写且路径不要过长。";
    const auto work = workRoot.isEmpty() ? root + "/.work" : workRoot;
    if (!QFileInfo(work + "/tmp").isDir() || !QFileInfo(work + "/home").isDir())
        return "媒体工具运行目录不可用：" + winPath(work) + "。请检查目录权限。";
    return {};
}
bool Tools::ready() const { return launchIssue().isEmpty(); }
QProcessEnvironment Tools::environment() const {
    auto env = QProcessEnvironment::systemEnvironment();
    for (const auto &k : env.keys()) if (const auto u = k.toUpper(); u == "FFREPORT" || u.startsWith("SDL_") || u.startsWith("CUDA_")) env.remove(k);
    const auto win = env.value("SystemRoot"), work = workRoot.isEmpty() ? root + "/.work" : workRoot;
    QStringList pathDirs;
    for (const auto &tool : {ffmpeg, ffprobe, ffplay}) {
        if (tool.isEmpty()) continue;
        const auto d = QDir::toNativeSeparators(QFileInfo(tool).absolutePath());
        if (!d.isEmpty() && !pathDirs.contains(d, Qt::CaseInsensitive)) pathDirs << d;
    }
    if (!root.isEmpty()) {
        const auto r = QDir::toNativeSeparators(QDir::cleanPath(root));
        if (!pathDirs.contains(r, Qt::CaseInsensitive)) pathDirs << r;
    }
    if (!win.isEmpty()) {
        pathDirs << QDir::toNativeSeparators(QDir::cleanPath(win + "/System32"))
                 << QDir::toNativeSeparators(QDir::cleanPath(win));
    }
    env.insert("PATH", pathDirs.join(';'));
    const auto homeDir = QDir::toNativeSeparators(QDir::cleanPath(work + "/home"));
    const auto tmpDir = QDir::toNativeSeparators(QDir::cleanPath(work + "/tmp"));
    env.insert("HOME", homeDir); env.insert("TEMP", tmpDir);
    env.insert("TMP", tmpDir); env.insert("CUDA_CACHE_PATH", tmpDir);
    return env;
}

QJsonObject Settings::toJson() const {
    QJsonObject r{{"version", 1}, {"player", int(player)}, {"encoder", encoder}, {"encoderPreset", encoderPreset},
                  {"cudaDecode", cudaDecode}, {"qualityLevel", qualityLevel}, {"qualityValue", qualityValue},
                  {"videoKbps", videoKbps}, {"frameBox", frameBox}, {"peakFps", peakFps}, {"depth", depth},
                  {"audio", int(audio)}, {"tracks", int(tracks)}, {"audioKbps", audioKbps},
                  {"subtitles", subtitles}, {"metadata", metadata}, {"minimumPercent", minimumPercent},
                  {"skipIfLarger", skipIfLarger}, {"phone", int(phone)}};
    if (!adapter.isEmpty()) r["adapter"] = adapter;
    if (reuseQuickOutput) r["reuseQuickOutput"] = true;
    if (sdr4208) r["sdr4208"] = true;
    if (stereoAac) r["stereoAac"] = true;
    if (confirmedTracks) r["confirmedTracks"] = true;
    if (!omitSubtitles.isEmpty()) { QJsonArray omitted; for (int idx : omitSubtitles) omitted.append(idx); r["omitSubtitles"] = omitted; }
    return r;
}
std::optional<Settings> Settings::fromJson(const QJsonObject &j) {
    if (j.value("version").toInt(-1) != 1) return {};
    auto clamp = [&](const char *k, int lo, int hi, int def) { return std::clamp(j.value(k).toInt(def), lo, hi); };
    Settings s;
    s.player = Player(clamp("player", 0, 2, int(Player::Modern)));
    s.encoder = str(j, "encoder"); s.encoderPreset = str(j, "encoderPreset");
    s.adapter = (isCpu(s.encoder) || s.encoder.isEmpty()) ? QString{} : str(j, "adapter");
    s.cudaDecode = j.value("cudaDecode").toBool();
    if (j.value("qualityLevel").toInt(0) > 0) s.qualityLevel = clamp("qualityLevel", 1, 5, PresetBalanced);
    else if (j.contains("quality")) { const int q = clamp("quality", 0, 2, 1); s.qualityLevel = q == 0 ? PresetHigh : q == 1 ? PresetBalanced : PresetCompact; }
    s.qualityValue = clamp("qualityValue", -1, 51, -1); s.videoKbps = clamp("videoKbps", 0, 100000, 0);
    s.frameBox = snapFrameBox(j.contains("frameBox") ? j.value("frameBox").toInt(0) : j.value("shortEdge").toInt(0));
    s.peakFps = std::clamp(j.contains("peakFps") ? j.value("peakFps").toInt(0) : j.value("fps").toInt(0), 0, 120);
    const int d = j.value("depth").toInt(0); s.depth = (d == 8 || d == 10) ? d : 0;
    s.audio = Audio(clamp("audio", 0, 3, int(Audio::Compatible))); s.tracks = Tracks(clamp("tracks", 0, 1, int(Tracks::All)));
    s.audioKbps = clamp("audioKbps", 32, 512, 128);
    s.subtitles = j.value("subtitles").toBool(true); s.metadata = j.value("metadata").toBool(true);
    s.minimumPercent = clamp("minimumPercent", 0, 99, 0); s.skipIfLarger = j.value("skipIfLarger").toBool(true);
    s.phone = Phone(clamp("phone", 0, 2, int(Phone::Ask))); s.reuseQuickOutput = j.value("reuseQuickOutput").toBool();
    s.sdr4208 = j.value("sdr4208").toBool(); s.stereoAac = j.value("stereoAac").toBool(); s.confirmedTracks = j.value("confirmedTracks").toBool();
    if (j.value("omitSubtitles").isArray() && s.subtitles) {
        for (const auto &v : j.value("omitSubtitles").toArray()) {
            const int n = v.toInt(-1);
            if (n >= 0 && n <= 1023 && !s.omitSubtitles.contains(n) && s.omitSubtitles.size() < 64) s.omitSubtitles << n;
        }
        std::sort(s.omitSubtitles.begin(), s.omitSubtitles.end());
    }
    return s;
}

int qualitySteps(const QString &) { return 5; }
Settings withQuickPreset(Settings s, int level) {
    level = std::clamp(level, 1, 5);
    s.qualityLevel = level;
    s.frameBox = level >= PresetHigh ? 0 : level >= PresetBalanced ? 1080 : 720;
    s.peakFps = level >= PresetHigh ? 0 : 30;
    s.qualityValue = -1; s.videoKbps = 0;
    return s;
}
std::optional<int> quickPreset(const Settings &s) {
    if (s.videoKbps || s.qualityValue >= 0) return {};
    for (int q : {PresetCompact, PresetBalanced, PresetHigh}) {
        const auto b = withQuickPreset(s, q);
        if (s.frameBox == b.frameBox && s.peakFps == b.peakFps && s.qualityLevel == b.qualityLevel) return q;
    }
    return {};
}
bool phoneChoiceNeeded(const Settings &s) {
    return s.player == Player::Compatible && (!s.frameBox || s.frameBox > 1080 || !s.peakFps || s.peakFps > 30);
}

QList<QJsonObject> Info::tracksOf(const QString &type) const {
    QList<QJsonObject> result;
    for (const auto &s : streams)
        if (str(s, "codec_type") == type && !(type == "video" && s.value("disposition").toObject().value("attached_pic").toInt()))
            result << s;
    return result;
}
QJsonObject Info::video() const {
    const auto videos = tracksOf("video");
    for (const auto &v : videos) if (v.value("disposition").toObject().value("default").toInt()) return v;
    return videos.value(0);
}
std::optional<double> Progress::eta() const {
    return total > elapsed && elapsed >= 1 && speed > 0 ? std::optional((total - elapsed) / speed) : std::nullopt;
}
bool Report::mediaValid() const {
    return !cancelled && error.isEmpty() && !checks.isEmpty() &&
           std::none_of(checks.cbegin(), checks.cend(), [](const Finding &f) { return f.verdict == Verdict::Fail; });
}
bool Report::needsReview() const {
    return std::any_of(checks.cbegin(), checks.cend(), [](const Finding &f) { return f.verdict == Verdict::Review; });
}
QJsonObject Report::toJson() const {
    QJsonArray rows;
    for (const auto &f : checks) rows.append(QJsonObject{{"name", f.name}, {"detail", f.detail}, {"verdict", int(f.verdict)}});
    QJsonObject r{{"mediaValid", mediaValid()}, {"savingPassed", sizePass}, {"needsReview", needsReview()},
                  {"cancelled", cancelled}, {"sourceCfr", sourceCfr}, {"fullValidationPassed", fullValidationPassed},
                  {"saving", saving}, {"sourceBytes", sourceBytes}, {"outputBytes", outputBytes},
                  {"error", error}, {"checks", rows}};
    if (phoneSpecPassed) r["phoneSpecPassed"] = *phoneSpecPassed;
    if (quickCheck) r["quickCheck"] = true;
    r["decodeMetrics"] = QJsonObject{{"encodeMs", encodeMs}, {"validationMs", validationMs}};
    return r;
}

Capabilities Engine::detect(Cancel &cancel) const {
    Capabilities caps;
    constexpr int timeout = 15000;
    const auto list = detail::run(tools, tools.ffmpeg, {"-hide_banner", "-encoders"}, cancel, {}, {}, {}, {timeout});
    const auto inventory = list.normal ? videoAdapters() : QList<Adapter>{};
    auto probe = [&](Capability cap, const Adapter *adapter) {
        QStringList args{"-hide_banner", "-v", "error", "-nostdin"};
        args << hardwareInput(cap.encoder, adapter) << "-f" << "lavfi" << "-i" << "testsrc2=s=256x144:d=0.1" << "-frames:v" << "2";
        if (const auto up = uploadFilters(cap.encoder, 8); !up.isEmpty()) args << "-vf" << up.join(',');
        args << "-pix_fmt" << (isQsv(cap.encoder) ? "qsv" : isAmf(cap.encoder) ? "d3d11" : "yuv420p")
             << "-c:v" << cap.encoder;
        if (isNvenc(cap.encoder) && adapter) args << "-gpu" << QString::number(adapter->deviceIndex);
        args << "-f" << "null" << "-";
        const auto made = detail::run(tools, tools.ffmpeg, args, cancel, {}, {}, {}, {timeout});
        cap.available = made.normal;
        cap.cudaDecode = cap.available && isNvenc(cap.encoder);
        if (cap.available && !cancel && (cap.encoder.startsWith("hevc_") || cap.encoder == "av1_nvenc" || cap.encoder == "libx265")) {
            QStringList args10{"-hide_banner", "-v", "error", "-nostdin"};
            args10 << hardwareInput(cap.encoder, adapter) << "-f" << "lavfi" << "-i" << "testsrc2=s=256x144:d=0.1" << "-frames:v" << "2";
            if (const auto up = uploadFilters(cap.encoder, 10); !up.isEmpty()) args10 << "-vf" << up.join(',');
            args10 << "-pix_fmt" << (isQsv(cap.encoder) ? "qsv" : isAmf(cap.encoder) ? "d3d11" : cap.encoder == "libx265" ? "yuv420p10le" : "p010le")
                   << "-c:v" << cap.encoder;
            if (isNvenc(cap.encoder) && adapter) args10 << "-gpu" << QString::number(adapter->deviceIndex);
            if (codecOfEncoder(cap.encoder) == "hevc") args10 << "-profile:v" << "main10";
            args10 << "-f" << "null" << "-";
            cap.supports10Bit = detail::run(tools, tools.ffmpeg, args10, cancel, {}, {}, {}, {timeout}).normal;
        }
        if (cap.available && !cancel && isAmf(cap.encoder)) {
            QStringList qvbrArgs{"-hide_banner", "-v", "error", "-nostdin"};
            qvbrArgs << hardwareInput(cap.encoder, adapter) << "-f" << "lavfi" << "-i" << "testsrc2=s=256x144:d=0.1" << "-frames:v" << "2";
            if (const auto up = uploadFilters(cap.encoder, 8); !up.isEmpty()) qvbrArgs << "-vf" << up.join(',');
            qvbrArgs << "-pix_fmt" << "d3d11" << "-c:v" << cap.encoder
                     << "-usage" << "transcoding" << "-rc" << "qvbr" << "-preanalysis" << "1"
                     << "-qvbr_quality_level" << "26" << "-b:v" << "1800k" << "-maxrate:v" << "2000k" << "-bufsize:v" << "4000k"
                     << "-f" << "null" << "-";
            cap.supportsQvbr = detail::run(tools, tools.ffmpeg, qvbrArgs, cancel, {}, {}, {}, {timeout}).normal;
        }
        const auto failureDetail = summarizeProbeFailure(made.message(), 600);
        cap.detail = cap.available ? QString("可用（2 帧快速探测通过）")
                                   : (failureDetail.isEmpty() ? QString("探测失败") : QString("探测失败：") + failureDetail);
        return cap;
    };
    for (const auto &name : choices) {
        if (cancel) break;
        Capability cap{name, {}, {}, false, false};
        const QRegularExpression entry("(?m)^\\s*V\\S*\\s+" + name + "\\s");
        if (!list.normal || !entry.match(QString::fromUtf8(list.out)).hasMatch()) {
            if (name == "libx265") continue;
            cap.detail = list.normal ? "当前 FFmpeg 未包含此编码器" : list.message();
            caps << cap;
        } else if (isCpu(name)) {
            caps << probe(cap, nullptr);
        } else {
            const auto first = caps.size();
            for (const auto &a : inventory) if (a.kind == adapterKind(name) && !cancel) {
                auto per = cap; per.gpu = a.name; per.adapter = a.id;
                caps << probe(std::move(per), &a);
            }
            if (caps.size() == first && !cancel) { cap.detail = "未找到对应的编码硬件或驱动未就绪"; caps << cap; }
        }
    }
    return caps;
}

Info Engine::inspect(const QString &path, Cancel &cancel) const {
    Info info;
    const QFileInfo file(path);
    info.path = file.absoluteFilePath(); info.bytes = file.size(); info.modified = file.lastModified();
    if (!file.isFile() || info.bytes <= 0) { info.error = "请选择非空的视频文件"; return info; }
    const auto r = detail::run(tools, tools.ffprobe, QStringList{"-hide_banner", "-v", "error"} + localInput() +
        QStringList{"-show_streams", "-show_format", "-show_chapters", "-of", "json", info.path}, cancel);
    const auto j = QJsonDocument::fromJson(r.out).object();
    if (!r.normal || j.isEmpty()) { info.error = "无法读取媒体：" + r.message(); return info; }
    info.format = j.value("format").toObject();
    info.chapters = j.value("chapters").toArray();
    for (const auto &e : j.value("streams").toArray()) info.streams << e.toObject();
    info.duration = fraction(str(info.format, "duration"));
    if (info.duration <= 0) info.duration = fraction(str(info.video(), "duration"));
    if (info.duration <= 0) info.duration = streamTagDuration(info.video());
    if (info.duration <= 0) {
        for (const auto &s : info.streams) {
            if (const auto d = streamTagDuration(s); d > 0) { info.duration = d; break; }
        }
    }
    if (info.video().isEmpty() || !std::isfinite(info.duration) || info.duration <= 0)
        info.error = "未找到可处理的视频轨或有效时长";
    return info;
}

const Capability *encoderCapability(const Settings &s, const Capabilities &caps) {
    const auto it = std::find_if(caps.cbegin(), caps.cend(), [&](const auto &c) {
        return c.encoder == s.encoder && c.available && (s.adapter.isEmpty() || s.adapter == c.adapter);
    });
    if (it != caps.cend()) return &*it;
    if (s.adapter.startsWith("dxgi:")) {
        const Capability *uniquePci = nullptr;
        int pciCount = 0;
        for (const auto &c : caps) {
            if (c.encoder != s.encoder || c.adapter.isEmpty()) continue;
            if (!c.adapter.startsWith("pci:")) return nullptr;
            ++pciCount;
            if (c.available) uniquePci = &c;
        }
        if (pciCount == 1 && uniquePci) return uniquePci;
    }
    return nullptr;
}
QString recommendedEncoder(Player player, const Capabilities &caps) {
    for (const auto &enc : encoderOrder(player)) if (encoderAvailable(enc, caps)) return enc;
    return {};
}
QString encoderIssue(Player player, const QString &encoder, const Capabilities &caps) {
    if (encoder.isEmpty()) return "没有可用的视频编码器，请查看硬件检测结果";
    if (!encoderAvailable(encoder, caps)) return "所选编码器未通过本机探测，请选择其他编码器";
    const auto codec = codecOfEncoder(encoder);
    if (player == Player::Compatible && codec != "h264")
        return "通用兼容模式仅使用 H.264 8-bit；如需 HEVC / AV1 请切换播放目标";
    if (player == Player::Modern && codec == "av1")
        return "现代手机模式不使用 AV1；如需 AV1 请选择「电脑本地」";
    return {};
}
Settings resolveSettings(const Settings &s, const Capabilities &caps) {
    auto next = s;
    if (next.encoder.isEmpty()) next.encoder = recommendedEncoder(next.player, caps);
    if (!isCpu(next.encoder))
        if (const auto *cap = encoderCapability(next, caps))
            if (next.adapter.isEmpty() || next.adapter.startsWith("dxgi:")) next.adapter = cap->adapter;
    return next;
}
QString phoneQualityIssue(const Settings &s, const QString &encoder) {
    return encoder == "libx264" && !s.videoKbps && s.qualityValue == 0
        ? QString("x264 的 CRF 0 是无损，不能用于手机兼容档。请选择 CRF 1–51、质量等级，或改用电脑本地目标。") : QString();
}
QString qualityValueText(const QString &encoder, int value) {
    if (isNvenc(encoder)) return value == 0 ? QString("CQ 自动（0）") : QString("CQ %1").arg(value);
    if (isCpu(encoder)) return value == 0 ? QString("CRF 0（无损）") : QString("CRF %1").arg(value);
    if (isQsv(encoder)) return QString("ICQ %1").arg(value);
    return isAmf(encoder) ? QString("CQP %1").arg(value) : QString("质量值 %1").arg(value);
}
QString settingsIssue(const Settings &s, const Capabilities &caps) {
    const auto next = resolveSettings(s, caps);
    if (const auto issue = encoderIssue(next.player, next.encoder, caps); !issue.isEmpty()) return issue;
    if (!encoderCapability(next, caps)) return "所选显卡未通过本机探测；请重新检测或选择其他后端";
    if (s.cudaDecode && !isNvenc(next.encoder)) return "当前编码器不支持 CUDA 输入解码，请选择软件解码";
    if (next.player == Player::Compatible)
        if (const auto issue = phoneQualityIssue(next, next.encoder); !issue.isEmpty()) return issue;
    return {};
}

Plan Engine::makePlan(const Info &in, const Settings &s, const Capabilities &caps) const {
    Plan p;
    p.settings = resolveSettings(s, caps);
    auto stop = [&](QString why) { p.error = std::move(why); return p; };
    const auto vid = in.video();
    if (!in.ok()) return stop(in.error.isEmpty() ? "请先打开源片" : in.error);
    if (const auto issue = settingsIssue(s, caps); !issue.isEmpty()) return stop(issue);
    if (in.tracksOf("video").size() > 1) p.notes << "源含多条视频轨，仅保留主视频轨";
    p.encoder = p.settings.encoder; p.codec = codecOfEncoder(p.encoder); p.encodeAdapter = p.settings.adapter;
    if (!isCpu(p.encoder) && p.encodeAdapter.isEmpty())
        if (const auto *cap = encoderCapability(p.settings, caps)) p.encodeAdapter = cap->adapter;
    p.videoIndex = trackIndex(vid); p.inputCodec = str(vid, "codec_name");

    const int w = vid.value("width").toInt(), h = vid.value("height").toInt();
    if (w < 2 || h < 2) return stop("视频尺寸不可用");
    const auto [num, den] = sampleAspect(str(vid, "sample_aspect_ratio"));
    p.sar = QString("%1/%2").arg(num).arg(den); p.peakFps = s.peakFps;
    const double sar = double(num) / den, srcRate = sourceFrameRate(vid);
    const bool phoneMode = s.player == Player::Compatible;
    bool customAudio = false;
    if (phoneMode && s.audio == Audio::Copy && !s.stereoAac)
        for (const auto &a : in.tracksOf("audio")) { customAudio |= !phoneAudio(a); if (s.tracks == Tracks::First) break; }
    double scale = s.frameBox ? boxScale(boxSize(s.frameBox), w, h, sar) : 1.0;
    bool conflict = false;
    if (phoneMode) {
        const double phoneScale = boxScale(boxSize(1080), w, h, sar);
        const bool sizeConflict = scale > phoneScale;
        const bool fpsConflict = (!p.peakFps || p.peakFps > 30) && (!(srcRate > 0) || srcRate > 30.5);
        conflict = sizeConflict || fpsConflict;
        if (conflict && s.phone == Phone::Ask)
            return stop("所选规格可能超过手机兼容上限；请在压缩设置中选择按手机上限或保留所选规格。");
        if (conflict && s.phone == Phone::Limit) {
            if (sizeConflict) scale = phoneScale;
            if (fpsConflict) p.peakFps = 30;
            p.notes << "超出项按 1080p／30 fps 手机兼容上限处理";
        }
        if (s.phone == Phone::Preserve && conflict) p.notes << "保留所选规格；超出保守手机档，请在目标手机试播确认";
    }
    p.dimensions = {w, h};
    if (scale < 1.0) {
        const auto even = [](double v) { return 2 * int(std::floor(v / 2 + 1e-7)); };
        p.dimensions = {even(w * scale), even(h * scale)};
        const auto [nw, nh] = std::pair(p.dimensions.width(), p.dimensions.height());
        if (nw < 2 || nh < 2) return stop("缩放后视频尺寸不可用");
        qint64 x = qint64(w) * nh, y = qint64(h) * nw, a = num, b = den;
        const auto red = [](qint64 &n, qint64 &d) { const auto g = std::gcd(n, d); n /= g; d /= g; };
        red(x, y); red(a, b); red(x, b); red(a, y);
        if (x > std::numeric_limits<qint64>::max() / a || y > std::numeric_limits<qint64>::max() / b)
            return stop("缩放后的像素比例超出可用范围");
        p.sar = QString("%1/%2").arg(x * a).arg(y * b);
    }
    if (p.dimensions.width() % 2 || p.dimensions.height() % 2) {
        p.dimensions = {(p.dimensions.width() / 2) * 2, (p.dimensions.height() / 2) * 2};
        p.notes << "奇数分辨率已自动对齐为偶数尺寸";
    }

    if (const auto dimErr = encoderDimensionIssue(p.encoder, p.dimensions); !dimErr.isEmpty()) {
        if (!s.encoder.isEmpty()) return stop(dimErr);
        const QString origEnc = p.encoder;
        QString fallbackEnc;
        for (const auto &cand : encoderOrder(s.player)) {
            if (cand != origEnc && encoderAvailable(cand, caps) && encoderDimensionIssue(cand, p.dimensions).isEmpty()) {
                fallbackEnc = cand;
                break;
            }
        }
        if (fallbackEnc.isEmpty()) return stop(dimErr);
        const auto prevFamily = encoderFamily(origEnc);
        p.settings.encoder = fallbackEnc;
        p.settings.adapter.clear();
        if (!isCpu(fallbackEnc))
            if (const auto *fbCap = encoderCapability(p.settings, caps)) p.settings.adapter = fbCap->adapter;
        if (encoderFamily(fallbackEnc) != prevFamily) {
            p.settings.encoderPreset.clear();
            if (!isNvenc(fallbackEnc)) p.settings.cudaDecode = false;
            if (isNvenc(origEnc) && p.settings.qualityValue == 0) p.settings.qualityValue = -1;
        }
        p.encoder = fallbackEnc;
        p.codec = codecOfEncoder(p.encoder);
        p.encodeAdapter = p.settings.adapter;
        p.notes << QString("目标分辨率 %1×%2 超出 %3 硬件范围，已自动改用 %4")
            .arg(p.dimensions.width()).arg(p.dimensions.height()).arg(codecLabel(origEnc), codecLabel(fallbackEnc));
    }
    if (phoneMode) {
        if (const auto issue = phoneQualityIssue(p.settings, p.encoder); !issue.isEmpty()) return stop(issue);
        if (!(conflict && s.phone == Phone::Preserve) && !customAudio) {
            const bool small = scale <= boxScale(boxSize(720), w, h, sar);
            p.avcProfile = small ? (p.encoder == "h264_amf" ? "constrained_baseline" : "baseline") : "main";
            p.phoneLevel = small ? 31 : 40;
        }
    }

    const auto *cap = encoderCapability(p.settings, caps);
    const auto inputPix = str(vid, "pix_fmt"), transfer = str(vid, "color_transfer"), field = str(vid, "field_order");
    const int depth = bitDepth(inputPix);
    const bool hdr = hdrTransfer(transfer);
    for (const auto &e : vid.value("side_data_list").toArray())
        if (dynamicFlag(str(e.toObject(), "side_data_type"))) {
            p.notes << "检测到动态 HDR / Dolby Vision；压缩保留基础层画面，不保留动态元数据"; break;
        }
    if (known(field) && field != "progressive") {
        p.deinterlace = true;
        const auto ch = QString("视频隔行画面（%1）：自动去隔行（yadif）转为逐行").arg(field);
        p.notes << ch; p.changes << ch; p.reviewChanges << ch;
    }
    const bool codec10 = p.codec == "hevc" || p.codec == "av1";
    const bool enc10 = codec10 && cap && cap->supports10Bit;
    int outDepth = s.sdr4208 ? 8 : (s.depth == 8 || s.depth == 10)
        ? ((s.depth == 10 && (!enc10 || s.player == Player::Compatible)) ? 8 : s.depth)
        : ((depth >= 10 && enc10 && s.player != Player::Compatible) ? 10 : 8);
    if (!s.sdr4208 && outDepth == 8 && (s.depth == 10 || (s.depth == 0 && depth >= 10 && codec10 && s.player != Player::Compatible))) {
        p.notes << ((codec10 && s.player != Player::Compatible && (!cap || !cap->supports10Bit))
            ? "当前显卡或编码器不支持 10-bit 编码，已自动降为 8-bit 输出"
            : "当前编码器或目标不支持 10-bit，已自动按 8-bit 输出");
    }
    if (hdr) p.notes << (outDepth == 8 ? "HDR 源将按 8-bit 输出（不做色调映射）；若需保留 10-bit HDR 请选用现代设备 10-bit HEVC"
                                       : "HDR 10-bit 保留路线（对比预览图仅供构图参考）");
    if (!plain420(inputPix) || (s.sdr4208 && depth != 8)) {
        const auto ch = QString("视频：%1 → %2-bit 4:2:0%3").arg(inputPix).arg(outDepth)
            .arg(s.sdr4208 ? (hdr ? "（不做 HDR 色调映射）" : "（强制 8-bit）") : "");
        p.changes << ch; p.reviewChanges << ch;
    }
    p.pixelFormat = outDepth == 10 ? (p.encoder == "libx265" ? "yuv420p10le" : "p010le") : "yuv420p";
    p.outputPixelFormat = outDepth == 10 ? "yuv420p10le" : "yuv420p";
    p.amfQvbr = isAmf(p.encoder) && outDepth == 8 && cap && cap->supportsQvbr;

    if (p.settings.cudaDecode && (depth >= 10 || !plain420(inputPix) || p.deinterlace || inputPix == "yuvj420p")) {
        p.settings.cudaDecode = false; p.notes << "当前输入格式或滤镜使用软件解码以保证兼容性";
    }
    if (p.settings.cudaDecode) {
        const bool okIn = p.inputCodec == "h264" || p.inputCodec == "hevc" || p.inputCodec == "av1";
        const auto it = std::find_if(caps.cbegin(), caps.cend(), [&](const Capability &c) {
            return isNvenc(c.encoder) && c.available && c.cudaDecode && (p.encodeAdapter.isEmpty() || c.adapter == p.encodeAdapter);
        });
        if (!okIn || it == caps.cend()) { p.settings.cudaDecode = false; p.notes << "源格式未匹配可用 CUDA 解码，已自动改用软件解码"; }
        else p.cudaDecodeAdapter = it->adapter;
    }

    static constexpr int hevcQ[]{19, 24, 30}, h264Q[]{18, 23, 29}, av1Q[]{20, 25, 32}, x264Q[]{18, 22, 28};
    const auto vals = p.encoder == "libx264" ? x264Q : p.codec == "hevc" ? hevcQ : p.codec == "h264" ? h264Q : av1Q;
    const int lvls[]{vals[2], (vals[2] + vals[1] + 1) / 2, vals[1], (vals[1] + vals[0] + 1) / 2, vals[0]};
    p.cq = p.settings.qualityValue >= 0 ? p.settings.qualityValue : lvls[std::clamp(s.qualityLevel, 1, 5) - 1];
    if ((isQsv(p.encoder) || isAmf(p.encoder)) && p.cq < 1) p.cq = 1;
    p.encoderPreset = p.settings.encoderPreset.isEmpty() ? (isNvenc(p.encoder) ? "p5" : isAmf(p.encoder) ? "balanced" : "medium") : p.settings.encoderPreset;
    if (isNvenc(p.encoder) && !QRegularExpression("^p[1-7]$").match(p.encoderPreset).hasMatch()) return stop("NVENC 预设请使用 p1–p7");
    if (isCpu(p.encoder) && !QStringList{"ultrafast","superfast","veryfast","faster","fast","medium","slow","slower","veryslow","placebo"}.contains(p.encoderPreset))
        return stop("CPU 编码预设请使用 ultrafast 到 placebo（常用 fast、medium、slow）");
    if (isAmf(p.encoder) && !QStringList{"speed","balanced","quality"}.contains(p.encoderPreset)) return stop("AMF 速度预设请使用 speed、balanced 或 quality");
    if (isQsv(p.encoder) && !QStringList{"veryfast","faster","fast","medium","slow","slower","veryslow"}.contains(p.encoderPreset))
        return stop("QSV 速度预设请使用 veryfast 到 veryslow");

    const auto trackLabel = [](const QJsonObject &t) {
        const auto tags = t["tags"].toObject();
        const auto lang = str(tags, "language").simplified();
        auto title = str(tags, "title").simplified();
        if (title.isEmpty()) title = str(tags, "handler_name").simplified();
        QStringList l{str(t, "codec_name"), "语言：" + (lang.isEmpty() || lang == "und" ? QString("未标注") : lang)};
        if (!title.isEmpty()) l << "名称：" + title;
        if (t["channels"].toInt() > 0) l << QString::number(t["channels"].toInt()) + " 声道";
        if (t["disposition"].toObject()["default"].toInt()) l << "默认";
        return l.join(" · ");
    };
    const QStringList mp4Audio{"aac", "mp3", "ac3", "eac3", "alac", "opus"};
    for (const auto &a : in.tracksOf("audio")) {
        const int n = trackIndex(a);
        if (s.audio == Audio::None || (s.tracks == Tracks::First && !p.audio.isEmpty())) {
            p.changes << QString("不保留音轨 #%1（%2）").arg(n).arg(str(a, "codec_name"));
            p.reviewChanges << QString("不保留音轨 #%1（%2）").arg(n).arg(trackLabel(a));
            continue;
        }
        const auto codec = str(a, "codec_name");
        bool copy = !s.stereoAac && (s.audio == Audio::Copy || (s.audio == Audio::Compatible &&
            (p.phoneLevel ? phoneAudio(a) : mp4Audio.contains(codec) && (s.player == Player::Local || codec == "aac"))));
        const auto inFormats = str(in.format, "format_name").split(',');
        const bool mp4Container = inFormats.contains("mp4") || inFormats.contains("mov");
        if (copy && (!mp4Audio.contains(codec) || (codec == "opus" && !mp4Container))) {
            copy = false; p.notes << QString("音轨 #%1（%2）已自动转码 AAC 以保证 MP4 兼容").arg(n).arg(codec);
        }
        const int rate = (p.phoneLevel || s.stereoAac) && !copy ? 48000 : 0;
        const int srcCh = a["channels"].toInt();
        const int ch = rate ? (srcCh == 1 ? 1 : 2) : 0;
        p.audio << TrackPlan{n, copy ? codec : "aac", copy, rate, ch};
        if (!copy) {
            const auto op = rate
                ? (srcCh > 0 ? QString(" 48 kHz，%1 → %2 声道").arg(srcCh).arg(ch)
                             : QString(" 48 kHz，%1 声道").arg(ch))
                : QString();
            p.changes << QString("音轨 #%1（%2）：重编码 AAC%3").arg(n).arg(codec, op);
            p.reviewChanges << QString("音轨 #%1（%2）：重编码 AAC%3").arg(n).arg(trackLabel(a), op);
        }
    }
    auto unmatched = s.omitSubtitles;
    for (const auto &sub : in.tracksOf("subtitle")) {
        const int idx = trackIndex(sub);
        const auto sc = str(sub, "codec_name");
        if (!s.subtitles || s.omitSubtitles.contains(idx)) {
            unmatched.removeAll(idx);
            p.changes << QString("不保留字幕轨 #%1（%2）").arg(idx).arg(sc);
            p.reviewChanges << QString("不保留字幕轨 #%1（%2）").arg(idx).arg(trackLabel(sub));
            continue;
        }
        if (sc == "mov_text") p.subtitles << TrackPlan{idx, "mov_text", true};
        else if (textSubtitleCodec(sc)) {
            p.subtitles << TrackPlan{idx, "mov_text", false};
            const auto ch = QString("字幕轨 #%1（%2）：转为 MP4 文本字幕 mov_text").arg(idx).arg(sc);
            p.notes << ch; p.changes << ch; p.reviewChanges << ch;
        } else p.notes << QString("跳过位图字幕轨 #%1（%2，MP4 不支持）").arg(idx).arg(sc);
    }
    for (int n : unmatched) p.reviewChanges << QString("本片没有字幕轨 #%1，此规则不应用").arg(n);
    p.maxVideoKbps = presetCeiling(in, p);
    if (p.phoneLevel) {
        const int lim = p.phoneLevel == 31 ? 4000 : 12000;
        p.maxVideoKbps = p.maxVideoKbps ? qMin(p.maxVideoKbps, lim) : lim;
        if (s.videoKbps) p.targetVideoKbps = qMin(s.videoKbps, p.maxVideoKbps);
        p.notes << QString("手机规格：AVC %1 / Level ≤%2 · 峰值 %3 Mb/s")
            .arg(p.avcProfile, p.phoneLevel == 31 ? "3.1" : "4.0").arg(p.maxVideoKbps / 1000., 0, 'g', 4);
    } else if (p.maxVideoKbps) {
        p.notes << QString("预设按原片码率保护体积：视频峰值约 %1 kb/s").arg(p.maxVideoKbps);
    }
    return p;
}

Report Engine::validate(const Info &in, const Plan &p, const QString &output, Cancel &cancel, Update update) const {
    Report r;
    r.quickCheck = true; r.sourceBytes = in.bytes; r.outputBytes = QFileInfo(output).size();
    if (!p.valid()) { r.error = "计划不可用"; return r; }
    if (update) update({"校验成品 · 快速检查", p.encoder, 0, 0, 0, r.outputBytes, Progress::Stage::Validation});
    const auto out = inspect(output, cancel);
    if (cancel) { r.cancelled = true; r.error = "已取消"; return r; }
    const bool tracksOk = out.tracksOf("video").size() == 1 && out.tracksOf("audio").size() == p.audio.size() &&
                          out.tracksOf("subtitle").size() == p.subtitles.size();
    const auto video = out.video();
    const double rawFps = sourceFrameRate(in.video());
    const double baseTol = rawFps > 0 ? qMax(0.5, 3.0 / qMax(0.5, rawFps)) : 0.75;
    const auto matchesDuration = [&](double expected) {
        if (!(expected > 0) || !std::isfinite(expected)) return false;
        const double tol = baseTol + qMin(2.0, expected * 0.005);
        return std::abs(out.duration - expected) <= tol;
    };
    double inVideoDuration = fraction(str(in.video(), "duration"));
    if (inVideoDuration <= 0) inVideoDuration = streamTagDuration(in.video());
    const bool durationOk = out.duration > 0 && (matchesDuration(in.duration) || matchesDuration(inVideoDuration));
    const bool containerOk = str(out.format, "format_name").split(',').contains("mp4");
    const QSize outDims(video["width"].toInt(), video["height"].toInt());
    const bool dimsOk = outDims == p.dimensions;
    const auto outCodec = str(video, "codec_name");
    const bool codecOk = outCodec == p.codec;
    const bool valid = out.ok() && containerOk && tracksOk && dimsOk && codecOk && durationOk;
    QString detail;
    if (valid) {
        detail = QString("MP4 可读 · %1 %2×%3 · %4 音频 / %5 字幕 · 时长 %6s").arg(p.codec.toUpper())
            .arg(p.dimensions.width()).arg(p.dimensions.height()).arg(p.audio.size()).arg(p.subtitles.size()).arg(out.duration, 0, 'f', 2);
    } else if (!out.ok()) {
        detail = "无法读取输出视频：" + out.error;
    } else {
        QStringList reasons;
        if (!containerOk) reasons << QString("容器不符（实际 %1，期望 mp4）").arg(str(out.format, "format_name"));
        if (!tracksOk)
            reasons << QString("轨道数不符（实际 %1 视频/%2 音频/%3 字幕，期望 1/%4/%5）")
                .arg(out.tracksOf("video").size()).arg(out.tracksOf("audio").size()).arg(out.tracksOf("subtitle").size())
                .arg(p.audio.size()).arg(p.subtitles.size());
        if (!dimsOk)
            reasons << QString("分辨率不符（实际 %1×%2，期望 %3×%4）")
                .arg(outDims.width()).arg(outDims.height()).arg(p.dimensions.width()).arg(p.dimensions.height());
        if (!codecOk) reasons << QString("编码不符（实际 %1，期望 %2）").arg(outCodec, p.codec);
        if (!durationOk) {
            const QString exp = (inVideoDuration > 0 && std::abs(inVideoDuration - in.duration) > 0.05)
                ? QString("%1s（视频轨 %2s）").arg(in.duration, 0, 'f', 2).arg(inVideoDuration, 0, 'f', 2)
                : QString("%1s").arg(in.duration, 0, 'f', 2);
            reasons << QString("时长不符（实际 %1s，期望 %2）").arg(out.duration, 0, 'f', 2).arg(exp);
        }
        detail = "输出与压缩计划不符：" + reasons.join("；");
    }
    r.checks << Finding{"快速检查", detail, valid ? Verdict::Pass : Verdict::Fail};
    r.fullValidationPassed = r.mediaValid(); r.sourceCfr = true;
    if (p.phoneLevel) r.phoneSpecPassed = r.mediaValid();
    r.saving = in.bytes > 0 ? double(in.bytes - r.outputBytes) / in.bytes : 0;
    r.sizePass = p.settings.minimumPercent > 0
        ? (r.saving + 1e-12 >= p.settings.minimumPercent / 100.0)
        : (!p.settings.skipIfLarger || r.outputBytes < in.bytes);
    r.checks << Finding{"节省门槛", QString("%1 B → %2 B（节省 %3%）").arg(in.bytes).arg(r.outputBytes).arg(r.saving * 100, 0, 'f', 2),
                        r.sizePass ? Verdict::Pass : Verdict::Note};
    for (const auto &msg : p.notes) r.checks << Finding{"计划说明", msg, Verdict::Note};
    return r;
}

Result Engine::encode(const Info &in, const Plan &p, std::optional<Clip> clip, Cancel &cancel, Update update,
                      std::function<void()> beforeValidation, const QString &dataDirectory) const {
    Result result;
    result.clip = clip;
    auto stop = [&](QString why) {
        result.error = std::move(why); result.path.clear(); result.owned.reset(); result.report.cancelled = cancel;
        return result;
    };
    if (!p.valid()) return stop(p.error.isEmpty() ? "计划不可用" : p.error);
    if (auto issue = tools.launchIssue(); !issue.isEmpty()) return stop(std::move(issue));
    const auto &data = dataDirectory.isEmpty() ? tools.workspace : dataDirectory;
    if (!QFileInfo(data).isDir()) return stop("媒体任务数据目录不可用：" + winPath(data));
    const auto inventory = isCpu(p.encoder) && !p.settings.cudaDecode ? QList<Adapter>{} : videoAdapters();
    const auto findAdapter = [&](const QString &id, AdapterKind kind) -> const Adapter * {
        for (const auto &a : inventory) if (!id.isEmpty() && a.id == id && a.kind == kind) return &a;
        for (const auto &a : inventory) if (a.kind == kind) return &a;
        return nullptr;
    };
    const auto *adapter = isCpu(p.encoder) ? nullptr : findAdapter(p.encodeAdapter, adapterKind(p.encoder));
    const auto *decoder = p.settings.cudaDecode ? findAdapter(p.cudaDecodeAdapter, AdapterKind::Nvidia) : nullptr;
    if (clip && (clip->start < 0 || clip->length < 0.2 || clip->length > 30 || clip->start + clip->length > in.duration + 1e-5))
        return stop("试压范围须在源内，时长 0.2–30 秒");
    result.owned = std::make_shared<QTemporaryDir>(QDir(data).filePath("media-job-XXXXXX"));
    if (!result.owned->isValid()) return stop("无法创建媒体工作目录");
    const auto dir = result.owned->path(), path = result.owned->filePath(clip ? "trial.mp4" : "video.mp4");
    const double duration = clip ? clip->length : in.duration;
    const qint64 estimate = p.settings.videoKbps
        ? qint64(duration * (p.settings.videoKbps + p.settings.audioKbps * p.audio.size()) * 125 * 1.1)
        : qint64(in.bytes * (duration / in.duration));
    if (freeBytes(dir) < FreeReserve + qMax<qint64>(estimate, 0)) return stop("工作卷空间不足或不可读取");

    const auto vid = in.video();
    const int outDepth = p.outputPixelFormat == "yuv420p10le" ? 10 : 8;
    const bool fullRange = str(vid, "color_range") == "pc" || str(vid, "pix_fmt") == "yuvj420p";
    const bool rgbInput = isRgbPixelFormat(str(vid, "pix_fmt")) || str(vid, "color_space") == "gbr" || str(vid, "color_space") == "rgb";
    const bool needScale = fullRange || rgbInput || p.dimensions.width() != vid["width"].toInt() || p.dimensions.height() != vid["height"].toInt();

    auto buildArgs = [&](bool useCuda, bool overwrite) {
        QStringList args{"-hide_banner", "-v", "error", "-nostdin", (clip || overwrite) ? "-y" : "-n",
                         "-progress", "pipe:1", "-stats_period", "0.25", "-nostats", "-noautorotate"};
        args << hardwareInput(p.encoder, adapter);
        if (useCuda && decoder)
            args << "-hwaccel" << "cuda" << "-hwaccel_output_format" << "cuda" << "-hwaccel_device" << QString::number(decoder->deviceIndex);
        else args << "-hwaccel" << "none";
        if (clip) args << "-ss" << number(clip->start);
        args << localInput() << "-i" << in.path;
        if (clip) args << "-t" << number(clip->length);
        args << "-map" << "0:" + QString::number(p.videoIndex);
        for (const auto &t : p.audio) args << "-map" << "0:" + QString::number(t.index);
        if (!clip) for (const auto &t : p.subtitles) args << "-map" << "0:" + QString::number(t.index);
        const bool mapChapters = p.settings.metadata && !clip &&
            std::any_of(in.chapters.cbegin(), in.chapters.cend(), [](const QJsonValue &e) { return e.toObject()["tags"].toObject().contains("title"); });
        args << "-map_metadata" << (p.settings.metadata ? "0" : "-1") << "-map_chapters" << (mapChapters ? "0" : "-1");
        if (!p.settings.metadata) args << "-map_metadata:s" << "-1";
        if (p.settings.metadata) {
            const auto date = str(in.format["tags"].toObject(), "creation_time");
            if (uniqueValue(date) != date) args << "-metadata" << "creation_time=" + uniqueValue(date);
        }

        QStringList filters;
        if (useCuda && decoder) filters << (bitDepth(str(vid, "pix_fmt")) >= 10 ? "hwdownload,format=p010le" : "hwdownload,format=nv12");
        if (p.deinterlace) filters << "yadif=mode=0:parity=-1:deint=1";
        if (needScale) {
            QString sc = QString("scale=%1:%2:flags=lanczos").arg(p.dimensions.width()).arg(p.dimensions.height());
            if (fullRange) sc += ":in_range=full:out_range=full";
            if (rgbInput) sc += ":out_color_matrix=bt709";
            filters << sc << "setsar=sar=" + p.sar + ":max=65535";
        }
        const double srcRate = sourceFrameRate(vid);
        const bool useCfrCap = (p.phoneLevel != 0 && p.peakFps > 0) ||
                               (p.peakFps > 0 && srcRate > p.peakFps + 0.5);
        if (p.peakFps && !useCfrCap) filters << peakSelectFilter(p.peakFps);
        filters << uploadFilters(p.encoder, outDepth);
        if (!filters.isEmpty()) args << "-vf" << filters.join(',');
        if (useCfrCap) args << "-fps_mode" << "cfr" << "-fpsmax" << QString::number(p.peakFps);
        else args << "-fps_mode" << "passthrough" << "-enc_time_base:v:0" << "demux";
        args << rateOptions(p, adapter);
        for (const auto &[k, opt] : {QPair{"color_range", "-color_range"}, QPair{"color_space", "-colorspace"},
                                     QPair{"color_primaries", "-color_primaries"}, QPair{"color_transfer", "-color_trc"},
                                     QPair{"chroma_location", "-chroma_sample_location"}}) {
            if (rgbInput && QLatin1String(k) == "color_space") {
                args << opt << "bt709";
                continue;
            }
            if (const auto v = str(vid, k); validColorTag(QLatin1String(k), v)) args << opt << v;
        }

        auto appendTags = [&](const TrackPlan &t, const QString &spec, const QString &n) {
            const auto s = streamAt(in, t.index);
            if (const auto lang = cleanLang(s); !lang.isEmpty()) args << "-metadata:s:" + spec + ":" + n << "language=" + lang;
            QStringList flags;
            for (const auto &f : dispositionKeys) if (s["disposition"].toObject()[f].toInt()) flags << f;
            args << "-disposition:" + spec + ":" + n << (flags.isEmpty() ? "0" : flags.join('+'));
        };
        for (qsizetype i = 0; i < p.audio.size(); ++i) {
            const auto &t = p.audio[i]; const auto n = QString::number(i);
            const bool encodeAac = !t.copy || clip;
            args << "-c:a:" + n << (encodeAac ? "aac" : "copy");
            if (encodeAac) args << "-b:a:" + n << QString::number(p.settings.audioKbps) + "k";
            if (t.sampleRate) {
                args << "-profile:a:" + n << "aac_low" << "-ar:a:" + n << QString::number(t.sampleRate)
                     << "-ac:a:" + n << QString::number(t.channels);
            } else if (encodeAac) {
                const auto s = streamAt(in, t.index);
                const int ch = s["channels"].toInt();
                const auto layout = str(s, "channel_layout");
                static const QStringList safeLayouts{"mono", "stereo", "3.0", "4.0", "5.0", "5.1", "5.1(side)", "7.1"};
                if (ch <= 0 || ch > 8 || layout.isEmpty() || layout == "unknown" || !safeLayouts.contains(layout))
                    args << "-ac:a:" + n << QString::number(ch == 1 ? 1 : 2);
            }
            appendTags(t, "a", n);
        }
        if (!clip) for (qsizetype i = 0; i < p.subtitles.size(); ++i) {
            const auto &t = p.subtitles[i]; const auto n = QString::number(i);
            args << "-c:s:" + n << (t.copy ? "copy" : "mov_text");
            appendTags(t, "s", n);
        }
        args << "-write_tmcd" << "0" << "-tag:v" << tagName(p.codec)
             << "-movflags" << (p.settings.metadata ? "+faststart+use_metadata_tags" : "+faststart") << "-f" << "mp4" << path;
        return args;
    };

    Progress progress{"正在编码", p.encoder, 0, duration, 0, -1};
    if (update) update(progress);
    QElapsedTimer timer; timer.start();
    auto runOnce = [&](bool useCuda, bool overwrite) {
        Lines lines; bool ended = false;
        const auto r = detail::run(tools, tools.ffmpeg, buildArgs(useCuda, overwrite), cancel, [&](const QByteArray &chunk) {
            return lines.feed(chunk, [&](const QByteArray &line) {
                if (line.startsWith("out_time_us=")) { bool ok = false; if (const auto us = line.mid(12).toLongLong(&ok); ok) progress.elapsed = qBound(0.0, us / 1e6, duration); }
                else if (line.startsWith("speed=") && line.endsWith('x')) progress.speed = line.mid(6, line.size() - 7).toDouble();
                else if (line.startsWith("total_size=")) { bool ok = false; if (const auto sz = line.mid(11).toLongLong(&ok); ok) progress.bytes = sz; }
                else if (line.startsWith("progress=")) { ended = line == "progress=end"; if (update) update(progress); }
                return true;
            });
        }, [&] { return freeBytes(dir) < FreeReserve ? QString("工作卷剩余空间低于 256 MiB，已停止") : QString(); }, {}, {.watchIo = true});
        return std::pair{r, r.normal && lines.complete() && ended && QFileInfo(path).size() > 0};
    };

    const bool wantCuda = p.settings.cudaDecode && decoder != nullptr;
    auto [r, ok] = runOnce(wantCuda, false);
    if (!ok && wantCuda && !cancel && freeBytes(dir) >= FreeReserve) {
        QFile::remove(path);
        progress = Progress{"正在编码", p.encoder, 0, duration, 0, -1};
        if (update) update(progress);
        timer.restart();
        std::tie(r, ok) = runOnce(false, true);
    }
    if (!ok)
        return stop("编码未完成：" + r.message());

    result.encoderSpeed = progress.speed;
    const auto encodeMs = timer.elapsed();
    if (clip) {
        bool hasOrigin = false;
        const auto rawOrigin = str(in.format, "start_time").toDouble(&hasOrigin);
        const double origin = (hasOrigin && std::isfinite(rawOrigin)) ? rawOrigin : 0.0;
        result.trialSourceVideoBytes = trialTrackBytes(tools, in.path, QString::number(p.videoIndex), origin + clip->start, clip->length, cancel);
        if (!cancel) result.trialOutputVideoBytes = trialTrackBytes(tools, path, "V:0", 0, clip->length, cancel);
        if (cancel) return stop("已取消");
        result.path = path; return result;
    }
    if (p.settings.metadata && p.keepFileModificationTime) {
        QFile f(path); if (f.open(QIODevice::ReadWrite)) f.setFileTime(in.modified, QFileDevice::FileModificationTime);
    }
    if (beforeValidation) beforeValidation();
    if (cancel) return stop("已取消");
    timer.restart();
    result.report = validate(in, p, path, cancel, std::move(update));
    result.report.encodeMs = encodeMs; result.report.validationMs = timer.elapsed();
    if (cancel) return stop("已取消");
    result.path = path;
    return result;
}

QByteArray Engine::still(const QString &path, const QString &, double second, Cancel &cancel, QString &error,
                         bool originalPixels, QSize maxSize, int videoIndex) const {
    const QSize bound = maxSize.width() > 0 && maxSize.height() > 0 ? maxSize : QSize(960, 960);
    const QString filter = originalPixels
        ? QString("scale=max(1\\,trunc(iw*max(1\\,if(gt(sar\\,0)\\,sar\\,1)))):max(1\\,trunc(ih/min(1\\,if(gt(sar\\,0)\\,sar\\,1)))),setsar=1,crop=min(iw\\,%1):min(ih\\,%2)").arg(bound.width()).arg(bound.height())
        : QString("scale=%1:%2:force_original_aspect_ratio=decrease:reset_sar=1").arg(bound.width()).arg(bound.height());
    const QString mapSpec = videoIndex >= 0 ? QString("0:%1").arg(videoIndex) : QStringLiteral("0:V:0");
    auto runStill = [&](const QStringList &seekArgs) {
        QStringList args{"-hide_banner", "-v", "error", "-nostdin"};
        args << seekArgs << localInput()
             << "-i" << path << "-map" << mapSpec << "-frames:v" << "1" << "-an"
             << "-vf" << filter << "-c:v" << "bmp" << "-f" << "image2pipe" << "pipe:1";
        return detail::run(tools, tools.ffmpeg, args, cancel, {}, {}, {}, {.watchIo = true});
    };
    const double target = std::isfinite(second) && second > 0 ? second : 0.0;
    auto r = runStill(target > 0 ? QStringList{"-ss", number(target)} : QStringList{});
    if ((!r.normal || r.out.isEmpty()) && target > 0 && !cancel) r = runStill({"-sseof", "-1"});
    if ((!r.normal || r.out.isEmpty()) && target > 0 && !cancel) r = runStill({});
    if (!r.normal || r.out.isEmpty()) { error = "未取得该位置的画面：" + r.message(); return {}; }
    return r.out;
}
} // namespace phoneshrink::media
