#include "catalog/library.h"
#include "catalog/thumbnail.h"
#include "contracts/mtp.h"
#include "device/protocol.h"
#include "image/photo.h"
#include "image/preview.h"
#include "media/desk.h"
#include "media/media.h"
#include "media/presets.h"
#include "mtp/library.h"
#include "mtp/transaction.h"
#include "queue/files.h"
#include "queue/image_backend.h"
#include "queue/queue.h"
#include "queue/source.h"
#include "queue/store.h"
#include "queue/window.h"
#include "runtime/layout.h"
#include "runtime/startup.h"
#include "ui/appearance/chrome.h"
#include "ui/appearance/theme.h"
#include "ui/appearance/widgets.h"
#include "ui/browser.h"
#include "ui/catalog_model.h"
#include "ui/dialogs.h"
#include "ui/gallery.h"
#include "ui/hardware_dialog.h"
#include "ui/image_trial_dialog.h"
#include "ui/photo_batch_dialog.h"
#include "ui/photo_settings.h"
#include "ui/product.h"
#include "ui/video_trial_launcher.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QBuffer>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QImage>
#include <QItemSelectionModel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLayout>
#include <QLinearGradient>
#include <QListView>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRadialGradient>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QTabBar>
#include <QTableView>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QToolButton>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>

using namespace Qt::StringLiterals;
using namespace phoneshrink;

namespace {

// Prevent top-level windows from popping up on screen when running with real Windows QPA
// so WindowChrome renders its full integrated titlebar + top-right [─ □ ×] caption buttons silently.
class SilentWindowFilter final : public QObject {
public:
    explicit SilentWindowFilter(QObject *parent = nullptr) : QObject(parent) {}
protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (auto *w = qobject_cast<QWidget *>(watched)) {
            if (w->isWindow()) {
                switch (event->type()) {
                case QEvent::PolishRequest:
                case QEvent::Polish:
                case QEvent::ShowToParent:
                case QEvent::Show:
                    if (!w->testAttribute(Qt::WA_DontShowOnScreen)) {
                        w->setAttribute(Qt::WA_DontShowOnScreen, true);
                    }
                    break;
                default:
                    break;
                }
            }
        }
        return QObject::eventFilter(watched, event);
    }
};

void pump(int ms = 40) {
    QElapsedTimer t;
    t.start();
    do {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QThread::msleep(4);
    } while (t.elapsed() < ms);
}

bool until(const std::function<bool()> &pred, int timeoutMs = 10000) {
    QElapsedTimer t;
    t.start();
    do {
        QApplication::processEvents(QEventLoop::AllEvents, 15);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        if (pred()) return true;
        QThread::msleep(5);
    } while (t.elapsed() < timeoutMs);
    return false;
}

void grabWidget(QWidget *w, const QString &filePath) {
    if (!w) {
        std::fprintf(stderr, "ERROR: null widget for %s\n", qPrintable(filePath));
        return;
    }
    w->setAttribute(Qt::WA_DontShowOnScreen, true);
    w->ensurePolished();
    if (auto *l = w->layout()) l->activate();
    pump(60);
    // Mark window active so WindowChrome renders full-contrast active titlebar & caption buttons.
    QEvent actEv(QEvent::WindowActivate);
    QCoreApplication::sendEvent(w, &actEv);
    pump(40);
    QDir().mkpath(QFileInfo(filePath).absolutePath());
    const QPixmap pm = w->grab();
    if (pm.isNull() || !pm.save(filePath, "PNG")) {
        std::fprintf(stderr, "ERROR: failed to save %s\n", qPrintable(filePath));
        return;
    }
    std::fprintf(stdout, "CAPTURED %s (%dx%d logical=%dx%d dpr=%.2f)\n",
                 qPrintable(filePath), pm.width(), pm.height(), w->width(), w->height(), w->devicePixelRatioF());
    std::fflush(stdout);
}

// Capture a modal QDialog launched by a blocking exec() call.
void captureModal(const QString &filePath, const QString &objectNameHint,
                  const std::function<void()> &trigger,
                  const std::function<void(QWidget *)> &prepare = {},
                  int waitMs = 120) {
    bool done = false;
    QTimer *timer = new QTimer(qApp);
    timer->setInterval(25);
    QElapsedTimer clock;
    clock.start();
    QObject::connect(timer, &QTimer::timeout, qApp, [&, timer]() {
        if (done) return;
        QWidget *target = nullptr;
        if (!objectNameHint.isEmpty()) {
            for (QWidget *top : QApplication::topLevelWidgets()) {
                if (top && top->isVisible() && top->objectName() == objectNameHint) {
                    target = top;
                    break;
                }
            }
        }
        if (!target) {
            if (auto *m = QApplication::activeModalWidget(); m && m->isVisible()) {
                if (objectNameHint.isEmpty() || m->objectName() == objectNameHint) target = m;
            }
        }
        if (!target && clock.elapsed() < 8000) return;
        done = true;
        timer->stop();
        timer->deleteLater();
        if (!target) {
            std::fprintf(stderr, "ERROR: modal '%s' did not appear for %s\n",
                         qPrintable(objectNameHint), qPrintable(filePath));
            return;
        }
        pump(waitMs);
        if (prepare) prepare(target);
        grabWidget(target, filePath);
        if (auto *dlg = qobject_cast<QDialog *>(target)) {
            dlg->reject();
        } else {
            target->close();
        }
    });
    timer->start();
    trigger();
    pump(50);
}

// Procedural scenic synthetic photo renderer (crisp photography aesthetics for thumbnails & A/B compare).
QImage makeScenicImage(int w, int h, int variant, bool withAlpha = false) {
    QImage img(w, h, withAlpha ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32);
    img.fill(withAlpha ? Qt::transparent : QColor(20, 24, 34));
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);

    if (withAlpha) {
        // Draw crisp rounded badge / emblem with transparent margins so JPEG matte picker triggers.
        QRectF body(w * 0.12, h * 0.12, w * 0.76, h * 0.76);
        QLinearGradient grad(body.topLeft(), body.bottomRight());
        grad.setColorAt(0.0, QColor("#2563EB"));
        grad.setColorAt(0.5, QColor("#0EA5E9"));
        grad.setColorAt(1.0, QColor("#14B8A6"));
        p.setPen(QPen(QColor(255, 255, 255, 180), 3.0));
        p.setBrush(grad);
        p.drawRoundedRect(body, 28, 28);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(255, 255, 255, 210));
        p.drawEllipse(QPointF(w * 0.5, h * 0.45), w * 0.14, w * 0.14);
        p.drawRoundedRect(QRectF(w * 0.28, h * 0.65, w * 0.44, h * 0.10), 10, 10);
        return img;
    }

    struct Palette {
        QColor skyTop, skyMid, skyLow, sun, hillFar, hillNear, accent;
    };
    const Palette palettes[] = {
        {QColor("#0F2046"), QColor("#355C8C"), QColor("#F3A683"), QColor("#FFE8B6"), QColor("#2D3A5C"), QColor("#182136"), QColor("#F8C291")},
        {QColor("#0E3B43"), QColor("#2D7D7A"), QColor("#9FD8CB"), QColor("#FFF5D6"), QColor("#1C5253"), QColor("#0F2C2E"), QColor("#52B788")},
        {QColor("#1A1334"), QColor("#4A2B6B"), QColor("#D96B90"), QColor("#FFD6A5"), QColor("#2C1C47"), QColor("#160E26"), QColor("#FF8FAB")},
        {QColor("#1B3B6F"), QColor("#3B82C4"), QColor("#B9DCF2"), QColor("#FFFFFF"), QColor("#28527A"), QColor("#16314A"), QColor("#8ECAE6")},
        {QColor("#3E1F1F"), QColor("#9B3B2E"), QColor("#F2A65A"), QColor("#FFF1C1"), QColor("#5C2722"), QColor("#2B1312"), QColor("#F58549")},
        {QColor("#101820"), QColor("#25374B"), QColor("#4E6E8E"), QColor("#FEE440"), QColor("#1B2838"), QColor("#0D141C"), QColor("#00BBF9")},
    };
    const auto &pal = palettes[variant % 6];

    QLinearGradient sky(0, 0, 0, h * 0.72);
    sky.setColorAt(0.0, pal.skyTop);
    sky.setColorAt(0.55, pal.skyMid);
    sky.setColorAt(1.0, pal.skyLow);
    p.fillRect(0, 0, w, h, sky);

    // Sun / moon glow
    const QPointF sunCenter(w * (0.25 + 0.11 * (variant % 5)), h * (0.28 + 0.05 * (variant % 3)));
    QRadialGradient glow(sunCenter, w * 0.28);
    glow.setColorAt(0.0, pal.sun);
    glow.setColorAt(0.32, QColor(pal.sun.red(), pal.sun.green(), pal.sun.blue(), 120));
    glow.setColorAt(1.0, QColor(pal.sun.red(), pal.sun.green(), pal.sun.blue(), 0));
    p.setPen(Qt::NoPen);
    p.setBrush(glow);
    p.drawEllipse(sunCenter, w * 0.28, w * 0.28);

    // Soft layered clouds / bokeh circles
    for (int i = 0; i < 6; ++i) {
        const qreal cx = w * (0.12 + 0.17 * i);
        const qreal cy = h * (0.16 + 0.07 * ((i + variant) % 3));
        p.setBrush(QColor(255, 255, 255, 28 + (i % 3) * 14));
        p.drawRoundedRect(QRectF(cx - w * 0.08, cy, w * 0.18, h * 0.055), h * 0.027, h * 0.027);
    }

    // Far mountain ridge
    QPainterPath farRidge;
    farRidge.moveTo(0, h);
    farRidge.lineTo(0, h * 0.62);
    for (int i = 1; i <= 8; ++i) {
        const qreal x = w * i / 8.0;
        const qreal peak = h * (0.48 + 0.14 * std::sin(i * 1.15 + variant * 0.9));
        farRidge.lineTo(x, peak);
    }
    farRidge.lineTo(w, h);
    farRidge.closeSubpath();
    p.setBrush(pal.hillFar);
    p.drawPath(farRidge);

    // Near mountain / shoreline ridge
    QPainterPath nearRidge;
    nearRidge.moveTo(0, h);
    nearRidge.lineTo(0, h * 0.74);
    for (int i = 1; i <= 10; ++i) {
        const qreal x = w * i / 10.0;
        const qreal peak = h * (0.64 + 0.11 * std::cos(i * 0.95 + variant * 1.4));
        nearRidge.lineTo(x, peak);
    }
    nearRidge.lineTo(w, h);
    nearRidge.closeSubpath();
    p.setBrush(pal.hillNear);
    p.drawPath(nearRidge);

    // Water reflection / subtle architectural grid texture for crisp A/B visual detail
    QLinearGradient water(0, h * 0.78, 0, h);
    water.setColorAt(0.0, QColor(pal.accent.red(), pal.accent.green(), pal.accent.blue(), 75));
    water.setColorAt(1.0, QColor(12, 16, 26, 220));
    p.fillRect(QRectF(0, h * 0.78, w, h * 0.22), water);

    p.setPen(QPen(QColor(255, 255, 255, 70), qMax(1.0, h / 220.0)));
    for (int y = int(h * 0.80); y < h; y += qMax(4, h / 24)) {
        const qreal span = w * (0.28 - 0.16 * (double(y - h * 0.80) / (h * 0.20)));
        p.drawLine(QPointF(sunCenter.x() - span * 0.5, y), QPointF(sunCenter.x() + span * 0.5, y));
    }

    // Crisp fine detail markers (helps demonstrate sharp A/B compression comparison)
    if (w >= 480) {
        p.setPen(QPen(QColor(255, 255, 255, 110), 1.0));
        for (int i = 0; i < 14; ++i) {
            const qreal x = w * 0.08 + i * (w * 0.06);
            const qreal y = h * 0.85;
            p.drawLine(QPointF(x, y), QPointF(x, y + h * 0.08));
        }
    }
    return img;
}

