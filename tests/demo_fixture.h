#pragma once
#include <QByteArray>

namespace phoneshrink::demoFixture {
inline constexpr int clipCount = 100000;
inline QByteArray firstDirectory(const QByteArray &root) { return root + "/DCIM/春日 日本語"; }
inline QByteArray secondDirectory(const QByteArray &root) { return root + "/Movies/旅程/剪辑"; }
inline QByteArray clipPath(const QByteArray &directory, int i) {
    return directory + "/Clip_" + QByteArray::number(i).rightJustified(6, '0') + ".mp4";
}
inline quint64 clipBytes(int i) { return 200000 + quint64(i) * 4557; }
}
