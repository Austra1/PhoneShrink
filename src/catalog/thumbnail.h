#pragma once
#include "catalog/library.h"
#include <QImage>
#include <atomic>
#include <memory>

namespace phoneshrink {
template<class> struct TestAccess;
struct ThumbBudget {
    static constexpr quint64 MiB = 1024 * 1024, Small = 12 * MiB, DefaultMaxBytes = 16 * MiB;
    quint64 maxBytes = DefaultMaxBytes, used = 0;
    int attempts = 0;
};
enum class ThumbResult { Ready, Unavailable, Cancelled };
struct ImagePreview { QImage image; BrowseMedia media; QString message; };
ImagePreview decodeStillPreview(QByteArray bytes, bool explicitPreview, const std::atomic_bool *cancel = nullptr);
bool gifName(QByteArrayView path);
inline constexpr quint64 GifPreviewBytes = 24 * ThumbBudget::MiB;
quint64 gifPreviewNext(quint64 have, quint64 fileBytes);
std::optional<ImagePreview> decodeGifPrefix(QByteArrayView bytes, bool explicitPreview, bool lastRead);
QImage imageCard(const QImage &frame);
bool imageHasVisiblePixels(const QImage &image);

class ThumbTask final : public QObject {
    template<class> friend struct ::phoneshrink::TestAccess;
public:
    using Done = std::function<void(ThumbResult, QImage)>;
    using ImageDone = std::function<void(ThumbResult, ImagePreview)>;
    static constexpr quint64 ImagePreviewBytes = 64 * ThumbBudget::MiB;
    static bool supports(const FileObservation &, MediaKind = MediaKind::Video, bool explicitPreview = false);
    ThumbTask(QObject *owner, const RunPaths &, const VideoLibrary::Read &, DeviceRef, FileObservation, std::shared_ptr<ThumbBudget>, Done);
    ThumbTask(QObject *owner, const RunPaths &, const VideoLibrary::Read &, DeviceRef, FileObservation, std::shared_ptr<ThumbBudget>, MediaKind, Done);
    ThumbTask(QObject *owner, const RunPaths &, const VideoLibrary::Read &, DeviceRef, FileObservation, ImageDone);
    ~ThumbTask() override;
    void cancel();
private:
    ThumbTask(QObject *, const RunPaths &, const VideoLibrary::Read &, DeviceRef, FileObservation, std::shared_ptr<ThumbBudget>, MediaKind, Done, ImageDone);
    void startTask();
    void readGif();
    void readStill();
    void decode();
    void output();
    void receiveFrame();
    void supply(quint64 offset, int size);
    void fetch(quint64 offset, quint64 size, std::function<void(QByteArray)>);
    void stop(ThumbResult);
    void complete();

    RunPaths paths;
    VideoLibrary::Read read;
    DeviceRef device;
    FileObservation source;
    std::shared_ptr<ThumbBudget> budget;
    Done deliver;
    ImageDone deliverImage;
    MediaKind kind;
    ImagePreview still;
    VideoLibrary::Cancel cancelShell;
    QProcess helper;
    QTimer deadline;
    QHash<quint64, QByteArray> blocks;
    QByteArray smallFile, pipe, frameBytes;
    QImage image;
    QSize frameSize;
    std::shared_ptr<std::atomic_bool> decodeCancel = std::make_shared<std::atomic_bool>(false);
    ThumbResult result = ThumbResult::Unavailable;
    quint64 reservedBytes = 0;
    bool waiting = false, decoding = false, stopping = false, scheduled = false, countedAttempt = false;
};
}
