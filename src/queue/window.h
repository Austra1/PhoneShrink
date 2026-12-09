#pragma once
#include "queue/queue.h"
#include "ui/appearance/theme.h"
#include <QDialog>
#include <QPointer>
#include <QThreadPool>

class QCheckBox;
class QLabel;
class QPlainTextEdit;
class QPoint;
class QProcess;
class QProgressBar;
class QPushButton;
class QTabBar;
class QTableView;

namespace phoneshrink {
template<class> struct TestAccess;
namespace appearance {
class StatusBadge;
class StatusDot;
class WindowChrome;
}
}
namespace phoneshrink::queue {
class JobTable;
class QueueTableDelegate;
QString formatBytes(qint64 bytes);
QString progressCaption(const Progress &);

class Window : public QDialog {
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    Window(Queue &, QWidget *parent = nullptr, QString project = {}, QString preferences = {},
           std::optional<media::Tools> tools = {}, bool phoneWritesAvailable = true);
    ~Window() override;

    void setConnectionSelected(bool value) { connectionSelected = value; changed(); }
    void showQueue();
    void showHistory();
    void showResult(const QString &id, bool inExecution = false);
    void showSettings();
    void setCacheManager(std::function<qint64()> totalBytes, std::function<void(QWidget *)> openManager,
                         std::function<QString()> workDirBlocked = {}, std::function<void()> onWorkDirChanged = {});
    void savePreferences();
    void stopReviewPlayer(const QString &jobId = {});
    QString offlineWorkDirectory() const { return offlineConfiguredWork; }
    void clearOfflineWorkDirectory() { offlineConfiguredWork.clear(); }

    void submitVideos(const QList<SourceItem> &, const media::Settings &, OutputMode, bool keep,
                      const std::function<bool()> &fresh = {}, const VideoReviews *reviews = nullptr,
                      const QList<ExportIssue> &issues = {});
    void submitImages(const QList<SourceItem> &, image::Preset jpegPreset, OutputMode, bool keep = false,
                      const std::function<bool()> &fresh = {}, const FrozenPhotos *checked = nullptr,
                      const QList<ExportIssue> &issues = {});

    QString exportDirectory() const { return defaultFolder; }
    bool keepsBackupByDefault() const { return defaultBackup; }

protected:
    void closeEvent(QCloseEvent *) override;
    void hideEvent(QHideEvent *) override;
    bool eventFilter(QObject *, QEvent *) override;

private:
    Queue &queue;
    const std::optional<media::Tools> reviewTools;
    const bool phoneWritesAvailable;
    bool connectionSelected = true;
    QString defaultFolder, project, preferences, shownJobId, reviewPlayerJobId, offlineConfiguredWork;
    bool defaultBackup = false;
    std::function<qint64()> cacheTotalBytes;
    std::function<void(QWidget *)> openCacheManager;
    std::function<QString()> workDirBlocked;
    std::function<void()> onWorkDirChanged;

    JobTable *model = nullptr;
    QTableView *table = nullptr;
    QTabBar *views = nullptr;
    QLabel *summary = nullptr, *transfer = nullptr, *message = nullptr;
    QLabel *selectedTitle = nullptr, *selectedState = nullptr;
    QCheckBox *reviewBatch = nullptr;
    QProgressBar *progress = nullptr;
    QPlainTextEdit *details = nullptr;

    // 8 stable primary action buttons + clearDrafts in draft header.
    QPushButton *startBtn = nullptr, *approveBtn = nullptr, *saveInsteadBtn = nullptr;
    QPushButton *previewBtn = nullptr, *reportBtn = nullptr, *retryBtn = nullptr;
    QPushButton *backupBtn = nullptr, *cancelBtn = nullptr, *clearDraftsBtn = nullptr;

    appearance::WindowChrome *chrome = nullptr;
    QueueTableDelegate *delegate = nullptr;
    appearance::StatusDot *transferDot = nullptr;
    appearance::StatusBadge *selectedBadge = nullptr;
    QWidget *transferStrip = nullptr;
    QWidget *statusBar = nullptr;
    QWidget *statusIcon = nullptr;
    QLabel *detailSubtitle = nullptr;
    QPushButton *copyPathBtn = nullptr;
    QString selectedSourcePath;
    appearance::Status messageStatus = appearance::Status::Neutral;

    QProcess *reviewPlayer = nullptr;
    bool stoppingReviewPlayer = false;
    QThreadPool previewPool;
    quint64 imagePreviewToken = 0;
    std::shared_ptr<image::Cancel> imagePreviewCancel;
    QPointer<QDialog> imageReviewDialog;

    const Job *selected() const;
    void present();
    void changed();
    void refreshControls();
    void tick();
    void selectChanged();
    void renderSelection(const Job *);
    void applyResult(const ActionResult &);
    void notice(const QString &);
    void notice(const QString &, appearance::Status);
    void applyTheme();
    void showContextMenu(const QPoint &);
    void showReport();
    void previewSelected();
    void editDraftPreset();
    void cancelImagePreview();
    void showImageReviewDialog(const QString &title, const QString &caption, const image::PreviewFrames &frames);
    QString pickFolder(const QString &initial, QWidget *parent);
    QString pickFile(const QString &suggestion, const QString &title);
    QString defaultRuntimeDirectory() const;
    void loadPreferences();
};
}
