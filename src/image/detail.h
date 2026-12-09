#pragma once

#include "image/image.h"
#include "image/photo.h"
#include "image/preview.h"
#include <QColorSpace>
#include <QColorTransform>
#include <QDeadlineTimer>
#include <QtEndian>
#include <csetjmp>
#include <cstddef>
#include <cstdio>
#include <vector>
#include <jpeglib.h>
#include <png.h>

namespace phoneshrink::image::detail {

inline constexpr qint64 maxFileBytes = 256 * 1024 * 1024, maxPixels = 200'000'000;
inline constexpr qint64 maxRasterBytes = 640 * 1024 * 1024, maxHeifBlockBytes = 640 * 1024 * 1024, maxHeifTotalBytes = 1024 * 1024 * 1024;
inline constexpr int maxSide = 32768, maxWebpSide = 16383;
inline constexpr qsizetype maxIccBytes = 8 * 1024 * 1024;

struct Issue {
    QString code, detail;
    bool skip = false;
    explicit operator bool() const { return !code.isEmpty(); }
};
inline Issue skipped(QString code, QString detail) { return {std::move(code), std::move(detail), true}; }
inline void passed(Report &r, QString id, QString detail) {
    r.checks.push_back({std::move(id), std::move(detail), true});
}
inline bool withinImageLimit(quint32 w, quint32 h) {
    return w > 0 && h > 0 && w <= maxSide && h <= maxSide && quint64(w) * h <= maxPixels;
}
inline bool withinWebpLimit(quint32 w, quint32 h) {
    return withinImageLimit(w, h) && w <= maxWebpSide && h <= maxWebpSide;
}
inline qint64 rasterByteCount(quint32 w, quint32 h, int bpp) {
    if (!withinImageLimit(w, h) || bpp <= 0 || bpp > 16) return -1;
    return qint64(quint64(w) * h * quint64(bpp));
}
inline bool withinRasterBudget(quint32 w, quint32 h, int bpp) {
    const auto bytes = rasterByteCount(w, h, bpp);
    return bytes > 0 && bytes <= maxRasterBytes;
}
inline quint16 be16(QByteArrayView v, qsizetype pos) { return qFromBigEndian<quint16>(v.data() + pos); }
inline quint32 be32(QByteArrayView v, qsizetype pos) { return qFromBigEndian<quint32>(v.data() + pos); }
inline quint32 le32(QByteArrayView v, qsizetype pos) { return qFromLittleEndian<quint32>(v.data() + pos); }

struct IccCheck { bool valid = false; ColorModel model = ColorModel::Unknown; };
IccCheck inspectIccProfile(QByteArrayView icc);
QByteArray srgbIccBytes();
QColorSpace cicpColorSpace(int primaries, int transfer, int matrix, int fullRange);
QImage orientImage(QImage img, int exif);

class CmykToSrgb {
public:
    CmykToSrgb() = default;
    ~CmykToSrgb();
    CmykToSrgb(const CmykToSrgb &) = delete;
    CmykToSrgb &operator=(const CmykToSrgb &) = delete;
    bool open(QByteArrayView cmykIcc, bool inverted, bool rgbaOut);
    void mapRow(const uchar *cmyk, uchar *out, int pixels) const;
    explicit operator bool() const { return transform != nullptr; }
private:
    void *context = nullptr, *transform = nullptr;
    bool rgba = false;
};
void naiveCmykToRgbRow(const uchar *cmyk, uchar *out, int pixels, bool inverted, bool rgbaOut);
bool convertImageToSrgb(QImage &img, QByteArrayView srcIcc, ColorModel srcModel, const Cancel &cancel);

struct JpegError { jpeg_error_mgr manager{}; std::jmp_buf recovery; char message[JMSG_LENGTH_MAX]{}; };
struct JpegProgress { jpeg_progress_mgr manager{}; const Cancel *cancel = nullptr; };
void jpegErrorExit(j_common_ptr ptr);
void jpegEmitMessage(j_common_ptr ptr, int level);
void jpegProgressMonitor(j_common_ptr ptr);

struct JpegDecompressor {
    jpeg_decompress_struct d{}; JpegError err; JpegProgress prog{}; bool created = false;
    ~JpegDecompressor() { if (created) jpeg_destroy_decompress(&d); }
    void init(const Cancel &cancel);
};
struct JpegCompressor {
    jpeg_compress_struct c{}; JpegError err; JpegProgress prog{}; bool created = false;
    ~JpegCompressor() { if (created) jpeg_destroy_compress(&c); }
    void init(const Cancel &cancel);
};
struct PngReadSession {
    png_structp d = nullptr; png_infop info = nullptr; QByteArrayView input;
    qsizetype offset = 0; bool iccpWarning = false; char error[256]{};
    ~PngReadSession() { png_destroy_read_struct(&d, &info, nullptr); }
    bool create(bool trackIccpWarn = false);
    void setMemoryInput(QByteArrayView bytes);
    void setFileInput(FILE *fp);
    void configureLimits();
};

struct BoxSpan { int bin, first, second; };
std::vector<BoxSpan> boxFootprint(int input, int output);

class StreamingBoxScaler {
public:
    StreamingBoxScaler(QSize fitBox, QSize detailBox = {}, int maxFitSide = 1024);
    bool setColorSpace(const QColorSpace &space);
    bool setIccProfile(const unsigned char *bytes, qsizetype size, QColorSpace::ColorModel expected);
    bool needsTransform() const { return hasColorSpace && !transform.isIdentity(); }
    bool allocate(int w, int h, bool wide16 = false);
    void takeRgba(const uchar *row, int y, int xStart = 0, int xStep = 1);
    bool finish(int orientation, QImage &outFit, QImage &outDetail);
private:
    struct Bin { quint64 r = 0, g = 0, b = 0, a = 0; };
    QSize fitBox_, detailBox_;
    int maxFitSide_ = 1024, rowW = 0, rowH = 0;
    QRect detailArea_;
    QImage fit_, detail_, converted_;
    QColorTransform transform;
    bool hasColorSpace = false, gray = false, highBit = false, failed = false;
    std::vector<Bin> bins;
    std::vector<BoxSpan> xSpan, ySpan;
};

QImage scale16BitBox(const QImage &pixels, QSize size, const Cancel &cancel, const QDeadlineTimer *deadline = nullptr);

struct HeifPlaneDescriptor {
    int expectedWidth = 0, expectedHeight = 0, planeWidth = 0, planeHeight = 0;
    int bitsPerChannel = 0, storageBitsPerPixel = 0;
    size_t stride = 0;
    const quint8 *data = nullptr;
    bool premultiplied = false;
};
QImage extractHeifPlane(const HeifPlaneDescriptor &, bool wide, bool alpha, const Cancel &);

class PhotoMemoryLease {
public:
    static constexpr int maxConcurrent = 2;
    PhotoMemoryLease() = default;
    ~PhotoMemoryLease();
    PhotoMemoryLease(const PhotoMemoryLease &) = delete;
    PhotoMemoryLease &operator=(const PhotoMemoryLease &) = delete;
    bool acquire(const Cancel &cancel, qint64 timeoutMs = 90000);
    void release();
    explicit operator bool() const { return held; }
private:
    bool held = false;
};

PreviewFrames streamJpegPreview(QByteArrayView mem, FILE *fp, QSize fit, QSize detailBox, const Cancel &cancel);
PreviewFrames streamPngPreview(QByteArrayView mem, FILE *fp, QSize fit, QSize detailBox, const Cancel &cancel);
PreviewFrames photoPreviewFrames(QByteArrayView bytes, QSize fitBox, QSize detailBox, const Cancel &cancel, PhotoInfo *infoOut = nullptr);
bool exifOrientation(QByteArrayView tiff, int &orientation);
QByteArray patchExifOrientation(QByteArrayView tiff, int newOrientation);
QByteArray appleLiveIdentifier(QByteArrayView tiff);
bool writeJpegMemory(const QImage &img, int quality, QByteArray &out, const QByteArray &icc,
                     const QByteArray &exifTiff, const Cancel &cancel, const QDeadlineTimer *deadline = nullptr);
Issue readFile(const QString &, QByteArray &, qint64 &bytes, const Cancel &);
Issue compressJpeg(QByteArrayView, const Plan &, const QString &candidate, Report &, const Cancel &, bool reserved);
Issue compressPhoto(QByteArrayView, const Plan &, const QString &, Report &, const Cancel &, bool reserved);
Issue compressPng(QByteArrayView, const Tools &, const QString &scratch, const QString &candidate,
                  Report &, const Cancel &, PhotoEffort effort, bool stripCapture = false);
}
