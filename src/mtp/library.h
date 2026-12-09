#pragma once
#include "queue/source.h"
#include <QPointer>
#include <QThread>
#include <atomic>

namespace phoneshrink::mtp {
enum class Code { Ok, Partial, Cancelled, Disconnected, Permission, Unsupported, Identity, Unavailable, Io, NotFound, ScanStalled };
struct Status { Code code = Code::Ok; QString detail; bool ok() const { return code == Code::Ok; } };
struct Failure { Status status; };
struct Scope { MtpDeviceRef device; quint64 generation = 0; bool operator==(const Scope &) const = default; };
enum class Storage { Internal, Removable, Other };
struct Volume { QString id, puid, label; Storage storage = Storage::Other; std::optional<quint64> capacity, available; };
enum class EntryType { Directory, Video, Image };
struct Entry { QString id, parentId, volumeId; EntryType type = EntryType::Directory; MtpSnapshot view; BrowseMedia media; };
struct Batch { QVector<Volume> volumes; QVector<Entry> entries; };
struct Folder { QString id, puid, volumeId, volumePuid; };
using Ticket = std::shared_ptr<std::atomic_bool>;
using Progress = std::function<void(quint64, quint64)>;
using Chunk = std::function<void(const QByteArray &)>;
using Prefix = std::function<bool(const QByteArray &)>;

class Edit {
public:
    static constexpr int MaxChunk = 64 * 1024;
    virtual ~Edit() = default;
    virtual quint64 freeBytes() = 0;
    virtual MtpSnapshot observe() = 0;
    virtual QByteArray read(quint64 offset, int length) = 0;
    virtual void streamVisible(const Chunk &) = 0;
    virtual void begin() = 0;
    virtual bool write(quint64 offset, QByteArray bytes) = 0;
    virtual void truncate(quint64 bytes) = 0;
    virtual void end() = 0;
    virtual void abort() noexcept {}
};
struct InventoryProblems { qsizetype inaccessible = 0, incompatible = 0, unavailable = 0; };
struct Inventory { QVector<MtpDeviceRef> devices; InventoryProblems problems; QSet<QString> noInPlaceEditSessions{}; };

class Driver {
public:
    virtual ~Driver() = default;
    virtual QVector<MtpDeviceRef> inventory(const Ticket &) = 0;
    virtual Inventory probeInventory(const Ticket &t) { return {inventory(t), {}}; }
    virtual void forget(const MtpDeviceRef &) = 0;
    virtual Status scan(const MtpDeviceRef &, const Ticket &, const std::function<void(Batch)> &) = 0;
    virtual Status scanFolder(const MtpDeviceRef &, const Folder &, const Ticket &, QVector<Entry> &) { return {Code::Unsupported, "此连接无法读取指定文件夹"}; }
    virtual MtpSnapshot identify(const MtpDeviceRef &, const Entry &, const Ticket &) = 0;
    virtual void checkPreview(const MtpDeviceRef &d, const Entry &row, const Ticket &t) { identify(d, row, t); }
    virtual MtpSnapshot rebind(const MtpOrigin &, const Ticket &) = 0;
    virtual Entry locateEdited(const MtpOrigin &, const Ticket &) { throw Failure{{Code::Unsupported, "无法定向刷新此对象，请刷新媒体库"}}; }
    virtual void stream(const MtpDeviceRef &, const Entry *, const MtpSnapshot *, const Ticket &, const Chunk &) = 0;
    virtual void streamCopyReadback(const MtpDeviceRef &device, const MtpSnapshot &entry, const Ticket &t, const Chunk &chunk) {
        stream(device, nullptr, &entry, t, chunk);
    }
    virtual void streamPrefix(const MtpDeviceRef &, const Entry &, const Ticket &, quint64 limit, const Prefix &);
    virtual QByteArray thumbnail(const MtpDeviceRef &, const Entry &, const Ticket &) = 0;
    virtual std::unique_ptr<Edit> openEdit(const MtpOrigin &, const Ticket &) = 0;
    virtual std::unique_ptr<Edit> openJournaledEdit(const MtpOrigin &r, const Ticket &t) { return openEdit(r, t); }
    using BeforeCreate = std::function<bool()>;
    virtual MtpSnapshot createCopy(const MtpOrigin &, const QString &, queue::VerifiedFile &, const Ticket &) {
        throw Failure{{Code::Unsupported, "当前 MTP 驱动没有排他新建路线"}};
    }
    virtual MtpSnapshot createCopy(const MtpOrigin &origin, const QString &name, queue::VerifiedFile &source,
                                   const Ticket &t, const BeforeCreate &beforeCreate) {
        if (beforeCreate && !beforeCreate()) throw Failure{{Code::Cancelled, "已停止或无法登记新建意图；未新建手机文件"}};
        return createCopy(origin, name, source, t);
    }
    virtual MtpSnapshot createCopy(const MtpOrigin &origin, const QString &name, queue::VerifiedFile &source,
                                   const Ticket &t, const BeforeCreate &beforeCreate, const Progress &) {
        return createCopy(origin, name, source, t, beforeCreate);
    }
};
std::unique_ptr<Driver> makeWpdDriver();

class Library final : public QObject, public queue::MtpSource {
    Q_OBJECT
public:
    using Factory = std::function<std::unique_ptr<Driver>()>;
    using Done = std::function<void(Status)>;
    using SelectionDone = std::function<void(Status, MtpSelection)>;
    struct RejectedEntry { Entry entry; Status failure; };
    using ExportSelectionDone = std::function<void(Status, MtpSelection, QVector<RejectedEntry>)>;
    using ThumbnailDone = std::function<void(Status, QByteArray)>;
    using OwnerCall = std::function<bool(std::function<bool()>)>;
    using PostCall = std::function<void(std::function<void()>)>;
    using EditWork = std::function<void(Edit &, const OwnerCall &)>;
    using TrackedEditWork = std::function<void(Edit &, const OwnerCall &, const PostCall &)>;
    using CopyWork = std::function<void(Driver &, const Ticket &, const OwnerCall &)>;
    using TrackedCopyWork = std::function<void(Driver &, const Ticket &, const OwnerCall &, const PostCall &)>;

