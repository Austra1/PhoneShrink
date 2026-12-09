#include "ui/video_trial_launcher.h"
#include "device/protocol.h"
#include "media/desk.h"
#include "queue/files.h"
#include "runtime/local_path.h"
#include "ui/appearance/art.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include "ui/browser.h"
#include "ui/dialogs.h"
#include <QDialog>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QPainter>
#include <QProgressBar>
#include <QTimer>
#include <QVBoxLayout>
#include <limits>

namespace phoneshrink {
namespace {
using namespace Qt::StringLiterals;
using namespace appearance;
constexpr quint64 kLargeTrialConfirmBytes = 256ULL << 20;
enum class StopReason { None, Cancelled, DiskFull };

class TransferArtBadge final : public QWidget {
public:
    explicit TransferArtBadge(QWidget *parent = nullptr) : QWidget(parent) {
        setFixedSize(44, 44);
        connect(&ThemeBus::instance(), &ThemeBus::themeChanged, this, [this] { update(); });
    }

protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        paintIllustration(p, rect(), Illustration::Transfer);
    }
};
} // namespace

VideoTrialLauncher::VideoTrialLauncher(Browser &b, queue::Source &s, media::Tools t, QObject *parent)
    : QObject(parent), browser(b), pull(b, s), tools(std::move(t)) {}

VideoTrialLauncher::~VideoTrialLauncher() {
    pull.stop();
    if (window) disconnect(window, nullptr, this, nullptr);
    delete window.data();
}

bool VideoTrialLauncher::busy() const { return pull.isActive() || media::trialDeskBusy(window); }

void VideoTrialLauncher::setScratchDirectory(QString dir) {
    scratchDir = std::move(dir);
    if (window && !pull.isActive() && !media::trialDeskBusy(window))
        media::setTrialDeskDataDirectory(window, resolvedScratchDirectory());
}

QString VideoTrialLauncher::resolvedScratchDirectory() const {
    return runtime::resolveWritableScratchDir(scratchDir, tools.workspace);
}

bool VideoTrialLauncher::closeWindow() { return !window || window->close(); }

void VideoTrialLauncher::cancelIfPulling() {
    if (!pull.isActive()) return;
    if (auto *dlg = qobject_cast<QDialog *>(window)) dlg->reject();
    else pull.stop();
}

void VideoTrialLauncher::openDesk(const TrialSourceRef &input, const media::Settings &snapshot, const media::Capabilities &caps,
                                  const QString &name, const QString &path, std::shared_ptr<QTemporaryDir> owned, bool reused,
                                  const QString &dataDirectory,
                                  std::function<void(media::Settings)> onApply,
                                  std::function<void(const TrialSourceRef &, media::Info)> onInspected, std::function<void()> onStateChanged) {
    window = media::createTrialDesk(&browser, tools, caps, snapshot, name, path, std::move(owned), std::move(onApply), true,
        [input, onInspected = std::move(onInspected)](media::Info info) { if (onInspected) onInspected(input, std::move(info)); },
        dataDirectory);
    window->setProperty("reusedPreview", reused);
    connect(window, &QObject::destroyed, this, [this, onStateChanged] { window = nullptr; if (onStateChanged) onStateChanged(); });
    window->show();
    if (onStateChanged) onStateChanged();
}

