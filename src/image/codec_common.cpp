#include "image/detail.h"
#include <QDeadlineTimer>
#include <QTransform>
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <lcms2.h>
#include <jerror.h>

namespace phoneshrink::image::detail {
namespace {
void silentLcmsError(cmsContext, cmsUInt32Number, const char *) {}
using LcmsCtxPtr = std::unique_ptr<std::remove_pointer_t<cmsContext>, decltype(&cmsDeleteContext)>;
using LcmsProfPtr = std::unique_ptr<void, decltype(&cmsCloseProfile)>;
using LcmsXfPtr = std::unique_ptr<void, decltype(&cmsDeleteTransform)>;

LcmsCtxPtr makeLcmsCtx() {
    cmsContext ctx = cmsCreateContext(nullptr, nullptr);
    if (ctx) cmsSetLogErrorHandlerTHR(ctx, silentLcmsError);
    return {ctx, cmsDeleteContext};
}

std::mutex leaseMutex;
std::condition_variable leaseCv;
int activeLeases = 0;

QRect centeredRect(QSize image, QSize box) {
    const auto sz = image.boundedTo(box);
    return {(image.width() - sz.width()) / 2, (image.height() - sz.height()) / 2, sz.width(), sz.height()};
}
void pngErrorExit(png_structp d, png_const_charp msg) {
    auto *s = static_cast<PngReadSession *>(png_get_error_ptr(d));
    if (s && msg) std::snprintf(s->error, sizeof(s->error), "%s", msg);
    png_longjmp(d, 1);
}
void pngWarnNoop(png_structp, png_const_charp) {}
void pngWarnTrackIccp(png_structp d, png_const_charp msg) {
    auto *s = static_cast<PngReadSession *>(png_get_error_ptr(d));
    if (s && msg && std::strstr(msg, "iCCP")) s->iccpWarning = true;
}
void pngMemReadCb(png_structp d, png_bytep out, png_size_t len) {
    auto &s = *static_cast<PngReadSession *>(png_get_io_ptr(d));
    if (len > size_t(s.input.size() - s.offset)) png_error(d, "Unexpected end of PNG");
    std::memcpy(out, s.input.data() + s.offset, len);
    s.offset += qsizetype(len);
}

struct OrientationEntry {
    qsizetype offset = 0;
    quint16 type = 0;
    quint32 value = 0;
};

// Parses TIFF header and IFD0, collecting all 0x0112 (Orientation) entries.
// Allows IFD0 without trailing 4-byte nextIFDOffset and accepts SHORT (3) or LONG (4).
bool parseExifOrientationEntries(QByteArrayView tiff, bool &leOut, QList<OrientationEntry> &entries) {
    entries.clear();
    if (tiff.size() < 8 || (!tiff.startsWith("II") && !tiff.startsWith("MM"))) return false;
    const bool le = tiff.startsWith("II");
    leOut = le;
    const auto u16 = [&](qsizetype i) { return le ? qFromLittleEndian<quint16>(tiff.data() + i) : be16(tiff, i); };
    const auto u32 = [&](qsizetype i) { return le ? qFromLittleEndian<quint32>(tiff.data() + i) : be32(tiff, i); };
    const qsizetype ifd = u32(4);
    if (u16(2) != 42 || ifd < 8 || ifd > tiff.size() - 2) return false;
    const int count = u16(ifd);
    if (quint64(count) * 12 > quint64(tiff.size() - ifd - 2)) return false;
    for (qsizetype p = ifd + 2; p < ifd + 2 + count * 12; p += 12) {
        if (u16(p) != 0x0112) continue;
        const quint16 type = u16(p + 2);
        const quint32 cnt = u32(p + 4);
        if ((type != 3 && type != 4) || cnt != 1) return false;
        const quint32 val = type == 3 ? quint32(u16(p + 8)) : u32(p + 8);
        entries.push_back({p + 8, type, val});
    }
    return true;
}
} // namespace

bool exifOrientation(QByteArrayView tiff, int &orientation) {
    orientation = 0;
    bool le = false;
    QList<OrientationEntry> entries;
    if (!parseExifOrientationEntries(tiff, le, entries)) return false;
    if (entries.isEmpty()) return true;
    if (entries.size() > 1 || entries.front().value > 8) return false;
    orientation = int(entries.front().value);
    return true;
}

QByteArray patchExifOrientation(QByteArrayView tiff, int newOrientation) {
    bool le = false;
    QList<OrientationEntry> entries;
    if (!parseExifOrientationEntries(tiff, le, entries)) return {};
    QByteArray out(tiff.data(), tiff.size());
    for (const auto &e : entries) {
        if (e.type == 3) {
            const quint16 val = quint16(newOrientation);
            if (le) qToLittleEndian(val, out.data() + e.offset);
            else qToBigEndian(val, out.data() + e.offset);
        } else {
            const quint32 val = quint32(newOrientation);
            if (le) qToLittleEndian(val, out.data() + e.offset);
            else qToBigEndian(val, out.data() + e.offset);
        }
    }
    return out;
}

QByteArray appleLiveIdentifier(QByteArrayView tiff) {
    const auto tag = [](QByteArrayView v, quint32 dir, quint16 id, bool le) -> QByteArrayView {
        if (dir + 2ull > quint64(v.size())) return {};
        const auto u16 = [&](qsizetype p) { return le ? qFromLittleEndian<quint16>(v.data() + p) : be16(v, p); };
        const auto u32 = [&](qsizetype p) { return le ? qFromLittleEndian<quint32>(v.data() + p) : be32(v, p); };
        const auto count = u16(dir);
        if (dir + 2 + 12 * quint64(count) > quint64(v.size())) return {};
        for (qsizetype p = dir + 2, end = p + 12 * count; p < end; p += 12) {
            if (u16(p) != id) continue;
            auto n = quint64(u32(p + 4));
            const auto type = u16(p + 2);
            if (type == 4) n *= 4; else if (type != 2 && type != 7) return {};
            const auto offset = n > 4 ? quint64(u32(p + 8)) : quint64(p + 8);
            if (offset > quint64(v.size()) || n > quint64(v.size()) - offset) return {};
            return v.sliced(offset, n);
        }
        return {};
    };
    if (tiff.size() < 8 || (!tiff.startsWith("II") && !tiff.startsWith("MM"))) return {};
    const bool le = tiff.startsWith("II");
    const auto u32 = [&](const char *p) { return le ? qFromLittleEndian<quint32>(p) : qFromBigEndian<quint32>(p); };
    const auto exif = tag(tiff, u32(tiff.data() + 4), 34665, le);
    if (exif.size() != 4) return {};
    const auto maker = tag(tiff, u32(exif.data()), 37500, le);
    if (maker.size() < 16 || !maker.startsWith(QByteArrayView("Apple iOS\0", 10))) return {};
    const auto endian = maker.sliced(12, 2);
    if (endian != "II" && endian != "MM") return {};
    const auto id = tag(maker, 14, 17, endian == "II");
    if (id.size() != 37 || id[36] != '\0') return {};
    const auto value = id.first(36).toByteArray();
    for (int p = 0; p < 36; ++p) {
        const char c = value[p];
        const bool dash = p == 8 || p == 13 || p == 18 || p == 23;
        if (dash ? c != '-' : !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'))) return {};
    }
    return value.toLower();
}

QImage orientImage(QImage img, int exif) {
    switch (exif) {
    case 2: return img.flipped(Qt::Horizontal);
    case 3: return img.flipped(Qt::Horizontal | Qt::Vertical);
    case 4: return img.flipped(Qt::Vertical);
    case 5: return img.flipped(Qt::Horizontal).transformed(QTransform().rotate(270));
    case 6: return img.transformed(QTransform().rotate(90));
    case 7: return img.flipped(Qt::Horizontal).transformed(QTransform().rotate(90));
    case 8: return img.transformed(QTransform().rotate(270));
    default: return img;
    }
}

QColorSpace cicpColorSpace(int primaries, int transfer, int matrix, int fullRange) {
    if (matrix != 0 || fullRange != 1) return {};
    using P = QColorSpace::Primaries;
    using TF = QColorSpace::TransferFunction;
    TF tf = TF::Custom;
    float gamma = 0.0f;
    switch (transfer) {
    case 1: case 6: case 14: case 15: tf = TF::Bt2020; break;
    case 4: tf = TF::Gamma; gamma = 2.2f; break;
    case 5: tf = TF::Gamma; gamma = 2.8f; break;
    case 8: tf = TF::Linear; break;
    case 13: tf = TF::SRgb; break;
    default: return {};
    }
    if (primaries == 6)
        return QColorSpace(QPointF(0.3127, 0.3290), QPointF(0.630, 0.340),
                           QPointF(0.310, 0.595), QPointF(0.155, 0.070), tf, gamma);
    const P p = primaries == 1 ? P::SRgb : primaries == 9 ? P::Bt2020 : primaries == 12 ? P::DciP3D65 : P::Custom;
    if (p == P::Custom) return {};
    return QColorSpace(p, tf, gamma);
}

IccCheck inspectIccProfile(QByteArrayView icc) {
    if (icc.size() < 132 || icc.size() > maxIccBytes || be32(icc, 0) != quint32(icc.size()) || icc.sliced(36, 4) != "acsp")
        return {};
    const auto sp = icc.sliced(16, 4);
    const ColorModel model = sp == "RGB " ? ColorModel::Rgb : sp == "GRAY" ? ColorModel::Gray
                           : sp == "CMYK" ? ColorModel::Cmyk : ColorModel::Unknown;
    if (model == ColorModel::Unknown) return {};
    const auto expectedSig = model == ColorModel::Rgb ? cmsSigRgbData : model == ColorModel::Gray ? cmsSigGrayData : cmsSigCmykData;
    const auto inType = model == ColorModel::Rgb ? TYPE_RGB_8 : model == ColorModel::Gray ? TYPE_GRAY_8 : TYPE_CMYK_8;
    const auto ctx = makeLcmsCtx();
    if (!ctx) return {};
    const LcmsProfPtr prof(cmsOpenProfileFromMemTHR(ctx.get(), icc.data(), cmsUInt32Number(icc.size())), cmsCloseProfile);
    const LcmsProfPtr srgb(cmsCreate_sRGBProfileTHR(ctx.get()), cmsCloseProfile);
    if (!prof || !srgb || cmsGetColorSpace(prof.get()) != expectedSig) return {};
    const LcmsXfPtr xf(cmsCreateTransformTHR(ctx.get(), prof.get(), inType, srgb.get(), TYPE_RGB_8,
                                             INTENT_PERCEPTUAL, cmsFLAGS_BLACKPOINTCOMPENSATION), cmsDeleteTransform);
    return xf ? IccCheck{true, model} : IccCheck{};
}

QByteArray srgbIccBytes() {
    static const QByteArray profile = QColorSpace(QColorSpace::SRgb).iccProfile();
    return profile;
}

CmykToSrgb::~CmykToSrgb() {
    if (transform) cmsDeleteTransform(static_cast<cmsHTRANSFORM>(transform));
    if (context) cmsDeleteContext(static_cast<cmsContext>(context));
}
bool CmykToSrgb::open(QByteArrayView cmykIcc, bool inverted, bool rgbaOut) {
    if (transform) { cmsDeleteTransform(static_cast<cmsHTRANSFORM>(transform)); transform = nullptr; }
    if (context) { cmsDeleteContext(static_cast<cmsContext>(context)); context = nullptr; }
    rgba = rgbaOut;
    if (cmykIcc.isEmpty()) return false;
    auto ctx = makeLcmsCtx();
    if (!ctx) return false;
    const LcmsProfPtr in(cmsOpenProfileFromMemTHR(ctx.get(), cmykIcc.data(), cmsUInt32Number(cmykIcc.size())), cmsCloseProfile);
    const LcmsProfPtr out(cmsCreate_sRGBProfileTHR(ctx.get()), cmsCloseProfile);
    if (!in || !out || cmsGetColorSpace(in.get()) != cmsSigCmykData) return false;
    cmsHTRANSFORM xf = cmsCreateTransformTHR(ctx.get(), in.get(), inverted ? TYPE_CMYK_8_REV : TYPE_CMYK_8,
                                             out.get(), rgbaOut ? TYPE_RGBA_8 : TYPE_RGB_8,
                                             INTENT_PERCEPTUAL, cmsFLAGS_BLACKPOINTCOMPENSATION);
    if (!xf) return false;
    context = ctx.release();
    transform = xf;
    return true;
}
void CmykToSrgb::mapRow(const uchar *cmyk, uchar *out, int pixels) const {
    if (!transform || pixels <= 0) return;
    cmsDoTransform(static_cast<cmsHTRANSFORM>(transform), cmyk, out, cmsUInt32Number(pixels));
    if (rgba) for (int x = 0; x < pixels; ++x) out[x * 4 + 3] = 255;
}
void naiveCmykToRgbRow(const uchar *cmyk, uchar *out, int pixels, bool inverted, bool rgbaOut) {
    const int step = rgbaOut ? 4 : 3;
    for (int x = 0; x < pixels; ++x) {
        const int c = inverted ? cmyk[x * 4] : 255 - cmyk[x * 4], m = inverted ? cmyk[x * 4 + 1] : 255 - cmyk[x * 4 + 1];
        const int y = inverted ? cmyk[x * 4 + 2] : 255 - cmyk[x * 4 + 2], k = inverted ? cmyk[x * 4 + 3] : 255 - cmyk[x * 4 + 3];
        out[x * step] = uchar((c * k + 127) / 255); out[x * step + 1] = uchar((m * k + 127) / 255);
        out[x * step + 2] = uchar((y * k + 127) / 255);
        if (rgbaOut) out[x * 4 + 3] = 255;
    }
}

bool convertImageToSrgb(QImage &img, QByteArrayView srcIcc, ColorModel srcModel, const Cancel &cancel) {
    if (img.isNull() || srcIcc.isEmpty() || (srcModel != ColorModel::Gray && srcModel != ColorModel::Rgb)) return false;
    const auto ctx = makeLcmsCtx();
    if (!ctx) return false;
    const LcmsProfPtr src(cmsOpenProfileFromMemTHR(ctx.get(), srcIcc.data(), cmsUInt32Number(srcIcc.size())), cmsCloseProfile);
    const LcmsProfPtr dst(cmsCreate_sRGBProfileTHR(ctx.get()), cmsCloseProfile);
    if (!src || !dst || cmsGetColorSpace(src.get()) != (srcModel == ColorModel::Gray ? cmsSigGrayData : cmsSigRgbData))
        return false;
    const bool high = img.depth() > 32 || img.format() == QImage::Format_Grayscale16;
    const bool alpha = img.hasAlphaChannel(), isGray = srcModel == ColorModel::Gray;
    const LcmsXfPtr xf(cmsCreateTransformTHR(ctx.get(), src.get(),
        isGray ? (high ? TYPE_GRAY_16 : TYPE_GRAY_8) : (high ? TYPE_RGB_16 : TYPE_RGB_8),
        dst.get(), high ? TYPE_RGB_16 : TYPE_RGB_8, INTENT_PERCEPTUAL, cmsFLAGS_BLACKPOINTCOMPENSATION), cmsDeleteTransform);
    if (!xf) return false;
    const auto outFmt = high ? (alpha ? QImage::Format_RGBA64 : QImage::Format_RGBX64)
                             : (alpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888);
    QImage srcImg = img;
    if (isGray) {
        const auto nativeGray = high ? QImage::Format_Grayscale16 : QImage::Format_Grayscale8;
        if (img.format() != nativeGray && img.format() != outFmt) srcImg = img.convertToFormat(outFmt);
    } else if (img.format() != outFmt) {
        srcImg = img.convertToFormat(outFmt);
    }
    QImage out(srcImg.size(), outFmt);
    if (srcImg.isNull() || out.isNull()) return false;
    const int w = srcImg.width(), h = srcImg.height(), inCh = isGray ? 1 : 3;
    if (high) {
        std::vector<quint16> inRow(size_t(w) * size_t(inCh)), outRow(size_t(w) * 3);
        for (int y = 0; y < h; ++y) {
            if (cancel.load()) return false;
            const auto *s = reinterpret_cast<const QRgba64 *>(srcImg.constScanLine(y));
            if (isGray && srcImg.format() == QImage::Format_Grayscale16) std::memcpy(inRow.data(), s, size_t(w) * 2);
            else for (int x = 0; x < w; ++x)
                if (isGray) inRow[x] = s[x].red();
                else { inRow[x * 3] = s[x].red(); inRow[x * 3 + 1] = s[x].green(); inRow[x * 3 + 2] = s[x].blue(); }
            cmsDoTransform(xf.get(), inRow.data(), outRow.data(), cmsUInt32Number(w));
            auto *d = reinterpret_cast<QRgba64 *>(out.scanLine(y));
            for (int x = 0; x < w; ++x)
                d[x] = QRgba64::fromRgba64(outRow[x * 3], outRow[x * 3 + 1], outRow[x * 3 + 2], alpha ? s[x].alpha() : 65535);
        }
    } else {
        std::vector<uchar> inRow(size_t(w) * size_t(inCh)), outRow(size_t(w) * 3);
        const int srcStep = srcImg.depth() / 8;
        for (int y = 0; y < h; ++y) {
            if (cancel.load()) return false;
            const auto *s = srcImg.constScanLine(y);
            if (!isGray && !alpha) { cmsDoTransform(xf.get(), s, out.scanLine(y), cmsUInt32Number(w)); continue; }
            if (isGray && srcImg.format() == QImage::Format_Grayscale8) std::memcpy(inRow.data(), s, size_t(w));
            else for (int x = 0; x < w; ++x)
                if (isGray) inRow[x] = s[x * srcStep];
                else { inRow[x * 3] = s[x * 4]; inRow[x * 3 + 1] = s[x * 4 + 1]; inRow[x * 3 + 2] = s[x * 4 + 2]; }
            cmsDoTransform(xf.get(), inRow.data(), outRow.data(), cmsUInt32Number(w));
            auto *d = out.scanLine(y);
            if (!alpha) std::memcpy(d, outRow.data(), size_t(w) * 3);
            else for (int x = 0; x < w; ++x) {
                d[x * 4] = outRow[x * 3]; d[x * 4 + 1] = outRow[x * 3 + 1]; d[x * 4 + 2] = outRow[x * 3 + 2]; d[x * 4 + 3] = s[x * 4 + 3];
            }
        }
    }
    out.setColorSpace(QColorSpace::SRgb);
    img = std::move(out);
    return true;
}

void jpegErrorExit(j_common_ptr ptr) {
    auto &err = *reinterpret_cast<JpegError *>(ptr->err);
    ptr->err->format_message(ptr, err.message);
    std::longjmp(err.recovery, 1);
}
void jpegEmitMessage(j_common_ptr ptr, int level) {
    if (level >= 0) return;
    const int code = ptr->err->msg_code;
    // Abort only on truncated/corrupted entropy scan data; tolerate benign camera warnings
    // (such as JWRN_EXTRANEOUS_DATA, JWRN_JFIF_MAJOR, JWRN_ADOBE_XFORM, JWRN_BOGUS_ICC).
    if (code == JWRN_JPEG_EOF || code == JWRN_HIT_MARKER || code == JWRN_HUFF_BAD_CODE ||
        code == JWRN_ARITH_BAD_CODE || code == JWRN_MUST_RESYNC)
        jpegErrorExit(ptr);
}
void jpegProgressMonitor(j_common_ptr ptr) {
    const auto &prog = *reinterpret_cast<JpegProgress *>(ptr->progress);
    if (prog.cancel && prog.cancel->load()) std::longjmp(reinterpret_cast<JpegError *>(ptr->err)->recovery, 1);
}
void JpegDecompressor::init(const Cancel &cancel) {
    d.err = jpeg_std_error(&err.manager); err.manager.error_exit = jpegErrorExit; err.manager.emit_message = jpegEmitMessage;
    jpeg_create_decompress(&d); created = true; d.mem->max_memory_to_use = 192 * 1024 * 1024;
    prog.cancel = &cancel; prog.manager.progress_monitor = jpegProgressMonitor; d.progress = &prog.manager;
}
void JpegCompressor::init(const Cancel &cancel) {
    c.err = jpeg_std_error(&err.manager); err.manager.error_exit = jpegErrorExit; err.manager.emit_message = jpegEmitMessage;
    jpeg_create_compress(&c); created = true;
    prog.cancel = &cancel; prog.manager.progress_monitor = jpegProgressMonitor; c.progress = &prog.manager;
}

bool writeJpegMemory(const QImage &img, int quality, QByteArray &out, const QByteArray &icc,
                     const QByteArray &exifTiff, const Cancel &cancel, const QDeadlineTimer *deadline) {
    const auto stopped = [&] { return cancel.load() || (deadline && deadline->hasExpired()); };
    const bool gray = img.format() == QImage::Format_Grayscale8;
    if ((!gray && img.format() != QImage::Format_RGB888) || stopped()) return false;
    struct State {
        JpegCompressor enc;
        QByteArray app1;
        unsigned char *buf = nullptr;
        unsigned long size = 0;
        bool writeIcc = false;
        ~State() { std::free(buf); }
    };
    auto st = std::make_unique<State>();
    if (!exifTiff.isEmpty() && exifTiff.size() >= 8 && exifTiff.size() + 6 <= 65533 &&
        (exifTiff.startsWith("II") || exifTiff.startsWith("MM"))) {
        st->app1 = QByteArray("Exif\0\0", 6);
        st->app1.append(exifTiff);
    }
    if (!icc.isEmpty()) {
        const auto chk = inspectIccProfile(icc);
        st->writeIcc = chk.valid && chk.model == (gray ? ColorModel::Gray : ColorModel::Rgb);
    }
    if (setjmp(st->enc.err.recovery)) return false;
    st->enc.init(cancel);
    auto &c = st->enc.c;
    jpeg_mem_dest(&c, &st->buf, &st->size);
    c.image_width = JDIMENSION(img.width()); c.image_height = JDIMENSION(img.height());
    c.input_components = gray ? 1 : 3; c.in_color_space = gray ? JCS_GRAYSCALE : JCS_RGB;
    jpeg_set_defaults(&c); jpeg_set_quality(&c, quality, TRUE); c.optimize_coding = TRUE;
    jpeg_start_compress(&c, TRUE);
    if (!st->app1.isEmpty())
        jpeg_write_marker(&c, JPEG_APP0 + 1, reinterpret_cast<const JOCTET *>(st->app1.constData()), unsigned(st->app1.size()));
    if (st->writeIcc)
        jpeg_write_icc_profile(&c, reinterpret_cast<const JOCTET *>(icc.constData()), unsigned(icc.size()));
    while (c.next_scanline < c.image_height && !stopped()) {
        auto *row = const_cast<uchar *>(img.constScanLine(int(c.next_scanline)));
        if (jpeg_write_scanlines(&c, &row, 1) != 1) return false;
    }
    if (stopped()) return false;
    jpeg_finish_compress(&c);
    if (!st->size || st->size > quint64(maxFileBytes)) return false;
    out = QByteArray(reinterpret_cast<const char *>(st->buf), qsizetype(st->size));
    return true;
}

bool PngReadSession::create(bool trackIccpWarn) {
    d = png_create_read_struct(PNG_LIBPNG_VER_STRING, this, pngErrorExit, trackIccpWarn ? pngWarnTrackIccp : pngWarnNoop);
    return d && (info = png_create_info_struct(d)) != nullptr;
}
void PngReadSession::setMemoryInput(QByteArrayView bytes) { input = bytes; offset = 0; png_set_read_fn(d, this, pngMemReadCb); }
void PngReadSession::setFileInput(FILE *fp) { png_init_io(d, fp); }
void PngReadSession::configureLimits() {
    png_set_crc_action(d, PNG_CRC_ERROR_QUIT, PNG_CRC_ERROR_QUIT);
    png_set_user_limits(d, maxSide, maxSide);
    png_set_chunk_malloc_max(d, maxIccBytes);
}

std::vector<BoxSpan> boxFootprint(int input, int output) {
    std::vector<BoxSpan> spans; spans.reserve(size_t(input));
    for (int i = 0; i < input; ++i) {
        const int start = i * output, bin = start / input, first = qMin(output, (bin + 1) * input - start);
        spans.push_back({bin, first, output - first});
    }
    return spans;
}

StreamingBoxScaler::StreamingBoxScaler(QSize fitBox, QSize detailBox, int maxFitSide)
    : fitBox_(fitBox), detailBox_(detailBox), maxFitSide_(maxFitSide) {}

bool StreamingBoxScaler::setColorSpace(const QColorSpace &space) {
    if (!space.isValid() || (space.colorModel() != QColorSpace::ColorModel::Rgb &&
                             space.colorModel() != QColorSpace::ColorModel::Gray)) return false;
    hasColorSpace = true;
    gray = space.colorModel() == QColorSpace::ColorModel::Gray;
    transform = space.transformationToColorSpace(QColorSpace::SRgb);
    return true;
}
bool StreamingBoxScaler::setIccProfile(const unsigned char *bytes, qsizetype size, QColorSpace::ColorModel expected) {
    if (!bytes || size <= 0 || size > maxIccBytes || expected == QColorSpace::ColorModel::Undefined) return false;
    const auto space = QColorSpace::fromIccProfile(QByteArray(reinterpret_cast<const char *>(bytes), size));
    return space.isValid() && space.colorModel() == expected && setColorSpace(space);
}
bool StreamingBoxScaler::allocate(int w, int h, bool wide16) {
    if (!withinImageLimit(quint32(w), quint32(h)) || fitBox_.isEmpty()) return false;
    const QSize size(w, h);
    const int side = qMin(maxFitSide_, qMax(fitBox_.width(), fitBox_.height()));
    const QSize thumb = size.boundedTo(size.scaled(side, side, Qt::KeepAspectRatio)).expandedTo({1, 1});
    rowW = w; rowH = h;
    fit_ = QImage(thumb, QImage::Format_RGBA8888);
    if (fit_.isNull()) return false;
    if (thumb != size) {
        xSpan = boxFootprint(w, thumb.width()); ySpan = boxFootprint(h, thumb.height());
        bins.resize(size_t(thumb.width()) * size_t(thumb.height()));
    }
    if (!detailBox_.isEmpty()) {
        const int maxDetail = qMin(1024, qMax(detailBox_.width(), detailBox_.height()));
        detailArea_ = centeredRect(size, {maxDetail, maxDetail});
        detail_ = QImage(detailArea_.size(), QImage::Format_RGBA8888);
        if (detail_.isNull()) return false;
    }
    highBit = wide16 && needsTransform();
    if (needsTransform()) {
        converted_ = QImage(w, 1, highBit ? (gray ? QImage::Format_Grayscale16 : QImage::Format_RGBA64)
                                          : (gray ? QImage::Format_Grayscale8 : QImage::Format_RGBA8888));
        if (converted_.isNull()) return false;
    }
    return true;
}

void StreamingBoxScaler::takeRgba(const uchar *row, int y, int xStart, int xStep) {
    QImage srgbRow;
    if (!converted_.isNull()) {
        const size_t pxBytes = highBit ? 8 : 4;
        if (!gray) std::memcpy(converted_.scanLine(0), row, size_t(rowW) * pxBytes);
        else if (highBit) {
            const auto *s = reinterpret_cast<const quint16 *>(row);
            auto *d = reinterpret_cast<quint16 *>(converted_.scanLine(0));
            for (int x = 0; x < rowW; ++x) d[x] = s[x * 4];
        } else for (int x = 0; x < rowW; ++x) converted_.scanLine(0)[x] = row[x * 4];
        srgbRow = converted_.colorTransformed(transform, QImage::Format_RGBA8888);
        if (srgbRow.isNull()) { failed = true; return; }
        if (gray) {
            auto *out = srgbRow.scanLine(0);
            if (highBit) {
                const auto *s = reinterpret_cast<const quint16 *>(row);
                for (int x = 0; x < rowW; ++x) out[x * 4 + 3] = uchar((quint32(s[x * 4 + 3]) * 255u + 32768u) / 65535u);
            } else for (int x = 0; x < rowW; ++x) out[x * 4 + 3] = row[x * 4 + 3];
        }
        row = srgbRow.constScanLine(0);
    }
    if (!detail_.isNull() && y >= detailArea_.top() && y <= detailArea_.bottom()) {
        auto *out = detail_.scanLine(y - detailArea_.top());
        if (xStep == 1) std::memcpy(out, row + detailArea_.x() * 4, size_t(detailArea_.width()) * 4);
        else {
            const int x0 = qMax(detailArea_.left(), xStart), aligned = x0 + (xStep - (x0 - xStart) % xStep) % xStep;
            for (int x = aligned; x <= detailArea_.right(); x += xStep) std::memcpy(out + (x - detailArea_.x()) * 4, row + x * 4, 4);
        }
    }
    if (bins.empty()) {
        auto *out = fit_.scanLine(y);
        if (xStep == 1) std::memcpy(out, row, size_t(rowW) * 4);
        else for (int x = xStart; x < rowW; x += xStep) std::memcpy(out + x * 4, row + x * 4, 4);
        return;
    }
    const auto [dy, y0, y1] = ySpan[size_t(y)];
    auto *top = bins.data() + size_t(dy) * size_t(fit_.width()), *bottom = y1 ? top + fit_.width() : nullptr;
    for (int x = xStart; x < rowW; x += xStep) {
        const auto *p = row + x * 4;
        if (!p[3]) continue;
        const auto [dx, x0, x1] = xSpan[size_t(x)];
        const auto add = [p](Bin &b, int cov) {
            const quint64 a = quint64(p[3]) * quint64(cov);
            b.a += a; b.r += p[0] * a; b.g += p[1] * a; b.b += p[2] * a;
        };
        add(top[dx], x0 * y0); if (x1) add(top[dx + 1], x1 * y0);
        if (bottom) { add(bottom[dx], x0 * y1); if (x1) add(bottom[dx + 1], x1 * y1); }
    }
}

bool StreamingBoxScaler::finish(int orientation, QImage &outFit, QImage &outDetail) {
    if (failed) return false;
    if (!bins.empty()) {
        const quint64 cov = quint64(rowW) * quint64(rowH);
        const auto r8 = [](quint64 n, quint64 d) { return uchar((n + d / 2) / d); };
        for (int y = 0; y < fit_.height(); ++y) {
            auto *out = fit_.scanLine(y);
            for (int x = 0; x < fit_.width(); ++x) {
                const auto &b = bins[size_t(y) * size_t(fit_.width()) + size_t(x)];
                *out++ = b.a ? r8(b.r, b.a) : 0; *out++ = b.a ? r8(b.g, b.a) : 0;
                *out++ = b.a ? r8(b.b, b.a) : 0; *out++ = r8(b.a, cov);
            }
        }
    }
    if (hasColorSpace) { fit_.setColorSpace(QColorSpace::SRgb); if (!detail_.isNull()) detail_.setColorSpace(QColorSpace::SRgb); }
    outFit = orientImage(std::move(fit_), orientation);
    if (outFit.width() > fitBox_.width() || outFit.height() > fitBox_.height())
        outFit = outFit.scaled(fitBox_, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    if (!detail_.isNull()) {
        auto crop = orientImage(std::move(detail_), orientation);
        outDetail = crop.copy(centeredRect(crop.size(), detailBox_));
    }
    return !outFit.isNull();
}

QImage scale16BitBox(const QImage &pixels, QSize size, const Cancel &cancel, const QDeadlineTimer *deadline) {
    const auto stopped = [&] { return cancel.load() || (deadline && deadline->hasExpired()); };
    if (stopped()) return {};
    const auto fmt = pixels.format();
    if (fmt != QImage::Format_Grayscale16 && pixels.depth() <= 32) {
        auto scaled = pixels.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation).convertToFormat(fmt);
        return stopped() ? QImage{} : scaled;
    }
    if (size.width() <= 0 || size.height() <= 0 || pixels.width() <= 0 || pixels.height() <= 0 ||
        !withinRasterBudget(quint32(size.width()), quint32(size.height()), fmt == QImage::Format_Grayscale16 ? 2 : 8))
        return {};
    QImage out(size, fmt);
    if (out.isNull()) return {};
    const bool gray = fmt == QImage::Format_Grayscale16, alpha = pixels.hasAlphaChannel();
    const int sw = pixels.width(), sh = pixels.height(), dw = size.width(), dh = size.height();
    const auto xSpan = boxFootprint(sw, dw), ySpan = boxFootprint(sh, dh);
    struct Bin { double r = 0, g = 0, b = 0, a = 0; };
    // Stream two destination rows at a time (O(dw) memory instead of O(dw * dh)).
    std::vector<Bin> curRow(static_cast<size_t>(dw)), nextRow(static_cast<size_t>(dw));
    const double totalCov = double(sw) * double(sh);
    const auto c16 = [](double v) { return quint16(qBound(0.0, std::floor(v + 0.5), 65535.0)); };
    auto flushRow = [&](int dstY, const std::vector<Bin> &row) {
        if (dstY < 0 || dstY >= dh) return;
        if (gray) {
            auto *dst = reinterpret_cast<quint16 *>(out.scanLine(dstY));
            for (int x = 0; x < dw; ++x) dst[x] = row[size_t(x)].a > 0 ? c16(row[size_t(x)].r / row[size_t(x)].a) : 0;
        } else {
            auto *dst = reinterpret_cast<QRgba64 *>(out.scanLine(dstY));
            for (int x = 0; x < dw; ++x) {
                const auto &b = row[size_t(x)];
                dst[x] = QRgba64::fromRgba64(b.a > 0 ? c16(b.r / b.a) : 0, b.a > 0 ? c16(b.g / b.a) : 0,
                                             b.a > 0 ? c16(b.b / b.a) : 0, alpha ? c16(b.a / totalCov) : 65535);
            }
        }
    };
    int curDy = 0;
    for (int y = 0; y < sh; ++y) {
        if (stopped()) return {};
        const auto [dy, y0, y1] = ySpan[size_t(y)];
        while (curDy < dy) {
            flushRow(curDy, curRow);
            curRow.swap(nextRow);
            std::fill(nextRow.begin(), nextRow.end(), Bin{});
            ++curDy;
        }
        auto *top = curRow.data();
        auto *bottom = (y1 && curDy + 1 < dh) ? nextRow.data() : nullptr;
        const uchar *line = pixels.constScanLine(y);
        for (int x = 0; x < sw; ++x) {
            const auto [dx, x0, x1] = xSpan[size_t(x)];
            const auto acc = [&](Bin &b, int cov) {
                if (gray) { b.r += double(reinterpret_cast<const quint16 *>(line)[x]) * cov; b.a += cov; }
                else {
                    const auto p = reinterpret_cast<const QRgba64 *>(line)[x];
                    const double w = double(alpha ? p.alpha() : 65535) * cov;
                    b.r += p.red() * w; b.g += p.green() * w; b.b += p.blue() * w; b.a += w;
                }
            };
            acc(top[dx], x0 * y0); if (x1 && dx + 1 < dw) acc(top[dx + 1], x1 * y0);
            if (bottom) { acc(bottom[dx], x0 * y1); if (x1 && dx + 1 < dw) acc(bottom[dx + 1], x1 * y1); }
        }
    }
    if (stopped()) return {};
    flushRow(curDy, curRow);
    if (curDy + 1 < dh) flushRow(curDy + 1, nextRow);
    for (int y = curDy + 2; y < dh; ++y) {
        std::fill(curRow.begin(), curRow.end(), Bin{});
        flushRow(y, curRow);
    }
    out.setColorSpace(pixels.colorSpace());
    return out;
}

QImage extractHeifPlane(const HeifPlaneDescriptor &d, bool wide, bool alpha, const Cancel &cancel) {
    if (!d.data || d.planeWidth <= 0 || d.planeHeight <= 0 || cancel.load() ||
        !withinImageLimit(quint32(d.planeWidth), quint32(d.planeHeight))) return {};
    if ((d.expectedWidth > 0 || d.expectedHeight > 0) &&
        (d.planeWidth != d.expectedWidth || d.planeHeight != d.expectedHeight)) return {};
    const int ch = alpha ? 4 : 3, sb = wide ? 2 : 1;
    if (!wide ? (d.bitsPerChannel != 8 || d.storageBitsPerPixel != ch * 8)
              : (d.bitsPerChannel < 8 || d.bitsPerChannel > 16 || d.storageBitsPerPixel != ch * 16)) return {};
    const size_t minRow = size_t(d.planeWidth) * size_t(ch) * size_t(sb);
    if (d.stride < minRow || d.stride > size_t(INT_MAX) || size_t(d.planeHeight) > SIZE_MAX / d.stride ||
        !withinRasterBudget(quint32(d.planeWidth), quint32(d.planeHeight), wide ? 8 : ch)) return {};
    const auto fmt = wide ? (alpha ? (d.premultiplied ? QImage::Format_RGBA64_Premultiplied : QImage::Format_RGBA64) : QImage::Format_RGBX64)
                          : (alpha ? (d.premultiplied ? QImage::Format_RGBA8888_Premultiplied : QImage::Format_RGBA8888) : QImage::Format_RGB888);
    QImage q(d.planeWidth, d.planeHeight, fmt);
    if (q.isNull()) return {};
    if (!wide) {
        for (int y = 0; y < d.planeHeight; ++y) {
            if (cancel.load()) return {};
            const quint8 *s = d.data + size_t(y) * d.stride;
            uchar *dst = q.scanLine(y);
            if (alpha && d.premultiplied) {
                for (int x = 0; x < d.planeWidth; ++x) {
                    const uchar a = s[x * 4 + 3];
                    dst[x * 4] = qMin<uchar>(s[x * 4], a); dst[x * 4 + 1] = qMin<uchar>(s[x * 4 + 1], a);
                    dst[x * 4 + 2] = qMin<uchar>(s[x * 4 + 2], a); dst[x * 4 + 3] = a;
                }
            } else std::memcpy(dst, s, minRow);
        }
        return cancel.load() ? QImage{} : (alpha && d.premultiplied ? q.convertToFormat(QImage::Format_RGBA8888) : q);
    }
    const quint32 maxV = (1u << d.bitsPerChannel) - 1u;
    const auto s16 = [bits = d.bitsPerChannel, maxV](quint16 v) {
        return bits == 16 ? v : quint16((quint64(qMin<quint32>(v, maxV)) * 65535ull + maxV / 2u) / maxV);
    };
    for (int y = 0; y < d.planeHeight; ++y) {
        if (cancel.load()) return {};
        const auto *s = reinterpret_cast<const quint16 *>(d.data + size_t(y) * d.stride);
        auto *dst = reinterpret_cast<QRgba64 *>(q.scanLine(y));
        for (int x = 0; x < d.planeWidth; ++x) {
            quint16 r = s16(s[x * ch]), g = s16(s[x * ch + 1]), b = s16(s[x * ch + 2]), a = alpha ? s16(s[x * ch + 3]) : 65535;
            if (alpha && d.premultiplied) { r = qMin(r, a); g = qMin(g, a); b = qMin(b, a); }
            dst[x] = QRgba64::fromRgba64(r, g, b, a);
        }
    }
    return cancel.load() ? QImage{} : (alpha && d.premultiplied ? q.convertToFormat(QImage::Format_RGBA64) : q);
}

PhotoMemoryLease::~PhotoMemoryLease() { release(); }
bool PhotoMemoryLease::acquire(const Cancel &cancel, qint64 timeoutMs) {
    release();
    QDeadlineTimer deadline(timeoutMs);
    std::unique_lock lock(leaseMutex);
    while (activeLeases >= maxConcurrent) {
        if (cancel.load() || deadline.hasExpired() || deadline.remainingTime() <= 0) return false;
        leaseCv.wait_for(lock, std::chrono::milliseconds(std::min<qint64>(deadline.remainingTime(), 50)));
    }
    if (cancel.load() || deadline.hasExpired()) return false;
    ++activeLeases; held = true; return true;
}
void PhotoMemoryLease::release() {
    if (!held) return;
    { std::lock_guard lock(leaseMutex); if (activeLeases > 0) --activeLeases; }
    held = false; leaseCv.notify_one();
}
} // namespace phoneshrink::image::detail
