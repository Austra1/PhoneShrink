#pragma once

#include <QByteArrayView>
#include <QJsonObject>
#include <QList>
#include <QSize>
#include <QString>
#include <QStringList>
#include <atomic>
#include <optional>

namespace phoneshrink::image {

enum class Format { Unknown, Jpeg, Png, Gif, WebP, Bmp, Tiff, Heif, Avif, Raw };
enum class Preset { High, Balanced, Compact, Lossless };
enum class PhotoEffort { Balanced, Fast, Smaller };

struct PhotoOptions {
    PhotoEffort effort = PhotoEffort::Balanced;
    int longEdge = 0;
    bool stripCapture = false;
    bool editsContent() const { return longEdge || stripCapture; }
    bool advanced() const { return effort != PhotoEffort::Balanced || editsContent(); }
    bool operator==(const PhotoOptions &) const = default;
    bool validFor(Format = Format::Unknown) const {
        return (effort == PhotoEffort::Balanced || effort == PhotoEffort::Fast || effort == PhotoEffort::Smaller) &&
               (!longEdge || (longEdge >= 256 && longEdge <= 16384));
    }
    void write(QJsonObject &json) const {
        if (effort != PhotoEffort::Balanced) json["effort"] = int(effort);
        if (longEdge) json["longEdge"] = longEdge;
        if (stripCapture) json["stripCapture"] = true;
    }
    static std::optional<PhotoOptions> read(const QJsonObject &json) {
        const int effort = json["effort"].toInt(json.contains("effort") ? -1 : 0);
        const int edge = json["longEdge"].toInt(json.contains("longEdge") ? -1 : 0);
        if (effort < 0 || effort > 2 || (json.contains("stripCapture") && !json["stripCapture"].isBool())) return {};
        const PhotoOptions options{PhotoEffort(effort), edge, json["stripCapture"].toBool()};
        return options.validFor() ? std::optional(options) : std::nullopt;
    }
    QSize outputSize(QSize size) const {
        if (!size.isValid() || !longEdge || qMax(size.width(), size.height()) <= longEdge) return size;
        const auto longest = qMax(size.width(), size.height());
        return {qMax(1, int(qint64(size.width()) * longEdge / longest)),
                qMax(1, int(qint64(size.height()) * longEdge / longest))};
    }
};

enum class Status { Verified, Skipped, Failed, Cancelled };
using Cancel = std::atomic_bool;

Format sniffFormat(QByteArrayView);
QString formatName(Format);
QString outputName(Format);

struct Plan {
    Format format;
    Preset preset;
    int ruleVersion, jpegQuality;
    QString backend, verifier;
    Format output = Format::Unknown;
    QStringList accommodations;
    quint32 matte = 0;
    PhotoOptions options{};
    bool skipIfLarger = true;
    Format outputFormat() const { return output == Format::Unknown ? format : output; }
    bool optimizesPng() const {
        return format == Format::Png && (ruleVersion == 1 ||
               (ruleVersion == 3 && output == Format::Png && !options.editsContent()));
    }
    bool operator==(const Plan &) const = default;
    QJsonObject toJson() const;
    static std::optional<Plan> fromJson(const QJsonObject &);
};

std::optional<Plan> makePlan(Format, Preset);
std::optional<Plan> makePhotoPlan(Format source, Format output, bool lossless, int quality,
                                  QStringList accommodations = {}, quint32 matte = 0, PhotoOptions options = {},
                                  std::optional<bool> skipIfLarger = std::nullopt);

struct Check {
    QString id, detail;
    bool passed;
};
struct Report {
    Format format = Format::Unknown;
    Status status = Status::Failed;
    QString code, detail;
    QString sourceDescription, outputDescription;
    QStringList accommodations;
    QSize dimensions;
    int bitDepth = 0;
    qint64 sourceBytes = 0, outputBytes = 0;
    QList<Check> checks;
    QJsonObject toJson() const;
};
struct Result {
    Report report;
    QString path;
    bool verified() const { return report.status == Status::Verified && !path.isEmpty(); }
};
struct Tools {
    QString oxipng;
    static Tools locate();
};
class Engine {
public:
    explicit Engine(Tools tools = Tools::locate());
    Result compress(const QString &source, const Plan &, const QString &workDirectory, const Cancel &) const;
private:
    Tools tools;
};
}
