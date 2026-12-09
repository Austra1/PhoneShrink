#pragma once
#include "media/media.h"
#include <QWidget>

namespace phoneshrink::media {
// The dialog owns the editor widget. A missing value means the draft needs a correction.
struct PresetEditor {
    QWidget *widget;
    std::function<std::optional<QJsonObject>()> value;
};
struct PresetSection {
    QString title, fileName, example;
    QJsonObject current, builtIns;
    std::function<bool(const QJsonObject &)> valid;
    std::function<PresetEditor(QWidget *, const QJsonObject &)> edit;
    std::function<void(const QJsonObject &)> apply;
    QString applyLabel{};
};
QJsonObject readPresetFile(const QString &workspace, const QString &fileName,
                           const std::function<bool(const QJsonObject &)> &valid);
void managePresetSections(QWidget *, const QString &workspace, QList<PresetSection>, int first=0);
PresetSection videoPresetSection(const Settings &,const Capabilities &,std::function<void(Settings)> apply={},
                                 const QString &applyLabel={});
}
