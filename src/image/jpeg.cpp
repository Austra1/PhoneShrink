#include "image/detail.h"
#include "image/photo.h"
#include "runtime/local_path.h"
#include <QFile>
#include <array>
#include <cstdio>
#include <memory>

namespace phoneshrink::image {
PhotoInfo structure(QByteArrayView);
}

namespace phoneshrink::image::detail {
namespace {
using namespace Qt::StringLiterals;

struct FileDest {
    jpeg_destination_mgr manager{};
    QFile *file = nullptr;
    std::array<JOCTET, 64 * 1024> buffer;
};
void initFileDest(j_compress_ptr ptr) {
    auto &dest = *reinterpret_cast<FileDest *>(ptr->dest);
    dest.manager.next_output_byte = dest.buffer.data();
    dest.manager.free_in_buffer = dest.buffer.size();
}
void flushFileDest(j_compress_ptr ptr, qsizetype size) {
    auto &dest = *reinterpret_cast<FileDest *>(ptr->dest);
    if (dest.file->write(reinterpret_cast<const char *>(dest.buffer.data()), size) != size) {
        auto &err = *reinterpret_cast<JpegError *>(ptr->err);
        std::snprintf(err.message, sizeof(err.message), "Could not write JPEG output");
        std::longjmp(err.recovery, 1);
    }
}
boolean emptyFileDest(j_compress_ptr ptr) {
    flushFileDest(ptr, qsizetype(reinterpret_cast<FileDest *>(ptr->dest)->buffer.size()));
    initFileDest(ptr);
    return TRUE;
}
void termFileDest(j_compress_ptr ptr) {
    const auto &dest = *reinterpret_cast<FileDest *>(ptr->dest);
    flushFileDest(ptr, qsizetype(dest.buffer.size() - dest.manager.free_in_buffer));
}

bool keepMarkerOnStrip(unsigned int id, QByteArrayView data) {
    if (id == JPEG_APP0 && data.startsWith(QByteArrayView("JFIF\0", 5))) return true;
    if (id == JPEG_APP0 + 14 && data.startsWith("Adobe")) return true;
    if (id == JPEG_APP0 + 2 && data.startsWith(QByteArrayView("ICC_PROFILE\0", 12))) return true;
    return false;
}

bool isDanglingGainMapMarker(unsigned int id, QByteArrayView data) {
    if (id == JPEG_APP0 + 2) {
        if (data.startsWith(QByteArrayView("MPF\0", 4))) return true;
        if (data.startsWith(QByteArrayView("urn:iso:std:iso:ts:21496:-1\0", 28))) return true;
    }
    if (id == JPEG_APP0 + 1 && data.startsWith("http://ns.adobe.com/")) {
        if (data.contains("hdr-gain-map") || data.contains("hdrgm:") || data.contains("HDRGainMap") ||
            data.contains("Container:Directory"))
            return true;
    }
    return false;
}
} // namespace

Issue compressJpeg(QByteArrayView input, const Plan &plan, const QString &candidate, Report &r,
                   const Cancel &cancel, bool reserved) {
    const PhotoInfo info = structure(input);
    r.dimensions = info.size;
    r.bitDepth = info.depth;
    if (!info.liveIdentifier.isEmpty()) return skipped(u"jpeg_live_component"_s, info.reason);
    if (info.kind == PhotoKind::Browse) return skipped(u"jpeg_motion_payload"_s, info.reason);
    if (info.hdr) return skipped(u"jpeg_hdr"_s, info.reason.isEmpty() ? u"HDR 静态图暂只可浏览"_s : info.reason);
    if (info.kind == PhotoKind::Unknown) return {u"jpeg_structure"_s, info.reason};
    if (!withinImageLimit(quint32(info.size.width()), quint32(info.size.height())))
        return skipped(u"pixel_limit"_s, u"JPEG 尺寸超过本地解码上限"_s);

    struct Session {
        JpegDecompressor dec;
        JpegCompressor enc;
        QFile output;
        FileDest dest{};
    };
    auto s = std::make_unique<Session>();
    if (setjmp(s->dec.err.recovery))
        return cancel.load() ? Issue{} : Issue{u"jpeg_codec"_s, QString::fromLatin1(s->dec.err.message)};
    if (setjmp(s->enc.err.recovery))
        return cancel.load() ? Issue{} : Issue{u"jpeg_codec"_s, QString::fromLatin1(s->enc.err.message)};

    s->dec.init(cancel);
    auto &d = s->dec.d;
    jpeg_mem_src(&d, reinterpret_cast<const unsigned char *>(input.data()), input.size());
    for (int m = JPEG_APP0; m <= JPEG_APP0 + 15; ++m) jpeg_save_markers(&d, m, 65535);
    jpeg_save_markers(&d, JPEG_COM, 65535);

    if (jpeg_read_header(&d, TRUE) != JPEG_HEADER_OK || !withinImageLimit(d.image_width, d.image_height))
        return {u"jpeg_structure"_s, u"无法读取 JPEG 文件头"_s};
    r.dimensions = {int(d.image_width), int(d.image_height)};
    r.bitDepth = d.data_precision;
    if (d.data_precision == 8 &&
        (d.jpeg_color_space == JCS_RGB || d.jpeg_color_space == JCS_CMYK || d.jpeg_color_space == JCS_YCCK)) {
        const bool isCmyk = d.jpeg_color_space == JCS_CMYK || d.jpeg_color_space == JCS_YCCK;
        s.reset();
        QStringList losses = info.properties;
        if (isCmyk) losses << u"CMYK 转为 sRGB（附 sRGB ICC）"_s;
        if (info.orientation != 1) losses << u"方向标记改为已旋转的像素"_s;
        losses.removeDuplicates();
        losses.sort();
        const auto fallback = makePhotoPlan(Format::Jpeg, Format::Jpeg, false, plan.jpegQuality,
                                            std::move(losses), 0, plan.options, plan.skipIfLarger);
        if (!fallback) return skipped(u"jpeg_variant"_s, u"无法为当前 JPEG 构造兼容重编码路线"_s);
        return compressPhoto(input, *fallback, candidate, r, cancel, reserved);
    }
    if (d.data_precision != 8 || (d.jpeg_color_space != JCS_GRAYSCALE && d.jpeg_color_space != JCS_YCbCr))
        return skipped(u"jpeg_variant"_s, u"原格式直压仅处理 8 位灰度与 YCbCr JPEG"_s);

    s->output.setFileName(runtime::fileApiPath(candidate));
    if (!s->output.open(QIODevice::WriteOnly | (reserved ? QIODevice::Truncate : QIODevice::NewOnly)))
        return {u"file_write"_s, u"无法创建 JPEG 临时成品"_s};

    d.out_color_space = d.jpeg_color_space;
    d.do_fancy_upsampling = FALSE;
    jpeg_start_decompress(&d);

    s->enc.init(cancel);
    auto &c = s->enc.c;
    s->dest.file = &s->output;
    s->dest.manager.init_destination = initFileDest;
    s->dest.manager.empty_output_buffer = emptyFileDest;
    s->dest.manager.term_destination = termFileDest;
    c.dest = &s->dest.manager;
    c.image_width = d.output_width;
    c.image_height = d.output_height;
    c.input_components = d.output_components;
    c.in_color_space = d.out_color_space;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, plan.jpegQuality, TRUE);
    c.optimize_coding = TRUE;
    c.write_JFIF_header = FALSE;
    c.write_Adobe_marker = FALSE;
    for (int i = 0; i < c.num_components; ++i) {
        c.comp_info[i].component_id = d.comp_info[i].component_id;
        c.comp_info[i].h_samp_factor = d.comp_info[i].h_samp_factor;
        c.comp_info[i].v_samp_factor = d.comp_info[i].v_samp_factor;
    }
    jpeg_start_compress(&c, TRUE);
    bool strippedGainMap = false, strippedContainerXmp = false;
    for (auto *m = d.marker_list; m; m = m->next) {
        const QByteArrayView payload(reinterpret_cast<const char *>(m->data), qsizetype(m->data_length));
        if (isDanglingGainMapMarker(m->marker, payload)) {
            strippedGainMap = true;
            if (m->marker == JPEG_APP0 + 1 && payload.startsWith("http://ns.adobe.com/"))
                strippedContainerXmp = true;
            continue;
        }
        if (plan.options.stripCapture && !keepMarkerOnStrip(m->marker, payload)) continue;
        jpeg_write_marker(&c, int(m->marker), m->data, m->data_length);
    }

