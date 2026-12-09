#include "media/media.h"
#include "image/preview.h"
#include <QColorSpace>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPainter>
#include <QProcess>
#include <QtEndian>
#include <cstdio>
#include <stdexcept>

using namespace phoneshrink;
using namespace phoneshrink::media;
namespace {
void check(bool yes,const QString &name) {
    if (!yes) throw std::runtime_error(name.toStdString());
    std::printf("PASS %s\n",qPrintable(name));
}
void report(bool yes,const QString &name,const Report &r) {
    if (!yes) for (const auto &f:r.checks)
        std::fprintf(stderr,"%d %s: %s\n",int(f.verdict),qPrintable(f.name),qPrintable(f.detail));
    check(yes,name+" "+r.error);
}
bool pass(const Report &r) { return r.mediaValid() && !r.needsReview() && r.sizePass; }
void put(const QString &path,const QByteArray &bytes) {
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly|QIODevice::NewOnly) || file.write(bytes)!=bytes.size())
        throw std::runtime_error("fixture write");
}
QByteArray read(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}
QByteArray be32(quint32 value) {
    QByteArray out(4,Qt::Uninitialized);
    qToBigEndian(value,out.data());
    return out;
}
QByteArray chunk(const QByteArray &name,const QByteArray &data) {
    quint32 crc=0xffffffff;
    for (const auto byte:name+data) {
        crc^=quint8(byte);
        for (int i=0;i<8;++i) crc=(crc>>1)^(crc&1 ? 0xedb88320U : 0);
    }
    return be32(quint32(data.size()))+name+data+be32(~crc);
}
void r2Png(const QDir &dir) {
    const auto chroma=[](const std::initializer_list<quint32> &points) {
        QByteArray data;
        for (const auto v:points) data+=be32(v);
        return chunk("cHRM",data);
    };
    const auto srgbChroma=chroma({31270,32900,64000,33000,30000,60000,15000,6000});
    const auto p3Chroma=chroma({31270,32900,68000,32000,26500,69000,15000,6000});
    const auto linear=chunk("gAMA",be32(100000));
    const auto srgb=chunk("sRGB",QByteArray(1,'\0'));
    const auto icc=chunk("iCCP",QByteArray("Display P3\0\0",12)+
        qCompress(QColorSpace(QColorSpace::DisplayP3).iccProfile()).mid(4));
    const auto cicpLinear=chunk("cICP",QByteArray::fromHex("01080001"));
    const auto cicpSrgb=chunk("cICP",QByteArray::fromHex("010d0001"));
    const auto cicpP3=chunk("cICP",QByteArray::fromHex("0c0d0001"));
    const auto cicpP3Linear=chunk("cICP",QByteArray::fromHex("0c080001"));
    const auto cicpBt2020=chunk("cICP",QByteArray::fromHex("090e0001"));
    const auto cicpGamma22=chunk("cICP",QByteArray::fromHex("01040001"));
    const auto cicpGamma28=chunk("cICP",QByteArray::fromHex("01050001"));
    const auto cicpPq=chunk("cICP",QByteArray::fromHex("09100001"));
    const auto cicpHlg=chunk("cICP",QByteArray::fromHex("09120001"));
    const auto narrowLinear=chunk("cICP",QByteArray::fromHex("01080000"));
    // Valid libpng cHRM (non-degenerate triangle in [0,1]) with blue_y=0, which makes xyY->XYZ
    // undefined so QColorSpace rejects it as invalid.
    const auto invalidChroma=chroma({31270,32900,64000,33000,30000,60000,15000,0});
    // Valid 128-byte ICC header accepted by libpng, but Lab PCS / empty tag table unsupported by Qt QColorSpace.
    QByteArray unsupportedIccBytes=QColorSpace(QColorSpace::DisplayP3).iccProfile();
    unsupportedIccBytes.replace(20,4,"Lab ");
    unsupportedIccBytes.replace(128,4,QByteArray(4,'\0'));
    const auto badIcc=chunk("iCCP",QByteArray("Unsupported\0\0",13)+qCompress(unsupportedIccBytes).mid(4));
    image::Cancel cancel=false;
    const auto test=[&](const QString &name,const QByteArray &description,const QColor &src,const QColor &expect,
                        bool limited=false,bool tagged=true) {
        const auto path=dir.filePath(name+".png");
        QByteArray row(1,'\0');
        for (int x=0;x<8;++x) {
            row+=char(src.red()); row+=char(src.green()); row+=char(src.blue()); row+=char(src.alpha());
        }
        const auto png=QByteArray::fromHex("89504e470d0a1a0a")+
            chunk("IHDR",be32(8)+be32(8)+QByteArray::fromHex("0806000000"))+description+
            chunk("IDAT",qCompress(row.repeated(8),0).mid(4))+chunk("IEND",{});
        put(path,png);
        const auto frames=image::readPreview(path,image::Format::Png,{4,4},{3,3},cancel);
        check(frames.fit.size()==QSize(4,4) && frames.detail.size()==QSize(3,3),name+" fit & original-sized crop");
        const auto match=[&](const QColor &c) {
            return std::abs(c.red()-expect.red())<=1 && std::abs(c.green()-expect.green())<=1 &&
                   std::abs(c.blue()-expect.blue())<=1 && c.alpha()==expect.alpha();
        };
        const auto a=frames.fit.pixelColor(0,0), b=frames.detail.pixelColor(0,0);
        std::printf("%s: fitRGBA=%08lx detailRGBA=%08lx\n",qPrintable(name),static_cast<unsigned long>(a.rgba()),
            static_cast<unsigned long>(b.rgba()));
        check(match(a) && match(b) && read(path)==png,name+" fit/crop RGBA; source unchanged");
        const QColorSpace output=tagged ? QColorSpace(QColorSpace::SRgb) : QColorSpace{};
        check(frames.colorLimited==limited && frames.fit.colorSpace()==output && frames.detail.colorSpace()==output,
              name+" preview color status and output tag");
        check(frames.fit.scaled(96,96).save(dir.filePath(name+"-fit.png")) &&
              frames.detail.scaled(96,96).save(dir.filePath(name+"-detail.png")),name+" write preview evidence");
    };
    const QColor gray(128,128,128,163), p3(210,100,80,227), saturatedGreen(60,210,70,255);
    const QColor displayGray(188,188,188,163);
    const auto p3Result=QColorSpace(QColorSpace::DisplayP3).transformationToColorSpace(QColorSpace::SRgb).map(p3);
    const auto p3GreenResult=QColorSpace(QColorSpace::DisplayP3).transformationToColorSpace(QColorSpace::SRgb).map(saturatedGreen);
    const auto p3LinearResult=QColorSpace(QColorSpace::Primaries::DciP3D65,QColorSpace::TransferFunction::Linear)
        .transformationToColorSpace(QColorSpace::SRgb).map(p3);
    const auto bt2020Result=QColorSpace(QColorSpace::Primaries::Bt2020,QColorSpace::TransferFunction::Bt2020)
        .transformationToColorSpace(QColorSpace::SRgb).map(p3);
    const auto gamma22Result=QColorSpace(QColorSpace::Primaries::SRgb,QColorSpace::TransferFunction::Gamma,2.2f)
        .transformationToColorSpace(QColorSpace::SRgb).map(gray);
    const auto gamma28Result=QColorSpace(QColorSpace::Primaries::SRgb,QColorSpace::TransferFunction::Gamma,2.8f)
        .transformationToColorSpace(QColorSpace::SRgb).map(gray);
    test("r2-linear-rgb",srgbChroma+linear,gray,displayGray);
    test("r2-gamma-only",linear,gray,displayGray);
    test("r2-srgb",srgb+srgbChroma+linear,gray,gray);
    test("r2-chroma-only",p3Chroma,p3,p3Result);
    test("r2-icc-first",icc+srgbChroma+linear,p3,p3Result);
    test("r2-no-color",{},p3,p3,false,false);
    test("s04-cicp-linear",cicpLinear,gray,displayGray);
    test("s04-cicp-before-srgb",cicpLinear+srgb,gray,displayGray);
    // R6-22: Supported full-range RGB cICP tuples (sRGB, Display P3, Linear P3, BT.2020, Gamma 2.2/2.8).
    test("r6-cicp-srgb",cicpSrgb,gray,gray);
    test("r6-cicp-p3",cicpP3,p3,p3Result);
    test("r6-cicp-p3-green",cicpP3,saturatedGreen,p3GreenResult);
    check(p3GreenResult!=saturatedGreen,"r6-cicp-p3-green actually transforms P3->sRGB");
    test("r6-cicp-p3-linear",cicpP3Linear,p3,p3LinearResult);
    test("r6-cicp-bt2020",cicpBt2020,p3,bt2020Result);
    test("r6-cicp-gamma22",cicpGamma22,gray,gamma22Result);
    test("r6-cicp-gamma28",cicpGamma28,gray,gamma28Result);
    // R6-22: Unsupported cICP (PQ/HLG/narrow) must NEVER have colorLimited suppressed by sRGB/gAMA/cHRM.
    test("s04-cicp-icc-fallback",cicpPq+icc,p3,p3Result,true,true);
    test("s04-cicp-gamma-fallback",cicpPq+linear,gray,gray,true,false);
    test("s04-cicp-srgb-fallback",cicpPq+srgb,gray,gray,true,false);
    test("r6-cicp-hlg-srgb",cicpHlg+srgb,gray,gray,true,false);
    test("s04-cicp-pq-limited",cicpPq,gray,gray,true,false);
    test("s04-cicp-narrow-limited",narrowLinear,gray,gray,true,false);
    // R6-22: Unsupported iCCP or invalid cHRM without gAMA must flag colorLimited without mislabeling SRgb.
    test("r6-invalid-iccp",badIcc,p3,p3,true,false);
    test("r6-invalid-chrm-only",invalidChroma,p3,p3,true,false);
    // R6.1: Unsupported iCCP or invalid cHRM paired with fallback sRGB/gAMA/cHRM may render best-effort
    // but must still report colorLimited == true.
    test("r61-invalid-iccp-gamma",badIcc+linear,gray,displayGray,true,true);
    test("r61-invalid-iccp-srgb",badIcc+srgb,gray,gray,true,true);
    test("r61-invalid-iccp-chrm",badIcc+p3Chroma,p3,p3Result,true,true);
    test("r61-invalid-chrm-gamma",invalidChroma+linear,gray,displayGray,true,true);
    // R6-20: PNG with eXIf Orientation=0 or out-of-range Orientation=9 still previews cleanly.
    const auto exifOrientation0=chunk("eXIf",QByteArray::fromHex("49492a0008000000010012010300010000000000000000000000"));
    const auto exifOrientation9=chunk("eXIf",QByteArray::fromHex("49492a0008000000010012010300010000000900000000000000"));
    test("r6-png-exif-0",exifOrientation0,p3,p3,false,false);
    test("r6-png-exif-9",exifOrientation9,p3,p3,false,false);

    // R6-23: 16-bit linear PNG dark values (e.g. 128/65535) must preserve shadow precision instead of crushing to 0.
    {
        const auto be16=[](quint16 v) {
            QByteArray out(2,Qt::Uninitialized);
            qToBigEndian(v,out.data());
            return out;
        };
        const auto expect128=QColorSpace(QColorSpace::SRgbLinear)
            .transformationToColorSpace(QColorSpace::SRgb).map(QRgba64::fromRgba64(128,128,128,65535));
        check(expect128.red8()>0,"Qt 16-bit linear 128 reference is non-zero");

        QByteArray rgba16Row(1,'\0');
        for (int x=0;x<8;++x) rgba16Row+=be16(128)+be16(128)+be16(128)+be16(65535);
        const auto linear16Rgba=QByteArray::fromHex("89504e470d0a1a0a")+
            chunk("IHDR",be32(8)+be32(8)+QByteArray::fromHex("1006000000"))+cicpLinear+
            chunk("IDAT",qCompress(rgba16Row.repeated(8),0).mid(4))+chunk("IEND",{});
        const auto rgba16Path=dir.filePath("r6-linear-16bit-dark.png");
        put(rgba16Path,linear16Rgba);
        const auto f16=image::readPreview(rgba16Path,image::Format::Png,{4,4},{3,3},cancel);
        const auto p16=f16.fit.pixelColor(0,0);
        const auto d16=f16.detail.pixelColor(0,0);
        std::printf("r6-linear-16bit-dark: fit=(%d,%d,%d,%d) expect=%d\n",
                    p16.red(),p16.green(),p16.blue(),p16.alpha(),expect128.red8());
        check(!f16.fit.isNull() && !f16.colorLimited && f16.fit.colorSpace()==QColorSpace::SRgb &&
              p16.red()>0 && std::abs(p16.red()-expect128.red8())<=1 && p16.alpha()==255 &&
              std::abs(d16.red()-expect128.red8())<=1 && d16.alpha()==255,
              "r6-linear-16bit-dark shadow precision preserved");

        // 16-bit opaque RGB (no alpha channel -> filler must be 0xffff, not 0xff!).
        QByteArray rgb16Row(1,'\0');
        for (int x=0;x<8;++x) rgb16Row+=be16(128)+be16(128)+be16(128);
        const auto linear16Rgb=QByteArray::fromHex("89504e470d0a1a0a")+
            chunk("IHDR",be32(8)+be32(8)+QByteArray::fromHex("1002000000"))+cicpLinear+
            chunk("IDAT",qCompress(rgb16Row.repeated(8),0).mid(4))+chunk("IEND",{});
        const auto rgb16Path=dir.filePath("r6-linear-16bit-rgb-opaque.png");
        put(rgb16Path,linear16Rgb);
        const auto f16Rgb=image::readPreview(rgb16Path,image::Format::Png,{4,4},{3,3},cancel);
        const auto p16Rgb=f16Rgb.fit.pixelColor(0,0);
        check(!f16Rgb.fit.isNull() && !f16Rgb.colorLimited &&
              std::abs(p16Rgb.red()-expect128.red8())<=1 && p16Rgb.alpha()==255,
              "r6-linear-16bit-rgb-opaque keeps full alpha and shadow precision");

        // 16-bit Gray+Alpha with linear gAMA + cHRM (exercises Format_Grayscale16 color transform + 16->8 alpha).
        QByteArray gray16Row(1,'\0');
        for (int x=0;x<8;++x) gray16Row+=be16(128)+be16(32768);
        const auto linear16Gray=QByteArray::fromHex("89504e470d0a1a0a")+
            chunk("IHDR",be32(8)+be32(8)+QByteArray::fromHex("1004000000"))+srgbChroma+linear+
            chunk("IDAT",qCompress(gray16Row.repeated(8),0).mid(4))+chunk("IEND",{});
        const auto gray16Path=dir.filePath("r6-linear-16bit-gray-alpha.png");
        put(gray16Path,linear16Gray);
        const auto f16Gray=image::readPreview(gray16Path,image::Format::Png,{4,4},{3,3},cancel);
        const auto p16Gray=f16Gray.fit.pixelColor(0,0);
        check(!f16Gray.fit.isNull() && !f16Gray.colorLimited &&
              p16Gray.red()>0 && std::abs(p16Gray.red()-expect128.red8())<=1 &&
              std::abs(p16Gray.alpha()-128)<=1,
              "r6-linear-16bit-gray-alpha preserves shadow precision and alpha");

        // 16-bit without color transform uses png_set_scale_16 (0x00ff -> 1 instead of strip_16 -> 0).
        QByteArray scale16Row(1,'\0');
        for (int x=0;x<8;++x) scale16Row+=be16(0x00ff)+be16(0x00ff)+be16(0x00ff)+be16(0xffff);
        const auto srgb16=QByteArray::fromHex("89504e470d0a1a0a")+
            chunk("IHDR",be32(8)+be32(8)+QByteArray::fromHex("1006000000"))+cicpSrgb+
            chunk("IDAT",qCompress(scale16Row.repeated(8),0).mid(4))+chunk("IEND",{});
        const auto srgb16Path=dir.filePath("r6-srgb-16bit-scale.png");
        put(srgb16Path,srgb16);
        const auto fScale=image::readPreview(srgb16Path,image::Format::Png,{4,4},{3,3},cancel);
        const auto pScale=fScale.fit.pixelColor(0,0);
        check(!fScale.fit.isNull() && !fScale.colorLimited && pScale.red()==1 && pScale.alpha()==255,
              "r6-srgb-16bit-scale uses accurate png_set_scale_16 rounding");
    }

    // S03: Standard PNG HDR metadata (mDCV/cLLI), recoverable libpng warnings, and true decode/structure errors.
    {
        const auto be16=[](quint16 v) {
            QByteArray out(2,Qt::Uninitialized);
            qToBigEndian(v,out.data());
            return out;
        };
        const QByteArray mdcv=chunk("mDCV",
            be16(35400)+be16(14600)+be16(8500)+be16(39850)+be16(6550)+be16(2300)+
            be16(15635)+be16(16450)+be32(10000000)+be32(50));
        const QByteArray clli=chunk("cLLI",be32(10000000)+be32(4000000));
        // Standard HDR metadata flags colorLimited while preserving best-effort color management.
        test("s03-mdcv-only",mdcv,p3,p3,true,false);
        test("s03-clli-only",clli,p3,p3,true,false);
        test("s03-mdcv-with-cicp-srgb",mdcv+cicpSrgb,gray,gray,true,true);
        test("s03-mdcv-with-p3-icc",mdcv+icc,p3,p3Result,true,true);
        test("s03-clli-with-p3-icc",clli+icc,p3,p3Result,true,true);

        // Harmless recoverable libpng warnings must NOT trigger fatal longjmp:
        // 1) Valid Display P3 iCCP whose ICC header intent byte is out of range (libpng warns & keeps iCCP).
        QByteArray warnP3Icc=QColorSpace(QColorSpace::DisplayP3).iccProfile();
        check(warnP3Icc.size()>70,"DisplayP3 ICC size for intent warning fixture");
        warnP3Icc[67]=char(9);
        const auto warnIccChunk=chunk("iCCP",QByteArray("Display P3\0\0",12)+qCompress(warnP3Icc).mid(4));
        test("s03-warn-iccp-intent",warnIccChunk,p3,p3Result,false,true);
        // 2) Duplicate sRGB chunk triggers recoverable "sRGB: duplicate" warning.
        test("s03-warn-dup-srgb",srgb+srgb,gray,gray,false,true);
        // 3) Malformed short iCCP discarded by libpng with warning still previews best-effort and flags colorLimited.
        const auto shortIcc=chunk("iCCP",QByteArray("BadShort\0\0",10)+qCompress(QByteArray(32,'\0')).mid(4));
        test("s03-warn-discarded-iccp",shortIcc,p3,p3,true,false);

        // Truly unreadable / damaged PNGs must STILL fail cleanly!
        QByteArray row(1,'\0');
        for (int x=0;x<8;++x) { row+=char(p3.red()); row+=char(p3.green()); row+=char(p3.blue()); row+=char(p3.alpha()); }
        const QByteArray ihdr=chunk("IHDR",be32(8)+be32(8)+QByteArray::fromHex("0806000000"));
        const QByteArray goodIdat=chunk("IDAT",qCompress(row.repeated(8),0).mid(4));
        const QByteArray iend=chunk("IEND",{});
        const QByteArray sig=QByteArray::fromHex("89504e470d0a1a0a");

        auto badIdatCrc=goodIdat;
        badIdatCrc[badIdatCrc.size()-1]=char(badIdatCrc.back()^0xff);
        const auto badIdatPath=dir.filePath("s03-bad-idat-crc.png");
        put(badIdatPath,sig+ihdr+badIdatCrc+iend);
        const auto badIdatRes=image::readPreview(badIdatPath,image::Format::Png,{4,4},{3,3},cancel);
        check(badIdatRes.fit.isNull() && badIdatRes.detail.isNull(),"s03-bad-idat-crc must fail");

        auto badSrgbCrc=srgb;
        badSrgbCrc[badSrgbCrc.size()-1]=char(badSrgbCrc.back()^0xff);
        const auto badAncPath=dir.filePath("s03-bad-ancillary-crc.png");
        put(badAncPath,sig+ihdr+badSrgbCrc+goodIdat+iend);
        const auto badAncRes=image::readPreview(badAncPath,image::Format::Png,{4,4},{3,3},cancel);
        check(badAncRes.fit.isNull() && badAncRes.detail.isNull(),"s03-bad-ancillary-crc must fail");

        const auto truncPath=dir.filePath("s03-truncated-idat.png");
        put(truncPath,sig+ihdr+goodIdat.first(goodIdat.size()/2));
        const auto truncRes=image::readPreview(truncPath,image::Format::Png,{4,4},{3,3},cancel);
        check(truncRes.fit.isNull() && truncRes.detail.isNull(),"s03-truncated-idat must fail");

        const auto corruptZlibPath=dir.filePath("s03-corrupt-zlib.png");
        put(corruptZlibPath,sig+ihdr+chunk("IDAT",QByteArray(32,'Z'))+iend);
        const auto corruptZlibRes=image::readPreview(corruptZlibPath,image::Format::Png,{4,4},{3,3},cancel);
        check(corruptZlibRes.fit.isNull() && corruptZlibRes.detail.isNull(),"s03-corrupt-zlib must fail");
    }
}
Tools isolatedTools(const QDir &dir) {
    auto tools=Tools::locate();
    tools.workRoot=dir.filePath("work");
    tools.workspace=dir.filePath("work/runtime");
    for (const auto &d:{tools.workspace,tools.workRoot+"/tmp",tools.workRoot+"/home"}) QDir().mkpath(d);
    return tools;
}

