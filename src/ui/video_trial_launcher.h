#pragma once
#include "ui/image_trial_dialog.h"
#include <QObject>
#include <QPointer>
#include <functional>

class QWidget;
namespace phoneshrink {
template<class> struct TestAccess;
class Browser;

class VideoTrialLauncher final : public QObject {
    Q_OBJECT
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    VideoTrialLauncher(Browser &browser, queue::Source &trialSource, media::Tools tools, QObject *parent = nullptr);
    ~VideoTrialLauncher() override;
    bool active() const { return bool(window); }
    bool pulling() const { return pull.isActive(); }
    bool busy() const;
    QWidget *widget() const { return window; }
    void setScratchDirectory(QString dir);
    QString resolvedScratchDirectory() const;
    bool closeWindow();
    void cancelIfPulling();
    void launch(const TrialSourceRef &input, const media::Settings &snapshot, const media::Capabilities &caps,
                std::function<bool(const TrialSourceRef &)> isFresh, std::function<bool()> queueBusy,
                std::function<void(media::Settings)> onApply,
                std::function<void(const TrialSourceRef &, media::Info)> onInspected, std::function<void()> onStateChanged);
private:
    void openDesk(const TrialSourceRef &input, const media::Settings &snapshot, const media::Capabilities &caps,
                  const QString &name, const QString &path, std::shared_ptr<QTemporaryDir> owned, bool reused,
                  const QString &dataDirectory,
                  std::function<void(media::Settings)> onApply,
                  std::function<void(const TrialSourceRef &, media::Info)> onInspected, std::function<void()> onStateChanged);

    Browser &browser;
    TrialPullHandle pull;
    media::Tools tools;
    QString scratchDir;
    QPointer<QWidget> window;
};
}
