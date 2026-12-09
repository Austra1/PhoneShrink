#include "image/preview.h"
#include "image/detail.h"
#include "image/photo.h"
#include "runtime/local_path.h"
#include <QColorSpace>
#include <QDir>
#include <QFileInfo>
#include <QSysInfo>
#include <cstdlib>
#include <memory>
#include <vector>

namespace phoneshrink::image::detail {
namespace {
// Compact helper: read PNG color space & ICC without redundant branches.
bool readPngColorProfile(png_structp d, png_infop info, StreamingBoxScaler &scaler, bool gray, bool iccpWarn) {
    png_byte pr = 0, tr = 0, mx = 0, fr = 0;
    const bool hasCicp = png_get_cICP(d, info, &pr, &tr, &mx, &fr) != 0;
    const bool hasHdr = png_get_valid(d, info, PNG_INFO_mDCV) != 0 || png_get_valid(d, info, PNG_INFO_cLLI) != 0;
    const auto model = gray ? QColorSpace::ColorModel::Gray : QColorSpace::ColorModel::Rgb;
    png_charp name = nullptr; int comp = 0; png_bytep icc = nullptr; png_uint_32 len = 0;
    const bool hasIcc = png_get_iCCP(d, info, &name, &comp, &icc, &len) != 0, iccIssue = hasIcc || iccpWarn;
    if (hasCicp) {
        if (scaler.setColorSpace(cicpColorSpace(pr, tr, mx, fr))) return hasHdr;
        if (hasIcc) scaler.setIccProfile(icc, qsizetype(len), model);
        return true;
    }
    if (hasIcc && scaler.setIccProfile(icc, qsizetype(len), model)) return hasHdr;
    if (png_get_valid(d, info, PNG_INFO_sRGB)) { scaler.setColorSpace(QColorSpace::SRgb); return iccIssue || hasHdr; }
    double g = 0, wx = 0, wy = 0, rx = 0, ry = 0, gx = 0, gy = 0, bx = 0, by = 0;
    const bool hg = png_get_gAMA(d, info, &g) && g > 0, hc = png_get_cHRM(d, info, &wx, &wy, &rx, &ry, &gx, &gy, &bx, &by);
    if (!hg && !hc) return iccIssue || hasHdr;
    using TF = QColorSpace::TransferFunction;
    const auto tf = !hg ? TF::SRgb : g == 1.0 ? TF::Linear : TF::Gamma;
    const float exp = hg ? float(1.0 / g) : 0.0f;
    if (hc && scaler.setColorSpace(gray ? QColorSpace(QPointF(wx, wy), tf, exp)
                                        : QColorSpace(QPointF(wx, wy), {rx, ry}, {gx, gy}, {bx, by}, tf, exp)))
        return iccIssue || hasHdr;
    if (hg && scaler.setColorSpace(QColorSpace(QColorSpace::Primaries::SRgb, tf, exp)))
        return iccIssue || hc || hasHdr;
    return true;
}
} // namespace

PreviewFrames streamJpegPreview(QByteArrayView mem, FILE *fp, QSize fit, QSize detailBox, const Cancel &cancel) {
    struct State {
        JpegDecompressor dec; StreamingBoxScaler scaler; CmykToSrgb cmyk; std::vector<uchar> rgbaRow;
        State(QSize f, QSize d) : scaler(f, d, d.isEmpty() ? 2048 : 1024) {}
    };
    auto st = std::make_unique<State>(fit, detailBox);
    if (setjmp(st->dec.err.recovery)) return {};
    st->dec.init(cancel);
    auto &d = st->dec.d;
    if (fp) jpeg_stdio_src(&d, fp);
    else jpeg_mem_src(&d, reinterpret_cast<const unsigned char *>(mem.data()), mem.size());
    jpeg_save_markers(&d, JPEG_APP0 + 1, 65535);
    jpeg_save_markers(&d, JPEG_APP0 + 2, 65535);
    if (jpeg_read_header(&d, TRUE) != JPEG_HEADER_OK || !withinImageLimit(d.image_width, d.image_height)) return {};

    bool colorLimited = false;
    const bool isCmyk = (d.jpeg_color_space == JCS_CMYK || d.jpeg_color_space == JCS_YCCK) && d.num_components == 4;
    JOCTET *icc = nullptr; unsigned int length = 0;
    if (jpeg_read_icc_profile(&d, &icc, &length)) {
        std::unique_ptr<JOCTET, decltype(&std::free)> prof(icc, std::free);
        if (isCmyk) {
            const bool adobe = d.saw_Adobe_marker && ((d.jpeg_color_space == JCS_YCCK && d.Adobe_transform == 2) ||
                                                      (d.jpeg_color_space == JCS_CMYK && d.Adobe_transform == 0));
            if (adobe && st->cmyk.open({reinterpret_cast<const char *>(prof.get()), qsizetype(length)}, true, true))
                st->scaler.setColorSpace(QColorSpace::SRgb);
            else colorLimited = true;
        } else {
            const auto model = d.num_components == 1 ? QColorSpace::ColorModel::Gray
                : d.num_components == 3 ? QColorSpace::ColorModel::Rgb : QColorSpace::ColorModel::Undefined;
            if (!st->scaler.setIccProfile(prof.get(), qsizetype(length), model)) colorLimited = true;
        }
    } else {
        if (isCmyk) colorLimited = true;
        for (auto *m = d.marker_list; m; m = m->next)
            if (m->marker == JPEG_APP0 + 2 &&
                QByteArrayView(reinterpret_cast<const char *>(m->data), m->data_length).startsWith(QByteArrayView("ICC_PROFILE\0", 12)))
                { colorLimited = true; break; }
    }

    int direction = 0;
    for (auto *m = d.marker_list; m; m = m->next) {
        if (m->marker != JPEG_APP0 + 1) continue;
        const QByteArrayView bytes(reinterpret_cast<const char *>(m->data), m->data_length);
        if (!bytes.startsWith(QByteArrayView("Exif\0\0", 6))) continue;
        int parsed = 0;
        if (exifOrientation(bytes.sliced(6), parsed) && parsed != 0) {
            if (direction != 0 && direction != parsed) return {};
            direction = parsed;
        }
    }

    d.out_color_space = isCmyk ? JCS_CMYK : JCS_EXT_RGBA;
    if (!jpeg_start_decompress(&d) || d.output_components != 4 ||
        !st->scaler.allocate(int(d.output_width), int(d.output_height))) return {};
    auto row = d.mem->alloc_sarray(reinterpret_cast<j_common_ptr>(&d), JPOOL_IMAGE, d.output_width * 4, 1);
    if (isCmyk) st->rgbaRow.resize(size_t(d.output_width) * 4);
    while (d.output_scanline < d.output_height && !cancel.load()) {
        const int y = int(d.output_scanline);
        if (jpeg_read_scanlines(&d, row, 1) != 1) return {};
        if (!isCmyk) st->scaler.takeRgba(*row, y);
        else {
            if (st->cmyk) st->cmyk.mapRow(*row, st->rgbaRow.data(), int(d.output_width));
            else naiveCmykToRgbRow(*row, st->rgbaRow.data(), int(d.output_width), d.saw_Adobe_marker != 0, true);
            st->scaler.takeRgba(st->rgbaRow.data(), y);
        }
    }
    if (cancel.load() || !jpeg_finish_decompress(&d)) return {};
    PreviewFrames out;
    if (!st->scaler.finish(direction, out.fit, out.detail)) return {};
    out.colorLimited = colorLimited && !out.fit.isNull();
    return out;
}

PreviewFrames streamPngPreview(QByteArrayView mem, FILE *fp, QSize fit, QSize detailBox, const Cancel &cancel) {
    struct State {
        PngReadSession png; StreamingBoxScaler scaler; QByteArray row;
        State(QSize f, QSize d) : scaler(f, d, d.isEmpty() ? 2048 : 1024) {}
    };
    auto st = std::make_unique<State>(fit, detailBox);
    if (!st->png.create(true) || setjmp(png_jmpbuf(st->png.d))) return {};
    auto *d = st->png.d; auto *info = st->png.info;
    if (fp) st->png.setFileInput(fp); else st->png.setMemoryInput(mem);
    st->png.configureLimits();
    png_read_info(d, info);

    const auto w = png_get_image_width(d, info), h = png_get_image_height(d, info);
    const auto color = png_get_color_type(d, info), depth = png_get_bit_depth(d, info);
    if (!withinImageLimit(w, h)) return {};
    const bool isGray = color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA;
    const bool colorLimited = readPngColorProfile(d, info, st->scaler, isGray, st->png.iccpWarning);
    const bool keep16 = depth == 16 && st->scaler.needsTransform();
    if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(d);
    if (color == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(d);
    const bool trns = png_get_valid(d, info, PNG_INFO_tRNS) != 0;
    if (trns) png_set_tRNS_to_alpha(d);
    if (depth == 16) {
        if (keep16) { if constexpr (QSysInfo::ByteOrder == QSysInfo::LittleEndian) png_set_swap(d); }
        else png_set_scale_16(d);
    }
    if (isGray) png_set_gray_to_rgb(d);
    if (!(color & PNG_COLOR_MASK_ALPHA) && !trns) png_set_filler(d, keep16 ? 0xffff : 0xff, PNG_FILLER_AFTER);
    const int passes = png_set_interlace_handling(d);
    png_read_update_info(d, info);
    const size_t pxBytes = keep16 ? 8 : 4;
    if (png_get_rowbytes(d, info) != size_t(w) * pxBytes || (passes != 1 && passes != 7) ||
        !st->scaler.allocate(int(w), int(h), keep16)) return {};
    st->row.fill('\0', qsizetype(size_t(w) * pxBytes));
    auto *raw = reinterpret_cast<png_bytep>(st->row.data());
    constexpr int xStart[]{0, 4, 0, 2, 0, 1, 0}, xStep[]{8, 8, 4, 4, 2, 2, 1};
    constexpr int yStart[]{0, 0, 4, 0, 2, 0, 1}, yStep[]{8, 8, 8, 4, 4, 2, 2};
    for (int p = 0; p < passes && !cancel.load(); ++p)
        for (int y = 0; y < int(h) && !cancel.load(); ++y) {
            png_read_row(d, raw, nullptr);
            if (passes == 1) st->scaler.takeRgba(raw, y);
            else if (y >= yStart[p] && (y - yStart[p]) % yStep[p] == 0) st->scaler.takeRgba(raw, y, xStart[p], xStep[p]);
        }
    if (cancel.load()) return {};
    png_read_end(d, info);
    int direction = 0;
    png_uint_32 len = 0; png_bytep bytes = nullptr;
    if (png_get_eXIf_1(d, info, &len, &bytes)) {
        int parsed = 0;
        if (exifOrientation({reinterpret_cast<char *>(bytes), qsizetype(len)}, parsed)) direction = parsed;
    }
    PreviewFrames out;
    if (!st->scaler.finish(direction, out.fit, out.detail)) return {};
    out.colorLimited = colorLimited && !out.fit.isNull();
    return out;
}
} // namespace phoneshrink::image::detail

namespace phoneshrink::image {
PreviewFrames readPreview(const QString &path, Format format, QSize fit, QSize detailBox, const Cancel &cancel) {
    const auto cleaned = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    const auto native = runtime::fileApiPath(cleaned);
    const auto size = QFileInfo(native).size();
    if (cancel.load() || size <= 0 || size > detail::maxFileBytes || fit.isEmpty() || detailBox.isEmpty()) return {};
    if (format != Format::Jpeg && format != Format::Png) {
        QByteArray data; qint64 bytes = 0;
        if (detail::readFile(cleaned, data, bytes, cancel) || cancel.load()) return {};
        return detail::photoPreviewFrames(data, fit, detailBox, cancel);
    }
    std::unique_ptr<FILE, decltype(&std::fclose)> file(
        _wfopen(reinterpret_cast<const wchar_t *>(native.utf16()), L"rb"), std::fclose);
    if (!file) return {};
    return format == Format::Jpeg ? detail::streamJpegPreview({}, file.get(), fit, detailBox, cancel)
                                  : detail::streamPngPreview({}, file.get(), fit, detailBox, cancel);
}
} // namespace phoneshrink::image
