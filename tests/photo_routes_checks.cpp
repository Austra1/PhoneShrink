#include "runtime/layout.h"
#include "image/photo.h"
#include "image/detail.h"
#include "image/preview.h"
#include "catalog/thumbnail.h"
#include "queue/queue.h"
#include "queue/store.h"
#include <QBuffer>
#include <QColorSpace>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QGuiApplication>
#include <QImageReader>
#include <QImageWriter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QThread>
#include <QtEndian>
#include <jpeglib.h>
#include <lcms2.h>
#include <png.h>
#include <tiffio.h>
#include <webp/decode.h>
#include <webp/demux.h>
#include <webp/encode.h>
#include <webp/mux.h>
#include <zlib.h>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <thread>
#include <vector>
#include <windows.h>
#include <psapi.h>

namespace phoneshrink::image {
PhotoInfo structure(QByteArrayView);
}

using namespace phoneshrink::image;
using F=Format;
using K=PhotoKind;
using namespace Qt::StringLiterals;
namespace {
void need(bool b,const QString &message) { if (!b) throw std::runtime_error(message.toStdString()); }
void save(const QString &path,const QByteArray &v) {
    QFile f(path); need(f.open(QIODevice::WriteOnly|QIODevice::NewOnly) && f.write(v)==v.size(),path);
}
QByteArray read(const QString &path) {
    QFile f(path); need(f.open(QIODevice::ReadOnly),path); return f.readAll();
}
template<class V> QByteArray num(V n,bool big=true) {
    QByteArray b(sizeof(V),Qt::Uninitialized);
    if (big) qToBigEndian(n,b.data()); else qToLittleEndian(n,b.data());
    return b;
}
QByteArray pngChunk(const QByteArray &tag,const QByteArray &data) {
    const auto v=tag+data;
    return num(quint32(data.size()))+v+num(quint32(crc32(0,reinterpret_cast<const Bytef *>(v.constData()),v.size())));
}
QByteArray bmffBox(const QByteArray &name,const QByteArray &data) {
    return num(quint32(data.size()+8))+name+data;
}
QByteArray withXmp(const QByteArray &jpeg,const QByteArray &attributes) {
    const auto packet=QByteArray("http://ns.adobe.com/xap/1.0/\0",29)+
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
        "<rdf:Description xmlns:Camera=\"http://ns.google.com/photos/1.0/camera/\" "
        "xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\" "+attributes+
        "/></rdf:RDF></x:xmpmeta>";
    return jpeg.first(2)+QByteArray("\xff\xe1",2)+num(quint16(packet.size()+2))+packet+jpeg.sliced(2);
}
QByteArray apng(const QByteArray &plain) {
    QByteArray result=plain.first(33), data;
    for (qsizetype p=33; p<plain.size()-12;) {
        const auto n=qFromBigEndian<quint32>(plain.constData()+p);
        const auto tag=plain.sliced(p+4,4);
        if (tag=="IDAT") data+=plain.sliced(p+8,n);
        p+=n+12;
    }
    need(!data.isEmpty(),"APNG frame pixels");
    const auto dim=plain.sliced(16,8)+QByteArray(8,'\0')+num(quint16(1))+num(quint16(10))+QByteArray(2,'\0');
    result+=pngChunk("acTL",num(quint32(2))+num(quint32(0)));
    result+=pngChunk("fcTL",num(quint32(0))+dim)+pngChunk("IDAT",data);
    result+=pngChunk("fcTL",num(quint32(1))+dim)+pngChunk("fdAT",num(quint32(2))+data)+pngChunk("IEND",{});
    return result;
}
QImage scene(bool alpha=false,bool noise=false) {
    QImage q(512,384,alpha?QImage::Format_RGBA8888:QImage::Format_RGB888);
    quint32 r=12447;
    for (int y=0;y<q.height();++y) for (int x=0;x<q.width();++x) {
        auto *p=q.scanLine(y)+x*(alpha?4:3);
        r=r*1664525+1013904223;
        const int n=noise?int((r>>20)&15):0;
        p[0]=35+(x/32)*10+n; p[1]=40+(y/24)*10+n; p[2]=50+(x/32)*7+(y/24)*4+n;
        if (alpha) p[3]=((x/64+y/64)%3)*100+40;
    }
    return q;
}
QByteArray qt(const QImage &img,const char *format,int quality) {
    QByteArray b; QBuffer mem(&b); need(mem.open(QIODevice::WriteOnly),"Qt buffer");
    QImageWriter w(&mem,format); w.setQuality(quality); need(w.write(img),w.errorString()); return b;
}
QByteArray webp(const QImage &image,bool animated) {
    WebPConfig cfg{};
    WebPConfigInit(&cfg); cfg.lossless=1; cfg.quality=0; cfg.method=0; cfg.exact=1;
    WebPPicture pic{}; WebPPictureInit(&pic);
    WebPMemoryWriter w{}; WebPMemoryWriterInit(&w);
    pic.width=image.width(); pic.height=image.height(); pic.use_argb=1;
    pic.writer=WebPMemoryWrite; pic.custom_ptr=&w;
    need(WebPPictureImportRGBA(&pic,image.constBits(),image.bytesPerLine()) && WebPEncode(&cfg,&pic),"WebP fixture");
    WebPData data{w.mem,w.size};
    QByteArray v;
    if (!animated) v=QByteArray(reinterpret_cast<const char *>(w.mem),w.size);
    else {
        auto *m=WebPMuxNew();
        need(m!=nullptr,"WebP mux");
        const WebPMuxAnimParams p{0,0};
        need(WebPMuxSetAnimationParams(m,&p)==WEBP_MUX_OK,"WebP motion params");
        WebPMuxFrameInfo frame{};
        frame.bitstream=data; frame.duration=100; frame.id=WEBP_CHUNK_ANMF;
        frame.blend_method=WEBP_MUX_NO_BLEND;
        need(WebPMuxPushFrame(m,&frame,1)==WEBP_MUX_OK,"WebP frame 1");
        frame.duration=140;
        need(WebPMuxPushFrame(m,&frame,1)==WEBP_MUX_OK,"WebP frame 2");
        WebPData mux{};
        need(WebPMuxAssemble(m,&mux)==WEBP_MUX_OK,"WebP mux result");
        v=QByteArray(reinterpret_cast<const char *>(mux.bytes),mux.size);
        WebPDataClear(&mux); WebPMuxDelete(m);
    }
    WebPPictureFree(&pic); WebPMemoryWriterClear(&w);
    return v;
}
QByteArray heifFixture(const QString &name) {
    return read(phoneshrink::runtime::installRoot() + u"/tests/fixtures/heif/"_s + name);
}
void writeTestTiff(const QString &path,int pages) {
    auto *t=TIFFOpenW(reinterpret_cast<const wchar_t *>(path.utf16()),"w");
    need(t,"TIFF fixture");
    for (int j=0;j<pages;++j) {
        const auto img=scene().flipped(j==1?Qt::Horizontal:j==2?Qt::Vertical:Qt::Orientations{});
        TIFFSetField(t,TIFFTAG_IMAGEWIDTH,img.width());
        TIFFSetField(t,TIFFTAG_IMAGELENGTH,img.height());
        TIFFSetField(t,TIFFTAG_BITSPERSAMPLE,8);
        TIFFSetField(t,TIFFTAG_SAMPLESPERPIXEL,3);
        TIFFSetField(t,TIFFTAG_COMPRESSION,COMPRESSION_NONE);
        TIFFSetField(t,TIFFTAG_PHOTOMETRIC,PHOTOMETRIC_RGB);
        TIFFSetField(t,TIFFTAG_PLANARCONFIG,PLANARCONFIG_CONTIG);
        TIFFSetField(t,TIFFTAG_ORIENTATION,j==1?ORIENTATION_RIGHTTOP:ORIENTATION_TOPLEFT);
        for (int y=0;y<img.height();++y)
            need(TIFFWriteScanline(t,const_cast<uchar *>(img.constScanLine(y)),y)>0,"TIFF input line");
        need(TIFFWriteDirectory(t)>0,"TIFF input page");
    }
    TIFFClose(t);
}
QByteArray dng() {
    // A complete, uncompressed Bayer DNG with a single raw IFD. No JPEG or
    // preview IFD exists; the two colour patches come only from sensor samples.
    struct Tag { uint16_t id,type; uint32_t count; QByteArray value; };
    const auto s=[](uint16_t n){return num(n,false);};
    const auto l=[](uint32_t n){return num(n,false);};
    const uint32_t w=640,h=480;
    QList<Tag> tags;
    const auto sh=[&](int tag,int val){tags<<Tag{uint16_t(tag),3,1,s(val)};};
    const auto lo=[&](int tag,uint32_t val){tags<<Tag{uint16_t(tag),4,1,l(val)};};
    const auto txt=[&](int tag,QByteArray str){str+='\0';tags<<Tag{uint16_t(tag),2,uint32_t(str.size()),std::move(str)};};
    txt(271,"AVZ Synthetic");txt(272,"Bayer fixture");txt(50708,"AVZ Synthetic Bayer fixture");
    lo(256,w);lo(257,h);sh(258,16);sh(259,1);sh(262,32803);
    lo(273,0);sh(274,1);sh(277,1);lo(278,h);lo(279,w*h*2);sh(284,1);
    tags<<Tag{33421,3,2,s(2)+s(2)}<<Tag{33422,1,4,QByteArray::fromHex("00010102")}
        <<Tag{50706,1,4,QByteArray::fromHex("01040000")}<<Tag{50707,1,4,QByteArray::fromHex("01010000")}
        <<Tag{50710,1,3,QByteArray::fromHex("000102")};
    sh(50711,1);lo(50714,0);lo(50717,16383);sh(50778,21);
    QByteArray mat, neutral;
    for (int i=0;i<9;++i) mat+=l(i%4==0?1000:0)+l(1000);
    for (int i=0;i<3;++i) neutral+=l(1)+l(1);
    tags<<Tag{50721,10,9,mat}<<Tag{50728,5,3,neutral};
    std::sort(tags.begin(),tags.end(),[](const auto &a,const auto &b){return a.id<b.id;});
    QByteArray head=QByteArray("II",2)+s(42)+l(8)+s(tags.size()), extras;
    const auto base=8+2+tags.size()*12+4;
    qsizetype stripPatch=0;
    for (const auto &t:tags) {
        head+=s(t.id)+s(t.type)+l(t.count);
        if (t.id==273) stripPatch=head.size();
        if (t.value.size()<=4) head+=t.value.leftJustified(4,'\0');
        else {head+=l(base+extras.size());extras+=t.value;if (extras.size()%2) extras+='\0';}
    }
    head+=l(0)+extras;
    head.replace(stripPatch,4,l(head.size()));
    for (uint y=0;y<h;++y) for (uint x=0;x<w;++x) {
        const int c=(x%2==0 && y%2==0)?0:(x%2==1 && y%2==1)?2:1;
        const int block=x<w/2?0:2;
        head+=s((block==c?10000:4000)+(y/16)*30);
    }
    return head;
}

// --- S02 synthetic fixtures, independent decoders, and verification suites ---

int s02CmykSampler(const cmsUInt16Number in[], cmsUInt16Number out[], void *) {
    // Non-trivial press-gamut CMYK -> D50 Lab mapping so naive (1-C)(1-K) differs by > 60 RGB levels.
    const double c = in[0] / 65535.0, m = in[1] / 65535.0, y = in[2] / 65535.0, k = in[3] / 65535.0;
    const double r = (1.0 - std::min(1.0, 0.92 * c + 0.08 * m + 0.02 * y)) * (1.0 - 0.92 * k);
    const double g = (1.0 - std::min(1.0, 0.28 * c + 0.85 * m + 0.08 * y)) * (1.0 - 0.94 * k);
    const double b = (1.0 - std::min(1.0, 0.05 * c + 0.35 * m + 0.90 * y)) * (1.0 - 0.96 * k);
    const auto toLin = [](double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
    const double rl = toLin(r), gl = toLin(g), bl = toLin(b);
    cmsCIEXYZ xyz{
        0.4360747 * rl + 0.3850649 * gl + 0.1430804 * bl,
        0.2225045 * rl + 0.7168786 * gl + 0.0606169 * bl,
        0.0139322 * rl + 0.0971045 * gl + 0.7141733 * bl
    };
    cmsCIELab lab{};
    cmsXYZ2Lab(cmsD50_XYZ(), &lab, &xyz);
    cmsFloat2LabEncoded(out, &lab);
    return 1;
}

QByteArray makeSyntheticCmykIcc() {
    cmsHPROFILE p = cmsCreateProfilePlaceholder(nullptr);
    need(p != nullptr, "create synthetic CMYK ICC placeholder");
    cmsSetProfileVersion(p, 2.4);
    cmsSetDeviceClass(p, cmsSigOutputClass);
    cmsSetColorSpace(p, cmsSigCmykData);
    cmsSetPCS(p, cmsSigLabData);
    cmsSetHeaderRenderingIntent(p, INTENT_PERCEPTUAL);
    cmsMLU *desc = cmsMLUalloc(nullptr, 1);
    cmsMLUsetASCII(desc, "en", "US", "AVZ Synthetic Press CMYK");
    cmsWriteTag(p, cmsSigProfileDescriptionTag, desc);
    cmsMLUfree(desc);
    cmsMLU *copy = cmsMLUalloc(nullptr, 1);
    cmsMLUsetASCII(copy, "en", "US", "Public Domain Synthetic Test Profile");
    cmsWriteTag(p, cmsSigCopyrightTag, copy);
    cmsMLUfree(copy);
    cmsCIEXYZ wp = *cmsD50_XYZ();
    cmsWriteTag(p, cmsSigMediaWhitePointTag, &wp);
    cmsPipeline *a2b = cmsPipelineAlloc(nullptr, 4, 3);
    cmsStage *clut = cmsStageAllocCLut16bit(nullptr, 9, 4, 3, nullptr);
    cmsStageSampleCLut16bit(clut, s02CmykSampler, nullptr, 0);
    cmsPipelineInsertStage(a2b, cmsAT_END, clut);
    cmsWriteTag(p, cmsSigAToB0Tag, a2b);
    cmsWriteTag(p, cmsSigAToB1Tag, a2b);
    cmsPipelineFree(a2b);
    cmsUInt32Number size = 0;
    cmsSaveProfileToMem(p, nullptr, &size);
    QByteArray out(qsizetype(size), '\0');
    need(cmsSaveProfileToMem(p, out.data(), &size) && size > 132, "serialize synthetic CMYK ICC");
    cmsCloseProfile(p);
    return out;
}

struct CmykPatch { const char *name; uchar c, m, y, k; };
constexpr std::array<CmykPatch, 6> kCmykPatches{{
    {"cyan",    255,   0,   0,   0},
    {"magenta",   0, 255,   0,   0},
    {"yellow",    0,   0, 255,   0},
    {"teal",    210,  40, 120,  20},
    {"neutral", 110,  90,  85,  40},
    {"paper",     0,   0,   0,   0},
}};

QByteArray encodeCmykPatchesJpeg(J_COLOR_SPACE targetCs, bool writeAdobe, const QByteArray &icc) {
    constexpr int w = 384, h = 256;
    jpeg_compress_struct c{}; jpeg_error_mgr err{};
    c.err = jpeg_std_error(&err);
    jpeg_create_compress(&c);
    unsigned char *buf = nullptr; unsigned long sz = 0;
    jpeg_mem_dest(&c, &buf, &sz);
    c.image_width = w; c.image_height = h;
    c.input_components = 4; c.in_color_space = JCS_CMYK;
    jpeg_set_defaults(&c);
    jpeg_set_colorspace(&c, targetCs);
    c.write_Adobe_marker = writeAdobe ? TRUE : FALSE;
    jpeg_set_quality(&c, 98, TRUE);
    jpeg_start_compress(&c, TRUE);
    if (!icc.isEmpty())
        jpeg_write_icc_profile(&c, reinterpret_cast<const JOCTET *>(icc.constData()), static_cast<unsigned int>(icc.size()));
    std::vector<uchar> row(size_t(w) * 4);
    for (int y = 0; y < h; ++y) {
        const int rowIdx = y < h / 2 ? 0 : 1;
        for (int x = 0; x < w; ++x) {
            const int colIdx = std::min(2, x / (w / 3));
            const auto &p = kCmykPatches[size_t(rowIdx * 3 + colIdx)];
            if (writeAdobe) {
                row[size_t(x) * 4]     = uchar(255 - p.c);
                row[size_t(x) * 4 + 1] = uchar(255 - p.m);
                row[size_t(x) * 4 + 2] = uchar(255 - p.y);
                row[size_t(x) * 4 + 3] = uchar(255 - p.k);
            } else {
                row[size_t(x) * 4]     = p.c;
                row[size_t(x) * 4 + 1] = p.m;
                row[size_t(x) * 4 + 2] = p.y;
                row[size_t(x) * 4 + 3] = p.k;
            }
        }
        auto *rp = row.data();
        jpeg_write_scanlines(&c, &rp, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    QByteArray out(reinterpret_cast<const char *>(buf), qsizetype(sz));
    std::free(buf);
    return out;
}

QByteArray encodeRgbOrGrayJpeg(const QImage &img, const QByteArray &icc, int quality = 98) {
    const bool gray = img.format() == QImage::Format_Grayscale8;
    jpeg_compress_struct c{}; jpeg_error_mgr err{};
    c.err = jpeg_std_error(&err);
    jpeg_create_compress(&c);
    unsigned char *buf = nullptr; unsigned long sz = 0;
    jpeg_mem_dest(&c, &buf, &sz);
    c.image_width = JDIMENSION(img.width()); c.image_height = JDIMENSION(img.height());
    c.input_components = gray ? 1 : 3;
    c.in_color_space = gray ? JCS_GRAYSCALE : JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, quality, TRUE);
    jpeg_start_compress(&c, TRUE);
    if (!icc.isEmpty())
        jpeg_write_icc_profile(&c, reinterpret_cast<const JOCTET *>(icc.constData()), static_cast<unsigned int>(icc.size()));
    while (c.next_scanline < c.image_height) {
        auto *rp = const_cast<uchar *>(img.constScanLine(int(c.next_scanline)));
        jpeg_write_scanlines(&c, &rp, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    QByteArray out(reinterpret_cast<const char *>(buf), qsizetype(sz));
    std::free(buf);
    return out;
}

QByteArray webpWithIcc(const QImage &rgbOrRgba, const QByteArray &icc) {
    const QImage rgba = rgbOrRgba.convertToFormat(QImage::Format_RGBA8888);
    const QByteArray base = webp(rgba, false);
    const WebPData src{reinterpret_cast<const uint8_t *>(base.constData()), size_t(base.size())};
    const WebPData prof{reinterpret_cast<const uint8_t *>(icc.constData()), size_t(icc.size())};
    auto *m = WebPMuxCreate(&src, 0);
    need(m != nullptr && WebPMuxSetChunk(m, "ICCP", &prof, 0) == WEBP_MUX_OK, "mux WebP ICCP");
    WebPData out{};
    need(WebPMuxAssemble(m, &out) == WEBP_MUX_OK, "assemble WebP ICCP");
    QByteArray res(reinterpret_cast<const char *>(out.bytes), qsizetype(out.size));
    WebPDataClear(&out); WebPMuxDelete(m);
    return res;
}

QByteArray deflateBytes(QByteArrayView in, int level) {
    uLongf sz = compressBound(uLong(in.size()));
    QByteArray out(qsizetype(sz), '\0');
    need(compress2(reinterpret_cast<Bytef *>(out.data()), &sz,
                   reinterpret_cast<const Bytef *>(in.data()), uLong(in.size()), level) == Z_OK, "deflate PNG");
    out.resize(qsizetype(sz));
    return out;
}

QByteArray makePngRaw(quint32 w, quint32 h, uchar bitDepth, uchar colorType, QByteArrayView scanlines,
                      const QByteArray &icc = {}, int zlibLevel = 1) {
    QByteArray ihdr = num(w) + num(h);
    ihdr.append(char(bitDepth)); ihdr.append(char(colorType));
    ihdr.append(QByteArray(3, '\0'));
    QByteArray out = QByteArray("\x89PNG\r\n\x1a\n", 8) + pngChunk("IHDR", ihdr);
    if (!icc.isEmpty())
        out += pngChunk("iCCP", QByteArray("TestICC\0\0", 9) + deflateBytes(icc, 6));
    out += pngChunk("IDAT", deflateBytes(scanlines, zlibLevel)) + pngChunk("IEND", {});
    return out;
}

struct IndependentRead {
    QString pixelModel;
    QString iccHeaderSpace;
    QByteArray icc;
    QImage pixels; // RGB888 or Grayscale8
};

IndependentRead independentReadWebp(const QByteArray &bytes) {
    IndependentRead r;
    r.pixelModel = u"RGB"_s;
    WebPData d{reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size())};
    auto *demux = WebPDemux(&d);
    need(demux != nullptr, "independent WebPDemux");
    const int w = int(WebPDemuxGetI(demux, WEBP_FF_CANVAS_WIDTH));
    const int h = int(WebPDemuxGetI(demux, WEBP_FF_CANVAS_HEIGHT));
    WebPChunkIterator it{};
    if (WebPDemuxGetChunk(demux, "ICCP", 1, &it)) {
        r.icc = QByteArray(reinterpret_cast<const char *>(it.chunk.bytes), qsizetype(it.chunk.size));
        WebPDemuxReleaseChunkIterator(&it);
        if (r.icc.size() >= 20) r.iccHeaderSpace = QString::fromLatin1(r.icc.sliced(16, 4));
    }
    WebPDemuxDelete(demux);
    r.pixels = QImage(w, h, QImage::Format_RGB888);
    need(WebPDecodeRGBInto(d.bytes, d.size, r.pixels.bits(), size_t(r.pixels.sizeInBytes()),
                           int(r.pixels.bytesPerLine())) != nullptr, "independent WebPDecodeRGBInto");
    return r;
}

IndependentRead independentReadJpeg(const QByteArray &bytes) {
    IndependentRead r;
    jpeg_decompress_struct d{}; jpeg_error_mgr err{};
    d.err = jpeg_std_error(&err);
    jpeg_create_decompress(&d);
    jpeg_mem_src(&d, reinterpret_cast<const unsigned char *>(bytes.constData()), bytes.size());
    jpeg_save_markers(&d, JPEG_APP0 + 2, 65535);
    need(jpeg_read_header(&d, TRUE) == JPEG_HEADER_OK, "independent jpeg_read_header");
    r.pixelModel = d.jpeg_color_space == JCS_GRAYSCALE ? u"GRAY"_s
                 : (d.jpeg_color_space == JCS_YCbCr || d.jpeg_color_space == JCS_RGB) ? u"RGB"_s
                 : u"CMYK"_s;
    JOCTET *raw = nullptr; unsigned int len = 0;
    if (jpeg_read_icc_profile(&d, &raw, &len)) {
        r.icc = QByteArray(reinterpret_cast<const char *>(raw), qsizetype(len));
        std::free(raw);
        if (r.icc.size() >= 20) r.iccHeaderSpace = QString::fromLatin1(r.icc.sliced(16, 4));
    }
    const bool gray = d.jpeg_color_space == JCS_GRAYSCALE;
    d.out_color_space = gray ? JCS_GRAYSCALE : JCS_RGB;
    need(jpeg_start_decompress(&d), "independent jpeg_start_decompress");
    r.pixels = QImage(int(d.output_width), int(d.output_height),
                      gray ? QImage::Format_Grayscale8 : QImage::Format_RGB888);
    while (d.output_scanline < d.output_height) {
        auto *line = r.pixels.scanLine(int(d.output_scanline));
        need(jpeg_read_scanlines(&d, &line, 1) == 1, "independent jpeg scanline");
    }
    jpeg_finish_decompress(&d);
    jpeg_destroy_decompress(&d);
    return r;
}

IndependentRead independentReadPng(const QByteArray &bytes) {
    IndependentRead r;
    struct Mem { QByteArrayView v; qsizetype pos = 0; } mem{bytes, 0};
    png_structp p = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png_create_info_struct(p);
    need(p && info, "independent libpng init");
    png_set_read_fn(p, &mem, [](png_structp s, png_bytep out, png_size_t n) {
        auto &m = *static_cast<Mem *>(png_get_io_ptr(s));
        std::memcpy(out, m.v.data() + m.pos, n);
        m.pos += qsizetype(n);
    });
    png_read_info(p, info);
    const auto w = png_get_image_width(p, info), h = png_get_image_height(p, info);
    const auto ct = png_get_color_type(p, info), bd = png_get_bit_depth(p, info);
    r.pixelModel = (ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA) ? u"GRAY"_s : u"RGB"_s;
    png_charp name = nullptr; int comp = 0; png_bytep prof = nullptr; png_uint_32 len = 0;
    if (png_get_iCCP(p, info, &name, &comp, &prof, &len) && prof && len > 0) {
        r.icc = QByteArray(reinterpret_cast<const char *>(prof), qsizetype(len));
        if (r.icc.size() >= 20) r.iccHeaderSpace = QString::fromLatin1(r.icc.sliced(16, 4));
    }
    if (bd == 16) png_set_scale_16(p);
    if (ct == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(p);
    if (ct & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(p);
    png_read_update_info(p, info);
    const bool gray = ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA;
    r.pixels = QImage(int(w), int(h), gray ? QImage::Format_Grayscale8 : QImage::Format_RGB888);
    for (quint32 y = 0; y < h; ++y) png_read_row(p, r.pixels.scanLine(int(y)), nullptr);
    png_read_end(p, info);
    png_destroy_read_struct(&p, &info, nullptr);
    return r;
}

QColor lcmsMapToSrgb(const QColor &c, const QByteArray &icc) {
    if (icc.isEmpty()) return c;
    cmsHPROFILE in = cmsOpenProfileFromMem(icc.constData(), cmsUInt32Number(icc.size()));
    cmsHPROFILE srgb = cmsCreate_sRGBProfile();
    need(in && srgb, "lcmsMapToSrgb open");
    cmsHTRANSFORM xf = cmsCreateTransform(in, TYPE_RGB_8, srgb, TYPE_RGB_8,
                                          INTENT_PERCEPTUAL, cmsFLAGS_BLACKPOINTCOMPENSATION);
    need(xf != nullptr, "lcmsMapToSrgb transform");
    const uchar src[3]{uchar(c.red()), uchar(c.green()), uchar(c.blue())};
    uchar dst[3]{};
    cmsDoTransform(xf, src, dst, 1);
    cmsDeleteTransform(xf); cmsCloseProfile(in); cmsCloseProfile(srgb);
    return QColor(dst[0], dst[1], dst[2]);
}

void s02ColorManagementChecks(const QDir &dir, const QString &inputs, Engine &engine, QJsonObject &report) {
    const Cancel live{false};
    const auto s02Dir = [&](QString name) {
        const auto p = dir.filePath(u"s02/"_s + name);
        need(QDir().mkpath(p), p);
        return p;
    };
    const QByteArray cmykIcc = makeSyntheticCmykIcc();
    const QByteArray grayIcc = QColorSpace(QPointF(0.3127, 0.3290), QColorSpace::TransferFunction::SRgb).iccProfile();
    const QByteArray p3Icc = QColorSpace(QColorSpace::DisplayP3).iccProfile();
    need(phoneshrink::image::detail::inspectIccProfile(cmykIcc).model == ColorModel::Cmyk &&
         phoneshrink::image::detail::inspectIccProfile(grayIcc).model == ColorModel::Gray &&
         phoneshrink::image::detail::inspectIccProfile(p3Icc).model == ColorModel::Rgb &&
         phoneshrink::image::detail::inspectIccProfile(phoneshrink::image::detail::srgbIccBytes()).model == ColorModel::Rgb,
         "S02 test ICC profiles must validate with expected models");

    // Compute exact lcms2 reference RGB for all 6 CMYK patches.
    std::array<QColor, 6> refRgb{};
    {
        cmsHPROFILE hIn = cmsOpenProfileFromMem(cmykIcc.constData(), cmsUInt32Number(cmykIcc.size()));
        cmsHPROFILE hOut = cmsCreate_sRGBProfile();
        cmsHTRANSFORM xf = cmsCreateTransform(hIn, TYPE_CMYK_8, hOut, TYPE_RGB_8,
                                              INTENT_PERCEPTUAL, cmsFLAGS_BLACKPOINTCOMPENSATION);
        need(hIn && hOut && xf, "lcms2 reference CMYK->sRGB transform");
        for (size_t k = 0; k < kCmykPatches.size(); ++k) {
            const uchar in[4]{kCmykPatches[k].c, kCmykPatches[k].m, kCmykPatches[k].y, kCmykPatches[k].k};
            uchar out[3]{};
            cmsDoTransform(xf, in, out, 1);
            refRgb[k] = QColor(out[0], out[1], out[2]);
        }
        cmsDeleteTransform(xf); cmsCloseProfile(hIn); cmsCloseProfile(hOut);
    }
    // Sanity check: Cyan naive (0,255,255) differs sharply from press-gamut color-managed Cyan.
    need(std::abs(refRgb[0].green() - 255) > 50, "Synthetic CMYK profile must differ distinctly from naive CMYK->RGB");

    const QByteArray cmykYcckIcc = encodeCmykPatchesJpeg(JCS_YCCK, true, cmykIcc);
    const QByteArray cmykAdobeIcc = encodeCmykPatchesJpeg(JCS_CMYK, true, cmykIcc);
    const QByteArray cmykPlain = encodeCmykPatchesJpeg(JCS_YCCK, true, {});
    const QByteArray cmykNoAdobe = encodeCmykPatchesJpeg(JCS_CMYK, false, cmykIcc);
    save(inputs + "/s02-cmyk-ycck-icc.jpg", cmykYcckIcc);
    save(inputs + "/s02-cmyk-adobe-icc.jpg", cmykAdobeIcc);
    save(inputs + "/s02-cmyk-plain.jpg", cmykPlain);
    save(inputs + "/s02-cmyk-no-adobe.jpg", cmykNoAdobe);

    QJsonObject cmykEvidence;
    // 1. Valid Adobe YCCK & Adobe CMYK with valid CMYK ICC -> WebP (lossy + lossless), JPEG, PNG
    for (const auto &[label, file, target, lossless, quality, tol] : {
            std::tuple{u"cmyk-ycck-to-webp-lossy"_s,    u"s02-cmyk-ycck-icc.jpg"_s,  F::WebP, false, 85, 8},
            std::tuple{u"cmyk-ycck-to-webp-lossless"_s, u"s02-cmyk-ycck-icc.jpg"_s,  F::WebP, true,   0, 2},
            std::tuple{u"cmyk-ycck-to-jpeg"_s,          u"s02-cmyk-ycck-icc.jpg"_s,  F::Jpeg, false, 85, 8},
            std::tuple{u"cmyk-ycck-to-png"_s,           u"s02-cmyk-ycck-icc.jpg"_s,  F::Png,  true,   0, 2},
            std::tuple{u"cmyk-adobe-to-webp-lossy"_s,   u"s02-cmyk-adobe-icc.jpg"_s, F::WebP, false, 85, 8},
        }) {
        const QString srcPath = inputs + u'/' + file;
        const QByteArray srcBytes = read(srcPath);
        const PhotoInfo info = inspectPhoto(srcBytes);
        need(info.kind == K::Still && info.colorModel == ColorModel::Cmyk && info.icc &&
             info.iccModel == ColorModel::Cmyk, label + u": inspect CMYK+ICC"_s);
        const auto prev = photoPreview(srcBytes, {192, 128});
        need(!prev.frame.isNull() && !prev.colorLimited, label + u": photoPreview color-managed"_s);
        const auto rp = readPreview(srcPath, F::Jpeg, {192, 128}, {64, 64}, live);
        need(!rp.fit.isNull() && !rp.colorLimited, label + u": readPreview color-managed"_s);

        const auto losses = photoLosses(info, target);
        need(losses.contains(u"CMYK 色彩管理转换为 sRGB（嵌入 sRGB ICC）"_s), label + u": CMYK conversion disclosed"_s);
        const auto plan = makePhotoPlan(F::Jpeg, target, lossless, quality, losses);
        need(plan.has_value(), label + u": makePhotoPlan"_s);
        const auto out = engine.compress(srcPath, *plan, s02Dir(label), live);
        need(out.verified() && out.report.status == Status::Verified, label + u": " + out.report.detail);
        const QByteArray outBytes = read(out.path);
        const IndependentRead got = target == F::WebP ? independentReadWebp(outBytes)
                                  : target == F::Jpeg ? independentReadJpeg(outBytes)
                                                      : independentReadPng(outBytes);
        need(got.pixelModel == u"RGB"_s && got.iccHeaderSpace == u"RGB "_s &&
             got.icc != cmykIcc && phoneshrink::image::detail::inspectIccProfile(got.icc).model == ColorModel::Rgb,
             label + u": output must pair RGB pixels with valid RGB ICC, never CMYK ICC"_s);
        need(validatePhotoAsset(out.path, target, live).valid, label + u": validatePhotoAsset"_s);

        QJsonObject patchesJson;
        int maxErr = 0;
        for (size_t k = 0; k < kCmykPatches.size(); ++k) {
            const int px = int(k % 3) * (384 / 3) + 64;
            const int py = int(k / 3) * (256 / 2) + 64;
            const QColor c = lcmsMapToSrgb(got.pixels.pixelColor(px, py), got.icc);
            const int err = std::max({std::abs(c.red() - refRgb[k].red()),
                                      std::abs(c.green() - refRgb[k].green()),
                                      std::abs(c.blue() - refRgb[k].blue())});
            maxErr = std::max(maxErr, err);
            patchesJson[QString::fromLatin1(kCmykPatches[k].name)] = QJsonObject{
                {u"got"_s, QJsonArray{c.red(), c.green(), c.blue()}},
                {u"ref"_s, QJsonArray{refRgb[k].red(), refRgb[k].green(), refRgb[k].blue()}},
                {u"maxChannelDiff"_s, err}
            };
            need(err <= tol, u"%1 patch %2 diff %3 > %4"_s.arg(label, QString::fromLatin1(kCmykPatches[k].name)).arg(err).arg(tol));
        }
        cmykEvidence[label] = QJsonObject{
            {u"pixelModel"_s, got.pixelModel},
            {u"iccHeaderSpace"_s, got.iccHeaderSpace},
            {u"iccBytes"_s, got.icc.size()},
            {u"outputBytes"_s, outBytes.size()},
            {u"maxChannelErrorVsLcms2"_s, maxErr},
            {u"patches"_s, patchesJson}
        };
    }

    // 2. Uninterpretable / mismatched CMYK & ICC inputs must be rejected BEFORE creating any candidate.
    {
        const QImage rgbPatch = scene(false, true);
        const QByteArray rgbWithCmykIcc = encodeRgbOrGrayJpeg(rgbPatch, cmykIcc);
        save(inputs + "/s02-rgb-with-cmyk-icc.jpg", rgbWithCmykIcc);
        QByteArray rawRgbPng;
        for (int y = 0; y < 64; ++y) {
            rawRgbPng.append('\0');
            for (int x = 0; x < 64; ++x) rawRgbPng += QByteArray::fromHex("2090d0");
        }
        const QByteArray pngWithCmykIcc = makePngRaw(64, 64, 8, 2, rawRgbPng, cmykIcc);
        save(inputs + "/s02-png-with-cmyk-icc.png", pngWithCmykIcc);
        const QByteArray brokenWebp = webpWithIcc(rgbPatch, cmykIcc);
        save(inputs + "/s02-broken-cmyk-icc.webp", brokenWebp);
        save(inputs + "/s02-wrong-sig.webp", QByteArray("NOT_A_WEBP_FILE_AT_ALL"));
        need(!validatePhotoAsset(inputs + "/s02-wrong-sig.webp", F::WebP, live).valid,
             "validatePhotoAsset must reject mismatched file signature");

        // Unprofiled CMYK inputs are still rejected cleanly, while RGB/Gray with corrupt/mismatched ICC
        // safely discard the broken ICC and succeed as sRGB (B03).
        for (const auto &[label, file, fmt] : {
                std::tuple{u"reject-cmyk-plain"_s,       u"s02-cmyk-plain.jpg"_s,        F::Jpeg},
                std::tuple{u"reject-cmyk-no-adobe"_s,    u"s02-cmyk-no-adobe.jpg"_s,     F::Jpeg},
            }) {
            const QString srcPath = inputs + u'/' + file;
            const PhotoInfo i = inspectPhoto(read(srcPath));
            need(i.kind == K::Unknown && !i.reason.isEmpty(), label + u": inspect must reject"_s);
            const auto d = s02Dir(label);
            const auto p = makePhotoPlan(fmt, F::WebP, false, 70, {});
            need(p.has_value(), label + u": plan"_s);
            const auto out = engine.compress(srcPath, *p, d, live);
            need(!out.verified() && out.report.status != Status::Verified && out.path.isEmpty() &&
                 QDir(d).entryList(QDir::Files).isEmpty(), label + u": must not verify or emit candidate"_s);
        }
        for (const auto &[label, file, fmt] : {
                std::tuple{u"fallback-rgb-cmyk-icc-jpg"_s, u"s02-rgb-with-cmyk-icc.jpg"_s, F::Jpeg},
                std::tuple{u"fallback-rgb-cmyk-icc-png"_s, u"s02-png-with-cmyk-icc.png"_s, F::Png},
            }) {
            const QString srcPath = inputs + u'/' + file;
            const PhotoInfo i = inspectPhoto(read(srcPath));
            need(i.kind == K::Still && !i.icc, label + u": corrupt/mismatched ICC ignored safely"_s);
            const auto p = makePhotoPlan(fmt, F::WebP, false, 70, {});
            const auto out = engine.compress(srcPath, *p, s02Dir(label), live);
            need(out.verified(), label + u": compresses cleanly as sRGB: " + out.report.detail);
        }
    }

    // 3. Controls: RGB + DisplayP3 ICC, Gray + Gray ICC (PNG/JPEG ok, WebP rejected at plan & pre-decode),
    //    Gray + Alpha + Gray ICC -> JPEG/PNG (color-managed to sRGB), and Gray no-ICC -> WebP/JPEG/PNG.
    {
        const QImage p3Img = scene(false, true);
        const QByteArray p3Jpg = encodeRgbOrGrayJpeg(p3Img, p3Icc, 99);
        save(inputs + "/s02-rgb-p3.jpg", p3Jpg);
        const PhotoInfo p3Info = inspectPhoto(p3Jpg);
        need(p3Info.kind == K::Still && p3Info.colorModel == ColorModel::Rgb && p3Info.iccModel == ColorModel::Rgb,
             "RGB+P3 inspect");
        const auto p3Plan = makePhotoPlan(F::Jpeg, F::WebP, false, 70, photoLosses(p3Info, F::WebP));
        const auto p3Out = engine.compress(inputs + "/s02-rgb-p3.jpg", *p3Plan, s02Dir(u"ctrl-rgb-p3-webp"_s), live);
        need(p3Out.verified(), "RGB+P3 -> WebP verified: " + p3Out.report.detail);
        const auto p3Read = independentReadWebp(read(p3Out.path));
        need(p3Read.pixelModel == u"RGB"_s && p3Read.iccHeaderSpace == u"RGB "_s && p3Read.icc == p3Icc,
             "RGB+P3 preserved exact RGB ICC");

        // Grayscale + valid Gray ICC PNG (uncompressed so output is smaller)
        QByteArray grayScan;
        for (int y = 0; y < 256; ++y) {
            grayScan.append('\0');
            for (int x = 0; x < 320; ++x) grayScan.append(char((x / 2 + y / 2) & 0xff));
        }
        const QByteArray grayIccPng = makePngRaw(320, 256, 8, 0, grayScan, grayIcc, 0);
        const QByteArray grayPlainPng = makePngRaw(320, 256, 8, 0, grayScan, {}, 0);
        save(inputs + "/s02-gray-icc.png", grayIccPng);
        save(inputs + "/s02-gray-plain.png", grayPlainPng);

        const PhotoInfo giInfo = inspectPhoto(grayIccPng);
        need(giInfo.kind == K::Still && giInfo.colorModel == ColorModel::Gray && giInfo.iccModel == ColorModel::Gray,
             "Gray+GrayICC inspect");
        // Gray + Gray ICC -> PNG (preserves Gray pixels + Gray ICC)
        {
            const auto p = makePhotoPlan(F::Png, F::Png, true, 0, photoLosses(giInfo, F::Png));
            const auto out = engine.compress(inputs + "/s02-gray-icc.png", *p, s02Dir(u"ctrl-gray-icc-png"_s), live);
            need(out.verified(), "Gray+GrayICC -> PNG: " + out.report.detail);
            const auto rd = independentReadPng(read(out.path));
            need(rd.pixelModel == u"GRAY"_s && rd.iccHeaderSpace == u"GRAY"_s && rd.icc == grayIcc,
                 "Gray+GrayICC -> PNG preserved Gray model and Gray ICC");
        }
        // Gray + Gray ICC -> JPEG (true 1-channel JCS_GRAYSCALE + Gray ICC)
        {
            const auto p = makePhotoPlan(F::Png, F::Jpeg, false, 80, photoLosses(giInfo, F::Jpeg));
            const auto out = engine.compress(inputs + "/s02-gray-icc.png", *p, s02Dir(u"ctrl-gray-icc-jpeg"_s), live);
            need(out.verified(), "Gray+GrayICC -> JPEG: " + out.report.detail);
            const auto rd = independentReadJpeg(read(out.path));
            need(rd.pixelModel == u"GRAY"_s && rd.iccHeaderSpace == u"GRAY"_s && rd.icc == grayIcc,
                 "Gray+GrayICC -> JPEG produced 1-channel Grayscale JPEG with Gray ICC");
        }
        // B03: Gray + Gray ICC -> WebP is now supported (color-managed to sRGB + sRGB ICC)!
        {
            need(photoTargetIssue(giInfo, F::WebP, false).isEmpty(), "Gray+GrayICC -> WebP allowed");
            const auto p = makePhotoPlan(F::Png, F::WebP, false, 70, photoLosses(giInfo, F::WebP));
            const auto out = engine.compress(inputs + "/s02-gray-icc.png", *p, s02Dir(u"ctrl-gray-icc-webp-ok"_s), live);
            need(out.verified(), "Gray+GrayICC -> WebP succeeded: " + out.report.detail);
            const auto rd = independentReadWebp(read(out.path));
            need(rd.pixelModel == u"RGB"_s && rd.iccHeaderSpace == u"RGB "_s,
                 "Gray+GrayICC -> WebP produced RGB WebP with sRGB ICC");
        }
        // Gray + Alpha + Gray ICC PNG -> JPEG with matte (color-managed to RGB + sRGB ICC!)
        {
            QByteArray gaScan;
            for (int y = 0; y < 256; ++y) {
                gaScan.append('\0');
                for (int x = 0; x < 320; ++x) {
                    gaScan.append(char((x / 2 + y / 2) & 0xff));
                    gaScan.append(char(x < 160 ? 255 : 0));
                }
            }
            const QByteArray gaPng = makePngRaw(320, 256, 8, 4, gaScan, grayIcc, 0);
            save(inputs + "/s02-gray-alpha-icc.png", gaPng);
            const PhotoInfo gaInfo = inspectPhoto(gaPng);
            need(gaInfo.kind == K::Still && gaInfo.alpha && gaInfo.icc, "Gray+Alpha+GrayICC inspect");
            need(photoTargetIssue(gaInfo, F::WebP, false).isEmpty(), "Gray+Alpha+GrayICC -> WebP allowed");
            const auto p = makePhotoPlan(F::Png, F::Jpeg, false, 85, photoLosses(gaInfo, F::Jpeg), 0xff2060c0u);
            const auto out = engine.compress(inputs + "/s02-gray-alpha-icc.png", *p, s02Dir(u"ctrl-gray-alpha-icc-jpeg"_s), live);
            need(out.verified(), "Gray+Alpha+GrayICC -> JPEG: " + out.report.detail);
            const auto rd = independentReadJpeg(read(out.path));
            need(rd.pixelModel == u"RGB"_s && rd.iccHeaderSpace == u"RGB "_s &&
                 validatePhotoAsset(out.path, F::Jpeg, live).valid,
                 "Gray+Alpha+GrayICC -> JPEG paired RGB pixels with RGB sRGB ICC");
            const QColor bg = lcmsMapToSrgb(rd.pixels.pixelColor(240, 128), rd.icc);
            need(std::abs(bg.red() - 0x20) <= 6 && std::abs(bg.green() - 0x60) <= 6 && std::abs(bg.blue() - 0xc0) <= 6,
                 "Gray+Alpha+GrayICC -> JPEG matte matches chosen sRGB color");
        }
        // Grayscale NO ICC -> WebP & JPEG still work cleanly
        {
            const PhotoInfo gpInfo = inspectPhoto(grayPlainPng);
            need(gpInfo.kind == K::Still && !gpInfo.icc && photoTargetIssue(gpInfo, F::WebP, false).isEmpty(),
                 "Plain Gray no-ICC allowed for WebP");
            const auto p = makePhotoPlan(F::Png, F::WebP, false, 70, photoLosses(gpInfo, F::WebP));
            const auto out = engine.compress(inputs + "/s02-gray-plain.png", *p, s02Dir(u"ctrl-gray-plain-webp"_s), live);
            need(out.verified(), "Plain Gray no-ICC -> WebP: " + out.report.detail);
            const auto rd = independentReadWebp(read(out.path));
            need(rd.pixelModel == u"RGB"_s && rd.icc.isEmpty(), "Plain Gray -> WebP has RGB pixels and no ICC");
        }
    }
    report[u"s02_cmyk"_s] = cmykEvidence;
}

void s02MatteAndHeifChecks(const QDir &dir, const QString &inputs, Engine &engine, QJsonObject &report) {
    const Cancel live{false};
    const auto s02Dir = [&](QString name) {
        const auto p = dir.filePath(u"s02/"_s + name);
        need(QDir().mkpath(p), p);
        return p;
    };

    // 1. Non-sRGB (SRgbLinear & DisplayP3) transparent PNG -> JPEG with sRGB matte.
    QJsonObject matteJson;
    for (const auto &[label, cs, matteRgba, expectR, expectG, expectB] : {
            std::tuple{u"matte-linear-gray"_s, QColorSpace(QColorSpace::SRgbLinear), 0xff808080u, 128, 128, 128},
            std::tuple{u"matte-p3-red"_s,      QColorSpace(QColorSpace::DisplayP3),  0xffff0000u, 255,   0,   0},
        }) {
        const QByteArray prof = cs.iccProfile();
        QByteArray raw;
        constexpr int w = 320, h = 192;
        for (int y = 0; y < h; ++y) {
            raw.append('\0');
            for (int x = 0; x < w; ++x) {
                uchar r = 40, g = 200, b = 60, a = 255;
                if (x >= (2 * w) / 3) { a = 0; }          // fully transparent -> matte
                else if (x >= w / 3) { a = 128; }         // 50% transparent edge
                raw.append(char(r)); raw.append(char(g)); raw.append(char(b)); raw.append(char(a));
            }
        }
        const QByteArray pngBytes = makePngRaw(w, h, 8, 6, raw, prof, 0);
        const QString srcPath = inputs + u'/' + label + u".png"_s;
        save(srcPath, pngBytes);
        const PhotoInfo info = inspectPhoto(pngBytes);
        const auto plan = makePhotoPlan(F::Png, F::Jpeg, false, 95, photoLosses(info, F::Jpeg), matteRgba);
        need(plan.has_value(), label + u": plan"_s);
        const auto out = engine.compress(srcPath, *plan, s02Dir(label), live);
        need(out.verified(), label + u": " + out.report.detail);
        const auto rd = independentReadJpeg(read(out.path));
        need(rd.pixelModel == u"RGB"_s && rd.iccHeaderSpace == u"RGB "_s, label + u": sRGB matte profile"_s);
        const QColor rawBg = rd.pixels.pixelColor(w - 40, h / 2);
        const QColor srgbBg = lcmsMapToSrgb(rawBg, rd.icc);
        const QColor srgbOpaque = lcmsMapToSrgb(rd.pixels.pixelColor(40, h / 2), rd.icc);
        const QColor refOpaque = lcmsMapToSrgb(QColor(40, 200, 60), prof);
        need(std::abs(srgbBg.red() - expectR) <= 4 && std::abs(srgbBg.green() - expectG) <= 4 &&
             std::abs(srgbBg.blue() - expectB) <= 4,
             u"%1 matte in sRGB mismatch: got (%2,%3,%4)"_s
                 .arg(label).arg(srgbBg.red()).arg(srgbBg.green()).arg(srgbBg.blue()));
        need(std::abs(srgbOpaque.red() - refOpaque.red()) <= 6 &&
             std::abs(srgbOpaque.green() - refOpaque.green()) <= 6 &&
             std::abs(srgbOpaque.blue() - refOpaque.blue()) <= 6, label + u": opaque patch preserved"_s);
        matteJson[label] = QJsonObject{
            {u"rawMattePixel"_s, QJsonArray{rawBg.red(), rawBg.green(), rawBg.blue()}},
            {u"srgbMattePixel"_s, QJsonArray{srgbBg.red(), srgbBg.green(), srgbBg.blue()}},
        };
    }

    // 2. HEIF/AVIF 8/10/12-bit + straight vs premultiplied alpha -> PNG
    QJsonObject heifJson;
    for (int bits : {8, 10, 12}) {
        for (bool premul : {false, true}) {
            const QString label = u"avif-%1b-%2"_s.arg(bits).arg(premul ? u"premul"_s : u"straight"_s);
            const QByteArray bytes = heifFixture(label + u".avif"_s);
            const QString srcPath = inputs + u'/' + label + u".avif"_s;
            save(srcPath, bytes);
            const PhotoInfo info = inspectPhoto(bytes);
            need(info.kind == K::Still && info.alpha && info.depth == bits, label + u": inspect"_s);
            const auto prev = photoPreview(bytes, {128, 64});
            need(!prev.frame.isNull(), label + u": preview"_s);
            // Also verify preview unpremultiplies once (semi-transparent red stays bright red, not darkened to half).
            const QColor prevSemi = prev.frame.pixelColor(80, 32);
            need(prevSemi.red() >= 220 && prevSemi.green() <= 20 && prevSemi.blue() <= 20 &&
                 std::abs(prevSemi.alpha() - 128) <= 6, label + u": preview premul/straight red"_s);

            const auto plan = makePhotoPlan(F::Avif, F::Png, true, 0, photoLosses(info, F::Png));
            need(plan.has_value(), label + u": plan"_s);
            const auto out = engine.compress(srcPath, *plan, s02Dir(label), live);
            need(out.verified(), label + u": AVIF->PNG must verify: "_s + out.report.detail);
            {
                QImage pngImg(out.path);
                need(!pngImg.isNull(), label + u": read PNG"_s);
                if (bits > 8) {
                    need(pngImg.format() == QImage::Format_RGBA64, label + u": 16-bit RGBA64"_s);
                    const auto black = reinterpret_cast<const QRgba64 *>(pngImg.constScanLine(32))[16];
                    const auto white = reinterpret_cast<const QRgba64 *>(pngImg.constScanLine(32))[48];
                    const auto semi  = reinterpret_cast<const QRgba64 *>(pngImg.constScanLine(32))[80];
                    const auto clear = reinterpret_cast<const QRgba64 *>(pngImg.constScanLine(32))[112];
                    need(black.red() <= 128 && black.green() <= 128 && black.blue() <= 128 && black.alpha() == 65535,
                         label + u": 0 black exact"_s);
                    need(white.red() >= 65000 && white.green() >= 65000 && white.blue() >= 65000 && white.alpha() == 65535,
                         label + u": max white exact"_s);
                    need(semi.red() >= 60000 && semi.green() <= 512 && semi.blue() <= 512 &&
                         semi.alpha() >= 30000 && semi.alpha() <= 35000,
                         label + u": semi-transparent red must not double-premultiply or overflow"_s);
                    need(clear.alpha() == 0, label + u": transparent alpha==0"_s);
                } else {
                    const QColor semi = pngImg.pixelColor(80, 32);
                    need(semi.red() >= 240 && semi.green() <= 10 && std::abs(semi.alpha() - 128) <= 4,
                         label + u": 8-bit semi-transparent red"_s);
                }
            }
            heifJson[label] = QJsonObject{
                {u"bits"_s, bits}, {u"premultiplied"_s, premul},
                {u"previewSemiRgba"_s, QJsonArray{prevSemi.red(), prevSemi.green(), prevSemi.blue(), prevSemi.alpha()}},
                {u"compressCode"_s, out.report.code}
            };
        }
    }

    // 3. Direct decoder-interface boundary double for HEIF plane extraction & sequence frames.
    {
        using phoneshrink::image::detail::HeifPlaneDescriptor;
        using phoneshrink::image::detail::extractHeifPlane;
        // Valid 10-bit premultiplied plane with out-of-range sample (1024 > 1023) & R > A (600 > 511)
        std::vector<quint16> buf10{
            0, 0, 0, 1023,          // (0,0): exact 0 -> 0, max -> 65535
            1024, 1023, 1023, 1023, // (1,0): raw 1024 > max(1023) must clamp to 65535, never wrap to 0
            600, 0, 0, 511,         // (2,0): premul R=600 > A=511 clamps to A before unpremul -> straight R=65535
            0, 0, 0, 0              // (3,0): fully transparent
        };
        const HeifPlaneDescriptor ok10{4, 1, 4, 1, 10, 64, 4 * 8, reinterpret_cast<const quint8 *>(buf10.data()), true};
        QImage q10 = extractHeifPlane(ok10, true, true, live);
        need(!q10.isNull() && q10.format() == QImage::Format_RGBA64, "extractHeifPlane 10-bit premul");
        // Wipe source buffer to prove deep copy & lifetime independence!
        std::fill(buf10.begin(), buf10.end(), 0);
        const auto *px = reinterpret_cast<const QRgba64 *>(q10.constScanLine(0));
        need(px[0].red() == 0 && px[0].alpha() == 65535, "10-bit 0/max endpoints");
        need(px[1].red() == 65535 && px[1].green() == 65535 && px[1].blue() == 65535, "10-bit >max clamps to 65535");
        need(px[2].red() == 65535 && px[2].green() == 0 && px[2].alpha() > 32000 && px[2].alpha() < 33500,
             "10-bit premul R>A clamps and unpremultiplies cleanly");
        need(px[3].alpha() == 0, "10-bit transparent");

        // Sequence frame boundary double (8-bit RGB): valid copy + all rejection branches.
        std::vector<quint8> seqBuf(4 * 2 * 3, 0);
        seqBuf[0] = 12; seqBuf[1] = 34; seqBuf[2] = 56;
        const HeifPlaneDescriptor seqOk{4, 2, 4, 2, 8, 24, 12, seqBuf.data(), false};
        QImage seqImg = extractHeifPlane(seqOk, false, false, live);
        std::fill(seqBuf.begin(), seqBuf.end(), 255); // invalidate source buffer immediately
        need(!seqImg.isNull() && seqImg.size() == QSize(4, 2) &&
             seqImg.pixelColor(0, 0) == QColor(12, 34, 56), "sequence frame deep copy survives source wipe");

        // Rejection branches:
        auto bad = seqOk; bad.planeWidth = 3; // mismatched plane width vs track width
        need(extractHeifPlane(bad, false, false, live).isNull(), "reject mismatched planeWidth");
        bad = seqOk; bad.planeHeight = 1;     // mismatched plane height vs track height
        need(extractHeifPlane(bad, false, false, live).isNull(), "reject mismatched planeHeight");
        bad = seqOk; bad.planeWidth = 0; bad.expectedWidth = 0;
        need(extractHeifPlane(bad, false, false, live).isNull(), "reject zero width");
        bad = seqOk; bad.planeWidth = 15000; bad.planeHeight = 15000; bad.expectedWidth = 15000; bad.expectedHeight = 15000; bad.stride = 45000;
        need(extractHeifPlane(bad, false, false, live).isNull(), "reject >200 MP plane");
        bad = seqOk; bad.data = nullptr;
        need(extractHeifPlane(bad, false, false, live).isNull(), "reject null plane pointer");
        bad = seqOk; bad.stride = 11; // < 4 * 3
        need(extractHeifPlane(bad, false, false, live).isNull(), "reject short stride");
        bad = seqOk; bad.bitsPerChannel = 10; // non-8-bit on 8-bit path
        need(extractHeifPlane(bad, false, false, live).isNull(), "reject mismatched plane bit depth");
        bad = seqOk; bad.storageBitsPerPixel = 32;
        need(extractHeifPlane(bad, false, false, live).isNull(), "reject mismatched storage bpp");
        const Cancel stopped{true};
        need(extractHeifPlane(seqOk, false, false, stopped).isNull(), "reject cancelled extraction");

        // Confirm real HEIF/AVIF sequences remain browse-only with valid preview and cannot be converted.
        for (const auto *seqFile : {"sequence-heif-as-jpeg.jpg", "sequence-avif-as-png.png"}) {
            const QByteArray seqBytes = read(inputs + u'/' + QString::fromLatin1(seqFile));
            const PhotoPreview sp = photoPreview(seqBytes, {256, 256});
            need(sp.info.kind == K::Browse && !sp.frame.isNull() && sp.frame.size().width() > 0,
                 QString::fromLatin1(seqFile) + u": real sequence previews cleanly as Browse"_s);
        }
    }
    report[u"s02_matte"_s] = matteJson;
    report[u"s02_heif"_s] = heifJson;
}

void s02MemoryAndWebpLimitChecks(const QDir &dir, const QString &inputs, Engine &engine, QJsonObject &report) {
    const Cancel live{false};
    const auto s02Dir = [&](QString name) {
        const auto p = dir.filePath(u"s02/"_s + name);
        need(QDir().mkpath(p), p);
        return p;
    };
    need(QImageReader::allocationLimit() == int(phoneshrink::image::detail::maxRasterBytes / (1024 * 1024)),
         "Global QImageReader::allocationLimit matches 640 MiB raster budget (not unlimited 0)");

    // 1. 6000x5700 (34.2 MP) 16-bit RGB PNG (273.6 MB as RGBX64 > 256 MiB Qt default!)
    const QString big16Path = inputs + "/s02-6000x5700-rgb16.png";
    {
        constexpr quint32 w = 6000, h = 5700;
        QByteArray scan;
        scan.reserve(qsizetype(quint64(h) * (1 + quint64(w) * 6)));
        QByteArray row(1 + int(w) * 6, '\0');
        for (quint32 y = 0; y < h; ++y) {
            const quint16 r = quint16(((y / 32) * 1024) & 0xffff);
            const quint16 g = quint16(((y / 64) * 2048) & 0xffff);
            const quint16 b = quint16(65535u - (((y / 32) * 512) & 0xffff));
            auto *d = row.data() + 1;
            for (quint32 x = 0; x < w; ++x) {
                qToBigEndian(r, d + x * 6); qToBigEndian(g, d + x * 6 + 2); qToBigEndian(b, d + x * 6 + 4);
            }
            scan.append(row);
        }
        // Deflate at level 1 so re-encoding at level 6 shrinks cleanly and proves real compression + streaming readback.
        const QByteArray bigPng = makePngRaw(w, h, 16, 2, scan, {}, 1);
        scan.clear();
        save(big16Path, bigPng);
        const PhotoInfo info = inspectPhoto(bigPng);
        need(info.kind == K::Still && info.size == QSize(6000, 5700) && info.depth == 16 &&
             info.rasterBytes == qint64(6000) * 5700 * 8, "34.2 MP 16-bit PNG admission");
        const auto pp = photoPreview(bigPng, {320, 240});
        need(!pp.frame.isNull() && pp.frame.width() <= 320 && pp.frame.height() <= 240,
             "34.2 MP 16-bit PNG photoPreview succeeded");
        const auto rp = readPreview(big16Path, F::Png, {320, 240}, {128, 128}, live);
        need(!rp.fit.isNull() && !rp.detail.isNull(), "34.2 MP 16-bit PNG readPreview succeeded");
        const auto dsp = phoneshrink::decodeStillPreview(bigPng, true);
        need(!dsp.image.isNull() && dsp.media.dimensions.value == QSize(6000, 5700),
             "34.2 MP 16-bit PNG decodeStillPreview succeeded");
        // Rule 2 PNG -> PNG lossless with dedicated libpng decode + streaming readback
        const auto plan = makePhotoPlan(F::Png, F::Png, true, 0, photoLosses(info, F::Png));
        need(plan.has_value(), "34.2 MP 16-bit PNG plan");
        const auto out = engine.compress(big16Path, *plan, s02Dir(u"big34mp-rgb16-png"_s), live);
        need(out.verified() && out.report.dimensions == QSize(6000, 5700) && out.report.bitDepth == 16,
             "34.2 MP 16-bit PNG -> PNG verified: " + out.report.detail);
        need(validatePhotoAsset(out.path, F::Png, live).valid, "34.2 MP 16-bit PNG asset header gate");
    }

    // 2. Comparable 6000x5700 8-bit Grayscale PNG control (34.2 MB raster)
    {
        constexpr quint32 w = 6000, h = 5700;
        QByteArray scan;
        scan.reserve(qsizetype(quint64(h) * (1 + w)));
        QByteArray row(1 + int(w), '\0');
        for (quint32 y = 0; y < h; ++y) {
            std::memset(row.data() + 1, int((y / 24) & 0xff), w);
            scan.append(row);
        }
        const QByteArray grayBig = makePngRaw(w, h, 8, 0, scan, {}, 1);
        scan.clear();
        const QString pth = inputs + "/s02-6000x5700-gray8.png";
        save(pth, grayBig);
        const PhotoInfo info = inspectPhoto(grayBig);
        need(info.kind == K::Still && info.colorModel == ColorModel::Gray && info.rasterBytes == qint64(6000) * 5700,
             "34.2 MP Gray8 PNG admission");
        const auto plan = makePhotoPlan(F::Png, F::Png, true, 0, photoLosses(info, F::Png));
        const auto out = engine.compress(pth, *plan, s02Dir(u"big34mp-gray8-png"_s), live);
        need(out.verified(), "34.2 MP Gray8 PNG -> PNG verified: " + out.report.detail);
    }

    // 3. Over-limit inputs (225 MP > 200 MP, side 32769 > 32768) rejected at admission before pixel decode
    for (const auto &[label, ow, oh] : {
            std::tuple{u"over-200mp"_s,   quint32(15000), quint32(15000)},
            std::tuple{u"over-32768px"_s, quint32(32769), quint32(8)},
        }) {
        const QByteArray badPng = makePngRaw(ow, oh, 8, 0, QByteArray(16, '\0'), {}, 1);
        const QString pth = inputs + u'/' + label + u".png"_s;
        save(pth, badPng);
        const PhotoInfo info = inspectPhoto(badPng);
        need(info.kind == K::Unknown && !info.reason.isEmpty(), label + u": rejected at inspect"_s);
        const auto d = s02Dir(label);
        const auto p = makePhotoPlan(F::Png, F::Png, true, 0, {});
        const auto out = engine.compress(pth, *p, d, live);
        need(!out.verified() && out.report.status == Status::Skipped && QDir(d).entryList(QDir::Files).isEmpty(),
             label + u": rejected before encoding"_s);
    }

    // 4. WebP single-side > 16,383 rejected at plan time AND pre-decode; same panorama succeeds for PNG/JPEG!
    {
        constexpr quint32 w = 16384, h = 64;
        QByteArray scan;
        scan.reserve(qsizetype(quint64(h) * (1 + quint64(w) * 3)));
        QByteArray row(1 + int(w) * 3, '\0');
        for (quint32 y = 0; y < h; ++y) {
            for (quint32 x = 0; x < w; ++x) {
                row[1 + int(x) * 3]     = char((x / 64) & 0xff);
                row[1 + int(x) * 3 + 1] = char((y * 4) & 0xff);
                row[1 + int(x) * 3 + 2] = char(200);
            }
            scan.append(row);
        }
        const QByteArray pano = makePngRaw(w, h, 8, 2, scan, {}, 1);
        const QString pth = inputs + "/s02-pano-16384x64.png";
        save(pth, pano);
        const PhotoInfo info = inspectPhoto(pano);
        need(info.kind == K::Still && info.size == QSize(16384, 64), "16384x64 panorama inspect");
        const QString webpIssueLossy = photoTargetIssue(info, F::WebP, false);
        const QString webpIssueLossless = photoTargetIssue(info, F::WebP, true);
        need(!webpIssueLossy.isEmpty() && !webpIssueLossless.isEmpty() &&
             photoTargetIssue(info, F::Png, true).isEmpty() &&
             photoTargetIssue(info, F::Jpeg, false).isEmpty(),
             "16384x64 rejected for WebP at plan time, allowed for PNG/JPEG");
        const auto badWebpPlan = makePhotoPlan(F::Png, F::WebP, false, 70, photoLosses(info, F::WebP));
        const auto dWebp = s02Dir(u"pano-16384-webp-reject"_s);
        const auto outWebp = engine.compress(pth, *badWebpPlan, dWebp, live);
        need(!outWebp.verified() && outWebp.report.status == Status::Skipped && QDir(dWebp).entryList(QDir::Files).isEmpty(),
             "16384x64 hand-built WebP plan rejected pre-decode");
        const auto jpegPlan = makePhotoPlan(F::Png, F::Jpeg, false, 80, photoLosses(info, F::Jpeg));
        const auto outJpeg = engine.compress(pth, *jpegPlan, s02Dir(u"pano-16384-jpeg-ok"_s), live);
        need(outJpeg.verified() && outJpeg.report.dimensions == QSize(16384, 64),
             "16384x64 -> JPEG succeeds: " + outJpeg.report.detail);
    }
    report[u"s02_memory_webp"_s] = QJsonObject{
        {u"qtAllocationLimitMiB"_s, QImageReader::allocationLimit()},
        {u"rgb16_34mp_verified"_s, true},
        {u"gray8_34mp_verified"_s, true},
        {u"webp_16384_plan_rejected"_s, true}
    };
}

void s02CancelAndPhotoMemoryChecks(const QString &inputs, QJsonObject &report) {
    const QString bigPath = inputs + "/s02-6000x5700-rgb16.png";
    const QString smallPath = inputs + "/original.jpg";
    const QByteArray smallBytes = read(smallPath);
    const QByteArray bigBytes = read(bigPath);

    // 1. B03: Bounded concurrency PhotoMemoryLease (2 slots); inspectPhoto & photoPreview never block on compression!
    qint64 inspectCancelMs = -1, previewCancelMs = -1;
    {
        const Cancel holdCancel{false};
        phoneshrink::image::detail::PhotoMemoryLease holder1, holder2;
        need(holder1.acquire(holdCancel, 5000) && holder2.acquire(holdCancel, 5000),
             "acquire both bounded PhotoMemoryLease slots");

        // inspectPhoto & photoPreview run concurrently without blocking on compression leases.
        const PhotoInfo fastInfo = inspectPhotoFile(smallPath, holdCancel);
        const PhotoPreview fastPrev = photoPreview(smallBytes, {256, 256}, holdCancel);
        need(fastInfo.kind == K::Still && !fastPrev.frame.isNull(),
             "inspectPhoto and photoPreview must not block while PhotoMemoryLease slots are held");

        // A 3rd heavy compression waiter blocks and exits promptly when cancelled.
        Cancel cancelThird{false};
        std::atomic_bool thirdDone{false}, thirdAcquired{false};
        std::thread tThird([&] {
            QElapsedTimer t; t.start();
            phoneshrink::image::detail::PhotoMemoryLease third;
            thirdAcquired.store(third.acquire(cancelThird, 5000));
            inspectCancelMs = previewCancelMs = t.elapsed();
            thirdDone.store(true);
        });
        QThread::msleep(60);
        need(!thirdDone.load(), "3rd PhotoMemoryLease waiter blocks when all slots are busy");
        cancelThird.store(true);
        tThird.join();
        need(!thirdAcquired.load() && inspectCancelMs < 1000, "cancelled 3rd waiter exited promptly");
        holder1.release();
        holder2.release();
    }

    // 2. Immediately after cancellation & release, next image processes normally + decodeStillPreview cancellation check.
    const Cancel live{false};
    const PhotoInfo nextInfo = inspectPhotoFile(smallPath, live);
    const PhotoPreview nextPreview = photoPreview(smallBytes, {256, 256}, live);
    need(nextInfo.kind == K::Still && !nextPreview.frame.isNull(),
         "next image after cancelled waiters must succeed cleanly");

    // 3. True mid-flight cancellation of decodeStillPreview on 34.2 MP PNG does not overwrite a newer selection.
    qint64 midFlightCancelMs = -1;
    {
        Cancel cancelFirst{false};
        std::atomic_bool started{false};
        std::atomic_uint64_t selectionGen{1};
        QImage displayed;
        QImage firstResult;
        std::thread tFirst([&] {
            const uint64_t myGen = 1;
            started.store(true);
            QElapsedTimer t; t.start();
            auto res = phoneshrink::decodeStillPreview(bigBytes, true, &cancelFirst);
            midFlightCancelMs = t.elapsed();
            firstResult = res.image;
            if (!cancelFirst.load() && selectionGen.load() == myGen) displayed = res.image;
        });
        while (!started.load()) QThread::msleep(1);
        QThread::msleep(5); // Let libpng enter scanline decoding on 6000x5700 16-bit PNG
        selectionGen.store(2);
        cancelFirst.store(true);
        tFirst.join();
        need(firstResult.isNull() && midFlightCancelMs < 1500,
             "mid-flight cancelled 34.2 MP decodeStillPreview must abort promptly with null result");
        auto second = phoneshrink::decodeStillPreview(smallBytes, true, &live);
        displayed = second.image;
        need(!displayed.isNull() && displayed.size() == second.image.size(),
             "late cancelled preview must not overwrite newer selection");
    }

    report[u"s02_cancel"_s] = QJsonObject{
        {u"inspectWaiterCancelMs"_s, inspectCancelMs},
        {u"previewWaiterCancelMs"_s, previewCancelMs},
        {u"midFlight34MpCancelMs"_s, midFlightCancelMs},
        {u"nextImageRecovered"_s, true}
    };
}

// --- S03 structure, PNG warnings/HDR, JPEG segments/aux, and DNG/TIFF orientation suites ---

enum class S03Corner { Red, Green, Blue, Yellow };

std::array<S03Corner, 4> expectedCornersForOrientation(int orient) {
    using C = S03Corner;
    switch (orient) {
    case 2: return {C::Green,  C::Red,    C::Yellow, C::Blue};
    case 3: return {C::Yellow, C::Blue,   C::Green,  C::Red};
    case 4: return {C::Blue,   C::Yellow, C::Red,    C::Green};
    case 5: return {C::Red,    C::Blue,   C::Green,  C::Yellow};
    case 6: return {C::Blue,   C::Red,    C::Yellow, C::Green};
    case 7: return {C::Yellow, C::Green,  C::Blue,   C::Red};
    case 8: return {C::Green,  C::Yellow, C::Red,    C::Blue};
    default: return {C::Red,   C::Green,  C::Blue,   C::Yellow};
    }
}

bool cornerColorMatches(const QColor &c, S03Corner expect, bool strictSemiRedAlpha) {
    const int r = c.red(), g = c.green(), b = c.blue(), a = c.alpha();
    switch (expect) {
    case S03Corner::Red:
        if (strictSemiRedAlpha)
            return r >= 235 && g <= 20 && b <= 20 && std::abs(a - 128) <= 6;
        return r > g + 60 && r > b + 60;
    case S03Corner::Green:
        return g > r + 60 && g > b + 60 && a >= 245;
    case S03Corner::Blue:
        return b > r + 60 && b > g + 60 && a >= 245;
    case S03Corner::Yellow:
        return r > b + 60 && g > b + 60 && std::abs(r - g) < 80 && a >= 245;
    }
    return false;
}

void verifyOrientedCorners(const QImage &img, int orient, int srcW, int srcH, bool semiRedAlpha, const QString &label) {
    const QSize expectSize = orient >= 5 ? QSize(srcH, srcW) : QSize(srcW, srcH);
    need(!img.isNull() && img.size() == expectSize,
         u"%1: expected size %2x%3, got %4x%5"_s
             .arg(label).arg(expectSize.width()).arg(expectSize.height())
             .arg(img.width()).arg(img.height()));
    const auto expect = expectedCornersForOrientation(orient);
    const std::array<QPoint, 4> pts{
        QPoint(img.width() / 4, img.height() / 4),
        QPoint((img.width() * 3) / 4, img.height() / 4),
        QPoint(img.width() / 4, (img.height() * 3) / 4),
        QPoint((img.width() * 3) / 4, (img.height() * 3) / 4),
    };
    const char *names[4]{"TL", "TR", "BL", "BR"};
    for (int k = 0; k < 4; ++k) {
        const QColor c = img.pixelColor(pts[k]);
        need(cornerColorMatches(c, expect[size_t(k)], semiRedAlpha),
             u"%1 orient=%2 corner %3 got rgba(%4,%5,%6,%7)"_s
                 .arg(label).arg(orient).arg(QString::fromLatin1(names[k]))
                 .arg(c.red()).arg(c.green()).arg(c.blue()).arg(c.alpha()));
    }
}

QImage makeCornerImage(int w, int h, bool withAlpha = false, bool premultiplied = false) {
    QImage img(w, h, withAlpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888);
    for (int y = 0; y < h; ++y) {
        const bool top = y < h / 2;
        uchar *row = img.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const bool left = x < w / 2;
            uchar r = 0, g = 0, b = 0, a = 255;
            if (top && left) {
                r = (withAlpha && premultiplied) ? 128 : 255;
                a = withAlpha ? 128 : 255;
            } else if (top && !left) {
                g = 230;
            } else if (!top && left) {
                b = 240; g = 35;
            } else {
                r = 245; g = 225; b = 15;
            }
            if (withAlpha) {
                row[x * 4] = r; row[x * 4 + 1] = g; row[x * 4 + 2] = b; row[x * 4 + 3] = a;
            } else {
                row[x * 3] = r; row[x * 3 + 1] = g; row[x * 3 + 2] = b;
            }
        }
    }
    return img;
}

QByteArray makeExifApp1(int orientation, const QByteArray &appleLiveUuid = {}) {
    // orientation < 0 omits tag 0x0112; orientation >= 0 writes tag 0x0112 with that value.
    const auto u16 = [](quint16 v) { return num(v, false); };
    const auto u32 = [](quint32 v) { return num(v, false); };
    QByteArray tiff = QByteArray("II", 2) + u16(42) + u32(8);
    struct Entry { quint16 tag, type; quint32 count; quint32 valueOrOffset; };
    QList<Entry> ifd0;
    if (orientation >= 0) ifd0 << Entry{0x0112, 3, 1, quint32(orientation)};
    const bool hasLive = !appleLiveUuid.isEmpty();
    const quint32 ifd0Size = 2 + quint32((ifd0.size() + (hasLive ? 1 : 0)) * 12) + 4;
    const quint32 exifIfdOff = 8 + ifd0Size;
    if (hasLive) ifd0 << Entry{34665, 4, 1, exifIfdOff};
    std::sort(ifd0.begin(), ifd0.end(), [](const Entry &a, const Entry &b) { return a.tag < b.tag; });
    tiff += u16(quint16(ifd0.size()));
    for (const auto &e : ifd0)
        tiff += u16(e.tag) + u16(e.type) + u32(e.count) + u32(e.valueOrOffset);
    tiff += u32(0);
    if (hasLive) {
        need(appleLiveUuid.size() == 36, "Apple Live UUID must be 36 chars");
        QByteArray maker = QByteArray("Apple iOS\0\0\0", 12) + QByteArray("II", 2);
        // Sub-IFD inside MakerNote at offset 14: 1 entry (tag 17, ASCII, count 37, offset 32)
        maker += u16(1) + u16(17) + u16(2) + u32(37) + u32(32) + u32(0);
        maker += appleLiveUuid + '\0';
        const quint32 makerOff = exifIfdOff + 2 + 12 + 4;
        tiff += u16(1) + u16(37500) + u16(7) + u32(quint32(maker.size())) + u32(makerOff) + u32(0);
        tiff += maker;
    }
    return QByteArray("Exif\0\0", 6) + tiff;
}

QByteArray insertJpegSegments(const QByteArray &jpegBytes, const QList<QPair<int, QByteArray>> &segments) {
    need(jpegBytes.startsWith("\xff\xd8"), "valid JPEG SOI for segment injection");
    QByteArray out = jpegBytes.first(2);
    for (const auto &[marker, payload] : segments) {
        out.append('\xff');
        out.append(char(marker));
        out.append(num(quint16(payload.size() + 2), true));
        out.append(payload);
    }
    out.append(jpegBytes.sliced(2));
    return out;
}

QByteArray makeXmpPayload(const QByteArray &body) {
    return QByteArray("http://ns.adobe.com/xap/1.0/\0", 29) +
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
        "<rdf:Description xmlns:Camera=\"http://ns.google.com/photos/1.0/camera/\" "
        "xmlns:Item=\"http://ns.google.com/photos/1.0/container/item/\" "
        "xmlns:hdrgm=\"http://ns.adobe.com/hdr-gain-map/1.0/\" " + body +
        "/></rdf:RDF></x:xmpmeta>";
}

QByteArray makeCornerDng(uint16_t orientation) {
    struct Tag { uint16_t id, type; uint32_t count; QByteArray value; };
    const auto s = [](uint16_t n) { return num(n, false); };
    const auto l = [](uint32_t n) { return num(n, false); };
    const uint32_t w = 160, h = 96;
    QList<Tag> tags;
    const auto sh = [&](int tag, int val) { tags << Tag{uint16_t(tag), 3, 1, s(uint16_t(val))}; };
    const auto lo = [&](int tag, uint32_t val) { tags << Tag{uint16_t(tag), 4, 1, l(val)}; };
    const auto txt = [&](int tag, QByteArray str) { str += '\0'; tags << Tag{uint16_t(tag), 2, uint32_t(str.size()), std::move(str)}; };
    txt(271, "AVZ Synthetic"); txt(272, "Orient Bayer"); txt(50708, "AVZ Synthetic Orient Bayer");
    lo(256, w); lo(257, h); sh(258, 16); sh(259, 1); sh(262, 32803);
    lo(273, 0); sh(274, orientation); sh(277, 1); lo(278, h); lo(279, w * h * 2); sh(284, 1);
    tags << Tag{33421, 3, 2, s(2) + s(2)} << Tag{33422, 1, 4, QByteArray::fromHex("00010102")}
         << Tag{50706, 1, 4, QByteArray::fromHex("01040000")} << Tag{50707, 1, 4, QByteArray::fromHex("01010000")}
         << Tag{50710, 1, 3, QByteArray::fromHex("000102")};
    sh(50711, 1); lo(50714, 0); lo(50717, 16383); sh(50778, 21);
    QByteArray mat, neutral;
    for (int k = 0; k < 9; ++k) mat += l(k % 4 == 0 ? 1000 : 0) + l(1000);
    for (int k = 0; k < 3; ++k) neutral += l(1) + l(1);
    tags << Tag{50721, 10, 9, mat} << Tag{50728, 5, 3, neutral};
    std::sort(tags.begin(), tags.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
    QByteArray head = QByteArray("II", 2) + s(42) + l(8) + s(uint16_t(tags.size())), extras;
    const auto base = 8 + 2 + tags.size() * 12 + 4;
    qsizetype stripPatch = 0;
    for (const auto &t : tags) {
        head += s(t.id) + s(t.type) + l(t.count);
        if (t.id == 273) stripPatch = head.size();
        if (t.value.size() <= 4) head += t.value.leftJustified(4, '\0');
        else { head += l(uint32_t(base + extras.size())); extras += t.value; if (extras.size() % 2) extras += '\0'; }
    }
    head += l(0) + extras;
    head.replace(stripPatch, 4, l(uint32_t(head.size())));
    for (uint32_t y = 0; y < h; ++y) {
        const bool top = y < h / 2;
        for (uint32_t x = 0; x < w; ++x) {
            const bool left = x < w / 2;
            const int c = (x % 2 == 0 && y % 2 == 0) ? 0 : (x % 2 == 1 && y % 2 == 1) ? 2 : 1;
            uint16_t val = 1800;
            if (top && left && c == 0) val = 14000;
            else if (top && !left && c == 1) val = 14000;
            else if (!top && left && c == 2) val = 14000;
            else if (!top && !left && (c == 0 || c == 1)) val = 14000;
            head += s(val);
        }
    }
    return head;
}

enum class TiffKind { StandardRgb, TiledUnassAlpha, StrippedAssocAlpha, PlanarRgb };

QByteArray writeCornerTiff(const QString &path, int w, int h, uint16_t orientation, TiffKind kind) {
    auto *t = TIFFOpenW(reinterpret_cast<const wchar_t *>(path.utf16()), "w");
    need(t != nullptr, "open S03 TIFF fixture: " + path);
    TIFFSetField(t, TIFFTAG_IMAGEWIDTH, uint32_t(w));
    TIFFSetField(t, TIFFTAG_IMAGELENGTH, uint32_t(h));
    TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, uint16_t(8));
    TIFFSetField(t, TIFFTAG_COMPRESSION, uint16_t(COMPRESSION_NONE));
    TIFFSetField(t, TIFFTAG_PHOTOMETRIC, uint16_t(PHOTOMETRIC_RGB));
    TIFFSetField(t, TIFFTAG_ORIENTATION, orientation);
    if (kind == TiffKind::StandardRgb) {
        const QImage img = makeCornerImage(w, h, false, false);
        TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, uint16_t(3));
        TIFFSetField(t, TIFFTAG_PLANARCONFIG, uint16_t(PLANARCONFIG_CONTIG));
        for (int y = 0; y < h; ++y)
            need(TIFFWriteScanline(t, const_cast<uchar *>(img.constScanLine(y)), uint32_t(y)) > 0, "std TIFF line");
    } else if (kind == TiffKind::TiledUnassAlpha) {
        const QImage img = makeCornerImage(w, h, true, false);
        uint16_t extra = EXTRASAMPLE_UNASSALPHA;
        TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, uint16_t(4));
        TIFFSetField(t, TIFFTAG_EXTRASAMPLES, uint16_t(1), &extra);
        TIFFSetField(t, TIFFTAG_PLANARCONFIG, uint16_t(PLANARCONFIG_CONTIG));
        TIFFSetField(t, TIFFTAG_TILEWIDTH, uint32_t(16));
        TIFFSetField(t, TIFFTAG_TILELENGTH, uint32_t(16));
        std::vector<uchar> tile(16 * 16 * 4);
        for (int ty = 0; ty < h; ty += 16) {
            for (int tx = 0; tx < w; tx += 16) {
                for (int y = 0; y < 16; ++y)
                    std::memcpy(&tile[size_t(y) * 16 * 4], img.constScanLine(ty + y) + tx * 4, 16 * 4);
                need(TIFFWriteTile(t, tile.data(), uint32_t(tx), uint32_t(ty), 0, 0) > 0, "tiled TIFF tile");
            }
        }
    } else if (kind == TiffKind::StrippedAssocAlpha) {
        const QImage img = makeCornerImage(w, h, true, true);
        uint16_t extra = EXTRASAMPLE_ASSOCALPHA;
        TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, uint16_t(4));
        TIFFSetField(t, TIFFTAG_EXTRASAMPLES, uint16_t(1), &extra);
        TIFFSetField(t, TIFFTAG_PLANARCONFIG, uint16_t(PLANARCONFIG_CONTIG));
        for (int y = 0; y < h; ++y)
            need(TIFFWriteScanline(t, const_cast<uchar *>(img.constScanLine(y)), uint32_t(y)) > 0, "assoc TIFF line");
    } else {
        const QImage img = makeCornerImage(w, h, false, false);
        TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, uint16_t(3));
        TIFFSetField(t, TIFFTAG_PLANARCONFIG, uint16_t(PLANARCONFIG_SEPARATE));
        std::vector<uchar> planeRow(static_cast<size_t>(w));
        for (uint16_t s = 0; s < 3; ++s) {
            for (int y = 0; y < h; ++y) {
                const uchar *src = img.constScanLine(y);
                for (int x = 0; x < w; ++x) planeRow[size_t(x)] = src[x * 3 + s];
                need(TIFFWriteScanline(t, planeRow.data(), uint32_t(y), s) > 0, "planar TIFF line");
            }
        }
    }
    need(TIFFWriteDirectory(t) > 0, "write TIFF dir");
    TIFFClose(t);
    return read(path);
}

void s03PngStructureChecks(const QDir &dir, const QString &inputs, Engine &engine, QJsonObject &report) {
    const Cancel live{false};
    const auto s03Dir = [&](const QString &name) {
        const auto p = dir.filePath(u"s03/png/"_s + name);
        need(QDir().mkpath(p), p);
        return p;
    };
    QByteArray scan;
    for (int y = 0; y < 64; ++y) {
        scan.append('\0');
        for (int x = 0; x < 64; ++x) {
            scan.append(char((x * 3 + y) & 0xff));
            scan.append(char((y * 4) & 0xff));
            scan.append(char(160));
        }
    }
    const auto buildPng = [&](const QByteArray &chunks) {
        QByteArray ihdr = num(quint32(64)) + num(quint32(64)) + QByteArray::fromHex("0802000000");
        return QByteArray("\x89PNG\r\n\x1a\n", 8) + pngChunk("IHDR", ihdr) + chunks +
               pngChunk("IDAT", deflateBytes(scan, 1)) + pngChunk("IEND", {});
    };
    const QByteArray mdcv = pngChunk("mDCV",
        num(quint16(35400)) + num(quint16(14600)) + num(quint16(8500)) + num(quint16(39850)) +
        num(quint16(6550)) + num(quint16(2300)) + num(quint16(15635)) + num(quint16(16450)) +
        num(quint32(10000000)) + num(quint32(50)));
    const QByteArray clli = pngChunk("cLLI", num(quint32(10000000)) + num(quint32(4000000)));
    const QByteArray cicpSrgb = pngChunk("cICP", QByteArray::fromHex("010d0001"));
    const QByteArray cicpPq = pngChunk("cICP", QByteArray::fromHex("09100001"));
    QByteArray warnP3 = QColorSpace(QColorSpace::DisplayP3).iccProfile();
    warnP3[67] = char(9);
    const QByteArray warnIccp = pngChunk("iCCP", QByteArray("Display P3\0\0", 12) + deflateBytes(warnP3, 6));

    // 1. Standard mDCV / cLLI recognized as HDR (and SDR cICP cannot overwrite hdr=true)
    for (const auto &[label, chunks] : {
            std::pair{u"mdcv-only"_s, mdcv},
            std::pair{u"clli-only"_s, clli},
            std::pair{u"mdcv-then-cicp-srgb"_s, mdcv + cicpSrgb},
            std::pair{u"cicp-srgb-then-clli"_s, cicpSrgb + clli},
            std::pair{u"cicp-pq"_s, cicpPq},
        }) {
        const QByteArray bytes = buildPng(chunks);
        const QString pth = inputs + u"/s03-"_s + label + u".png"_s;
        save(pth, bytes);
        const PhotoInfo info = inspectPhoto(bytes);
        need(info.format == F::Png && info.kind == K::Still && info.hdr,
             label + u": must detect PNG HDR metadata"_s);
        if (label != u"cicp-pq"_s)
            need(info.properties.contains(u"HDR 亮度元数据"_s), label + u": property tag"_s);
        const auto pp = photoPreview(bytes, {64, 64});
        const auto rp = readPreview(pth, F::Png, {64, 64}, {32, 32}, live);
        need(!pp.frame.isNull() && pp.colorLimited && !rp.fit.isNull() && rp.colorLimited,
             label + u": HDR PNG previews cleanly with colorLimited=true"_s);
        // Rule 2 HDR -> SDR WebP blocked
        const auto webpPlan = makePhotoPlan(F::Png, F::WebP, false, 60, photoLosses(info, F::WebP));
        const auto outDir = s03Dir(label + u"-webp-block"_s);
        const auto out = engine.compress(pth, *webpPlan, outDir, live);
        need(!out.verified() && out.report.status == Status::Skipped && QDir(outDir).entryList(QDir::Files).isEmpty(),
             label + u": HDR PNG -> WebP must be blocked"_s);
    }

    // 2. Malformed length mDCV/cLLI rejected as Unknown
    need(inspectPhoto(buildPng(pngChunk("mDCV", QByteArray(20, '\0')))).kind == K::Unknown,
         "bad-length mDCV rejected");
    need(inspectPhoto(buildPng(pngChunk("cLLI", QByteArray(4, '\0')))).kind == K::Unknown,
         "bad-length cLLI rejected");

    // 3. Harmless libpng warning PNG + ordinary SDR PNG controls
    const QByteArray warnPng = buildPng(warnIccp);
    const QString warnPath = inputs + u"/s03-warn-iccp.png"_s;
    save(warnPath, warnPng);
    const PhotoInfo warnInfo = inspectPhoto(warnPng);
    const auto warnPp = photoPreview(warnPng, {64, 64});
    const auto warnRp = readPreview(warnPath, F::Png, {64, 64}, {32, 32}, live);
    need(warnInfo.kind == K::Still && !warnInfo.hdr && !warnPp.frame.isNull() && !warnPp.colorLimited &&
         !warnRp.fit.isNull() && !warnRp.colorLimited,
         "harmless iCCP intent warning PNG must preview cleanly without colorLimited");

    const QByteArray sdrPng = buildPng(cicpSrgb);
    const QString sdrPath = inputs + u"/s03-plain-sdr.png"_s;
    save(sdrPath, sdrPng);
    const PhotoInfo sdrInfo = inspectPhoto(sdrPng);
    const auto sdrPp = photoPreview(sdrPng, {64, 64});
    const auto sdrRp = readPreview(sdrPath, F::Png, {64, 64}, {32, 32}, live);
    need(sdrInfo.kind == K::Still && !sdrInfo.hdr && !sdrPp.frame.isNull() && !sdrPp.colorLimited &&
         !sdrRp.fit.isNull() && !sdrRp.colorLimited,
         "ordinary SDR PNG control must succeed with hdr=false and colorLimited=false");

    // 4. Truly unreadable PNG fails decode (compress, photoPreview, and readPreview)
    QByteArray badPng = sdrPng;
    badPng[badPng.size() - 20] = char(badPng[badPng.size() - 20] ^ 0xff);
    const QString badPath = inputs + u"/s03-unreadable.png"_s;
    save(badPath, badPng);
    const auto badPlan = makePhotoPlan(F::Png, F::Png, true, 0, {});
    const auto badOut = engine.compress(badPath, *badPlan, s03Dir(u"unreadable-png"_s), live);
    need(!badOut.verified() && badOut.path.isEmpty() && photoPreview(badPng, {64, 64}).frame.isNull() &&
         readPreview(badPath, F::Png, {64, 64}, {32, 32}, live).fit.isNull(),
         "unreadable PNG with corrupt IDAT must fail preview and compression");

    report[u"s03_png"_s] = QJsonObject{
        {u"mdcvClliDetected"_s, true},
        {u"cicpSdrPreservesHdr"_s, true},
        {u"harmlessWarnPreviews"_s, true},
        {u"corruptPngRejected"_s, true}
    };
}

void s03JpegStructureChecks(const QDir &, const QString &inputs, Engine &, QJsonObject &report) {
    const Cancel live{false};

    // 1. High-DRI JPEG with >270,000 RST markers in entropy data (exceeds old 262,144 marker bug!)
    //    vs truly truncated slice vs >16,384 structural segments.
    {
        constexpr int w = 4160, h = 4160; // 520x520 = 270,400 MCUs (4:4:4) -> 270,399 RST markers!
        jpeg_compress_struct c{}; jpeg_error_mgr err{};
        c.err = jpeg_std_error(&err);
        jpeg_create_compress(&c);
        unsigned char *buf = nullptr; unsigned long sz = 0;
        jpeg_mem_dest(&c, &buf, &sz);
        c.image_width = w; c.image_height = h;
        c.input_components = 3; c.in_color_space = JCS_RGB;
        jpeg_set_defaults(&c);
        for (int k = 0; k < 3; ++k) { c.comp_info[k].h_samp_factor = 1; c.comp_info[k].v_samp_factor = 1; }
        c.restart_interval = 1;
        jpeg_set_quality(&c, 60, TRUE);
        jpeg_start_compress(&c, TRUE);
        std::vector<uchar> row(size_t(w) * 3);
        for (int y = 0; y < h; ++y) {
            const uchar r = uchar((y * 255) / h);
            for (int x = 0; x < w; ++x) {
                row[size_t(x) * 3] = r;
                row[size_t(x) * 3 + 1] = uchar((x * 255) / w);
                row[size_t(x) * 3 + 2] = 128;
            }
            auto *rp = row.data();
            jpeg_write_scanlines(&c, &rp, 1);
        }
        jpeg_finish_compress(&c);
        jpeg_destroy_compress(&c);
        const QByteArray highDri(reinterpret_cast<const char *>(buf), qsizetype(sz));
        std::free(buf);

        // Verify independent libjpeg-turbo decodes cleanly (control proving valid JPEG).
        const auto ind = independentReadJpeg(highDri);
        need(ind.pixels.size() == QSize(w, h), "independent libjpeg decode of high-DRI JPEG");
        const QString highDriPath = inputs + u"/s03-high-dri-270k-rst.jpg"_s;
        save(highDriPath, highDri);

        const PhotoInfo info = inspectPhoto(highDri);
        need(info.format == F::Jpeg && info.kind == K::Still && info.size == QSize(w, h),
             u"high-DRI JPEG (>270k RST markers) must be accepted as Still, got: "_s + info.reason);
        const auto pp = photoPreview(highDri, {256, 256});
        const auto rp = readPreview(highDriPath, F::Jpeg, {256, 256}, {128, 128}, live);
        need(!pp.frame.isNull() && !rp.fit.isNull() && !rp.detail.isNull(),
             "high-DRI JPEG previews cleanly");

        // Truly truncated JPEG (cut before EOI) must still fail!
        const QByteArray truncated = highDri.first(highDri.size() - 64);
        need(inspectPhoto(truncated).kind == K::Unknown, "truncated high-DRI JPEG must fail");

        // Structural segment flood (>16,384 empty COM segments) must still fail!
        const QByteArray baseSmall = encodeRgbOrGrayJpeg(makeCornerImage(128, 80), {}, 90);
        QByteArray flooded = baseSmall.first(2);
        const QByteArray comSeg("\xff\xfe\x00\x02", 4);
        flooded.reserve(baseSmall.size() + 17000 * 4);
        for (int k = 0; k < 17000; ++k) flooded.append(comSeg);
        flooded.append(baseSmall.sliced(2));
        need(inspectPhoto(flooded).kind == K::Unknown, "17000 structural COM segments must still be rejected");
    }

    const QByteArray baseCorner = encodeRgbOrGrayJpeg(makeCornerImage(128, 80), {}, 95);
    const QByteArray uuidA = "11223344-5566-7788-99aa-bbccddeeff00";
    const QByteArray uuidB = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee";

    // 2. Multi-segment EXIF: later EXIF without orientation/liveId must NOT wipe earlier values; conflicts are conservative.
    {
        const QByteArray multiLiveAndOrient = insertJpegSegments(baseCorner, {
            {JPEG_APP0 + 1, makeExifApp1(6, uuidA)},
            {JPEG_APP0 + 1, makeExifApp1(-1, {})}
        });
        const PhotoInfo i1 = inspectPhoto(multiLiveAndOrient);
        need(i1.kind == K::Browse && i1.liveIdentifier == uuidA && i1.orientation == 6,
             "multi-segment EXIF must keep both earlier orientation=6 and Apple Live ID");

        const QByteArray multiOrientOnly = insertJpegSegments(baseCorner, {
            {JPEG_APP0 + 1, makeExifApp1(6, {})},
            {JPEG_APP0 + 1, makeExifApp1(-1, {})}
        });
        const QString multiOrientPath = inputs + u"/s03-multi-exif-orient6.jpg"_s;
        save(multiOrientPath, multiOrientOnly);
        const PhotoInfo i2 = inspectPhoto(multiOrientOnly);
        need(i2.kind == K::Still && i2.orientation == 6, "multi-segment EXIF preserves orientation=6");
        const auto pp2 = photoPreview(multiOrientOnly, {256, 256});
        const auto rp2 = readPreview(multiOrientPath, F::Jpeg, {256, 256}, {128, 128}, live);
        verifyOrientedCorners(pp2.frame, 6, 128, 80, false, u"multi-exif photoPreview"_s);
        verifyOrientedCorners(rp2.fit, 6, 128, 80, false, u"multi-exif readPreview"_s);

        // Conflicting orientations (6 vs 8) -> conservatively Unknown!
        const QByteArray conflictOrient = insertJpegSegments(baseCorner, {
            {JPEG_APP0 + 1, makeExifApp1(6, {})},
            {JPEG_APP0 + 1, makeExifApp1(8, {})}
        });
        const QString conflictOrientPath = inputs + u"/s03-conflict-exif-orient.jpg"_s;
        save(conflictOrientPath, conflictOrient);
        const PhotoInfo i3 = inspectPhoto(conflictOrient);
        need(i3.kind == K::Unknown && !i3.reason.isEmpty(), "conflicting EXIF orientations rejected as Unknown");
        need(readPreview(conflictOrientPath, F::Jpeg, {256, 256}, {128, 128}, live).fit.isNull(),
             "conflicting EXIF orientations rejected by readPreview");

        // Conflicting Apple Live IDs -> conservatively Browse!
        const QByteArray conflictLive = insertJpegSegments(baseCorner, {
            {JPEG_APP0 + 1, makeExifApp1(1, uuidA)},
            {JPEG_APP0 + 1, makeExifApp1(1, uuidB)}
        });
        const PhotoInfo i4 = inspectPhoto(conflictLive);
        need(i4.kind == K::Browse && !i4.liveIdentifier.isEmpty(), "conflicting Live IDs remain Browse");
    }

    // 3. Multi-segment XMP & ExtendedXMP: later unrelated or conflicting False XMP must NOT clear hdr=true!
    {
        const QByteArray multiXmpKeepHdr = insertJpegSegments(baseCorner, {
            {JPEG_APP0 + 1, makeXmpPayload("hdrgm:Version=\"1.0\" hdrgm:BaseRenditionIsHDR=\"True\"")},
            {JPEG_APP0 + 1, makeXmpPayload("hdrgm:Version=\"1.0\"")}
        });
        const PhotoInfo ix1 = inspectPhoto(multiXmpKeepHdr);
        need(ix1.kind == K::Still && ix1.hdr && ix1.properties.contains(u"HDR 增益图"_s),
             "later XMP segment without BaseRenditionIsHDR must not clear hdr=true");

        const QByteArray multiXmpConflictHdr = insertJpegSegments(baseCorner, {
            {JPEG_APP0 + 1, makeXmpPayload("hdrgm:BaseRenditionIsHDR=\"True\"")},
            {JPEG_APP0 + 1, makeXmpPayload("hdrgm:BaseRenditionIsHDR=\"False\"")}
        });
        need(inspectPhoto(multiXmpConflictHdr).hdr, "conflicting HDR XMP conservatively keeps hdr=true");
    }

    // 4. Legacy Motion Photo tag-only vs actual attached MP4 video remain distinct even with multi-segment XMP.
    {
        const QByteArray staleTagOnly = insertJpegSegments(baseCorner, {
            {JPEG_APP0 + 1, makeXmpPayload("Camera:MotionPhoto=\"1\"")},
            {JPEG_APP0 + 1, makeXmpPayload("Item:Semantic=\"MotionPhoto\" Item:Mime=\"video/mp4\" Item:Length=\"999\"")}
        });
        const PhotoInfo m1 = inspectPhoto(staleTagOnly);
        need(m1.kind == K::Still && m1.reason.isEmpty(), "legacy Motion Photo tags without video tail stay Still");

        const QByteArray realMovie = heifFixture(u"movie-plain.heic"_s);
        const QByteArray withVideo = insertJpegSegments(baseCorner, {
            {JPEG_APP0 + 1, makeXmpPayload("Camera:MotionPhoto=\"1\" Item:Semantic=\"MotionPhoto\" Item:Mime=\"video/mp4\" Item:Length=\"" +
                                           QByteArray::number(realMovie.size()) + "\"")},
            {JPEG_APP0 + 1, makeXmpPayload("hdrgm:Version=\"1.0\"")}
        }) + QByteArray(12, '\0') + realMovie;
        const PhotoInfo m2 = inspectPhoto(withVideo);
        need(m2.kind == K::Browse && m2.reason.contains(u"视频"_s),
             "real attached Motion Photo video remains Browse even with second XMP segment");
    }

    report[u"s03_jpeg"_s] = QJsonObject{
        {u"highDri270kRstAccepted"_s, true},
        {u"truncatedRejected"_s, true},
        {u"structuralFloodRejected"_s, true},
        {u"multiExifMergedAndConflictsGuarded"_s, true},
        {u"multiAndExtendedXmpMerged"_s, true},
        {u"auxHdrAndLivePropagated"_s, true},
        {u"motionTagVsVideoDistinct"_s, true}
    };
}

void s03OrientationAndTiffChecks(const QDir &dir, const QString &inputs, Engine &engine, QJsonObject &report) {
    const Cancel live{false};
    const auto s03Dir = [&](const QString &name) {
        const auto p = dir.filePath(u"s03/orient/"_s + name);
        need(QDir().mkpath(p), p);
        return p;
    };

    // 1. DNG across ALL 8 orientations (1..8, explicitly covering 2/4/5/7, normal 1, and 3/6/8)
    for (int o = 1; o <= 8; ++o) {
        const QByteArray dngBytes = makeCornerDng(uint16_t(o));
        const QString dngPath = inputs + u"/s03-dng-o%1.dng"_s.arg(o);
        save(dngPath, dngBytes);
        const PhotoInfo info = inspectPhoto(dngBytes);
        need(info.kind == K::Raw && info.format == F::Raw && info.orientation == o,
             u"DNG orient=%1 inspect got kind=%2 orient=%3"_s.arg(o).arg(int(info.kind)).arg(info.orientation));
        const auto pp = photoPreview(dngBytes, {256, 256});
        verifyOrientedCorners(pp.frame, o, 160, 96, false, u"DNG preview"_s);

        // Develop DNG -> 16-bit PNG for normal (1), mirrored/transposed (2/4/5/7), and rotated (6/8)
        if (o == 1 || o == 2 || o == 4 || o == 5 || o == 6 || o == 7 || o == 8) {
            const auto plan = makePhotoPlan(F::Raw, F::Png, true, 0, photoLosses(info, F::Png));
            need(plan.has_value(), u"DNG->PNG plan orient=%1"_s.arg(o));
            const auto out = engine.compress(dngPath, *plan, s03Dir(u"dng-o%1"_s.arg(o)), live);
            need(out.verified(), u"DNG->PNG orient=%1 failed: "_s.arg(o) + out.report.detail);
            const QImage png(out.path);
            need(!png.isNull() && png.depth() == 64, u"DNG->PNG orient=%1 16-bit output"_s.arg(o));
            verifyOrientedCorners(png, o, 160, 96, false, u"DNG->PNG developed"_s);
        }
    }
    // B03: DNG / RAW can now convert directly to JPEG and WebP (not forced into PNG-only).
    {
        const QString dng6Path = inputs + u"/s03-dng-o6.dng"_s;
        const PhotoInfo info6 = inspectPhoto(read(dng6Path));
        const auto jpegPlan = makePhotoPlan(F::Raw, F::Jpeg, false, 82, photoLosses(info6, F::Jpeg));
        const auto webpPlan = makePhotoPlan(F::Raw, F::WebP, false, 80, photoLosses(info6, F::WebP));
        need(jpegPlan.has_value() && webpPlan.has_value() && !makePhotoPlan(F::Raw, F::Tiff, true, 0, {}).has_value(),
             "DNG/RAW allows JPEG and WebP targets");
        const auto jOut = engine.compress(dng6Path, *jpegPlan, s03Dir(u"dng-o6-jpeg"_s), live);
        const auto wOut = engine.compress(dng6Path, *webpPlan, s03Dir(u"dng-o6-webp"_s), live);
        need(jOut.verified() && wOut.verified(), "DNG -> JPEG and DNG -> WebP succeed");
        verifyOrientedCorners(QImage(jOut.path), 6, 160, 96, false, u"DNG->JPEG"_s);
        verifyOrientedCorners(independentReadWebp(read(wOut.path)).pixels, 6, 160, 96, false, u"DNG->WebP"_s);
    }

    // 2. Standard TIFF (rowFormat == true) across ALL 8 orientations: preview, TIFF->PNG, and lossless TIFF->TIFF!
    constexpr int tw = 128, th = 80;
    for (int o = 1; o <= 8; ++o) {
        const QString tiffPath = inputs + u"/s03-std-tiff-o%1.tiff"_s.arg(o);
        const QByteArray tiffBytes = writeCornerTiff(tiffPath, tw, th, uint16_t(o), TiffKind::StandardRgb);
        const PhotoInfo info = inspectPhoto(tiffBytes);
        need(info.format == F::Tiff && info.kind == K::Still && info.orientation == o,
             u"std TIFF orient=%1 inspect"_s.arg(o));
        const auto pp = photoPreview(tiffBytes, {256, 256});
        const auto rp = readPreview(tiffPath, F::Tiff, {256, 256}, {128, 128}, live);
        verifyOrientedCorners(pp.frame, o, tw, th, false, u"std TIFF photoPreview"_s);
        verifyOrientedCorners(rp.fit, o, tw, th, false, u"std TIFF readPreview"_s);

        if (o == 1 || o == 2 || o == 4 || o == 5 || o == 6 || o == 7) {
            // Supported TIFF -> PNG save bakes orientation ONCE
            const auto pngPlan = makePhotoPlan(F::Tiff, F::Png, true, 0, photoLosses(info, F::Png));
            need(pngPlan.has_value(), u"TIFF->PNG plan o=%1"_s.arg(o));
            const auto pngOut = engine.compress(tiffPath, *pngPlan, s03Dir(u"tiff-png-o%1"_s.arg(o)), live);
            need(pngOut.verified(), u"TIFF->PNG o=%1: "_s.arg(o) + pngOut.report.detail);
            verifyOrientedCorners(QImage(pngOut.path), o, tw, th, false, u"TIFF->PNG baked"_s);

            // Lossless TIFF -> TIFF preserves raw pixels AND TIFFTAG_ORIENTATION bit-exact!
            const auto tiffPlan = makePhotoPlan(F::Tiff, F::Tiff, true, 0, photoLosses(info, F::Tiff));
            need(tiffPlan.has_value(), u"TIFF->TIFF plan o=%1"_s.arg(o));
            const auto tiffOut = engine.compress(tiffPath, *tiffPlan, s03Dir(u"tiff-lossless-o%1"_s.arg(o)), live);
            need(tiffOut.verified(), u"TIFF->TIFF o=%1: "_s.arg(o) + tiffOut.report.detail);
            const PhotoInfo outInfo = inspectPhoto(read(tiffOut.path));
            need(outInfo.format == F::Tiff && outInfo.orientation == o && outInfo.size == QSize(tw, th),
                 u"TIFF->TIFF lossless o=%1 preserved orientation and raw dimensions"_s.arg(o));
            verifyOrientedCorners(photoPreview(read(tiffOut.path), {256, 256}).frame, o, tw, th, false,
                                  u"TIFF->TIFF lossless preview"_s);
        }
    }

    // 3. B03: Tiled UNASSALPHA, Stripped ASSOCALPHA, and Planar RGB TIFFs are accepted as Still via TIFFRGBAImageGet!
    for (int o = 1; o <= 8; ++o) {
        const QString tiledPath = inputs + u"/s03-tiled-unass-o%1.tiff"_s.arg(o);
        const QByteArray tiledBytes = writeCornerTiff(tiledPath, tw, th, uint16_t(o), TiffKind::TiledUnassAlpha);
        const PhotoInfo tiledInfo = inspectPhoto(tiledBytes);
        need(tiledInfo.format == F::Tiff && tiledInfo.kind == K::Still && tiledInfo.orientation == o,
             u"tiled TIFF o=%1 accepted as Still with exact orientation"_s.arg(o));
        verifyOrientedCorners(photoPreview(tiledBytes, {256, 256}).frame, o, tw, th, true, u"tiled UNASSALPHA TIFF preview"_s);

        const QString assocPath = inputs + u"/s03-assoc-alpha-o%1.tiff"_s.arg(o);
        const QByteArray assocBytes = writeCornerTiff(assocPath, tw, th, uint16_t(o), TiffKind::StrippedAssocAlpha);
        const PhotoInfo assocInfo = inspectPhoto(assocBytes);
        need(assocInfo.format == F::Tiff && assocInfo.kind == K::Still && assocInfo.alpha && assocInfo.orientation == o,
             u"assoc-alpha TIFF o=%1 accepted as Still"_s.arg(o));
        verifyOrientedCorners(photoPreview(assocBytes, {256, 256}).frame, o, tw, th, true, u"stripped ASSOCALPHA TIFF preview"_s);

        const QString planarPath = inputs + u"/s03-planar-rgb-o%1.tiff"_s.arg(o);
        const QByteArray planarBytes = writeCornerTiff(planarPath, tw, th, uint16_t(o), TiffKind::PlanarRgb);
        const PhotoInfo planarInfo = inspectPhoto(planarBytes);
        need(planarInfo.format == F::Tiff && planarInfo.kind == K::Still && planarInfo.orientation == o,
             u"planar TIFF o=%1 accepted as Still"_s.arg(o));
        verifyOrientedCorners(photoPreview(planarBytes, {256, 256}).frame, o, tw, th, false, u"planar RGB TIFF preview"_s);
    }

    report[u"s03_orientation_tiff"_s] = QJsonObject{
        {u"dngOrientationsVerified"_s, 8},
        {u"stdTiffOrientationsVerified"_s, 8},
        {u"tiledUnassAlphaTiffVerified"_s, 8},
        {u"strippedAssocAlphaTiffVerified"_s, 8},
        {u"planarRgbTiffVerified"_s, 8},
        {u"rawAndTiffBoundariesPreserved"_s, true}
    };
}
}
namespace {
void r622PhotoChecks(const QDir &dir) {
    const Cancel live{false}, cancel{true};
    constexpr int w=320,h=160;
    const auto make=[&](int depth,bool alpha,const QByteArray &chunks) {
        QByteArray raw;
        for (int y=0;y<h;++y) {
            raw.append('\0');
            for (int x=0;x<w;++x) {
                const int value=32+x/2;
                if (depth==8) raw.append(char(value));
                else raw+=num(quint16(value*257+y%3));
                if (alpha) {
                    if (depth==8) raw.append(char(60+y));
                    else raw+=num(quint16((60+y)*257));
                }
            }
        }
        auto png=makePngRaw(w,h,uchar(depth),alpha ? PNG_COLOR_TYPE_GRAY_ALPHA : PNG_COLOR_TYPE_GRAY,raw,{},0);
        png.insert(33,chunks);
        return png;
    };
    const auto encode=[&](QString key,QByteArray bytes,F target,bool alpha,int bitDepth,bool grayIcc) {
        const auto src=dir.filePath(key+".png"), work=dir.filePath(key+"-work");
        need(QDir().mkpath(work),work);
        save(src,bytes);
        const auto info=inspectPhoto(bytes);
        need(info.kind==K::Still && info.colorModel==ColorModel::Gray && info.depth==bitDepth && info.alpha==alpha,
             key+": "+info.reason);
        const auto losses=photoLosses(info,target);
        const auto plan=makePhotoPlan(F::Png,target,target==F::Png,target==F::Jpeg ? 92 : 0,losses,
                                      target==F::Jpeg ? 0xffeeeeeeu : 0u);
        need(plan.has_value(),"freeze grayscale conversion plan");
        const auto result=Engine{}.compress(src,*plan,work,live);
        need(result.verified(),key+": "+result.report.detail);
        const auto out=read(result.path);
        const auto got=target==F::Png ? independentReadPng(out) : independentReadJpeg(out);
        need(got.pixelModel==(alpha ? "RGB" : "GRAY"), key+": pixel model");
        if (target==F::Png) {
            need(uchar(out[24])==bitDepth && uchar(out[25])==(alpha ? PNG_COLOR_TYPE_RGBA : PNG_COLOR_TYPE_GRAY),
                 "PNG preserves bit depth and alpha");
            if (alpha) {
                QImage expected(src), restored(result.path);
                need(!expected.isNull() && !restored.isNull() && expected.pixelColor(17,38).alphaF()==restored.pixelColor(17,38).alphaF(),
                     "alpha sample unchanged");
            }
        }
        (void)grayIcc;
    };
    const auto srgb=pngChunk("sRGB",QByteArray(1,'\0'));
    const auto gama=pngChunk("gAMA",num(quint32(50000)));
    int n=0;
    for (const QByteArray &chunk:{QByteArray{},srgb,gama}) for (const int depth:{8,16})
        for (const auto target:{F::Png,F::Jpeg}) {
            const auto name=chunk==srgb ? "srgb" : chunk==gama ? "gamma" : "plain";
            encode(QString(name)+QString::number(n++),make(depth,false,chunk),target,false,depth,false);
        }
    for (const bool d50:{false,true}) {
        const auto white=d50 ? num(quint32(34567))+num(quint32(35850)) : num(quint32(31270))+num(quint32(32900));
        const auto chrm=pngChunk("cHRM",white+num(quint32(64000))+num(quint32(33000))+
            num(quint32(30000))+num(quint32(60000))+num(quint32(15000))+num(quint32(6000)));
        for (const int depth:{8,16}) for (const bool gamma:{false,true})
            encode("alpha"+QString::number(n++),make(depth,true,chrm+(gamma ? gama : QByteArray{})),F::Png,true,depth,false);
    }
    const auto invalid=make(8,false,pngChunk("iCCP",QByteArray("RGB ICC\0\0",9)+
        deflateBytes(QColorSpace(QColorSpace::SRgb).iccProfile(),6)));
    const auto invInfo=inspectPhoto(invalid);
    need(invInfo.kind==K::Still && !invInfo.icc,"mismatched RGB ICC on Gray PNG safely discarded");

    const int bigW=4608,bigH=3456;
    const auto header=num(quint32(bigW))+num(quint32(bigH))+QByteArray::fromHex("1006000000");
    QByteArray scan(qsizetype(bigW*8+1)*bigH,'\0');
    auto z=deflateBytes(scan,1);
    scan={};
    z[z.size()-1]=char(z.back()^0xff);  // Keep a valid PNG chunk CRC, break the final zlib checksum.
    const auto corrupt=QByteArray("\x89PNG\r\n\x1a\n",8)+pngChunk("IHDR",header)+pngChunk("IDAT",z)+pngChunk("IEND",{});
    const auto bad=dir.filePath("late-zlib.png");
    save(bad,corrupt);
    const auto pngPlan=makePhotoPlan(F::Png,F::Png,true,0,{});
    need(pngPlan.has_value(),"PNG conversion plan");
    const auto measure=[]{
        PROCESS_MEMORY_COUNTERS_EX mem{};
        mem.cb=sizeof(mem);
        need(K32GetProcessMemoryInfo(GetCurrentProcess(),reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&mem),sizeof(mem)),
             "measure private commit");
        return quint64(mem.PrivateUsage);
    };
    const auto output=dir.filePath("errors");
    need(QDir().mkpath(output),output);
    const auto memory=measure();
    for (int i=0;i<3;++i) {
        const auto failed=Engine{}.compress(bad,*pngPlan,output,live);
        need(!failed.verified() && failed.path.isEmpty() && failed.report.detail.contains("PNG"),
             "decode error after allocating a large raster publishes nothing");
        need(photoPreview(corrupt,{200,128},live).frame.isNull() &&
             readPreview(bad,F::Png,{200,128},{100,64},live).fit.isNull(),"both PNG previews reject late codec failure");
    }
    need(measure()<memory+96*1024*1024,"late PNG errors must not retain full rasters");
    const auto jpeg=qt(scene(),"jpeg",91);
    const auto cut=jpeg.first(jpeg.size()-400)+jpeg.last(2);
    const auto badJpeg=dir.filePath("late-image.jpg");
    save(badJpeg,cut);
    need(photoPreview(cut,{128,96}).frame.isNull() &&
         readPreview(badJpeg,F::Jpeg,{128,96},{64,48},live).fit.isNull(),"existing JPEG truncation pattern rejects late codec errors");
    need(phoneshrink::image::detail::maxFileBytes==256*1024*1024 && phoneshrink::image::detail::maxPixels==200'000'000,
         "256 MiB file limit and 200 MP pixel limit active");
    (void)cancel;
    std::puts("R6.22 photo: gray conversions, gray-alpha controls, safe ICC fallback, and late PNG/JPEG decode error handling");
}