void VideoTrialLauncher::launch(const TrialSourceRef &input, const media::Settings &snapshot, const media::Capabilities &caps,
                                std::function<bool(const TrialSourceRef &)> isFresh, std::function<bool()> queueBusy,
                                std::function<void(media::Settings)> onApply,
                                std::function<void(const TrialSourceRef &, media::Info)> onInspected, std::function<void()> onStateChanged) {
    if (window) { window->show(); window->raise(); window->activateWindow(); return; }
    if (pull.isActive() || queueBusy()) return;
    if (const auto issue = tools.launchIssue(); !issue.isEmpty()) { showMessage(&browser, QMessageBox::Warning, u"无法开始试压"_s, issue); return; }

    const auto copy = input.mtp ? browser.completedMtpPreview(*input.mtp)
                                : browser.previewState()->completedCopy(input.adb->device, input.adb->files.front());
    const QString fallbackDir = runtime::canonicalLocalPath(tools.workspace);
    QString activeDir = resolvedScratchDirectory();
    if (input.bytes > quint64(std::numeric_limits<qint64>::max() / 2) ||
        !queue::fits(queue::available(activeDir), qint64(input.bytes) * (copy ? 1 : 2))) {
        showMessage(&browser, QMessageBox::Information, u"空间不足"_s, u"电脑临时工作盘剩余空间不够，需要同时放得下原视频副本和试压输出。"_s);
        return;
    }
    const auto name = displayIdentity(QString::fromUtf8(input.name).section(u'/', -1));
    if (copy && QFileInfo(copy->path).size() == qint64(input.bytes)) {
        browser.previewState()->close();
        openDesk(input, snapshot, caps, name, copy->path, copy->owned, true, activeDir, std::move(onApply), std::move(onInspected), std::move(onStateChanged));
        return;
    }
    if (input.bytes > kLargeTrialConfirmBytes &&
        !confirm(&browser, u"准备试压"_s,
                 u"需要先将「%1」（%2）临时复制到电脑进行试压，关闭试压窗口后会自动清理。"_s.arg(name, sizeLabel(input.bytes)),
                 u"复制并试压"_s, Button::Secondary)) return;
    if (queueBusy() || window || pull.isActive() || !isFresh(input)) return;

    auto scratch = std::make_shared<QTemporaryDir>(activeDir + u"/trial-input-XXXXXX"_s);
    if (!scratch->isValid() && activeDir != fallbackDir) {
        activeDir = fallbackDir;
        if (!queue::fits(queue::available(activeDir), qint64(input.bytes) * 2)) {
            showMessage(&browser, QMessageBox::Information, u"空间不足"_s, u"电脑临时工作盘剩余空间不够，需要同时放得下原视频副本和试压输出。"_s);
            return;
        }
        scratch = std::make_shared<QTemporaryDir>(activeDir + u"/trial-input-XXXXXX"_s);
    }
    if (!scratch->isValid()) { showMessage(&browser, QMessageBox::Warning, u"无法准备试压"_s, u"无法创建电脑临时试压文件，请检查工作盘权限。"_s); return; }
    const auto path = scratch->filePath(u"source.video"_s);
    browser.previewState()->close();

    auto *dialog = new QDialog(&browser);
    dialog->setObjectName("trialTransfer");
    dialog->setWindowTitle(u"准备试压"_s);
    dialog->setMinimumWidth(460);

    auto *root = new QVBoxLayout(dialog);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *chrome = WindowChrome::attach(dialog, {WindowChrome::Kind::Dialog, true, true, false, false, 0});
    chrome->insertIntoLayout(root);

    auto *body = new QVBoxLayout;
    body->setContentsMargins(space::outer, space::section, space::outer, space::section);
    body->setSpacing(space::related);

    auto *header = new QHBoxLayout;
    header->setContentsMargins(0, 0, 0, 0);
    header->setSpacing(space::related);
    header->addWidget(new TransferArtBadge(dialog), 0, Qt::AlignTop);

    auto *infoCol = new QVBoxLayout;
    infoCol->setContentsMargins(0, 2, 0, 0);
    infoCol->setSpacing(space::tight);

    auto *desc = new appearance::ElidedLabel(name, Qt::ElideMiddle, dialog);
    setType(*desc, Type::Section);
    desc->setTextInteractionFlags(Qt::TextSelectableByMouse);
    desc->setMaximumWidth(520);
    infoCol->addWidget(desc);

    auto *statusRow = new QHBoxLayout;
    statusRow->setContentsMargins(0, 0, 0, 0);
    statusRow->setSpacing(space::small);
    auto *dot = new StatusDot(Status::Active, dialog);
    dot->setPulsing(true);
    auto *status = makeLabel(u"正在复制到电脑…"_s, "trialTransferStatus");
    setType(*status, Type::Detail);
    setMuted(*status, true);
    setTabularNumbers(*status);
    statusRow->addWidget(dot, 0, Qt::AlignVCenter);
    statusRow->addWidget(status, 1, Qt::AlignVCenter);
    infoCol->addLayout(statusRow);
    header->addLayout(infoCol, 1);
    body->addLayout(header);

    auto *bar = new QProgressBar(dialog);
    setProgress(*bar);
    setBusyProgress(*bar);
    body->addWidget(bar);
    root->addLayout(body, 1);

    root->addWidget(makeHairline(dialog));

    auto *footerWrap = new QVBoxLayout;
    footerWrap->setContentsMargins(space::outer, space::related, space::outer, space::related);
    footerWrap->setSpacing(0);
    auto *cancel = makeButton(u"取消拉取"_s, "trialTransferCancel", Button::Secondary, dialog);
    footerWrap->addLayout(makeDialogButtonRow(nullptr, cancel));
    root->addLayout(footerWrap);

    window = dialog;

    const QPointer<QDialog> pending(dialog);
    auto *timer = new QTimer(dialog);
    auto stopped = std::make_shared<StopReason>(StopReason::None);
    auto elapsed = std::make_shared<QElapsedTimer>();
    elapsed->start();

    const auto abort = [this, pending, timer, stopped, status, dot, cancel, onStateChanged](StopReason reason) {
        if (*stopped != StopReason::None || !pull.isActive()) return;
        *stopped = reason;
        timer->stop();
        dot->setPulsing(false);
        dot->setStatus(reason == StopReason::DiskFull ? Status::Warning : Status::Neutral);
        status->setText(reason == StopReason::DiskFull ? u"工作卷空间不足，正在停止…"_s : u"正在取消拉取…"_s);
        cancel->setEnabled(false);
        pull.stop();
        if (pending) { pending->hide(); pending->deleteLater(); }
        if (window == pending) window = nullptr;
        if (onStateChanged) onStateChanged();
        if (reason == StopReason::DiskFull)
            showMessage(&browser, QMessageBox::Warning, u"无法准备试压"_s, u"工作卷空间不足。"_s);
    };
    connect(cancel, &QPushButton::clicked, dialog, [abort] { abort(StopReason::Cancelled); });
    connect(dialog, &QDialog::rejected, dialog, [abort] { abort(StopReason::Cancelled); });

    const auto showProgress = [pending, status, bar, elapsed, expected = input.bytes](quint64 got, quint64 total) {
        if (!pending) return;
        const quint64 denom = total ? total : expected;
        if (!got || !denom) {
            setBusyProgress(*bar);
            return;
        }
        const quint64 shown = qMin(got, denom);
        const int pct = int(100 * qBound(0.0, double(shown) / double(denom), 1.0));
        QString line = u"正在复制到电脑 · %1 / %2 · %3%"_s.arg(sizeLabel(shown), sizeLabel(denom)).arg(pct);
        const qint64 ms = elapsed->elapsed();
        if (ms >= 250 && shown > 0) {
            const double bps = double(shown) * 1000.0 / double(ms);
            if (bps >= 1024.0) line += u" · %1/s"_s.arg(sizeLabel(quint64(bps)));
        }
        status->setText(line);
        updateProgress(*bar, double(shown), double(denom));
    };
    connect(timer, &QTimer::timeout, dialog, [activeDir, size = input.bytes, abort] {
        if (queue::available(activeDir) < queue::reserveFor(qint64(size))) abort(StopReason::DiskFull);
    });
    dialog->show();
    timer->start(180);

    const QPointer<VideoTrialLauncher> self(this);
    const auto notifyState = onStateChanged;
    pull.start(input, MediaKind::Video, path, showProgress,
        [self, pending, scratch, path, name, snapshot, caps, stopped, input, activeDir,
         isFresh = std::move(isFresh), queueBusy = std::move(queueBusy),
         onApply = std::move(onApply), onInspected = std::move(onInspected), onStateChanged = std::move(onStateChanged)](queue::PullResult r) mutable {
            if (!self || !pending) return;
            pending->hide();
            pending->deleteLater();
            self->window = nullptr;
            self->pull.stop();
            if (queueBusy()) { if (onStateChanged) onStateChanged(); return; }
            if (r.error.isEmpty() && (!isFresh(input) || QFileInfo(path).size() != qint64(input.bytes)))
                r.error = u"媒体库或手机已变化，请重新选择。"_s;
            if (*stopped != StopReason::None || !r.error.isEmpty()) {
                if (*stopped != StopReason::Cancelled)
                    showMessage(&self->browser, QMessageBox::Warning, u"无法准备试压"_s, *stopped == StopReason::DiskFull ? u"工作卷空间不足。"_s : r.error);
                if (onStateChanged) onStateChanged();
                return;
            }
            self->openDesk(input, snapshot, caps, name, path, std::move(scratch), false, activeDir,
                           std::move(onApply), std::move(onInspected), std::move(onStateChanged));
        });
    if (notifyState) notifyState();
}
} // namespace phoneshrink
