#pragma once

#include "image/image.h"
#include <QImage>

namespace phoneshrink::image {
struct PreviewFrames {
    QImage fit, detail;
    bool colorLimited=false;
};
// Read only a small fitted view and the center's original pixels from one verified local image.
PreviewFrames readPreview(const QString &path,Format,QSize fitBox,QSize detailBox,const Cancel &);
}
