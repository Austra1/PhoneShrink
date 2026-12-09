#pragma once
#include "image/photo.h"
#include <QWidget>

class QComboBox;
class QCheckBox;
class QSpinBox;
class QToolButton;

namespace phoneshrink {
namespace appearance { class SettingsCard; }
struct PhotoCompression {
    image::Format format = image::Format::Unknown;
    bool lossless = false;
    int quality = 85;
    quint32 matte = 0; // Explicit JPEG: 0 asks when the source has transparency.
    image::Preset jpegPreset = image::Preset::Balanced;
    image::PhotoOptions options{};
    QJsonObject toJson() const;
    static std::optional<PhotoCompression> fromJson(const QJsonObject &);
};

struct PhotoDecision {
    std::optional<QJsonObject> plan;
    QString caption, reason;
    QStringList losses;
    bool browse = false;
};

image::Format photoFormatFromName(QByteArrayView name);
PhotoDecision decidePhotoFromInfo(const image::PhotoInfo &info, const QByteArray &name, PhotoCompression choice);
PhotoDecision decidePhotoByName(const QByteArray &name, PhotoCompression choice, image::Format knownFormat = image::Format::Unknown);

class PhotoSettingsFields final : public QWidget {
public:
    PhotoSettingsFields(QWidget *owner, const char *objectPrefix, bool explicitFormats = true);
    PhotoCompression value() const;
    void setValue(const PhotoCompression &);
    QComboBox *format, *mode, *jpeg;
    QSpinBox *quality;
    QCheckBox *stripCapture;
private:
    appearance::SettingsCard *primaryCard = nullptr;
    appearance::SettingsCard *advancedCard = nullptr;
    QWidget *formatRow = nullptr, *jpegRow = nullptr, *modeRow = nullptr, *qualityRow = nullptr, *matteRow = nullptr, *effortRow = nullptr;
    QComboBox *matte;
    QComboBox *effort, *longEdge;
    QToolButton *advanced;
    QWidget *advancedBody;
    bool explicitFormats;
    void formatsChanged();
    void sync();
    void updateAdvancedIcon();
};
}
