#pragma once
#include <QImage>
#include <QSizeF>
#include <QTemporaryDir>
#include <optional>
#include "device/adb.h"
namespace phoneshrink {
template<class> struct TestAccess;
std::optional<BrowseMedia> parseMedia(const QByteArray &json, quint64 bytes);
BrowseMedia failedMedia();
QSize previewPlayWindowSize(const QSizeF &displaySize, const QSize &availableScreen);
QSize previewPlayWindowSize(const QByteArray &probeJson, const QSize &availableScreen);
struct PreviewCopy { QString path; std::shared_ptr<QTemporaryDir> owned; };

class Preview final : public QObject {
    Q_OBJECT
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    static constexpr quint64 AutoBytes = 16 * 1024 * 1024;
    Preview(RunPaths paths, AdbService *adb, QObject *parent = nullptr);
    ~Preview() override;
    void open(const DeviceRef &, const FileObservation &, const QString &fixtureFile, bool play, bool explicitRead);
    void openLocal(const QString &, quint64 bytes, std::shared_ptr<QTemporaryDir>, bool play);
    void close();
    bool busy() const { return reading; }
    bool playing() const { return !player.isNull(); }
    qint64 playbackPid() const { return player ? player->pid() : 0; }
    std::optional<PreviewCopy> completedCopy(const DeviceRef &, const FileObservation &) const;
    bool cached(const DeviceRef &device, const FileObservation &source) const;
    void setScratchDirectory(QString dir) { scratchDir = std::move(dir); }
    QString resolvedScratchDirectory() const;
signals:
    void message(QString message);
    void metadata(BrowseMedia media);
    void frame(QImage image);
    void stateChanged();
private:
    struct Input {
        quint64 id;
        FileObservation source;
        DeviceRef device;
        QString local;
        std::shared_ptr<QTemporaryDir> cache;
        std::optional<BrowseMedia> media;
        quint64 localBytes = 0;
        QSizeF displaySize{};
        int videoStreamIndex = -1;
    };
    using Item = std::shared_ptr<Input>;
    bool live(const Item &item) const;
    void probe(Item item);
    void grabFrame(Item item, double seekSeconds, bool allowFallback);
    void play(Item item);
    void fail(Item item, const QString &reason);
    void readState(bool value);
    RunPaths paths;
    QString scratchDir;
    AdbService *adb;
    QPointer<Command> work, player;
    Item selected;
    quint64 sequence = 0;
    bool reading = false, wantsPlay = false;
};
}
