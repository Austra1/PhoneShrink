#include "media/adapters.h"
#include "media/process_run.h"
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QStringDecoder>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

using namespace phoneshrink::media;

namespace phoneshrink::media {
QList<Adapter> videoAdapters() {
    return {
        {AdapterKind::Nvidia, "dxgi:0000000000000001", "GPU 0", 0, 0},
        {AdapterKind::Nvidia, "dxgi:0000000000000002", "GPU 1", 1, 1},
        {AdapterKind::Amd, "dxgi:0000000000000003", "AMD GPU", 2, 0},
        {AdapterKind::Intel, "dxgi:0000000000000004", "Intel GPU", 3, 0},
    };
}
}

namespace {
void check(bool pass, const QString &reason) {
    if (!pass) throw std::runtime_error(reason.toStdString());
}
QByteArray readFile(const QString &path) {
    QFile f(path);
    check(f.open(QIODevice::ReadOnly), "read fixture: " + path);
    return f.readAll();
}
void writeFile(const QString &path, const QByteArray &data) {
    QFile f(path);
    check(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(data) == data.size(), "write fixture: " + path);
}
QStringList readUtf16Lines(const QString &path) {
    QStringDecoder dec(QStringDecoder::Utf16LE);
    return QString(dec(readFile(path))).remove('\r').split('\n', Qt::SkipEmptyParts);
}
void valid(const Result &r, const QString &label) {
    if (!r.finished() || !r.report.mediaValid()) {
        for (const auto &f : r.report.checks)
            std::fprintf(stderr, "%d %s: %s\n", int(f.verdict), qPrintable(f.name), qPrintable(f.detail));
        check(false, label + ": " + r.error + " " + r.report.error);
    }
}
Settings cpu() {
    Settings s;
    s.player = Player::Local;
    s.encoder = "libx264";
    s.audio = Audio::None;
    return s;
}
struct Fixture {
    Tools tools = Tools::locate();
    Cancel cancel = false;
    const Capabilities caps{{"libx264", "CPU", {}, true, false}};
    explicit Fixture(const QString &root) {
        tools.root = root;
        tools.workRoot = root + "/work";
        tools.workspace = tools.workRoot + "/runtime";
        for (const auto &d : {tools.workspace, tools.workRoot + "/home", tools.workRoot + "/tmp"})
            check(QDir().mkpath(d), "create isolated runtime");
    }
    QString file(const QString &name) const { return tools.root + "/" + name; }
    QByteArray command(const QString &program, const QStringList &args) const {
        QProcess p;
        p.setWorkingDirectory(tools.root);
        p.setProcessEnvironment(tools.environment());
        p.start(program, args);
        const bool ok = p.waitForFinished(30000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
        check(ok, args.join(' ') + ": " + QString::fromUtf8(p.readAllStandardError()));
        return p.readAllStandardOutput();
    }
    void ff(const QStringList &args) const {
        command(tools.ffmpeg, QStringList{"-hide_banner", "-v", "error", "-nostdin", "-n"} + args);
    }
    Info inspect(const QString &name) {
        const auto info = Engine(tools).inspect(file(name), cancel);
        check(info.ok(), name + ": " + info.error);
        return info;
    }
    Result encode(const Info &info, const Settings &s) {
        const auto plan = Engine(tools).makePlan(info, s, caps);
        check(plan.valid(), "plan failed: " + plan.error);
        return Engine(tools).encode(info, plan, {}, cancel);
    }
};

void checkIo(Fixture &f, const QString &fake) {
    const auto active = detail::run(f.tools, fake, {"active"}, f.cancel, {}, {}, {}, {.timeoutMs = 0, .watchIo = true, .idleMs = 700});
    check(active.normal, "active I/O process must stay alive under watchIo: " + active.message());
    const auto idle = detail::run(f.tools, fake, {"idle"}, f.cancel, {}, {}, {}, {.timeoutMs = 0, .watchIo = true, .idleMs = 400});
    check(!idle.normal && idle.failure.contains("无响应"), "idle process must time out: " + idle.message());
    const auto stall = detail::run(f.tools, fake, {"stall"}, f.cancel, {}, {}, {}, {.timeoutMs = 0, .watchIo = true, .idleMs = 450});
    check(!stall.normal && stall.failure.contains("无响应"), "stalled process must time out: " + stall.message());
    QElapsedTimer t;
    t.start();
    const auto guarded = detail::run(f.tools, fake, {"idle"}, f.cancel, {}, [] { return QString("guard-stop"); }, {}, {.timeoutMs = 0, .watchIo = false, .idleMs = 5000});
    check(!guarded.normal && guarded.failure == "guard-stop" && t.elapsed() < 1200,
          "fast 150ms guard must stop quickly: " + guarded.message());
}

void checkCudaAndHwArgs(Fixture &f, const QString &fake) {
    f.ff({"-f", "lavfi", "-i", "testsrc2=s=256x144:r=25:d=0.6", "-c:v", "libx264", "-pix_fmt", "yuv420p", f.file("in.mp4")});
    const auto in = f.inspect("in.mp4");
    const Capabilities hwCaps{
        {"hevc_nvenc", "GPU 0", {}, true, true, "dxgi:0000000000000001", true, false},
        {"hevc_nvenc", "GPU 1", {}, true, true, "dxgi:0000000000000002", true, false},
        {"h264_nvenc", "GPU 1", {}, true, true, "dxgi:0000000000000002", false, false},
        {"hevc_amf", "AMD GPU", {}, true, false, "dxgi:0000000000000003", true, true},
        {"h264_amf", "AMD GPU", {}, true, false, "dxgi:0000000000000003", false, true},
        {"hevc_qsv", "Intel GPU", {}, true, false, "dxgi:0000000000000004", true, false},
        {"h264_qsv", "Intel GPU", {}, true, false, "dxgi:0000000000000004", false, false},
        {"libx264", "CPU", {}, true, false},
        {"libx265", "CPU", {}, true, false, {}, true, false},
    };
    auto captureCalls = [&](const Info &src, const Settings &s, const Capabilities *overrideCaps = nullptr) {
        QFile::remove(f.tools.workspace + "/encoder-args.txt");
        QFile::remove(f.tools.workspace + "/encoder-args-history.txt");
        auto ft = f.tools;
        ft.ffmpeg = fake;
        const auto &useCaps = overrideCaps ? *overrideCaps : hwCaps;
        const auto plan = Engine(ft).makePlan(src, s, useCaps);
        check(plan.valid(), "hw plan failed: " + plan.error);
        Engine(ft).encode(src, plan, {}, f.cancel);
        const auto lines = readUtf16Lines(f.tools.workspace + "/encoder-args-history.txt");
        QList<QStringList> calls;
        for (const auto &line : lines) {
            if (line == "---CALL---") calls.append(QStringList{});
            else if (!calls.isEmpty()) calls.last().append(line);
        }
        check(!calls.isEmpty(), "fake ffmpeg captured at least one call");
        return calls;
    };
    auto captureArgs = [&](const Settings &s, const Info *overrideIn = nullptr, const Capabilities *overrideCaps = nullptr) {
        return captureCalls(overrideIn ? *overrideIn : in, s, overrideCaps).first();
    };
    auto optionVal = [](const QStringList &args, const QString &flag) -> QString {
        const auto idx = args.indexOf(flag);
        return idx >= 0 && idx + 1 < args.size() ? args.at(idx + 1) : QString{};
    };
    {
        // P1-7: CUDA decode binds to GPU 1 on first call and auto-falls back to software decode (-hwaccel none) on failure.
        Settings s; s.player = Player::Modern; s.encoder = "hevc_nvenc"; s.adapter = "dxgi:0000000000000002"; s.cudaDecode = true;
        const auto calls = captureCalls(in, s);
        check(calls.size() == 2, "CUDA failure must trigger exactly one software-decode fallback retry");
        check(optionVal(calls[0], "-gpu") == "1" && optionVal(calls[0], "-hwaccel") == "cuda" &&
              optionVal(calls[0], "-hwaccel_device") == "1", "NVENC CUDA decode binds to GPU 1");
        check(optionVal(calls[1], "-gpu") == "1" && optionVal(calls[1], "-hwaccel") == "none" &&
              !optionVal(calls[1], "-vf").contains("hwdownload"), "CUDA fallback retries with software decode");
    }
    {
        // P0-14: QSV with preset maxVideoKbps passes -global_quality >= 1 AND 0 < -b:v < -maxrate:v to activate QVBR (not CBR or CQP 26).
        Settings s; s.player = Player::Modern; s.encoder = "hevc_qsv"; s.adapter = "dxgi:0000000000000004";
        const auto args = captureArgs(s);
        const int bv = optionVal(args, "-b:v").chopped(1).toInt();
        const int mr = optionVal(args, "-maxrate:v").chopped(1).toInt();
        check(args.contains("d3d11va=ps_d3d:3") && args.contains("qsv=ps_qsv@ps_d3d") &&
              optionVal(args, "-vf").contains("format=nv12,hwupload=extra_hw_frames=32") &&
              optionVal(args, "-global_quality").toInt() >= 1 && bv > 0 && mr > bv,
              "QSV with maxrate passes -global_quality >= 1, hwupload=extra_hw_frames=32, and 0 < -b:v < -maxrate:v for QVBR");
        // Without maxVideoKbps (manual qualityValue=0 -> clamped to 1), QSV omits -b:v and -maxrate:v for ICQ.
        s.qualityValue = 0;
        const auto icqArgs = captureArgs(s);
        check(optionVal(icqArgs, "-global_quality") == "1" && !icqArgs.contains("-b:v") && !icqArgs.contains("-maxrate:v"),
              "QSV qualityValue=0 clamps to 1 and uses ICQ when no maxrate is set");
    }
    {
        // F-P0-14: AMF 8-bit with supportsQvbr=true uses -rc qvbr -preanalysis 1 -qvbr_quality_level >= 1 and 0 < -b:v < -maxrate:v.
        Settings s; s.player = Player::Modern; s.encoder = "hevc_amf"; s.adapter = "dxgi:0000000000000003";
        const auto qvbrArgs = captureArgs(s);
        const int bv = optionVal(qvbrArgs, "-b:v").chopped(1).toInt();
        const int mr = optionVal(qvbrArgs, "-maxrate:v").chopped(1).toInt();
        check(qvbrArgs.contains("d3d11va=ps_d3d:2") && optionVal(qvbrArgs, "-rc") == "qvbr" &&
              optionVal(qvbrArgs, "-preanalysis") == "1" &&
              optionVal(qvbrArgs, "-qvbr_quality_level").toInt() >= 1 &&
              optionVal(qvbrArgs, "-vf").contains("format=nv12,hwupload") &&
              !optionVal(qvbrArgs, "-vf").contains("extra_hw_frames") &&
              bv > 0 && mr > bv && !optionVal(qvbrArgs, "-bufsize:v").isEmpty(),
              "F-P0-14/F6-P0-04: AMF 8-bit supportsQvbr=true uses QVBR with -preanalysis 1, hwupload without extra_hw_frames, and 0 < -b:v < -maxrate:v");

        // F-P0-14: AMF 8-bit with supportsQvbr=false falls back to -rc vbr_peak with 0 < -b:v < -maxrate:v.
        auto noQvbrCaps = hwCaps;
        for (auto &c : noQvbrCaps) if (c.encoder == "hevc_amf") c.supportsQvbr = false;
        const auto noQvbrArgs = captureArgs(s, nullptr, &noQvbrCaps);
        const int nqBv = optionVal(noQvbrArgs, "-b:v").chopped(1).toInt();
        const int nqMr = optionVal(noQvbrArgs, "-maxrate:v").chopped(1).toInt();
        check(optionVal(noQvbrArgs, "-rc") == "vbr_peak" && !noQvbrArgs.contains("-preanalysis") &&
              nqBv > 0 && nqMr > nqBv && !optionVal(noQvbrArgs, "-bufsize:v").isEmpty(),
              "F-P0-14: AMF supportsQvbr=false falls back to vbr_peak");

        // F-P0-14: AMF 10-bit HEVC ALWAYS falls back to -rc vbr_peak (even when supportsQvbr=true).
        auto in10Amf = in; in10Amf.streams[0]["pix_fmt"] = "yuv420p10le";
        const auto amf10Args = captureArgs(s, &in10Amf);
        const int a10Bv = optionVal(amf10Args, "-b:v").chopped(1).toInt();
        const int a10Mr = optionVal(amf10Args, "-maxrate:v").chopped(1).toInt();
        check(optionVal(amf10Args, "-rc") == "vbr_peak" && !amf10Args.contains("-preanalysis") &&
              optionVal(amf10Args, "-profile:v") == "main10" &&
              optionVal(amf10Args, "-vf").contains("format=p010le,hwupload") &&
              !optionVal(amf10Args, "-vf").contains("extra_hw_frames") &&
              a10Bv > 0 && a10Mr > a10Bv,
              "F-P0-14/F6-P0-04: 10-bit hevc_amf uses vbr_peak without PreAnalysis and p010le hwupload without extra_hw_frames");

        // Manual CQP clamps qualityValue=0 to 1 and omits dead -qp_b.
        s.qualityValue = 0;
        const auto cqp0Args = captureArgs(s);
        check(optionVal(cqp0Args, "-rc") == "cqp" && optionVal(cqp0Args, "-qp_i") == "1" &&
              optionVal(cqp0Args, "-qp_p") == "1" && !cqp0Args.contains("-qp_b"),
              "F-P0-14: AMF CQP clamps qualityValue=0 to 1 and omits -qp_b");
        s.qualityValue = 24;
        const auto cqpArgs = captureArgs(s);
        check(optionVal(cqpArgs, "-rc") == "cqp" && optionVal(cqpArgs, "-qp_i") == "24" &&
              optionVal(cqpArgs, "-qp_p") == "24" && !cqpArgs.contains("-qp_b"),
              "AMF without maxrate uses CQP");
    }
    {
        // P0-12 & F-P0-14: h264_amf compatible <=720p uses constrained_baseline; 1080p uses main; NEVER passes -bf:v 2.
        Settings s; s.player = Player::Compatible; s.encoder = "h264_amf"; s.adapter = "dxgi:0000000000000003";
        s.phone = Phone::Limit; s.frameBox = 720; s.peakFps = 30;
        const auto amf720 = captureArgs(s);
        check(optionVal(amf720, "-profile:v") == "constrained_baseline" && optionVal(amf720, "-level:v") == "3.1" &&
              optionVal(amf720, "-bf:v") != "2",
              "P0-12/F-P0-14: h264_amf <=720p passes constrained_baseline / 3.1 without -bf:v 2");
        auto in1080 = in; in1080.streams[0]["width"] = 1920; in1080.streams[0]["height"] = 1080;
        s.frameBox = 1080;
        const auto amf1080 = captureArgs(s, &in1080);
        check(optionVal(amf1080, "-profile:v") == "main" && optionVal(amf1080, "-level:v") == "4.0" &&
              optionVal(amf1080, "-vf").contains("format=nv12,hwupload") &&
              !optionVal(amf1080, "-vf").contains("extra_hw_frames") &&
              !amf1080.contains("-bf:v"),
              "F-P0-14/F6-P0-04: h264_amf 1080p passes main / 4.0, hwupload without extra_hw_frames, and omits -bf:v 2");

        // F6-P2-6: Missing/0-channel audio in phone-level/stereoAac mode downmixes to stereo (2ch), matching L1094.
        auto inZeroCh = in;
        inZeroCh.streams.append(QJsonObject{{"index", 1}, {"codec_type", "audio"}, {"codec_name", "pcm_s16le"}, {"channels", 0}});
        Settings sZeroCh; sZeroCh.player = Player::Compatible; sZeroCh.encoder = "libx264"; sZeroCh.phone = Phone::Limit;
        const auto zeroChPlan = Engine(f.tools).makePlan(inZeroCh, sZeroCh, hwCaps);
        check(zeroChPlan.valid() && zeroChPlan.audio.size() == 1 && zeroChPlan.audio.first().channels == 2,
              "F6-P2-6: missing/0-channel audio downmixes to 2 channels in stereo AAC mode");
    }
    {
        // F-P0-13 & P0-13 & P0-14: compatible 60->30fps uses -fps_mode cfr -fpsmax 30 (NO strip_fps=1, NO -enc_time_base:v:0 demux).
        auto in60 = in; in60.streams[0]["avg_frame_rate"] = "60/1"; in60.streams[0]["r_frame_rate"] = "60/1";
        Settings s; s.player = Player::Compatible; s.encoder = "h264_qsv"; s.adapter = "dxgi:0000000000000004";
        s.phone = Phone::Limit; s.frameBox = 720; s.peakFps = 30;
        const auto qsv31 = captureArgs(s, &in60);
        check(optionVal(qsv31, "-level:v") == "31" && !optionVal(qsv31, "-vf").contains("strip_fps") &&
              optionVal(qsv31, "-fps_mode") == "cfr" && optionVal(qsv31, "-fpsmax") == "30" &&
              !qsv31.contains("-enc_time_base:v:0") &&
              !optionVal(qsv31, "-b:v").isEmpty() && !optionVal(qsv31, "-maxrate:v").isEmpty(),
              "F-P0-13/P0-13/P0-14: h264_qsv <=720p passes integer level 31, QVBR -b:v, and -fps_mode cfr -fpsmax 30");
        auto in1080 = in60; in1080.streams[0]["width"] = 1920; in1080.streams[0]["height"] = 1080;
        s.frameBox = 1080;
        const auto qsv40 = captureArgs(s, &in1080);
        check(optionVal(qsv40, "-level:v") == "40" && optionVal(qsv40, "-fps_mode") == "cfr" && optionVal(qsv40, "-fpsmax") == "30",
              "P0-13/F-P0-13: h264_qsv 1080p passes integer level 40 and -fps_mode cfr -fpsmax 30");
        // P1-10: manual CRF in compatible mode is not throttled below phone spec ceiling by hidden qualityLevel.
        s.encoder = "libx264"; s.adapter.clear(); s.qualityLevel = 1; s.qualityValue = 20;
        const auto manualPhone = Engine(f.tools).makePlan(in1080, s, hwCaps);
        check(manualPhone.valid() && manualPhone.maxVideoKbps == 12000,
              "manual CRF in compatible mode keeps phone spec 12000k ceiling instead of presetCeiling");
        const auto x264Args = captureArgs(s, &in1080);
        check(optionVal(x264Args, "-level:v") == "4.0" && !optionVal(x264Args, "-vf").contains("strip_fps") &&
              optionVal(x264Args, "-fps_mode") == "cfr" && optionVal(x264Args, "-fpsmax") == "30" &&
              !x264Args.contains("-enc_time_base:v:0"),
              "F-P0-13: libx264 60->30fps compatible mode passes level 4.0 and -fps_mode cfr -fpsmax 30");
        check(!x264Args.contains("-xerror") && !x264Args.contains("-err_detect"),
              "residual -xerror / -err_detect explode removed");

        // Non-compatible peakSelectFilter preserves AV_NOPTS_VALUE isnan(t) guard when srcRate <= peakFps.
        Settings nonCompat; nonCompat.player = Player::Local; nonCompat.encoder = "libx264"; nonCompat.peakFps = 30;
        const auto passthroughArgs = captureArgs(nonCompat);
        check(optionVal(passthroughArgs, "-vf").contains("if(isnan(t),1,") &&
              optionVal(passthroughArgs, "-fps_mode") == "passthrough",
              "F-P0-13: peakSelectFilter guards AV_NOPTS_VALUE with if(isnan(t),1,...)");
    }
    {
        // F-P0-15: legacy dxgi: migrates cleanly when exactly 1 PCI card exists, rejects on 2 PCI cards or mismatched PCI.
        const Capabilities singlePci{
            {"hevc_nvenc", "RTX", {}, true, true, "pci:10de:2783:12345678:a1:0", true, false},
            {"libx264", "CPU", {}, true, false},
        };
        Settings legacy; legacy.player = Player::Modern; legacy.encoder = "hevc_nvenc"; legacy.adapter = "dxgi:deadbeef00000001";
        check(settingsIssue(legacy, singlePci).isEmpty(), "F-P0-15: legacy dxgi: migrates when single PCI card exists");
        const auto resolved = resolveSettings(legacy, singlePci);
        check(resolved.adapter == "pci:10de:2783:12345678:a1:0", "F-P0-15: resolveSettings migrates dxgi: to stable pci: ID");

        const Capabilities dualPci{
            {"hevc_nvenc", "RTX 0", {}, true, true, "pci:10de:2783:12345678:a1:0", true, false},
            {"hevc_nvenc", "RTX 1", {}, true, true, "pci:10de:2783:12345678:a1:1", true, false},
            {"libx264", "CPU", {}, true, false},
        };
        check(!settingsIssue(legacy, dualPci).isEmpty(), "F-P0-15: legacy dxgi: does not guess across dual PCI cards");

        Settings wrongPci = legacy; wrongPci.adapter = "pci:10de:2783:12345678:a1:1";
        check(!settingsIssue(wrongPci, singlePci).isEmpty(), "F-P0-15: mismatched pci: adapter is rejected");
    }
    {
        // P1-2 & P1-3 & P1-4 & P1-5: hardware resolution limits, 10-bit fallback, libx265 yuv420p10le, Opus container, CRF 0 alignment.
        auto in8k = in; in8k.streams[0]["width"] = 7680; in8k.streams[0]["height"] = 4320;
        Settings autoCompat; autoCompat.player = Player::Compatible; autoCompat.phone = Phone::Preserve;
        const auto p8kAuto = Engine(f.tools).makePlan(in8k, autoCompat, hwCaps);
        check(p8kAuto.valid() && p8kAuto.encoder == "libx264" && p8kAuto.notes.join('\n').contains("超出"),
              "P1-2: 8K auto compatible mode falls back from H.264 HW to libx264");
        Settings locked8k = autoCompat; locked8k.encoder = "h264_nvenc"; locked8k.adapter = "dxgi:0000000000000002";
        const auto p8kLocked = Engine(f.tools).makePlan(in8k, locked8k, hwCaps);
        check(!p8kLocked.valid() && p8kLocked.error.contains("4096"),
              "P1-2: 8K manual h264_nvenc returns actionable 4096x4096 error");

        auto inTiny = in; inTiny.streams[0]["width"] = 128; inTiny.streams[0]["height"] = 128;
        const Capabilities nvOnlyWithCpu{
            {"hevc_nvenc", "GPU 0", {}, true, true, "pci:10de:2783:00000000:a1:0", true, false},
            {"h264_nvenc", "GPU 0", {}, true, true, "pci:10de:2783:00000000:a1:0", false, false},
            {"libx264", "CPU", {}, true, false},
        };
        Settings autoMod; autoMod.player = Player::Modern; autoMod.encoderPreset = "p5"; autoMod.cudaDecode = true;
        const auto pTinyAuto = Engine(f.tools).makePlan(inTiny, autoMod, nvOnlyWithCpu);
        check(pTinyAuto.valid() && pTinyAuto.encoder == "libx264" && !pTinyAuto.settings.cudaDecode && pTinyAuto.encoderPreset == "medium",
              "P1-2: 128x128 auto mode falls back from NVENC to libx264 and resets NVENC preset/CUDA");
        Settings lockedTiny; lockedTiny.player = Player::Modern; lockedTiny.encoder = "h264_nvenc"; lockedTiny.adapter = "pci:10de:2783:00000000:a1:0";
        check(!Engine(f.tools).makePlan(inTiny, lockedTiny, nvOnlyWithCpu).valid(),
              "P1-2: 128x128 manual h264_nvenc rejected");
        Settings lockedAmfSmall; lockedAmfSmall.player = Player::Modern; lockedAmfSmall.encoder = "hevc_amf"; lockedAmfSmall.adapter = "dxgi:0000000000000003";
        auto in240 = in; in240.streams[0]["width"] = 240; in240.streams[0]["height"] = 120;
        check(!Engine(f.tools).makePlan(in240, lockedAmfSmall, hwCaps).valid(),
              "P1-2: 240x120 manual hevc_amf rejected (<256x128)");

        // P1-3: old GPU without 10-bit support drops to 8-bit with note; libx265 uses yuv420p10le.
        auto in10 = in; in10.streams[0]["pix_fmt"] = "yuv420p10le";
        const Capabilities no10Cap{{"hevc_nvenc", "Old NV", {}, true, true, "pci:10de:1380:00000000:a2:0", false, false}};
        Settings sOld10; sOld10.player = Player::Modern; sOld10.encoder = "hevc_nvenc"; sOld10.adapter = "pci:10de:1380:00000000:a2:0";
        const auto pOld10 = Engine(f.tools).makePlan(in10, sOld10, no10Cap);
        check(pOld10.valid() && pOld10.outputPixelFormat == "yuv420p" && pOld10.notes.join('\n').contains("10-bit"),
              "P1-3: GPU with supports10Bit=false auto-drops 10-bit input to 8-bit with note");
        Settings sX265; sX265.player = Player::Modern; sX265.encoder = "libx265";
        const auto pX265 = Engine(f.tools).makePlan(in10, sX265, hwCaps);
        check(pX265.valid() && pX265.pixelFormat == "yuv420p10le" && pX265.outputPixelFormat == "yuv420p10le",
              "P1-3: libx265 10-bit uses yuv420p10le instead of p010le");

        // P1-4: Opus stream copy only allowed for MP4/MOV, transcodes from OGG.
        auto inOggOpus = in;
        inOggOpus.format["format_name"] = "ogg";
        inOggOpus.streams << QJsonObject{{"index", 1}, {"codec_type", "audio"}, {"codec_name", "opus"}, {"channels", 2}, {"sample_rate", "48000"}};
        Settings sOpus; sOpus.player = Player::Local; sOpus.encoder = "libx264"; sOpus.audio = Audio::Copy;
        const auto pOgg = Engine(f.tools).makePlan(inOggOpus, sOpus, hwCaps);
        check(pOgg.valid() && pOgg.audio.size() == 1 && !pOgg.audio[0].copy && pOgg.audio[0].codec == "aac",
              "P1-4: Opus in OGG auto-transcodes to AAC");
        auto inMp4Opus = inOggOpus; inMp4Opus.format["format_name"] = "mov,mp4,m4a,3gp,3g2,mj2";
        const auto pMp4Opus = Engine(f.tools).makePlan(inMp4Opus, sOpus, hwCaps);
        check(pMp4Opus.valid() && pMp4Opus.audio.size() == 1 && pMp4Opus.audio[0].copy,
              "P1-4: Opus in MP4/MOV keeps copy");

        // P1-5: settingsIssue() and makePlan() agree on rejecting libx264 CRF 0 in Compatible mode even with Preserve/Copy.
        Settings crf0; crf0.player = Player::Compatible; crf0.phone = Phone::Preserve; crf0.audio = Audio::Copy;
        crf0.encoder = "libx264"; crf0.qualityValue = 0;
        check(!settingsIssue(crf0, hwCaps).isEmpty() && !Engine(f.tools).makePlan(in, crf0, hwCaps).valid(),
              "P1-5: libx264 CRF 0 rejected consistently by settingsIssue and makePlan in Compatible mode");
    }
    {
        // P0-15: RGB / gbr / reserved / vgamut / vlog color tags are filtered and never passed raw to ffmpeg.
        auto inBadColor = in;
        inBadColor.streams[0]["pix_fmt"] = "gbrp";
        inBadColor.streams[0]["color_space"] = "gbr";
        inBadColor.streams[0]["color_primaries"] = "vgamut";
        inBadColor.streams[0]["color_transfer"] = "vlog";
        inBadColor.streams[0]["color_range"] = "reserved";
        inBadColor.streams[0]["chroma_location"] = "reserved";
        Settings s; s.player = Player::Modern; s.encoder = "libx264";
        const auto args = captureArgs(s, &inBadColor);
        check(optionVal(args, "-colorspace") == "bt709" && !args.contains("gbr") && !args.contains("reserved") &&
              !args.contains("vgamut") && !args.contains("vlog") &&
              optionVal(args, "-vf").contains("out_color_matrix=bt709"),
              "P0-15: RGB/gbr and invalid ffprobe color tags filtered and mapped to bt709");
    }
    // 10-bit input auto-falls back from CUDA decode to software decode cleanly.
    auto in10 = in;
    in10.streams[0]["pix_fmt"] = "yuv420p10le";
    Settings s10; s10.player = Player::Modern; s10.encoder = "hevc_nvenc"; s10.adapter = "dxgi:0000000000000001"; s10.cudaDecode = true;
    const auto p10 = Engine(f.tools).makePlan(in10, s10, hwCaps);
    check(p10.valid() && !p10.settings.cudaDecode && p10.outputPixelFormat == "yuv420p10le",
          "10-bit source falls back to software decode and preserves 10-bit HEVC");
}

void checkVfr(Fixture &f) {
    f.ff({"-f", "lavfi", "-i", "testsrc2=s=320x180:r=60:d=2",
          "-vf", "select='not(mod(n,2))+not(mod(n,5))'", "-fps_mode", "passthrough",
          "-c:v", "libx264", "-preset", "ultrafast", "-crf", "10", "-pix_fmt", "yuv420p", f.file("vfr.mp4")});
    const auto in = f.inspect("vfr.mp4");
    auto s = cpu();
    s.peakFps = 24;
    const auto res = f.encode(in, s);
    valid(res, "vfr peakFps encode");
    check(res.report.quickCheck && res.report.fullValidationPassed && res.report.sourceCfr,
          "Quick validation marks VFR encode valid");
    const auto out = Engine(f.tools).inspect(res.path, f.cancel);
    check(out.ok() && out.video()["nb_frames"].toString().toInt() <= 55, "peakFps reduced frame count");
}

void checkAudioSar(Fixture &f) {
    // Non-square SAR + odd resolution + MKV with FLAC audio under Audio::Copy (auto-transcodes to AAC).
    f.ff({"-f", "lavfi", "-i", "testsrc2=s=321x241:r=25:d=1.5",
          "-f", "lavfi", "-i", "sine=f=440:r=48000:d=1.5",
          "-vf", "setsar=2/1", "-c:v", "libx264", "-preset", "ultrafast", "-crf", "8",
          "-pix_fmt", "yuv420p", "-c:a", "flac", f.file("odd-sar.mkv")});
    const auto in = f.inspect("odd-sar.mkv");
    auto s = cpu();
    s.audio = Audio::Copy;
    const auto plan = Engine(f.tools).makePlan(in, s, f.caps);
    check(plan.valid() && plan.dimensions == QSize(320, 240) &&
          plan.audio.size() == 1 && !plan.audio.front().copy && plan.audio.front().codec == "aac",
          "odd resolution aligned to even and FLAC auto-transcoded to AAC: " + plan.error);
    const auto res = Engine(f.tools).encode(in, plan, {}, f.cancel);
    valid(res, "odd-sar mkv encode");
    const auto out = Engine(f.tools).inspect(res.path, f.cancel);
    check(out.ok() && out.video()["width"].toInt() == 320 && out.video()["height"].toInt() == 240 &&
          out.tracksOf("audio").front()["codec_name"].toString() == "aac", "output dimensions and AAC audio verified");
}

void checkColorVui(Fixture &f) {
    f.ff({"-f", "lavfi", "-i", "testsrc2=s=256x144:r=25:d=1",
          "-c:v", "libx264", "-preset", "ultrafast", "-crf", "10", "-pix_fmt", "yuv420p10le",
          "-color_range", "tv", "-colorspace", "bt2020nc", "-color_primaries", "bt2020", "-color_trc", "smpte2084",
          f.file("hdr10.mp4")});
    const auto in = f.inspect("hdr10.mp4");
    auto s = cpu();
    s.sdr4208 = true;
    const auto plan = Engine(f.tools).makePlan(in, s, f.caps);
    check(plan.valid() && plan.outputPixelFormat == "yuv420p", "HDR10 input accepted cleanly under 8-bit x264: " + plan.error);
    const auto res = Engine(f.tools).encode(in, plan, {}, f.cancel);
    valid(res, "HDR10 encode");
    // Full-range yuvj420p input also encodes cleanly.
    f.ff({"-f", "lavfi", "-i", "testsrc2=s=256x144:r=25:d=1",
          "-c:v", "libx264", "-preset", "ultrafast", "-crf", "10", "-pix_fmt", "yuvj420p",
          "-color_range", "pc", f.file("full.mp4")});
    valid(f.encode(f.inspect("full.mp4"), cpu()), "full-range encode");
    // P0-15 real FFmpeg regression: lossless RGB (gbrp + colorspace=gbr) screen recording encodes to valid yuv420p MP4!
    f.ff({"-f", "lavfi", "-i", "testsrc2=s=256x144:r=25:d=1",
          "-c:v", "libx264rgb", "-preset", "ultrafast", "-qp", "0", "-pix_fmt", "gbrp",
          f.file("rgb-gbr.mp4")});
    const auto rgbIn = f.inspect("rgb-gbr.mp4");
    check(rgbIn.video()["color_space"].toString() == "gbr", "synthetic RGB source reports color_space=gbr");
    const auto rgbRes = f.encode(rgbIn, cpu());
    valid(rgbRes, "P0-15 real RGB/gbr encode");
    const auto rgbOut = Engine(f.tools).inspect(rgbRes.path, f.cancel);
    const auto outPix = rgbOut.video()["pix_fmt"].toString();
    check(rgbOut.ok() && (outPix == "yuv420p" || outPix == "yuvj420p") &&
          rgbOut.video()["color_space"].toString() == "bt709", "RGB/gbr output is 8-bit 4:2:0 bt709");
}

void checkAv1Cover(Fixture &f) {
    const auto av1Ivf = f.file("av1.ivf");
    writeFile(av1Ivf, QByteArray::fromBase64(
        "REtJRgAAIABBVjAxAAGQABkAAAABAAAABQAAAAAAAAA0AAAAAAAAAAAAAAASAAoLAAAABDv+PAIZgEAyIxABJUEKKKKBIACAGCAQ"
        "nsocQfyt+ggRux65XF9r5sKtZgd4HgAAAAEAAAAAAAAAEgAyGjAECApy7kj8CEUUUQUABADBgABv6+8WFb8nHQAAAAIAAAAAAAAA"
        "EgAyGTAIBCFO7kj8CEUUUQUABADBgACJuC3M03AcAAAAAwAAAAAAAAASADIYMAwCHCruSPwIRRRRBQAEAMGAAJnsVuzoGwAAAAQA"
        "AAAAAAAAEgAyFzAQAROG7kj8CEUUUQUABADBgACjkUwj"));
    f.ff({"-f", "lavfi", "-i", "color=c=red:s=64x64:d=1", "-frames:v", "1", "-q:v", "10", f.file("cover.jpg")});
    f.ff({"-i", av1Ivf, "-i", f.file("cover.jpg"), "-map", "0:v", "-map", "1:v", "-c", "copy",
          "-disposition:v:1", "attached_pic", f.file("av1-cover.mp4")});
    const auto av1 = f.inspect("av1-cover.mp4");
    check(av1.tracksOf("video").size() == 1, "attached_pic ignored by tracksOf(video)");
    valid(f.encode(av1, cpu()), "AV1 + attached_pic encode");

    // Multi-video track source auto-picks primary video track instead of failing.
    f.ff({"-f", "lavfi", "-i", "testsrc2=s=256x144:r=25:d=1", "-f", "lavfi", "-i", "color=c=blue:s=128x72:r=25:d=1",
          "-map", "0:v", "-map", "1:v", "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
          "-disposition:v:0", "default", f.file("multi-video.mp4")});
    const auto mv = f.inspect("multi-video.mp4");
    const auto mvPlan = Engine(f.tools).makePlan(mv, cpu(), f.caps);
    check(mvPlan.valid() && mvPlan.dimensions == QSize(256, 144) && mvPlan.notes.join('\n').contains("多条视频轨"),
          "multi-video source selects primary track");
    valid(Engine(f.tools).encode(mv, mvPlan, {}, f.cancel), "multi-video encode");
}

void checkValidationEdges(Fixture &f) {
    // 1. MKV + SRT subtitle -> automatic mov_text conversion + zero private avz_track_creation_time tag.
    writeFile(f.file("sub.srt"), "1\n00:00:00,100 --> 00:00:01,200\nHello PhoneShrink\n");
    f.ff({"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=2",
          "-f", "lavfi", "-i", "sine=f=440:r=48000:d=2", "-i", f.file("sub.srt"),
          "-map", "0:v", "-map", "1:a", "-map", "2:s",
          "-c:v", "libx264", "-preset", "ultrafast", "-crf", "6", "-pix_fmt", "yuv420p",
          "-c:a", "aac", "-c:s", "srt", f.file("mkv-srt.mkv")});
    const auto in = f.inspect("mkv-srt.mkv");
    auto s = cpu(); s.audio = Audio::Compatible; s.subtitles = true;
    const auto plan = Engine(f.tools).makePlan(in, s, f.caps);
    check(plan.valid() && plan.subtitles.size() == 1 && !plan.subtitles.front().copy && plan.subtitles.front().codec == "mov_text",
          "SRT planned as mov_text");
    const auto res = Engine(f.tools).encode(in, plan, {}, f.cancel);
    valid(res, "MKV+SRT encode");
    const auto rawProbe = f.command(f.tools.ffprobe, {"-v", "error", "-show_streams", "-show_format", "-of", "json", res.path});
    check(!rawProbe.contains("avz_track_creation_time") && !rawProbe.contains("avz.decoded_"),
          "output contains no private avz tags");
    const auto out = Engine(f.tools).inspect(res.path, f.cancel);
    check(out.tracksOf("subtitle").size() == 1 && out.tracksOf("subtitle").front()["codec_name"].toString() == "mov_text",
          "output contains mov_text subtitle");

    // 2. Quick validation rejects wrong dimensions / wrong track count / missing output with clear non-blank reasons.
    auto badPlan = plan; badPlan.dimensions = {640, 360};
    const auto badDimReport = Engine(f.tools).validate(in, badPlan, res.path, f.cancel);
    check(!badDimReport.mediaValid() && !badDimReport.checks.isEmpty() &&
          badDimReport.checks.first().detail.contains("分辨率不符") && !badDimReport.checks.first().detail.endsWith("："),
          "dimension mismatch rejected with explicit reason");
    check(!Engine(f.tools).validate(in, plan, f.file("missing.mp4"), f.cancel).mediaValid(), "missing output rejected");

    // 3. skipIfLarger behavior when minimumPercent == 0.
    auto larger = plan;
    larger.settings.minimumPercent = 0; larger.settings.skipIfLarger = true;
    auto fakeBig = in; fakeBig.bytes = 100;
    check(!Engine(f.tools).validate(fakeBig, larger, res.path, f.cancel).sizePass, "skipIfLarger=true rejects larger output");
    // 4. Audio dropped when audio stream is longer than video stream still validates against video duration.
    f.ff({"-f", "lavfi", "-i", "testsrc2=s=192x108:r=25:d=1.2",
          "-f", "lavfi", "-i", "sine=f=440:r=48000:d=2.4",
          "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-c:a", "aac",
          f.file("long-audio.mp4")});
    const auto longAudio = f.inspect("long-audio.mp4");
    auto noAudio = cpu(); noAudio.audio = Audio::None;
    valid(f.encode(longAudio, noAudio), "audio-dropped video validates against input video stream duration");
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    try {
        const auto args = app.arguments();
        check(args.size() == 4, "usage: s06_media_checks mode work fake_media");
        Fixture f(args[2]);
        const auto mode = args[1];
        if (mode == "s06-io") checkIo(f, args[3]);
        else if (mode == "s06-cuda") checkCudaAndHwArgs(f, args[3]);
        else if (mode == "s06-vfr") checkVfr(f);
        else if (mode == "s06-audio_sar") checkAudioSar(f);
        else if (mode == "s06-color_vui") checkColorVui(f);
        else if (mode == "s06-av1_cover") checkAv1Cover(f);
        else if (mode == "s06-validation_edges") checkValidationEdges(f);
        else check(false, "unknown s06 mode: " + mode);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
