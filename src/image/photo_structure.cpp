#include "image/photo.h"
#include "image/detail.h"
#include <climits>

namespace phoneshrink::image {
using namespace Qt::StringLiterals;
using namespace detail;
namespace {
uchar byteAt(QByteArrayView v, qsizetype p) { return uchar(v[p]); }
void prop(PhotoInfo &i, const QString &s) { if (!i.properties.contains(s)) i.properties << s; }

struct Box { QByteArrayView type, data; };
bool nextBox(QByteArrayView v, qsizetype &p, Box &box) {
    if (v.size() - p < 8) return false;
    quint64 n = be32(v, p);
    int hdr = 8;
    if (n == 1) { if (v.size() - p < 16) return false; n = qFromBigEndian<quint64>(v.data() + p + 8); hdr = 16; }
    else if (!n) n = quint64(v.size() - p);
    if (n < quint64(hdr) || n > quint64(v.size() - p)) return false;
    box = {v.sliced(p + 4, 4), v.sliced(p + hdr, qsizetype(n) - hdr)};
    p += qsizetype(n);
    return true;
}

bool hasMovieBoxes(QByteArrayView v) {
    qsizetype p = 0; Box b; bool mdat = false, moov = false;
    for (int c = 0; p < v.size() && c < 4096 && nextBox(v, p, b); ++c) {
        if (b.type == "mdat") mdat |= !b.data.isEmpty();
        if (b.type == "moov" && b.data.contains("vide")) moov = true;
        if (mdat && moov) return true;
    }
    return false;
}

bool hasTrailingMp4(QByteArrayView tail) {
    if (tail.size() < 16) return false;
    if (hasMovieBoxes(tail) || (tail.sliced(4, 4) == "ftyp" && be32(tail, 0) >= 16 && quint64(be32(tail, 0)) <= quint64(tail.size())))
        return true;
    constexpr QByteArrayView samsung("MotionPhoto_Data");
    if (const auto m = tail.indexOf(samsung); m >= 0 && hasMovieBoxes(tail.sliced(m + samsung.size()))) return true;
    for (qsizetype pos = 0; pos + 12 <= tail.size(); ) {
        const auto ftyp = tail.indexOf("ftyp", pos);
        if (ftyp < 0) break;
        if (ftyp >= 4 && hasMovieBoxes(tail.sliced(ftyp - 4))) return true;
        pos = ftyp + 4;
    }
    return false;
}

// Lightweight JPEG marker scan: EXIF orientation, Apple Live Photo UUID, HDR gain map, trailing Motion Photo MP4.
// Allows Photoshop APP13, vendor APP3..APP15, single-image camera MPF, and benign trailing zero-padding.
bool scanJpegStructure(QByteArrayView v, PhotoInfo &i) {
    if (v.size() < 4 || v.size() > maxFileBytes || !v.startsWith("\xff\xd8")) return false;
    qsizetype p = 2, extraneous = 0; bool scan = false, entropy = false; int seenOri = 0, segs = 0;
    constexpr qsizetype kMaxExtraneous = 4096;
    while (p < v.size()) {
        if (entropy) { p = v.indexOf('\xff', p); if (p < 0) return false; }
        else if (byteAt(v, p) != 0xff) {
            const qsizetype nextFf = v.indexOf('\xff', p);
            if (nextFf < 0 || nextFf - p > kMaxExtraneous - extraneous) return false;
            extraneous += nextFf - p;
            p = nextFf;
        }
        while (p < v.size() && byteAt(v, p) == 0xff) ++p;
        if (p == v.size()) return false;
        const int m = byteAt(v, p++);
        if (entropy && (!m || (m >= 0xd0 && m <= 0xd7))) continue;
        if (!entropy && m == 0) {
            if (extraneous + 2 > kMaxExtraneous) return false;
            extraneous += 2;
            continue;
        }
        entropy = false;
        if (++segs > 16384) return false;
        if (m == 0xd9) {
            if (!scan || i.size.isEmpty()) return false;
            if (!i.liveIdentifier.isEmpty()) {
                i.kind = PhotoKind::Browse; i.reason = u"EXIF 声明了 Apple Live Photo 内容标识；保护照片组件，只可浏览"_s;
            } else if (hasTrailingMp4(v.sliced(p))) {
                i.kind = PhotoKind::Browse; i.reason = u"JPEG 结束后包含动态照片视频轨道，只可浏览"_s;
            }
            return true;
        }
        if (m < 0xc0 || m == 0xd8 || (m >= 0xd0 && m <= 0xd7) || v.size() - p < 2) return false;
        const auto n = be16(v, p);
        if (n < 2 || n > v.size() - p) return false;
        const auto d = v.sliced(p + 2, n - 2);
        p += n;
        if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {
            if (d.size() < 6 || !i.size.isEmpty()) return false;
            const QSize sofSize(be16(d, 3), be16(d, 1));
            if (sofSize.isEmpty()) return false;
            i.depth = byteAt(d, 0); i.size = sofSize;
        } else if (m == 0xda) {
            entropy = scan = true;
        } else if (m == 0xe1 && d.startsWith(QByteArrayView("Exif\0\0", 6))) {
            const auto tiff = d.sliced(6);
            int orient = 0;
            if (exifOrientation(tiff, orient) && orient != 0) {
                if (seenOri != 0 && seenOri != orient) {
                    i.kind = PhotoKind::Unknown; i.reason = u"JPEG 含冲突的 EXIF 方向标记，无法确认正确方向"_s;
                } else { seenOri = orient; i.orientation = orient; }
            }
            if (const auto live = appleLiveIdentifier(tiff); !live.isEmpty()) i.liveIdentifier = live;
            prop(i, u"EXIF（含拍摄信息、定位及可能的缩略图）"_s);
        } else if (m == 0xe1 && d.startsWith("http://ns.adobe.com/")) {
            if (d.contains("hdr-gain-map") || d.contains("hdrgm:") || d.contains("HDRGainMap") ||
                (d.contains("Container:Directory") && d.contains("GainMap")))
                prop(i, u"HDR 增益图"_s);
            else if (d.contains("Container:Directory"))
                prop(i, u"关联容器／XMP 元数据"_s);
            if (d.contains("BaseRenditionIsHDR=\"True\"") || d.contains("BaseRenditionIsHDR=\"true\"") ||
                d.contains("BaseRenditionIsHDR='True'") || d.contains("BaseRenditionIsHDR='true'") ||
                d.contains("BaseRenditionIsHDR>True<") || d.contains("BaseRenditionIsHDR>true<")) { i.hdr = true; prop(i, u"HDR 增益图"_s); }
            prop(i, u"XMP"_s);
        } else if (m == 0xe2 && d.startsWith(QByteArrayView("ICC_PROFILE\0", 12))) i.icc = true;
        else if (m == 0xe2 && d.startsWith(QByteArrayView("urn:iso:std:iso:ts:21496:-1\0", 28))) prop(i, u"HDR 增益图"_s);
    }
    return false;
}

// Lightweight PNG chunk header scan (no redundant CRC32): detects APNG, HDR chunks, eXIf, pHYs.
bool scanPngStructure(QByteArrayView v, PhotoInfo &i) {
    qsizetype p = 8; bool hasIdat = false, anim = false;
    for (int c = 1; v.size() - p >= 12 && c <= 16000; ++c) {
        const auto n = be32(v, p);
        if (n > quint64(v.size() - p - 12)) return false;
        const auto t = v.sliced(p + 4, 4), d = v.sliced(p + 8, n);
        p += 12 + qsizetype(n);
        if (c == 1 && t != "IHDR") return false;
        if (t == "IHDR") {
            if (c != 1 || n != 13 || !withinImageLimit(be32(d, 0), be32(d, 4))) return false;
            i.size = {int(be32(d, 0)), int(be32(d, 4))}; i.depth = byteAt(d, 8);
            i.alpha = byteAt(d, 9) == 4 || byteAt(d, 9) == 6;
        } else if (t == "IDAT") hasIdat = true;
        else if (t == "IEND") {
            if (n || !hasIdat) return false;
            if (anim) { i.kind = PhotoKind::Browse; i.reason = u"APNG 动画块，只可浏览"_s; }
            return true;
        } else if (t == "tRNS") i.alpha = true;
        else if (t == "acTL" || t == "fcTL" || t == "fdAT") anim = true;
        else if (t == "iCCP") i.icc = true;
        else if (t == "cICP") { if (n != 4) return false; i.hdr |= byteAt(d, 1) == 16 || byteAt(d, 1) == 18; }
        else if (t == "mDCV" || t == "cLLI") {
            if (n != (t == "mDCV" ? 24u : 8u)) return false;
            i.hdr = true; prop(i, u"HDR 亮度元数据"_s);
        } else if (t == "eXIf") {
            int orient = 0; if (exifOrientation(d, orient) && orient > 0) i.orientation = orient;
            if (const auto live = appleLiveIdentifier(d); !live.isEmpty()) {
                i.liveIdentifier = live;
                i.kind = PhotoKind::Browse;
                i.reason = u"EXIF 声明了 Apple Live Photo 内容标识；保护照片组件，只可浏览"_s;
            }
            prop(i, u"EXIF（含拍摄信息、定位及可能的缩略图）"_s);
        } else if (t == "pHYs" && n == 9 && byteAt(d, 8) == 1) {
            const auto x = be32(d, 0), y = be32(d, 4);
            if (x > 0 && y > 0 && x <= INT_MAX && y <= INT_MAX) i.pixelsPerMetre = {int(x), int(y)};
        } else if (t != "PLTE" && !(byteAt(t, 0) & 32)) return false;
    }
    return false;
}

bool scanBmffStructure(QByteArrayView v, PhotoInfo &i) {
    qsizetype p = 0; Box b; bool meta = false, anim = false, motion = false;
    for (int c = 0; p < v.size() && c < 4096 && nextBox(v, p, b); ++c) {
        if (c == 0 && b.type != "ftyp") return false;
        if (b.type == "ftyp") {
            if (c > 0) { motion = true; continue; }
            if (b.data.size() < 8 || b.data.size() % 4) return false;
            for (qsizetype q = 0; q < b.data.size(); q += q == 0 ? 8 : 4) {
                const auto br = b.data.sliced(q, 4);
                anim |= br == "avis" || br == "msf1" || br == "hevc" || br == "hevx" || br == "hevm" || br == "hevs";
            }
        } else if (b.type == "moov" || b.type == "moof") anim = true;
        else if (b.type == "mpvd" || b.type == "sefd") motion = true;
        else if (b.type == "meta") meta = true;
    }
    if (!motion && p < v.size() && hasTrailingMp4(v.sliced(p))) motion = true;
    if (motion || anim) {
        i.kind = PhotoKind::Browse;
        i.reason = motion ? u"HEIF／AVIF 含视频附属盒，只可浏览"_s : u"HEIF／AVIF 含播放轨道或序列，只可浏览"_s;
    }
    return meta || anim || motion;
}
} // namespace

PhotoInfo structure(QByteArrayView v) {
    PhotoInfo i;
    i.format = sniffFormat(v); i.kind = PhotoKind::Still; i.pages = 1;
    bool valid = false;
    switch (i.format) {
    case Format::Gif:  i.kind = PhotoKind::Browse; i.reason = u"GIF 只可浏览"_s; return i;
    case Format::Jpeg: valid = scanJpegStructure(v, i); break;
    case Format::Png:  valid = scanPngStructure(v, i); break;
    case Format::Heif: case Format::Avif: valid = scanBmffStructure(v, i); break;
    case Format::WebP: case Format::Tiff: case Format::Bmp: valid = true; break;
    default: break;
    }
    if (!valid) {
        i.kind = PhotoKind::Unknown;
        i.reason = i.format == Format::Unknown ? u"无法识别实际图片格式"_s
                                               : u"%1 结构损坏、不完整或超出处理上限"_s.arg(formatName(i.format));
    }
    return i;
}
} // namespace phoneshrink::image