    explicit Library(QObject *parent = nullptr, Factory = makeWpdDriver);
    ~Library() override;
    Ticket refreshDevices(Done = {});
    QVector<MtpDeviceRef> devices() const { return found; }
    InventoryProblems inventoryProblems() const { return foundProblems; }
    Scope select(const MtpDeviceRef &);
    void clearSelection();
    void disconnect(const MtpDeviceRef &);
    bool live(const Scope &) const;
    bool scanAvailable() const;
    bool current(const MtpDeviceRef &) const override;
    bool supportsInPlaceEdit(const MtpDeviceRef &ref) const { return current(ref) && !noEditSessions.contains(ref.sessionId); }
    std::optional<MtpDeviceRef> reconnect(const MtpDeviceKey &) const override;
    Ticket scan(Scope, std::function<void(Scope, Batch)>, Done);
    Ticket scanFolder(Scope, Folder, std::function<void(Status, QVector<Entry>)>);
    Ticket identify(Scope, QVector<Entry>, MediaKind, SelectionDone);
    Ticket identifyForExport(Scope, QVector<Entry>, MediaKind, ExportSelectionDone);
    Ticket rebind(MtpOrigin, Done);
    Ticket locateEdited(Scope, MtpSnapshot, std::function<void(Status, Entry)>);
    Ticket thumbnail(Scope, Entry, ThumbnailDone);
    Ticket previewPrefix(Scope, Entry, quint64 limit, Prefix consume, Done, Prefix acceptThumbnail = {});
    Ticket checkPreview(Scope, Entry, Done);
    Ticket preview(Scope, Entry, QString newLocal, Progress, Done);
    Ticket fetch(MtpOrigin, QString newLocal, Progress, Done);
    void pull(MtpOrigin, const QString &local, queue::MtpSource::Done) override;
    void pullTracked(MtpOrigin, const QString &local, queue::MtpSource::Done, mtp::Progress) override;
    void stop() override;
    static void cancel(const Ticket &t);
    Ticket edit(MtpOrigin, EditWork, Done, bool journaled = false);
    Ticket editTracked(MtpOrigin, TrackedEditWork, Done, bool journaled = false);
    Ticket copy(MtpOrigin, CopyWork, Done);
    Ticket copyTracked(MtpOrigin, TrackedCopyWork, Done);
signals:
    void devicesChanged();
    void scanSessionLost(const QString &detail);
    void inventorySessionLost();
private:
    struct Worker; struct Read;
    enum class ReadKind { File, Scan, Inventory };
    std::shared_ptr<Worker> io;
    QThread *thread = nullptr;
    QObject *dispatch = nullptr;
    static constexpr int maxQuarantinedWorkers = 3;
    QVector<QPointer<QThread>> quarantined;
    QVector<MtpDeviceRef> found;
    InventoryProblems foundProblems;
    QSet<QString> noEditSessions;
    QVector<std::weak_ptr<std::atomic_bool>> all, browsing;
    QVector<QPair<MtpDeviceRef, std::weak_ptr<std::atomic_bool>>> deviceWork;
    Scope chosen;
    quint64 sequence = 0, inventoryRequest = 0, requestId = 0;
    Ticket pulling;
    Ticket issue(bool browse = false);
    void startWorker(Factory);
    quint64 run(Ticket, std::function<void(Driver &)>, Done, MtpDeviceRef = {});
    int activeQuarantined() const;
    bool quarantineAvailable() const;
    void runRead(Ticket, const MtpDeviceRef &, std::function<void(Driver &)>, Done, ReadKind = ReadKind::File);
    void quarantineRead(quint64 request, const Status &, ReadKind);
    Ticket identifyRows(Scope, QVector<Entry>, MediaKind, bool permitPartial, ExportSelectionDone);
    Ticket exportFile(std::optional<Scope>, MtpOrigin, std::optional<Entry>, QString, Progress, Done);
};
}
