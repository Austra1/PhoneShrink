#pragma once
#include "queue/queue.h"
#include "ui/photo_settings.h"
#include <QList>
#include <functional>

class QWidget;

namespace phoneshrink {
struct PhotoBatchRow {
    QByteArray key;
    QByteArray name;
    image::Format sourceFormat = image::Format::Unknown;
    PhotoDecision decision;
};

bool runPhotoBatchDialog(QWidget *parent, queue::OutputMode mode, const PhotoCompression &chosen,
                         QList<PhotoBatchRow> &rows, const QList<queue::ExportIssue> &issues,
                         const std::function<PhotoDecision(const PhotoBatchRow &, const PhotoCompression &)> &decide,
                         bool individual = true, bool keepBackup = true);
}