void trialAspect(const QDir &dir, QString reviewSource) {
    const auto tools=isolatedTools(dir);
    const auto ff=[&](const QStringList &args) {
        QProcess p;
        p.setProcessEnvironment(tools.environment());
        p.setWorkingDirectory(dir.path());
        p.start(tools.ffmpeg,QStringList{"-hide_banner","-v","error","-nostdin","-n"}+args);
        check(p.waitForFinished(15000) && p.exitStatus()==QProcess::NormalExit && !p.exitCode(),
              "create fixture: "+QString::fromUtf8(p.readAllStandardError()));
    };
    const auto wide=dir.filePath("wide.mp4"), square=dir.filePath("square-pixels.mp4"),
        rotated=dir.filePath("wide-rotated.mp4"), portraitSrc=dir.filePath("portrait-720x1280.mp4"),
        hd=dir.filePath("hd-1280x720.mp4");
    ff({"-f","lavfi","-i","testsrc2=s=320x180:r=25:d=2","-vf","setsar=2/1",
        "-c:v","libx264","-pix_fmt","yuv420p","-crf","6",wide});
    ff({"-f","lavfi","-i","color=s=640x360:r=25:d=1","-vf",
        "drawbox=0:0:320:180:red:t=fill,drawbox=320:0:320:180:lime:t=fill,"
        "drawbox=0:180:320:180:blue:t=fill,drawbox=320:180:320:180:yellow:t=fill,setsar=1",
        "-c:v","libx264","-pix_fmt","yuv420p",square});
    ff({"-display_rotation:v:0","90","-i",wide,"-c","copy","-metadata:s:v:0","rotate=90",rotated});
    ff({"-f","lavfi","-i","color=s=720x1280:r=25:d=1","-vf","setsar=1",
        "-c:v","libx264","-preset","ultrafast","-pix_fmt","yuv420p",portraitSrc});
    ff({"-f","lavfi","-i","color=s=1280x720:r=25:d=1","-vf","setsar=1",
        "-c:v","libx264","-preset","ultrafast","-pix_fmt","yuv420p",hd});

    Engine engine(tools);
    Cancel cancel=false;
    const auto still=[&](const QString &path, double second, QSize size, bool native, const QString &label) {
        QString error;
        const auto frame=QImage::fromData(engine.still(path,"h264",second,cancel,error,native));
        check(frame.size()==size,QString("%1: %2x%3 (expected %4x%5) %6").arg(label)
              .arg(frame.width()).arg(frame.height()).arg(size.width()).arg(size.height()).arg(error));
        return frame;
    };
    const auto fit=still(wide,0.6,{960,270},false,"SAR 2:1 fit (32:9)");
    still(wide,0.6,{640,180},true,"SAR 2:1 detail preserves 32:9 display aspect");
    still(square,0.6,{960,540},false,"SAR 1:1 fit");
    still(square,0.6,{640,360},true,"SAR 1:1 native detail");
    still(hd,0.6,{960,720},true,"1280x720 centered native crop capped at 960");
    still(portraitSrc,0.6,{540,960},false,"9:16 portrait fit uses 960 long edge");
    const auto portrait=still(rotated,0.6,{270,960},false,"SAR 2:1 with 90-degree rotation (9:32)");
    still(rotated,0.6,{180,640},true,"SAR 2:1 rotated detail preserves 9:32 display aspect");
    const auto reference=fit.transformed(QTransform().rotate(-90)).scaled(portrait.size());
    // Sample away from edges and allow for the different scaling order.
    bool correctOrientation=true;
    for (int y:{1,3,5,7}) for (int x:{1,3,5,7}) {
        const QPoint p(portrait.width()*x/8,portrait.height()*y/8);
        const auto a=portrait.pixelColor(p), b=reference.pixelColor(p);
        correctOrientation&=qAbs(a.red()-b.red())<=25 && qAbs(a.green()-b.green())<=25 &&
              qAbs(a.blue()-b.blue())<=25;
    }
    check(correctOrientation,"rotated preview follows display matrix");

    if (reviewSource.isEmpty()) reviewSource=wide;
    const auto info=engine.inspect(reviewSource,cancel);
    check(info.ok(),info.error);
    Settings s; s.encoder="libx264"; s.player=Player::Local;
    const Capabilities caps{{"libx264","CPU","fixture",true,false}};
    const auto plan=engine.makePlan(info,s,caps);
    check(plan.valid(),plan.error);
    const Clip clip{0.2,1};
    const auto result=engine.encode(info,plan,clip,cancel);
    check(result.finished(),"encode real trial: "+result.error);
    const auto source=still(info.path,clip.start+0.4,{960,270},false,"trial source fit");
    const auto output=still(result.path,0.4,{960,270},false,"trial output fit");
    still(result.path,0.4,{640,180},true,"trial output detail preserves 32:9 display aspect");
    QImage pair(1928,270,QImage::Format_RGB32);
    pair.fill(QColor("#1b222c"));
    QPainter painter(&pair);
    painter.drawImage(0,0,source);
    painter.drawImage(968,0,output);
    painter.end();
    const auto evidence=dir.filePath("trial-fit-pair.png");
    check(pair.save(evidence),evidence);
}

