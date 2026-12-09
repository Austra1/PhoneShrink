#pragma once

#include "media/media.h"
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <stdexcept>

namespace phoneshrink::tests {
struct VideoFixtures {
    QString roomy, compact, broken;
};
inline QByteArray fixtureCommand(const media::Tools &tools,const QString &program,const QStringList &args) {
    QProcess process;
    process.setProcessEnvironment(tools.environment());
    process.setWorkingDirectory(tools.workspace);
    process.start(program,args);
    if (!process.waitForStarted(5000) || !process.waitForFinished(60000) ||
        process.exitStatus()!=QProcess::NormalExit || process.exitCode())
        throw std::runtime_error((program+": "+process.errorString()+"\n"+QString::fromUtf8(process.readAllStandardError())).toStdString());
    return process.readAllStandardOutput();
}
inline VideoFixtures videoFixtures(const media::Tools &tools,const QString &folder,bool negativeControls) {
    if (!QDir().mkdir(folder)) throw std::runtime_error("create a fresh synthetic video input directory");
    const VideoFixtures v{folder+"/test-pattern.mp4",folder+"/already-small.mp4",folder+"/damaged-packet.mp4"};
    const QStringList ff{"-hide_banner","-loglevel","error","-nostdin","-n","-filter_threads","1"};
    fixtureCommand(tools,tools.ffmpeg,ff+QStringList{
        "-f","lavfi","-i","testsrc2=size=320x240:rate=25","-f","lavfi","-i","sine=frequency=440:sample_rate=48000",
        "-t","20","-c:v","libx264","-threads:v","1","-preset","ultrafast","-crf","5","-pix_fmt","yuv420p",
        "-c:a","aac","-b:a","96k","-movflags","+faststart",v.roomy});
    if (!negativeControls) return v;
    fixtureCommand(tools,tools.ffmpeg,ff+QStringList{
        "-f","lavfi","-i","testsrc2=size=320x240:rate=30","-t","3",
        "-vf",R"(select=not(mod(n\,3))+not(mod(n\,5)))","-fps_mode","passthrough",
        "-c:v","libx264","-threads:v","1","-preset","veryfast","-crf","48","-pix_fmt","yuv420p",v.compact});
    // Keep the container and early probe intact, but damage a middle video packet.
    const auto json=QJsonDocument::fromJson(fixtureCommand(tools,tools.ffprobe,
        {"-v","error","-select_streams","v:0","-show_packets","-show_entries","packet=pos,size","-of","json",v.roomy}));
    const auto packets=json.object()["packets"].toArray();
    if (packets.size()<61) throw std::runtime_error("synthetic fixture did not yield enough packets");
    const auto packet=packets[60].toObject();
    const auto pos=packet["pos"].toString().toLongLong(), size=packet["size"].toString().toLongLong();
    QFile bad(v.broken);
    if (pos<=0 || size<=0 || !QFile::copy(v.roomy,v.broken) || !bad.open(QIODevice::ReadWrite) ||
        pos>bad.size()-size || !bad.seek(pos) || bad.write(QByteArray(size,'\0'))!=size || !bad.flush())
        throw std::runtime_error("corrupt one packet in the synthetic MP4");
    return v;
}
inline QString compatibleSdrFixture(const media::Tools &tools,const QString &folder) {
    if (!QDir().mkpath(folder)) throw std::runtime_error("create compatibility fixture directory");
    const auto a=folder+"/track-a.srt", b=folder+"/track-b.srt";
    for (const auto &path:{a,b}) {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly) ||
            f.write(path==a ? "1\n00:00:00,300 --> 00:00:01,900\nSubtitle A\n" :
                              "1\n00:00:00,700 --> 00:00:02,400\nSubtitle B\n")<=0)
            throw std::runtime_error("write compatibility subtitle fixture");
    }
    const auto input=folder+"/SDR10-422-5.1.mov";
    fixtureCommand(tools,tools.ffmpeg,{"-hide_banner","-v","error","-nostdin","-n","-filter_threads","1",
        "-f","lavfi","-i","testsrc2=s=640x360:r=25:d=4",
        "-f","lavfi","-i","aevalsrc=0.12*sin(2*PI*440*t)|0.12*sin(2*PI*480*t)|0.10*sin(2*PI*300*t)|0.02*sin(2*PI*60*t)|0.1*sin(2*PI*650*t)|0.1*sin(2*PI*700*t):s=48000:d=4:c=5.1",
        "-i",a,"-i",b,"-map","0:v","-map","1:a","-map","2:s","-map","3:s","-c:v","libx264","-threads:v","2",
        "-preset","ultrafast","-crf","5","-pix_fmt","yuv422p10le","-color_range","tv","-colorspace","bt709",
        "-color_primaries","bt709","-color_trc","bt709","-x264-params","colorprim=bt709:transfer=bt709:colormatrix=bt709",
        "-movflags","+write_colr","-c:a","ac3","-b:a","384k","-c:s","mov_text",input});
    return input;
}
}
