#pragma once
#include "image/image.h"
#include <QImage>

namespace phoneshrink::image {
enum class PhotoKind { Unknown, Still, Collection, Raw, Browse };
enum class ColorModel { Unknown, Rgb, Gray, Cmyk };
struct PhotoInfo {
    Format format = Format::Unknown;
    PhotoKind kind = PhotoKind::Unknown;
    QSize size;
    QSize pixelsPerMetre;
    int depth = 0, pages = 0, orientation = 1;
    bool alpha = false, hdr = false, icc = false;
    QString reason;
    QByteArray liveIdentifier;
    QStringList properties;
    ColorModel colorModel = ColorModel::Unknown;
    ColorModel iccModel = ColorModel::Unknown;
    qint64 rasterBytes = 0;
};
struct PhotoPreview {
    PhotoInfo info;
    QImage frame;
    bool colorLimited = false;
};
struct AssetValidation {
    bool valid = false;
    QString reason;
};
PhotoInfo inspectPhoto(QByteArrayView);
PhotoInfo inspectPhoto(QByteArrayView, const Cancel &);
PhotoInfo inspectPhotoFile(const QString &, const Cancel &);
PhotoPreview photoPreview(QByteArrayView, QSize);
PhotoPreview photoPreview(QByteArrayView, QSize, const Cancel &);
QString photoTargetIssue(const PhotoInfo &, Format target, bool lossless, const PhotoOptions &options = {});
AssetValidation validatePhotoAsset(const QString &path, Format expectedFormat, const Cancel &);
QString describePhoto(const PhotoInfo &);
QStringList photoLosses(const PhotoInfo &, Format);
inline QStringList photoOptionChanges(QStringList changes, const PhotoInfo &i, const PhotoOptions &options) {
    const auto oriented = i.orientation >= 5 ? i.size.transposed() : i.size;
    const auto output = options.outputSize(oriented);
    if (output.isValid() && oriented != output)
        changes << QStringLiteral("尺寸从 %1×%2 缩到 %3×%4")
                       .arg(oriented.width()).arg(oriented.height()).arg(output.width()).arg(output.height());
    if (options.stripCapture)
        changes << QStringLiteral("成品不保留内嵌的拍摄、定位和描述信息");
    changes.sort();
    return changes;
}
}