void run(const QDir &dir) {
    const auto tools=isolatedTools(dir);
    Engine engine(tools);
    Cancel cancel=false;
    const auto file=[&](const QString &s){return dir.filePath(s);};
    const auto ff=[&](const QStringList &args) {
        QProcess p;
        p.setWorkingDirectory(dir.path());
        p.setProcessEnvironment(tools.environment());
        p.start(tools.ffmpeg,QStringList{"-hide_banner","-v","error","-nostdin","-n"}+args);
        if (!p.waitForFinished(30000) || p.exitStatus()!=QProcess::NormalExit || p.exitCode()!=0)
            throw std::runtime_error(p.readAllStandardError().toStdString());
    };
    const auto video=QStringList{"-f","lavfi","-i","testsrc2=s=320x240:r=25:d=2"};
    const auto tone=[](int hz){return QStringList{"-f","lavfi","-i",QString("sine=f=%1:r=48000:d=2").arg(hz)};};
    ff(video+tone(440)+QStringList{"-c:v","libx264","-crf","6","-pix_fmt","yuv420p","-c:a","aac","base.mp4"});
    ff(QStringList{"-i","base.mp4"}+tone(880)+QStringList{"-map","0:v","-map","1:a","-c:v","copy","-c:a","aac","tone880.mp4"});
    ff({"-i","base.mp4","-i","tone880.mp4","-map","0:v","-map","0:a","-map","1:a","-c","copy","two.mp4"});
    ff({"-i","base.mp4","-map","0:v","-map","0:a","-c","copy","-movflags","+use_metadata_tags",
        "-metadata","com.apple.quicktime.location.ISO6709=+00.0000+000.0000/","gps.mp4"});
    ff({"-i","base.mp4","-c","copy","-movflags","+use_metadata_tags",
        "-metadata","com.apple.quicktime.location.ISO6709=+01.0000+000.0000/","gps-other.mp4"});
    put(file("chapters.txt"),";FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=1000\ntitle=One\n"
       "[CHAPTER]\nTIMEBASE=1/1000\nSTART=1000\nEND=2000\ntitle=Two\n");
    put(file("chapters-other.txt"),";FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=1000\ntitle=One\n"
       "[CHAPTER]\nTIMEBASE=1/1000\nSTART=1000\nEND=2000\ntitle=Different\n");
    ff({"-i","base.mp4","-i","chapters.txt","-map_chapters","1","-c","copy","chapters.mp4"});
    ff({"-i","base.mp4","-i","chapters-other.txt","-map_chapters","1","-c","copy","chapters-other.mp4"});
    Settings s; s.encoder="libx264"; s.player=Player::Local; s.audio=Audio::Copy;
    const Capabilities caps{{"libx264","CPU","fixture",true,false}};
    const auto inspect=[&](const QString &path) { auto i=engine.inspect(file(path),cancel); if (!i.ok()) throw std::runtime_error(i.error.toStdString()); return i; };
    const auto make=[&](const Info &i,Settings settings) { return engine.encode(i,engine.makePlan(i,settings,caps),{},cancel); };
    const auto base=inspect("base.mp4"), chap=inspect("chapters.mp4"), other=inspect("chapters-other.mp4");
    const auto encoded=make(base,s), chaptered=make(chap,s), changed=make(other,s);
    report(pass(encoded.report),"04 ordinary video",encoded.report);
    report(pass(chaptered.report),"04 two linked chapters",chaptered.report);
    check(engine.inspect(chaptered.path,cancel).chapters.size()==2,"04 chapters preserved in output MP4");
    auto no=s; no.metadata=false;
    auto stripped=make(chap,no);
    report(pass(stripped.report) && engine.inspect(stripped.path,cancel).chapters.isEmpty(),"04 explicitly omit chapters",stripped.report);

    const auto gps=inspect("gps.mp4");
    auto located=make(gps,s);
    report(pass(located.report),"12 standard QuickTime key retained",located.report);
    check(!engine.inspect(located.path,cancel).format["tags"].toObject()["com.apple.quicktime.location.ISO6709"].toString().isEmpty(),
          "12 location tag kept when metadata=true");
    const auto privateOutput=make(gps,no);
    report(pass(privateOutput.report),"12 location disabled and gone",privateOutput.report);
    check(engine.inspect(privateOutput.path,cancel).format["tags"].toObject()["com.apple.quicktime.location.ISO6709"].toString().isEmpty(),
          "12 location tag stripped when metadata=false");

    auto aac=s; aac.audio=Audio::AAC;
    const auto reencoded=make(base,aac);
    report(pass(reencoded.report),"13 explicit AAC encode",reencoded.report);
    const auto two=inspect("two.mp4");
    const auto duo=make(two,s);
    report(pass(duo.report) && engine.inspect(duo.path,cancel).tracksOf("audio").size()==2,"13 both audio tracks preserved",duo.report);
    auto clip=engine.encode(base,engine.makePlan(base,s,caps),Clip{0.2,1},cancel);
    check(clip.finished() && QFile::exists(clip.path),"06/13 trial uses AAC re-encode");
    const auto trialPath=clip.path;
    clip.owned.reset();
    check(!QFile::exists(trialPath),"06 trial output removed when lease closes");

    auto compatible=s;
    compatible.audio=Audio::Compatible;
    for (const auto *ext:{"mkv","mov","ts"}) ff({"-i","base.mp4","-map","0","-c","copy",QString("same.")+ext});
    for (const auto *name:{"base.mp4","same.mov","same.ts","same.mkv"}) {
        const auto in=inspect(name);
        const auto out=make(in,compatible);
        report(out.finished() && out.report.mediaValid() && out.report.sizePass,QString("R2-06 ")+name+" copy",out.report);
    }
    const auto mkv=inspect("same.mkv");
    const auto strictMkv=make(mkv,s);
    report(strictMkv.finished() && strictMkv.report.mediaValid(),"R2-06 explicit copy succeeds on MKV",strictMkv.report);

    image::Cancel ic=false;
    QImage sample(401,277,QImage::Format_RGBA8888);
    sample.fill(QColor(210,100,80,227)); sample.setColorSpace(QColorSpace::DisplayP3);
    const auto convert=[&](const QString &ext,image::Format format) {
        const auto path=file("display-p3."+ext);
        check(sample.save(path,nullptr,95),"07 make Display P3 "+ext);
        const QImage reference=QImage(path).convertedToColorSpace(QColorSpace::SRgb);
        const auto result=image::readPreview(path,format,{240,160},{100,70},ic);
        for (const auto &frame:{result.fit,result.detail}) {
            const auto expect=reference.pixelColor(20,20), shown=frame.isNull() ? QColor{} : frame.pixelColor(20,20);
            check(!frame.isNull() && frame.colorSpace()==QColorSpace::SRgb &&
                std::abs(expect.red()-shown.red())<=2 && std::abs(expect.green()-shown.green())<=2 &&
                std::abs(expect.blue()-shown.blue())<=2 && expect.alpha()==shown.alpha(),"07 correct pixels and profile "+ext);
        }
    };
    convert("png",image::Format::Png); convert("jpg",image::Format::Jpeg);
    sample.setColorSpace({});
    const auto plain=file("no-icc.png");
    check(sample.save(plain),"07 ordinary PNG fixture");
    const auto ordinary=image::readPreview(plain,image::Format::Png,{240,160},{100,70},ic);
    check(!ordinary.fit.isNull() && !ordinary.fit.colorSpace().isValid() &&
        ordinary.fit.pixelColor(20,20)==QColor(210,100,80,227),"07 ordinary pixels unchanged");
    r2Png(dir);
}
}
int main(int argc,char **argv) {
    QCoreApplication app(argc,argv);
    const auto args=app.arguments();
    const bool trial=(args.size()==3 || args.size()==4) && args[2]=="--trial-aspect";
    const bool png=args.size()==3 && args[2]=="--png-preview-colors";
    if ((!trial && !png && args.size()!=2) || !QDir().mkpath(args[1])) return 2;
    try {
        const QDir dir(QFileInfo(args[1]).absoluteFilePath());
        if (trial) trialAspect(dir,args.size()==4 ? QFileInfo(args[3]).absoluteFilePath() : QString{});
        else if (png) r2Png(dir);
        else run(dir);
    }
    catch (const std::exception &e) { std::fprintf(stderr,"FAIL %s\n",e.what()); return 1; }
}
