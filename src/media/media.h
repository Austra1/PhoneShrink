#pragma once
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QSize>
#include <QStringList>
#include <QTemporaryDir>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>

namespace phoneshrink::media {

struct Tools {
    QString root, workspace, ffmpeg, ffprobe, ffplay, workRoot{};
    static Tools locate();
    QProcessEnvironment environment() const;
    QString launchIssue() const;
    bool ready() const;
};

enum class Player { Local, Modern, Compatible };
enum class Audio { Compatible, Copy, AAC, None };
enum class Tracks { All, First };
enum class Phone { Ask, Limit, Preserve };
enum class Validation { Quick };
inline constexpr int PresetCompact = 2, PresetBalanced = 3, PresetHigh = 5;

struct Settings {
    Player player = Player::Modern;
    QString encoder, encoderPreset, adapter;
    bool cudaDecode = false;
    int qualityLevel = PresetBalanced, qualityValue = -1, videoKbps = 0;
    int frameBox = 0, peakFps = 0, depth = 0;
    Audio audio = Audio::Compatible;
    Tracks tracks = Tracks::All;
    int audioKbps = 128, minimumPercent = 0;
    bool subtitles = true, metadata = true, skipIfLarger = true, reuseQuickOutput = false;
    Phone phone = Phone::Ask;
    Validation validation = Validation::Quick;
    bool sdr4208 = false, stereoAac = false, confirmedTracks = false;
    QList<int> omitSubtitles;
    bool compatibility() const { return sdr4208 || stereoAac || confirmedTracks || !omitSubtitles.isEmpty(); }
    QJsonObject toJson() const;
    static std::optional<Settings> fromJson(const QJsonObject &);
};
Settings withQuickPreset(Settings, int level);
std::optional<int> quickPreset(const Settings &);
int qualitySteps(const QString &encoder);
bool phoneChoiceNeeded(const Settings &);

struct Capability {
    QString encoder, gpu, detail;
    bool available = false, cudaDecode = false;
    QString adapter{};
    bool supports10Bit = false;
    bool supportsQvbr = false;
};
using Capabilities = QList<Capability>;

struct Info {
    QString path, error;
    qint64 bytes = 0;
    double duration = 0;
    QDateTime modified;
    QJsonObject format;
    QList<QJsonObject> streams;
    QJsonArray chapters;
    QJsonObject video() const;
    QList<QJsonObject> tracksOf(const QString &type) const;
    bool ok() const { return error.isEmpty() && !video().isEmpty(); }
};

struct TrackPlan { int index; QString codec; bool copy; int sampleRate = 0, channels = 0; };
struct Plan {
    QString error, encoder, encoderPreset, codec, inputCodec, pixelFormat, outputPixelFormat, sar, avcProfile;
    QStringList notes, changes, reviewChanges;
    Settings settings;
    QSize dimensions;
    int cq = 0, videoIndex = -1, maxVideoKbps = 0, targetVideoKbps = 0, peakFps = 0, phoneLevel = 0;
    QList<TrackPlan> audio, subtitles;
    bool deinterlace = false, keepFileModificationTime = true, amfQvbr = false;
    QString encodeAdapter{}, cudaDecodeAdapter{};
    bool valid() const { return error.isEmpty() && videoIndex >= 0; }
};

struct Clip { double start = 0, length = 5; };
struct Progress {
    enum class Stage { Encoding, Validation, Detail };
    QString phase, encoder;
    double elapsed = 0, total = 0, speed = 0;
    qint64 bytes = -1;
    Stage stage = Stage::Encoding;
    std::optional<double> eta() const;
};
using Update = std::function<void(const Progress &)>;
using Cancel = std::atomic_bool;

enum class Verdict { Pass, Fail, Review, Note };
struct Finding { QString name, detail; Verdict verdict; };
struct Report {
    QString error;
    QList<Finding> checks;
    qint64 sourceBytes = 0, outputBytes = 0, encodeMs = 0, validationMs = 0;
    double saving = 0;
    bool cancelled = false, sizePass = false, sourceCfr = true, fullValidationPassed = false, quickCheck = false;
    std::optional<bool> phoneSpecPassed;
    bool mediaValid() const;
    bool needsReview() const;
    QJsonObject toJson() const;
};
struct Result {
    QString error, path;
    Report report;
    std::shared_ptr<QTemporaryDir> owned;
    std::optional<Clip> clip;
    double encoderSpeed = 0;
    std::optional<qint64> trialSourceVideoBytes{}, trialOutputVideoBytes{};
    bool finished() const { return error.isEmpty() && !path.isEmpty(); }
};

class Engine {
public:
    explicit Engine(Tools tools) : tools(std::move(tools)) {}
    Capabilities detect(Cancel &) const;
    Info inspect(const QString &path, Cancel &) const;
    Plan makePlan(const Info &, const Settings &, const Capabilities &) const;
    Result encode(const Info &, const Plan &, std::optional<Clip>, Cancel &, Update = {},
                  std::function<void()> beforeValidation = {}, const QString &dataDirectory = {}) const;
    Report validate(const Info &, const Plan &, const QString &output, Cancel &, Update = {}) const;
    QByteArray still(const QString &path, const QString &codec, double second, Cancel &, QString &error,
                     bool originalPixels = false, QSize maxSize = {}, int videoIndex = -1) const;
private:
    Tools tools;
};

QStringList localInput();
QString codecLabel(const QString &encoder);
QString capabilityLabel(const Capability &);
QString summarizeProbeFailure(const QString &message, int maxChars = 600);
const Capability *encoderCapability(const Settings &resolved, const Capabilities &);
QString recommendedEncoder(Player, const Capabilities &);
QString encoderIssue(Player, const QString &encoder, const Capabilities &);
Settings resolveSettings(const Settings &, const Capabilities &);
QString settingsIssue(const Settings &, const Capabilities &);
QString phoneQualityIssue(const Settings &, const QString &encoder);
QString qualityValueText(const QString &encoder, int value);
QString number(double);
QString trialReadInterval(double start, double seconds);
}
