#include "media/media.h"
#include "media/adapters.h"
#include "core_video_fixtures.h"
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonDocument>
#include <QProcess>
#include <QRegularExpression>
#include <cstdio>
#include <stdexcept>

using namespace phoneshrink::media;

namespace {
void require(bool ok, const QString &what) {
    if (!ok) throw std::runtime_error(what.toStdString());
}
void ff(const Tools &tools, const QString &cwd, const QStringList &args) {
    QProcess p;
    p.setProcessEnvironment(tools.environment());
    p.setWorkingDirectory(cwd);
    p.setStandardInputFile(QProcess::nullDevice());
    p.start(tools.ffmpeg, QStringList{"-hide_banner", "-v", "error", "-nostdin", "-y"} + args);
    require(p.waitForFinished(20000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0,
            "ffmpeg fixture failed: " + QString::fromUtf8(p.readAllStandardError()));
}

int verifyCoreVideo(Tools tools, const QString &out) {
    try {
        tools.workRoot = out + "/work";
        tools.workspace = tools.workRoot + "/runtime";
        for (const auto &dir : {tools.workspace, tools.workRoot + "/tmp", tools.workRoot + "/home"})
            require(QDir().mkpath(dir), "create isolated video workspace");
        const auto v = phoneshrink::tests::videoFixtures(tools, out + "/inputs", true);
        Engine e(tools);
        Cancel cancel = false;

        // 1. Fast 2-frame detection + PCI adapter ID stability (F-P0-15) + 10-bit capability probe (P1-3)
        QElapsedTimer detectClock;
        detectClock.start();
        const auto caps = e.detect(cancel);
        require(!caps.isEmpty() && std::any_of(caps.cbegin(), caps.cend(), [](const Capability &c) {
            return c.encoder == "libx264" && c.available;
        }), "libx264 must be detected available");
        const QRegularExpression pciRe(QStringLiteral(R"(\Apci:[0-9a-f]{4}:[0-9a-f]{4}:[0-9a-f]{8}:[0-9a-f]{2}:\d+\z)"));
        for (const auto &a : videoAdapters()) {
            require(pciRe.match(a.id).hasMatch(), "F-P0-15: videoAdapters() must emit stable pci:... ID, got: " + a.id);
        }
        for (const auto &c : caps) {
            if (!c.adapter.isEmpty())
                require(pciRe.match(c.adapter).hasMatch(), "F-P0-15: detected capability adapter must be pci:..., got: " + c.adapter);
        }
        const bool hasH264Nvenc = std::any_of(caps.cbegin(), caps.cend(), [](const Capability &c) {
            return c.encoder == "h264_nvenc" && c.available;
        });
        const bool hasHevcNvenc10 = std::any_of(caps.cbegin(), caps.cend(), [](const Capability &c) {
            return c.encoder == "hevc_nvenc" && c.available && c.supports10Bit;
        });
        std::printf("Engine::detect() completed in %lld ms (%lld entries, h264_nvenc=%d, hevc_nvenc_10bit=%d)\n",
                    static_cast<long long>(detectClock.elapsed()), static_cast<long long>(caps.size()),
                    int(hasH264Nvenc), int(hasHevcNvenc10));

        // 2. Standard encode + Quick validation + independent validation
        Settings settings;
        settings.encoder = "libx264";
        const auto input = e.inspect(v.roomy, cancel);
        require(input.ok(), "inspect roomy fixture: " + input.error);
        const auto plan = e.makePlan(input, settings, caps);
        require(plan.valid(), "makePlan roomy: " + plan.error);
        const auto clean = e.encode(input, plan, {}, cancel);
        require(clean.finished() && clean.report.mediaValid() && clean.report.sizePass && clean.report.quickCheck,
                "CPU video did not encode, validate and shrink: " + clean.error);
        const auto independent = e.validate(input, plan, clean.path, cancel);
        require(independent.mediaValid() && independent.sizePass, "independent quick validation failed");

        // Ensure no private FFmpeg tags (e.g. avz_track_creation_time) leak into encoded output
        const auto outInfo = e.inspect(clean.path, cancel);
        const auto outJson = QJsonDocument(QJsonObject{{"format", outInfo.format},
            {"streams", QJsonArray::fromVariantList([&] {
                QVariantList list; for (const auto &s : outInfo.streams) list << s.toVariantMap(); return list;
            }())}}).toJson();
        require(!outJson.contains("avz_track_creation_time"), "output must not contain private avz_track_creation_time tag");

        // 3. Trial clip + still frame extraction
        const auto trial = e.encode(input, plan, Clip{0.2, 1.0}, cancel);
        QString stillErr;
        const auto frame = QImage::fromData(e.still(trial.path, plan.codec, 0.5, cancel, stillErr));
        require(trial.finished() && !frame.isNull(), "trial encode and still frame failed: " + trial.error + " " + stillErr);

        // 4. Size gate: skipIfLarger=true (default) rejects larger output; skipIfLarger=false allows it
        const auto small = e.inspect(v.compact, cancel);
        const auto grown = e.encode(small, e.makePlan(small, settings, caps), {}, cancel);
        require(grown.finished() && grown.report.mediaValid() && !grown.report.sizePass &&
                QFileInfo(grown.path).size() > QFileInfo(v.compact).size(),
                "default skipIfLarger=true must flag larger output as !sizePass");
        Settings allowGrow = settings;
        allowGrow.skipIfLarger = false;
        const auto allowed = e.validate(small, e.makePlan(small, allowGrow, caps), grown.path, cancel);
        require(allowed.mediaValid() && allowed.sizePass, "skipIfLarger=false with minimumPercent=0 must allow larger output");

        // 5. Odd resolution auto-aligned to even dimensions
        const auto oddPath = out + "/inputs/odd-321x181.mp4";
        ff(tools, out + "/inputs", {"-f", "lavfi", "-i", "testsrc2=s=321x181:r=25:d=1",
                                    "-c:v", "libx264", "-pix_fmt", "yuv444p", "-crf", "10", oddPath});
        const auto oddInfo = e.inspect(oddPath, cancel);
        const auto oddPlan = e.makePlan(oddInfo, settings, caps);
        require(oddInfo.ok() && oddPlan.valid() && oddPlan.dimensions == QSize(320, 180),
                "odd resolution must auto-align to 320x180: " + oddPlan.error);
        const auto oddRes = e.encode(oddInfo, oddPlan, {}, cancel);
        require(oddRes.finished() && oddRes.report.mediaValid(), "odd resolution encode+validate failed: " + oddRes.error);

        // 6. MKV + SRT subtitle auto-transcoded to mov_text in MP4
        const auto srtPath = out + "/inputs/sub.srt";
        { QFile f(srtPath); require(f.open(QIODevice::WriteOnly), "write srt"); f.write("1\n00:00:00,000 --> 00:00:00,900\nHello B02\n"); }
        const auto mkvPath = out + "/inputs/with-srt.mkv";
        ff(tools, out + "/inputs", {"-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=1",
                                    "-i", srtPath, "-c:v", "libx264", "-pix_fmt", "yuv420p", "-crf", "8", "-c:s", "srt", mkvPath});
        const auto mkvInfo = e.inspect(mkvPath, cancel);
        const auto mkvPlan = e.makePlan(mkvInfo, settings, caps);
        require(mkvInfo.ok() && mkvPlan.valid() && mkvPlan.subtitles.size() == 1 && !mkvPlan.subtitles[0].copy,
                "MKV+SRT must plan mov_text transcode: " + mkvPlan.error);
        const auto mkvRes = e.encode(mkvInfo, mkvPlan, {}, cancel);
        require(mkvRes.finished() && mkvRes.report.mediaValid(), "MKV+SRT encode+validate failed: " + mkvRes.error);
        const auto mkvOut = e.inspect(mkvRes.path, cancel);
        require(mkvOut.tracksOf("subtitle").size() == 1 &&
                mkvOut.tracksOf("subtitle").first().value("codec_name").toString() == "mov_text",
                "output MP4 must contain mov_text subtitle");

        // 7. Cancellation cleanly discards partial output
        Cancel stop = false;
        const auto cancelled = e.encode(input, plan, {}, stop, [&](const Progress &) { stop = true; });
        require(cancelled.report.cancelled && !cancelled.finished() && !cancelled.owned,
                "cancelled encode must discard partial output");

        // 8. F-P0-13 real FFmpeg matrix: 60fps MOV (1/600), 60fps MKV (1/1000), 1/90000 VFR MP4, 24fps VFR MKV
        // under Compatible Main/4.0 on libx264 AND real h264_nvenc (when available).
        const auto parseRate = [](const QString &r) {
            const auto parts = r.split('/');
            if (parts.size() != 2) return r.toDouble();
            const double d = parts[1].toDouble();
            return d > 0 ? parts[0].toDouble() / d : 0.0;
        };
        const auto mov60 = out + "/inputs/f3-60fps.mov";
        ff(tools, out + "/inputs", {"-f", "lavfi", "-i", "testsrc2=s=1360x768:r=60:d=1.2",
                                    "-video_track_timescale", "600", "-c:v", "libx264", "-preset", "ultrafast",
                                    "-pix_fmt", "yuv420p", mov60});
        const auto mkv60 = out + "/inputs/f3-60fps.mkv";
        ff(tools, out + "/inputs", {"-f", "lavfi", "-i", "testsrc2=s=1360x768:r=60:d=1.2",
                                    "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", mkv60});
        const auto vfr90k = out + "/inputs/f3-vfr90k.mp4";
        ff(tools, out + "/inputs", {"-f", "lavfi", "-i", "testsrc2=s=1360x768:r=60:d=1.2",
                                    "-vf", "settb=1/90000,setpts='if(eq(N,0),0,N*1500+mod(N*N,19))'",
                                    "-fps_mode", "passthrough", "-enc_time_base:v:0", "1/90000",
                                    "-video_track_timescale", "90000", "-c:v", "libx264", "-preset", "ultrafast",
                                    "-pix_fmt", "yuv420p", vfr90k});
        const auto mkv24 = out + "/inputs/f3-vfr24.mkv";
        ff(tools, out + "/inputs", {"-f", "lavfi", "-i", "testsrc2=s=1360x768:r=24:d=1.2",
                                    "-vf", "select='mod(n,23)'", "-fps_mode", "passthrough",
                                    "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", mkv24});
        QStringList matrixEncoders{"libx264"};
        if (hasH264Nvenc) matrixEncoders << "h264_nvenc";
        struct MatrixCase { QString label, path; double maxAvgFps; };
        const QList<MatrixCase> matrixCases{
            {"60fps-mov-1/600", mov60, 30.5},
            {"60fps-mkv-1/1000", mkv60, 30.5},
            {"vfr-mp4-1/90000", vfr90k, 30.5},
            {"24fps-vfr-mkv", mkv24, 25.0},
        };
        for (const auto &enc : matrixEncoders) {
            for (const auto &mc : matrixCases) {
                const auto src = e.inspect(mc.path, cancel);
                require(src.ok(), "F-P0-13 inspect " + mc.label + ": " + src.error);
                Settings cs;
                cs.player = Player::Compatible;
                cs.phone = Phone::Limit;
                cs.encoder = enc;
                cs.frameBox = 1080;
                cs.peakFps = 30;
                cs.audio = Audio::None;
                if (enc == "libx264") cs.encoderPreset = "ultrafast";
                const auto cp = e.makePlan(src, cs, caps);
                require(cp.valid() && cp.phoneLevel == 40 && cp.avcProfile == "main",
                        "F-P0-13 plan " + enc + " " + mc.label + ": " + cp.error);
                const auto cr = e.encode(src, cp, {}, cancel);
                require(cr.finished() && cr.report.mediaValid(),
                        "F-P0-13 encode/validate " + enc + " " + mc.label + ": " + cr.error + " " + cr.report.error);
                const auto co = e.inspect(cr.path, cancel);
                const double outFps = parseRate(co.video()["avg_frame_rate"].toString());
                require(co.ok() && outFps > 0 && outFps <= mc.maxAvgFps &&
                        co.video()["profile"].toString() == "Main" && co.video()["level"].toInt() <= 40,
                        QString("F-P0-13 output check %1 %2 failed: fps=%3 profile=%4 level=%5")
                            .arg(enc, mc.label).arg(outFps).arg(co.video()["profile"].toString()).arg(co.video()["level"].toInt()));
            }
        }
        std::printf("F-P0-13 real encode matrix passed across %lld encoder(s) x 4 containers\n",
                    static_cast<long long>(matrixEncoders.size()));

        // 9. P1-1 real FFmpeg 2-channel "downmix" audio transcode succeeds cleanly.
        const auto dmMov = out + "/inputs/f3-downmix.mov";
        ff(tools, out + "/inputs", {"-f", "lavfi", "-i", "testsrc2=s=256x144:r=25:d=1",
                                    "-f", "lavfi", "-i", "sine=f=440:r=48000:d=1",
                                    "-af", "aformat=channel_layouts=downmix",
                                    "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
                                    "-c:a", "pcm_s16le", dmMov});
        const auto dmIn = e.inspect(dmMov, cancel);
        require(dmIn.ok() && dmIn.tracksOf("audio").size() == 1 &&
                dmIn.tracksOf("audio").first()["channels"].toInt() == 2 &&
                dmIn.tracksOf("audio").first()["channel_layout"].toString() == "downmix",
                "P1-1 downmix fixture must report 2-ch downmix layout");
        Settings dmSet; dmSet.player = Player::Local; dmSet.encoder = "libx264"; dmSet.encoderPreset = "ultrafast"; dmSet.audio = Audio::Compatible;
        const auto dmPlan = e.makePlan(dmIn, dmSet, caps);
        const auto dmRes = e.encode(dmIn, dmPlan, {}, cancel);
        require(dmRes.finished() && dmRes.report.mediaValid(), "P1-1 downmix AAC encode failed: " + dmRes.error);
        const auto dmOut = e.inspect(dmRes.path, cancel);
        require(dmOut.tracksOf("audio").size() == 1 && dmOut.tracksOf("audio").first()["codec_name"].toString() == "aac" &&
                dmOut.tracksOf("audio").first()["channels"].toInt() == 2, "P1-1 downmix output is 2ch AAC");

        // 10. P1-2 real 128x128 small video auto-falls back from h264_nvenc to libx264 and encodes cleanly.
        const auto tinyMp4 = out + "/inputs/f3-tiny-128x128.mp4";
        ff(tools, out + "/inputs", {"-f", "lavfi", "-i", "testsrc2=s=128x128:r=25:d=1",
                                    "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", tinyMp4});
        const auto tinyIn = e.inspect(tinyMp4, cancel);
        Capabilities tinyCaps = caps;
        if (!hasH264Nvenc) tinyCaps.prepend(Capability{"h264_nvenc", "Sim NV", {}, true, true, "pci:10de:2783:00000000:a1:0"});
        Settings tinyAuto; tinyAuto.player = Player::Compatible; tinyAuto.phone = Phone::Limit; tinyAuto.audio = Audio::None;
        const auto tinyPlan = e.makePlan(tinyIn, tinyAuto, tinyCaps);
        require(tinyPlan.valid() && tinyPlan.encoder == "libx264" && tinyPlan.notes.join('\n').contains("超出"),
                "P1-2 128x128 auto mode must fall back from h264_nvenc to libx264: " + tinyPlan.error);
        const auto tinyRes = e.encode(tinyIn, tinyPlan, {}, cancel);
        require(tinyRes.finished() && tinyRes.report.mediaValid(), "P1-2 128x128 fallback encode failed: " + tinyRes.error);

        // 11. P1-4 real MKV with ONLY stream.tags.DURATION (format.duration stripped to EBML Void) inspects & encodes cleanly.
        const auto tagMkv = out + "/inputs/f3-tag-duration.mkv";
        ff(tools, out + "/inputs", {"-f", "lavfi", "-i", "testsrc2=s=256x144:r=25:d=1.5",
                                    "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", tagMkv});
        {
            QFile mf(tagMkv);
            require(mf.open(QIODevice::ReadWrite), "open MKV to void Segment/Info/Duration");
            QByteArray raw = mf.readAll();
            // Locate EBML Duration element inside Segment/Info (ID 0x44 0x89, size 0x84 or 0x88) and overwrite in-place with EBML Void (0xEC).
            int pos = raw.indexOf(QByteArray::fromHex("448984"));
            int payloadLen = 4;
            if (pos < 0 || pos > 4096) { pos = raw.indexOf(QByteArray::fromHex("448988")); payloadLen = 8; }
            require(pos > 0 && pos < 4096, "locate Matroska Info/Duration EBML element");
            raw[pos] = char(0xEC);
            raw[pos + 1] = char(0x80 | (payloadLen + 1));
            for (int k = 0; k < payloadLen + 1; ++k) raw[pos + 2 + k] = '\0';
            require(mf.seek(0) && mf.write(raw) == raw.size(), "write patched MKV");
        }
        const auto tagIn = e.inspect(tagMkv, cancel);
        require(tagIn.ok() && tagIn.format["duration"].toString().isEmpty() &&
                tagIn.video()["duration"].toString().isEmpty() && tagIn.duration > 1.2 && tagIn.duration < 2.0,
                QString("P1-4 MKV stream.tags.DURATION inspect failed: err=%1 dur=%2").arg(tagIn.error).arg(tagIn.duration));
        const auto tagRes = e.encode(tagIn, e.makePlan(tagIn, dmSet, caps), {}, cancel);
        require(tagRes.finished() && tagRes.report.mediaValid(), "P1-4 MKV tag-duration encode failed: " + tagRes.error);

        // 12. P1-4 Engine::still() EOF fallback when second > duration.
        QString eofErr;
        const auto eofFrame = QImage::fromData(e.still(tinyMp4, "h264", 999.0, cancel, eofErr, false, {}, 0));
        require(!eofFrame.isNull(), "P1-4 Engine::still() past EOF must fall back cleanly: " + eofErr);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    auto tools = Tools::locate();
    const auto args = app.arguments();
    if (args.size() == 3 && args[1] == "--verify-core-video") return verifyCoreVideo(tools, args[2]);
    return 2;
}