QByteArray encodeImageBytes(const QImage &img, const char *fmt, int quality = 96) {
    QByteArray out;
    QBuffer buf(&out);
    if (!buf.open(QIODevice::WriteOnly) || !img.save(&buf, fmt, quality)) {
        throw std::runtime_error("failed encoding synthetic image");
    }
    return out;
}

void writeFileBytes(const QString &path, const QByteArray &data) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(data) != data.size() || !f.flush()) {
        throw std::runtime_error(("failed writing " + path).toStdString());
    }
}

void writePaddedFile(const QString &path, qint64 bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        throw std::runtime_error(("failed creating padded file " + path).toStdString());
    }
    if (bytes > 0) {
        f.resize(bytes);
        f.seek(0);
        f.write("PSQA", 4);
    }
    f.flush();
}

// Generate a real 2.5s 960x540 colorful scenic H.264 MP4 using bundled ffmpeg.exe for genuine Video Trial A/B capture.
bool createRealSampleVideo(const QString &ffmpegExe, const QString &pngPath, const QString &mp4Path) {
    if (ffmpegExe.isEmpty() || !QFileInfo::exists(ffmpegExe)) return false;
    const QImage frame = makeScenicImage(960, 540, 0, false);
    if (!frame.save(pngPath, "PNG")) return false;
    QProcess proc;
    proc.start(ffmpegExe, {
        u"-y"_s, u"-hide_banner"_s, u"-loglevel"_s, u"error"_s,
        u"-loop"_s, u"1"_s, u"-i"_s, pngPath,
        u"-f"_s, u"lavfi"_s, u"-i"_s, u"sine=frequency=440:duration=2.5"_s,
        u"-t"_s, u"2.5"_s, u"-r"_s, u"30"_s,
        u"-c:v"_s, u"libx264"_s, u"-preset"_s, u"ultrafast"_s, u"-crf"_s, u"10"_s,
        u"-pix_fmt"_s, u"yuv420p"_s, u"-c:a"_s, u"aac"_s, u"-b:a"_s, u"192k"_s,
        u"-movflags"_s, u"+faststart"_s,
        mp4Path
    });
    return proc.waitForStarted(5000) && proc.waitForFinished(25000) && proc.exitCode() == 0 && QFileInfo(mp4Path).size() > 10000;
}

class SyntheticSource final : public QObject, public queue::Source {
public:
    DeviceRef device{"qa-dev", "qa-serial-01", 1, Connection::Ready, "Xiaomi 15 Ultra"};
    bool online = true;
    bool holdPull = false;
    QHash<QByteArray, QByteArray> payloads;
    Done heldDone;
    Progress heldProgress;

    bool current(const DeviceRef &d) const override { return online && d == device; }
    bool supportsReplace() const override { return true; }
    bool bindForReplace(DeviceRef &d) const override { return current(d); }
    bool imageWriteAccepted(const DeviceRef &d, const FileObservation &, image::Format) const override {
        return current(d);
    }
    void pull(const queue::Job &j, const QString &dest, Done cb) override {
        pullTracked(j, dest, std::move(cb), {});
    }
    void pullTracked(const queue::Job &j, const QString &dest, Done cb, Progress onProgress) override {
        if (holdPull) {
            heldDone = std::move(cb);
            heldProgress = std::move(onProgress);
            return;
        }
        const auto bytes = payloads.value(j.source.path);
        QTimer::singleShot(15, this, [dest, bytes, cb = std::move(cb)]() mutable {
            if (bytes.isEmpty()) { cb({"missing payload"}); return; }
            QFile f(dest);
            if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(bytes) != bytes.size() || !f.flush()) {
                cb({"write failed"});
                return;
            }
            f.close();
            cb({});
        });
    }
    void stop() override {
        if (auto cb = std::exchange(heldDone, {})) {
            heldProgress = {};
            cb({"已取消拉取"});
        }
    }
};

class DummyMtpDriver final : public mtp::Driver {
public:
    QVector<MtpDeviceRef> inventory(const mtp::Ticket &) override { return {}; }
    mtp::Inventory probeInventory(const mtp::Ticket &) override { return {{}, {}}; }
    void forget(const MtpDeviceRef &) override {}
    mtp::Status scan(const MtpDeviceRef &, const mtp::Ticket &, const std::function<void(mtp::Batch)> &) override { return {}; }
    mtp::Status scanFolder(const MtpDeviceRef &, const mtp::Folder &, const mtp::Ticket &, QVector<mtp::Entry> &) override { return {}; }
    MtpSnapshot identify(const MtpDeviceRef &, const mtp::Entry &r, const mtp::Ticket &) override { return r.view; }
    MtpSnapshot rebind(const MtpOrigin &, const mtp::Ticket &) override { return {}; }
    void stream(const MtpDeviceRef &, const mtp::Entry *, const MtpSnapshot *, const mtp::Ticket &, const mtp::Chunk &) override {}
    QByteArray thumbnail(const MtpDeviceRef &, const mtp::Entry &, const mtp::Ticket &) override { return {}; }
    std::unique_ptr<mtp::Edit> openEdit(const MtpOrigin &, const mtp::Ticket &) override { return {}; }
};

struct SyntheticMediaItem {
    QByteArray path;
    quint64 bytes = 0;
    bool isVideo = true;
    int width = 1920, height = 1080;
    double duration = 0.0;
    double fps = 30.0;
    qint64 bitrate = 0;
    QString codec;
    QString capture;
    Processed processed = Processed::No;
    int thumbVariant = 0;
};

