#include <libraw/libraw.h>
#include "image/photo.h"
#include "image/detail.h"
#include "runtime/local_path.h"
#include <QBuffer>
#include <QColorSpace>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QSysInfo>
#include <algorithm>
#include <array>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>
#include <libheif/heif.h>
#include <libheif/heif_sequences.h>
#include <tiffio.h>
#include <webp/decode.h>
#include <webp/demux.h>
#include <webp/encode.h>
#include <webp/mux.h>

namespace phoneshrink::image {
using namespace Qt::StringLiterals;
using namespace detail;
PhotoInfo structure(QByteArrayView);
namespace {

struct Raster {
    QImage pixels;
    int orientation = 1, depth = 8;
    QByteArray icc, exif;
    ColorModel colorModel = ColorModel::Rgb;
    bool downgraded = false;
};
using Rasters = QList<Raster>;

struct Budget {
    const Cancel &cancel;
    QDeadlineTimer time{90000};
    bool stop() const { return cancel.load() || time.hasExpired(); }
};

void add(PhotoInfo &i, QString p) { if (!i.properties.contains(p)) i.properties << std::move(p); }
void problem(PhotoInfo &i, QString p) {
    if (i.kind != PhotoKind::Browse) { i.kind = PhotoKind::Unknown; i.reason = std::move(p); }
}

bool readJpeg(QByteArrayView bytes, PhotoInfo &i, Rasters *out, bool preview, const Budget &budget, bool *colorLimited = nullptr) {
    struct State { JpegDecompressor dec; QByteArray icc, exif; CmykToSrgb cmyk; QImage raster; };
    auto st = std::make_unique<State>();
    if (setjmp(st->dec.err.recovery)) {
        if (!budget.stop() && i.reason.isEmpty()) problem(i, u"JPEG 无法完整解码，或解码出现数据告警"_s);
        return false;
    }
    st->dec.init(budget.cancel);
    auto &d = st->dec.d;
    jpeg_mem_src(&d, reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size());
    jpeg_save_markers(&d, JPEG_APP0 + 1, 65535);
    jpeg_save_markers(&d, JPEG_APP0 + 2, 65535);
    if (jpeg_read_header(&d, TRUE) != JPEG_HEADER_OK || !withinImageLimit(d.image_width, d.image_height) || d.data_precision != 8) {
        problem(i, u"JPEG 文件头无效或超出处理上限"_s);
        return false;
    }
    const int w = int(d.image_width), h = int(d.image_height);
    i.size = {w, h}; i.depth = 8;
    bool hasRawIcc = false;
    for (auto *m = d.marker_list; m; m = m->next) {
        const QByteArrayView pl(reinterpret_cast<const char *>(m->data), m->data_length);
        if (m->marker == JPEG_APP0 + 1 && pl.startsWith(QByteArrayView("Exif\0\0", 6)) && st->exif.isEmpty())
            st->exif = pl.sliced(6).toByteArray();
        else if (m->marker == JPEG_APP0 + 2 && pl.startsWith(QByteArrayView("ICC_PROFILE\0", 12)))
            hasRawIcc = true;
    }

    auto &icc = st->icc;
    bool corruptIcc = false;
    JOCTET *rawIcc = nullptr; unsigned int iccLen = 0;
    if (jpeg_read_icc_profile(&d, &rawIcc, &iccLen)) {
        std::unique_ptr<JOCTET, decltype(&std::free)> guard(rawIcc, std::free);
        if (iccLen <= quint32(maxIccBytes)) { icc = QByteArray(reinterpret_cast<const char *>(guard.get()), qsizetype(iccLen)); i.icc = true; }
        else corruptIcc = true;
    } else if (hasRawIcc) corruptIcc = true;
    const auto iccInfo = icc.isEmpty() ? IccCheck{} : inspectIccProfile(icc);
    if (!icc.isEmpty()) i.iccModel = iccInfo.model;

    bool cmykManaged = false, cmykFallback = false;
    if ((d.jpeg_color_space == JCS_GRAYSCALE && d.num_components == 1) ||
        ((d.jpeg_color_space == JCS_YCbCr || d.jpeg_color_space == JCS_RGB) && d.num_components == 3)) {
        const bool gray = d.jpeg_color_space == JCS_GRAYSCALE;
        i.colorModel = gray ? ColorModel::Gray : ColorModel::Rgb;
        i.rasterBytes = rasterByteCount(quint32(w), quint32(h), gray ? 1 : 3);
        if (corruptIcc || (!icc.isEmpty() && (!iccInfo.valid || iccInfo.model != i.colorModel))) {
            icc.clear(); i.icc = false; i.iccModel = ColorModel::Unknown;
            if (colorLimited) *colorLimited = true;
        }
    } else if ((d.jpeg_color_space == JCS_CMYK || d.jpeg_color_space == JCS_YCCK) && d.num_components == 4) {
        i.colorModel = ColorModel::Cmyk;
        i.rasterBytes = rasterByteCount(quint32(w), quint32(h), 3);
        const bool adobe = d.saw_Adobe_marker && ((d.jpeg_color_space == JCS_YCCK && d.Adobe_transform == 2) ||
                                                  (d.jpeg_color_space == JCS_CMYK && d.Adobe_transform == 0));
        if (adobe && !corruptIcc && !icc.isEmpty() && iccInfo.valid && iccInfo.model == ColorModel::Cmyk) {
            cmykManaged = true;
            add(i, u"CMYK 色彩管理转换为 sRGB（嵌入 sRGB ICC）"_s);
        } else {
            problem(i, !adobe ? u"CMYK JPEG 缺少 Adobe 色彩标记，无法可靠确定油墨极性"_s
                              : u"CMYK JPEG 缺少有效的 CMYK ICC 色彩配置，无法可靠转换为 RGB"_s);
            if (!preview) return false;
            cmykFallback = true;
            if (colorLimited) *colorLimited = true;
        }
    } else {
        problem(i, u"不支持的 JPEG 色彩空间或通道结构"_s);
        return false;
    }

    if (!out) return i.kind != PhotoKind::Unknown;
    if (budget.stop()) return false;
    if (i.colorModel == ColorModel::Cmyk) {
        if (cmykManaged && !st->cmyk.open(icc, true, false)) {
            if (!preview) { problem(i, u"CMYK ICC 色彩转换初始化失败"_s); return false; }
            cmykManaged = false; cmykFallback = true; if (colorLimited) *colorLimited = true;
        }
        d.out_color_space = JCS_CMYK;
        if (!jpeg_start_decompress(&d) || d.output_components != 4 || !withinRasterBudget(d.output_width, d.output_height, 3)) return false;
        auto rowBuf = d.mem->alloc_sarray(reinterpret_cast<j_common_ptr>(&d), JPOOL_IMAGE, d.output_width * 4, 1);
        st->raster = QImage(int(d.output_width), int(d.output_height), QImage::Format_RGB888);
        if (st->raster.isNull()) return false;
        while (d.output_scanline < d.output_height && !budget.stop()) {
            const int y = int(d.output_scanline);
            if (jpeg_read_scanlines(&d, rowBuf, 1) != 1) return false;
            if (cmykManaged) st->cmyk.mapRow(*rowBuf, st->raster.scanLine(y), int(d.output_width));
            else if (cmykFallback) naiveCmykToRgbRow(*rowBuf, st->raster.scanLine(y), int(d.output_width), d.saw_Adobe_marker != 0, false);
            else return false;
        }
        if (budget.stop() || !jpeg_finish_decompress(&d)) return false;
        QByteArray outIcc = cmykManaged ? srgbIccBytes() : QByteArray{};
        if (cmykManaged) st->raster.setColorSpace(QColorSpace::SRgb);
        *out << Raster{std::move(st->raster), i.orientation, 8, std::move(outIcc), std::move(st->exif), ColorModel::Rgb};
        return true;
    }
    const bool gray = i.colorModel == ColorModel::Gray;
    d.out_color_space = gray ? JCS_GRAYSCALE : JCS_RGB;
    if (!jpeg_start_decompress(&d) || !withinRasterBudget(d.output_width, d.output_height, gray ? 1 : 3)) return false;
    st->raster = QImage(int(d.output_width), int(d.output_height), gray ? QImage::Format_Grayscale8 : QImage::Format_RGB888);
    if (st->raster.isNull()) return false;
    while (d.output_scanline < d.output_height && !budget.stop()) {
        uchar *line = st->raster.scanLine(int(d.output_scanline));
        if (jpeg_read_scanlines(&d, &line, 1) != 1) return false;
    }
    if (budget.stop() || !jpeg_finish_decompress(&d)) return false;
    if (!icc.isEmpty()) if (const auto cs = QColorSpace::fromIccProfile(icc); cs.isValid()) st->raster.setColorSpace(cs);
    *out << Raster{std::move(st->raster), i.orientation, 8, std::move(icc), std::move(st->exif), i.colorModel};
    return true;
}

bool readPng(QByteArrayView bytes, PhotoInfo &i, Rasters *out, bool preview, const Budget &budget, bool *colorLimited = nullptr) {
    struct State { PngReadSession png; QByteArray icc, exif; QColorSpace cs; QImage raster; };
    auto st = std::make_unique<State>();
    if (!st->png.create(false)) return false;
    auto *d = st->png.d; auto *info = st->png.info;
    if (setjmp(png_jmpbuf(d))) {
        if (!budget.stop() && i.reason.isEmpty()) problem(i, u"PNG 无法完整解码，或数据块校验失败"_s);
        return false;
    }
    st->png.setMemoryInput(bytes); st->png.configureLimits();
    png_read_info(d, info);

    const auto w = png_get_image_width(d, info), h = png_get_image_height(d, info);
    const auto ct = png_get_color_type(d, info), bd = png_get_bit_depth(d, info);
    const bool trns = png_get_valid(d, info, PNG_INFO_tRNS) != 0;
    if (!withinImageLimit(w, h)) { problem(i, u"PNG 尺寸超出本地处理上限"_s); return false; }
    const bool isGray = ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA;
    const bool alpha = ((ct & PNG_COLOR_MASK_ALPHA) != 0) || trns, wide16 = bd == 16;
    const int bpp = isGray && !alpha ? (wide16 ? 2 : 1) : alpha ? (wide16 ? 8 : 4) : (wide16 ? 8 : 3);
    i.size = {int(w), int(h)}; i.colorModel = isGray ? ColorModel::Gray : ColorModel::Rgb;
    i.alpha = alpha; i.depth = bd; i.rasterBytes = rasterByteCount(w, h, bpp);
    if (!withinRasterBudget(w, h, bpp) && !preview) {
        problem(i, u"PNG 像素内存超出本地 %1 MiB 限制"_s.arg(maxRasterBytes / (1024 * 1024)));
        return false;
    }
    png_uint_32 exLen = 0; png_bytep exData = nullptr;
    if (png_get_eXIf_1(d, info, &exLen, &exData) && exData && exLen > 0 && exLen <= quint32(maxIccBytes))
        st->exif = QByteArray(reinterpret_cast<const char *>(exData), qsizetype(exLen));

    bool grayAlphaManaged = false, hasCicp = false;
    if (!i.hdr) {
        png_byte pr = 0, tr = 0, mx = 0, fr = 0;
        if (png_get_cICP(d, info, &pr, &tr, &mx, &fr)) {
            hasCicp = true;
            i.icc = false;
            if (!isGray || alpha) {
                st->cs = cicpColorSpace(pr, tr, mx, fr);
                if (!st->cs.isValid() && colorLimited) *colorLimited = true;
            } else if (colorLimited) {
                *colorLimited = true;
            }
        }
    }
    if (!hasCicp) {
        png_charp name = nullptr; int comp = 0; png_bytep prof = nullptr; png_uint_32 len = 0;
        if (png_get_iCCP(d, info, &name, &comp, &prof, &len) && prof && len > 0 && len <= quint32(maxIccBytes)) {
            st->icc = QByteArray(reinterpret_cast<const char *>(prof), qsizetype(len));
            const auto chk = inspectIccProfile(st->icc);
            if (chk.valid && chk.model == i.colorModel) {
                i.icc = true; i.iccModel = chk.model; st->cs = QColorSpace::fromIccProfile(st->icc);
                if (isGray && alpha) { grayAlphaManaged = true; add(i, u"灰度透明图色彩管理转换为 sRGB（嵌入 sRGB ICC）"_s); }
            } else {
                st->icc.clear(); i.icc = false; i.iccModel = ColorModel::Unknown;
                if (colorLimited) *colorLimited = true;
            }
        } else if (i.icc) { i.icc = false; if (colorLimited) *colorLimited = true; }
    }
    if (!hasCicp && st->icc.isEmpty() && !i.hdr) {
        if (png_get_valid(d, info, PNG_INFO_sRGB) && (!isGray || alpha)) {
            st->cs = QColorSpace::SRgb;
        } else {
            double gama = 0, wx = 0, wy = 0, rx = 0, ry = 0, gx = 0, gy = 0, bx = 0, by = 0;
            const bool hg = png_get_gAMA(d, info, &gama) && gama > 0;
            const bool hc = (!isGray || alpha) && png_get_cHRM(d, info, &wx, &wy, &rx, &ry, &gx, &gy, &bx, &by);
            if (hg || hc) {
                using TF = QColorSpace::TransferFunction;
                const auto tf = !hg ? TF::SRgb : gama == 1.0 ? TF::Linear : TF::Gamma;
                const float exp = hg ? float(1.0 / gama) : 0.0f;
                if (isGray && !alpha) {
                    if (hg) st->cs = QColorSpace(QPointF(0.3127, 0.3290), tf, exp);
                } else {
                    if (hc) st->cs = QColorSpace(QPointF(wx, wy), {rx, ry}, {gx, gy}, {bx, by}, tf, exp);
                    if (!st->cs.isValid() && hg) st->cs = QColorSpace(QColorSpace::Primaries::SRgb, tf, exp);
                }
            }
        }
    }

    if (!out) return i.kind != PhotoKind::Unknown;
    if (budget.stop()) return false;
    if (ct == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(d);
    if (ct == PNG_COLOR_TYPE_GRAY && bd < 8) png_set_expand_gray_1_2_4_to_8(d);
    if (trns) png_set_tRNS_to_alpha(d);
    if (isGray && alpha) png_set_gray_to_rgb(d);
    if (wide16) {
        if constexpr (QSysInfo::ByteOrder == QSysInfo::LittleEndian) png_set_swap(d);
        if (!isGray && !alpha) png_set_filler(d, 0xffff, PNG_FILLER_AFTER);
    }
    const int passes = png_set_interlace_handling(d);
    png_read_update_info(d, info);
    if (png_get_rowbytes(d, info) != size_t(w) * size_t(bpp)) return false;
    const auto fmt = isGray && !alpha ? (wide16 ? QImage::Format_Grayscale16 : QImage::Format_Grayscale8)
                   : alpha ? (wide16 ? QImage::Format_RGBA64 : QImage::Format_RGBA8888)
                           : (wide16 ? QImage::Format_RGBX64 : QImage::Format_RGB888);
    st->raster = QImage(int(w), int(h), fmt);
    if (st->raster.isNull()) return false;
    for (int p = 0; p < passes && !budget.stop(); ++p)
        for (int y = 0; y < int(h) && !budget.stop(); ++y) png_read_row(d, st->raster.scanLine(y), nullptr);
    if (budget.stop()) return false;
    png_read_end(d, info);
    if (st->exif.isEmpty()) {
        png_uint_32 tailExLen = 0; png_bytep tailExData = nullptr;
        if (png_get_eXIf_1(d, info, &tailExLen, &tailExData) && tailExData && tailExLen > 0 && tailExLen <= quint32(maxIccBytes))
            st->exif = QByteArray(reinterpret_cast<const char *>(tailExData), qsizetype(tailExLen));
    }
    ColorModel outModel = isGray && !alpha ? ColorModel::Gray : ColorModel::Rgb;
    if (grayAlphaManaged) {
        if (!convertImageToSrgb(st->raster, st->icc, ColorModel::Gray, budget.cancel)) return false;
        st->icc = srgbIccBytes(); outModel = ColorModel::Rgb;
    } else if (st->cs.isValid()) st->raster.setColorSpace(st->cs);
    *out << Raster{std::move(st->raster), i.orientation, wide16 ? 16 : 8, std::move(st->icc), std::move(st->exif), outModel};
    return true;
}

QImage decodeHeifImg(heif_image *img, bool wide, bool alpha, const Cancel &cancel) {
    size_t stride = 0;
    const auto *src = heif_image_get_plane_readonly2(img, heif_channel_interleaved, &stride);
    return extractHeifPlane({0, 0, heif_image_get_width(img, heif_channel_interleaved),
        heif_image_get_height(img, heif_channel_interleaved), heif_image_get_bits_per_pixel_range(img, heif_channel_interleaved),
        heif_image_get_bits_per_pixel(img, heif_channel_interleaved), stride, src,
        alpha && heif_image_is_premultiplied_alpha(img) != 0}, wide, alpha, cancel);
}

void configureHeifDecoding(heif_decoding_options *dec, bool preview, const Budget &budget) {
    dec->strict_decoding = 0;
    dec->convert_hdr_to_8bit = preview ? 1 : 0;
    dec->progress_user_data = const_cast<Budget *>(&budget);
    if (dec->version >= 6) {
        dec->cancel_decoding = [](void *p) -> int {
            return static_cast<const Budget *>(p)->stop() ? 1 : 0;
        };
    }
    if (dec->version >= 10) dec->output_image_nclx_profile_passthrough = 1;
}

bool heif(QByteArrayView v, PhotoInfo &i, Rasters *out, bool preview, const Budget &budget, bool *colorLimited = nullptr) {
    const std::unique_ptr<heif_context, decltype(&heif_context_free)> ctx(heif_context_alloc(), heif_context_free);
    if (!ctx) return false;
    auto *lim = heif_context_get_security_limits(ctx.get());
    lim->max_image_size_pixels = maxPixels; lim->max_memory_block_size = maxHeifBlockBytes;
    lim->max_total_memory = maxHeifTotalBytes; lim->max_items = 4096; lim->max_children_per_box = 4096; lim->max_sequence_frames = 512;
    heif_context_set_max_decoding_threads(ctx.get(), 4);
    if (const auto rd = heif_context_read_from_memory_without_copy(ctx.get(), v.data(), v.size(), nullptr); rd.code != heif_error_Ok) {
        problem(i, u"无法读取 HEIF／AVIF 图像目录：%1"_s.arg(QString::fromUtf8(rd.message)));
        return false;
    }
    if (heif_context_has_sequence(ctx.get())) { i.kind = PhotoKind::Browse; i.reason = u"HEIF／AVIF 含播放轨道或序列，只可浏览"_s; }
    i.pages = heif_context_get_number_of_top_level_images(ctx.get());
    if (i.kind == PhotoKind::Still && i.pages > 1) { i.kind = PhotoKind::Collection; i.reason = u"静态图像集合（%1 张）"_s.arg(i.pages); }

    heif_image_handle *handle = nullptr;
    if (heif_context_get_primary_image_handle(ctx.get(), &handle).code != heif_error_Ok) {
        if (i.kind != PhotoKind::Browse) return false;
        if (!out) return true;
        if (!preview || budget.stop()) return false;
        const std::unique_ptr<heif_track, decltype(&heif_track_release)> tr(heif_context_get_track(ctx.get(), 0), heif_track_release);
        uint16_t w = 0, hgt = 0;
        if (!tr || heif_track_get_image_resolution(tr.get(), &w, &hgt).code != heif_error_Ok || !withinImageLimit(w, hgt)) return false;
        std::unique_ptr<heif_decoding_options, decltype(&heif_decoding_options_free)> dec(heif_decoding_options_alloc(), heif_decoding_options_free);
        if (!dec) return false;
        configureHeifDecoding(dec.get(), true, budget);
        heif_image *frame = nullptr;
        if (heif_track_decode_next_image(tr.get(), &frame, heif_colorspace_RGB, heif_chroma_interleaved_RGB, dec.get()).code != heif_error_Ok || !frame)
            return false;
        const std::unique_ptr<heif_image, decltype(&heif_image_release)> imgGuard(frame, heif_image_release);
        QImage q = decodeHeifImg(frame, false, false, budget.cancel);
        if (q.isNull() || budget.stop()) return false;
        i.size = q.size(); i.colorModel = ColorModel::Rgb; i.depth = 8;
        i.rasterBytes = rasterByteCount(quint32(q.width()), quint32(q.height()), 3);
        *out << Raster{std::move(q), 1, 8, {}, {}, ColorModel::Rgb};
        return true;
    }

    const std::unique_ptr<heif_image_handle, decltype(&heif_image_handle_release)> h(handle, heif_image_handle_release);
    i.size = {heif_image_handle_get_width(handle), heif_image_handle_get_height(handle)};
    i.depth = heif_image_handle_get_luma_bits_per_pixel(handle);
    if (!withinImageLimit(quint32(i.size.width()), quint32(i.size.height())) || i.depth <= 0 || i.depth > 16) return false;
    i.alpha = heif_image_handle_has_alpha_channel(handle) != 0; i.colorModel = ColorModel::Rgb;
    i.rasterBytes = rasterByteCount(quint32(i.size.width()), quint32(i.size.height()), i.depth > 8 ? 8 : (i.alpha ? 4 : 3));
    const auto iccLen = heif_image_handle_get_raw_color_profile_size(handle);
    i.icc = iccLen != 0 && iccLen <= size_t(maxIccBytes);
    if (heif_image_handle_get_number_of_depth_images(handle)) add(i, u"深度图"_s);
    if (heif_image_handle_get_number_of_thumbnails(handle)) add(i, u"内嵌缩略图"_s);
    {
        constexpr int auxFilter = LIBHEIF_AUX_IMAGE_FILTER_OMIT_ALPHA | LIBHEIF_AUX_IMAGE_FILTER_OMIT_DEPTH;
        const int nAux = heif_image_handle_get_number_of_auxiliary_images(handle, auxFilter);
        if (nAux > 0) {
            QList<heif_item_id> auxIds(nAux);
            const int got = heif_image_handle_get_list_of_auxiliary_image_IDs(handle, auxFilter, auxIds.data(), nAux);
            for (int idx = 0; idx < got; ++idx) {
                heif_image_handle *auxH = nullptr;
                if (heif_image_handle_get_auxiliary_image_handle(handle, auxIds[idx], &auxH).code != heif_error_Ok || !auxH) continue;
                const std::unique_ptr<heif_image_handle, decltype(&heif_image_handle_release)> auxGuard(auxH, heif_image_handle_release);
                const char *auxType = nullptr;
                if (heif_image_handle_get_auxiliary_type(auxH, &auxType).code == heif_error_Ok && auxType) {
                    const QByteArray typeStr = QByteArray(auxType).toLower();
                    heif_image_handle_release_auxiliary_type(auxH, &auxType);
                    if (typeStr.contains("hdrgainmap") || typeStr.contains("gainmap") || typeStr.contains("21496"))
                        add(i, u"HDR 增益图"_s);
                }
            }
        }
    }

    QByteArray exif;
    const int nMeta = heif_image_handle_get_number_of_metadata_blocks(handle, nullptr);
    QList<heif_item_id> ids(nMeta);
    if (nMeta > 0 && heif_image_handle_get_list_of_metadata_block_IDs(handle, nullptr, ids.data(), nMeta) == nMeta) {
        for (const auto id : ids) {
            const QByteArray type(heif_image_handle_get_metadata_type(handle, id));
            if (type == "Exif") {
                const auto sz = heif_image_handle_get_metadata_size(handle, id);
                QByteArray blk(qsizetype(std::min<size_t>(sz, size_t(maxIccBytes))), Qt::Uninitialized);
                if (sz >= 4 && sz <= size_t(maxIccBytes) && heif_image_handle_get_metadata(handle, id, blk.data()).code == heif_error_Ok) {
                    const auto off = 4 + quint64(be32(blk, 0));
                    if (off < sz) {
                        auto tiffPl = QByteArrayView(blk).sliced(qsizetype(off));
                        if (tiffPl.startsWith(QByteArrayView("Exif\0\0", 6))) tiffPl = tiffPl.sliced(6);
                        if (tiffPl.size() >= 8 && (tiffPl.startsWith("II") || tiffPl.startsWith("MM"))) {
                            if (exif.isEmpty()) exif = tiffPl.toByteArray();
                            if (const auto live = appleLiveIdentifier(tiffPl); !live.isEmpty()) {
                                i.liveIdentifier = live; i.kind = PhotoKind::Browse;
                                i.reason = u"EXIF 声明了 Apple Live Photo 内容标识；保护照片组件，只可浏览"_s;
                            }
                        }
                    }
                }
                add(i, u"EXIF（含拍摄信息、定位及可能的缩略图）"_s);
            } else if (type == "mime") add(i, u"XMP 或其他 MIME 元数据"_s);
        }
    }

    QColorSpace color;
    bool hasContainerNclx = false;
    heif_color_profile_nclx *nclx = nullptr;
    if (heif_image_handle_get_nclx_color_profile(handle, &nclx).code == heif_error_Ok && nclx) {
        const std::unique_ptr<heif_color_profile_nclx, decltype(&heif_nclx_color_profile_free)> p(nclx, heif_nclx_color_profile_free);
        hasContainerNclx = (nclx->color_primaries != 2 || nclx->transfer_characteristics != 2);
        i.hdr = nclx->transfer_characteristics == 16 || nclx->transfer_characteristics == 18;
        if (!i.icc && !i.hdr) {
            color = cicpColorSpace(nclx->color_primaries == 2 ? 1 : nclx->color_primaries,
                                   nclx->transfer_characteristics == 2 ? 13 : nclx->transfer_characteristics, 0, 1);
            if (!color.isValid()) { color = QColorSpace::SRgb; if (colorLimited) *colorLimited = true; }
        }
    }
    if (i.hdr) { i.reason = u"HDR（PQ／HLG）只预览；尚无已验证的 HDR 转 SDR 路线"_s; if (colorLimited) *colorLimited = true; }
    QByteArray icc;
    if (i.icc) {
        icc.resizeForOverwrite(qsizetype(iccLen));
        if (heif_image_handle_get_raw_color_profile(handle, icc.data()).code == heif_error_Ok) {
            const auto chk = inspectIccProfile(icc);
            color = QColorSpace::fromIccProfile(icc);
            if (chk.valid && chk.model == ColorModel::Rgb && color.isValid()) i.iccModel = ColorModel::Rgb;
            else { icc.clear(); color = {}; i.icc = false; if (colorLimited) *colorLimited = true; }
        } else { icc.clear(); i.icc = false; }
    }
    if (!i.icc && !hasContainerNclx && !i.hdr && i.kind == PhotoKind::Still && !budget.stop() &&
        withinRasterBudget(quint32(i.size.width()), quint32(i.size.height()), (i.depth > 8 && !preview) ? 8 : (i.alpha ? 4 : 3))) {
        std::unique_ptr<heif_decoding_options, decltype(&heif_decoding_options_free)> probeDec(heif_decoding_options_alloc(), heif_decoding_options_free);
        if (probeDec) {
            configureHeifDecoding(probeDec.get(), !out || preview, budget);
            probeDec->ignore_transformations = 1;
            heif_image *probeImg = nullptr;
            if (heif_decode_image(handle, &probeImg, heif_colorspace_undefined, heif_chroma_undefined, probeDec.get()).code == heif_error_Ok && probeImg) {
                const std::unique_ptr<heif_image, decltype(&heif_image_release)> probeGuard(probeImg, heif_image_release);
                heif_color_profile_nclx *decodedNclx = nullptr;
                if (heif_image_get_nclx_color_profile(probeImg, &decodedNclx).code == heif_error_Ok && decodedNclx) {
                    const std::unique_ptr<heif_color_profile_nclx, decltype(&heif_nclx_color_profile_free)> dp(decodedNclx, heif_nclx_color_profile_free);
                    if (decodedNclx->transfer_characteristics == 16 || decodedNclx->transfer_characteristics == 18) {
                        i.hdr = true;
                        i.reason = u"HDR（PQ／HLG）只预览；尚无已验证的 HDR 转 SDR 路线"_s;
                        if (colorLimited) *colorLimited = true;
                    } else if (decodedNclx->color_primaries != 2 || decodedNclx->transfer_characteristics != 2) {
                        color = cicpColorSpace(decodedNclx->color_primaries == 2 ? 1 : decodedNclx->color_primaries,
                                               decodedNclx->transfer_characteristics == 2 ? 13 : decodedNclx->transfer_characteristics, 0, 1);
                        if (!color.isValid()) { color = QColorSpace::SRgb; if (colorLimited) *colorLimited = true; }
                    }
                }
            }
        }
    }
    if (!out) return i.kind != PhotoKind::Unknown;
    if (budget.stop() || (!preview && (i.kind != PhotoKind::Still || i.hdr))) return false;
    std::unique_ptr<heif_decoding_options, decltype(&heif_decoding_options_free)> dec(heif_decoding_options_alloc(), heif_decoding_options_free);
    if (!dec) return false;
    const bool wide = i.depth > 8 && !preview;
    const int decodeBpp = wide ? 8 : (i.alpha ? 4 : 3);
    if (!withinRasterBudget(quint32(i.size.width()), quint32(i.size.height()), decodeBpp)) {
        problem(i, u"HEIF／AVIF 像素内存超出本地 %1 MiB 限制"_s.arg(maxRasterBytes / (1024 * 1024)));
        return false;
    }
    configureHeifDecoding(dec.get(), preview, budget);
    heif_image *img = nullptr;
    const auto chroma = wide ? (i.alpha ? heif_chroma_interleaved_RRGGBBAA_LE : heif_chroma_interleaved_RRGGBB_LE)
                             : (i.alpha ? heif_chroma_interleaved_RGBA : heif_chroma_interleaved_RGB);
    const auto decErr = heif_decode_image(handle, &img, heif_colorspace_RGB, chroma, dec.get());
    if (decErr.code != heif_error_Ok || !img) {
        problem(i, u"无法解码 HEIF／AVIF 像素：%1"_s.arg(decErr.message ? QString::fromUtf8(decErr.message) : u"解码失败"_s));
        return false;
    }
    const std::unique_ptr<heif_image, decltype(&heif_image_release)> decoded(img, heif_image_release);
    if (!i.icc && !hasContainerNclx && !i.hdr && !color.isValid()) {
        heif_color_profile_nclx *decodedNclx = nullptr;
        if (heif_image_get_nclx_color_profile(img, &decodedNclx).code == heif_error_Ok && decodedNclx) {
            const std::unique_ptr<heif_color_profile_nclx, decltype(&heif_nclx_color_profile_free)> dp(decodedNclx, heif_nclx_color_profile_free);
            if (decodedNclx->transfer_characteristics == 16 || decodedNclx->transfer_characteristics == 18) {
                i.hdr = true;
                i.reason = u"HDR（PQ／HLG）只预览；尚无已验证的 HDR 转 SDR 路线"_s;
                if (colorLimited) *colorLimited = true;
                if (!preview) return false;
            } else if (decodedNclx->color_primaries != 2 || decodedNclx->transfer_characteristics != 2) {
                color = cicpColorSpace(decodedNclx->color_primaries == 2 ? 1 : decodedNclx->color_primaries,
                                       decodedNclx->transfer_characteristics == 2 ? 13 : decodedNclx->transfer_characteristics, 0, 1);
                if (!color.isValid()) { color = QColorSpace::SRgb; if (colorLimited) *colorLimited = true; }
            }
        }
    }
    QImage q = decodeHeifImg(img, wide, i.alpha, budget.cancel);
    if (q.isNull() || budget.stop()) return false;
    i.size = q.size();
    i.rasterBytes = rasterByteCount(quint32(q.width()), quint32(q.height()), decodeBpp);
    if (color.isValid()) q.setColorSpace(color);
    *out << Raster{std::move(q), 1, wide ? 16 : 8, std::move(icc), std::move(exif), ColorModel::Rgb};
    return !budget.stop();
}

bool raw(QByteArrayView v, PhotoInfo &i, Rasters *out, bool preview, const Budget &budget) {
    LibRaw lr;
    lr.imgdata.rawparams.max_raw_memory_mb = 1024;
    lr.imgdata.params.output_bps = preview ? 8 : 16; lr.imgdata.params.user_flip = 0; lr.imgdata.params.output_color = 1;
    lr.imgdata.params.gamm[0] = 1.0 / 2.4; lr.imgdata.params.gamm[1] = 12.92;
    lr.imgdata.params.use_camera_wb = 1; lr.imgdata.params.no_auto_bright = 1;
    lr.set_progress_handler([](void *p, LibRaw_progress, int, int) { return static_cast<const Budget *>(p)->stop() ? 1 : 0; },
                            const_cast<Budget *>(&budget));
    const auto fail = [&](int code, QString step) {
        problem(i, u"RAW %1失败：%2"_s.arg(step, QString::fromLatin1(libraw_strerror(code))));
        return false;
    };
    if (const int c = lr.open_buffer(v.data(), v.size()); c != LIBRAW_SUCCESS)
        return i.format == Format::Unknown ? false : fail(c, u"读取目录"_s);
    const auto &s = lr.imgdata.sizes;
    if (!withinImageLimit(s.raw_width, s.raw_height) || !withinImageLimit(s.width, s.height)) {
        problem(i, u"RAW 传感器尺寸超过处理上限"_s); return false;
    }
    i.kind = PhotoKind::Raw; i.format = Format::Raw; i.size = {s.width, s.height}; i.pages = 1; i.depth = 16;
    i.colorModel = ColorModel::Rgb; i.rasterBytes = rasterByteCount(s.width, s.height, 8);
    static constexpr std::array<int, 8> flipToExif{1, 2, 4, 3, 5, 8, 6, 7};
    i.orientation = (s.flip >= 0 && s.flip < 8) ? flipToExif[size_t(s.flip)] : 1;
    i.properties = {u"传感器数据和相机专用元数据（只保留在 RAW 原件）"_s};
    if (!out) return true;
    if (budget.stop()) return fail(LIBRAW_CANCELLED_BY_CALLBACK, u"处理"_s);

    const bool largeRaw = quint64(s.width) * s.height > 4'000'000ULL || s.width > 2048 || s.height > 2048 ||
                          !withinRasterBudget(s.width, s.height, 3);
    if (preview && largeRaw) {
        if (lr.unpack_thumb() == LIBRAW_SUCCESS) {
            int terr = LIBRAW_SUCCESS;
            const auto thumb = std::unique_ptr<libraw_processed_image_t, decltype(&LibRaw::dcraw_clear_mem)>(
                lr.dcraw_make_mem_thumb(&terr), LibRaw::dcraw_clear_mem);
            if (thumb && terr == LIBRAW_SUCCESS && thumb->data_size > 0 && thumb->data_size <= quint64(maxFileBytes)) {
                if (thumb->type == LIBRAW_IMAGE_JPEG) {
                    const QByteArrayView jpg(reinterpret_cast<const char *>(thumb->data), qsizetype(thumb->data_size));
                    const PhotoInfo ti = structure(jpg);
                    const auto fr = streamJpegPreview(jpg, nullptr, {2048, 2048}, {}, budget.cancel);
                    if (!fr.fit.isNull() && !budget.stop()) {
                        const int ori = ti.orientation > 1 ? 1 : i.orientation;
                        *out << Raster{fr.fit, ori, 8, {}, {}, ColorModel::Rgb};
                        return true;
                    }
                } else if (thumb->type == LIBRAW_IMAGE_BITMAP && thumb->colors == 3 && thumb->bits == 8 &&
                           withinImageLimit(thumb->width, thumb->height) &&
                           withinRasterBudget(thumb->width, thumb->height, 3) &&
                           thumb->data_size == quint64(thumb->width) * thumb->height * 3) {
                    QImage q(thumb->width, thumb->height, QImage::Format_RGB888);
                    if (!q.isNull()) {
                        for (int y = 0; y < q.height(); ++y)
                            std::memcpy(q.scanLine(y), thumb->data + size_t(y) * size_t(q.width()) * 3, size_t(q.width()) * 3);
                        q.setColorSpace(QColorSpace::SRgb);
                        *out << Raster{std::move(q), i.orientation, 8, {}, {}, ColorModel::Rgb};
                        return !budget.stop();
                    }
                }
            }
        }
        lr.imgdata.params.half_size = 1;
    }

    const quint32 estW = lr.imgdata.params.half_size ? qMax<quint32>(1u, (s.width + 1u) / 2u) : s.width;
    const quint32 estH = lr.imgdata.params.half_size ? qMax<quint32>(1u, (s.height + 1u) / 2u) : s.height;
    if (!withinRasterBudget(estW, estH, preview ? 3 : 8)) {
        problem(i, u"RAW 像素内存超出本地 %1 MiB 限制"_s.arg(maxRasterBytes / (1024 * 1024)));
        return false;
    }
    if (const int c = lr.unpack(); c != LIBRAW_SUCCESS) return fail(c, u"解码传感器像素"_s);
    if (const int c = lr.dcraw_process(); c != LIBRAW_SUCCESS) return fail(c, u"显影"_s);
    int err = LIBRAW_SUCCESS;
    const auto img = std::unique_ptr<libraw_processed_image_t, decltype(&LibRaw::dcraw_clear_mem)>(
        lr.dcraw_make_mem_image(&err), LibRaw::dcraw_clear_mem);
    const int expectedBits = preview ? 8 : 16;
    const quint64 pxBytes = preview ? 3ULL : 6ULL;
    if (!img || err != LIBRAW_SUCCESS || img->type != LIBRAW_IMAGE_BITMAP || img->colors != 3 || img->bits != expectedBits ||
        !withinImageLimit(img->width, img->height) ||
        !withinRasterBudget(img->width, img->height, preview ? 3 : 8) ||
        img->data_size != quint64(img->width) * img->height * pxBytes)
        return fail(err, u"显影输出"_s);
    if (preview) {
        QImage q(img->width, img->height, QImage::Format_RGB888);
        if (q.isNull()) return false;
        for (int y = 0; y < q.height() && !budget.stop(); ++y)
            std::memcpy(q.scanLine(y), img->data + size_t(y) * size_t(q.width()) * 3, size_t(q.width()) * 3);
        q.setColorSpace(QColorSpace::SRgb);
        *out << Raster{std::move(q), i.orientation, 8, {}, {}, ColorModel::Rgb};
        return !budget.stop();
    }
    QImage q(img->width, img->height, QImage::Format_RGBX64);
    if (q.isNull()) return false;
    for (int y = 0; y < q.height() && !budget.stop(); ++y) {
        const auto *p = reinterpret_cast<const quint16 *>(img->data) + size_t(y) * size_t(q.width()) * 3;
        auto *d = reinterpret_cast<QRgba64 *>(q.scanLine(y));
        for (int x = 0; x < q.width(); ++x) d[x] = QRgba64::fromRgba64(p[x * 3], p[x * 3 + 1], p[x * 3 + 2], 65535);
    }
    q.setColorSpace(QColorSpace::SRgb); *out << Raster{std::move(q), i.orientation, 16, {}, {}, ColorModel::Rgb};
    return !budget.stop();
}

struct TiffIo { QByteArrayView input; QByteArray *output = nullptr; quint64 offset = 0; bool bad = false; };
tmsize_t readTiff(thandle_t ptr, void *dst, tmsize_t size) {
    auto &s = *static_cast<TiffIo *>(ptr); const auto from = s.output ? QByteArrayView(*s.output) : s.input;
    if (size < 0 || s.offset >= quint64(from.size())) return 0;
    size = qMin<quint64>(size, from.size() - s.offset); std::memcpy(dst, from.data() + s.offset, size); s.offset += size; return size;
}
tmsize_t writeTiff(thandle_t ptr, void *in, tmsize_t size) {
    auto &s = *static_cast<TiffIo *>(ptr);
    if (!s.output || size < 0 || s.offset + size > quint64(maxFileBytes)) return 0;
    if (s.offset + size > quint64(s.output->size())) s.output->resize(qsizetype(s.offset + size), '\0');
    std::memcpy(s.output->data() + s.offset, in, size); s.offset += size; return size;
}
toff_t sizeTiff(thandle_t p) { const auto &s = *static_cast<TiffIo *>(p); return s.output ? s.output->size() : s.input.size(); }
toff_t seekTiff(thandle_t ptr, toff_t n, int where) {
    auto &s = *static_cast<TiffIo *>(ptr);
    if (where == SEEK_CUR) n += s.offset; else if (where == SEEK_END) n += sizeTiff(ptr);
    return n > quint64(s.output ? maxFileBytes : s.input.size()) ? toff_t(-1) : (s.offset = n);
}
using TiffPtr = std::unique_ptr<TIFF, decltype(&TIFFClose)>;
TiffPtr tiffOpen(TiffIo &s, const char *mode) {
    auto *o = TIFFOpenOptionsAlloc();
    if (!o) return {nullptr, TIFFClose};
    TIFFOpenOptionsSetMaxSingleMemAlloc(o, 128 * 1024 * 1024);
    TIFFOpenOptionsSetMaxCumulatedMemAlloc(o, 192 * 1024 * 1024);
    TIFFOpenOptionsSetErrorHandlerExtR(o, [](TIFF *, void *p, const char *, const char *, va_list) {
        static_cast<TiffIo *>(p)->bad = true; return 1;
    }, &s);
    TIFFOpenOptionsSetWarningHandlerExtR(o, [](TIFF *, void *, const char *, const char *, va_list) { return 1; }, nullptr);
    auto *t = TIFFClientOpenExt("image", mode, &s, readTiff, writeTiff, seekTiff, [](thandle_t) { return 0; }, sizeTiff, nullptr, nullptr, o);
    TIFFOpenOptionsFree(o);
    return {t, TIFFClose};
}

bool tiff(QByteArrayView v, PhotoInfo &i, Rasters *out, bool preview, const Budget &budget, bool *colorLimited = nullptr) {
    TiffIo mem{v};
    auto t = tiffOpen(mem, "r");
    if (!t) return raw(v, i, out, preview, budget);
    uint8_t *dngVer = nullptr; uint16_t firstPhoto = 0;
    TIFFGetFieldDefaulted(t.get(), TIFFTAG_PHOTOMETRIC, &firstPhoto);
    auto isCameraRawTiff = [&]() -> bool {
        if (TIFFGetField(t.get(), TIFFTAG_DNGVERSION, &dngVer) ||
            firstPhoto == PHOTOMETRIC_CFA || firstPhoto == 34892) return true;
        const bool cr2Magic = v.size() >= 10 && v[8] == 'C' && v[9] == 'R';
        uint16_t subCount = 0; uint64_t *subOffsets = nullptr;
        bool hasSubIfd = false, rawSubIfd = false;
        if (TIFFGetField(t.get(), TIFFTAG_SUBIFD, &subCount, &subOffsets) && subCount > 0 && subOffsets) {
            hasSubIfd = true;
            const bool prevBad = mem.bad;
            QVector<uint64_t> offsets(subOffsets, subOffsets + std::min<uint16_t>(subCount, 16));
            for (const uint64_t off : offsets) {
                if (off && TIFFSetSubDirectory(t.get(), off)) {
                    uint16_t subPhoto = 0;
                    TIFFGetFieldDefaulted(t.get(), TIFFTAG_PHOTOMETRIC, &subPhoto);
                    if (subPhoto == PHOTOMETRIC_CFA || subPhoto == 34892) { rawSubIfd = true; break; }
                }
            }
            if (TIFFSetDirectory(t.get(), 0)) mem.bad = prevBad;
        }
        if (rawSubIfd) return true;
        const char *make = nullptr;
        const bool hasMake = TIFFGetField(t.get(), TIFFTAG_MAKE, &make) && make && make[0] != '\0';
        if (!cr2Magic && !hasSubIfd && !hasMake) return false;
        LibRaw probe;
        probe.imgdata.rawparams.max_raw_memory_mb = 256;
        if (probe.open_buffer(v.data(), v.size()) != LIBRAW_SUCCESS) return false;
        return probe.imgdata.idata.raw_count > 0 &&
               (probe.imgdata.idata.filters != 0 || probe.imgdata.idata.dng_version != 0 ||
                probe.imgdata.idata.is_foveon != 0 || cr2Magic);
    };
    if (isCameraRawTiff()) {
        t.reset(); return raw(v, i, out, preview, budget);
    }
    qint64 pixels = 0, totalRaster = 0; i.pages = 0;
    do {
        if (budget.stop() || (!preview && ++i.pages > 64)) return false;
        if (preview) ++i.pages;
        uint32_t w = 0, h = 0;
        uint16_t bits = 0, samples = 0, orient = 0, photo = 0, plane = 0, kind = 0, numExtra = 0, *extra = nullptr;
        uint16_t inkset = INKSET_CMYK;
        TIFFGetField(t.get(), TIFFTAG_IMAGEWIDTH, &w); TIFFGetField(t.get(), TIFFTAG_IMAGELENGTH, &h);
        TIFFGetFieldDefaulted(t.get(), TIFFTAG_BITSPERSAMPLE, &bits); TIFFGetFieldDefaulted(t.get(), TIFFTAG_SAMPLESPERPIXEL, &samples);
        TIFFGetFieldDefaulted(t.get(), TIFFTAG_ORIENTATION, &orient); TIFFGetFieldDefaulted(t.get(), TIFFTAG_PHOTOMETRIC, &photo);
        TIFFGetFieldDefaulted(t.get(), TIFFTAG_PLANARCONFIG, &plane); TIFFGetFieldDefaulted(t.get(), TIFFTAG_SAMPLEFORMAT, &kind);
        TIFFGetFieldDefaulted(t.get(), TIFFTAG_INKSET, &inkset);
        TIFFGetField(t.get(), TIFFTAG_EXTRASAMPLES, &numExtra, &extra);
        const bool alpha = photo == PHOTOMETRIC_RGB && samples == 4 && numExtra >= 1 && extra && extra[0] == EXTRASAMPLE_UNASSALPHA;
        const bool assoc = photo == PHOTOMETRIC_RGB && samples == 4 && numExtra >= 1 && extra && extra[0] == EXTRASAMPLE_ASSOCALPHA;
        const bool grayAlpha = photo == PHOTOMETRIC_MINISBLACK && samples == 2;
        const int safeOri = (orient >= 1 && orient <= 8) ? int(orient) : 1;
        const bool gray = photo == PHOTOMETRIC_MINISBLACK && samples == 1;
        const bool isCmyk = photo == PHOTOMETRIC_SEPARATED && inkset == INKSET_CMYK && samples == 4;
        const ColorModel pm = (gray || grayAlpha) ? ColorModel::Gray
                            : (photo == PHOTOMETRIC_RGB && (samples == 3 || alpha || assoc)) ? ColorModel::Rgb
                            : isCmyk ? ColorModel::Cmyk : ColorModel::Unknown;
        uint32_t iccLen = 0; void *iccData = nullptr;
        TIFFGetField(t.get(), TIFFTAG_ICCPROFILE, &iccLen, &iccData);
        QByteArray pageIcc; IccCheck chk{};
        if (iccLen > 0 && iccLen <= quint32(maxIccBytes) && iccData) {
            pageIcc = QByteArray(static_cast<char *>(iccData), qsizetype(iccLen));
            chk = inspectIccProfile(pageIcc);
            if (!chk.valid || chk.model != pm) { pageIcc.clear(); chk = {}; if (colorLimited) *colorLimited = true; }
        }
        const bool cmykContig8 = isCmyk && !pageIcc.isEmpty() && plane == PLANARCONFIG_CONTIG && !TIFFIsTiled(t.get()) &&
            bits == 8 && kind == SAMPLEFORMAT_UINT && TIFFScanlineSize64(t.get()) == quint64(w) * 4;
        const bool grayAlphaContig = grayAlpha && plane == PLANARCONFIG_CONTIG && !TIFFIsTiled(t.get()) &&
            (bits == 8 || bits == 16) && kind == SAMPLEFORMAT_UINT &&
            TIFFScanlineSize64(t.get()) == quint64(w) * 2 * (bits / 8);
        const bool rowFmt = plane == PLANARCONFIG_CONTIG && !TIFFIsTiled(t.get()) && (bits == 8 || bits == 16) &&
            kind == SAMPLEFORMAT_UINT && orient >= 1 && orient <= 8 && (gray || (photo == PHOTOMETRIC_RGB && (samples == 3 || alpha))) &&
            TIFFScanlineSize64(t.get()) == quint64(w) * samples * (bits / 8);

        if (i.pages == 1) {
            i.size = {int(w), int(h)}; i.depth = bits; i.orientation = safeOri;
            i.alpha = alpha || assoc || grayAlpha; i.icc = !pageIcc.isEmpty(); i.colorModel = pm; i.iccModel = chk.model;
            uint64_t exifOff = 0;
            const char *tagStr = nullptr;
            if ((TIFFGetField(t.get(), TIFFTAG_EXIFIFD, &exifOff) && exifOff) ||
                (TIFFGetField(t.get(), TIFFTAG_MAKE, &tagStr) && tagStr && tagStr[0]) ||
                (TIFFGetField(t.get(), TIFFTAG_MODEL, &tagStr) && tagStr && tagStr[0]) ||
                (TIFFGetField(t.get(), TIFFTAG_DATETIME, &tagStr) && tagStr && tagStr[0]) ||
                (TIFFGetField(t.get(), TIFFTAG_ARTIST, &tagStr) && tagStr && tagStr[0]) ||
                (TIFFGetField(t.get(), TIFFTAG_IMAGEDESCRIPTION, &tagStr) && tagStr && tagStr[0]))
                add(i, u"EXIF（含拍摄信息、定位及可能的缩略图）"_s);
            uint32_t xmpLen = 0; void *xmpData = nullptr;
            if (TIFFGetField(t.get(), TIFFTAG_XMLPACKET, &xmpLen, &xmpData) && xmpLen > 0) add(i, u"XMP"_s);
            float xRes = 0, yRes = 0; uint16_t resUnit = RESUNIT_INCH;
            if (TIFFGetField(t.get(), TIFFTAG_XRESOLUTION, &xRes) && TIFFGetField(t.get(), TIFFTAG_YRESOLUTION, &yRes) &&
                xRes > 0 && yRes > 0) {
                TIFFGetFieldDefaulted(t.get(), TIFFTAG_RESOLUTIONUNIT, &resUnit);
                if (resUnit == RESUNIT_INCH || resUnit == RESUNIT_CENTIMETER) {
                    const double scale = resUnit == RESUNIT_INCH ? (100.0 / 2.54) : 100.0;
                    const qint64 ppmX = qRound64(double(xRes) * scale), ppmY = qRound64(double(yRes) * scale);
                    if (ppmX > 0 && ppmY > 0 && ppmX <= INT_MAX && ppmY <= INT_MAX) {
                        i.pixelsPerMetre = {int(ppmX), int(ppmY)};
                        add(i, u"打印分辨率"_s);
                    }
                }
            }
        }
        if (isCmyk) {
            if (pageIcc.isEmpty()) {
                problem(i, u"CMYK TIFF 缺少有效的 CMYK ICC 色彩配置，无法可靠转换为 RGB"_s);
                if (!preview) return false;
                if (colorLimited) *colorLimited = true;
            } else if (cmykContig8) {
                add(i, u"CMYK 色彩管理转换为 sRGB（嵌入 sRGB ICC）"_s);
            } else if (!preview) {
                problem(i, u"仅支持 8 位连续存储的 CMYK TIFF 色彩转换"_s);
                return false;
            }
        } else if (photo == PHOTOMETRIC_SEPARATED && !preview) {
            problem(i, u"不支持非 CMYK 分色 TIFF"_s);
            return false;
        }
        if (grayAlphaContig && !pageIcc.isEmpty())
            add(i, u"灰度透明图色彩管理转换为 sRGB（嵌入 sRGB ICC）"_s);
        if (!rowFmt && !grayAlphaContig && !cmykContig8 && bits > 8)
            add(i, u"位深从 %1 位降到 8 位"_s.arg(bits));

        const int bpp = gray ? (bits == 16 ? 2 : 1) : (bits == 16 ? 8 : ((alpha || assoc || grayAlpha) ? 4 : 3));
        const auto pBytes = rasterByteCount(w, h, bpp);
        if (!withinImageLimit(w, h) || pBytes < 0) return false;
        if (!preview) {
            if ((pixels += qint64(w) * h) > maxPixels || (totalRaster += pBytes) > maxRasterBytes) return false;
            i.rasterBytes = totalRaster;
        } else if (i.pages == 1) {
            if (pBytes > maxRasterBytes) return false;
            i.rasterBytes = pBytes;
        }

        if (out && (!preview || i.pages == 1)) {
            if (cmykContig8) {
                if (!withinRasterBudget(w, h, 3)) return false;
                CmykToSrgb conv;
                if (!conv.open(pageIcc, false, false)) {
                    if (!preview) { problem(i, u"CMYK ICC 色彩转换初始化失败"_s); return false; }
                    if (colorLimited) *colorLimited = true;
                    return false;
                }
                QImage q(int(w), int(h), QImage::Format_RGB888);
                if (q.isNull()) return false;
                QByteArray row(qsizetype(TIFFScanlineSize64(t.get())), Qt::Uninitialized);
                for (uint32_t y = 0; y < h && !budget.stop(); ++y) {
                    if (TIFFReadScanline(t.get(), row.data(), y) < 0) return false;
                    conv.mapRow(reinterpret_cast<const uchar *>(row.constData()), q.scanLine(int(y)), int(w));
                }
                if (budget.stop()) return false;
                q.setColorSpace(QColorSpace::SRgb);
                *out << Raster{std::move(q), safeOri, 8, srgbIccBytes(), {}, ColorModel::Rgb, true};
            } else if (grayAlphaContig) {
                const bool assocGray = numExtra >= 1 && extra && extra[0] == EXTRASAMPLE_ASSOCALPHA;
                const bool wide16 = bits == 16;
                if (!withinRasterBudget(w, h, wide16 ? 8 : 4)) return false;
                QImage q(int(w), int(h), wide16 ? (assocGray ? QImage::Format_RGBA64_Premultiplied : QImage::Format_RGBA64)
                                                : (assocGray ? QImage::Format_RGBA8888_Premultiplied : QImage::Format_RGBA8888));
                if (q.isNull()) return false;
                QByteArray row(qsizetype(TIFFScanlineSize64(t.get())), Qt::Uninitialized);
                for (uint32_t y = 0; y < h && !budget.stop(); ++y) {
                    if (TIFFReadScanline(t.get(), row.data(), y) < 0) return false;
                    if (wide16) {
                        const auto *s = reinterpret_cast<const quint16 *>(row.constData());
                        auto *d = reinterpret_cast<QRgba64 *>(q.scanLine(int(y)));
                        for (uint32_t x = 0; x < w; ++x) {
                            const quint16 a = s[x * 2 + 1];
                            const quint16 g = assocGray ? qMin(s[x * 2], a) : s[x * 2];
                            d[x] = QRgba64::fromRgba64(g, g, g, a);
                        }
                    } else {
                        const auto *s = reinterpret_cast<const uchar *>(row.constData());
                        auto *d = q.scanLine(int(y));
                        for (uint32_t x = 0; x < w; ++x) {
                            const uchar a = s[x * 2 + 1];
                            const uchar g = assocGray ? qMin(s[x * 2], a) : s[x * 2];
                            d[x * 4] = g; d[x * 4 + 1] = g; d[x * 4 + 2] = g; d[x * 4 + 3] = a;
                        }
                    }
                }
                if (budget.stop()) return false;
                if (assocGray) {
                    q = q.convertToFormat(wide16 ? QImage::Format_RGBA64 : QImage::Format_RGBA8888);
                    if (q.isNull()) return false;
                }
                QByteArray outIcc;
                bool grayConverted = false;
                if (!pageIcc.isEmpty()) {
                    if (convertImageToSrgb(q, pageIcc, ColorModel::Gray, budget.cancel)) { outIcc = srgbIccBytes(); grayConverted = true; }
                    else if (colorLimited) *colorLimited = true;
                }
                *out << Raster{std::move(q), safeOri, bits, std::move(outIcc), {}, ColorModel::Rgb, grayConverted};
            } else if (!rowFmt) {
                if (!withinRasterBudget(w, h, 4)) return false;
                char emsg[1024]{}; TIFFRGBAImage rgba{};
                if (!TIFFRGBAImageBegin(&rgba, t.get(), 1, emsg)) return false;
                struct Guard { TIFFRGBAImage *r; ~Guard() { TIFFRGBAImageEnd(r); } } g{&rgba};
                rgba.orientation = rgba.req_orientation = ORIENTATION_TOPLEFT;
                std::vector<uint32_t> abgr(size_t(w) * size_t(h));
                if (budget.stop() || !TIFFRGBAImageGet(&rgba, abgr.data(), w, h) || budget.stop()) return false;
                const bool premul = rgba.alpha != 0;
                QImage q(int(w), int(h), premul ? QImage::Format_RGBA8888_Premultiplied : QImage::Format_RGB888);
                if (q.isNull()) return false;
                for (uint32_t y = 0; y < h; ++y) {
                    const uint32_t *sr = abgr.data() + size_t(y) * size_t(w); uchar *dr = q.scanLine(int(y));
                    for (uint32_t x = 0; x < w; ++x) {
                        const uint32_t px = sr[x];
                        if (premul) {
                            const uchar a = uchar(TIFFGetA(px));
                            dr[x * 4] = qMin<uchar>(uchar(TIFFGetR(px)), a); dr[x * 4 + 1] = qMin<uchar>(uchar(TIFFGetG(px)), a);
                            dr[x * 4 + 2] = qMin<uchar>(uchar(TIFFGetB(px)), a); dr[x * 4 + 3] = a;
                        } else { dr[x * 3] = uchar(TIFFGetR(px)); dr[x * 3 + 1] = uchar(TIFFGetG(px)); dr[x * 3 + 2] = uchar(TIFFGetB(px)); }
                    }
                }
                if (premul) { q = q.convertToFormat(QImage::Format_RGBA8888); if (q.isNull()) return false; }
                QByteArray fallbackIcc;
                if (!pageIcc.isEmpty() && pm == ColorModel::Rgb) {
                    if (const auto cs = QColorSpace::fromIccProfile(pageIcc); cs.isValid()) {
                        q.setColorSpace(cs);
                        fallbackIcc = std::move(pageIcc);
                    }
                } else if (!pageIcc.isEmpty() && pm == ColorModel::Gray) {
                    if (convertImageToSrgb(q, pageIcc, ColorModel::Gray, budget.cancel))
                        fallbackIcc = srgbIccBytes();
                }
                const bool pageDowngraded = (bits > 8) || isCmyk || (pm == ColorModel::Gray && !pageIcc.isEmpty());
                if (colorLimited && ((iccLen && fallbackIcc.isEmpty()) || pm == ColorModel::Cmyk)) *colorLimited = true;
                *out << Raster{std::move(q), safeOri, 8, std::move(fallbackIcc), {}, ColorModel::Rgb, pageDowngraded};
            } else {
                const auto fmt = gray ? (bits == 8 ? QImage::Format_Grayscale8 : QImage::Format_Grayscale16)
                    : bits == 8 ? (alpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888) : (alpha ? QImage::Format_RGBA64 : QImage::Format_RGBX64);
                QImage q(int(w), int(h), fmt);
                if (q.isNull()) return false;
                if (!pageIcc.isEmpty()) { const auto cs = QColorSpace::fromIccProfile(pageIcc); if (cs.isValid()) q.setColorSpace(cs); }
                QByteArray row(qsizetype(TIFFScanlineSize64(t.get())), Qt::Uninitialized);
                for (uint32_t y = 0; y < h && !budget.stop(); ++y) {
                    if (TIFFReadScanline(t.get(), row.data(), y) < 0) return false;
                    if (bits != 16 || samples != 3) std::memcpy(q.scanLine(int(y)), row.constData(), size_t(row.size()));
                    else {
                        const auto *p = reinterpret_cast<const quint16 *>(row.constData());
                        auto *d = reinterpret_cast<QRgba64 *>(q.scanLine(int(y)));
                        for (uint32_t x = 0; x < w; ++x) d[x] = QRgba64::fromRgba64(p[x * 3], p[x * 3 + 1], p[x * 3 + 2], 65535);
                    }
                }
                *out << Raster{std::move(q), safeOri, bits, std::move(pageIcc), {}, pm};
            }
        }
        if (TIFFLastDirectory(t.get())) break;
        if (preview) {
            i.kind = PhotoKind::Collection;
            while (!TIFFLastDirectory(t.get()) && i.pages < 1024 && !budget.stop()) {
                if (!TIFFReadDirectory(t.get())) break;
                ++i.pages;
            }
            break;
        }
        if (!TIFFReadDirectory(t.get())) return false;
    } while (!mem.bad);
    if (i.pages > 1) i.kind = PhotoKind::Collection;
    return !budget.stop() && !mem.bad;
}

bool webp(QByteArrayView v, PhotoInfo &i, Rasters *out, bool preview, const Budget &budget, bool *colorLimited = nullptr) {
    WebPData d{reinterpret_cast<const unsigned char *>(v.data()), size_t(v.size())};
    const std::unique_ptr<WebPDemuxer, decltype(&WebPDemuxDelete)> demux(WebPDemux(&d), WebPDemuxDelete);
    if (!demux) return false;
    auto get = [&](WebPFormatFeature f) { return WebPDemuxGetI(demux.get(), f); };
    const auto w = get(WEBP_FF_CANVAS_WIDTH), h = get(WEBP_FF_CANVAS_HEIGHT);
    if (!withinWebpLimit(w, h)) return false;
    i.size = {int(w), int(h)}; i.depth = 8; i.pages = int(get(WEBP_FF_FRAME_COUNT));
    i.alpha = (get(WEBP_FF_FORMAT_FLAGS) & ALPHA_FLAG) != 0; i.colorModel = ColorModel::Rgb;
    i.rasterBytes = rasterByteCount(w, h, i.alpha ? 4 : 3);
    if (i.pages > 1 || (get(WEBP_FF_FORMAT_FLAGS) & ANIMATION_FLAG)) {
        i.kind = PhotoKind::Browse; i.reason = u"WebP 动画结构，只可浏览"_s;
    }
    QByteArray exif, icc; WebPChunkIterator it{};
    if (WebPDemuxGetChunk(demux.get(), "EXIF", 1, &it)) {
        if (it.chunk.size > 0 && it.chunk.size <= size_t(maxIccBytes)) {
            QByteArrayView rawEx(reinterpret_cast<const char *>(it.chunk.bytes), qsizetype(it.chunk.size));
            if (rawEx.startsWith(QByteArrayView("Exif\0\0", 6))) rawEx = rawEx.sliced(6);
            int ori = 0; if (exifOrientation(rawEx, ori) && ori > 0) i.orientation = ori;
            if (const auto live = appleLiveIdentifier(rawEx); !live.isEmpty()) {
                i.liveIdentifier = live; i.kind = PhotoKind::Browse;
                i.reason = u"EXIF 声明了 Apple Live Photo 内容标识；保护照片组件，只可浏览"_s;
            }
            exif = rawEx.toByteArray(); add(i, u"EXIF（含拍摄信息、定位及可能的缩略图）"_s);
        }
        WebPDemuxReleaseChunkIterator(&it);
    }
    if (WebPDemuxGetChunk(demux.get(), "XMP ", 1, &it)) { add(i, u"XMP"_s); WebPDemuxReleaseChunkIterator(&it); }
    if (WebPDemuxGetChunk(demux.get(), "ICCP", 1, &it)) {
        if (it.chunk.size > 0 && it.chunk.size <= size_t(maxIccBytes)) {
            icc = QByteArray(reinterpret_cast<const char *>(it.chunk.bytes), qsizetype(it.chunk.size));
            const auto chk = inspectIccProfile(icc);
            if (chk.valid && chk.model == ColorModel::Rgb) { i.icc = true; i.iccModel = ColorModel::Rgb; }
            else { icc.clear(); if (colorLimited) *colorLimited = true; }
        }
        WebPDemuxReleaseChunkIterator(&it);
    }
    if (!out) return i.pages > 0 && i.kind != PhotoKind::Unknown;
    if ((!preview && i.kind != PhotoKind::Still) || budget.stop()) return false;
    const int decodeBpp = i.kind == PhotoKind::Browse ? 4 : (i.alpha ? 4 : 3);
    if (!withinRasterBudget(w, h, decodeBpp)) {
        problem(i, u"WebP 像素内存超出本地 %1 MiB 限制"_s.arg(maxRasterBytes / (1024 * 1024)));
        return false;
    }
    QImage q;
    if (i.kind == PhotoKind::Browse) {
        const std::unique_ptr<WebPAnimDecoder, decltype(&WebPAnimDecoderDelete)> dec(WebPAnimDecoderNew(&d, nullptr), WebPAnimDecoderDelete);
        uint8_t *p = nullptr; int tm = 0;
        if (!dec || !WebPAnimDecoderGetNext(dec.get(), &p, &tm)) return false;
        q = QImage(p, int(w), int(h), int(w) * 4, QImage::Format_RGBA8888).copy();
    } else {
        q = QImage(int(w), int(h), i.alpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888);
        if (q.isNull()) return false;
        const std::unique_ptr<WebPIDecoder, decltype(&WebPIDelete)> idec(
            WebPINewRGB(i.alpha ? MODE_RGBA : MODE_RGB, q.bits(), size_t(q.sizeInBytes()), int(q.bytesPerLine())), WebPIDelete);
        if (!idec) return false;
        VP8StatusCode st = VP8_STATUS_SUSPENDED;
        for (size_t pos = 0; pos < d.size; pos += 256 * 1024) {
            if (budget.stop()) return false;
            st = WebPIAppend(idec.get(), d.bytes + pos, std::min<size_t>(256 * 1024, d.size - pos));
            if (st == VP8_STATUS_OK) break;
            if (st != VP8_STATUS_SUSPENDED) return false;
        }
        if (st != VP8_STATUS_OK) return false;
    }
    if (!icc.isEmpty()) { const auto cs = QColorSpace::fromIccProfile(icc); if (cs.isValid()) q.setColorSpace(cs); }
    *out << Raster{std::move(q), i.orientation, 8, std::move(icc), std::move(exif), ColorModel::Rgb};
    return !budget.stop();
}

bool readBmp(QByteArrayView bytes, PhotoInfo &i, Rasters *out, bool preview, const Budget &budget, bool *colorLimited = nullptr) {
    static std::once_flag bmpLimitOnce;
    std::call_once(bmpLimitOnce, [] {
        const int targetMiB = int(maxRasterBytes / (1024 * 1024));
        const int cur = QImageReader::allocationLimit();
        if (cur > 0 && cur < targetMiB) QImageReader::setAllocationLimit(targetMiB);
    });
    auto v = QByteArray::fromRawData(bytes.data(), bytes.size());
    QBuffer buf(&v); buf.open(QIODevice::ReadOnly);
    QImageReader reader(&buf, "bmp"); reader.setAutoTransform(false);
    const QSize sz = reader.size();
    if (!sz.isValid() || !withinImageLimit(quint32(sz.width()), quint32(sz.height()))) {
        problem(i, reader.errorString().isEmpty() ? u"BMP 文件头无效或尺寸超出上限"_s
                                                  : u"BMP 文件头无效：%1"_s.arg(reader.errorString()));
        return false;
    }
    i.size = sz; i.depth = 8; i.colorModel = ColorModel::Rgb;
    if (const auto imgFmt = reader.imageFormat(); imgFmt != QImage::Format_Invalid)
        i.alpha = QImage(1, 1, imgFmt).hasAlphaChannel();
    i.rasterBytes = rasterByteCount(quint32(sz.width()), quint32(sz.height()), 4);
    if (!withinRasterBudget(quint32(sz.width()), quint32(sz.height()), 4) && !preview) {
        problem(i, u"BMP 像素内存超出本地 %1 MiB 限制"_s.arg(maxRasterBytes / (1024 * 1024)));
        return false;
    }
    if (!out) return true;
    if (!withinRasterBudget(quint32(sz.width()), quint32(sz.height()), 4)) return false;
    QImage q = reader.read();
    if (q.isNull()) {
        problem(i, reader.errorString().isEmpty() ? u"无法解码 BMP 图像"_s : u"BMP 解码失败：%1"_s.arg(reader.errorString()));
        return false;
    }
    if (budget.stop()) return false;
    i.alpha = q.hasAlphaChannel();
    QByteArray icc;
    if (q.colorSpace().isValid()) {
        icc = q.colorSpace().iccProfile();
        const auto chk = icc.isEmpty() ? IccCheck{} : inspectIccProfile(icc);
        if (chk.valid && chk.model == ColorModel::Rgb) { i.icc = true; i.iccModel = ColorModel::Rgb; }
        else { icc.clear(); q.setColorSpace({}); if (colorLimited) *colorLimited = true; }
    }
    *out << Raster{std::move(q), 1, 8, std::move(icc), {}, ColorModel::Rgb};
    return true;
}

bool openPhoto(QByteArrayView v, PhotoInfo &i, Rasters *out, bool preview, const Budget &b, bool *colorLimited = nullptr) {
    if (v.size() > maxFileBytes) { i.reason = u"图片超过 256 MiB 处理上限"_s; return false; }
    i = structure(v);
    if (b.stop()) return false;
    switch (i.format) {
    case Format::Tiff: return i.kind != PhotoKind::Unknown && tiff(v, i, out, preview, b, colorLimited);
    case Format::Heif: case Format::Avif: return (i.kind != PhotoKind::Unknown || preview) && heif(v, i, out, preview, b, colorLimited);
    case Format::WebP: return (i.kind != PhotoKind::Unknown || preview) && webp(v, i, out, preview, b, colorLimited);
    case Format::Jpeg: return (i.kind != PhotoKind::Unknown || preview) &&
        (!i.size.isValid() || withinImageLimit(quint32(i.size.width()), quint32(i.size.height()))) &&
        readJpeg(v, i, out, preview, b, colorLimited);
    case Format::Png: return (i.kind != PhotoKind::Unknown || preview) &&
        (!i.size.isValid() || withinImageLimit(quint32(i.size.width()), quint32(i.size.height()))) &&
        readPng(v, i, out, preview, b, colorLimited);
    case Format::Bmp: return readBmp(v, i, out, preview, b, colorLimited);
    case Format::Unknown: return raw(v, i, out, preview, b);
    default: return false;
    }
}

QImage toRgbFormat(QImage in, bool alpha, bool high) {
    return in.convertToFormat(high ? (alpha ? QImage::Format_RGBA64 : QImage::Format_RGBX64)
                                   : (alpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888));
}

bool tiffWrite(const Rasters &pages, QByteArray &data, const Budget &b) {
    TiffIo mem{{}, &data};
    auto t = tiffOpen(mem, "wl");
    if (!t) return false;
    for (const auto &page : pages) {
        const auto &img = page.pixels;
        const bool gray = img.format() == QImage::Format_Grayscale8 || img.format() == QImage::Format_Grayscale16;
        const bool alpha = img.hasAlphaChannel();
        const uint16_t samples = gray ? 1 : alpha ? 4 : 3, extra = EXTRASAMPLE_UNASSALPHA;
        auto *f = t.get();
        if (!TIFFSetField(f, TIFFTAG_IMAGEWIDTH, img.width()) || !TIFFSetField(f, TIFFTAG_IMAGELENGTH, img.height()) ||
            !TIFFSetField(f, TIFFTAG_BITSPERSAMPLE, page.depth) || !TIFFSetField(f, TIFFTAG_SAMPLESPERPIXEL, samples) ||
            !TIFFSetField(f, TIFFTAG_ORIENTATION, page.orientation) || !TIFFSetField(f, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG) ||
            !TIFFSetField(f, TIFFTAG_PHOTOMETRIC, gray ? PHOTOMETRIC_MINISBLACK : PHOTOMETRIC_RGB) ||
            !TIFFSetField(f, TIFFTAG_COMPRESSION, COMPRESSION_ADOBE_DEFLATE) || !TIFFSetField(f, TIFFTAG_PREDICTOR, PREDICTOR_HORIZONTAL) ||
            !TIFFSetField(f, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(f, 0)) ||
            (alpha && !TIFFSetField(f, TIFFTAG_EXTRASAMPLES, 1, &extra)) ||
            (!page.icc.isEmpty() && !TIFFSetField(f, TIFFTAG_ICCPROFILE, uint32_t(page.icc.size()), page.icc.constData())))
            return false;
        QByteArray row(img.width() * samples * (page.depth / 8), Qt::Uninitialized);
        for (int y = 0; y < img.height(); ++y) {
            if (b.stop()) return false;
            if (page.depth == 16 && samples == 3) {
                const auto *p = reinterpret_cast<const QRgba64 *>(img.constScanLine(y));
                auto *d = reinterpret_cast<quint16 *>(row.data());
                for (int x = 0; x < img.width(); ++x) { d[x * 3] = p[x].red(); d[x * 3 + 1] = p[x].green(); d[x * 3 + 2] = p[x].blue(); }
            } else std::memcpy(row.data(), img.constScanLine(y), size_t(row.size()));
            if (TIFFWriteScanline(f, row.data(), uint32_t(y)) < 0) return false;
        }
        if (!TIFFWriteDirectory(f)) return false;
    }
    t.reset();
    return !mem.bad;
}

bool webpWrite(const QImage &img, const Plan &plan, QByteArray &data, const QByteArray &icc, const QByteArray &exif, const Budget &budget) {
    if (!withinWebpLimit(quint32(img.width()), quint32(img.height()))) return false;
    WebPConfig cfg{};
    if (!WebPConfigInit(&cfg)) return false;
    cfg.lossless = plan.preset == Preset::Lossless; cfg.quality = cfg.lossless ? 75 : plan.jpegQuality;
    cfg.method = plan.options.effort == PhotoEffort::Fast ? 2 : plan.options.effort == PhotoEffort::Smaller ? 6 : 4;
    cfg.exact = 1; cfg.alpha_quality = 100;
    WebPPicture pic{};
    if (!WebPValidateConfig(&cfg) || !WebPPictureInit(&pic)) return false;
    struct Guard { WebPPicture *p; ~Guard() { WebPPictureFree(p); } } g{&pic};
    pic.width = img.width(); pic.height = img.height(); pic.use_argb = cfg.lossless;
    pic.progress_hook = [](int, const WebPPicture *p) { return static_cast<const Budget *>(p->user_data)->stop() ? 0 : 1; };
    pic.user_data = const_cast<Budget *>(&budget);
    pic.writer = [](const uint8_t *d, size_t n, const WebPPicture *p) {
        auto &dst = *static_cast<QByteArray *>(p->custom_ptr);
        if (n > quint64(maxFileBytes - dst.size())) return 0;
        dst.append(reinterpret_cast<const char *>(d), qsizetype(n)); return 1;
    };
    pic.custom_ptr = &data;
    if (!(img.hasAlphaChannel() ? WebPPictureImportRGBA(&pic, img.constBits(), int(img.bytesPerLine()))
                                : WebPPictureImportRGB(&pic, img.constBits(), int(img.bytesPerLine()))) ||
        !WebPEncode(&cfg, &pic)) return false;
    const bool writeIcc = !icc.isEmpty() && [&] {
        const auto chk = inspectIccProfile(icc);
        return chk.valid && chk.model == ColorModel::Rgb;
    }();
    const bool writeExif = !exif.isEmpty() && exif.size() >= 8 && exif.size() <= maxIccBytes &&
        (exif.startsWith("II") || exif.startsWith("MM"));
    if (!writeIcc && !writeExif) return true;
    const WebPData src{reinterpret_cast<const uint8_t *>(data.constData()), size_t(data.size())};
    const auto mux = std::unique_ptr<WebPMux, decltype(&WebPMuxDelete)>(WebPMuxCreate(&src, 0), WebPMuxDelete);
    if (!mux) return false;
    if (writeIcc) {
        const WebPData p{reinterpret_cast<const uint8_t *>(icc.constData()), size_t(icc.size())};
        if (WebPMuxSetChunk(mux.get(), "ICCP", &p, 0) != WEBP_MUX_OK) return false;
    }
    if (writeExif) {
        const WebPData e{reinterpret_cast<const uint8_t *>(exif.constData()), size_t(exif.size())};
        if (WebPMuxSetChunk(mux.get(), "EXIF", &e, 0) != WEBP_MUX_OK) return false;
    }
    WebPData out{};
    if (WebPMuxAssemble(mux.get(), &out) != WEBP_MUX_OK) return false;
    data = QByteArray(reinterpret_cast<const char *>(out.bytes), qsizetype(out.size));
    WebPDataClear(&out);
    return data.size() <= maxFileBytes;
}

bool writePng(const QImage &img, QByteArray &data, const QByteArray &icc, const QByteArray &exif, const Budget &budget, PhotoEffort effort = {}) {
    struct State {
        png_structp w = nullptr; png_infop info = nullptr; QByteArray *out = nullptr;
        int ct = -1, bd = 8; bool pack16 = false; std::vector<quint16> row16;
        ~State() { png_destroy_write_struct(&w, &info); }
    };
    auto st = std::make_unique<State>();
    switch (img.format()) {
    case QImage::Format_Grayscale8:  st->ct = PNG_COLOR_TYPE_GRAY; break;
    case QImage::Format_Grayscale16: st->ct = PNG_COLOR_TYPE_GRAY; st->bd = 16; break;
    case QImage::Format_RGB888:      st->ct = PNG_COLOR_TYPE_RGB; break;
    case QImage::Format_RGBA8888:    st->ct = PNG_COLOR_TYPE_RGB_ALPHA; break;
    case QImage::Format_RGBX64:      st->ct = PNG_COLOR_TYPE_RGB; st->bd = 16; st->pack16 = true; break;
    case QImage::Format_RGBA64:      st->ct = PNG_COLOR_TYPE_RGB_ALPHA; st->bd = 16; break;
    default: return false;
    }
    st->out = &data;
    st->w = png_create_write_struct(PNG_LIBPNG_VER_STRING, st.get(),
        [](png_structp p, png_const_charp) { png_longjmp(p, 1); }, [](png_structp, png_const_charp) {});
    if (!st->w || setjmp(png_jmpbuf(st->w)) || !(st->info = png_create_info_struct(st->w))) return false;
    png_set_benign_errors(st->w, 1);
    png_set_write_fn(st->w, st.get(), [](png_structp p, png_bytep bytes, png_size_t len) {
        auto &s = *static_cast<State *>(png_get_io_ptr(p));
        if (len > size_t(maxFileBytes - s.out->size())) png_error(p, "PNG output exceeds size limit");
        s.out->append(reinterpret_cast<const char *>(bytes), qsizetype(len));
    }, [](png_structp) {});
    png_set_compression_level(st->w, effort == PhotoEffort::Fast ? 3 : effort == PhotoEffort::Smaller ? 9 : 6);
    png_set_IHDR(st->w, st->info, png_uint_32(img.width()), png_uint_32(img.height()),
                 st->bd, st->ct, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    if (img.dotsPerMeterX() > 0 && img.dotsPerMeterY() > 0)
        png_set_pHYs(st->w, st->info, png_uint_32(img.dotsPerMeterX()), png_uint_32(img.dotsPerMeterY()), PNG_RESOLUTION_METER);
    if (!icc.isEmpty() && icc.size() >= 132 && icc.size() <= maxIccBytes && (icc.size() % 4) == 0) {
        const auto chk = inspectIccProfile(icc);
        const auto expectedModel = st->ct == PNG_COLOR_TYPE_GRAY ? ColorModel::Gray : ColorModel::Rgb;
        if (chk.valid && chk.model == expectedModel)
            png_set_iCCP(st->w, st->info, "ICC Profile", PNG_COMPRESSION_TYPE_BASE,
                         reinterpret_cast<png_const_bytep>(icc.constData()), png_uint_32(icc.size()));
    }
    if (exif.size() >= 8 && exif.size() <= maxIccBytes && (exif.startsWith("II") || exif.startsWith("MM")))
        png_set_eXIf_1(st->w, st->info, png_uint_32(exif.size()),
                       const_cast<png_bytep>(reinterpret_cast<const png_byte *>(exif.constData())));
    png_write_info(st->w, st->info);
    if (st->bd == 16) { if constexpr (QSysInfo::ByteOrder == QSysInfo::LittleEndian) png_set_swap(st->w); }
    if (st->pack16) st->row16.resize(size_t(img.width()) * 3);
    for (int y = 0; y < img.height(); ++y) {
        if (budget.stop()) return false;
        if (st->pack16) {
            const auto *s = reinterpret_cast<const QRgba64 *>(img.constScanLine(y));
            for (int x = 0; x < img.width(); ++x) { st->row16[x * 3] = s[x].red(); st->row16[x * 3 + 1] = s[x].green(); st->row16[x * 3 + 2] = s[x].blue(); }
            png_write_row(st->w, reinterpret_cast<png_const_bytep>(st->row16.data()));
        } else png_write_row(st->w, img.constScanLine(y));
    }
    if (budget.stop()) return false;
    png_write_end(st->w, st->info);
    return !data.isEmpty() && data.size() <= maxFileBytes;
}
} // namespace

// --- Public API ---

PhotoInfo inspectPhoto(QByteArrayView bytes) { const Cancel c{false}; return inspectPhoto(bytes, c); }
PhotoInfo inspectPhoto(QByteArrayView bytes, const Cancel &cancel) {
    PhotoInfo i;
    if (cancel.load()) { i.reason = u"已取消图片检查"_s; return i; }
    const Budget b{cancel};
    if (!openPhoto(bytes, i, nullptr, false, b) && i.reason.isEmpty())
        problem(i, cancel.load() ? u"已取消图片检查"_s : u"图片目录或像素头无法完整读取"_s);
    return i;
}
PhotoInfo inspectPhotoFile(const QString &path, const Cancel &cancel) {
    QByteArray input; qint64 bytes = 0;
    const auto issue = readFile(path, input, bytes, cancel);
    if (issue || cancel.load()) { PhotoInfo i; i.reason = cancel.load() ? u"已取消图片检查"_s : issue.detail; return i; }
    return inspectPhoto(input, cancel);
}

PreviewFrames detail::photoPreviewFrames(QByteArrayView bytes, QSize fitBox, QSize detailBox, const Cancel &cancel, PhotoInfo *infoOut) {
    PhotoInfo i;
    auto finish = [&](QImage fit, QImage detailImg, bool cl) {
        if (infoOut) *infoOut = std::move(i);
        return PreviewFrames{std::move(fit), std::move(detailImg), cl};
    };
    if (fitBox.isEmpty()) { problem(i, u"预览区域尺寸无效"_s); return finish({}, {}, false); }
    if (cancel.load()) { problem(i, u"已取消图片预览"_s); return finish({}, {}, false); }
    const Budget b{cancel};
    const Format fmt = sniffFormat(bytes);
    if (fmt == Format::Jpeg || fmt == Format::Png) {
        bool cl = false; openPhoto(bytes, i, nullptr, true, b, &cl);
        const auto frames = fmt == Format::Jpeg ? streamJpegPreview(bytes, nullptr, fitBox, detailBox, cancel)
                                                : streamPngPreview(bytes, nullptr, fitBox, detailBox, cancel);
        if (frames.fit.isNull() && i.reason.isEmpty()) problem(i, cancel.load() ? u"已取消图片预览"_s : u"无法预览：图片已损坏或无法解码"_s);
        return finish(frames.fit, frames.detail, cl || frames.colorLimited || (!frames.fit.isNull() && i.hdr));
    }
    PhotoMemoryLease lease;
    if (!lease.acquire(cancel)) {
        problem(i, cancel.load() ? u"已取消图片预览"_s : u"等待图片内存队列超时"_s);
        return finish({}, {}, false);
    }
    Rasters pages; bool cl = false;
    if (!openPhoto(bytes, i, &pages, true, b, &cl) || pages.isEmpty()) {
        if (i.reason.isEmpty()) problem(i, cancel.load() ? u"已取消图片预览"_s : u"无法预览：图片已损坏或无法解码"_s);
        return finish({}, {}, cl);
    }
    auto first = std::move(pages.first()); pages.clear();
    auto full = orientImage(std::move(first.pixels), first.orientation);
    if (b.stop() || full.isNull()) return finish({}, {}, cl);

    QImage detailImg;
    if (!detailBox.isEmpty()) {
        const auto sz = full.size().boundedTo(detailBox);
        detailImg = full.copy((full.width() - sz.width()) / 2, (full.height() - sz.height()) / 2, sz.width(), sz.height());
    }
    QImage frame = (full.width() > fitBox.width() || full.height() > fitBox.height())
        ? full.scaled(fitBox, Qt::KeepAspectRatio, Qt::SmoothTransformation) : std::move(full);
    const auto toSrgb = [&](QImage &img) {
        if (img.isNull() || !img.colorSpace().isValid()) return;
        const auto m = img.colorSpace().colorModel();
        if (m == QColorSpace::ColorModel::Rgb && img.colorSpace() != QColorSpace(QColorSpace::SRgb))
            img.convertToColorSpace(QColorSpace::SRgb);
        else if (m == QColorSpace::ColorModel::Gray) {
            const auto icc = first.icc.isEmpty() ? img.colorSpace().iccProfile() : first.icc;
            if (!icc.isEmpty() && !convertImageToSrgb(img, icc, ColorModel::Gray, cancel)) cl = true;
        }
    };
    toSrgb(frame);
    toSrgb(detailImg);
    return b.stop() ? finish({}, {}, cl) : finish(std::move(frame), std::move(detailImg), cl || i.hdr);
}

PhotoPreview photoPreview(QByteArrayView bytes, QSize box) { const Cancel c{false}; return photoPreview(bytes, box, c); }
PhotoPreview photoPreview(QByteArrayView bytes, QSize box, const Cancel &cancel) {
    PhotoInfo i;
    auto frames = detail::photoPreviewFrames(bytes, box, {}, cancel, &i);
    return {std::move(i), std::move(frames.fit), frames.colorLimited};
}

QString photoTargetIssue(const PhotoInfo &info, Format target, bool lossless, const PhotoOptions &options) {
    if (target == Format::WebP) {
        const QSize oriented = info.orientation >= 5 ? info.size.transposed() : info.size;
        const QSize outSize = options.outputSize(oriented);
        if (outSize.isValid() && !withinWebpLimit(quint32(outSize.width()), quint32(outSize.height())))
            return u"WebP 单边上限为 16,383 像素（当前 %1 × %2）；请改选 PNG、JPEG 或设置长边缩放上限"_s
                .arg(outSize.width()).arg(outSize.height());
        if (lossless && info.depth > 8)
            return u"WebP 只能保存 8 位；请改选 PNG 无损或确认有损降到 8 位"_s;
    }
    return {};
}

AssetValidation validatePhotoAsset(const QString &path, Format expectedFormat, const Cancel &cancel) {
    if (cancel.load()) return {false, u"已取消成品复查"_s};
    if (expectedFormat != Format::Jpeg && expectedFormat != Format::Png &&
        expectedFormat != Format::WebP && expectedFormat != Format::Tiff)
        return {false, u"成品目标格式不在受支持的输出范围内"_s};
    const auto cleaned = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    const auto apiPath = runtime::fileApiPath(cleaned);
    QFile f(apiPath);
    if (!QFileInfo(apiPath).isFile() || !f.open(QIODevice::ReadOnly)) return {false, u"无法读取已生成的本地图片成品"_s};
    if (f.size() <= 0 || f.size() > maxFileBytes) return {false, u"已生成的本地图片成品大小异常或超出 256 MiB 上限"_s};
    if (sniffFormat(f.read(16)) != expectedFormat) return {false, u"已生成的图片成品文件头签名与目标格式不符"_s};
    return {true, {}};
}

QString describePhoto(const PhotoInfo &i) {
    QStringList parts{formatName(i.format)};
    if (i.size.isValid()) parts << u"%1 × %2"_s.arg(i.size.width()).arg(i.size.height());
    if (i.pages > 1) parts << u"%1 页／张"_s.arg(i.pages);
    if (i.depth > 0) parts << u"%1 位"_s.arg(i.depth);
    if (i.colorModel == ColorModel::Cmyk) parts << u"CMYK"_s;
    else if (i.colorModel == ColorModel::Gray) parts << u"灰度"_s;
    if (i.alpha) parts << u"透明通道"_s;
    if (i.icc) parts << u"ICC"_s;
    if (i.orientation != 1) parts << u"方向 %1"_s.arg(i.orientation);
    return parts.join(u" · "_s);
}

QStringList photoLosses(const PhotoInfo &i, Format target) {
    auto losses = i.properties;
    if (target == Format::Png && i.pixelsPerMetre.isValid()) losses.removeAll(u"打印分辨率"_s);
    if (i.orientation != 1 && target != Format::Tiff) losses << u"方向标记改为已旋转的像素"_s;
    if (i.alpha && target == Format::Jpeg) losses << u"透明通道（按所选底色合成）"_s;
    if (i.depth > 8 && (target == Format::Jpeg || target == Format::WebP)) losses << u"位深从 %1 位降到 8 位"_s.arg(i.depth);
    if (i.colorModel == ColorModel::Cmyk) losses << u"CMYK 转为 sRGB（附 sRGB ICC）"_s;
    losses.removeDuplicates(); losses.sort();
    return losses;
}

Issue detail::compressPhoto(QByteArrayView input, const Plan &plan, const QString &path, Report &report,
                            const Cancel &cancel, bool reserved) {
    const auto failed = [](QString m) { return Issue{u"photo_validation"_s, std::move(m)}; };
    const auto omit = [](QString m) { return skipped(u"photo_unsupported"_s, std::move(m)); };
    const auto target = plan.outputFormat();
    const bool lossless = plan.preset == Preset::Lossless;

    PhotoMemoryLease lease;
    if (!lease.acquire(cancel)) return cancel.load() ? Issue{} : failed(u"等待图片内存队列超时"_s);
    const Budget budget{cancel};

    PhotoInfo src; Rasters source;
    if (!openPhoto(input, src, &source, false, budget) || source.isEmpty())
        return cancel.load() ? Issue{} : omit(src.reason.isEmpty() ? u"无法完整解码原件，或原件超过图片处理上限"_s : src.reason);
    if (const auto err = photoTargetIssue(src, target, lossless, plan.options); !err.isEmpty()) return omit(err);
    if (src.format != plan.format || src.kind == PhotoKind::Browse || src.kind == PhotoKind::Unknown || src.hdr ||
        (src.kind == PhotoKind::Collection && (src.format != Format::Tiff || target != Format::Tiff)))
        return omit(src.reason.isEmpty() ? u"实际结构不符合图片处理路线"_s : src.reason);
    if (src.alpha && target == Format::Jpeg && (plan.matte >> 24) != 255)
        return omit(u"透明图转 JPEG 前必须选择不透明底色"_s);
    if (lossless && ((src.depth > 8 && (target == Format::WebP || target == Format::Jpeg)) || (src.alpha && target == Format::Jpeg)))
        return omit(u"该无损路线不能保留位深或透明通道"_s);

    report.format = target;
    report.sourceDescription = describePhoto(src);
    report.accommodations = plan.accommodations;

    const bool anyPageDowngraded = std::any_of(source.cbegin(), source.cend(),
        [](const Raster &pg) { return pg.downgraded; });
    QByteArray encoded, icc, outExif;
    QImage expected;
    bool high = false;
    if (target == Format::Tiff) {
        if (plan.options.longEdge) {
            for (auto &page : source) {
                const QSize dims = plan.options.outputSize(page.pixels.size());
                if (dims != page.pixels.size()) {
                    page.pixels = scale16BitBox(page.pixels, dims, cancel, &budget.time);
                    if (page.pixels.isNull() || budget.stop()) return failed(u"无法完成 TIFF 等比例缩小"_s);
                }
            }
        }
        if (!tiffWrite(source, encoded, budget)) return failed(u"TIFF 压缩编码未完成"_s);
    } else {
        auto first = std::move(source[0]); source.clear();
        expected = orientImage(std::move(first.pixels), first.orientation);
        if (expected.isNull() || budget.stop()) return failed(u"无法准备目标像素方向"_s);
        high = target == Format::Png && first.depth > 8;
        icc = !first.icc.isEmpty() ? first.icc : expected.colorSpace().isValid() ? expected.colorSpace().iccProfile() : QByteArray{};
        if (!plan.options.stripCapture && !first.exif.isEmpty())
            outExif = patchExifOrientation(first.exif, 1);

        if (target == Format::Jpeg && expected.hasAlphaChannel()) {
            auto face = toRgbFormat(std::move(expected), true, expected.depth() > 32);
            if (face.isNull()) return failed(u"无法准备透明通道像素"_s);
            if (!icc.isEmpty()) {
                const auto chk = inspectIccProfile(icc);
                icc = (chk.valid && (chk.model == ColorModel::Gray || chk.model == ColorModel::Rgb) &&
                       convertImageToSrgb(face, icc, chk.model, cancel)) ? srgbIccBytes() : QByteArray{};
            }
            const auto ct = QColor::fromRgba(plan.matte);
            const double mr = ct.redF(), mg = ct.greenF(), mb = ct.blueF();
            expected = QImage(face.size(), QImage::Format_RGB888);
            if (expected.isNull()) return failed(u"无法分配底色合成画布"_s);
            if (!icc.isEmpty()) expected.setColorSpace(QColorSpace::SRgb);
            const bool is16 = face.format() == QImage::Format_RGBA64;
            for (int y = 0; y < face.height(); ++y) {
                if (budget.stop()) return failed(u"底色合成超时或取消"_s);
                auto *dstRow = expected.scanLine(y);
                for (int x = 0; x < face.width(); ++x) {
                    const double scale = is16 ? 1.0 / 65535.0 : 1.0 / 255.0;
                    const auto px = is16 ? reinterpret_cast<const QRgba64 *>(face.constScanLine(y))[x] : QRgba64{};
                    const auto *p8 = face.constScanLine(y) + x * 4;
                    const double r = (is16 ? px.red() : p8[0]) * scale, g = (is16 ? px.green() : p8[1]) * scale;
                    const double b = (is16 ? px.blue() : p8[2]) * scale, a = (is16 ? px.alpha() : p8[3]) * scale, inv = 1.0 - a;
                    dstRow[x * 3] = uchar(qBound(0, qRound((r * a + mr * inv) * 255.0), 255));
                    dstRow[x * 3 + 1] = uchar(qBound(0, qRound((g * a + mg * inv) * 255.0), 255));
                    dstRow[x * 3 + 2] = uchar(qBound(0, qRound((b * a + mb * inv) * 255.0), 255));
                }
            }
        }

        const bool gray = expected.format() == QImage::Format_Grayscale8 || expected.format() == QImage::Format_Grayscale16;
        if (target == Format::Png) { if (!gray) expected = toRgbFormat(std::move(expected), expected.hasAlphaChannel(), high); }
        else if (target == Format::Jpeg) expected = gray ? expected.convertToFormat(QImage::Format_Grayscale8) : toRgbFormat(std::move(expected), false, false);
        else if (target == Format::WebP) {
            if (gray && !icc.isEmpty()) {
                if (convertImageToSrgb(expected, icc, ColorModel::Gray, cancel)) icc = srgbIccBytes();
                else icc.clear();
            }
            expected = toRgbFormat(std::move(expected), expected.hasAlphaChannel(), false);
        }
        if (expected.isNull() || budget.stop()) return failed(u"无法准备目标像素"_s);

        const QSize dims = plan.options.outputSize(expected.size());
        if (dims != expected.size()) {
            expected = scale16BitBox(expected, dims, cancel, &budget.time);
            if (expected.isNull() || expected.size() != dims || budget.stop()) return failed(u"无法完成等比例缩小"_s);
        }
        if (target == Format::Png && src.pixelsPerMetre.isValid()) {
            const auto d = first.orientation >= 5 ? src.pixelsPerMetre.transposed() : src.pixelsPerMetre;
            expected.setDotsPerMeterX(d.width()); expected.setDotsPerMeterY(d.height());
        }
        const bool ok = target == Format::WebP ? webpWrite(expected, plan, encoded, icc, outExif, budget)
                      : target == Format::Jpeg ? writeJpegMemory(expected, plan.jpegQuality, encoded, icc, outExif, cancel, &budget.time)
                      : target == Format::Png  ? writePng(expected, encoded, icc, outExif, budget, plan.options.effort) : false;
        if (!ok) return failed(u"%1 编码未完成"_s.arg(formatName(target)));
    }

    report.outputBytes = encoded.size();
    if (encoded.isEmpty() || encoded.size() > maxFileBytes || budget.stop()) return failed(u"编码超时或成品超过处理上限"_s);
    QFile file(runtime::fileApiPath(path));
    if (!file.open(QIODevice::WriteOnly | (reserved ? QIODevice::Truncate : QIODevice::NewOnly)) ||
        file.write(encoded) != encoded.size() || !file.flush()) return failed(u"不能写入临时成品"_s);
    file.close();

    PhotoInfo meta; meta.format = target;
    meta.size = target == Format::Tiff ? source[0].pixels.size() : expected.size();
    meta.depth = target == Format::Tiff ? source[0].depth : (high ? 16 : 8);
    meta.pages = target == Format::Tiff ? int(source.size()) : 1;
    meta.alpha = target == Format::Tiff ? source[0].pixels.hasAlphaChannel() : expected.hasAlphaChannel();
    meta.icc = target == Format::Tiff ? !source[0].icc.isEmpty() : !icc.isEmpty();
    meta.orientation = target == Format::Tiff ? source[0].orientation : 1;
    meta.colorModel = target == Format::Tiff ? source[0].colorModel
        : (expected.format() == QImage::Format_Grayscale8 || expected.format() == QImage::Format_Grayscale16)
          ? ColorModel::Gray : ColorModel::Rgb;
    report.dimensions = meta.size; report.bitDepth = meta.depth; report.outputDescription = describePhoto(meta);
    if (plan.options.stripCapture) passed(report, u"photo_capture_removed"_s, u"已移除内嵌拍摄、定位和描述信息"_s);
    if (plan.options.longEdge) passed(report, u"photo_resize"_s, u"已完成等比例缩放，未放大原图"_s);
    passed(report, u"photo_output"_s, u"成品编码与格式检查通过"_s);
    const bool pixelDowngraded = anyPageDowngraded || (src.colorModel == ColorModel::Cmyk) || (src.depth > 8 && meta.depth < src.depth);
    const bool trulyLossless = lossless && !pixelDowngraded;
    passed(report, trulyLossless ? u"photo_pixels"_s : u"photo_encoding"_s,
           trulyLossless ? u"无损编码完成"_s : (lossless ? u"色彩／位深转换后无损封装完成"_s : u"有损编码完成"_s));
    return budget.stop() ? failed(u"图片处理超过时限"_s) : Issue{};
}
} // namespace phoneshrink::image
