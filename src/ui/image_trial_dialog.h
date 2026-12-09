#pragma once
#include "image/preview.h"
#include "media/media.h"
#include "queue/queue.h"
#include "ui/mtp_browse.h"
#include "ui/photo_settings.h"
#include <QDialog>
#include <QPointer>
#include <QTemporaryDir>
#include <functional>
#include <memory>

class QFutureWatcherBase;
class QLabel;
class QMessageBox;
class QProgressBar;
class QPushButton;
class QTimer;

namespace phoneshrink {
namespace appearance {
class CalloutBanner;
class StatusBadge;
}
class Browser;

struct TrialSourceRef {
    quint64 bytes = 0;
    QByteArray name;
    std::optional<BrowseSelection> adb;
    std::optional<MtpPick> mtp;
};

struct TrialPullHandle {
    struct State {
        quint64 seq = 0;
        bool alive = true;
        bool active = false;
        bool adbPull = false;
        mtp::Ticket mtpPull;
    };
    Browser &browser;
    queue::Source &source;
    std::shared_ptr<State> state;
    TrialPullHandle(Browser &b, queue::Source &s) : browser(b), source(s), state(std::make_shared<State>()) {}
    ~TrialPullHandle();
    bool isActive() const { return state && state->active; }
    void stop();
    void start(const TrialSourceRef &in, MediaKind kind, const QString &dst,
               std::function<void(quint64, quint64)> onProgress, std::function<void(queue::PullResult)> onDone);
};

class ImageTrialDialog final : public QDialog {
    Q_OBJECT
public:
    ImageTrialDialog(Browser &browser, queue::Source &trialSource, media::Tools tools,
                     std::shared_ptr<const queue::ImageProcessor> codec, QString exportDir,
                     TrialSourceRef input, PhotoCompression choice,
                     std::function<bool(const TrialSourceRef &)> isFresh,
                     std::function<bool()> queueBusy, std::function<void()> stateChanged,
                     QString scratchDir = {});
    ~ImageTrialDialog() override;
    bool pulling() const { return pull.isActive(); }
    bool working() const { return worker != nullptr; }
    bool prompting() const { return promptActive; }
    bool hasVerifiedOutput() const { return !verifiedPath.isEmpty(); }
    const QJsonObject &verifiedPlan() const { return verifiedPlanJson; }
    QPointer<QMessageBox> activePrompt() const { return prompt; }
    void cancelIfPulling() { if (pull.isActive()) reject(); }
    void updateConnectionNotice(bool connected);
private:
    void detachWorker();
    void fail(const QString &text);
    void onPulled(queue::PullResult result);
    void inspectPulled();
    void runCompression(QJsonObject plan);
    void saveOutput();

    Browser &browser;
    TrialPullHandle pull;
    media::Tools tools;
    std::shared_ptr<const queue::ImageProcessor> codec;
    QString exportDir, scratchDir, sourcePath, verifiedPath;
    TrialSourceRef input;
    PhotoCompression choice;
    std::function<bool(const TrialSourceRef &)> isFresh;
    std::function<bool()> queueBusy;
    std::function<void()> stateChanged;
    std::shared_ptr<QTemporaryDir> owned;
    std::shared_ptr<image::Cancel> cancel;
    bool promptActive = false;
    QPointer<QFutureWatcherBase> worker;
    QPointer<QMessageBox> prompt;
    QTimer *spaceTimer = nullptr;
    appearance::CalloutBanner *statusBanner = nullptr, *localNoticeBanner = nullptr, *colorNoticeBanner = nullptr;
    appearance::StatusBadge *originalBadge = nullptr, *compressedBadge = nullptr;
    QLabel *description = nullptr, *status = nullptr, *localNotice = nullptr, *original = nullptr, *compressed = nullptr, *colorNotice = nullptr;
    QWidget *comparison = nullptr;
    QProgressBar *meter = nullptr;
    QPushButton *detail = nullptr, *save = nullptr, *closeBtn = nullptr;
    QJsonObject verifiedPlanJson;
    queue::Stamp verifiedStamp;
};
}