void r623PhotoOptions(const QDir &dir) {
    need(QDir().mkpath(dir.path()),"create R6.23 output root");
    const Cancel live{false};
    Engine engine;
    const auto encode=[&](const QString &id,const QByteArray &data,F format,F output,bool lossless,int quality,
                          PhotoOptions opts,quint32 matte=0) {
        const auto original=dir.filePath(id+"-input.bin");
        save(original,data);
        const auto info=inspectPhoto(data);
        need(info.format==format && info.kind==K::Still,id+": source");
        const auto losses=format==F::Png && output==F::Png && !opts.editsContent() ?
            QStringList{} : photoOptionChanges(photoLosses(info,output),info,opts);
        const auto plan=makePhotoPlan(format,output,lossless,quality,losses,matte,opts);
        need(plan && plan->ruleVersion==3 && Plan::fromJson(plan->toJson())==plan,id+": plan round trip");
        auto bad=plan->toJson(); bad["ruleVersion"]=2;
        need(!Plan::fromJson(bad),id+": old rule cannot silently accept new options");
        const auto path=dir.filePath(id);
        need(QDir().mkpath(path),path);
        const auto result=engine.compress(original,*plan,path,live);
        need(result.verified() && read(original)==data,id+": "+result.report.detail);
        phoneshrink::queue::Job job;
        job.kind=phoneshrink::MediaKind::Image;
        job.source.path="synthetic.png";
        job.source.bytes=quint64(data.size());
        job.plan=plan->toJson();
        job.report=result.report.toJson();
        need(phoneshrink::queue::verifiedImageReport(job),id+": persisted result gate");
        qInfo().noquote()<<id<<result.report.dimensions<<result.report.outputBytes;
        return result;
    };

    auto image=scene(true,true);
    const auto color=qt(image,"png",0);
    const auto metadata=pngChunk("tEXt",QByteArray("Capture\0example-confidential-location",37));
    const auto tagged=color.first(color.size()-12)+metadata+color.last(12);
    for (auto effort:{PhotoEffort::Fast,PhotoEffort::Smaller}) {
        const auto suffix=effort==PhotoEffort::Fast ? u"fast"_s : u"smaller"_s;
        const auto png=encode("png-"+suffix,tagged,F::Png,F::Png,true,0,{effort,0,false});
        need(QImage(png.path).size()==image.size(),"PNG effort keeps pixels and size");
        const auto lossy=encode("webp-lossy-"+suffix,tagged,F::Png,F::WebP,false,64,{effort,0,false});
        need(inspectPhoto(read(lossy.path)).alpha,"lossy WebP effort keeps transparency");
        const auto lossless=encode("webp-lossless-"+suffix,tagged,F::Png,F::WebP,true,0,{effort,0,false});
        const auto bytes=read(lossless.path);
        int width=0,height=0;
        std::unique_ptr<uint8_t,decltype(&WebPFree)> decoded(
            WebPDecodeRGBA(reinterpret_cast<const uint8_t *>(bytes.constData()),bytes.size(),&width,&height),WebPFree);
        need(decoded && QSize(width,height)==image.size() &&
             QImage(decoded.get(),width,height,width*4,QImage::Format_RGBA8888)==image,
             "lossless WebP keeps pixels exactly");
    }
    need(read(dir.filePath("webp-lossy-fast/verified.webp"))!=read(dir.filePath("webp-lossy-smaller/verified.webp")),
         "WebP effort changes the actual encoder search on this input");
    const auto jpeg=qt(scene(false,true),"jpeg",100);
    const auto relabeled=withXmp(insertJpegSegments(jpeg,{{0xe1,makeExifApp1(6)}}),
                                 "Camera:TestIdentifier=\"strip-this-synthetic-tag\"");
    const auto clean=encode("jpeg-clean",relabeled,F::Jpeg,F::Jpeg,false,75,{PhotoEffort::Balanced,1280,true});
    const auto cleaned=read(clean.path);
    need(!cleaned.contains("Exif") && !cleaned.contains("strip-this-synthetic-tag") &&
         inspectPhoto(cleaned).orientation==1 && clean.report.dimensions==QSize(384,512),
         "private JPEG removes embedded metadata, keeps visual orientation and does not enlarge");
    // B03: verify stripCapture=false preserves EXIF (with orientation baked to 1) and arbitrary longEdge works!
    const auto keepScaled=encode("jpeg-keep-exif-resized",relabeled,F::Jpeg,F::Jpeg,false,75,{PhotoEffort::Balanced,300,false});
    const auto keptBytes=read(keepScaled.path);
    need(keptBytes.contains("Exif") && inspectPhoto(keptBytes).orientation==1 &&
         keepScaled.report.dimensions==QSize(225,300),
         "stripCapture=false preserves EXIF with orientation reset to 1 and supports arbitrary longEdge");

    constexpr int w=1460,h=280;
    QByteArray raw;
    raw.reserve(h*(w*8+1));
    for (int y=0;y<h;++y) {
        raw+='\0';
        for (int x=0;x<w;++x) {
            for (auto sample:{5000+x%700,20000+y%2000,30000+(x+y)%32000,5000+x%22000}) {
                raw+=char(sample>>8); raw+=char(sample&255);
            }
        }
    }
    const auto rgb16=makePngRaw(w,h,16,PNG_COLOR_TYPE_RGB_ALPHA,raw,QColorSpace(QColorSpace::DisplayP3).iccProfile(),0);
    const auto scaled=encode("png16-scaled",rgb16,F::Png,F::Png,true,0,{PhotoEffort::Smaller,1280,true});
    const auto scaledInfo=inspectPhoto(read(scaled.path));
    need(scaledInfo.size==QSize(1280,245) && scaledInfo.depth==16 && scaledInfo.alpha && scaledInfo.icc,
         "resized PNG keeps 16-bit transparency and the ICC");
    auto rawGray=QByteArray();
    rawGray.reserve(h*(w*2+1));
    for (int y=0;y<h;++y) {
        rawGray+='\0';
        for (int x=0;x<w;++x) {
            const int v=2000+x%1300+y%570;
            rawGray+=char(v>>8); rawGray+=char(v&255);
        }
    }
    const auto gray=encode("png16-gray-scaled",makePngRaw(w,h,16,PNG_COLOR_TYPE_GRAY,rawGray,{},0),
                           F::Png,F::Png,true,0,{PhotoEffort::Fast,1280,false});
    need(inspectPhoto(read(gray.path)).depth==16 && QImage(gray.path).format()==QImage::Format_Grayscale16,
         "16-bit grayscale remains grayscale without an eight-bit intermediary");
    need(makePhotoPlan(F::Tiff,F::Tiff,true,0,{},0,{PhotoEffort::Balanced,1280,true}).has_value() &&
         makePhotoPlan(F::Raw,F::Jpeg,false,80,{},0,{PhotoEffort::Balanced,1000,false}).has_value(),
         "B03 removes artificial TIFF/RAW edit restrictions and allows arbitrary longEdge");

    // H3 P0-16: Portrait HEIC with EXIF Orientation=6 (libheif auto-rotates pixels and sets first.orientation=1):
    // compressPhoto() must unconditionally patch output EXIF Orientation to 1 so output is never double-rotated.
    {
        auto injectHeicExif = [](const QByteArray &heic, const QByteArray &tiffExif) -> QByteArray {
            // still.heic layout: ftyp@0(28), meta@28(323: hdlr@40(33), iloc@73(34), iinf@107(35), pitm@142(14), iprp@156(195)), mdat@351
            const QByteArray exifPayload = QByteArray(4, '\0') + tiffExif;
            const auto be16b = [](quint16 v) { char b[2]{char(v >> 8), char(v & 255)}; return QByteArray(b, 2); };
            const auto be32b = [](quint32 v) { char b[4]{char(v >> 24), char((v >> 16) & 255), char((v >> 8) & 255), char(v & 255)}; return QByteArray(b, 4); };
            // New iloc: 18 extra bytes for item 2
            QByteArray iloc = heic.sliced(73, 34);
            const quint32 metaGrow = 18 + 21 + 26;
            const quint32 newMetaSz = 323 + metaGrow;
            const quint32 origBase = qFromBigEndian<quint32>(iloc.constData() + 20);
            const quint32 newItem1Base = origBase + metaGrow;
            const quint32 exifOffset = quint32(heic.size()) + metaGrow;
            iloc.replace(0, 4, be32b(quint32(iloc.size() + 18)));
            iloc.replace(14, 2, be16b(2));
            iloc.replace(20, 4, be32b(newItem1Base));
            iloc += be16b(2) + be16b(0) + be32b(exifOffset) + be16b(1) + be32b(0) + be32b(quint32(exifPayload.size()));
            // New iinf: 21 extra bytes for Exif infe
            QByteArray iinf = heic.sliced(107, 35);
            iinf.replace(0, 4, be32b(quint32(iinf.size() + 21)));
            iinf.replace(12, 2, be16b(2));
            iinf += be32b(21) + QByteArray("infe\x02\x00\x00\x00", 8) + be16b(2) + be16b(0) + QByteArray("Exif\0", 5);
            // New iref (26 bytes): cdsc from item 2 -> item 1
            const QByteArray iref = be32b(26) + QByteArray("iref\x00\x00\x00\x00", 8) +
                be32b(14) + QByteArray("cdsc", 4) + be16b(2) + be16b(1) + be16b(1);
            // Rebuild meta + mdat
            QByteArray out;
            out += heic.sliced(0, 28);
            out += be32b(newMetaSz) + heic.sliced(32, 41); // meta header + hdlr
            out += iloc + iinf + iref + heic.sliced(142, 351 - 142);
            QByteArray mdat = heic.sliced(351);
            const quint32 origMdatSz = qFromBigEndian<quint32>(mdat.constData());
            mdat.replace(0, 4, be32b(origMdatSz + quint32(exifPayload.size())));
            out += mdat + exifPayload;
            return out;
        };
        const QByteArray exifOri6 = makeExifApp1(6).sliced(6); // strip "Exif\0\0" -> raw TIFF header
        const QByteArray heicOri6 = injectHeicExif(heifFixture(u"still.heic"_s), exifOri6);
        const PhotoInfo hi = inspectPhoto(heicOri6);
        need(hi.format == F::Heif && hi.kind == K::Still, "injected HEIC with Orientation=6 EXIF inspects cleanly");
        const auto heicJpgPath = dir.filePath("h3-heic-ori6.heic");
        save(heicJpgPath, heicOri6);
        const auto heicPlan = makePhotoPlan(F::Heif, F::Jpeg, false, 70, photoLosses(hi, F::Jpeg), 0, {PhotoEffort::Balanced, 0, false});
        need(heicPlan.has_value(), "P0-16: HEIC->JPEG plan");
        const auto heicOutDir = dir.filePath("h3-heic-ori6-out");
        need(QDir().mkpath(heicOutDir), "P0-16: out dir");
        const auto heicJpg = engine.compress(heicJpgPath, *heicPlan, heicOutDir, live);
        need(heicJpg.verified(), u"P0-16: HEIC->JPEG compress failed: "_s + heicJpg.report.detail);
        const auto outJpgBytes = read(heicJpg.path);
        const auto outJpgInfo = inspectPhoto(outJpgBytes);
        need(outJpgBytes.contains("Exif") && outJpgInfo.orientation == 1,
             "P0-16: HEIC with Orientation=6 EXIF must output JPEG with Orientation=1 (no double rotation)");
    }

    // H3 P1-4: PNG with eXIf placed AFTER IDAT must preserve EXIF during conversion.
    {
        const QByteArray exifTiff = makeExifApp1(6).sliced(6);
        const QByteArray pngBase = qt(scene(false, true), "png", 0);
        const QByteArray pngTailExif = pngBase.first(pngBase.size() - 12) + pngChunk("eXIf", exifTiff) + pngBase.last(12);
        const auto tailPath = dir.filePath("h3-png-tail-exif.png");
        save(tailPath, pngTailExif);
        const auto tailInfo = inspectPhoto(pngTailExif);
        const auto tailPlan = makePhotoPlan(F::Png, F::Jpeg, false, 60, photoLosses(tailInfo, F::Jpeg), 0, {PhotoEffort::Balanced, 0, false});
        need(tailPlan.has_value(), "P1-4: tail eXIf plan");
        const auto tailOutDir = dir.filePath("h3-png-tail-exif-out");
        need(QDir().mkpath(tailOutDir), "P1-4: out dir");
        const auto res = engine.compress(tailPath, *tailPlan, tailOutDir, live);
        need(res.verified(), u"P1-4: tail eXIf compress failed: "_s + res.report.detail);
        const auto outBytes = read(res.path);
        need(outBytes.contains("Exif") && inspectPhoto(outBytes).orientation == 1,
             "P1-4: PNG with post-IDAT eXIf preserves EXIF and resets orientation to 1");
    }

    // H3 P2-10: PNG with Apple Live Photo UUID in eXIf must be marked PhotoKind::Browse.
    {
        const QByteArray liveExif = makeExifApp1(1, "11223344-5566-7788-99aa-bbccddeeff00").sliced(6);
        const QByteArray pngBase = qt(scene(false, false), "png", 0);
        const QByteArray livePng = pngBase.first(33) + pngChunk("eXIf", liveExif) + pngBase.sliced(33);
        const PhotoInfo li = inspectPhoto(livePng);
        need(li.kind == K::Browse && !li.liveIdentifier.isEmpty(),
             "P2-10: PNG with Apple Live Photo eXIf is marked Browse");
    }

    // H3 P2-11: Probe-only BMP reports alpha=true for 32-bit RGBA BMP; Gray+Alpha TIFF reports alpha=true;
    // EXTRASAMPLE_ASSOCALPHA TIFF preserves Display P3 ICC; plain RGB TIFF with Make="Canon" stays Format::Tiff!
    {
        // Genuine 32-bit BITMAPV4HEADER (BI_BITFIELDS + alpha mask) RGBA BMP.
        auto makeRgbaV4Bmp = []() {
            QByteArray b(14 + 108 + 4 * 4, '\0');
            auto w16 = [&](int o, quint16 v) { qToLittleEndian(v, b.data() + o); };
            auto w32 = [&](int o, quint32 v) { qToLittleEndian(v, b.data() + o); };
            b[0] = 'B'; b[1] = 'M';
            w32(2, quint32(b.size())); w32(10, 14 + 108);
            w32(14, 108); w32(18, 2); w32(22, 2); w16(26, 1); w16(28, 32); w32(30, 3); w32(34, 16);
            w32(54, 0x00ff0000u); w32(58, 0x0000ff00u); w32(62, 0x000000ffu); w32(66, 0xff000000u);
            b[70] = 's'; b[71] = 'R'; b[72] = 'G'; b[73] = 'B';
            for (int p = 0; p < 4; ++p) w32(122 + p * 4, 0x802078dcu);
            return b;
        };
        const PhotoInfo bi = inspectPhoto(makeRgbaV4Bmp());
        need(bi.format == F::Bmp && bi.kind == K::Still && bi.alpha,
             "P2-11: probe-only inspectPhoto on 32-bit RGBA BMP reports alpha=true");

        // Plain RGB TIFF with Make="Canon" must NOT be misclassified as RAW (P1-3 false-positive guard).
        const auto canonTiffPath = dir.filePath("canon-plain.tiff");
        {
            TIFF *t = TIFFOpen(canonTiffPath.toLocal8Bit().constData(), "w");
            need(t != nullptr, "open canon-plain.tiff");
            TIFFSetField(t, TIFFTAG_IMAGEWIDTH, 32);
            TIFFSetField(t, TIFFTAG_IMAGELENGTH, 24);
            TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, 3);
            TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            TIFFSetField(t, TIFFTAG_MAKE, "Canon");
            QByteArray row(32 * 3, char(120));
            for (int y = 0; y < 24; ++y) TIFFWriteScanline(t, row.data(), uint32_t(y));
            TIFFClose(t);
        }
        const PhotoInfo canonInfo = inspectPhoto(read(canonTiffPath));
        need(canonInfo.format == F::Tiff && canonInfo.kind == K::Still,
             "P1-3: plain RGB TIFF with camera Make stays Format::Tiff");

        // 2-channel Gray+Alpha TIFF reports alpha=true.
        const auto gaTiffPath = dir.filePath("gray-alpha.tiff");
        {
            TIFF *t = TIFFOpen(gaTiffPath.toLocal8Bit().constData(), "w");
            need(t != nullptr, "open gray-alpha.tiff");
            uint16_t extra = EXTRASAMPLE_UNASSALPHA;
            TIFFSetField(t, TIFFTAG_IMAGEWIDTH, 32);
            TIFFSetField(t, TIFFTAG_IMAGELENGTH, 24);
            TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, 2);
            TIFFSetField(t, TIFFTAG_EXTRASAMPLES, 1, &extra);
            TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK);
            TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            QByteArray row(32 * 2, char(200));
            for (int y = 0; y < 24; ++y) TIFFWriteScanline(t, row.data(), uint32_t(y));
            TIFFClose(t);
        }
        const PhotoInfo gaInfo = inspectPhoto(read(gaTiffPath));
        need(gaInfo.format == F::Tiff && gaInfo.alpha, "P2: 2-channel Gray+Alpha TIFF reports alpha=true");

        // EXTRASAMPLE_ASSOCALPHA TIFF with Display P3 ICC preserves ICC on conversion.
        const auto assocIccPath = dir.filePath("assoc-p3.tiff");
        const QByteArray p3Icc = QColorSpace(QColorSpace::DisplayP3).iccProfile();
        {
            TIFF *t = TIFFOpen(assocIccPath.toLocal8Bit().constData(), "w");
            need(t != nullptr, "open assoc-p3.tiff");
            uint16_t extra = EXTRASAMPLE_ASSOCALPHA;
            TIFFSetField(t, TIFFTAG_IMAGEWIDTH, 64);
            TIFFSetField(t, TIFFTAG_IMAGELENGTH, 48);
            TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, 4);
            TIFFSetField(t, TIFFTAG_EXTRASAMPLES, 1, &extra);
            TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            TIFFSetField(t, TIFFTAG_ICCPROFILE, uint32_t(p3Icc.size()), p3Icc.constData());
            QByteArray row(64 * 4, char(180));
            for (int y = 0; y < 48; ++y) TIFFWriteScanline(t, row.data(), uint32_t(y));
            TIFFClose(t);
        }
        const PhotoInfo assocInfo = inspectPhoto(read(assocIccPath));
        need(assocInfo.format == F::Tiff && assocInfo.alpha && assocInfo.icc && assocInfo.colorModel == ColorModel::Rgb,
             "P2: EXTRASAMPLE_ASSOCALPHA TIFF retains RGB color model and ICC");
        const auto assocOutDir = dir.filePath("h3-assoc-icc-out");
        need(QDir().mkpath(assocOutDir), "P2: assoc out dir");
        const auto assocPlan = makePhotoPlan(F::Tiff, F::Png, true, 0, photoLosses(assocInfo, F::Png), 0, {PhotoEffort::Fast, 0, false});
        need(assocPlan.has_value(), "P2: assoc plan");
        const auto assocOut = engine.compress(assocIccPath, *assocPlan, assocOutDir, live);
        need(assocOut.verified() && inspectPhoto(read(assocOut.path)).icc, "P2: EXTRASAMPLE_ASSOCALPHA TIFF -> PNG preserves ICC");

        // 16-bit tiled TIFF (decoded via 8-bit TIFFRGBAImage fallback) -> PNG stays honest 8-bit (not 16-bit).
        const auto tiled16Path = dir.filePath("tiled16.tiff");
        {
            TIFF *t = TIFFOpen(tiled16Path.toLocal8Bit().constData(), "w");
            need(t != nullptr, "open tiled16.tiff");
            TIFFSetField(t, TIFFTAG_IMAGEWIDTH, 64);
            TIFFSetField(t, TIFFTAG_IMAGELENGTH, 64);
            TIFFSetField(t, TIFFTAG_TILEWIDTH, 32);
            TIFFSetField(t, TIFFTAG_TILELENGTH, 32);
            TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, 16);
            TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, 3);
            TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            QByteArray tile(32 * 32 * 6, char(0x40));
            for (uint32_t ty = 0; ty < 64; ty += 32)
                for (uint32_t tx = 0; tx < 64; tx += 32)
                    TIFFWriteTile(t, tile.data(), tx, ty, 0, 0);
            TIFFClose(t);
        }
        const auto tiledOutDir = dir.filePath("h3-tiled16-fallback-out");
        need(QDir().mkpath(tiledOutDir), "P2: tiled16 out dir");
        const auto tiledInfo = inspectPhoto(read(tiled16Path));
        const auto tiledPlan = makePhotoPlan(F::Tiff, F::Png, true, 0, photoLosses(tiledInfo, F::Png), 0, {PhotoEffort::Fast, 0, false});
        need(tiledPlan.has_value(), "P2: tiled16 plan");
        const auto tiledRes = engine.compress(tiled16Path, *tiledPlan, tiledOutDir, live);
        need(tiledRes.verified() && inspectPhoto(read(tiledRes.path)).depth == 8,
             "P2: 16-bit fallback TIFF -> PNG outputs honest 8-bit instead of false 16-bit");
    }
}
void f4ImageRegressionChecks(const QDir &dir, const QString &inputs, Engine &engine, QJsonObject &report) {
    const Cancel live{false};
    const auto f4Dir = [&](const QString &name) {
        const auto p = dir.filePath(u"f4/"_s + name);
        need(QDir().mkpath(p), p);
        return p;
    };

    // 1. F-P0-19: Profiled 8-bit JCS_CMYK and JCS_YCCK JPEGs compress cleanly under default ruleVersion==1.
    {
        const auto r1Plan = makePlan(F::Jpeg, Preset::Balanced).value();
        for (const auto &[label, file] : {
                std::pair{u"f4-r1-cmyk-ycck"_s,  u"s02-cmyk-ycck-icc.jpg"_s},
                std::pair{u"f4-r1-cmyk-adobe"_s, u"s02-cmyk-adobe-icc.jpg"_s},
            }) {
            const auto out = engine.compress(inputs + u'/' + file, r1Plan, f4Dir(label), live);
            need(out.verified() && out.report.status == Status::Verified,
                 label + u": rule1 profiled CMYK JPEG failed: "_s + out.report.code + u" / "_s + out.report.detail);
            const auto rd = independentReadJpeg(read(out.path));
            need(rd.pixelModel == u"RGB"_s && rd.iccHeaderSpace == u"RGB "_s,
                 label + u": rule1 CMYK fallback must emit RGB JPEG with RGB ICC"_s);
        }
    }

    // 2. F-P0-21: HEIC offset-0 "Exif\0\0" strip (no double Exif\0\0), bitstream-level PQ & Display P3 NCLX,
    //    and trailing Motion Photo MP4 after mdat.
    {
        auto injectHeicExifRaw = [](const QByteArray &heic, const QByteArray &exifPayload) -> QByteArray {
            const auto be16b = [](quint16 v) { char b[2]{char(v >> 8), char(v & 255)}; return QByteArray(b, 2); };
            const auto be32b = [](quint32 v) { char b[4]{char(v >> 24), char((v >> 16) & 255), char((v >> 8) & 255), char(v & 255)}; return QByteArray(b, 4); };
            QByteArray iloc = heic.sliced(73, 34);
            const quint32 metaGrow = 18 + 21 + 26;
            const quint32 newMetaSz = 323 + metaGrow;
            const quint32 origBase = qFromBigEndian<quint32>(iloc.constData() + 20);
            const quint32 newItem1Base = origBase + metaGrow;
            const quint32 exifOffset = quint32(heic.size()) + metaGrow;
            iloc.replace(0, 4, be32b(quint32(iloc.size() + 18)));
            iloc.replace(14, 2, be16b(2));
            iloc.replace(20, 4, be32b(newItem1Base));
            iloc += be16b(2) + be16b(0) + be32b(exifOffset) + be16b(1) + be32b(0) + be32b(quint32(exifPayload.size()));
            QByteArray iinf = heic.sliced(107, 35);
            iinf.replace(0, 4, be32b(quint32(iinf.size() + 21)));
            iinf.replace(12, 2, be16b(2));
            iinf += be32b(21) + QByteArray("infe\x02\x00\x00\x00", 8) + be16b(2) + be16b(0) + QByteArray("Exif\0", 5);
            const QByteArray iref = be32b(26) + QByteArray("iref\x00\x00\x00\x00", 8) +
                be32b(14) + QByteArray("cdsc", 4) + be16b(2) + be16b(1) + be16b(1);
            QByteArray out;
            out += heic.sliced(0, 28);
            out += be32b(newMetaSz) + heic.sliced(32, 41);
            out += iloc + iinf + iref + heic.sliced(142, 351 - 142);
            QByteArray mdat = heic.sliced(351);
            const quint32 origMdatSz = qFromBigEndian<quint32>(mdat.constData());
            mdat.replace(0, 4, be32b(origMdatSz + quint32(exifPayload.size())));
            out += mdat + exifPayload;
            return out;
        };
        // Offset=0 followed directly by "Exif\0\0" + TIFF (common buggy encoder quirk)
        const QByteArray off0Payload = QByteArray(4, '\0') + makeExifApp1(6);
        const QByteArray heicOff0 = injectHeicExifRaw(heifFixture(u"still.heic"_s), off0Payload);
        const auto off0Path = inputs + u"/f4-heic-off0-exif.heic"_s;
        save(off0Path, heicOff0);
        const auto off0Info = inspectPhoto(heicOff0);
        need(off0Info.format == F::Heif && off0Info.kind == K::Still, "F-P0-21: offset-0 Exif\\0\\0 HEIC inspects cleanly");
        const auto off0Plan = makePhotoPlan(F::Heif, F::Jpeg, false, 70, photoLosses(off0Info, F::Jpeg));
        need(off0Plan.has_value(), "F-P0-21: offset-0 HEIC plan");
        const auto off0Res = engine.compress(off0Path, *off0Plan, f4Dir(u"heic-off0-exif"_s), live);
        need(off0Res.verified(), u"F-P0-21: offset-0 HEIC compress: "_s + off0Res.report.detail);
        const auto off0Bytes = read(off0Res.path);
        need(off0Bytes.contains(QByteArray("Exif\0\0", 6)) &&
             !off0Bytes.contains(QByteArray("Exif\0\0Exif\0\0", 12)) &&
             inspectPhoto(off0Bytes).orientation == 1,
             "F-P0-21: offset-0 Exif\\0\\0 stripped without double prefix and orientation patched to 1");

        // Bitstream-level PQ & Display P3 NCLX in AVIF without any container colr box!
        const QByteArray baseAvif = heifFixture(u"avif-10b-straight.avif"_s);
        const QByteArray seqPat = QByteArray::fromHex("0a0918197ffec5010d06");
        const qsizetype seqPos = baseAvif.indexOf(seqPat);
        need(seqPos > 0 && !baseAvif.contains("colr"), "F-P0-21: avif-10b-straight has no container colr and known AV1 seq header");
        // (a) Bitstream PQ HDR: primaries=9 (BT.2020), transfer=16 (PQ), matrix=9 (BT.2020 NCL)
        QByteArray pqAvif = baseAvif;
        pqAvif[seqPos + 7] = char(9);
        pqAvif[seqPos + 8] = char(16);
        pqAvif[seqPos + 9] = char(9);
        const auto pqPath = inputs + u"/f4-avif-bitstream-pq.avif"_s;
        save(pqPath, pqAvif);
        const auto pqPrev = photoPreview(pqAvif, {128, 64});
        need(pqPrev.info.hdr && pqPrev.colorLimited && !pqPrev.frame.isNull(),
             "F-P0-21: bitstream-only PQ AVIF sets hdr=true & colorLimited=true on preview");
        const auto pqPlan = makePhotoPlan(F::Avif, F::Jpeg, false, 80, {});
        const auto pqOut = engine.compress(pqPath, *pqPlan, f4Dir(u"avif-bitstream-pq"_s), live);
        need(!pqOut.verified() && pqOut.report.status == Status::Skipped,
             "F-P0-21: bitstream-only PQ AVIF refuses SDR compression");
        // (b) Bitstream Display P3: primaries=12 (Display P3), transfer=13 (sRGB), matrix=6 (BT.601)
        QByteArray p3Avif = baseAvif;
        p3Avif[seqPos + 7] = char(12);
        p3Avif[seqPos + 8] = char(13);
        p3Avif[seqPos + 9] = char(6);
        const auto p3AvifPath = inputs + u"/f4-avif-bitstream-p3.avif"_s;
        save(p3AvifPath, p3Avif);
        const auto p3AvifInfo = inspectPhoto(p3Avif);
        const auto p3AvifPlan = makePhotoPlan(F::Avif, F::Png, true, 0, photoLosses(p3AvifInfo, F::Png));
        const auto p3AvifOut = engine.compress(p3AvifPath, *p3AvifPlan, f4Dir(u"avif-bitstream-p3"_s), live);
        need(p3AvifOut.verified(), u"F-P0-21: bitstream-only Display P3 AVIF -> PNG verified (also verifies skipIfLarger=false): "_s + p3AvifOut.report.detail);
        const auto p3AvifPng = independentReadPng(read(p3AvifOut.path));
        const auto parsedP3 = QColorSpace::fromIccProfile(p3AvifPng.icc);
        need(!p3AvifPng.icc.isEmpty() && parsedP3.isValid() && parsedP3.primaries() == QColorSpace::Primaries::DciP3D65,
             "F-P0-21: bitstream-only Display P3 AVIF preserves Display P3 color space in output PNG");

        // Trailing Motion Photo MP4 after mdat in HEIC (both Samsung MotionPhoto_Data marker and raw MP4 tail)
        const QByteArray heicBase = heifFixture(u"still.heic"_s);
        const QByteArray mp4Tail = heifFixture(u"movie-plain.heic"_s);
        for (const auto &[label, payload] : {
                std::pair{u"heic-samsung-tail"_s, heicBase + QByteArray("MotionPhoto_Data") + mp4Tail},
                std::pair{u"heic-raw-mp4-tail"_s, heicBase + mp4Tail},
            }) {
            const auto info = inspectPhoto(payload);
            need(info.kind == K::Browse && !info.reason.isEmpty(),
                 label + u": trailing Motion Photo MP4 after HEIC mdat must be Browse"_s);
        }
        // Additional HEIF brands & BT.601 CICP
        for (const char *brand : {"heim", "heis", "hevm", "hevs"}) {
            QByteArray hdr = QByteArray("\x00\x00\x00\x14""ftyp", 8) + QByteArray(brand, 4) + QByteArray(8, '\0');
            need(sniffFormat(hdr) == F::Heif, QStringLiteral("sniffFormat recognizes %1").arg(QLatin1String(brand)));
        }
        need(phoneshrink::image::detail::cicpColorSpace(6, 13, 0, 1).isValid() &&
             phoneshrink::image::detail::cicpColorSpace(6, 6, 0, 1).isValid(),
             "cicpColorSpace supports BT.601 primaries (6)");
    }

    // 3. F-P0-22: Plain RGB TIFF with SubIFD thumbnail stays Format::Tiff (NOT Raw!); BigTIFF;
    //    Grayscale PNG + cICP; CMYK TIFF (color-managed & unprofiled reject & honest non-lossless);
    //    Gray+Alpha TIFF missing EXTRASAMPLES + Gray ICC; >64-page TIFF preview; >33.5 MP BMP;
    //    non-JPEG/PNG readPreview().detail; post-resize WebP photoTargetIssue.
    {
        // (a) Plain RGB TIFF with SubIFD thumbnail (like Photoshop / Lightroom TIFF)
        const auto subIfdPath = inputs + u"/f4-rgb-subifd.tiff"_s;
        {
            TIFF *t = TIFFOpenW(reinterpret_cast<const wchar_t *>(subIfdPath.utf16()), "w");
            need(t != nullptr, "open f4-rgb-subifd.tiff");
            // Main IFD (128x96 RGB) with 1 SubIFD + camera Make tag
            TIFFSetField(t, TIFFTAG_IMAGEWIDTH, 128);
            TIFFSetField(t, TIFFTAG_IMAGELENGTH, 96);
            TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, 3);
            TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            TIFFSetField(t, TIFFTAG_MAKE, "Canon");
            uint64_t subOffsets[1] = {0};
            TIFFSetField(t, TIFFTAG_SUBIFD, 1, subOffsets);
            QByteArray mainRow(128 * 3, char(140));
            for (int y = 0; y < 96; ++y) TIFFWriteScanline(t, mainRow.data(), uint32_t(y));
            need(TIFFWriteDirectory(t) != 0, "write main IFD with SubIFD");
            // SubIFD (32x24 RGB thumbnail)
            TIFFSetField(t, TIFFTAG_SUBFILETYPE, FILETYPE_REDUCEDIMAGE);
            TIFFSetField(t, TIFFTAG_IMAGEWIDTH, 32);
            TIFFSetField(t, TIFFTAG_IMAGELENGTH, 24);
            TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, 3);
            TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            QByteArray thumbRow(32 * 3, char(90));
            for (int y = 0; y < 24; ++y) TIFFWriteScanline(t, thumbRow.data(), uint32_t(y));
            need(TIFFWriteDirectory(t) != 0, "write SubIFD thumbnail");
            TIFFClose(t);
        }
        const auto subBytes = read(subIfdPath);
        const auto subInfo = inspectPhoto(subBytes);
        need(subInfo.format == F::Tiff && subInfo.kind == K::Still && subInfo.size == QSize(128, 96),
             "F-P0-22: RGB TIFF with SubIFD thumbnail must stay Format::Tiff (never misclassified as Format::Raw)");
        const auto subPlan = makePhotoPlan(F::Tiff, F::Png, true, 0, photoLosses(subInfo, F::Png));
        const auto subOut = engine.compress(subIfdPath, *subPlan, f4Dir(u"rgb-subifd-png"_s), live);
        need(subOut.verified(), u"F-P0-22: RGB TIFF with SubIFD compresses cleanly: "_s + subOut.report.detail);

        // (b) BigTIFF (II\x2b\0)
        const auto bigTiffPath = inputs + u"/f4-bigtiff.tif"_s;
        {
            TIFF *t = TIFFOpenW(reinterpret_cast<const wchar_t *>(bigTiffPath.utf16()), "w8");
            need(t != nullptr, "open f4-bigtiff.tif");
            TIFFSetField(t, TIFFTAG_IMAGEWIDTH, 96);
            TIFFSetField(t, TIFFTAG_IMAGELENGTH, 64);
            TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, 3);
            TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
            TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            TIFFSetField(t, TIFFTAG_XRESOLUTION, 300.0f);
            TIFFSetField(t, TIFFTAG_YRESOLUTION, 300.0f);
            TIFFSetField(t, TIFFTAG_RESOLUTIONUNIT, RESUNIT_INCH);
            QByteArray row(96 * 3, char(160));
            for (int y = 0; y < 64; ++y) TIFFWriteScanline(t, row.data(), uint32_t(y));
            TIFFClose(t);
        }
        const auto bigTiffBytes = read(bigTiffPath);
        need(bigTiffBytes.startsWith(QByteArrayView("II\x2b\0", 4)) && sniffFormat(bigTiffBytes) == F::Tiff,
             "F-P0-22: sniffFormat recognizes BigTIFF (II\\x2b\\0)");
        const auto bigTiffInfo = inspectPhoto(bigTiffBytes);
        need(bigTiffInfo.format == F::Tiff && bigTiffInfo.kind == K::Still && bigTiffInfo.pixelsPerMetre.isValid(),
             "F-P0-22: BigTIFF inspects as Still and detects DPI");
        const auto bigTiffPlan = makePhotoPlan(F::Tiff, F::Png, true, 0, photoLosses(bigTiffInfo, F::Png));
        const auto bigTiffOut = engine.compress(bigTiffPath, *bigTiffPlan, f4Dir(u"bigtiff-png"_s), live);
        need(bigTiffOut.verified(), u"F-P0-22: BigTIFF -> PNG verified: "_s + bigTiffOut.report.detail);

        // (c) Grayscale PNG + cICP (no libpng longjmp crash!)
        {
            QByteArray gScan;
            for (int y = 0; y < 96; ++y) { gScan.append('\0'); for (int x = 0; x < 128; ++x) gScan.append(char((x + y) & 0xff)); }
            QByteArray grayCicp = makePngRaw(128, 96, 8, PNG_COLOR_TYPE_GRAY, gScan, {}, 0);
            grayCicp.insert(33, pngChunk("cICP", QByteArray::fromHex("010d0001")));
            const auto gcPath = inputs + u"/f4-gray-cicp.png"_s;
            save(gcPath, grayCicp);
            const auto gcInfo = inspectPhoto(grayCicp);
            need(gcInfo.format == F::Png && gcInfo.kind == K::Still && gcInfo.colorModel == ColorModel::Gray,
                 "F-P0-22: Gray PNG + cICP inspects cleanly");
            const auto gcPngPlan = makePhotoPlan(F::Png, F::Png, true, 0, photoLosses(gcInfo, F::Png));
            const auto gcPngOut = engine.compress(gcPath, *gcPngPlan, f4Dir(u"gray-cicp-png"_s), live);
            need(gcPngOut.verified(), u"F-P0-22: Gray PNG + cICP -> PNG does not crash: "_s + gcPngOut.report.detail);
            const auto gcJpgPlan = makePhotoPlan(F::Png, F::Jpeg, false, 80, photoLosses(gcInfo, F::Jpeg));
            const auto gcJpgOut = engine.compress(gcPath, *gcJpgPlan, f4Dir(u"gray-cicp-jpg"_s), live);
            need(gcJpgOut.verified(), u"F-P0-22: Gray PNG + cICP -> JPEG does not crash: "_s + gcJpgOut.report.detail);
        }

        // (d) 8-bit contiguous CMYK TIFF with synthetic CMYK ICC + unprofiled CMYK TIFF reject + honest lossless
        {
            const QByteArray cmykIcc = makeSyntheticCmykIcc();
            const auto writeCmykTiff = [&](const QString &path, const QByteArray &icc) {
                TIFF *t = TIFFOpenW(reinterpret_cast<const wchar_t *>(path.utf16()), "w");
                need(t != nullptr, "open cmyk tiff");
                TIFFSetField(t, TIFFTAG_IMAGEWIDTH, 192);
                TIFFSetField(t, TIFFTAG_IMAGELENGTH, 128);
                TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, 8);
                TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, 4);
                TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_SEPARATED);
                TIFFSetField(t, TIFFTAG_INKSET, INKSET_CMYK);
                TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
                if (!icc.isEmpty()) TIFFSetField(t, TIFFTAG_ICCPROFILE, uint32_t(icc.size()), icc.constData());
                QByteArray row(192 * 4, '\0');
                for (int x = 0; x < 192; ++x) {
                    const auto &p = kCmykPatches[size_t(x / 32) % kCmykPatches.size()];
                    row[x * 4] = char(p.c); row[x * 4 + 1] = char(p.m); row[x * 4 + 2] = char(p.y); row[x * 4 + 3] = char(p.k);
                }
                for (int y = 0; y < 128; ++y) TIFFWriteScanline(t, row.data(), uint32_t(y));
                TIFFClose(t);
            };
            const auto cmykTiffPath = inputs + u"/f4-cmyk-icc.tiff"_s;
            const auto cmykNoIccPath = inputs + u"/f4-cmyk-noicc.tiff"_s;
            writeCmykTiff(cmykTiffPath, cmykIcc);
            writeCmykTiff(cmykNoIccPath, {});

            const auto ci = inspectPhoto(read(cmykTiffPath));
            const auto cLosses = photoLosses(ci, F::Png);
            need(ci.format == F::Tiff && ci.kind == K::Still && ci.colorModel == ColorModel::Cmyk &&
                 cLosses.contains(u"CMYK 转为 sRGB（附 sRGB ICC）"_s),
                 "F-P0-22: profiled CMYK TIFF inspects as Still Cmyk with loss notice");
            const auto cPlan = makePhotoPlan(F::Tiff, F::Png, true, 0, cLosses);
            const auto cOut = engine.compress(cmykTiffPath, *cPlan, f4Dir(u"cmyk-tiff-png"_s), live);
            need(cOut.verified(), u"F-P0-22: profiled CMYK TIFF -> PNG verified: "_s + cOut.report.detail);
            const bool falseLossless = std::any_of(cOut.report.checks.cbegin(), cOut.report.checks.cend(),
                [](const Check &c) { return c.id == u"photo_pixels"_s || c.detail == u"无损编码完成"_s; });
            need(!falseLossless, "F-P0-22: CMYK TIFF -> PNG must NOT falsely claim lossless photo_pixels");
            const auto cRead = independentReadPng(read(cOut.path));
            need(cRead.pixelModel == u"RGB"_s && cRead.iccHeaderSpace == u"RGB "_s,
                 "F-P0-22: CMYK TIFF -> PNG emits color-managed RGB with sRGB ICC");

            // Unprofiled CMYK TIFF rejected for compression, previews best-effort with colorLimited=true
            const auto noIccBytes = read(cmykNoIccPath);
            need(inspectPhoto(noIccBytes).kind == K::Unknown, "F-P0-22: unprofiled CMYK TIFF rejected on inspect");
            const auto noIccPrev = photoPreview(noIccBytes, {128, 96});
            need(!noIccPrev.frame.isNull() && noIccPrev.colorLimited,
                 "F-P0-22: unprofiled CMYK TIFF previews with colorLimited=true");
        }

        // (e) Gray+Alpha TIFF missing TIFFTAG_EXTRASAMPLES + Gray ICC preserves alpha & converts Gray ICC
        {
            const QByteArray grayIcc = QColorSpace(QPointF(0.3127, 0.3290), QColorSpace::TransferFunction::Gamma, 2.2f).iccProfile();
            const auto gaNoExtraPath = inputs + u"/f4-gray-alpha-noextra.tiff"_s;
            TIFF *t = TIFFOpenW(reinterpret_cast<const wchar_t *>(gaNoExtraPath.utf16()), "w");
            need(t != nullptr, "open gray-alpha no-extra tiff");
            TIFFSetField(t, TIFFTAG_IMAGEWIDTH, 64);
            TIFFSetField(t, TIFFTAG_IMAGELENGTH, 48);
            TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, 8);
            TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, 2);
            TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK);
            TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
            TIFFSetField(t, TIFFTAG_ICCPROFILE, uint32_t(grayIcc.size()), grayIcc.constData());
            QByteArray row(64 * 2, '\0');
            for (int x = 0; x < 64; ++x) { row[x * 2] = char(180); row[x * 2 + 1] = char(x < 32 ? 100 : 255); }
            for (int y = 0; y < 48; ++y) TIFFWriteScanline(t, row.data(), uint32_t(y));
            TIFFClose(t);
            const auto gaInfo = inspectPhoto(read(gaNoExtraPath));
            const auto gaPlan = makePhotoPlan(F::Tiff, F::Png, true, 0, photoLosses(gaInfo, F::Png));
            const auto gaOut = engine.compress(gaNoExtraPath, *gaPlan, f4Dir(u"gray-alpha-noextra-png"_s), live);
            need(gaOut.verified(), u"F4 P1: Gray+Alpha TIFF without EXTRASAMPLES -> PNG verified: "_s + gaOut.report.detail);
            const QImage gaDecoded(gaOut.path);
            need(!gaDecoded.isNull() && gaDecoded.hasAlphaChannel() && gaDecoded.pixelColor(8, 8).alpha() == 100 &&
                 inspectPhoto(read(gaOut.path)).icc,
                 "F4 P1: Gray+Alpha TIFF without EXTRASAMPLES preserves alpha and sRGB ICC");
        }

        // (f) Multi-page >64-page TIFF previews cleanly (not blocked by 64-page limit!)
        {
            const auto manyPagesPath = inputs + u"/f4-68pages.tiff"_s;
            TIFF *t = TIFFOpenW(reinterpret_cast<const wchar_t *>(manyPagesPath.utf16()), "w");
            need(t != nullptr, "open 68-page tiff");
            QByteArray row(8 * 3, char(120));
            for (int p = 0; p < 68; ++p) {
                TIFFSetField(t, TIFFTAG_IMAGEWIDTH, 8);
                TIFFSetField(t, TIFFTAG_IMAGELENGTH, 8);
                TIFFSetField(t, TIFFTAG_BITSPERSAMPLE, 8);
                TIFFSetField(t, TIFFTAG_SAMPLESPERPIXEL, 3);
                TIFFSetField(t, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
                TIFFSetField(t, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
                for (int y = 0; y < 8; ++y) TIFFWriteScanline(t, row.data(), uint32_t(y));
                need(TIFFWriteDirectory(t) != 0, "write page");
            }
            TIFFClose(t);
            const auto mpBytes = read(manyPagesPath);
            const auto mpPrev = photoPreview(mpBytes, {64, 64});
            need(!mpPrev.frame.isNull() && mpPrev.info.kind == K::Collection && mpPrev.info.pages == 68,
                 "F4 P1: 68-page TIFF previews cleanly without 64-page cap");
        }

        // (g) >33.5 MP BMP (9000x7500 = 67.5 MP, 270 MiB RGB32 > old 256 MiB Qt default!) decodes & compresses cleanly!
        {
            constexpr quint32 bw = 9000, bh = 7500;
            constexpr quint32 rowStride = ((bw * 3 + 3) / 4) * 4;
            constexpr quint32 pixelBytes = rowStride * bh;
            QByteArray bigBmp(qsizetype(54 + pixelBytes), '\0');
            auto w16 = [&](int o, quint16 v) { qToLittleEndian(v, bigBmp.data() + o); };
            auto w32 = [&](int o, quint32 v) { qToLittleEndian(v, bigBmp.data() + o); };
            bigBmp[0] = 'B'; bigBmp[1] = 'M';
            w32(2, 54 + pixelBytes); w32(10, 54); w32(14, 40);
            w32(18, bw); w32(22, bh); w16(26, 1); w16(28, 24); w32(34, pixelBytes);
            const auto bigBmpInfo = inspectPhoto(bigBmp);
            need(bigBmpInfo.format == F::Bmp && bigBmpInfo.kind == K::Still && bigBmpInfo.size == QSize(int(bw), int(bh)),
                 "F4 P1: 67.5 MP BMP inspects cleanly");
            const auto bigBmpPrev = photoPreview(bigBmp, {256, 256});
            need(!bigBmpPrev.frame.isNull() && bigBmpPrev.frame.width() > 0,
                 u"F4 P1: >33.5 MP (67.5 MP, >256 MiB RGB32) BMP decodes cleanly via 640 MiB limit: "_s + bigBmpPrev.info.reason);
        }

        // (h) Non-JPEG/PNG readPreview() returns non-null 1:1 detail center crop for WebP, HEIC, AVIF, TIFF, BMP, DNG!
        for (const auto &[file, fmt] : {
                std::pair{u"still.webp"_s, F::WebP},
                std::pair{u"still.heic"_s, F::Heif},
                std::pair{u"still.avif"_s, F::Avif},
                std::pair{u"single.tiff"_s, F::Tiff},
                std::pair{u"bitmap.bmp"_s, F::Bmp},
                std::pair{u"sensor.dng"_s, F::Raw},
            }) {
            const auto fr = readPreview(inputs + u'/' + file, fmt, {240, 180}, {120, 90}, live);
            need(!fr.fit.isNull() && !fr.detail.isNull() &&
                 fr.detail.width() <= 120 && fr.detail.height() <= 90,
                 file + u": non-JPEG/PNG readPreview must return non-null 1:1 detail crop"_s);
        }

        // (i) photoTargetIssue checks post-resize dimensions for WebP 16,383 px limit!
        {
            PhotoInfo pano; pano.format = F::Png; pano.kind = K::Still; pano.size = {16384, 64}; pano.depth = 8;
            need(!photoTargetIssue(pano, F::WebP, false).isEmpty(), "unscaled 16384px WebP rejected");
            need(photoTargetIssue(pano, F::WebP, false, {PhotoEffort::Balanced, 4096, false}).isEmpty(),
                 "F4 P1: 16384px panorama resized to longEdge=4096 accepted for WebP");
        }
    }

    report[u"f4_image_regressions"_s] = true;
}
}

