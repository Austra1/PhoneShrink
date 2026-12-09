#pragma once
#include <QBuffer>
#include <QByteArray>
#include <QColor>
#include <QImage>
#include <QPainter>

namespace phoneshrink::test_fixtures {

inline QByteArray tinyPngBytes(int w = 4, int h = 4, QColor fill = QColor(40, 120, 210)) {
    QImage img(w, h, QImage::Format_RGBA8888);
    img.fill(fill);
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return out;
}

inline QByteArray tinyGifBytes() {
    // Minimal valid 1x1 GIF89a image (35 bytes).
    return QByteArray::fromHex("47494638396101000100800000ffffff0000002c00000000010001000002024401003b");
}

inline QByteArray makeJpegBytes(int w = 96, int h = 72, int quality = 90) {
    QImage img(w, h, QImage::Format_RGB32);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            img.setPixelColor(x, y, QColor((x * 5 + y * 2) % 256, (y * 6 + x) % 256, (x * 3 + 90) % 256));
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "JPEG", quality);
    return out;
}

inline QByteArray makeRgbaPngBytes(int w = 64, int h = 48, bool sixteenBit = false) {
    QImage img(w, h, sixteenBit ? QImage::Format_RGBA64 : QImage::Format_RGBA8888);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.fillRect(0, 0, w / 2, h, QColor(30, 140, 220, 255));
    p.fillRect(w / 2, 0, w - w / 2, h, QColor(220, 80, 40, 140));
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return out;
}

} // namespace phoneshrink::test_fixtures