    const auto row = d.mem->alloc_sarray(reinterpret_cast<j_common_ptr>(&d), JPOOL_IMAGE,
                                         d.output_width * d.output_components, 1);
    while (d.output_scanline < d.output_height && !cancel.load()) {
        if (jpeg_read_scanlines(&d, row, 1) != 1 || jpeg_write_scanlines(&c, row, 1) != 1)
            return {u"jpeg_codec"_s, u"JPEG 像素行读写失败"_s};
    }
    if (cancel.load()) return {};
    if (!jpeg_finish_decompress(&d)) return {u"jpeg_codec"_s, u"JPEG 未能完整解码至结尾"_s};
    jpeg_finish_compress(&c);
    if (!s->output.flush()) return {u"file_write"_s, u"无法写完 JPEG 临时成品"_s};
    r.outputBytes = s->output.size();
    s->output.close();

    if ((info.properties.contains(u"HDR 增益图"_s) || strippedGainMap) &&
        !r.accommodations.contains(u"HDR 增益图"_s))
        r.accommodations << u"HDR 增益图"_s;
    if (strippedContainerXmp && !plan.options.stripCapture &&
        !r.accommodations.contains(u"关联容器／XMP 元数据"_s))
        r.accommodations << u"关联容器／XMP 元数据"_s;
    passed(r, u"jpeg_structure"_s, u"单图 JPEG 结构正常"_s);
    passed(r, u"source_decode"_s, u"源 JPEG 完整解码"_s);
    passed(r, u"output_decode"_s, u"JPEG 编码完成"_s);
    passed(r, u"jpeg_geometry_color"_s, u"尺寸、8 位色彩空间与色度取样保持不变"_s);
    const QString metaDetail = plan.options.stripCapture
        ? u"已剥离拍摄元数据，保留色彩标记"_s
        : strippedContainerXmp
            ? u"已保留 EXIF／ICC 标记，并移除关联容器／增益图 XMP 标记"_s
            : strippedGainMap
                ? u"已保留 EXIF／ICC／应用标记，并移除失效增益图／MPF 标记"_s
                : u"已保留 EXIF／ICC／应用标记"_s;
    passed(r, u"jpeg_metadata"_s, metaDetail);
    return {};
}
} // namespace phoneshrink::image::detail
