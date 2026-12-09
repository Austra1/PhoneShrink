#pragma once
#include "device/adb.h"
#include "device/protocol.h"
#include <QHash>
#include <QSet>
#include <array>

namespace phoneshrink {
struct ScanToken {
    DeviceRef device;
    quint64 generation = 0;
    MediaKind kind = MediaKind::Video;
    bool operator==(const ScanToken &) const = default;
};
struct BoundRoot { QByteArray path; quint64 dev = 0; bool primary = true; };
struct DirectoryGroup { QByteArray parent; qsizetype items = 0; quint64 bytes = 0; QString label{}; };
enum class ScanPhase {
    Waiting, ChooseDevice, Unauthorized, Offline, Binding, Scanning, Complete, Empty,
    Partial, Cancelled, Disconnected, RootUnavailable, Unsupported, Timeout
};
enum class ScanIssue { None, Permission, Unreadable, Protocol };
struct VolumeScan { BoundRoot root; ScanPhase phase = ScanPhase::Waiting; ScanIssue issue = ScanIssue::None; qsizetype omitted = 0; };
struct LibraryState {
    ScanToken token;
    BoundRoot root;
    ScanPhase phase = ScanPhase::Waiting;
    ScanIssue issue = ScanIssue::None;
    qsizetype omitted = 0;
    QVector<VolumeScan> volumes;
    bool waitingForTransfer = false;
    qsizetype staleItems = 0;
};

class VideoLibrary final : public QObject {
    Q_OBJECT
public:
    using Cancel = std::function<void()>;
    using Read = std::function<Cancel(const DeviceRef &, const QByteArray &script, int idleMs, Command::Done, Command::Chunk)>;
    using FolderDone = std::function<void(ScanPhase, ScanIssue)>;
    explicit VideoLibrary(AdbService &adb);
    explicit VideoLibrary(Read read);
    ~VideoLibrary() override;

    void updateDevices(const QVector<DeviceRef> &devices);
    void clearSession();
    void choose(qsizetype row);
    qsizetype selectedRow() const { return row; }
    const DeviceRef &selectedDevice() const { return device; }
    bool canRefresh() const;
    bool busy() const;
    MediaKind mediaKind() const { return kind; }
    void setMediaKind(MediaKind);
    void refresh();
    bool refreshFolder(const QByteArray &parent, FolderDone);
    bool refreshingFolder() const { return bool(folderRead); }
    void stop();
    void prioritizeTransfer(bool);
    LibraryState state() const { return state(kind); }
    LibraryState state(MediaKind) const;
    const QHash<QByteArray, DirectoryGroup> &groups() const { return view(kind).directories; }
    const QHash<QByteArray, FileObservation> &files() const { return view(kind).observations; }
    qsizetype fileCount(MediaKind k) const { return view(k).observations.size(); }
    QVector<DirectoryGroup> groupsIn(const BoundRoot &) const;
    QVector<FileObservation> filesIn(const QByteArray &parent) const;
    bool fresh(const ScanToken &, const QVector<FileObservation> &) const;
    void refreshReplaced(MediaKind, const DeviceRef &, const FileObservation &before);
    void refreshPath(MediaKind, const DeviceRef &, const QByteArray &root, const QByteArray &path);
    void applyObserved(MediaKind, const DeviceRef &, const FileObservation &file);
signals:
    void deviceChanged();
    void reset();
    void projectionChanged();
    void delta(const ScanToken &, const BoundRoot &, const QVector<FileObservation> &, const QVector<DirectoryGroup> &);
    void folderDelta(const ScanToken &, const BoundRoot &, const DirectoryGroup &, const QVector<FileObservation> &, const QVector<QByteArray> &removed);
    void changed();
private:
    struct Projection {
        QHash<QByteArray, FileObservation> observations;
        QHash<QByteArray, DirectoryGroup> directories;
        QHash<QByteArray, QVector<QByteArray>> members;
        QHash<QByteArray, qsizetype> volumeCounts;
        QSet<QByteArray> changedFiles, changedGroups, refreshed;
        struct Pending { FileObservation before; quint64 id = 0; Cancel cancel; int retries = 0; };
        QHash<QByteArray, Pending> pending;
    };
    void select(qsizetype index, bool explicitChoice);
    void setPhase(ScanPhase, ScanIssue issue = ScanIssue::None);
    void abandon();
    void clearIndex();
    void bind(quint64 id);
    void bindRoots(quint64 id);
    void nextVolume(quint64 id);
    void enumerate(quint64 id);
    void accept(FileObservation file);
    bool upsert(MediaKind, FileObservation);
    bool removeEntry(Projection &, const QByteArray &parent, const QByteArray &path, bool pruneMember);
    void publish();
    void inspectReplacement(MediaKind, const FileObservation &);
    void inspectReplacements();
    const BoundRoot *bound(const FileObservation &) const;
    void finish(ToolResult result, bool valid, bool complete);
    void applyFolder(const BoundRoot &, const QByteArray &, QHash<QByteArray, FileObservation>, bool complete);
    void cancelFolder(bool notify);
    Projection &view(MediaKind k) { return projections[mediaSlot(k)]; }
    const Projection &view(MediaKind k) const { return projections[mediaSlot(k)]; }

    Read read;
    Cancel cancel;
    struct FolderRead;
    std::shared_ptr<FolderRead> folderRead;
    QVector<DeviceRef> devices;
    DeviceRef device, featuresVerifiedDevice;
    QByteArray preferred;
    quint64 preferredTransport = 0, request = 0, generation = 0, replacementSequence = 0, activeReplacement = 0;
    qsizetype row = -1, volumeIndex = -1, volumeStartRows = 0;
    MediaKind kind = MediaKind::Video;
    LibraryState scan;
    bool preferTransfer = false, streamValid = true;
    std::array<Projection, 2> projections;
    std::optional<CatalogFrames> frames;
};
}
