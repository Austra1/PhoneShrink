#include "media/media.h"
#include "core_video_fixtures.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

using namespace phoneshrink::media;
namespace {
void require(bool yes, const QString &message) {
    if (!yes) throw std::runtime_error(message.toStdString());
}
void verified(const Result &r, const QString &label) {
    require(r.finished() && r.report.mediaValid() && r.report.fullValidationPassed && r.report.quickCheck,
            label + ": " + r.error + "\n" + QString::fromUtf8(QJsonDocument(r.report.toJson()).toJson()));
}
Info syntheticInfo(int w, int h, const QString &sar = "1:1", const QString &fps = "30/1") {
    Info in;
    in.path = "synthetic.mp4";
    in.bytes = 10 * 1024 * 1024;
    in.duration = 10.0;
    in.format = QJsonObject{{"format_name", "mov,mp4,m4a,3gp,3g2,mj2"}, {"duration", "10.0"}};
    in.streams << QJsonObject{
        {"index", 0}, {"codec_type", "video"}, {"codec_name", "h264"},
        {"width", w}, {"height", h}, {"pix_fmt", "yuv420p"},
        {"sample_aspect_ratio", sar}, {"avg_frame_rate", fps}, {"r_frame_rate", fps},
    };
    return in;
}

void quickPhoneGeometry(const Tools &tools) {
    Engine engine(tools);
    const Capabilities cpu{{"libx264", "CPU", {}, true, false}};
    // 1. FrameBox scaling & SAR preservation across landscape, portrait, and anamorphic inputs.
    Settings base;
    base.player = Player::Compatible;
    base.phone = Phone::Limit;
    base.encoder = "libx264";
    base.audio = Audio::None;
    {
        auto s = withQuickPreset(base, PresetBalanced); // 1080p, 30 fps
        const auto p = engine.makePlan(syntheticInfo(3840, 2160, "1:1", "60/1"), s, cpu);
        require(p.valid() && p.dimensions == QSize(1920, 1080) && p.peakFps == 30 && p.phoneLevel == 40,
                "4K60 -> 1080p30 phone level 4.0: " + p.error);
    }
    {
        auto s = withQuickPreset(base, PresetCompact); // 720p, 30 fps
        const auto p = engine.makePlan(syntheticInfo(1080, 1920, "1:1", "30/1"), s, cpu);
        require(p.valid() && p.dimensions == QSize(720, 1280) && p.phoneLevel == 31,
                "portrait 1080x1920 -> 720x1280 level 3.1: " + p.error);
    }
    {
        auto s = base; s.frameBox = 720; s.peakFps = 30;
        const auto p = engine.makePlan(syntheticInfo(1440, 1080, "4:3", "25/1"), s, cpu);
        require(p.valid() && p.dimensions.width() <= 1280 && p.dimensions.height() <= 720 &&
                p.dimensions.width() % 2 == 0 && p.dimensions.height() % 2 == 0,
                "anamorphic SAR scaled cleanly: " + p.error);
    }
    // 2. Phone::Ask blocks >1080p or >30fps; Phone::Preserve allows it.
    {
        auto s = base; s.phone = Phone::Ask; s.frameBox = 0; s.peakFps = 0;
        require(!engine.makePlan(syntheticInfo(3840, 2160, "1:1", "60/1"), s, cpu).valid(),
                "Phone::Ask requires explicit choice for 4K60");
        s.phone = Phone::Preserve;
        const auto p = engine.makePlan(syntheticInfo(3840, 2160, "1:1", "60/1"), s, cpu);
        require(p.valid() && p.dimensions == QSize(3840, 2160) && p.phoneLevel == 0,
                "Phone::Preserve keeps 4K60 without level cap");
    }
    // 2b. F-P0-17: 24/25fps compatible mode never deadlocks or upsamples to 30fps; Android r_frame_rate=90000/1 does not false-positive.
    {
        auto s = base; s.phone = Phone::Ask; s.frameBox = 1080; s.peakFps = 24;
        const auto p24 = engine.makePlan(syntheticInfo(1920, 1080, "1:1", "60/1"), s, cpu);
        require(p24.valid() && p24.peakFps == 24 && p24.phoneLevel == 40,
                "F-P0-17: 24fps peakFps in Compatible Phone::Ask does not deadlock or force 30fps: " + p24.error);
        s.peakFps = 25;
        const auto p25 = engine.makePlan(syntheticInfo(1920, 1080, "1:1", "60/1"), s, cpu);
        require(p25.valid() && p25.peakFps == 25 && p25.phoneLevel == 40,
                "F-P0-17: 25fps peakFps in Compatible Phone::Ask does not deadlock or force 30fps: " + p25.error);
        s.peakFps = 0;
        const auto p24Native = engine.makePlan(syntheticInfo(1920, 1080, "1:1", "24/1"), s, cpu);
        require(p24Native.valid() && p24Native.peakFps == 0 && p24Native.phoneLevel == 40,
                "F-P0-17: 24fps native source in Compatible Phone::Ask succeeds without forcing 30fps: " + p24Native.error);

        auto androidVfr = syntheticInfo(1920, 1080, "1:1", "30000/1001");
        androidVfr.streams[0]["r_frame_rate"] = "90000/1";
        const auto pAndroid = engine.makePlan(androidVfr, s, cpu);
        require(pAndroid.valid() && pAndroid.peakFps == 0 && pAndroid.phoneLevel == 40,
                "F-P0-17: Android avg_frame_rate=30000/1001 with r_frame_rate=90000/1 does not false-trigger >30fps conflict: " + pAndroid.error);

        auto jitter30 = syntheticInfo(1920, 1080, "1:1", "3002/100");
        jitter30.streams[0]["r_frame_rate"] = "90000/1";
        const auto pJitter = engine.makePlan(jitter30, s, cpu);
        require(pJitter.valid() && pJitter.peakFps == 0 && pJitter.phoneLevel == 40,
                "F-P0-17: 30.02fps phone jitter does not false-trigger >30fps conflict: " + pJitter.error);
    }
    // 3. Settings::fromJson clamps out-of-range fields and migrates legacy fields (quality/shortEdge/fps).
    const QJsonObject legacy{{"version", 1}, {"player", 99}, {"quality", 0}, {"shortEdge", 720}, {"fps", 30}, {"audioKbps", 9999}};
    const auto migrated = Settings::fromJson(legacy);
    require(migrated && migrated->player == Player::Compatible && migrated->qualityLevel == PresetHigh &&
            migrated->frameBox == 720 && migrated->peakFps == 30 && migrated->audioKbps == 512 &&
            migrated->skipIfLarger, "legacy JSON migrated and clamped cleanly");
    require(quickPreset(withQuickPreset(base, PresetHigh)) == PresetHigh &&
            quickPreset(withQuickPreset(base, PresetBalanced)) == PresetBalanced &&
            quickPreset(withQuickPreset(base, PresetCompact)) == PresetCompact, "quickPreset round-trips");
}

void compatibility(const Tools &tools) {
    const auto path = phoneshrink::tests::compatibleSdrFixture(tools, tools.workspace + "/samples");
    Engine engine(tools);
    Cancel cancel = false;
    const Capabilities cpu{{"libx264", "CPU", {}, true, false}};
    const auto in = engine.inspect(path, cancel);
    require(in.ok() && in.video()["pix_fmt"] == "yuv422p10le" && in.tracksOf("subtitle").size() == 2 &&
            in.tracksOf("audio").front()["channels"].toInt() == 6, in.error + " wrong fixture input");

    // 10-bit 4:2:2 is automatically converted to 8-bit 4:2:0 on x264 without hostile rejection.
    Settings s;
    s.encoder = "libx264"; s.player = Player::Local; s.qualityLevel = PresetCompact;
    const auto autoPlan = engine.makePlan(in, s, cpu);
    require(autoPlan.valid() && autoPlan.outputPixelFormat == "yuv420p", "auto 4:2:2 10-bit plan: " + autoPlan.error);

    s.stereoAac = s.sdr4208 = true; s.omitSubtitles = {3};
    require(Settings::fromJson(s.toJson())->toJson() == s.toJson(), "compatibility choices round trip");
    const auto plan = engine.makePlan(in, s, cpu);
    require(plan.valid() && plan.audio.front().channels == 2 &&
            plan.subtitles.size() == 1 && plan.subtitles.front().index == 2, plan.error);
    const auto pc = engine.encode(in, plan, {}, cancel);
    verified(pc, "keep one subtitle");
    require(pc.report.sizePass, "keep one subtitle sizePass");

    s.omitSubtitles = {2, 3};
    const auto mobilePlan = engine.makePlan(in, s, cpu);
    require(mobilePlan.valid() && mobilePlan.subtitles.isEmpty(), mobilePlan.error);
    const auto mobile = engine.encode(in, mobilePlan, {}, cancel);
    verified(mobile, "without subtitles");
    const auto seen = engine.inspect(mobile.path, cancel);
    require(seen.ok() && seen.video()["pix_fmt"] == "yuv420p" &&
            seen.tracksOf("audio").front()["codec_name"] == "aac" &&
            seen.tracksOf("audio").front()["channels"].toInt() == 2 &&
            seen.tracksOf("subtitle").isEmpty(), "actual mobile video attributes");

    // HDR10 and interlaced inputs are accepted cleanly (auto-yadif for interlaced, base layer / 8-bit fallback for HDR).
    auto hdr = in;
    for (auto &track : hdr.streams) if (track["codec_type"] == "video") track["color_transfer"] = "smpte2084";
    require(engine.makePlan(hdr, s, cpu).valid(), "HDR10 input accepted cleanly");
    auto interlaced = in;
    for (auto &track : interlaced.streams) if (track["codec_type"] == "video") track["field_order"] = "tt";
    const auto ip = engine.makePlan(interlaced, s, cpu);
    require(ip.valid() && ip.deinterlace, "interlaced input auto-enables deinterlace");
}

void s04Matrix(const Tools &tools) {
    Engine engine(tools);
    Cancel cancel = false;
    // Verify QSV and AMF are first-class citizens ahead of libx264 in recommendedEncoder().
    const Capabilities qsvOnly{{"hevc_qsv", "Intel", {}, true, false, "dxgi:1"}, {"h264_qsv", "Intel", {}, true, false, "dxgi:1"}, {"libx264", "CPU", {}, true, false}};
    require(recommendedEncoder(Player::Modern, qsvOnly) == "hevc_qsv", "QSV HEVC preferred for Modern");
    require(recommendedEncoder(Player::Compatible, qsvOnly) == "h264_qsv", "QSV H.264 preferred for Compatible");
    const Capabilities amfOnly{{"hevc_amf", "AMD", {}, true, false, "dxgi:2"}, {"h264_amf", "AMD", {}, true, false, "dxgi:2"}, {"libx264", "CPU", {}, true, false}};
    require(recommendedEncoder(Player::Modern, amfOnly) == "hevc_amf", "AMF HEVC preferred for Modern");
    require(recommendedEncoder(Player::Compatible, amfOnly) == "h264_amf", "AMF H.264 preferred for Compatible");
    const Capabilities nvAndQsv{{"hevc_nvenc", "NV", {}, true, true, "dxgi:0"}, {"hevc_qsv", "Intel", {}, true, false, "dxgi:1"}, {"libx264", "CPU", {}, true, false}};
    require(recommendedEncoder(Player::Modern, nvAndQsv) == "hevc_nvenc", "NVENC preferred when available");

    // End-to-end phone compatible encode matrix with real libx264 + Validation::Quick.
    const auto clip = tools.workspace + "/matrix-src.mp4";
    phoneshrink::tests::fixtureCommand(tools, tools.ffmpeg, {"-hide_banner", "-v", "error", "-nostdin", "-n",
        "-f", "lavfi", "-i", "testsrc2=s=640x360:r=25:d=3",
        "-f", "lavfi", "-i", "sine=f=440:r=48000:d=3",
        "-c:v", "libx264", "-preset", "ultrafast", "-crf", "5", "-pix_fmt", "yuv420p",
        "-c:a", "aac", "-b:a", "96k", clip});
    const auto in = engine.inspect(clip, cancel);
    const Capabilities cpu{{"libx264", "CPU", {}, true, false}};
    Settings s;
    s.player = Player::Compatible; s.phone = Phone::Limit; s.encoder = "libx264"; s.qualityLevel = PresetBalanced;
    const auto plan = engine.makePlan(in, s, cpu);
    require(plan.valid() && plan.phoneLevel == 31, "matrix phone plan: " + plan.error);
    const auto res = engine.encode(in, plan, {}, cancel);
    verified(res, "matrix phone encode");
    require(res.report.phoneSpecPassed && *res.report.phoneSpecPassed && res.report.sizePass, "phoneSpecPassed & sizePass");
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    try {
        const auto args = app.arguments();
        require(args.size() >= 4, "usage: quick_phone_checks out ffmpeg ffprobe [mode]");
        Tools tools;
        tools.root = args[1];
        tools.workRoot = args[1] + "/work";
        tools.workspace = tools.workRoot + "/runtime";
        tools.ffmpeg = args[2];
        tools.ffprobe = args[3];
        for (const auto &d : {tools.workspace, tools.workRoot + "/home", tools.workRoot + "/tmp"})
            require(QDir().mkpath(d), "create work dir");
        const QString mode = args.size() >= 5 ? args[4] : "quick-phone";
        if (mode == "quick-phone") quickPhoneGeometry(tools);
        else if (mode == "compatibility") compatibility(tools);
        else if (mode == "s04-matrix") s04Matrix(tools);
        else require(false, "unknown mode: " + mode);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
