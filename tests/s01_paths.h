#pragma once

#include <QDir>

namespace phoneshrink::tests {
// Keep every path component below the NTFS limit while setting the absolute length.
inline QString directoryAtLength(const QString &parent, qsizetype length) {
    if (length < parent.size()+2) return {};
    auto path=parent;
    while (length-path.size()>121) path+=u'/'+QString(100,u'\u957f');
    return path+u'/'+QString(length-path.size()-1,u'x');
}
}
