#include "image/detail.h"
#include "image/image.h"
#include "image/preview.h"
#include "s01_paths.h"
#include <QTemporaryDir>
#include <QColorSpace>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QImageReader>
#include <QJsonDocument>
#include <QPainter>
#include <QThread>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <thread>
#include <jpeglib.h>
#include <zlib.h>

using namespace phoneshrink::image;
using namespace Qt::StringLiterals;
namespace {
void require(bool good, const QString &message) {
    if (!good) throw std::runtime_error(message.toStdString());
}
void write(const QString &path, QByteArrayView bytes) {
    QFile f(path);
    require(f.open(QIODevice::WriteOnly|QIODevice::NewOnly) && f.write(bytes.data(),bytes.size())==bytes.size() &&
        f.flush(),u"Cannot write "_s+path);
}
QByteArray read(const QString &path) {
    QFile f(path);
    require(f.open(QIODevice::ReadOnly),u"Cannot read "_s+path);
    return f.readAll();
}
template<class T> QByteArray be(T value) {
    QByteArray b(sizeof(T),'\0');
    qToBigEndian(value,b.data());
    return b;
}
QByteArray exifTiff(quint16 orientation=6) {
    // Little-endian TIFF: IFD0 Orientation and an ExifIFD pointer;
    // ExifIFD has DateTimeOriginal. Offsets are relative to "II".
    QByteArray value(2,'\0');
    qToLittleEndian(orientation,value.data());
    return QByteArray::fromHex("49492a0008000000"
                               "02001201030001000000")+value+
           QByteArray::fromHex("000069870400010000002600000000000000"
                               "010003900200140000003800000000000000")
           +QByteArray("2026:11:28 12:34:56\0",20);
}
QByteArray exifTiffDuplicateOrientation(quint16 first, quint16 second) {
    QByteArray a(2,'\0'), b(2,'\0');
    qToLittleEndian(first,a.data());
    qToLittleEndian(second,b.data());
    return QByteArray::fromHex("49492a0008000000"
                               "02001201030001000000")+a+
           QByteArray::fromHex("00001201030001000000")+b+
           QByteArray::fromHex("000000000000");
}
QByteArray xmpPacket(QByteArrayView declarations, QByteArrayView properties) {
    QByteArray xml="<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF "
                   "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\"><rdf:Description rdf:about=\"\" ";
    return xml+declarations+" "+properties+"/></rdf:RDF></x:xmpmeta>";
}
QByteArray xmpMarker(QByteArrayView packet) {
    return QByteArray("http://ns.adobe.com/xap/1.0/\0",29)+packet;
}
QByteArray marker(int id, QByteArrayView payload) {
    return QByteArray("\xff",1)+char(id)+be(quint16(payload.size()+2))+payload;
}
QImage scene(bool details) {
    QImage im(1320,880,QImage::Format_RGB888);
    quint32 seed=0x91c7b8e1;
    for (int y=0;y<im.height();++y) {
        auto *row=im.scanLine(y);
        for (int x=0;x<im.width();++x) {
            seed=seed*1664525u+1013904223u;
            const double t=double(y)/im.height(), s=double(x)/im.width();
            const int grain=int(seed>>28)-8;
            const double ridge=.47+.08*std::sin(s*14)+.035*std::sin(s*37);
            const bool land=t>ridge;
            const int wave=std::sin(x*.04+y*.18)*4;
            const auto channel=[&](double v){return uchar(qBound(0,int(v),255));};
            if (details) {
                const int brushed=((x*3+y*19)%47<4 ? 17 : 0)+grain;
                row[3*x]=channel(228-72*t-22*s+brushed);
                row[3*x+1]=channel(214-62*t-17*s+brushed);
                row[3*x+2]=channel(180-51*t-9*s+brushed);
            } else {
                const double light=46*std::exp(-35*((s-.35)*(s-.35)+(t-.29)*(t-.29)));
                row[3*x]=channel(land?15+48*t+wave+grain:78+92*t+light+grain/2);
                row[3*x+1]=channel(land?57+60*t+wave+grain:121+90*t+light*.7+grain/2);
                row[3*x+2]=channel(land?63+45*t+wave+grain:149+71*t+light*.3+grain/2);
            }
        }
    }
    QPainter p(&im);
    p.setRenderHint(QPainter::Antialiasing);
    if (details) {
        p.fillRect(QRect(270,202,880,450),QColor(18,40,46));
        for (int i=0;i<38;++i) {
            QColor stripe=i%4==0?QColor(230,94,59):i%4==2?QColor(220,204,157):QColor(65,137,141);
            p.fillRect(QRect(320+i*19,415,1+i%5,125+(i*11)%56),stripe);
        }
        p.setPen(QColor(244,221,171));
        p.setFont(QFont("Segoe UI",32,QFont::DemiBold));
        p.drawText(318,307,u"FIELD STATION 07"_s);
        p.setFont(QFont("Segoe UI",11));
        p.drawText(320,352,u"48° 16′ N   ·   142° 05′ E    /    OBSERVATION LOG"_s);
        for (int i=0;i<20;++i) {
            p.setPen(QColor(128+i*5,87+i*4,59+i*2));
            p.drawLine(239+i*21,657,343+i*21,811);
        }
    } else {
        for (int i=0;i<80;++i) {
            const int x=130+i*13, y=530+int(29*std::sin(i*.34))+(i*29)%32;
            const int h=16+(i*9)%37;
            p.setBrush(QColor(15,32+(i%9)*3,36+i%12));
            p.setPen(Qt::NoPen);
            p.drawPolygon(QPolygon{{x-2-h/5,y},{x,y-h},{x+2+h/5,y}});
        }
        p.setPen(QPen(QColor(212,184,125),2));
        p.drawLine(330,678,750,665);
        p.setPen(QPen(QColor(229,211,167),1));
        p.drawLine(405,690,682,686);
    }
    return im;
}
QByteArray encodeJpeg(const QImage &image, const QList<QPair<int,QByteArray>> &markers, bool progressive) {
    jpeg_compress_struct c{};
    jpeg_error_mgr err{};
    c.err=jpeg_std_error(&err);
    jpeg_create_compress(&c);
    unsigned char *data=nullptr;
    unsigned long size=0;
    jpeg_mem_dest(&c,&data,&size);
    c.image_width=image.width(); c.image_height=image.height();
    c.input_components=3; c.in_color_space=JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c,98,TRUE);
    if (progressive) jpeg_simple_progression(&c);
    jpeg_start_compress(&c,TRUE);
    for (const auto &[id,payload] : markers)
        jpeg_write_marker(&c,id,reinterpret_cast<const JOCTET *>(payload.constData()),payload.size());
    while (c.next_scanline<c.image_height) {
        auto row=const_cast<uchar *>(image.constScanLine(c.next_scanline));
        jpeg_write_scanlines(&c,&row,1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    QByteArray result(reinterpret_cast<const char *>(data),size);
    std::free(data);
    return result;
}

struct Suite {
    QDir root;
    Engine engine;
    QJsonObject report;
    Result check(const QString &name, const QByteArray &bytes, const Plan &plan, Status status,
                 const QString &code, const Cancel &cancel, const Engine *overrideEngine=nullptr) {
        require(root.mkdir(name),u"Cannot create fresh attempt "_s+name);
        const QDir attempt(root.filePath(name));
        const auto source=attempt.filePath(u"source.bin"_s);
        write(source,bytes);
        const auto r=(overrideEngine ? *overrideEngine : engine).compress(source,plan,attempt.path(),cancel);
        auto json=r.report.toJson();
        json[u"plan"_s]=plan.toJson();
        report[name]=json;
        require(r.report.status==status && r.report.code==code,name+u": "_s+r.report.code+u" / "_s+r.report.detail);
        require(read(source)==bytes,name+u": source modified"_s);
        const auto entries=attempt.entryList(QDir::AllEntries|QDir::NoDotAndDotDot|QDir::Hidden|QDir::System);
        if (status==Status::Verified)
            require(r.verified() && r.path==attempt.filePath(outputName(plan.format)) &&
                entries.size()==2 && QFileInfo(r.path).size()==r.report.outputBytes &&
                r.report.sourceBytes==bytes.size() && r.report.outputBytes<bytes.size(),name+u": invalid publication"_s);
        else
            require(r.path.isEmpty() && entries==QStringList{u"source.bin"_s},name+u": unverified output leaked"_s);
        return r;
    }
};
QImage decode(const QString &file) {
    QImageReader reader(file);
    reader.setDecideFormatFromContent(true);
    reader.setAutoTransform(true);
    auto im=reader.read().convertToFormat(QImage::Format_RGB32);
    require(!im.isNull(),u"Qt PNG/JPEG preview failed: "_s+reader.errorString());
    return im;
}
double psnr(const QImage &a, const QImage &b) {
    require(a.size()==b.size(),u"Comparison dimensions differ"_s);
    double square=0;
    for (int y=0;y<a.height();++y) {
        const auto *s=reinterpret_cast<const QRgb *>(a.constScanLine(y));
        const auto *d=reinterpret_cast<const QRgb *>(b.constScanLine(y));
        for (int x=0;x<a.width();++x) {
            const int r=qRed(s[x])-qRed(d[x]), g=qGreen(s[x])-qGreen(d[x]), v=qBlue(s[x])-qBlue(d[x]);
            square+=r*r+g*g+v*v;
        }
    }
    return 10*std::log10(255.0*255*3*a.width()*a.height()/square);
}
void jpegChecks(Suite &s) {
    const auto plan=makePlan(Format::Jpeg,Preset::Balanced).value();
    const Cancel live=false, stopped=true;
    require(Plan::fromJson(QJsonDocument::fromJson(QJsonDocument(plan.toJson()).toJson()).object())==plan &&
        makePlan(Format::Jpeg,Preset::High)->jpegQuality==92 &&
        makePlan(Format::Jpeg,Preset::Compact)->jpegQuality==75 && !makePlan(Format::Png,Preset::Balanced),
        u"Invalid frozen presets"_s);
    const QByteArray exif=QByteArray("Exif\0\0",6)+exifTiff();
    const QByteArray icc=QColorSpace(QColorSpace::SRgb).iccProfile();
    require(icc.size()>140,u"Fixture ICC unavailable"_s);
    const QByteArray profileId("ICC_PROFILE\0",12);
    const QByteArray ordinary=xmpMarker(xmpPacket("xmlns:dc=\"http://purl.org/dc/elements/1.1/\"","dc:format=\"image/jpeg\""));
    const auto extended=xmpPacket("xmlns:dc=\"http://purl.org/dc/elements/1.1/\"","dc:identifier=\"detail-fixture\"");
    const auto extensionId=QCryptographicHash::hash(extended,QCryptographicHash::Md5).toHex().toUpper();
    const auto extHead=QByteArray("http://ns.adobe.com/xmp/extension/\0",35)+extensionId+be(quint32(extended.size()));
    const auto main=xmpMarker(xmpPacket("xmlns:xmpNote=\"http://ns.adobe.com/xmp/note/\"",
                                      QByteArray("xmpNote:HasExtendedXMP=\"")+extensionId+"\""));
    const auto photo=encodeJpeg(scene(false),{{JPEG_APP0+1,exif},{JPEG_APP0+1,ordinary},
        {JPEG_APP0+2,profileId+QByteArray("\x01\x02",2)+icc.first(137)},
        {JPEG_APP0+2,profileId+QByteArray("\x02\x02",2)+icc.sliced(137)}},false);
    const auto detail=encodeJpeg(scene(true),{{JPEG_APP0+1,main},{JPEG_APP0+1,extHead+be(quint32(90))+extended.sliced(90)},
        {JPEG_APP0+1,extHead+be(quint32(0))+extended.first(90)},{JPEG_COM,"synthetic detail fixture"}},true);
    const auto a=s.check(u"jpeg-orientation-icc"_s,photo,plan,Status::Verified,u"verified"_s,live);
    const auto b=s.check(u"jpeg-fine-detail"_s,detail,plan,Status::Verified,u"verified"_s,live);
    const auto actual=read(a.path);
    require(actual.contains(exif) && actual.contains("2026:11:28 12:34:56") &&
        actual.contains(profileId+QByteArray("\x01\x02",2)+icc.first(137)) &&
        actual.contains(profileId+QByteArray("\x02\x02",2)+icc.sliced(137)) && actual.contains(ordinary),
        u"JPEG EXIF date/orientation, split ICC or XMP lost"_s);
    require(read(b.path).contains(extHead+be(quint32(90))+extended.sliced(90)),u"Extended XMP lost"_s);

    s.check(u"jpeg-aux-tail"_s,photo+QByteArray::fromHex("00000014667479706d703432000000006d703432"),
            plan,Status::Skipped,u"jpeg_motion_payload"_s,live);
    s.check(u"jpeg-truncated"_s,photo.first(photo.size()-93),plan,Status::Failed,u"jpeg_structure"_s,live);
    s.check(u"jpeg-corrupt-with-eoi"_s,photo.first(photo.size()-4096)+QByteArray("\xff\xd9",2),
            plan,Status::Failed,u"jpeg_codec"_s,live);
    // B03 / F-P0-18: single-image camera MPF, Photoshop APP13, and benign zero-padding after EOI succeed,
    // and dangling APP2 MPF offsets are stripped rather than copied into the re-encoded JPEG.
    const auto cameraJpeg=photo.first(2)+marker(JPEG_APP0+2,QByteArray("MPF\0",4))+
        marker(JPEG_APP0+13,QByteArray("Photoshop 3.0\0",14))+photo.sliced(2)+QByteArray(16,'\0');
    const auto camRes=s.check(u"jpeg-mpf-app13-zeropad"_s,cameraJpeg,plan,Status::Verified,u"verified"_s,live);
    require(read(camRes.path).contains(exif) && !read(camRes.path).contains(QByteArray("MPF\0",4)),
            u"Camera JPEG with MPF/APP13 must keep EXIF and strip dangling APP2 MPF"_s);
    // F-P0-18: UltraHDR JPEG with MPF + ISO 21496-1 + hdrgm/Container:Directory XMP + appended gainmap JPEG
    // must strip all dangling gainmap pointers/metadata and retain the HDR gain map accommodation.
    {
        const auto uhdrXmp = xmpMarker(xmpPacket(
            "xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\" xmlns:Container=\"http://ns.google.com/photos/1.0/container/\"",
            "hdrgm:Version=\"1.0\" Container:Directory=\"GainMap\""));
        const QByteArray mpfPayload = QByteArray("MPF\0", 4) + QByteArray::fromHex("4d4d002a00000008000000000000");
        const QByteArray iso21496 = QByteArray("urn:iso:std:iso:ts:21496:-1\0", 28) + QByteArray("\x00\x00\x00\x00", 4);
        const QByteArray gainMapTail = encodeJpeg(QImage(16, 16, QImage::Format_RGB888), {}, false);
        const auto uhdrJpeg = encodeJpeg(scene(false), {
            {JPEG_APP0 + 1, exif},
            {JPEG_APP0 + 1, uhdrXmp},
            {JPEG_APP0 + 2, mpfPayload},
            {JPEG_APP0 + 2, iso21496},
        }, false) + gainMapTail;
        const auto uhdrInfo = phoneshrink::image::inspectPhoto(uhdrJpeg);
        require(uhdrInfo.kind == phoneshrink::image::PhotoKind::Still && !uhdrInfo.hdr &&
                uhdrInfo.properties.contains(u"HDR 增益图"_s),
                u"F-P0-18: UltraHDR SDR-base JPEG inspects as Still with HDR gain map property"_s);
        const auto uhdrRes = s.check(u"jpeg-ultrahdr-strip-mpf"_s, uhdrJpeg, plan, Status::Verified, u"verified"_s, live);
        const auto uhdrOut = read(uhdrRes.path);
        require(uhdrOut.contains(exif) && !uhdrOut.contains(QByteArray("MPF\0", 4)) &&
                !uhdrOut.contains("urn:iso:std:iso:ts:21496:-1") && !uhdrOut.contains("hdrgm:") &&
                !uhdrOut.contains("Container:Directory") && uhdrRes.report.accommodations.contains(u"HDR 增益图"_s) &&
                uhdrRes.report.accommodations.contains(u"关联容器／XMP 元数据"_s),
                u"F-P0-18/F6-P1-D5: UltraHDR output strips MPF/21496/gainmap XMP and discloses removed container/XMP"_s);
        bool sawMetaDisclosure = false;
        for (const auto &chk : uhdrRes.report.checks)
            if (chk.id == u"jpeg_metadata"_s && chk.detail.contains(u"移除关联容器"_s)) sawMetaDisclosure = true;
        require(sawMetaDisclosure, u"F6-P1-D5: jpeg_metadata check discloses stripped container/gainmap XMP"_s);
    }
    // F6-P1-D4: Plan::toJson()/fromJson() must preserve skipIfLarger=true even for cross-format or stripCapture=true!
    {
        PhotoOptions stripOpt; stripOpt.stripCapture = true;
        const auto crossPlan = makePhotoPlan(Format::Png, Format::Jpeg, false, 85, {}, 0xFFFFFFFFu, PhotoOptions{}, true);
        const auto stripPlan = makePhotoPlan(Format::Jpeg, Format::Jpeg, false, 85, {}, 0, stripOpt, true);
        require(crossPlan && stripPlan, u"F6-P1-D4: construct cross-format and stripCapture plans with skipIfLarger=true"_s);
        const auto crossRound = Plan::fromJson(crossPlan->toJson());
        const auto stripRound = Plan::fromJson(stripPlan->toJson());
        require(crossRound && crossRound->skipIfLarger && stripRound && stripRound->skipIfLarger,
                u"F6-P1-D4: Plan JSON round-trip preserves skipIfLarger=true"_s);
        // F6-P2-5: Zero-dimension JPEG SOF rejected (!size.isEmpty()).
        QByteArray badSof("\xff\xd8\xff\xc0\x00\x0b\x08\x00\x00\x00\x00\x01\x01\x11\x00\xff\xda\x00\x08\x01\x01\x00\x00\x3f\x00\x00\xff\xd9", 28);
        const auto badSofInfo = phoneshrink::image::inspectPhoto(badSof);
        require(badSofInfo.kind == phoneshrink::image::PhotoKind::Unknown,
                u"F6-P2-5: JPEG with 0x0 SOF dimensions rejected"_s);
    }
    // F-P0-19: 8-bit JCS_RGB JPEG under default ruleVersion==1 falls back to compressPhoto() instead of jpeg_variant skip.
    {
        jpeg_compress_struct c{}; jpeg_error_mgr err{};
        c.err = jpeg_std_error(&err);
        jpeg_create_compress(&c);
        unsigned char *buf = nullptr; unsigned long sz = 0;
        jpeg_mem_dest(&c, &buf, &sz);
        const QImage srcImg = scene(false);
        c.image_width = srcImg.width(); c.image_height = srcImg.height();
        c.input_components = 3; c.in_color_space = JCS_RGB;
        jpeg_set_defaults(&c);
        jpeg_set_colorspace(&c, JCS_RGB);
        jpeg_set_quality(&c, 98, TRUE);
        jpeg_start_compress(&c, TRUE);
        while (c.next_scanline < c.image_height) {
            auto *rp = const_cast<uchar *>(srcImg.constScanLine(int(c.next_scanline)));
            jpeg_write_scanlines(&c, &rp, 1);
        }
        jpeg_finish_compress(&c);
        jpeg_destroy_compress(&c);
        const QByteArray rgbJpeg(reinterpret_cast<const char *>(buf), qsizetype(sz));
        std::free(buf);
        const auto rgbRes = s.check(u"jpeg-rule1-rgb-fallback"_s, rgbJpeg, plan, Status::Verified, u"verified"_s, live);
        require(decode(rgbRes.path).size() == srcImg.size(), u"F-P0-19: 8-bit JCS_RGB JPEG rule1 fallback decoded cleanly"_s);
    }
    // F-P0-20: extraneous bytes between markers, empty WeChat Exif\0\0 stub, IFD0 without nextIFDOffset,
    // LONG (type 4) Orientation, duplicate 0x0112 patch, and corrupt EXIF strip.
    {
        // Extraneous bytes before APP0/DQT (matches libjpeg JWRN_EXTRANEOUS_DATA)
        const auto extraBytesJpeg = photo.first(2) + QByteArray("\x01\x02\x03\x04\x05\x06", 6) + photo.sliced(2);
        const auto extraRes = s.check(u"jpeg-extraneous-bytes"_s, extraBytesJpeg, plan, Status::Verified, u"verified"_s, live);
        require(!readPreview(extraRes.path, Format::Jpeg, {240, 160}, {100, 70}, live).fit.isNull(),
                u"F-P0-20: JPEG with extraneous inter-marker bytes compresses and previews"_s);
        // Empty "Exif\0\0" stub (WeChat / editors)
        const auto emptyExifJpeg = encodeJpeg(scene(false), {{JPEG_APP0 + 1, QByteArray("Exif\0\0", 6)}}, false);
        const auto emptyExifRes = s.check(u"jpeg-empty-exif-stub"_s, emptyExifJpeg, plan, Status::Verified, u"verified"_s, live);
        require(!readPreview(s.root.filePath(u"jpeg-empty-exif-stub/source.bin"_s), Format::Jpeg, {240, 160}, {100, 70}, live).fit.isNull() &&
                !readPreview(emptyExifRes.path, Format::Jpeg, {240, 160}, {100, 70}, live).fit.isNull(),
                u"F-P0-20: JPEG with empty Exif\\0\\0 stub compresses and previews"_s);
        // IFD0 without trailing 4-byte nextIFDOffset (exact size = 8 + 2 + 12 = 22 bytes) + Orientation=6
        const QByteArray noNextIfd = QByteArray::fromHex("49492a0008000000" "0100" "120103000100000006000000");
        const auto noNextJpeg = encodeJpeg(scene(false), {{JPEG_APP0 + 1, QByteArray("Exif\0\0", 6) + noNextIfd}}, false);
        require(phoneshrink::image::inspectPhoto(noNextJpeg).orientation == 6,
                u"F-P0-20: IFD0 without nextIFDOffset parses Orientation=6"_s);
        const auto r2Plan = makePhotoPlan(Format::Jpeg, Format::Jpeg, false, 80, {}, 0, {PhotoEffort::Balanced, 0, false}).value();
        const auto noNextRes = s.check(u"jpeg-nonextifd-ori6"_s, noNextJpeg, r2Plan, Status::Verified, u"verified"_s, live);
        const auto noNextOut = read(noNextRes.path);
        require(phoneshrink::image::inspectPhoto(noNextOut).orientation == 1 && decode(noNextRes.path).size() == QSize(880, 1320),
                u"F-P0-20: no-nextIFDOffset Orientation=6 baked to pixels with patched Orientation=1 (no double rotation)"_s);
        // LONG (type 4) Orientation=6
        const QByteArray longOri6 = QByteArray::fromHex("49492a0008000000" "0100" "120104000100000006000000" "00000000");
        int parsedLong = 0;
        require(phoneshrink::image::detail::exifOrientation(longOri6, parsedLong) && parsedLong == 6,
                u"F-P0-20: LONG type 4 Orientation=6 parsed"_s);
        const auto patchedLong = phoneshrink::image::detail::patchExifOrientation(longOri6, 1);
        require(phoneshrink::image::detail::exifOrientation(patchedLong, parsedLong) && parsedLong == 1,
                u"F-P0-20: LONG type 4 Orientation patched to 1"_s);
        // Duplicate 0x0112 entries all patched to 1; corrupt EXIF stripped to empty
        const QByteArray dup6 = exifTiffDuplicateOrientation(6, 6);
        const QByteArray patchedDup = phoneshrink::image::detail::patchExifOrientation(dup6, 1);
        require(patchedDup.size() == dup6.size() &&
                qFromLittleEndian<quint16>(patchedDup.constData() + 18) == 1 &&
                qFromLittleEndian<quint16>(patchedDup.constData() + 30) == 1,
                u"F-P0-20: patchExifOrientation patches ALL 0x0112 entries in IFD0"_s);
        require(phoneshrink::image::detail::patchExifOrientation("NOT_TIFF_AT_ALL", 1).isEmpty(),
                u"F-P0-20: patchExifOrientation strips unparseable EXIF instead of returning unpatched bytes"_s);
    }
    // B03: verify both preserve-EXIF (stripCapture=false) and strip-EXIF (stripCapture=true) modes.
    const auto keepExifPlan=makePhotoPlan(Format::Jpeg,Format::Jpeg,false,80,{},0,{PhotoEffort::Balanced,0,false}).value();
    const auto stripExifPlan=makePhotoPlan(Format::Jpeg,Format::Jpeg,false,80,{},0,{PhotoEffort::Balanced,0,true}).value();
    const auto keptRes=s.check(u"jpeg-keep-exif"_s,photo,keepExifPlan,Status::Verified,u"verified"_s,live);
    const auto strippedRes=s.check(u"jpeg-strip-exif"_s,photo,stripExifPlan,Status::Verified,u"verified"_s,live);
    require(read(keptRes.path).contains("2026:11:28 12:34:56") &&
            !read(strippedRes.path).contains("2026:11:28 12:34:56") &&
            !read(strippedRes.path).contains("Exif"),
            u"JPEG stripCapture=false must keep EXIF and stripCapture=true must strip EXIF"_s);
    const auto motion=xmpMarker(xmpPacket("xmlns:renamed=\"http://ns.google.com/photos/1.0/camera/\"","renamed:MotionPhoto=\"1\""));
    // Edited Motion Photos can retain the XMP after the appended movie is removed.
    const auto residual=encodeJpeg(scene(false),{{JPEG_APP0+1,motion}},false);
    require(read(s.check(u"jpeg-motion-xmp"_s,residual,plan,Status::Verified,u"verified"_s,live).path).contains(motion),
            u"Residual Motion Photo XMP was not retained unchanged"_s);
    // H3 P2-14: JPEG with BaseRenditionIsHDR="True" is skipped by compressJpeg() (matching compressPhoto()).
    {
        const auto hdrXmp = xmpMarker(xmpPacket("xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\"",
                                                "hdrgm:BaseRenditionIsHDR=\"True\""));
        const auto hdrJpeg = encodeJpeg(scene(false), {{JPEG_APP0 + 1, hdrXmp}}, false);
        s.check(u"jpeg-hdr-skip"_s, hdrJpeg, plan, Status::Skipped, u"jpeg_hdr"_s, live);
    }
    // H3 P2-14: benign libjpeg warnings (e.g. JFIF major version 2 -> JWRN_JFIF_MAJOR) must NOT abort decoding.
    {
        QByteArray jfifV2("JFIF\0\x02\x00\x00\x00\x01\x00\x01\x00\x00", 14);
        const auto warnJpeg = encodeJpeg(scene(false), {{JPEG_APP0, jfifV2}}, false);
        s.check(u"jpeg-benign-warning"_s, warnJpeg, plan, Status::Verified, u"verified"_s, live);
    }
    s.check(u"jpeg-cancelled"_s,photo,plan,Status::Cancelled,u"cancelled"_s,stopped);
    auto incompatible=plan;
    incompatible.ruleVersion=99;
    require(!Plan::fromJson(incompatible.toJson()),u"Accepted unknown rule version"_s);
    s.check(u"jpeg-plan-mismatch"_s,photo,incompatible,Status::Failed,u"plan_mismatch"_s,live);

    // R6-20: Android EXIF Orientation=0 accepted; duplicate 0x0112 and Orientation=9 still rejected.
    const QByteArray exif0=QByteArray("Exif\0\0",6)+exifTiff(0);
    const QByteArray exif9=QByteArray("Exif\0\0",6)+exifTiff(9);
    const QByteArray exifDup0=QByteArray("Exif\0\0",6)+exifTiffDuplicateOrientation(0,1);
    const QByteArray exifDup1=QByteArray("Exif\0\0",6)+exifTiffDuplicateOrientation(1,6);
    const auto photoOri0=encodeJpeg(scene(false),{{JPEG_APP0+1,exif0}},false);
    const auto ori0=s.check(u"jpeg-orientation-0"_s,photoOri0,plan,Status::Verified,u"verified"_s,live);
    require(read(ori0.path).contains(exif0),u"Orientation=0 EXIF was not preserved"_s);
    const auto ori0Preview=readPreview(ori0.path,Format::Jpeg,{240,160},{100,70},live);
    require(!ori0Preview.fit.isNull() && !ori0Preview.detail.isNull() &&
            ori0Preview.fit.width()>ori0Preview.fit.height() && !ori0Preview.colorLimited,
            u"Orientation=0 JPEG preview failed"_s);
    // F-P0-20: Aligned with PNG/WebP — out-of-range/duplicate EXIF Orientation falls back to orientation=0
    // rather than rejecting preview/compression of the entire JPEG.
    const auto photoOri9=encodeJpeg(scene(false),{{JPEG_APP0+1,exif9}},false);
    const auto photoDup0=encodeJpeg(scene(false),{{JPEG_APP0+1,exifDup0}},false);
    const auto photoDup1=encodeJpeg(scene(false),{{JPEG_APP0+1,exifDup1}},false);
    s.check(u"jpeg-orientation-9"_s,photoOri9,plan,Status::Verified,u"verified"_s,live);
    s.check(u"jpeg-orientation-dup-0"_s,photoDup0,plan,Status::Verified,u"verified"_s,live);
    s.check(u"jpeg-orientation-dup-1"_s,photoDup1,plan,Status::Verified,u"verified"_s,live);
    const auto ori9Path=s.root.filePath(u"jpeg-orientation-9/source.bin"_s);
    const auto dup0Path=s.root.filePath(u"jpeg-orientation-dup-0/source.bin"_s);
    require(!readPreview(ori9Path,Format::Jpeg,{240,160},{100,70},live).fit.isNull() &&
            !readPreview(dup0Path,Format::Jpeg,{240,160},{100,70},live).fit.isNull(),
            u"F-P0-20: JPEG with non-strict EXIF orientation still previews cleanly as orientation=0"_s);
    // R6-20: APP2 payload starting with Exif\0\0 must not be mistaken for APP1 EXIF in preview.
    const auto app2FakeExif=encodeJpeg(scene(false),{{JPEG_APP0+1,exif0},{JPEG_APP0+2,QByteArray("Exif\0\0BAD",9)}},false);
    const auto app2Path=s.root.filePath(u"jpeg-app2-fake-exif.jpg"_s);
    write(app2Path,app2FakeExif);
    require(!readPreview(app2Path,Format::Jpeg,{240,160},{100,70},live).fit.isNull(),
            u"APP2 marker starting with Exif\\0\\0 broke JPEG preview"_s);
    // R6-20 / R6-22: Gray ICC profile on 3-channel RGB JPEG must not collapse RGB to R-only and must flag colorLimited.
    QImage colorBlock(64,48,QImage::Format_RGB888);
    colorBlock.fill(QColor(20,180,230));
    const QByteArray grayIcc=QColorSpace(QPointF(0.3127,0.3290),QColorSpace::TransferFunction::SRgb).iccProfile();
    require(grayIcc.size()>140,u"Gray ICC fixture unavailable"_s);
    const auto rgbWithGrayIcc=encodeJpeg(colorBlock,{{JPEG_APP0+2,profileId+QByteArray("\x01\x01",2)+grayIcc}},false);
    const auto grayIccPath=s.root.filePath(u"jpeg-gray-icc-on-rgb.jpg"_s);
    write(grayIccPath,rgbWithGrayIcc);
    const auto grayIccPreview=readPreview(grayIccPath,Format::Jpeg,{64,48},{32,24},live);
    const auto sampled=grayIccPreview.fit.pixelColor(32,24);
    require(!grayIccPreview.fit.isNull() && grayIccPreview.colorLimited &&
            sampled.blue()>150 && sampled.green()>120 && sampled.red()<80,
            u"Mismatched Gray ICC on RGB JPEG was applied or failed to flag colorLimited"_s);
    // R6-22: Unsupported/invalid ICC on JPEG flags colorLimited.
    const auto badIccJpeg=encodeJpeg(colorBlock,{{JPEG_APP0+2,profileId+QByteArray("\x01\x01",2)+QByteArray(160,'X')}},false);
    const auto badIccPath=s.root.filePath(u"jpeg-bad-icc.jpg"_s);
    write(badIccPath,badIccJpeg);
    const auto badIccPreview=readPreview(badIccPath,Format::Jpeg,{64,48},{32,24},live);
    require(!badIccPreview.fit.isNull() && badIccPreview.colorLimited,
            u"Invalid ICC on JPEG did not flag colorLimited"_s);

    // S02: Rule 1 JPEG rejects 4-channel CMYK/YCCK JPEG; readPreview renders fallback with colorLimited=true when unprofiled.
    {
        jpeg_compress_struct c{}; jpeg_error_mgr err{};
        c.err=jpeg_std_error(&err);
        jpeg_create_compress(&c);
        unsigned char *buf=nullptr; unsigned long sz=0;
        jpeg_mem_dest(&c,&buf,&sz);
        c.image_width=64; c.image_height=48;
        c.input_components=4; c.in_color_space=JCS_CMYK;
        jpeg_set_defaults(&c);
        jpeg_set_colorspace(&c,JCS_YCCK);
        c.write_Adobe_marker=TRUE;
        jpeg_set_quality(&c,95,TRUE);
        jpeg_start_compress(&c,TRUE);
        std::vector<unsigned char> row(64*4);
        for (int x=0;x<64;++x) { row[x*4]=0; row[x*4+1]=255; row[x*4+2]=255; row[x*4+3]=255; }
        while (c.next_scanline<c.image_height) { auto *rp=row.data(); jpeg_write_scanlines(&c,&rp,1); }
        jpeg_finish_compress(&c);
        jpeg_destroy_compress(&c);
        const QByteArray cmykPlain(reinterpret_cast<const char *>(buf),qsizetype(sz));
        std::free(buf);
        // F-P0-19: Rule 1 falls back 8-bit CMYK/YCCK JPEG to compressPhoto(); unprofiled CMYK is cleanly skipped as photo_unsupported.
        s.check(u"jpeg-rule1-cmyk-reject"_s,cmykPlain,plan,Status::Skipped,u"photo_unsupported"_s,live);
        const auto cmykPreview=readPreview(s.root.filePath(u"jpeg-rule1-cmyk-reject/source.bin"_s),Format::Jpeg,{64,48},{32,24},live);
        require(!cmykPreview.fit.isNull() && cmykPreview.colorLimited,
                u"Unprofiled CMYK JPEG preview should still render best-effort with colorLimited=true"_s);
    }

    // Failed JPEG compression must leave zero residual files inside the working dir.
    {
        QTemporaryDir trial(s.root.filePath(u"jpeg-trial-XXXXXX"_s));
        require(trial.isValid(),u"Cannot create JPEG trial dir"_s);
        const auto corruptPath=s.root.filePath(u"jpeg-corrupt-with-eoi/source.bin"_s);
        const auto failedTrial=s.engine.compress(corruptPath,plan,trial.path(),live);
        require(failedTrial.report.status==Status::Failed && failedTrial.path.isEmpty() &&
                QDir(trial.path()).entryList(QDir::Files|QDir::Hidden).isEmpty(),
                u"Failed JPEG trial leaked verified.jpg inside working dir"_s);
        const auto okTrial=s.engine.compress(ori0.path,plan,trial.path(),live);
        require((okTrial.report.status==Status::Verified && QFileInfo::exists(okTrial.path)) ||
                (okTrial.report.status==Status::Skipped && QDir(trial.path()).entryList(QDir::Files|QDir::Hidden).isEmpty()),
                u"JPEG trial path mismatch or leaked skipped output"_s);
        const auto badOut=s.engine.compress(ori0.path,incompatible,s.root.absolutePath(),live);
        require(badOut.report.status==Status::Failed && badOut.path.isEmpty() &&
                !badOut.report.code.isEmpty() && !badOut.report.detail.trimmed().isEmpty(),
                u"Invalid plan returned empty code or detail"_s);
    }

    const auto ao=decode(a.path), bo=decode(b.path);
    const auto ai=decode(QFileInfo(a.path).dir().filePath(u"source.bin"_s));
    const auto bi=decode(QFileInfo(b.path).dir().filePath(u"source.bin"_s));
    require(ai.size()==QSize(880,1320) && ao.size()==ai.size(),u"EXIF display orientation changed"_s);
    const auto p1=psnr(ai,ao), p2=psnr(bi,bo);
    s.report[u"comparison"_s]=QJsonObject{{u"orientationDisplayWidth"_s,ao.width()},{u"orientationDisplayHeight"_s,ao.height()},
        {u"terrainRgbPsnrDb"_s,p1},{u"detailRgbPsnrDb"_s,p2}};

    QImage board(1016,700,QImage::Format_RGB32);
    board.fill(QColor("#10242a"));
    QPainter p(&board);
    p.setPen(QColor("#f5e8d0")); p.setFont(QFont("Segoe UI",21,QFont::DemiBold));
    p.drawText(32,48,u"JPEG · Balanced Q85"_s);
    p.setFont(QFont("Segoe UI",11));
    p.setPen(QColor("#b7ccc8"));
    p.drawText(32,74,u"Two synthetic sources · 100% crops · original on the left"_s);
    for (int row=0;row<2;++row) {
        const auto &source=row?bi:ai, &output=row?bo:ao;
        const QRect crop=row?QRect(294,262,470,244):QRect(222,270,470,244);
        const int y=126+row*292;
        p.drawText(32,y-12,row?u"FINE DETAIL / SOURCE"_s:u"TERRAIN + EXIF 6 / SOURCE"_s);
        p.drawText(514,y-12,u"RESULT  •  %1 dB RGB PSNR (full image)"_s.arg(row?p2:p1,0,'f',1));
        p.drawImage(QPoint(32,y),source,crop);
        p.drawImage(QPoint(514,y),output,crop);
    }
    p.end();
    require(board.save(s.root.filePath(u"jpeg-100-percent.png"_s)),u"Cannot save JPEG comparison"_s);
}

QByteArray deflate(QByteArrayView source, int level) {
    uLongf size=compressBound(source.size());
    QByteArray bytes(size,'\0');
    require(compress2(reinterpret_cast<Bytef *>(bytes.data()),&size,
        reinterpret_cast<const Bytef *>(source.data()),source.size(),level)==Z_OK,u"Cannot deflate fixture"_s);
    bytes.resize(size);
    return bytes;
}
QByteArray chunk(QByteArrayView type, QByteArrayView data) {
    QByteArray body=type.toByteArray()+data;
    return be(quint32(data.size()))+body+be(quint32(crc32(0,reinterpret_cast<const Bytef *>(body.constData()),body.size())));
}
QByteArray makeRgba16(int level, bool changed=false) {
    QByteArray raw;
    quint32 seed=0x51a7c329u;
    for (int y=0;y<180;++y) {
        raw.append('\0'); // None filter
        for (int x=0;x<296;++x) {
            seed=seed*1664525u+1013904223u;
            const auto grain=quint16((seed>>24)&0x3fu);
            const auto r=quint16(x*179+grain+(changed && !y && !x ? 1 : 0));
            const auto g=quint16((x/23+y/13)*2111+((seed>>16)&0x3fu));
            const auto b=quint16(y*303+((seed>>8)&0x3fu));
            raw+=be(r)+be(g)+be(b)+be(quint16(x<80?0:y<80?20000:65535));
        }
    }
    const auto icc=QColorSpace(QColorSpace::SRgb).iccProfile();
    return QByteArray("\x89PNG\r\n\x1a\n",8)+
        chunk("IHDR",be(quint32(296))+be(quint32(180))+QByteArray::fromHex("1006000000"))+
        chunk("iCCP",QByteArray("Synthetic sRGB\0\0",16)+deflate(icc,0))+chunk("eXIf",exifTiff())+
        chunk("IDAT",deflate(raw,level))+chunk("tEXt",QByteArray("Description\0Synthetic 16-bit RGBA",33))+chunk("IEND",{});
}
QByteArray makeIndexedAdam7() {
    static constexpr int width=131, height=73;
    static constexpr std::array<std::array<int,4>,7> passes{{
        {0,0,8,8},{4,0,8,8},{0,4,4,8},{2,0,4,4},{0,2,2,4},{1,0,2,2},{0,1,1,2}
    }};
    QByteArray raw;
    for (const auto &[x0,y0,dx,dy] : passes) for (int y=y0;y<height;y+=dy) {
        raw.append('\0');
        int packed=0, left=8;
        for (int x=x0;x<width;x+=dx) {
            left-=2;
            packed|=((x/17+y/13)%4)<<left;
            if (left==0) { raw.append(char(packed)); packed=0; left=8; }
        }
        if (left!=8) raw.append(char(packed));
    }
    return QByteArray("\x89PNG\r\n\x1a\n",8)+
        chunk("IHDR",be(quint32(width))+be(quint32(height))+QByteArray::fromHex("0203000001"))+
        chunk("PLTE",QByteArray::fromHex("e15d40418c8ddec188204653"))+
        chunk("tRNS",QByteArray::fromHex("0080ffff"))+chunk("IDAT",deflate(raw,0))+chunk("IEND",{});
}

void longPngChecks(Suite &s) {
    const auto source=makeRgba16(0);
    const auto plan=makePlan(Format::Png,Preset::Lossless).value();
    const Cancel live=false;
    for (const auto length : {90,133,146,158}) {
        const auto install=phoneshrink::tests::directoryAtLength(s.root.absolutePath(),length);
        const auto workspace=install+u"/.work-mtp-v16-public-preview/runtime"_s;
        const auto attempt=workspace+u"/queue/jobs/"_s+QString(32,u'a')+u'/'+QString(32,u'b');
        require(!install.isEmpty() && install.size()==length && attempt.size()==length+114 &&
            QDir().mkpath(attempt),u"Could not create the simulated install and attempt paths"_s);
        const auto input=attempt+u"/source.png"_s;
        write(input,source);
        const auto verified=[&](const Result &result, const QString &mode) {
            const auto key=QString::number(length)+u'-'+mode;
            s.report[key]=result.report.toJson();
            require(result.report.status==Status::Verified && result.verified(),
                key+u": "_s+result.report.code+u" / "_s+result.report.detail);
            for (const auto id : {u"png_structure",u"source_decode",u"output_decode",u"png_pixels",u"png_metadata"})
                require(std::any_of(result.report.checks.cbegin(),result.report.checks.cend(),
                    [id](const auto &check){ return check.id==id && check.passed; }),key+u": verification missing"_s);
            return read(result.path);
        };
        const auto queued=s.engine.compress(input,plan,attempt,live);
        const auto queueBytes=verified(queued,u"queue"_s);
        require(queued.path==attempt+u"/verified.png"_s,u"Queue published in the wrong directory"_s);
        QString trialPath, trialOutput;
        {
            QTemporaryDir trial(attempt+u"/image-XXXXXX"_s);
            require(trial.isValid(),u"Could not create the trial directory"_s);
            const auto result=s.engine.compress(input,plan,trial.path(),live);
            require(verified(result,u"trial"_s)==queueBytes,u"Queue and trial differ"_s);
            require(!QFile::exists(trial.filePath(u"input.png"_s)) &&
                !QFile::exists(trial.filePath(u"optimized.png"_s)),u"Trial scratch cleanup failed"_s);
            trialPath=trial.path();
            trialOutput=result.path;
        }
        require(!QFileInfo::exists(trialOutput) && !QFileInfo::exists(trialPath) &&
            read(input)==source && read(queued.path)==queueBytes,u"Cleanup affected the wrong files"_s);
    }
}

void pngChecks(Suite &s) {
    const auto plan=makePlan(Format::Png,Preset::Lossless).value();
    require(Plan::fromJson(plan.toJson())==plan,u"Invalid PNG plan"_s);
    const Cancel live=false;
    const auto source=makeRgba16(0);
    const auto result=s.check(u"png-rgba16-metadata"_s,source,plan,Status::Verified,u"verified"_s,live);
    const auto optimized=read(result.path);
    const auto exif=chunk("eXIf",exifTiff());
    const auto optInfo=inspectPhoto(optimized);
    require(result.report.bitDepth==16 && optimized.contains(exif) && optInfo.icc && optInfo.depth==16,
            u"PNG EXIF, ICC or bit depth changed"_s);
    const auto indexedSrc=makeIndexedAdam7();
    const auto indexed=s.check(u"png-indexed-adam7"_s,indexedSrc,plan,Status::Verified,u"verified"_s,live);
    require(QImage::fromData(indexedSrc)==QImage::fromData(read(indexed.path)),
            u"Optimized indexed Adam7 PNG pixels changed"_s);

    // R6-20: PNG with EXIF Orientation=0 (and even unparseable/out-of-range eXIf) compresses and previews cleanly.
    for (const auto &[label,ori] : {std::pair{u"png-exif-orientation-0"_s,quint16(0)},
                                    std::pair{u"png-exif-orientation-9"_s,quint16(9)}}) {
        auto pngWithExif=QByteArray("\x89PNG\r\n\x1a\n",8)+
            chunk("IHDR",be(quint32(64))+be(quint32(48))+QByteArray::fromHex("0802000000"))+
            chunk("eXIf",exifTiff(ori));
        QByteArray raw;
        for (int y=0;y<48;++y) {
            raw.append('\0');
            for (int x=0;x<64;++x) { raw.append(char((x*3)&0xff)); raw.append(char((y*5)&0xff)); raw.append(char(((x+y)*2)&0xff)); }
        }
        pngWithExif+=chunk("IDAT",deflate(raw,0))+chunk("IEND",{});
        const auto res=s.check(label,pngWithExif,plan,Status::Verified,u"verified"_s,live);
        const auto preview=readPreview(res.path,Format::Png,{48,36},{24,18},live);
        require(!preview.fit.isNull() && !preview.detail.isNull() && preview.fit.width()>preview.fit.height(),
                label+u": PNG preview failed"_s);
    }

    // R6-21: Truecolor RGB (color type 2) and RGBA (color type 6) with optional PLTE suggested palette
    // must succeed under real oxipng 10.2.1 and preserve the PLTE chunk byte-for-byte.
    const auto suggestedPlte=chunk("PLTE",QByteArray::fromHex("ff000000ff000000ffffffff"));
    for (const auto &[label,colorType,channels] : {std::tuple{u"png-rgb-optional-plte"_s,2,3},
                                                   std::tuple{u"png-rgba-optional-plte"_s,6,4}}) {
        QByteArray raw;
        for (int y=0;y<96;++y) {
            raw.append('\0');
            for (int x=0;x<128;++x) {
                raw.append(char((x*7+y*3)&0xff));
                raw.append(char((x*5+y*11)&0xff));
                raw.append(char((x*13+y*2)&0xff));
                if (channels==4) raw.append(char(x<32 ? 0 : 220));
            }
        }
        QByteArray ihdr=be(quint32(128))+be(quint32(96))+QByteArray("\x08",1)+char(colorType)+QByteArray("\x00\x00\x00",3);
        const auto pngPlte=QByteArray("\x89PNG\r\n\x1a\n",8)+chunk("IHDR",ihdr)+suggestedPlte+
            chunk("IDAT",deflate(raw,0))+chunk("IEND",{});
        const auto res=s.check(label,pngPlte,plan,Status::Verified,u"verified"_s,live);
        require(QImage::fromData(pngPlte)==QImage::fromData(read(res.path)),label+u": pixels changed"_s);
    }
    const QByteArray tiny=QByteArray("\x89PNG\r\n\x1a\n",8)+
        chunk("IHDR",be(quint32(1))+be(quint32(1))+QByteArray::fromHex("0800000000"))+
        chunk("IDAT",deflate(QByteArray("\0\0",2),9))+chunk("IEND",{});
    s.check(u"png-already-optimized"_s,tiny,plan,Status::Skipped,u"no_savings"_s,live);
    s.check(u"png-apng"_s,source.first(33)+chunk("acTL",be(quint32(2))+be(quint32(0)))+source.sliced(33),
            plan,Status::Skipped,u"png_apng"_s,live);

    // S02: 6000x5700 (34.2 MP) 16-bit RGB PNG exceeds 128 MiB raw samples and Qt's 256 MiB RGBA64 limit;
    // Rule 1 streaming SHA-256 verification must accept it without disabling QImageReader::allocationLimit().
    {
        require(QImageReader::allocationLimit()==256,u"Global QImageReader::allocationLimit must stay 256 MiB"_s);
        constexpr quint32 w=6000, h=5700;
        QByteArray raw;
        raw.reserve(qsizetype(quint64(h)*(1+quint64(w)*6)));
        QByteArray row(1+int(w)*6,'\0');
        for (quint32 y=0;y<h;++y) {
            const quint16 r=quint16((y*11)&0xffff), g=quint16(((y/64)*4096)&0xffff), b=quint16(65535u-((y*7)&0xffff));
            auto *d=row.data()+1;
            for (quint32 x=0;x<w;++x) {
                qToBigEndian(r,d+x*6); qToBigEndian(g,d+x*6+2); qToBigEndian(b,d+x*6+4);
            }
            raw.append(row);
        }
        const QByteArray bigPng=QByteArray("\x89PNG\r\n\x1a\n",8)+
            chunk("IHDR",be(w)+be(h)+QByteArray::fromHex("1002000000"))+
            chunk("IDAT",deflate(raw,1))+chunk("IEND",{});
        raw.clear();
        const auto bigRes=s.check(u"png-34mp-rgb16-rule1"_s,bigPng,plan,Status::Verified,u"verified"_s,live);
        require(bigRes.report.dimensions==QSize(6000,5700) && bigRes.report.bitDepth==16,
                u"Rule 1 34.2 MP 16-bit RGB PNG report mismatch"_s);
        // Modern phone photos (>40 MP, e.g. 6500x6500 = 42.25 MP) are within the 200 MP limit,
        // while >200 MP (15000x15000 = 225 MP) is rejected at structure scan before decoding.
        const QByteArray over200Png=QByteArray("\x89PNG\r\n\x1a\n",8)+
            chunk("IHDR",be(quint32(15000))+be(quint32(15000))+QByteArray::fromHex("0800000000"))+
            chunk("IDAT",deflate(QByteArray(16,'\0'),1))+chunk("IEND",{});
        s.check(u"png-over-200mp-reject"_s,over200Png,plan,Status::Skipped,u"pixel_limit"_s,live);
        require(phoneshrink::image::detail::withinImageLimit(8000,6000) && phoneshrink::image::detail::withinImageLimit(16000,12000) &&
                !phoneshrink::image::detail::withinImageLimit(15000,15000),
                u"200 MP pixel limit accepts 48 MP / 192 MP and rejects 225 MP"_s);
        const QByteArray mp48Png=QByteArray("\x89PNG\r\n\x1a\n",8)+
            chunk("IHDR",be(quint32(8000))+be(quint32(6000))+QByteArray::fromHex("0800000000"))+
            chunk("IDAT",deflate(QByteArray(16,'\0'),1))+chunk("IEND",{});
        const auto mp48Info=phoneshrink::image::inspectPhoto(mp48Png);
        require(mp48Info.format==Format::Png && mp48Info.size==QSize(8000,6000) && mp48Info.kind==phoneshrink::image::PhotoKind::Still,
                u"48 MP PNG metadata accepted as Still"_s);
    }
    // Apple iDOT and ImageMagick vpAg ancillary chunks must be accepted (Bug #3 fix),
    // while unknown critical chunks (uppercase first letter) are still rejected.
    const QByteArray appleIdot=source.first(33)+chunk("iDOT",QByteArray(28,'\0'))+chunk("vpAg","ancillary")+source.sliced(33);
    s.check(u"png-apple-idot-and-vpag"_s,appleIdot,plan,Status::Verified,u"verified"_s,live);
    // H3 P0-17: oxipng preserves HDR (mDCV/cLLI) + gAMA/cHRM + display (iCCP/pHYs) in both stripCapture=false and true!
    {
        const auto icc = QColorSpace(QColorSpace::DisplayP3).iccProfile();
        const QByteArray iccpChunk = chunk("iCCP", QByteArray("Display P3\0\0", 12) + deflate(icc, 0));
        const QByteArray gamaChunk = chunk("gAMA", be(quint32(45455)));
        const QByteArray chrmChunk = chunk("cHRM", be(quint32(31270)) + be(quint32(32900)) +
            be(quint32(68000)) + be(quint32(32000)) + be(quint32(26500)) + be(quint32(69000)) +
            be(quint32(15000)) + be(quint32(6000)));
        const QByteArray mdcvChunk = chunk("mDCV", QByteArray::fromHex("8a48390821349b9919960fc83d1340420098968000000032"));
        const QByteArray clliChunk = chunk("cLLI", QByteArray::fromHex("00989680003d0900"));
        const QByteArray physChunk = chunk("pHYs", be(quint32(2835)) + be(quint32(2835)) + QByteArray(1, '\x01'));
        const QByteArray exifChunk = chunk("eXIf", exifTiff(1));
        const QByteArray textChunk = chunk("tEXt", QByteArray("Comment\0strip-me", 16));
        const QByteArray hdrPng = source.first(33) + iccpChunk + gamaChunk + chrmChunk + mdcvChunk + clliChunk +
            physChunk + exifChunk + textChunk + source.sliced(33);

        const auto keepPlan = *makePlan(Format::Png, Preset::Lossless);
        auto stripPlan = *makePlan(Format::Png, Preset::Lossless);
        stripPlan.options.stripCapture = true;
        const auto keptRes = s.check(u"png-oxipng-keep-hdr"_s, hdrPng, keepPlan, Status::Verified, u"verified"_s, live);
        const auto stripRes = s.check(u"png-oxipng-strip-keep-hdr"_s, hdrPng, stripPlan, Status::Verified, u"verified"_s, live);
        const auto keptBytes = read(keptRes.path), stripBytes = read(stripRes.path);
        for (const char *tag : {"iCCP", "gAMA", "cHRM", "mDCV", "cLLI", "pHYs"}) {
            require(keptBytes.contains(tag), QStringLiteral("P0-17 keep mode stripped %1").arg(QLatin1String(tag)));
            require(stripBytes.contains(tag), QStringLiteral("P0-17 stripCapture mode stripped %1").arg(QLatin1String(tag)));
        }
        require(keptBytes.contains("eXIf") && !keptBytes.contains("strip-me"),
                u"P0-17 keep mode must keep eXIf and strip tEXt"_s);
        require(!stripBytes.contains("eXIf") && !stripBytes.contains("strip-me"),
                u"P0-17 stripCapture mode must strip eXIf and tEXt while keeping HDR/color chunks"_s);
        // F4 P1: ruleVersion==3 PNG with stripCapture=true, longEdge=0, orientation==1 routes directly to oxipng!
        QByteArray rawOri1;
        for (int y = 0; y < 96; ++y) {
            rawOri1.append('\0');
            for (int x = 0; x < 128; ++x) {
                rawOri1.append(char((x * 5 + y * 3) & 0xff));
                rawOri1.append(char((x * 3 + y * 7) & 0xff));
                rawOri1.append(char((x * 11 + y * 2) & 0xff));
            }
        }
        const QByteArray ihdrOri1 = be(quint32(128)) + be(quint32(96)) + QByteArray("\x08\x02\x00\x00\x00", 5);
        const QByteArray r3StripPng = QByteArray("\x89PNG\r\n\x1a\n", 8) + chunk("IHDR", ihdrOri1) +
            iccpChunk + gamaChunk + chrmChunk + mdcvChunk + clliChunk + physChunk + exifChunk + textChunk +
            chunk("IDAT", deflate(rawOri1, 0)) + chunk("IEND", {});
        const auto r3StripPlan = makePhotoPlan(Format::Png, Format::Png, true, 0,
            {u"成品不保留内嵌的拍摄、定位和描述信息"_s}, 0, {PhotoEffort::Balanced, 0, true}).value();
        const auto r3StripRes = s.check(u"png-r3-strip-direct-oxipng"_s, r3StripPng, r3StripPlan, Status::Verified, u"verified"_s, live);
        const auto r3Bytes = read(r3StripRes.path);
        const bool usedOxipng = std::any_of(r3StripRes.report.checks.cbegin(), r3StripRes.report.checks.cend(),
            [](const Check &c) { return c.id == u"output_decode"_s && c.detail.contains(u"Oxipng"_s); });
        require(usedOxipng && !r3Bytes.contains("eXIf") && !r3Bytes.contains("strip-me") &&
                r3Bytes.contains("iCCP") && r3Bytes.contains("mDCV") && r3Bytes.contains("cLLI"),
                u"F4 P1: ruleVersion==3 stripCapture PNG with orientation==1 must route directly through oxipng"_s);
    }
    // F-P0-22: PNG with Apple Live Photo UUID in eXIf must be skipped by compressPng() as png_live_component!
    {
        // Build minimal Apple MakerNote EXIF with live content identifier UUID (tag 17 in Apple iOS MakerNote).
        const QByteArray uuid("11223344-5566-7788-99aa-bbccddeeff00\0", 37);
        QByteArray maker = QByteArray("Apple iOS\0\0\0II", 14);
        // MakerNote IFD at offset 14: 1 entry (tag 17, type 2 ASCII, count 37, offset = 14 + 2 + 12 + 4 = 32)
        maker += QByteArray::fromHex("0100" "1100020025000000" "20000000" "00000000") + uuid;
        // TIFF: header(8) + IFD0(1 entry @8: tag 34665 LONG=1 -> ExifIFD@26)(18) + ExifIFD(1 entry @26: tag 37500 UNDEF=maker.size -> @44)(18) + maker(@44)
        QByteArray ml(4, '\0'); qToLittleEndian(quint32(maker.size()), ml.data());
        const QByteArray liveExif = QByteArray::fromHex("49492a0008000000"
            "0100" "69870400010000001a000000" "00000000"
            "0100" "7c920700") + ml + QByteArray::fromHex("2c000000" "00000000") + maker;
        require(phoneshrink::image::detail::appleLiveIdentifier(liveExif) == "11223344-5566-7788-99aa-bbccddeeff00",
                u"F-P0-22: synthetic Apple Live Photo EXIF fixture valid"_s);
        const QByteArray livePng = source.first(33) + chunk("eXIf", liveExif) + source.sliced(33);
        s.check(u"png-apple-live-skip"_s, livePng, plan, Status::Skipped, u"png_live_component"_s, live);
    }
    // Benign libpng warnings (such as an invalid/old sRGB iCCP chunk) must not fail PNG compression.
    const QByteArray badIccpData=QByteArray("sRGB\0\0",6)+deflate(QByteArray("not-a-valid-icc-profile"),1);
    const QByteArray warnIccp=source.first(33)+chunk("iCCP",badIccpData)+source.sliced(33);
    s.check(u"png-libpng-warning-allowed"_s,warnIccp,plan,Status::Verified,u"verified"_s,live);
    s.check(u"png-unknown-critical-chunk"_s,source.first(33)+chunk("XyZZ","critical")+source.sliced(33),
            plan,Status::Skipped,u"png_unknown_chunk"_s,live);
    auto corrupted=source;
    corrupted[corrupted.size()-1]^=1;
    s.check(u"png-bad-iend-crc"_s,corrupted,plan,Status::Failed,u"png_structure"_s,live);
    s.check(u"png-as-jpeg"_s,source,*makePlan(Format::Jpeg,Preset::Balanced),Status::Skipped,u"format_mismatch"_s,live);
    const Engine noBackend(Tools{s.root.filePath(u"missing-oxipng.exe"_s)});
    s.check(u"png-backend-missing"_s,source,plan,Status::Failed,u"png_backend"_s,live,&noBackend);

    const auto fixture=QCoreApplication::applicationDirPath()+u"/image_optimizer_double.exe"_s;
    const auto wait=s.root.filePath(u"cancel-in-process.exe"_s);
    require(QFile::copy(fixture,wait),u"Cannot stage the synthetic optimizer"_s);
    const Engine cancelBackend(Tools{wait});
    Cancel stop=false, childEntered=false;
    const auto name=u"png-cancel-in-process"_s;
    std::jthread trigger([&](std::stop_token done) {
        const QDir attempt(s.root.filePath(name));
        for (int count=0; count<800 && !done.stop_requested(); ++count) {
            for (const auto &dir : attempt.entryList({u"image-*"_s},QDir::Dirs)) {
                if (QFileInfo(attempt.filePath(dir+u"/verified.png"_s)).size()>0) {
                    childEntered=true;
                    stop=true;
                    return;
                }
            }
            QThread::msleep(10);
        }
    });
    s.check(name,source,plan,Status::Cancelled,u"cancelled"_s,stop,&cancelBackend);
    require(childEntered,u"Cancellation did not reach the optimizer process"_s);

    // Skipped, failed, and cancelled PNG runs must leave zero residual files inside working dir.
    {
        QTemporaryDir trial(s.root.filePath(u"png-trial-cleanup-XXXXXX"_s));
        require(trial.isValid(),u"Cannot create PNG trial cleanup dir"_s);
        const auto tinyPath=s.root.filePath(u"png-already-optimized/source.bin"_s);
        const auto srcPath=s.root.filePath(u"png-rgba16-metadata/source.bin"_s);
        const auto skippedTrial=s.engine.compress(tinyPath,plan,trial.path(),live);
        require(skippedTrial.report.status==Status::Skipped && skippedTrial.report.code==u"no_savings"_s &&
                QDir(trial.path()).entryList(QDir::Files|QDir::Hidden).isEmpty(),
                u"Skipped PNG trial leaked scratch/output files"_s);
        const auto failedMissing=noBackend.compress(srcPath,plan,trial.path(),live);
        require(failedMissing.report.status==Status::Failed && failedMissing.report.code==u"png_backend"_s &&
                QDir(trial.path()).entryList(QDir::Files|QDir::Hidden).isEmpty(),
                u"Failed PNG trial (missing backend) leaked files"_s);
        Cancel trialStop=false, trialEntered=false;
        std::jthread trialTrigger([&](std::stop_token done) {
            for (int count=0; count<800 && !done.stop_requested(); ++count) {
                for (const auto &sub : QDir(trial.path()).entryList(QDir::Dirs|QDir::NoDotAndDotDot)) {
                    if (QFileInfo(trial.filePath(sub+u"/verified.png"_s)).size()>0) {
                        trialEntered=true;
                        trialStop=true;
                        return;
                    }
                }
                QThread::msleep(10);
            }
        });
        const auto cancelledTrial=cancelBackend.compress(srcPath,plan,trial.path(),trialStop);
        require(trialEntered && cancelledTrial.report.status==Status::Cancelled &&
                QDir(trial.path()).entryList(QDir::Files|QDir::Hidden).isEmpty(),
                u"Cancelled PNG trial leaked input.png/verified.png"_s);
    }
}
}

int main(int argc, char **argv) {
    QGuiApplication app(argc,argv);
    const auto args=app.arguments();
    if (args.size()!=3 || (args[1]!=u"jpeg" && args[1]!=u"png" && args[1]!=u"all" && args[1]!=u"s01-png")) return 2;
    const QDir root(QFileInfo(args[2]).absoluteFilePath());
    if (!QDir().mkpath(root.absolutePath()) ||
        !root.entryList(QDir::AllEntries|QDir::NoDotAndDotDot|QDir::Hidden|QDir::System).isEmpty()) return 2;
    Suite suite{root,Engine(),{}};
    bool ok=false;
    try {
        if (args[1]==u"s01-png") longPngChecks(suite);
        else {
            if (args[1]!=u"png") jpegChecks(suite);
            if (args[1]!=u"jpeg") pngChecks(suite);
        }
        ok=true;
    } catch (const std::exception &e) {
        suite.report[u"error"_s]=QString::fromUtf8(e.what());
        std::fprintf(stderr,"%s\n",e.what());
    }
    suite.report[u"passed"_s]=ok;
    write(root.filePath(u"result.json"_s),QJsonDocument(suite.report).toJson());
    return ok?0:1;
}