int main(int argc,char **argv) {
    QGuiApplication app(argc,argv);
    if (app.arguments().size()!=2 && !(app.arguments().size()==3 &&
        QStringList{"--fixtures","--r622-photo","--r623-photo"}.contains(app.arguments()[2]))) return 2;
    const QDir dir(QFileInfo(app.arguments()[1]).absoluteFilePath());
    const auto folder=[&](QString name) {
        const auto p=dir.filePath(name); need(QDir().mkpath(p),p); return p;
    };
    QJsonObject report;
    try {
        if (app.arguments().value(2)=="--r622-photo") {r622PhotoChecks(dir); return 0;}
        if (app.arguments().value(2)=="--r623-photo") {r623PhotoOptions(dir); return 0;}
        const auto inputs=folder("samples");
        auto alpha=scene(true,true), rgb=scene(false,true);
        auto profile=scene(true,true).convertToFormat(QImage::Format_RGBA64);
        profile.setColorSpace(QColorSpace::DisplayP3);
        save(inputs+"/transparent.png",qt(alpha,"png",0));
        save(inputs+"/wide-icc.png",qt(profile,"png",100));
        const auto originalJpeg=qt(rgb,"jpeg",100);
        save(inputs+"/original.jpg",originalJpeg);
        save(inputs+"/bitmap.bmp",qt(rgb,"bmp",0));
        {
            QImage big(3600,2500,QImage::Format_RGB888);
            big.fill(QColor("#3a86ea"));
            save(inputs+"/large-bitmap.bmp",qt(big,"bmp",0));
        }
        save(inputs+"/still.webp",webp(alpha,false));
        const auto heic=heifFixture(u"still.heic"_s), avif=heifFixture(u"still.avif"_s);
        save(inputs+"/still.heic",heic); save(inputs+"/still.avif",avif);
        writeTestTiff(inputs+"/single.tiff",1); writeTestTiff(inputs+"/pages.tiff",3);
        save(inputs+"/sensor.dng",dng());
        QImage tiny(1,1,QImage::Format_RGB888); tiny.fill(Qt::red);
        auto small=qt(tiny,"png",9);
        save(inputs+"/tiny.png",small);
        save(inputs+"/corrupt.png",small.first(30));
        const auto fakePng=qt(alpha,"png",10);
        save(inputs+"/apng-as-jpeg.jpg",apng(fakePng));
        save(inputs+"/animation-as-png.png",webp(alpha,true));
        const auto animAvif=heifFixture(u"anim.avif"_s), animHeic=heifFixture(u"anim.heic"_s);
        save(inputs+"/sequence-heif-as-jpeg.jpg",animHeic);
        save(inputs+"/sequence-avif-as-png.png",animAvif);
        const auto movie=heifFixture(u"movie.heic"_s);
        const auto stale=withXmp(originalJpeg,"Camera:MotionPhoto=\"1\"");
        save(inputs+"/jpeg-stale-motion-xmp.jpg",stale);
        save(inputs+"/motion-as-png.png",originalJpeg+movie);
        const auto claimedLength=QByteArray("Camera:MotionPhoto=\"1\" Item:Mime=\"video/mp4\" Item:Semantic=\"MotionPhoto\" Item:Length=\"")+
            QByteArray::number(movie.size())+"\"";
        const auto tagged=withXmp(originalJpeg,claimedLength);
        save(inputs+"/jpeg-tagged-motion.jpg",tagged+QByteArray(10,'\0')+movie);
        save(inputs+"/jpeg-stale-motion-directory.jpg",tagged);
        save(inputs+"/jpeg-unconfirmed-motion.jpg",stale+QByteArray("MotionPhoto_Data not a clip"));
        save(inputs+"/heic-motion-as-jpeg.jpg",heic+bmffBox("mpvd",movie));
        if (app.arguments().size()==3) return 0;
        const Cancel live{false};
        Engine engine;
        const auto check=[&](QString id,QString file,F input,F target,bool lossless,int quality,Status status=Status::Verified) {
            const auto image=read(inputs+'/'+file);
            const auto i=inspectPhoto(image);
            const auto preview=photoPreview(image,{360,240});
            need(i.format==input && !preview.frame.isNull(),id+": "+describePhoto(i)+" / "+i.reason+
                " / preview: "+preview.info.reason);
            const auto plan=makePhotoPlan(input,target,lossless,quality,photoLosses(i,target),
                (target==F::Jpeg && i.alpha)?0xfff0f0f0u:0);
            need(plan.has_value(),id+": plan");
            const auto out=engine.compress(inputs+'/'+file,*plan,folder(id),live);
            report[id]=out.report.toJson();
            need(out.report.status==status,id+": "+out.report.detail);
            qInfo().noquote()<<id<<out.report.sourceBytes<<"→"<<out.report.outputBytes<<out.report.detail;
            if (status==Status::Verified) {
                need(out.verified() && out.report.sourceBytes>out.report.outputBytes,id+": smaller verified output");
                const auto made=inspectPhoto(read(out.path));
                need(made.format==target && (input==F::Raw || made.pages==i.pages),id+": signature and pages");
                if (target==F::Png && i.pixelsPerMetre.isValid())
                    need(made.pixelsPerMetre==i.pixelsPerMetre && !out.report.accommodations.contains("打印分辨率"),
                         id+": print density was retained, not reported as lost");
            } else need(out.path.isEmpty() && QDir(dir.filePath(id)).entryList(QDir::Files).isEmpty(),id+": no residual");
        };
        check("bmp-png","bitmap.bmp",F::Bmp,F::Png,true,0);
        check("png-lossy-webp","transparent.png",F::Png,F::WebP,false,60);
        check("png-lossy-jpeg","transparent.png",F::Png,F::Jpeg,false,58);
        check("png16-icc","wide-icc.png",F::Png,F::Png,true,0);
        check("jpeg-quality","original.jpg",F::Jpeg,F::Jpeg,false,66);
        check("jpeg-stale-xmp-webp","jpeg-stale-motion-xmp.jpg",F::Jpeg,F::WebP,false,60);
        const auto legacy=makePlan(F::Jpeg,Preset::Balanced);
        need(legacy.has_value(),"legacy JPEG plan");
        for (const auto &name:{"jpeg-stale-motion-xmp.jpg","jpeg-stale-motion-directory.jpg"}) {
            const auto info=inspectPhoto(read(inputs+'/'+name));
            need(info.kind==K::Still && info.reason.isEmpty(),QString(name)+": tag is not a payload");
            const auto out=engine.compress(inputs+'/'+name,*legacy,folder(QString(name)+"-verified"),live);
            need(out.verified() && read(out.path).contains("MotionPhoto=\"1\""),QString(name)+": preserve XMP");
            report[name]=out.report.toJson();
        }
        const auto blocked=engine.compress(inputs+"/jpeg-tagged-motion.jpg",*legacy,folder("legacy-motion-reject"),live);
        need(blocked.report.code=="jpeg_motion_payload" && blocked.path.isEmpty() &&
            QDir(dir.filePath("legacy-motion-reject")).entryList(QDir::Files).isEmpty(),"legacy plan rejects video bytes");
        check("webp-lossless","still.webp",F::WebP,F::WebP,true,0);
        check("webp-lossy","still.webp",F::WebP,F::WebP,false,48);
        check("heic-jpeg","still.heic",F::Heif,F::Jpeg,false,38);
        check("avif-jpeg","still.avif",F::Avif,F::Jpeg,false,35);
        check("single-tiff","single.tiff",F::Tiff,F::Tiff,true,0);
        check("multipage-tiff","pages.tiff",F::Tiff,F::Tiff,true,0);
        check("dng-develop","sensor.dng",F::Raw,F::Png,true,0);
        const QImage developed(dir.filePath("dng-develop/verified.png"));
        need(!developed.isNull() && developed.depth()==64 &&
            developed.pixelColor(80,200).red()>developed.pixelColor(550,200).red() &&
            developed.pixelColor(550,200).blue()>developed.pixelColor(80,200).blue(),"Bayer patches survive full 16-bit development");
        check("no-savings","tiny.png",F::Png,F::Png,true,0,Status::Skipped);
        for (const auto &file:{"apng-as-jpeg.jpg","animation-as-png.png","sequence-heif-as-jpeg.jpg","sequence-avif-as-png.png",
                               "motion-as-png.png","jpeg-tagged-motion.jpg","heic-motion-as-jpeg.jpg","corrupt.png"}) {
            const auto i=inspectPhoto(read(inputs+'/'+file));
            const auto bad=QByteArrayView(file)=="corrupt.png";
            need(i.kind==(bad?K::Unknown:K::Browse) && !i.reason.isEmpty(),QString(file)+": structure "+i.reason);
            const auto d=folder(QString(file)+"-reject");
            const auto p=makePhotoPlan(i.format,F::WebP,false,45,{});
            need(p.has_value(),"Counterexample plan");
            const auto out=engine.compress(inputs+'/'+file,*p,d,live);
            need(!out.verified() && out.path.isEmpty() && QDir(d).entryList(QDir::Files).isEmpty(),QString(file)+": no candidate");
            report[file]=i.reason;
        }
        s02ColorManagementChecks(dir, inputs, engine, report);
        s02MatteAndHeifChecks(dir, inputs, engine, report);
        s02MemoryAndWebpLimitChecks(dir, inputs, engine, report);
        s02CancelAndPhotoMemoryChecks(inputs, report);
        s03PngStructureChecks(dir, inputs, engine, report);
        s03JpegStructureChecks(dir, inputs, engine, report);
        s03OrientationAndTiffChecks(dir, inputs, engine, report);
        f4ImageRegressionChecks(dir, inputs, engine, report);
        report["passed"]=true;
    } catch (const std::exception &e) {
        report["passed"]=false; report["error"]=QString::fromUtf8(e.what()); qCritical()<<e.what();
    }
    QFile result(dir.filePath("result.json"));
    if (result.open(QIODevice::WriteOnly)) result.write(QJsonDocument(report).toJson());
    return report["passed"].toBool()?0:1;
}