media::Capabilities makeRichCapabilities() {
    media::Capabilities caps;
    auto add = [&](const char *enc, bool avail, bool tenBit, bool cuda, const QString &detail) {
        media::Capability c;
        c.encoder = QString::fromLatin1(enc);
        c.available = avail;
        c.supports10Bit = tenBit;
        c.cudaDecode = cuda;
        c.detail = detail;
        caps.push_back(std::move(c));
    };
    add("hevc_nvenc", true, true, true, u"NVIDIA GeForce RTX 4070 · 实测 10-bit HEVC 硬编通过（148 fps），支持 CUDA 硬件解码"_s);
    add("h264_nvenc", true, false, true, u"NVIDIA GeForce RTX 4070 · 实测 H.264 硬编通过（210 fps），支持 CUDA 硬件解码"_s);
    add("av1_nvenc", true, true, true, u"NVIDIA GeForce RTX 4070 · 实测 10-bit AV1 硬编通过（132 fps）"_s);
    add("hevc_qsv", false, false, false, u"未检测到可用的 Intel Quick Sync Video 硬件节点"_s);
    add("h264_amf", false, false, false, u"未检测到可用的 AMD AMF 硬件节点"_s);
    add("libx264", true, false, false, u"软件 CPU 编码 · 兼容性最高，支持标准 8-bit 4:2:0"_s);
    add("libx265", true, true, false, u"软件 CPU 编码 · 高压缩率，支持 10-bit HDR 保留"_s);
    return caps;
}

media::Capabilities makeSoftwareOnlyCapabilities() {
    media::Capabilities caps;
    media::Capability c;
    c.encoder = u"libx264"_s;
    c.available = true;
    c.detail = u"软件 CPU 编码 (x264)"_s;
    caps.push_back(std::move(c));
    return caps;
}

QList<SyntheticMediaItem> makeSyntheticCatalog(const QByteArray &root) {
    return {
        // DCIM/Camera — videos
        {root + "/DCIM/Camera/2026年春季旅行_超长测试文件名_IMG_20260412_183045_HDR_ProRaw.mp4",
         412600000ULL, true, 3840, 2160, 134.5, 60.0, 24500000, u"hevc"_s, u"2026-04-12 18:30"_s, Processed::No, 0},
        {root + "/DCIM/Camera/VID_20260410_192218_京都岚山夜景.mp4",
         268400000ULL, true, 3840, 2160, 108.2, 30.0, 19800000, u"hevc"_s, u"2026-04-10 19:22"_s, Processed::Saved, 2},
        {root + "/DCIM/Camera/DJI_20260409_航拍雪山日出_4K60.mp4",
         685200000ULL, true, 3840, 2160, 206.0, 60.0, 26600000, u"h264"_s, u"2026-04-09 06:15"_s, Processed::Replaced, 3},
        {root + "/DCIM/Camera/Clip_09_海边落日慢动作.mov",
         184000000ULL, true, 1920, 1080, 42.8, 120.0, 34200000, u"h264"_s, u"2026-04-08 17:48"_s, Processed::No, 4},
        {root + "/DCIM/Camera/ScreenRecord_20260411_系统演示录制.mp4",
         92800000ULL, true, 1080, 2400, 255.0, 60.0, 2900000, u"h264"_s, u"2026-04-11 11:05"_s, Processed::No, 5},
        {root + "/DCIM/Camera/Vlog_2026春季露营日记_最终剪辑版.mkv",
         518500000ULL, true, 3840, 2160, 308.4, 30.0, 13400000, u"hevc"_s, u"2026-04-06 20:14"_s, Processed::Saved, 1},

        // Movies/旅行剪辑 — videos
        {root + "/Movies/旅行剪辑/2026_关西樱花季_4K混剪成片.mp4",
         742000000ULL, true, 3840, 2160, 264.0, 60.0, 22400000, u"hevc"_s, u"2026-04-12 21:00"_s, Processed::No, 2},
        {root + "/Movies/旅行剪辑/海岛潜水素材_水下珊瑚.mov",
         318000000ULL, true, 1920, 1080, 95.0, 60.0, 26800000, u"h264"_s, u"2026-03-22 14:30"_s, Processed::No, 1},
        {root + "/Movies/旅行剪辑/夜晚延时摄影_城市车流.mp4",
         154000000ULL, true, 3840, 2160, 36.0, 30.0, 34200000, u"hevc"_s, u"2026-03-19 22:10"_s, Processed::Replaced, 5},

        // Download — videos
        {root + "/Download/2026_产品发布会回放_1080p.mp4",
         486000000ULL, true, 1920, 1080, 932.0, 30.0, 4170000, u"h264"_s, u"2026-04-01 09:00"_s, Processed::No, 3},
        {root + "/Download/教学录屏_色彩空间讲解.mkv",
         224000000ULL, true, 2560, 1440, 512.0, 60.0, 3500000, u"hevc"_s, u"2026-03-28 16:40"_s, Processed::No, 4},

        // Long CJK folder — videos
        {root + "/DCIM/2026年春季日本关西旅行超长文件夹名称测试/大阪城公园_漫步记录.mp4",
         289000000ULL, true, 3840, 2160, 88.0, 60.0, 26200000, u"hevc"_s, u"2026-04-07 15:12"_s, Processed::No, 0},

        // DCIM/Camera — photos
        {root + "/DCIM/Camera/2026年春季旅行_超长测试文件名_IMG_20260412_183045_HDR_ProRaw.heic",
         12400000ULL, false, 4032, 3024, 0, 0, 0, u"heic"_s, u"2026-04-12 18:30"_s, Processed::No, 0},
        {root + "/DCIM/Camera/IMG_20260411_樱花大道人像.jpg",
         6800000ULL, false, 4000, 3000, 0, 0, 0, u"jpeg"_s, u"2026-04-11 10:25"_s, Processed::Saved, 2},
        {root + "/DCIM/Camera/Screenshot_20260412_UI设计对比图.png",
         4200000ULL, false, 1440, 3200, 0, 0, 0, u"png"_s, u"2026-04-12 14:18"_s, Processed::Replaced, 3},
        {root + "/DCIM/Camera/IMG_20260409_建筑夜景.webp",
         3100000ULL, false, 4096, 2730, 0, 0, 0, u"webp"_s, u"2026-04-09 20:45"_s, Processed::No, 5},
        {root + "/DCIM/Camera/RAW_20260408_雪山日落.dng",
         28600000ULL, false, 6000, 4000, 0, 0, 0, u"raw"_s, u"2026-04-08 18:05"_s, Processed::No, 4},
        {root + "/DCIM/Camera/Sticker_动图表情包.gif",
         2400000ULL, false, 640, 640, 0, 0, 0, u"gif"_s, u"2026-04-05 12:00"_s, Processed::No, 1},

        // Pictures/Screenshots — photos
        {root + "/Pictures/Screenshots/Screenshot_20260410_行程地图.png",
         3600000ULL, false, 1440, 3200, 0, 0, 0, u"png"_s, u"2026-04-10 08:40"_s, Processed::No, 1},
        {root + "/Pictures/Screenshots/Screenshot_20260411_机票订单.png",
         2150000ULL, false, 1440, 3200, 0, 0, 0, u"png"_s, u"2026-04-11 07:15"_s, Processed::Saved, 3},

        // Download — photos
        {root + "/Download/Wallpaper_4K_山脉极光.jpg",
         8900000ULL, false, 3840, 2160, 0, 0, 0, u"jpeg"_s, u"2026-04-02 23:00"_s, Processed::No, 5},
    };
}

} // namespace

struct VisualQaTag {};

