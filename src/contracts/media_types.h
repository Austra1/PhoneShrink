#pragma once
#include "contracts/catalog.h"
#include <QByteArrayView>
#include <QStringView>
#include <array>
#include <optional>
#include <string_view>

namespace phoneshrink {
inline constexpr std::array<std::string_view, 18> kVideoExtensions{
    "mp4", "m4v", "mov", "mkv", "webm", "avi", "3gp", "3g2", "ts",
    "mts", "m2ts", "mpg", "mpeg", "wmv", "flv", "ogv", "rm", "rmvb"
};
inline constexpr std::array<std::string_view, 28> kImageExtensions{
    "jpg", "jpeg", "png", "apng", "heic", "heif", "hif", "avif", "webp", "gif", "bmp", "tif", "tiff",
    "dng", "arw", "cr2", "cr3", "nef", "nrw", "orf", "raf", "rw2", "pef", "srw", "raw", "rwl", "x3f", "mpo"
};
inline constexpr std::array<std::string_view, 14> kRawExtensions{
    "dng", "arw", "cr2", "cr3", "nef", "nrw", "orf", "raf", "rw2", "pef", "srw", "raw", "rwl", "x3f"
};
inline constexpr std::array<std::string_view, 3> kPrunedAndroidSubdirs{"data", "obb", "sandbox"};

inline bool asciiEqualsIgnoreCase(QByteArrayView a, std::string_view b) {
    if (qsizetype(b.size()) != a.size()) return false;
    for (qsizetype i = 0; i < a.size(); ++i) {
        char ca = a[i], cb = b[size_t(i)];
        if (ca >= 'A' && ca <= 'Z') ca = char(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = char(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return true;
}
inline bool asciiEqualsIgnoreCase(QStringView a, std::string_view b) {
    if (qsizetype(b.size()) != a.size()) return false;
    for (qsizetype i = 0; i < a.size(); ++i) {
        char16_t ca = a[i].unicode();
        char cb = b[size_t(i)];
        if (ca >= u'A' && ca <= u'Z') ca = char16_t(ca + (u'a' - u'A'));
        if (cb >= 'A' && cb <= 'Z') cb = char(cb + ('a' - 'A'));
        if (ca != char16_t(static_cast<unsigned char>(cb))) return false;
    }
    return true;
}

template<size_t N>
inline bool containsExtension(const std::array<std::string_view, N> &list, QByteArrayView ext) {
    for (const auto item : list)
        if (asciiEqualsIgnoreCase(ext, item)) return true;
    return false;
}
template<size_t N>
inline bool containsExtension(const std::array<std::string_view, N> &list, QStringView ext) {
    for (const auto item : list)
        if (asciiEqualsIgnoreCase(ext, item)) return true;
    return false;
}

inline QByteArrayView pathExtension(QByteArrayView path) {
    const auto dot = path.lastIndexOf('.');
    const auto slash = path.lastIndexOf('/');
    return dot > slash + 1 ? path.sliced(dot + 1) : QByteArrayView{};
}
inline QStringView nameExtension(QStringView name) {
    const auto dot = name.lastIndexOf(u'.');
    const auto slash = name.lastIndexOf(u'/');
    return dot > slash + 1 ? name.sliced(dot + 1) : QStringView{};
}

inline bool isVideoExtension(QByteArrayView ext) { return containsExtension(kVideoExtensions, ext); }
inline bool isImageExtension(QByteArrayView ext) { return containsExtension(kImageExtensions, ext); }
inline bool isRawExtension(QByteArrayView ext) { return containsExtension(kRawExtensions, ext); }
inline bool isVideoExtension(QStringView ext) { return containsExtension(kVideoExtensions, ext); }
inline bool isImageExtension(QStringView ext) { return containsExtension(kImageExtensions, ext); }
inline bool isRawExtension(QStringView ext) { return containsExtension(kRawExtensions, ext); }

inline bool isTrashedFileName(QByteArrayView path) {
    const auto slash = path.lastIndexOf('/');
    const auto leaf = slash >= 0 ? path.sliced(slash + 1) : path;
    return leaf.size() >= 9 && asciiEqualsIgnoreCase(leaf.first(9), ".trashed-");
}
inline bool isTrashedFileName(QStringView name) {
    const auto slash = name.lastIndexOf(u'/');
    const auto leaf = slash >= 0 ? name.sliced(slash + 1) : name;
    return leaf.size() >= 9 && asciiEqualsIgnoreCase(leaf.first(9), ".trashed-");
}

inline std::optional<MediaKind> mediaKindForName(QByteArrayView path) {
    if (isTrashedFileName(path)) return std::nullopt;
    const auto ext = pathExtension(path);
    if (isVideoExtension(ext)) return MediaKind::Video;
    if (isImageExtension(ext)) return MediaKind::Image;
    return std::nullopt;
}
inline std::optional<MediaKind> mediaKindForName(QStringView name) {
    if (isTrashedFileName(name)) return std::nullopt;
    const auto ext = nameExtension(name);
    if (isVideoExtension(ext)) return MediaKind::Video;
    if (isImageExtension(ext)) return MediaKind::Image;
    return std::nullopt;
}

inline bool isPrunedAndroidSubdir(QStringView name) {
    return containsExtension(kPrunedAndroidSubdirs, name);
}
inline bool isPrunedAndroidSubdir(QByteArrayView name) {
    return containsExtension(kPrunedAndroidSubdirs, name);
}
inline bool isPrunedFolderName(QStringView name, bool inAndroidRoot) {
    return name.startsWith(u'.') || (inAndroidRoot && isPrunedAndroidSubdir(name));
}
inline bool isPrunedRelativePath(QByteArrayView relative) {
    qsizetype pos = 0;
    int depth = 0;
    bool inAndroidRoot = false;
    while (pos < relative.size()) {
        const auto slash = relative.indexOf('/', pos);
        if (slash < 0) break; // Directory pruning applies to directory components only.
        const auto segment = relative.sliced(pos, slash - pos);
        if (segment.startsWith('.')) return true;
        if (depth == 0) inAndroidRoot = asciiEqualsIgnoreCase(segment, "Android");
        else if (depth == 1 && inAndroidRoot && isPrunedAndroidSubdir(segment)) return true;
        pos = slash + 1;
        ++depth;
    }
    return false;
}
}
