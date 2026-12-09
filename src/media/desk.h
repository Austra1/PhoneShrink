#pragma once
#include "media/media.h"
#include <QWidget>
class QComboBox;
class QLabel;
class QPushButton;

namespace phoneshrink::appearance {
class SegmentedGroup;
class SettingsCard;
}

namespace phoneshrink::media {
enum class PathMode { OpenVideo, SaveFile, Directory, OpenFile };
QString choosePath(QWidget *, const QString &initial, const QString &project, PathMode,
                   const QString &caption = {}, const std::function<QString(const QString &directory)> &suggestName = {},
                   const QString &filter = {});
std::optional<Settings> editAdvanced(QWidget *, Settings, const Capabilities &, bool includePlayer = false);
QJsonObject readPresets(const QString &workspace);
QString qualityLabel(int level);
QString playerLabel(Player);
QString settingsSummary(const Settings &);
QString frameChoice(const Settings &);
QString fpsChoice(int peak);
QString qualityChoice(const Settings &, const QString &encoder);
QString planSummary(const Info &, const Plan &);

class QuickPanel final : public QWidget {
public:
    QuickPanel(QWidget *, std::function<void(Settings)>);
    void sync(const Settings &, const Capabilities &, const QJsonObject &presets);
private:
    Settings settings;
    QJsonObject presets;
    std::function<void(Settings)> change;
    QList<QPushButton *> shortcuts;
    QComboBox *frame, *fps, *quality, *phone, *saved;
    QLabel *matching;
    appearance::SegmentedGroup *segmented = nullptr;
    appearance::SettingsCard *card = nullptr;
    QWidget *phoneRow = nullptr;
    QWidget *savedRow = nullptr;
};

QSize playWindowSize(const QJsonObject &videoStream, const QSize &availableScreen);

QWidget *createTrialDesk(QWidget *parent, const Tools &, const Capabilities &, const Settings &,
                         const QString &name, const QString &path, std::shared_ptr<QTemporaryDir> owned,
                         std::function<void(Settings)> apply, bool quick = true,
                         std::function<void(Info)> inspected = {}, QString dataDirectory = {});
bool trialDeskBusy(const QWidget *);
void setTrialDeskDataDirectory(QWidget *, QString dataDirectory);
}