template<>
struct phoneshrink::TestAccess<VisualQaTag> {
    static void runSuite(const QString &modeStr, const QString &profile, const QString &outDir, const QString &prefix) {
        QTemporaryDir tempRoot(QDir::tempPath() + u"/phoneshrink-visual-qa-XXXXXX"_s);
        if (!tempRoot.isValid()) throw std::runtime_error("cannot create temporary workspace");
        const QString work = tempRoot.path();
        const QString exportDir = work + u"/Exports"_s;
        const QString prefsPath = work + u"/runtime/desktop-settings.json"_s;
        const QString dbPath = work + u"/runtime/queue"_s;
        QDir().mkpath(exportDir);
        QDir().mkpath(work + u"/home"_s);
        QDir().mkpath(work + u"/tmp"_s);
        QDir().mkpath(work + u"/runtime"_s);

        auto paths = RunPaths::locate();
        paths.work = work;
        paths.adb = work + u"/never-launch/adb.exe"_s;
        paths.adbHome = work + u"/home"_s;
        const media::Tools tools{paths.base, work + u"/runtime"_s, paths.ffmpeg, paths.ffprobe, paths.ffplay, work};

        const QByteArray root = "/storage/emulated/0";
        const auto catalogItems = makeSyntheticCatalog(root);
        QHash<QByteArray, SyntheticMediaItem> itemByPath;
        for (const auto &it : catalogItems) itemByPath.insert(it.path, it);

        SyntheticSource source;
        SyntheticSource trialSource;
        const QImage sampleJpgImg = makeScenicImage(640, 420, 0, false);
        const QImage sampleRgbaImg = makeScenicImage(480, 360, 2, true);
        const QByteArray sampleJpgBytes = encodeImageBytes(sampleJpgImg, "JPG", 96);
        const QByteArray sampleRgbaBytes = encodeImageBytes(sampleRgbaImg, "PNG");
        const QByteArray jpgSrcPath = root + "/DCIM/Camera/IMG_20260411_樱花大道人像.jpg";
        const QByteArray pngSrcPath = root + "/DCIM/Camera/Screenshot_20260412_UI设计对比图.png";
        trialSource.payloads.insert(jpgSrcPath, sampleJpgBytes);
        trialSource.payloads.insert(pngSrcPath, sampleRgbaBytes);

        // Seed realistic jobs across Draft / Running / Queued / NeedsReview / Paused / Failed / Completed states
        // AND realistic on-disk backup / temp / protected cache files so Queue Window & Cache Manager look 100% authentic.
        const auto seedStore = [&] {
            queue::Store store(dbPath);
            if (!store.open()) throw std::runtime_error("cannot open queue store");
            const qint64 baseTs = 1775980800000LL;
            QList<queue::Job> jobs;
            const media::Cancel never{false};

            auto makeJob = [&](const QByteArray &path, MediaKind kind, quint64 inBytes, queue::OutputMode mode,
                               queue::State st, bool draft, const QString &detail) {
                queue::Job j;
                j.id = queue::freshId();
                j.kind = kind;
                j.state = st;
                j.draft = draft;
                j.created = baseTs + jobs.size() * 60000;
                j.device = source.device;
                j.source = FileObservation{root, path, inBytes, 70, quint64(100 + jobs.size()), 1775980800, "2026-04-12 18:30:45 +0000"};
                j.mode = mode;
                j.keep = (mode == queue::OutputMode::PhoneReplace);
                j.detail = detail;
                const QString leaf = QString::fromUtf8(path).section(u'/', -1);
                if (mode == queue::OutputMode::Computer) {
                    j.target = exportDir + u'/' + leaf;
                } else if (mode == queue::OutputMode::PhoneCopy) {
                    j.target = QString::fromUtf8(path);
                    j.phoneTarget = queue::PhoneTarget{leaf.section(u'.', 0, -2) + u"_compressed."_s + leaf.section(u'.', -1), {}, {}, false};
                } else {
                    j.target = QString::fromUtf8(path);
                }
                return j;
            };

            // 1. Drafts (3)
            {
                auto d1 = makeJob(root + "/DCIM/Camera/2026年春季旅行_超长测试文件名_IMG_20260412_183045_HDR_ProRaw.mp4",
                                  MediaKind::Video, 412600000ULL, queue::OutputMode::Computer, queue::State::Queued, true, u"等待开始 · 均衡 HEVC"_s);
                d1.settings = media::withQuickPreset(media::Settings{}, media::PresetBalanced);
                d1.settings.player = media::Player::Compatible;
                jobs << d1;

                auto d2 = makeJob(root + "/DCIM/Camera/IMG_20260411_樱花大道人像.jpg",
                                  MediaKind::Image, 6800000ULL, queue::OutputMode::PhoneCopy, queue::State::Queued, true, u"等待开始 · JPEG 均衡"_s);
                if (const auto plan = image::makePlan(image::Format::Jpeg, image::Preset::Balanced)) d2.plan = plan->toJson();
                jobs << d2;

                auto d3 = makeJob(root + "/Movies/旅行剪辑/2026_关西樱花季_4K混剪成片.mp4",
                                  MediaKind::Video, 742000000ULL, queue::OutputMode::PhoneReplace, queue::State::Queued, true, u"等待开始 · 保留原件备份"_s);
                d3.settings = media::withQuickPreset(media::Settings{}, media::PresetHigh);
                jobs << d3;
            }

            // 2. Execution — Running, Queued, NeedsReview, Paused, Failed
            queue::Job runningJob = makeJob(root + "/DCIM/Camera/2026年春季旅行_超长测试文件名_IMG_20260412_183045_HDR_ProRaw.mp4",
                                            MediaKind::Video, 412600000ULL, queue::OutputMode::Computer, queue::State::Running, false,
                                            u"编码中 · HEVC NVENC · 64% · 3.8× · 剩余 00:18"_s);
            runningJob.attempt = queue::freshId();
            runningJob.runs = 1;
            runningJob.plan = QJsonObject{{u"encoder"_s, u"hevc_nvenc"_s}, {u"width"_s, 1920}, {u"height"_s, 1080}};
            jobs << runningJob;

            {
                auto q1 = makeJob(root + "/DCIM/Camera/2026年春季旅行_超长测试文件名_IMG_20260412_183045_HDR_ProRaw.heic",
                                  MediaKind::Image, 12400000ULL, queue::OutputMode::PhoneCopy, queue::State::Queued, false, u"排队等待处理"_s);
                jobs << q1;
            }

            queue::Job reviewJob = makeJob(root + "/DCIM/Camera/Clip_09_海边落日慢动作.mov",
                                           MediaKind::Video, 184000000ULL, queue::OutputMode::PhoneReplace, queue::State::NeedsReview, false,
                                           u"编码校验通过，等待预览并批准写回手机"_s);
            reviewJob.attempt = queue::freshId();
            reviewJob.runs = 1;
            reviewJob.previewBeforeWrite = true;
            reviewJob.plan = QJsonObject{{u"encoder"_s, u"hevc_nvenc"_s}, {u"width"_s, 1920}, {u"height"_s, 1080}};
            {
                // Protected cache file (960 KiB)
                const QString attDir = queue::attemptPath(dbPath, reviewJob);
                writePaddedFile(queue::assetPath(dbPath, reviewJob), 960 * 1024);
                reviewJob.asset = queue::observe(queue::assetPath(dbPath, reviewJob), never).stamp;
                reviewJob.asset.bytes = 69700000LL; // Realistic 62.1% savings display
                Q_UNUSED(attDir);
            }
            reviewJob.report = QJsonObject{
                {u"mediaValid"_s, true},
                {u"sizePass"_s, true},
                {u"encoder"_s, u"hevc_nvenc (10-bit)"_s},
                {u"width"_s, 1920},
                {u"height"_s, 1080},
                {u"outputBytes"_s, 69700000LL},
                {u"checks"_s, QJsonArray{
                    QJsonObject{{u"verdict"_s, int(media::Verdict::Pass)}, {u"name"_s, u"封装与流完整性"_s}, {u"detail"_s, u"MOOV 前置，音视频同步偏移 0.002s"_s}},
                    QJsonObject{{u"verdict"_s, int(media::Verdict::Pass)}, {u"name"_s, u"体积校验"_s}, {u"detail"_s, u"175.5 MiB → 66.5 MiB（节省 62.1%）"_s}},
                    QJsonObject{{u"verdict"_s, int(media::Verdict::Pass)}, {u"name"_s, u"解码抽帧核验"_s}, {u"detail"_s, u"首帧 / 中段 / 尾帧完整解码无花屏"_s}},
                    QJsonObject{{u"verdict"_s, int(media::Verdict::Note)}, {u"name"_s, u"色彩与元数据"_s}, {u"detail"_s, u"保留 BT.709 色彩标签与拍摄时间"_s}},
                    QJsonObject{{u"verdict"_s, int(media::Verdict::Review)}, {u"name"_s, u"写回前确认"_s}, {u"detail"_s, u"开启了逐项预览确认，批准后将替换手机原件"_s}},
                }}
            };
            jobs << reviewJob;

            {
                auto p1 = makeJob(root + "/Movies/旅行剪辑/海岛潜水素材_水下珊瑚.mov",
                                  MediaKind::Video, 318000000ULL, queue::OutputMode::Computer, queue::State::Paused, false, u"用户手动暂停，可随时继续"_s);
                p1.attempt = queue::freshId();
                writePaddedFile(queue::inputPath(dbPath, p1), 1100 * 1024); // Temp cache
                jobs << p1;
            }

            {
                auto f1 = makeJob(root + "/Download/教学录屏_色彩空间讲解.mkv",
                                  MediaKind::Video, 224000000ULL, queue::OutputMode::Computer, queue::State::Failed, false,
                                  u"编码失败：源像素格式 yuv444p12le 不被硬件编码器支持，请在高级参数开启 8-bit 4:2:0"_s);
                f1.attempt = queue::freshId();
                f1.runs = 1;
                writePaddedFile(queue::inputPath(dbPath, f1), 1650 * 1024); // Temp cache
                jobs << f1;
            }

            // 3. History — Completed with backup + Completed saved to computer
            {
                auto c1 = makeJob(root + "/DCIM/Camera/DJI_20260409_航拍雪山日出_4K60.mp4",
                                  MediaKind::Video, 685200000ULL, queue::OutputMode::PhoneReplace, queue::State::Completed, false,
                                  u"已替换手机原件，原视频已安全备份至电脑"_s);
                c1.attempt = queue::freshId();
                c1.runs = 1;
                c1.keep = true;
                writePaddedFile(queue::inputPath(dbPath, c1), 4300 * 1024); // Backup cache (4.2 MiB)
                c1.backup = queue::observe(queue::inputPath(dbPath, c1), never).stamp;
                c1.asset.bytes = 248000000LL;
                c1.asset.digest = QByteArray(32, 'a');
                c1.report = reviewJob.report;
                jobs << c1;

                auto c2 = makeJob(root + "/DCIM/Camera/VID_20260410_192218_京都岚山夜景.mp4",
                                  MediaKind::Video, 268400000ULL, queue::OutputMode::Computer, queue::State::Completed, false,
                                  u"已保存到电脑导出目录"_s);
                c2.asset.bytes = 104200000LL;
                c2.asset.digest = QByteArray(32, 'b');
                jobs << c2;
            }

            if (!store.write(jobs)) throw std::runtime_error("failed seeding queue store");
            return std::pair{runningJob.id, reviewJob.id};
        };
        const auto [runningJobId, reviewJobId] = seedStore();

        // Write default desktop preferences preserving exportDirectory & theme
        {
            QJsonObject prefs;
            prefs[u"folder"_s] = exportDir;
            prefs[u"exportDirectory"_s] = exportDir;
            prefs[u"backup"_s] = true;
            prefs[u"keepBackup"_s] = true;
            prefs[u"appearanceTheme"_s] = modeStr == u"dark"_s ? u"dark"_s : modeStr == u"light"_s ? u"light"_s : u"system"_s;
            prefs[u"appearanceBackdrop"_s] = u"auto"_s;
            writeFileBytes(prefsPath, QJsonDocument(prefs).toJson(QJsonDocument::Indented));
        }

        const auto images = std::make_shared<queue::LocalImageProcessor>();
        mtp::Library mtpLib(nullptr, []() -> std::unique_ptr<mtp::Driver> { return std::make_unique<DummyMtpDriver>(); });
        mtp::TransactionWriter writer(mtpLib, true);

        // Synthetic ADB fixture read function serving our catalog
        auto makeAdbFixture = [&](Browser &b) {
            auto read = [=, &b](const DeviceRef &, const QByteArray &script, int, Command::Done done, Command::Chunk chunk) {
                auto cancelled = std::make_shared<bool>(false);
                QTimer::singleShot(0, &b, [=] {
                    if (*cancelled) return;
                    const auto ok = [](QByteArray data) { return ToolResult{0, true, false, false, std::move(data), {}}; };
                    if (script.isEmpty()) {
                        done(ok("cmd\nshell_v2\n"));
                    } else if (script == sharedRootCommand()) {
                        done(ok(root + '\0' + "4096|1775980800|70|2|41ff|stamp" + '\0'));
                    } else if (script == libraryScanCommand(root, std::nullopt) && chunk) {
                        QByteArray wire = QByteArray::number(catalogItems.size()) + '\0';
                        for (const auto &it : catalogItems) wire += it.path + '\0';
                        for (qsizetype i = 0; i < catalogItems.size(); ++i) {
                            wire += QByteArray::number(catalogItems[i].bytes) + "|1775980800|70|"
                                  + QByteArray::number(900 + i) + "|81a4|2026-04-12 18:30:45.000000000 +0000"
                                  + (i + 1 == catalogItems.size() ? '\0' : '\n');
                        }
                        chunk(wire);
                        done(ok({}));
                    } else {
                        done({1, true, false, false, {}, "unexpected synthetic adb request"});
                    }
                });
                return [cancelled] { *cancelled = true; };
            };
            return std::make_unique<VideoLibrary>(read);
        };

        Browser browser(paths);
        browser.setAttribute(Qt::WA_DontShowOnScreen, true);
        queue::Queue queue(dbPath, tools, source, images, &mtpLib, &writer);
        // Inject rich synthetic hardware capabilities so inspector & hardware dialog never block on ffprobe/ffmpeg GPU probe
        queue.caps = makeRichCapabilities();
        queue.capsKnown = true;
        queue.discovering = false;

        Product product(browser, queue, trialSource, tools, prefsPath, images, &writer);
        product.window.setAttribute(Qt::WA_DontShowOnScreen, true);
        browser.resize(1240, 730);
        browser.show();
        pump(60);

        const auto out = [&](const QString &name) {
            return outDir + u'/' + prefix + name + u".png"_s;
        };

        // ---------------------------------------------------------------------
        // 01_welcome_mode (only in full profile)
        // ---------------------------------------------------------------------
        browser.enableConnections(mtpLib, [&](ConnectionMode mode) {
            return product.selectConnectionMode(mode);
        }, std::nullopt, false, makeAdbFixture(browser));
        pump(80);

        if (profile == u"full"_s) {
            grabWidget(&browser, out(u"01_welcome_mode"_s));
        }

        // ---------------------------------------------------------------------
        // 02_welcome_auth_disconnect (USB Authorization 3-step guide)
        // ---------------------------------------------------------------------
        browser.selectConnection(ConnectionMode::Adb, false);
        pump(40);
        if (profile == u"full"_s) {
            DeviceRef unauth = source.device;
            unauth.state = Connection::Unauthorized;
            browser.readService().devices = {unauth};
            emit browser.readService().changed();
            pump(80);
            grabWidget(&browser, out(u"02_welcome_auth_disconnect"_s));
        }

        // Connect ready device and scan synthetic catalog
        browser.readService().devices = {source.device};
        emit browser.readService().changed();
        if (!until([&] { return !browser.scanning() && browser.library && browser.library->fileCount(MediaKind::Video) >= 10; }, 8000)) {
            throw std::runtime_error("synthetic ADB library scan did not finish");
        }
        pump(80);

        // Seed synthetic thumbnail disk cache files so Cache Manager shows non-zero Thumbnail segment too
        {
            const QString thumbDir = browser.activeThumbnailDirectory();
            QDir().mkpath(thumbDir);
            for (int i = 0; i < 8; ++i) {
                const QString hex = QStringLiteral("%1").arg(i + 1, 64, 16, QChar('0'));
                writePaddedFile(thumbDir + u'/' + hex + u".png"_s, 180 * 1024);
            }
            product.refreshCacheStatus();
        }

        // Install synthetic scenic thumbnail lookup + processed badges + full BrowseMedia metadata
        QHash<QByteArray, QImage> thumbCache;
        for (const auto &it : catalogItems) {
            thumbCache.insert(it.path, makeScenicImage(360, 220, it.thumbVariant, false));
        }
        browser.gallery->setThumbnailLookup([&thumbCache](const CatalogRow &r) -> ThumbnailState {
            if (auto it = thumbCache.constFind(r.key()); it != thumbCache.cend()) {
                return {it.value(), false};
            }
            return {};
        });
        browser.catalog()->setProcessed([&itemByPath](const CatalogRow &r) -> Processed {
            if (auto it = itemByPath.constFind(r.key()); it != itemByPath.cend()) return it->processed;
            return Processed::No;
        });

        auto populateRowMedia = [&](MediaKind kind) {
            auto &m = *browser.catalog();
            for (int row = 0; row < m.rowCount(); ++row) {
                const int id = m.idAt(row);
                const auto &e = m.entry(id);
                const auto it = itemByPath.constFind(e.key());
                if (it == itemByPath.cend()) continue;
                BrowseMedia bm;
                bm.dimensions = {FieldState::Known, QSize(it->width, it->height), u"synthetic"_s};
                bm.captured = {FieldState::Known, it->capture, u"synthetic"_s};
                if (kind == MediaKind::Video) {
                    bm.seconds = {FieldState::Known, it->duration, u"synthetic"_s};
                    bm.codec = {FieldState::Known, it->codec, u"synthetic"_s};
                    bm.averageFps = {FieldState::Known, it->fps, u"synthetic"_s};
                    bm.bitsPerSecond = {FieldState::Known, it->bitrate, u"synthetic"_s};
                }
                m.applyMedia(id, std::move(bm));
            }
            m.refreshProcessed();
            browser.gallery->repaintThumbnails();
        };

        // ---------------------------------------------------------------------
        // 03_folder_home
        // ---------------------------------------------------------------------
        if (profile == u"full"_s) {
            browser.gallery->restoreView({Gallery::Page::Home, {}, {}, {}, 0, -1, 0});
            pump(80);
            grabWidget(&browser, out(u"03_folder_home"_s));
        }

        // ---------------------------------------------------------------------
        // 04_media_gallery (DCIM/Camera videos with thumbnails, frosted badges, processed badges, highlighted filter)
        // ---------------------------------------------------------------------
        {
            Gallery::View v;
            v.page = Gallery::Page::Folder;
            v.directory = root + "/DCIM/Camera";
            v.folderTitle = u"DCIM/Camera"_s;
            browser.gallery->restoreView(v);
            until([&] { return !browser.catalog()->updating() && browser.catalog()->rowCount() >= 5; }, 5000);
            populateRowMedia(MediaKind::Video);
            pump(60);

            // Highlight one filter pill (e.g., minSize >= 50 MiB, which keeps all 6 camera videos visible!)
            if (browser.minSize && browser.minSize->count() > 1) {
                browser.minSize->setCurrentIndex(1);
                until([&] { return !browser.catalog()->updating(); }, 3000);
            }
            // Select first video and load a crisp scenic frame into right preview stage
            auto *view = browser.gallery->videoView();
            view->selectionModel()->setCurrentIndex(browser.catalog()->index(0, 0), QItemSelectionModel::ClearAndSelect);
            browser.focusVideo();
            browser.image(makeScenicImage(640, 360, 0, false));
            product.syncSettings();
            pump(80);

            grabWidget(&browser, out(u"04_media_gallery"_s));
        }

        // Min-size stress check for Main Window (1000x615) in dpi150 profile
        if (profile == u"dpi150"_s) {
            browser.resize(1000, 615);
            pump(80);
            grabWidget(&browser, out(u"min_main_1000x615"_s));
            browser.resize(1240, 730);
            pump(60);
        }

        // ---------------------------------------------------------------------
        // 05_selection_bar (multi-select 4 cards + #selectionBar active)
        // ---------------------------------------------------------------------
        if (profile == u"full"_s) {
            auto *view = browser.gallery->videoView();
            const int cnt = qMin(4, browser.catalog()->rowCount());
            view->selectionModel()->clearSelection();
            for (int r = 0; r < cnt; ++r) {
                view->selectionModel()->select(browser.catalog()->index(r, 0), QItemSelectionModel::Select);
            }
            browser.syncSelection();
            pump(80);
            grabWidget(&browser, out(u"05_selection_bar"_s));
        }

        // ---------------------------------------------------------------------
        // 06_inspector_video (scroll inspector slightly so QuickPanel + SettingsCard + Backup switch are fully shown)
        // ---------------------------------------------------------------------
        if (profile == u"full"_s) {
            auto *view = browser.gallery->videoView();
            view->selectionModel()->setCurrentIndex(browser.catalog()->index(0, 0), QItemSelectionModel::ClearAndSelect);
            browser.focusVideo();
            browser.image(makeScenicImage(640, 360, 0, false));
            product.syncSettings();
            pump(80);
            if (auto *scroll = browser.findChild<QScrollArea *>(u"previewScroll"_s)) {
                scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
            }
            pump(80);
            grabWidget(&browser, out(u"06_inspector_video"_s));
            if (auto *scroll = browser.findChild<QScrollArea *>(u"previewScroll"_s)) {
                scroll->verticalScrollBar()->setValue(0);
            }
        }

        // ---------------------------------------------------------------------
        // 06_inspector_photo (Photo mode + PhotoSettingsFields + expanded advanced section)
        // ---------------------------------------------------------------------
        if (profile == u"full"_s || profile == u"dpi150"_s) {
            browser.setMediaKind(MediaKind::Image);
            until([&] { return browser.mediaKind() == MediaKind::Image && !browser.catalog()->updating(); }, 4000);
            Gallery::View pv;
            pv.page = Gallery::Page::Folder;
            pv.directory = root + "/DCIM/Camera";
            pv.folderTitle = u"DCIM/Camera"_s;
            browser.gallery->restoreView(pv);
            until([&] { return !browser.catalog()->updating() && browser.catalog()->rowCount() >= 5; }, 5000);
            populateRowMedia(MediaKind::Image);

            auto *view = browser.gallery->videoView();
            view->selectionModel()->setCurrentIndex(browser.catalog()->index(0, 0), QItemSelectionModel::ClearAndSelect);
            browser.focusVideo();
            browser.image(makeScenicImage(640, 480, 0, false));

            // Select explicit WebP format and expand Photo Advanced section so all rows are visible
            if (product.photoFields) {
                PhotoCompression pc;
                pc.format = image::Format::WebP;
                pc.lossless = false;
                pc.quality = 84;
                pc.options.stripCapture = true;
                product.photoFields->setValue(pc);
            }
            if (auto *advBtn = browser.findChild<QToolButton *>(u"productPhotoAdvanced"_s)) {
                if (!advBtn->isChecked()) advBtn->setChecked(true);
            }
            pump(80);
            if (auto *scroll = browser.findChild<QScrollArea *>(u"previewScroll"_s)) {
                scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
            }
            pump(80);
            grabWidget(&browser, out(u"06_inspector_photo"_s));

            // Switch back to Video mode for subsequent captures
            if (auto *scroll = browser.findChild<QScrollArea *>(u"previewScroll"_s)) {
                scroll->verticalScrollBar()->setValue(0);
            }
            browser.setMediaKind(MediaKind::Video);
            until([&] { return browser.mediaKind() == MediaKind::Video && !browser.catalog()->updating(); }, 4000);
            Gallery::View vv;
            vv.page = Gallery::Page::Folder;
            vv.directory = root + "/DCIM/Camera";
            vv.folderTitle = u"DCIM/Camera"_s;
            browser.gallery->restoreView(vv);
            until([&] { return !browser.catalog()->updating() && browser.catalog()->rowCount() >= 5; }, 5000);
            populateRowMedia(MediaKind::Video);
            browser.gallery->videoView()->selectionModel()->setCurrentIndex(browser.catalog()->index(0, 0), QItemSelectionModel::ClearAndSelect);
            browser.focusVideo();
            browser.image(makeScenicImage(640, 360, 0, false));
        }

        // ---------------------------------------------------------------------
        // 07_status_bar_active (Active #queueStrip with pulsing dot, tabular speed/progress, 6px bar, badge)
        // ---------------------------------------------------------------------
        // Inject active progress & Running state into Queue slot so both #queueStrip and #queueWindow show live active progress!
        for (auto &j : queue.items) {
            if (j.id == runningJobId) {
                j.state = queue::State::Running;
                break;
            }
        }
        queue.current.id = runningJobId;
        queue.current.step = queue::Queue::Step::Local;
        queue.current.last = queue::Progress{
            runningJobId, u"编码中"_s, u"hevc_nvenc"_s, u"s"_s, 86.0, 134.5, 3.8, 18.0, 148 * 1024 * 1024LL
        };
        product.renderProgress();
        if (profile == u"full"_s) {
            pump(80);
            grabWidget(&browser, out(u"07_status_bar_active"_s));
        }

        // ---------------------------------------------------------------------
        // 08_queue_window (Execution tab + Drafts tab + min-size 880x620)
        // ---------------------------------------------------------------------
        {
            auto &qw = product.window;
            qw.setConnectionSelected(true);
            qw.resize(960, 660);
            qw.showQueue();
            qw.views->setCurrentIndex(1); // Execution tab
            qw.changed();
            qw.notice(u"正在编码 2026年春季旅行_超长测试文件名_IMG_20260412_183045_HDR_ProRaw.mp4 · HEVC NVENC"_s, appearance::Status::Active);
            // Select the NeedsReview row so Approve button lights up Primary AND details card shows savings!
            if (qw.table && qw.table->model() && qw.table->model()->rowCount() >= 3) {
                qw.table->selectRow(2);
                qw.selectChanged();
            }
            pump(80);
            grabWidget(&qw, out(u"08_queue_window"_s));

            if (profile == u"dpi150"_s) {
                qw.resize(880, 620);
                pump(80);
                grabWidget(&qw, out(u"min_queue_880x620"_s));
                qw.resize(960, 660);
            }

            if (profile == u"full"_s) {
                qw.views->setCurrentIndex(0); // Drafts tab (shows reviewBatch toggle switch + clearDrafts + startBtn)
                qw.changed();
                if (qw.table && qw.table->model() && qw.table->model()->rowCount() > 0) {
                    qw.table->selectRow(0);
                    qw.selectChanged();
                }
                pump(80);
                grabWidget(&qw, out(u"08_queue_window_drafts"_s));
            }
        }

        // Clear synthetic active busy flag before launching modals/trials that check !jobs.busy()
        queue.current.id.clear();
        queue.current.step = queue::Queue::Step::Idle;
        queue.current.last = {};
        product.renderProgress();

        // ---------------------------------------------------------------------
        // 09_video_trial_studio (+ min-size 850x650) & 15_video_diagnostics
        // ---------------------------------------------------------------------
        if (profile == u"full"_s || profile == u"dpi150"_s) {
            const QString samplePng = work + u"/sample_frame.png"_s;
            const QString sampleMp4 = work + u"/2026年春季旅行_超长测试文件名_试压样片.mp4"_s;
            const bool haveVideo = createRealSampleVideo(paths.ffmpeg, samplePng, sampleMp4);
            if (!haveVideo) {
                std::fprintf(stderr, "WARN: ffmpeg sample video generation skipped/failed (%s)\n", qPrintable(paths.ffmpeg));
            } else {
                media::Settings trialSettings = media::withQuickPreset(media::Settings{}, media::PresetCompact);
                trialSettings.encoder = u"libx264"_s;
                trialSettings.minimumPercent = 0;
                trialSettings.skipIfLarger = false;
                auto *desk = media::createTrialDesk(&browser, tools, makeSoftwareOnlyCapabilities(), trialSettings,
                                                    u"2026年春季旅行_超长测试文件名_IMG_20260412_183045_HDR_ProRaw.mp4"_s,
                                                    sampleMp4, {}, {}, true, {}, work);
                desk->setAttribute(Qt::WA_DontShowOnScreen, true);
                desk->resize(980, 680);
                desk->show();
                // Wait for inspect to complete, then run real trial so A/B frames & savings badge render!
                auto *runBtn = desk->findChild<QPushButton *>(u"trialRun"_s);
                if (until([&] { return runBtn && runBtn->isEnabled() && !media::trialDeskBusy(desk); }, 10000)) {
                    runBtn->click();
                    auto *applyBtn = desk->findChild<QPushButton *>(u"trialApply"_s);
                    until([&] { return applyBtn && applyBtn->isEnabled() && !media::trialDeskBusy(desk); }, 25000);
                }
                pump(120);
                grabWidget(desk, out(u"09_video_trial_studio"_s));

                if (profile == u"dpi150"_s) {
                    desk->resize(850, 650);
                    pump(80);
                    grabWidget(desk, out(u"min_trial_850x650"_s));
                }
                desk->close();
                pump(60);
            }

            if (profile == u"full"_s) {
                // 15_video_diagnostics: open Desk on corrupt video so #deskDiagnostics appears
                const QString badVideo = work + u"/corrupt_clip.mp4"_s;
                writeFileBytes(badVideo, "not a valid mp4 stream");
                auto *badDesk = media::createTrialDesk(&browser, tools, makeRichCapabilities(), media::Settings{},
                                                       u"损坏源片_Corrupted_Clip_03.mp4"_s, badVideo, {}, {}, true, {}, work);
                badDesk->setAttribute(Qt::WA_DontShowOnScreen, true);
                badDesk->show();
                auto *diagBtn = badDesk->findChild<QPushButton *>(u"deskDiagnostics"_s);
                if (until([&] { return diagBtn && diagBtn->isVisible() && !media::trialDeskBusy(badDesk); }, 8000)) {
                    captureModal(out(u"15_video_diagnostics"_s), u"deskDiagnosticsDialog"_s, [&] {
                        diagBtn->click();
                    });
                }
                badDesk->close();
                pump(60);
            }
        }

        // ---------------------------------------------------------------------
        // 10_image_trial AND 10_jpeg_matte_picker (full profile)
        // ---------------------------------------------------------------------
        if (profile == u"full"_s) {
            // 10a: Image Trial Comparison (verified JPEG output with A/B dark cinema stages)
            {
                TrialSourceRef ref;
                ref.bytes = quint64(sampleJpgBytes.size());
                ref.name = jpgSrcPath;
                ref.adb = BrowseSelection{source.device, {FileObservation{root, jpgSrcPath, ref.bytes, 70, 501, 1775980800, "2026-04-12 18:30:45 +0000"}}};
                PhotoCompression choice;
                choice.format = image::Format::WebP;
                choice.lossless = false;
                choice.quality = 72;
                auto *imgTrial = new ImageTrialDialog(
                    browser, trialSource, tools, images, exportDir, ref, choice,
                    [](const TrialSourceRef &) { return true; },
                    [] { return false; },
                    [] {},
                    work);
                imgTrial->setAttribute(Qt::WA_DontShowOnScreen, true);
                imgTrial->show();
                until([&] { return imgTrial->hasVerifiedOutput() && !imgTrial->working(); }, 10000);
                pump(100);
                grabWidget(imgTrial, out(u"10_image_trial"_s));
                imgTrial->reject();
                pump(60);
            }

            // 10b: JPEG Matte Color Picker (transparent PNG targeting JPEG with matte == 0)
            {
                TrialSourceRef ref;
                ref.bytes = quint64(sampleRgbaBytes.size());
                ref.name = pngSrcPath;
                ref.adb = BrowseSelection{source.device, {FileObservation{root, pngSrcPath, ref.bytes, 70, 502, 1775980800, "2026-04-12 18:30:45 +0000"}}};
                PhotoCompression choice;
                choice.format = image::Format::Jpeg;
                choice.lossless = false;
                choice.matte = 0;
                ImageTrialDialog *imgTrial = nullptr;
                captureModal(out(u"10_jpeg_matte_picker"_s), u"imageMatteColorDialog"_s, [&] {
                    imgTrial = new ImageTrialDialog(
                        browser, trialSource, tools, images, exportDir, ref, choice,
                        [](const TrialSourceRef &) { return true; },
                        [] { return false; },
                        [] {},
                        work);
                    imgTrial->setAttribute(Qt::WA_DontShowOnScreen, true);
                    imgTrial->show();
                    until([&] { return !imgTrial || (!imgTrial->pulling() && !imgTrial->working() && !imgTrial->prompting()); }, 8000);
                });
                if (imgTrial) { imgTrial->reject(); pump(40); }
            }
        }

        // ---------------------------------------------------------------------
        // 11_video_trial_transfer (held pull at 44% progress)
        // ---------------------------------------------------------------------
        if (profile == u"full"_s) {
            trialSource.holdPull = true;
            VideoTrialLauncher launcher(browser, trialSource, tools);
            TrialSourceRef ref;
            ref.bytes = 220ULL << 20; // < 256 MiB so no confirmation popup blocks launch
            ref.name = root + "/DCIM/Camera/2026年春季旅行_超长测试文件名_IMG_20260412_183045_HDR_ProRaw.mp4";
            ref.adb = BrowseSelection{source.device, {FileObservation{root, ref.name, ref.bytes, 70, 503, 1775980800, "2026-04-12 18:30:45 +0000"}}};
            launcher.launch(ref, media::Settings{}, makeRichCapabilities(),
                            [](const TrialSourceRef &) { return true; },
                            [] { return false; },
                            {}, {}, {});
            pump(280); // > 250ms so throughput rate (MiB/s) displays cleanly
            if (trialSource.heldProgress) {
                trialSource.heldProgress(97ULL << 20, ref.bytes);
            }
            pump(60);
            if (auto *dlg = launcher.widget()) {
                grabWidget(dlg, out(u"11_video_trial_transfer"_s));
            }
            launcher.cancelIfPulling();
            trialSource.holdPull = false;
            pump(60);
        }

        // ---------------------------------------------------------------------
        // 12_advanced_video AND 12_preset_manager
        // ---------------------------------------------------------------------
        if (profile == u"full"_s) {
            captureModal(out(u"12_advanced_video"_s), u"mediaAdvanced"_s, [&] {
                media::editAdvanced(&browser, media::withQuickPreset(media::Settings{}, media::PresetBalanced),
                                    makeRichCapabilities(), true);
            });
            captureModal(out(u"12_preset_manager"_s), u"mediaPresets"_s, [&] {
                product.openPresets();
            });
        }

        // ---------------------------------------------------------------------
        // 13_software_settings AND 13_cache_manager
        // ---------------------------------------------------------------------
        if (profile == u"full"_s || profile == u"dpi150"_s) {
            captureModal(out(u"13_software_settings"_s), u"queueSettingsWindow"_s, [&] {
                product.window.showSettings();
            });
            captureModal(out(u"13_cache_manager"_s), u"cacheManagerDialog"_s, [&] {
                product.openCacheManager(&browser);
            });
        }

        // ---------------------------------------------------------------------
        // 14_photo_batch_confirm, 14_export_conflict, 14_edit_draft_preset
        // ---------------------------------------------------------------------
        if (profile == u"full"_s || profile == u"dpi150"_s) {
            PhotoCompression chosen;
            chosen.format = image::Format::Jpeg;
            chosen.quality = 85;
            chosen.matte = 0; // Causes transparent PNG to need choice!
            QList<PhotoBatchRow> rows = {
                {"k1", root + "/DCIM/Camera/2026年春季旅行_超长测试文件名_IMG_20260412_183045_HDR_ProRaw.heic", image::Format::Heif, {}},
                {"k2", root + "/DCIM/Camera/Screenshot_20260412_UI设计对比图.png", image::Format::Png, {}},
                {"k3", root + "/DCIM/Camera/IMG_20260411_樱花大道人像.jpg", image::Format::Jpeg, {}},
                {"k4", root + "/DCIM/Camera/Sticker_动图表情包.gif", image::Format::Unknown, {}},
            };
            auto decide = [](const PhotoBatchRow &r, const PhotoCompression &c) -> PhotoDecision {
                if (r.name.endsWith(".gif")) {
                    return {std::nullopt, u"GIF 动图"_s, u"动图只可浏览，不支持静态压缩"_s, {}, true};
                }
                if (r.sourceFormat == image::Format::Png && c.format == image::Format::Jpeg && c.matte == 0) {
                    return {std::nullopt, u"需选择透明底色"_s, u"PNG 含透明通道，转为 JPEG 需选择不透明底色或改用 PNG/WebP"_s, {}, false};
                }
                QJsonObject p{{u"outputFormat"_s, int(c.format)}, {u"quality"_s, c.quality}};
                return {p, u"将压缩为 "_s + image::formatName(c.format == image::Format::Unknown ? r.sourceFormat : c.format),
                        u"校验通过且体积更小时才写回"_s, {}, false};
            };
            for (auto &r : rows) r.decision = decide(r, chosen);
            QList<queue::ExportIssue> batchIssues = {
                {u"RAW_20260408_雪山日落.dng"_s, u"原始 DNG 文件仅支持另存为显影副本，不能原位替换"_s}
            };
            captureModal(out(u"14_photo_batch_confirm"_s), u"productPhotoBatch"_s, [&] {
                runPhotoBatchDialog(&browser, queue::OutputMode::PhoneReplace, chosen, rows, batchIssues, decide, true, true);
            });
        }

        if (profile == u"full"_s) {
            // 14b: Export Conflict (#videoExportChoices)
            {
                QList<queue::SourceItem> conflictItems;
                queue::SourceItem s1;
                s1.kind = MediaKind::Video;
                s1.sourceFolder = u"DCIM/Camera"_s;
                s1.adbDevice = source.device;
                s1.adbFile = FileObservation{root, root + "/DCIM/Camera/New_4K_Clip_01.mkv", 312000000ULL, 70, 701, 1775980800, "2026-04-12 18:30:45 +0000"};
                conflictItems << s1;

                queue::SourceItem s2 = s1;
                s2.adbFile = FileObservation{root, root + "/DCIM/Camera/New_Travel_Clip_02.mov", 198000000ULL, 70, 702, 1775980800, "2026-04-12 18:30:45 +0000"};
                conflictItems << s2;

                queue::VideoReviews reviews;
                reviews.insert(s1.idKey(), queue::VideoReview{
                    QJsonObject{{u"confirmedTrackDetails"_s, QJsonArray{
                        u"音轨 #1 (FLAC 5.1) 将转为双声道 AAC-LC 192 kbps 以保证手机兼容"_s,
                        u"字幕轨 #2 (PGS 图形字幕) 无法封装进 MP4，导出时将自动省略"_s
                    }}}, {}});
                QList<queue::ExportIssue> issues = {
                    {u"2026年春季旅行_超长测试文件名_IMG_20260412_183045_HDR_ProRaw.mp4"_s, u"已在队列中，未重复加入"_s},
                    {u"Corrupted_Stream_08.mts"_s, u"未检测到有效视频轨，无法生成压缩计划"_s}
                };
                captureModal(out(u"14_export_conflict"_s), u"videoExportChoices"_s, [&] {
                    product.window.submitVideos(conflictItems, media::Settings{}, queue::OutputMode::Computer, true, {}, &reviews, issues);
                });
            }

            // 14c: Edit Draft Preset
            {
                auto &qw = product.window;
                qw.views->setCurrentIndex(0); // Drafts tab
                qw.changed();
                if (qw.table && qw.table->model() && qw.table->model()->rowCount() > 0) {
                    qw.table->selectRow(0);
                    qw.selectChanged();
                }
                captureModal(out(u"14_edit_draft_preset"_s), QString{}, [&] {
                    qw.editDraftPreset();
                });
            }
        }

        // ---------------------------------------------------------------------
        // 15_hardware_dialog, 15_task_report, 15_queue_image_quicklook, 15_danger_confirm
        // ---------------------------------------------------------------------
        if (profile == u"full"_s) {
            // 15a: Hardware Capabilities
            {
                QPointer<QDialog> hwSlot;
                showHardwareDialog(&browser, queue, hwSlot);
                if (hwSlot) {
                    hwSlot->setAttribute(Qt::WA_DontShowOnScreen, true);
                    pump(80);
                    grabWidget(hwSlot, out(u"15_hardware_dialog"_s));
                    hwSlot->close();
                    pump(40);
                }
            }

            // 15b: Task Report
            {
                auto &qw = product.window;
                qw.views->setCurrentIndex(1); // Execution tab
                qw.changed();
                // Select NeedsReview job with full checks report
                if (qw.table && qw.table->model()) {
                    for (int r = 0; r < qw.table->model()->rowCount(); ++r) {
                        qw.table->selectRow(r);
                        qw.selectChanged();
                        if (qw.selected() && qw.selected()->id == reviewJobId) break;
                    }
                }
                qw.showReport();
                pump(80);
                if (auto *rep = qw.findChild<QDialog *>(u"queueReportWindow"_s)) {
                    grabWidget(rep, out(u"15_task_report"_s));
                    rep->close();
                    pump(40);
                }
            }

            // 15c: Queue Image Quick Look dark stage
            {
                image::PreviewFrames frames;
                frames.fit = makeScenicImage(760, 480, 2, false);
                frames.detail = makeScenicImage(600, 600, 2, false);
                frames.colorLimited = true;
                product.window.showImageReviewDialog(
                    u"2026年春季旅行_京都岚山夜景_IMG_8831.heic"_s,
                    u"12.4 MiB → 3.1 MiB · 节省 75.0%"_s,
                    frames);
                pump(80);
                if (product.window.imageReviewDialog) {
                    grabWidget(product.window.imageReviewDialog, out(u"15_queue_image_quicklook"_s));
                    product.window.imageReviewDialog->close();
                    pump(40);
                }
            }
        }

        // 15d: Danger Confirmation Dialog (full + hc)
        if (profile == u"full"_s || profile == u"hc"_s) {
            auto *box = makeConfirmBox(
                &browser,
                u"确认替换手机原件？"_s,
                u"本次操作将使用压缩并校验通过的新文件覆盖手机中的 4 个原始视频。\n"
                u"由于未勾选「在电脑保留原件备份」，覆盖后原视频将无法通过本程序恢复。\n\n"
                u"确定要继续替换手机原件吗？"_s,
                u"确认替换原件"_s,
                appearance::Button::Danger);
            box->setAttribute(Qt::WA_DontShowOnScreen, true);
            box->setModal(false);
            box->show();
            pump(80);
            grabWidget(box, out(u"15_danger_confirm"_s));
            box->close();
            delete box;
            pump(40);
        }

        product.window.close();
        browser.close();
        pump(40);
    }
};

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    app.setApplicationName(u"PhoneShrink"_s);

    SilentWindowFilter silentFilter(&app);
    app.installEventFilter(&silentFilter);

    QString modeStr = u"light"_s;
    QString profile = u"full"_s;
    QString outDir = u"screenshots/light"_s;
    QString prefix;

    const auto args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == u"--mode"_s && i + 1 < args.size()) modeStr = args[++i];
        else if (args[i] == u"--profile"_s && i + 1 < args.size()) profile = args[++i];
        else if (args[i] == u"--out"_s && i + 1 < args.size()) outDir = args[++i];
        else if (args[i] == u"--prefix"_s && i + 1 < args.size()) prefix = args[++i];
    }

    appearance::Mode mode = appearance::Mode::Light;
    if (modeStr == u"dark"_s) mode = appearance::Mode::Dark;
    else if (modeStr == u"system"_s) mode = appearance::Mode::System;

    appearance::install(app, mode);

    QIcon appIcon;
    for (const int sz : {16, 24, 32, 48, 64, 128, 256}) {
        appIcon.addFile(u":/phoneshrink/app-icon/%1.png"_s.arg(sz), {sz, sz});
    }
    app.setWindowIcon(appIcon);

    std::fprintf(stdout, "QA_START platform=%s mode=%s profile=%s out=%s screenDpr=%.2f\n",
                 qPrintable(QGuiApplication::platformName()),
                 qPrintable(modeStr), qPrintable(profile), qPrintable(outDir),
                 QGuiApplication::primaryScreen() ? QGuiApplication::primaryScreen()->devicePixelRatio() : 1.0);
    std::fflush(stdout);

    try {
        phoneshrink::TestAccess<VisualQaTag>::runSuite(modeStr, profile, outDir, prefix);
        std::fprintf(stdout, "QA_DONE ok\n");
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "QA_FAIL: %s\n", e.what());
        return 1;
    }
}
