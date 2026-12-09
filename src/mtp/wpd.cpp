#include "mtp/wpd_wire.h"
#include "mtp/read_cancellation.h"
#include "contracts/media_types.h"
#include <QDate>
#include <QElapsedTimer>
#include <QHash>
#include <QMutex>
#include <QQueue>
#include <QSet>
#include <QUuid>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <map>
#include <vector>

namespace phoneshrink::mtp {
namespace wpd {
namespace { std::atomic<ComCreateFn> gComCreate{nullptr}; }
ComCreateFn comCreateHook() { return gComCreate.load(std::memory_order_acquire); }
ComCreateFn setComCreateHook(ComCreateFn fn) { return gComCreate.exchange(fn, std::memory_order_acq_rel); }
}
namespace {
using namespace wpd;
constexpr ULONG Fixed = WPD_STORAGE_TYPE_FIXED_RAM, Removable = WPD_STORAGE_TYPE_REMOVABLE_RAM;
constexpr quint16 FolderFormat = 0x3001;
struct Apartment { Apartment() { check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), u"初始化 WPD 工作线程"); } ~Apartment() { CoUninitialize(); } };
template<class T> T unique(const QVector<T> &rows, const std::function<bool(const T &)> &match, QString reason) {
    std::optional<T> found;
    for (const auto &x : rows) if (match(x)) { if (found) fail(Code::Identity, reason); found = x; }
    if (!found) fail(Code::Identity, reason);
    return *found;
}
QString pnpId(QString path) {
    if (!path.startsWith(QStringLiteral("\\\\?\\"))) return {};
    const auto at = path.lastIndexOf("#{");
    if (at <= 4) return {};
    path = path.mid(4, at - 4).replace('#', '\\').toUpper();
    return path.startsWith(QStringLiteral("USB\\VID_")) && !path.startsWith(QStringLiteral("USB\\VID_05AC&")) ? path : QString{};
}
QString timeValue(IPortableDeviceValues &p, REFPROPERTYKEY key) {
    Variant raw; if (FAILED(p.GetValue(key, &raw.v))) return {};
    if (raw.v.vt == VT_DATE) return "date:" + QString::number(raw.v.date, 'g', 17);
    if (raw.v.vt == VT_FILETIME) return "filetime:" + QString::number((quint64(raw.v.filetime.dwHighDateTime) << 32) | raw.v.filetime.dwLowDateTime);
    return raw.string();
}
void setModifiedProperty(IPortableDeviceValues &fields, const QString &frozen) {
    if (frozen.isEmpty()) return;
    if (frozen.startsWith(QStringLiteral("date:"))) {
        bool ok = false;
        const double d = QStringView(frozen).mid(5).toDouble(&ok);
        if (ok && std::isfinite(d)) {
            PROPVARIANT pv{}; pv.vt = VT_DATE; pv.date = d;
            (void)fields.SetValue(WPD_OBJECT_DATE_MODIFIED, &pv);
        }
        return;
    }
    if (const auto ticks = queue::mtpModificationTime(frozen)) {
        FILETIME utcFt{DWORD(*ticks), DWORD(*ticks >> 32)};
        SYSTEMTIME utcSt{}, localSt{};
        FILETIME localFt{};
        if (FileTimeToSystemTime(&utcFt, &utcSt) &&
            SystemTimeToTzSpecificLocalTime(nullptr, &utcSt, &localSt) &&
            SystemTimeToFileTime(&localSt, &localFt)) {
            const quint64 subSecTicks = *ticks % 10000000ULL;
            const quint64 localBase = (quint64(localFt.dwHighDateTime) << 32) | localFt.dwLowDateTime;
            const quint64 localTicks = (localBase / 10000000ULL) * 10000000ULL + subSecTicks;
            constexpr qint64 kTicksPerDay = 864000000000LL;
            const qint64 epochDays = QDate(1601, 1, 1).daysTo(QDate(1899, 12, 30));
            const qint64 daysSince1601 = qint64(localTicks / quint64(kTicksPerDay));
            const qint64 remTicks = qint64(localTicks % quint64(kTicksPerDay));
            const qint64 oleDays = daysSince1601 - epochDays;
            const double frac = double(remTicks) / double(kTicksPerDay);
            PROPVARIANT pv{}; pv.vt = VT_DATE;
            pv.date = oleDays >= 0 ? double(oleDays) + frac : double(oleDays) - frac;
            (void)fields.SetValue(WPD_OBJECT_DATE_MODIFIED, &pv);
        }
    }
}
QString guidString(const GUID &g) { wchar_t d[39]{}; return StringFromGUID2(g, d, 39) ? QString::fromWCharArray(d) : QString{}; }
ULONG uintValue(IPortableDeviceValues &p, REFPROPERTYKEY key) { ULONG n = 0; p.GetUnsignedIntegerValue(key, &n); return n; }
std::optional<HRESULT> propError(IPortableDeviceValues &p, REFPROPERTYKEY key) {
    HRESULT err = S_OK; return SUCCEEDED(p.GetErrorValue(key, &err)) && FAILED(err) ? std::optional{err} : std::nullopt;
}
void checkLinkError(HRESULT hr, QStringView where) { const auto c = winError(hr); if (c == Code::Disconnected || c == Code::Cancelled) check(hr, where); }
struct StoreView { Volume publicValue; QString description; ULONG type = 0; };
struct ObjectView {
    QString id, parent, name, puid, format, modified; quint64 size = 0; GUID content{}; bool hidden = false, system = false; BrowseMedia media;
    bool folder() const { return content == WPD_CONTENT_TYPE_FOLDER; }
};
std::optional<EntryType> mediaType(const ObjectView &v) {
    if (v.folder()) return EntryType::Directory;
    const auto kind = mediaKindForName(QStringView(v.name));
    return kind ? std::optional{*kind == MediaKind::Image ? EntryType::Image : EntryType::Video} : std::nullopt;
}
const std::array<PROPERTYKEY, 13> kObjectKeys{
    WPD_OBJECT_NAME, WPD_OBJECT_ORIGINAL_FILE_NAME, WPD_OBJECT_PARENT_ID, WPD_OBJECT_PERSISTENT_UNIQUE_ID,
    WPD_OBJECT_SIZE, WPD_OBJECT_CONTENT_TYPE, WPD_OBJECT_FORMAT, WPD_OBJECT_DATE_MODIFIED,
    WPD_OBJECT_ISHIDDEN, WPD_OBJECT_ISSYSTEM, WPD_MEDIA_DURATION, WPD_MEDIA_WIDTH, WPD_MEDIA_HEIGHT
};
ObjectView parseObject(const QString &id, IPortableDeviceValues &p) {
    for (const auto &k : kObjectKeys) if (auto e = propError(p, k)) checkLinkError(*e, u"读取 WPD 对象属性");
    for (const auto &k : {WPD_OBJECT_PARENT_ID, WPD_OBJECT_PERSISTENT_UNIQUE_ID, WPD_OBJECT_CONTENT_TYPE}) if (auto e = propError(p, k)) check(*e, u"读取 WPD 核心属性");
    ObjectView out{id, string(p, WPD_OBJECT_PARENT_ID), string(p, WPD_OBJECT_ORIGINAL_FILE_NAME), string(p, WPD_OBJECT_PERSISTENT_UNIQUE_ID),
                   {}, timeValue(p, WPD_OBJECT_DATE_MODIFIED), large(p, WPD_OBJECT_SIZE).value_or(0), {}, false, false, {}};
    p.GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &out.content);
    if (out.name.isEmpty()) out.name = string(p, WPD_OBJECT_NAME);
    if (out.name.isEmpty()) for (const auto &k : {WPD_OBJECT_ORIGINAL_FILE_NAME, WPD_OBJECT_NAME}) if (auto e = propError(p, k)) check(*e, u"读取 WPD 名称");
    if (!out.folder()) for (const auto &k : {WPD_OBJECT_SIZE, WPD_OBJECT_FORMAT}) if (auto e = propError(p, k)) check(*e, u"读取 WPD 文件属性");
    GUID fmt{}; if (SUCCEEDED(p.GetGuidValue(WPD_OBJECT_FORMAT, &fmt))) out.format = guidString(fmt);
    BOOL flag = FALSE;
    if (SUCCEEDED(p.GetBoolValue(WPD_OBJECT_ISHIDDEN, &flag))) out.hidden = flag;
    if (SUCCEEDED(p.GetBoolValue(WPD_OBJECT_ISSYSTEM, &flag))) out.system = flag;
    if (auto dur = large(p, WPD_MEDIA_DURATION); dur && *dur > 0) out.media.seconds = {FieldState::Known, double(*dur) / 1000, "WPD"};
    if (const auto w = uintValue(p, WPD_MEDIA_WIDTH), h = uintValue(p, WPD_MEDIA_HEIGHT); w && h && w <= INT_MAX && h <= INT_MAX)
        out.media.dimensions = {FieldState::Known, QSize(int(w), int(h)), "WPD"};
    out.media.captured.state = FieldState::Unavailable;
    return out;
}
bool hasAndroidEditOps(IPortableDevice &device, bool readOnly, const Ticket &t) {
    alive(t);
    const auto parts = string(*call(device, description, *values().Get(), readOnly).Get(), descriptionValue).split(';');
    alive(t);
    if (std::none_of(parts.cbegin(), parts.cend(), [](const auto &s) { return s.trimmed().startsWith("android.com:", Qt::CaseInsensitive); })) return false;
    const auto res = call(device, supported, *values().Get(), readOnly);
    alive(t);
    ComPtr<IPortableDevicePropVariantCollection> codes; check(res->GetIPortableDevicePropVariantCollectionValue(supportedCodes, &codes), u"读取 Android 编辑命令");
    if (!codes) return false;
    DWORD n = 0; check(codes->GetCount(&n), u"读取 Android 编辑命令数量");
    QSet<ULONG> actual;
    for (DWORD i = 0; i < n; ++i) { Variant code; check(codes->GetAt(i, &code.v), u"读取 Android 编辑命令项"); if (code.v.vt == VT_UI4) actual.insert(code.v.ulVal); }
    for (const auto op : {Read, Write, Truncate, Begin, End}) if (!actual.contains(op)) return false;
    return true;
}
class BulkCallback final : public IPortableDevicePropertiesBulkCallback {
    std::atomic<ULONG> refs{1}; QMutex lock; HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::vector<ComPtr<IPortableDeviceValues>> rows; HRESULT endHr = S_OK; bool ended = false;
    std::atomic_bool cancelled{false};
    std::atomic<ULONGLONG> lastActivity{GetTickCount64()};
public:
    BulkCallback() { if (!doneEvent) fail(Code::Io, "创建 WPD 批量等待事件失败"); }
    ~BulkCallback() { if (doneEvent) CloseHandle(doneEvent); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IPortableDevicePropertiesBulkCallback) { *out = this; AddRef(); return S_OK; }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { const auto n = --refs; if (!n) delete this; return n; }
    HRESULT STDMETHODCALLTYPE OnStart(REFGUID) override { lastActivity.store(GetTickCount64(), std::memory_order_relaxed); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnProgress(REFGUID, IPortableDeviceValuesCollection *results) override {
        lastActivity.store(GetTickCount64(), std::memory_order_relaxed);
        DWORD count = 0;
        if (cancelled.load(std::memory_order_relaxed) || !results || FAILED(results->GetCount(&count)) || !count) return S_OK;
        std::vector<ComPtr<IPortableDeviceValues>> batch; batch.reserve(count);
        for (DWORD i = 0; i < count; ++i) { ComPtr<IPortableDeviceValues> item; if (SUCCEEDED(results->GetAt(i, &item)) && item) batch.push_back(std::move(item)); }
        if (!batch.empty()) { QMutexLocker g(&lock); if (!ended) for (auto &item : batch) rows.push_back(std::move(item)); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnEnd(REFGUID, HRESULT hr) override { { QMutexLocker g(&lock); endHr = hr; ended = true; } SetEvent(doneEvent); return S_OK; }
    void markCancelled() { cancelled.store(true, std::memory_order_relaxed); }
    ULONGLONG lastActivityMs() const { return lastActivity.load(std::memory_order_relaxed); }
    HANDLE handle() const { return doneEvent; }
    void finish(HRESULT &hr, std::vector<ComPtr<IPortableDeviceValues>> &out) { QMutexLocker g(&lock); hr = endHr; out.swap(rows); }
};
struct View {
    QString interfacePath; CancelDispatcher &dispatcher;
    ComPtr<IPortableDevice> device; ComPtr<IPortableDeviceContent> content;
    ComPtr<IPortableDeviceProperties> properties; ComPtr<IPortableDevicePropertiesBulk> bulk;
    ComPtr<IPortableDeviceKeyCollection> objectKeyList;
    ComPtr<IPortableDeviceKeyCollection> bulkPass1Keys, bulkNameKeys, bulkHiddenKeys, bulkPuidKeys, bulkSizeKeys, bulkModifiedKeys;
    ComPtr<IPortableDeviceCapabilities> caps;
    MtpDeviceRef reference; bool readOnly, supportsInPlaceEdit = false;
    View(CancelDispatcher &disp, const QString &path, bool read = true, const Ticket *cancel = nullptr) : interfacePath(path), dispatcher(disp), readOnly(read) {
        auto client = values();
        check(client->SetStringValue(WPD_CLIENT_NAME, L"PhoneShrink MTP"), u"WPD 客户端名");
        check(client->SetUnsignedIntegerValue(WPD_CLIENT_DESIRED_ACCESS, read ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE), u"WPD 权限");
        device = create<IPortableDevice>(CLSID_PortableDeviceFTM, IID_IPortableDevice);
        check(device->Open(wide(path), client.Get()), u"打开文件传输设备");
        struct CloseOnThrow { ComPtr<IPortableDevice> &d; bool committed = false; ~CloseOnThrow() { if (!committed && d) d->Close(); } } closeGuard{device};
        std::optional<ReadCancellation> guard;
        if (cancel) { guard.emplace(dispatcher, *cancel, [d = device.Get()] { d->Cancel(); }); alive(*cancel); }
        check(device->Content(&content), u"WPD 内容"); check(content->Properties(&properties), u"WPD 属性"); check(device->Capabilities(&caps), u"WPD 能力");
        objectKeyList = create<IPortableDeviceKeyCollection>(CLSID_PortableDeviceKeyCollection, IID_IPortableDeviceKeyCollection);
        for (const auto &k : kObjectKeys) check(objectKeyList->Add(k), u"WPD 键");
        auto makeBulkKeys = [](std::initializer_list<PROPERTYKEY> keys) {
            auto col = create<IPortableDeviceKeyCollection>(CLSID_PortableDeviceKeyCollection, IID_IPortableDeviceKeyCollection);
            for (const auto &k : keys) check(col->Add(k), u"WPD 批量键");
            return col;
        };
        bulkPass1Keys = makeBulkKeys({WPD_OBJECT_ID, WPD_OBJECT_ORIGINAL_FILE_NAME, WPD_OBJECT_FORMAT, WPD_OBJECT_CONTENT_TYPE});
        bulkNameKeys = makeBulkKeys({WPD_OBJECT_ID, WPD_OBJECT_NAME});
        bulkHiddenKeys = makeBulkKeys({WPD_OBJECT_ID, WPD_OBJECT_ISHIDDEN, WPD_OBJECT_ISSYSTEM});
        bulkPuidKeys = makeBulkKeys({WPD_OBJECT_ID, WPD_OBJECT_PERSISTENT_UNIQUE_ID});
        bulkSizeKeys = makeBulkKeys({WPD_OBJECT_ID, WPD_OBJECT_SIZE});
        bulkModifiedKeys = makeBulkKeys({WPD_OBJECT_ID, WPD_OBJECT_DATE_MODIFIED});
        properties.As(&bulk);
        const auto v = get(QString::fromWCharArray(WPD_DEVICE_OBJECT_ID), {WPD_DEVICE_MODEL, WPD_DEVICE_SERIAL_NUMBER, WPD_DEVICE_PROTOCOL, WPD_DEVICE_TRANSPORT, WPD_DEVICE_TYPE});
        if (cancel) alive(*cancel);
        for (const auto &k : {WPD_DEVICE_MODEL, WPD_DEVICE_SERIAL_NUMBER, WPD_DEVICE_PROTOCOL, WPD_DEVICE_TRANSPORT, WPD_DEVICE_TYPE})
            if (auto e = propError(*v.Get(), k)) { if (auto c = winError(*e); c == Code::Disconnected || c == Code::Cancelled || c == Code::Permission) check(*e, u"读取 WPD 设备属性"); }
        for (const auto &k : {WPD_DEVICE_PROTOCOL, WPD_DEVICE_TRANSPORT}) if (auto e = propError(*v.Get(), k)) check(*e, u"读取 WPD 设备关键属性");
        const auto protocol = string(*v.Get(), WPD_DEVICE_PROTOCOL), instance = pnpId(path);
        if (instance.isEmpty() || uintValue(*v.Get(), WPD_DEVICE_TRANSPORT) != WPD_DEVICE_TRANSPORT_USB ||
            (!protocol.startsWith("MTP:", Qt::CaseInsensitive) && protocol.compare("MTP", Qt::CaseInsensitive) != 0) ||
            uintValue(*v.Get(), WPD_DEVICE_TYPE) == WPD_DEVICE_TYPE_CAMERA) fail(Code::Unsupported, "不是 Android USB 文件传输设备");
        auto model = string(*v.Get(), WPD_DEVICE_MODEL);
        reference = {{string(*v.Get(), WPD_DEVICE_SERIAL_NUMBER), instance, model.isEmpty() ? QStringLiteral("Android MTP 设备") : model}, QUuid::createUuid().toString(QUuid::WithoutBraces), Connection::Ready};
        if (!reference.ready()) fail(Code::Identity, "设备缺少可稳定辨认的 USB 标识");
        closeGuard.committed = true;
    }
    ~View() { if (device) device->Close(); }
    void probeInPlaceEdit(const Ticket &t) {
        try { supportsInPlaceEdit = hasAndroidEditOps(*device.Get(), true, t); }
        catch (const Failure &e) {
            if (e.status.code == Code::Cancelled || e.status.code == Code::Disconnected) throw;
            supportsInPlaceEdit = false;
        }
    }
    ReadCancellation cancelRead(const Ticket &t) { Q_ASSERT(readOnly); return {dispatcher, t, [d = device.Get()] { d->Cancel(); }}; }
    ReadCancellation cancelPreCommit(const Ticket &t) { return {dispatcher, t, [d = device.Get()] { d->Cancel(); }}; }
    ComPtr<IPortableDeviceValues> get(const QString &id, std::initializer_list<PROPERTYKEY> fields) {
        const auto keys = create<IPortableDeviceKeyCollection>(CLSID_PortableDeviceKeyCollection, IID_IPortableDeviceKeyCollection);
        for (const auto &x : fields) check(keys->Add(x), u"WPD 属性键");
        ComPtr<IPortableDeviceValues> r; check(properties->GetValues(wide(id), keys.Get(), &r), u"读取 WPD 属性");
        if (!r) fail(Code::Io, "WPD 缺少属性结果");
        return r;
    }
    void probeConnection() { if (auto e = propError(*get(QString::fromWCharArray(WPD_DEVICE_OBJECT_ID), {WPD_DEVICE_PROTOCOL}).Get(), WPD_DEVICE_PROTOCOL)) check(*e, u"探测 WPD 连接"); }
    QVector<StoreView> stores(const Ticket &t) {
        alive(t); ComPtr<IPortableDevicePropVariantCollection> ids;
        check(caps->GetFunctionalObjects(WPD_FUNCTIONAL_CATEGORY_STORAGE, &ids), u"读取 MTP 存储卷"); alive(t);
        DWORD count = 0; if (!ids) fail(Code::Io, "WPD 缺少 MTP 存储卷列表");
        check(ids->GetCount(&count), u"读取 MTP 卷数");
        QVector<StoreView> out; std::optional<Failure> firstErr;
        for (DWORD i = 0; i < count; ++i) {
            alive(t);
            try {
                Variant pv; check(ids->GetAt(i, &pv.v), u"读取 MTP 卷 ID"); const auto id = pv.string(); if (id.isEmpty()) continue;
                const auto p = get(id, {WPD_OBJECT_NAME, WPD_OBJECT_PERSISTENT_UNIQUE_ID, WPD_STORAGE_DESCRIPTION, WPD_STORAGE_TYPE, WPD_STORAGE_CAPACITY, WPD_STORAGE_FREE_SPACE_IN_BYTES});
                alive(t); std::optional<HRESULT> denied;
                for (const auto &k : {WPD_OBJECT_NAME, WPD_OBJECT_PERSISTENT_UNIQUE_ID, WPD_STORAGE_DESCRIPTION, WPD_STORAGE_TYPE, WPD_STORAGE_CAPACITY, WPD_STORAGE_FREE_SPACE_IN_BYTES})
                    if (auto e = propError(*p.Get(), k)) { checkLinkError(*e, u"读取 MTP 存储卷属性"); if (winError(*e) == Code::Permission && !denied) denied = *e; }
                if (denied) check(*denied, u"读取 MTP 存储卷权限");
                if (auto e = propError(*p.Get(), WPD_OBJECT_PERSISTENT_UNIQUE_ID)) check(*e, u"读取 MTP 存储卷标识");
                const auto puid = string(*p.Get(), WPD_OBJECT_PERSISTENT_UNIQUE_ID);
                if (puid.isEmpty()) fail(Code::Identity, "MTP 存储卷缺少持久标识");
                const auto name = string(*p.Get(), WPD_OBJECT_NAME), desc = string(*p.Get(), WPD_STORAGE_DESCRIPTION);
                if (name.isEmpty() && desc.isEmpty()) {
                    if (auto e = propError(*p.Get(), WPD_OBJECT_NAME)) check(*e, u"读取 MTP 存储卷名称");
                    if (auto e = propError(*p.Get(), WPD_STORAGE_DESCRIPTION)) check(*e, u"读取 MTP 存储卷描述");
                }
                const auto type = uintValue(*p.Get(), WPD_STORAGE_TYPE);
                out << StoreView{{id, puid, name.isEmpty() ? desc : name, type == Fixed ? Storage::Internal : type == Removable ? Storage::Removable : Storage::Other,
                    large(*p.Get(), WPD_STORAGE_CAPACITY), large(*p.Get(), WPD_STORAGE_FREE_SPACE_IN_BYTES)}, desc, type};
            } catch (const Failure &e) { if (e.status.code == Code::Cancelled || e.status.code == Code::Disconnected) throw; if (!firstErr) firstErr = e; }
        }
        alive(t);
        if (out.isEmpty()) { if (firstErr) throw *firstErr; fail(Code::Permission, "设备没有可读 MTP 存储卷"); }
        return out;
    }
    ObjectView object(const QString &id) {
        ComPtr<IPortableDeviceValues> p; check(properties->GetValues(wide(id), objectKeyList.Get(), &p), u"读取 WPD 属性");
        if (!p) fail(Code::Io, "WPD 缺少属性结果");
        return parseObject(id, *p.Get());
    }
    enum class BulkOutcome { Ok, TimedOut, Disabled };
    BulkOutcome runBulkKeys(const QStringList &chunkIds, IPortableDeviceKeyCollection *keys, const Ticket &t,
                            QHash<QString, ComPtr<IPortableDeviceValues>> &byId) {
        byId.clear();
        if (!bulk) return BulkOutcome::Disabled;
        if (chunkIds.isEmpty()) return BulkOutcome::Ok;
        alive(t);
        const auto idList = variants();
        for (const auto &id : chunkIds) {
            PROPVARIANT v{}; v.vt = VT_LPWSTR; v.pwszVal = const_cast<LPWSTR>(wide(id));
            check(idList->Add(&v), u"WPD 批量对象列表");
        }
        ComPtr<BulkCallback> cb; cb.Attach(new BulkCallback()); GUID ctx{};
        HRESULT hr = bulk->QueueGetValuesByObjectList(idList.Get(), keys, cb.Get(), &ctx);
        if (SUCCEEDED(hr)) hr = bulk->Start(ctx);
        if (FAILED(hr)) {
            alive(t);
            checkLinkError(hr, u"启动 WPD 批量读取");
            bulk.Reset();
            return BulkOutcome::Disabled;
        }
        for (bool sent = false; WaitForSingleObject(cb->handle(), sent ? 200 : 25) != WAIT_OBJECT_0;) {
            if (!*t) {
                const ULONGLONG last = cb->lastActivityMs();
                const ULONGLONG now = GetTickCount64();
                if (now >= last && now - last >= 15000) {
                    cb->markCancelled(); bulk->Cancel(ctx); device->Cancel();
                    return BulkOutcome::TimedOut;
                }
                continue;
            }
            if (!sent) { sent = true; cb->markCancelled(); bulk->Cancel(ctx); device->Cancel(); }
            else fail(Code::Cancelled, "已取消文件传输操作");
        }
        HRESULT endHr = S_OK; std::vector<ComPtr<IPortableDeviceValues>> rows; cb->finish(endHr, rows); alive(t);
        if (FAILED(endHr)) {
            checkLinkError(endHr, u"读取 WPD 批量属性");
            if (rows.empty()) { bulk.Reset(); return BulkOutcome::Disabled; }
        }
        byId.reserve(qsizetype(rows.size()));
        for (auto &row : rows) if (row) {
            if (auto e = propError(*row.Get(), WPD_OBJECT_ID)) checkLinkError(*e, u"读取 WPD 批量对象标识");
            if (const auto oid = string(*row.Get(), WPD_OBJECT_ID); !oid.isEmpty()) byId.insert(oid, std::move(row));
        }
        if (byId.isEmpty()) { bulk.Reset(); return BulkOutcome::Disabled; }
        return BulkOutcome::Ok;
    }
    void scanChildrenBulk(const QString &parentId, const QStringList &ids, bool includeDirs, bool inAndroidRoot,
                          const Ticket &t, const std::function<void(const ObjectView &)> &deliver, qsizetype &omitted) {
        auto single = [&](const QString &id) {
            alive(t);
            try { deliver(object(id)); }
            catch (const Failure &e) { if (e.status.code == Code::Disconnected || e.status.code == Code::Cancelled) throw; ++omitted; }
        };
        if (!bulk || ids.size() <= 1) { for (const auto &id : ids) single(id); return; }
        constexpr qsizetype kBulkChunk = 64;
        for (qsizetype offset = 0; offset < ids.size(); offset += kBulkChunk) {
            const qsizetype count = qMin(kBulkChunk, ids.size() - offset);
            auto singleChunk = [&] { for (qsizetype i = offset; i < offset + count; ++i) single(ids[i]); };
            if (!bulk || count <= 1) { singleChunk(); continue; }

            QStringList chunkIds; chunkIds.reserve(count);
            for (qsizetype i = offset; i < offset + count; ++i) chunkIds << ids[i];

            QHash<QString, ComPtr<IPortableDeviceValues>> pass1;
            if (runBulkKeys(chunkIds, bulkPass1Keys.Get(), t, pass1) != BulkOutcome::Ok) {
                singleChunk();
                continue;
            }

            struct Cand {
                QString id, name, puid, format, modified;
                quint64 size = 0;
                GUID content{};
                bool isFolder = false;
            };
            QVector<Cand> pass1Cands; pass1Cands.reserve(count);
            QStringList needNameIds;
            QStringList fallbackIds;

            for (const auto &id : chunkIds) {
                alive(t);
                const auto it = pass1.constFind(id);
                if (it == pass1.cend()) { fallbackIds << id; continue; }
                auto &p = *it.value().Get();
                for (const auto &k : {WPD_OBJECT_ORIGINAL_FILE_NAME, WPD_OBJECT_FORMAT, WPD_OBJECT_CONTENT_TYPE})
                    if (auto e = propError(p, k)) checkLinkError(*e, u"读取 WPD 对象属性");
                if (propError(p, WPD_OBJECT_CONTENT_TYPE)) { ++omitted; continue; }
                Cand c; c.id = id;
                p.GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &c.content);
                c.isFolder = (c.content == WPD_CONTENT_TYPE_FOLDER);
                if (!c.isFolder && propError(p, WPD_OBJECT_FORMAT)) { ++omitted; continue; }
                GUID fmt{}; if (SUCCEEDED(p.GetGuidValue(WPD_OBJECT_FORMAT, &fmt))) c.format = guidString(fmt);
                c.name = string(p, WPD_OBJECT_ORIGINAL_FILE_NAME);
                if (c.name.isEmpty()) needNameIds << id;
                pass1Cands.push_back(std::move(c));
            }

            if (!needNameIds.isEmpty()) {
                QHash<QString, ComPtr<IPortableDeviceValues>> namesById;
                if (runBulkKeys(needNameIds, bulkNameKeys.Get(), t, namesById) != BulkOutcome::Ok) {
                    QSet<QString> retrySet(needNameIds.cbegin(), needNameIds.cend());
                    for (const auto &id : needNameIds) fallbackIds << id;
                    pass1Cands.erase(std::remove_if(pass1Cands.begin(), pass1Cands.end(),
                                                    [&](const Cand &c) { return retrySet.contains(c.id); }),
                                     pass1Cands.end());
                } else {
                    QVector<Cand> named; named.reserve(pass1Cands.size());
                    for (auto &c : pass1Cands) {
                        if (!c.name.isEmpty()) { named.push_back(std::move(c)); continue; }
                        alive(t);
                        const auto it = namesById.constFind(c.id);
                        if (it == namesById.cend()) { fallbackIds << c.id; continue; }
                        auto &p = *it.value().Get();
                        if (auto e = propError(p, WPD_OBJECT_NAME)) checkLinkError(*e, u"读取 WPD 名称");
                        c.name = string(p, WPD_OBJECT_NAME);
                        if (c.name.isEmpty()) { ++omitted; continue; }
                        named.push_back(std::move(c));
                    }
                    pass1Cands = std::move(named);
                }
            }

            QVector<Cand> kept; kept.reserve(pass1Cands.size());
            for (auto &c : pass1Cands) {
                if (c.name.isEmpty()) { ++omitted; continue; }
                if (c.isFolder) {
                    if (!includeDirs || isPrunedFolderName(c.name, inAndroidRoot)) continue;
                    kept.push_back(std::move(c));
                } else {
                    if (!mediaKindForName(QStringView(c.name))) continue;
                    kept.push_back(std::move(c));
                }
            }

            if (!kept.isEmpty()) {
                QStringList keptIds; keptIds.reserve(kept.size());
                for (const auto &c : kept) keptIds << c.id;
                QHash<QString, ComPtr<IPortableDeviceValues>> hidById;
                if (runBulkKeys(keptIds, bulkHiddenKeys.Get(), t, hidById) != BulkOutcome::Ok) {
                    for (const auto &c : kept) fallbackIds << c.id;
                    kept.clear();
                } else {
                    QVector<Cand> visible; visible.reserve(kept.size());
                    for (auto &c : kept) {
                        alive(t);
                        const auto it = hidById.constFind(c.id);
                        if (it == hidById.cend()) { fallbackIds << c.id; continue; }
                        auto &p = *it.value().Get();
                        for (const auto &k : {WPD_OBJECT_ISHIDDEN, WPD_OBJECT_ISSYSTEM})
                            if (auto e = propError(p, k)) checkLinkError(*e, u"读取 WPD 对象属性");
                        BOOL flag = FALSE;
                        const bool isHidden = SUCCEEDED(p.GetBoolValue(WPD_OBJECT_ISHIDDEN, &flag)) && flag;
                        const bool isSystem = SUCCEEDED(p.GetBoolValue(WPD_OBJECT_ISSYSTEM, &flag)) && flag;
                        if (isHidden || isSystem) continue;
                        visible.push_back(std::move(c));
                    }
                    kept = std::move(visible);
                }
            }

            if (!kept.isEmpty()) {
                QStringList activeIds; activeIds.reserve(kept.size());
                for (const auto &c : kept) activeIds << c.id;
                QHash<QString, ComPtr<IPortableDeviceValues>> puidById;
                if (runBulkKeys(activeIds, bulkPuidKeys.Get(), t, puidById) != BulkOutcome::Ok) {
                    for (const auto &c : kept) fallbackIds << c.id;
                    kept.clear();
                } else {
                    QVector<Cand> withPuid; withPuid.reserve(kept.size());
                    for (auto &c : kept) {
                        alive(t);
                        const auto it = puidById.constFind(c.id);
                        if (it == puidById.cend()) { fallbackIds << c.id; continue; }
                        auto &p = *it.value().Get();
                        if (auto e = propError(p, WPD_OBJECT_PERSISTENT_UNIQUE_ID)) {
                            checkLinkError(*e, u"读取 WPD 核心属性");
                            ++omitted;
                            continue;
                        }
                        c.puid = string(p, WPD_OBJECT_PERSISTENT_UNIQUE_ID);
                        withPuid.push_back(std::move(c));
                    }
                    kept = std::move(withPuid);
                }
            }

            QStringList mediaIds;
            for (const auto &c : kept) if (!c.isFolder) mediaIds << c.id;

            if (!mediaIds.isEmpty()) {
                QHash<QString, ComPtr<IPortableDeviceValues>> sizeById;
                if (runBulkKeys(mediaIds, bulkSizeKeys.Get(), t, sizeById) != BulkOutcome::Ok) {
                    QVector<Cand> foldersOnly;
                    for (auto &c : kept) {
                        if (c.isFolder) foldersOnly.push_back(std::move(c));
                        else fallbackIds << c.id;
                    }
                    kept = std::move(foldersOnly);
                    mediaIds.clear();
                } else {
                    QVector<Cand> nextKept; nextKept.reserve(kept.size());
                    mediaIds.clear();
                    for (auto &c : kept) {
                        if (c.isFolder) { nextKept.push_back(std::move(c)); continue; }
                        alive(t);
                        const auto it = sizeById.constFind(c.id);
                        if (it == sizeById.cend()) { fallbackIds << c.id; continue; }
                        auto &p = *it.value().Get();
                        if (auto e = propError(p, WPD_OBJECT_SIZE)) {
                            checkLinkError(*e, u"读取 WPD 文件属性");
                            ++omitted;
                            continue;
                        }
                        c.size = large(p, WPD_OBJECT_SIZE).value_or(0);
                        mediaIds << c.id;
                        nextKept.push_back(std::move(c));
                    }
                    kept = std::move(nextKept);
                }
            }

            if (!mediaIds.isEmpty()) {
                QHash<QString, ComPtr<IPortableDeviceValues>> modById;
                if (runBulkKeys(mediaIds, bulkModifiedKeys.Get(), t, modById) != BulkOutcome::Ok) {
                    QVector<Cand> foldersOnly;
                    for (auto &c : kept) {
                        if (c.isFolder) foldersOnly.push_back(std::move(c));
                        else fallbackIds << c.id;
                    }
                    kept = std::move(foldersOnly);
                } else {
                    QVector<Cand> nextKept; nextKept.reserve(kept.size());
                    for (auto &c : kept) {
                        if (c.isFolder) { nextKept.push_back(std::move(c)); continue; }
                        alive(t);
                        const auto it = modById.constFind(c.id);
                        if (it == modById.cend()) { fallbackIds << c.id; continue; }
                        auto &p = *it.value().Get();
                        if (auto e = propError(p, WPD_OBJECT_DATE_MODIFIED))
                            checkLinkError(*e, u"读取 WPD 对象属性");
                        c.modified = timeValue(p, WPD_OBJECT_DATE_MODIFIED);
                        nextKept.push_back(std::move(c));
                    }
                    kept = std::move(nextKept);
                }
            }

            for (auto &c : kept) {
                alive(t);
                ObjectView out{c.id, parentId, c.name, c.puid, c.format, c.modified, c.size, c.content, false, false, {}};
                out.media.captured.state = FieldState::Unavailable;
                deliver(out);
            }
            for (const auto &id : fallbackIds) single(id);
        }
    }
    void childNames(const QStringList &ids, const Ticket &t,
                    const std::function<void(const QString &parent, const QString &origName, const QString &dispName)> &deliver,
                    qsizetype &unreadable) {
        auto inspectValues = [&](IPortableDeviceValues &p) {
            for (const auto &k : {WPD_OBJECT_PARENT_ID, WPD_OBJECT_ORIGINAL_FILE_NAME, WPD_OBJECT_NAME})
                if (auto e = propError(p, k)) checkLinkError(*e, u"读取 WPD 目录项名称");
            const auto parent = string(p, WPD_OBJECT_PARENT_ID);
            const auto orig = string(p, WPD_OBJECT_ORIGINAL_FILE_NAME);
            const auto disp = string(p, WPD_OBJECT_NAME);
            if (parent.isEmpty()) {
                if (auto e = propError(p, WPD_OBJECT_PARENT_ID); e && (winError(*e) == Code::NotFound || winError(*e) == Code::Permission)) return;
                ++unreadable; return;
            }
            if (orig.isEmpty() && disp.isEmpty()) {
                const auto e1 = propError(p, WPD_OBJECT_ORIGINAL_FILE_NAME), e2 = propError(p, WPD_OBJECT_NAME);
                const bool ignorable = (e1 && (winError(*e1) == Code::NotFound || winError(*e1) == Code::Permission)) ||
                                       (e2 && (winError(*e2) == Code::NotFound || winError(*e2) == Code::Permission));
                if (!ignorable) ++unreadable;
                return;
            }
            deliver(parent, orig, disp);
        };
        auto single = [&](const QString &id) {
            alive(t);
            try {
                const auto p = get(id, {WPD_OBJECT_PARENT_ID, WPD_OBJECT_ORIGINAL_FILE_NAME, WPD_OBJECT_NAME});
                inspectValues(*p.Get());
            } catch (const Failure &e) {
                if (e.status.code == Code::Disconnected || e.status.code == Code::Cancelled) throw;
                if (e.status.code != Code::NotFound && e.status.code != Code::Permission) ++unreadable;
            }
        };
        auto fallback = [&] { bulk.Reset(); for (const auto &id : ids) single(id); };
        if (!bulk || ids.size() <= 1) { for (const auto &id : ids) single(id); return; }
        alive(t);
        const auto nameKeys = create<IPortableDeviceKeyCollection>(CLSID_PortableDeviceKeyCollection, IID_IPortableDeviceKeyCollection);
        for (const auto &k : {WPD_OBJECT_ID, WPD_OBJECT_PARENT_ID, WPD_OBJECT_ORIGINAL_FILE_NAME, WPD_OBJECT_NAME})
            check(nameKeys->Add(k), u"WPD 轻量名称键");
        const auto idList = variants();
        for (const auto &id : ids) { PROPVARIANT v{}; v.vt = VT_LPWSTR; v.pwszVal = const_cast<LPWSTR>(wide(id)); check(idList->Add(&v), u"WPD 批量对象列表"); }
        ComPtr<BulkCallback> cb; cb.Attach(new BulkCallback()); GUID ctx{};
        HRESULT hr = bulk->QueueGetValuesByObjectList(idList.Get(), nameKeys.Get(), cb.Get(), &ctx);
        if (SUCCEEDED(hr)) hr = bulk->Start(ctx);
        if (FAILED(hr)) { alive(t); checkLinkError(hr, u"启动 WPD 批量名称读取"); return fallback(); }
        for (bool sent = false; WaitForSingleObject(cb->handle(), sent ? 200 : 25) != WAIT_OBJECT_0;) {
            if (!*t) {
                const ULONGLONG last = cb->lastActivityMs();
                const ULONGLONG now = GetTickCount64();
                if (now >= last && now - last >= 15000) {
                    cb->markCancelled(); bulk->Cancel(ctx); device->Cancel();
                    return fallback();
                }
                continue;
            }
            if (!sent) { sent = true; cb->markCancelled(); bulk->Cancel(ctx); device->Cancel(); } else fail(Code::Cancelled, "已取消文件传输操作");
        }
        HRESULT endHr = S_OK; std::vector<ComPtr<IPortableDeviceValues>> rows; cb->finish(endHr, rows); alive(t);
        if (FAILED(endHr)) { checkLinkError(endHr, u"读取 WPD 批量名称"); if (rows.empty()) return fallback(); }
        QHash<QString, ComPtr<IPortableDeviceValues>> byId; byId.reserve(qsizetype(rows.size()));
        for (auto &row : rows) if (row) {
            if (auto e = propError(*row.Get(), WPD_OBJECT_ID)) checkLinkError(*e, u"读取 WPD 批量对象标识");
            if (const auto oid = string(*row.Get(), WPD_OBJECT_ID); !oid.isEmpty()) byId.insert(oid, std::move(row));
        }
        if (byId.isEmpty() && !ids.isEmpty()) return fallback();
        for (const auto &id : ids) {
            alive(t); const auto it = byId.constFind(id);
            if (it == byId.cend()) { single(id); continue; }
            inspectValues(*it.value().Get());
        }
    }
    QString resolve(const QString &puid) {
        if (puid.isEmpty()) fail(Code::Identity, "缺少 WPD PUID");
        auto in = variants(); PROPVARIANT v{}; v.vt = VT_LPWSTR; v.pwszVal = const_cast<LPWSTR>(wide(puid));
        check(in->Add(&v), u"WPD 解析 PUID");
        ComPtr<IPortableDevicePropVariantCollection> result; check(content->GetObjectIDsFromPersistentUniqueIDs(in.Get(), &result), u"WPD 重新解析 PUID");
        DWORD count = 0; if (!result || FAILED(result->GetCount(&count)) || count != 1) fail(Code::Identity, "WPD PUID 解析不唯一");
        Variant raw; check(result->GetAt(0, &raw.v), u"WPD PUID 对象");
        const auto id = raw.string(); if (id.isEmpty()) fail(Code::Identity, "PUID 不再指向设备对象；请重新选择");
        return id;
    }
    void enumerate(const QString &parent, const Ticket &t, const std::function<void(QStringList)> &batch) {
        alive(t); ComPtr<IEnumPortableDeviceObjectIDs> contents;
        check(content->EnumObjects(0, wide(parent), nullptr, &contents), u"列出 WPD 目录");
        if (!contents) fail(Code::Io, "WPD 缺少目录枚举器");
        for (;;) {
            alive(t); std::array<LPWSTR, 256> raw{}; ULONG n = 0;
            const auto hr = contents->Next(ULONG(raw.size()), raw.data(), &n);
            QStringList ids; for (const auto id : raw) if (id) ids << ownString(id);
            alive(t); check(hr, u"读取 WPD 目录批次");
            if (ids.size() != n || n > raw.size()) fail(Code::Io, "WPD 目录批次长度无效");
            if (!ids.isEmpty()) batch(std::move(ids));
            if (!n || hr == S_FALSE) break;
        }
    }
    quint64 resource(const QString &id, REFPROPERTYKEY key, const Ticket &t, quint64 limit, const Chunk &chunk, const Prefix &prefix = {}) {
        ComPtr<IPortableDeviceResources> resources; check(content->Transfer(&resources), u"WPD 数据资源");
        if (!resources) fail(Code::Io, "WPD 缺少数据资源");
        ComPtr<IStream> stream; DWORD hint = 0;
        check(resources->GetStream(wide(id), key, STGM_READ, &hint, &stream), u"打开 WPD 只读流");
        if (!stream) fail(Code::Io, "WPD 未返回读取流");
        constexpr DWORD maxBlock = 256 * 1024;
        QByteArray data(hint ? std::clamp(hint, DWORD(4096), maxBlock) : maxBlock, Qt::Uninitialized);
        quint64 received = 0;
        for (;;) {
            alive(t); if (prefix && received == limit) break;
            const auto req = prefix ? ULONG(qMin(quint64(data.size()), limit - received)) : ULONG(data.size());
            ULONG n = 0; const HRESULT readHr = stream->Read(data.data(), req, &n); alive(t); check(readHr, u"读取 WPD 数据流");
            if (n > req || quint64(n) > limit - received) fail(Code::Io, "WPD 流超过已知大小");
            if (!n) break;
            received += n; const QByteArray part(data.constData(), n);
            if (prefix) { if (!prefix(part)) return received; } else chunk(part);
        }
        if (prefix && received != limit) fail(Code::Io, "WPD 预览流提前结束");
        return received;
    }
};

struct NativeObject { quint32 id = 0, storage = 0, parent = 0; quint16 format = 0; QString name; bool operator==(const NativeObject &) const = default; };
struct Binding { StoreView volume; ObjectView file, parent; QStringList directories; };
MtpSnapshot makeSnapshot(const StoreView &vol, const ObjectView &parent, const ObjectView &obj, QByteArray native = {}, QByteArray nativeParent = {}) {
    return {{vol.publicValue.puid, parent.puid, obj.puid, std::move(native), std::move(nativeParent)}, obj.name, obj.modified, obj.format, obj.size};
}
Binding bindWpd(View &v, const QString &volumePuid, const ObjectView &file, const Ticket &t) {
    if (file.id.isEmpty() || file.parent.isEmpty() || file.folder()) fail(Code::Identity, "当前对象不是可查证的媒体文件");
    const auto volume = unique<StoreView>(v.stores(t), [&](const auto &s) { return s.publicValue.puid == volumePuid; }, "WPD 存储卷缺失或不唯一");
    Binding bound{volume, file, {}, {}}; QSet<QString> seen{file.id};
    for (auto id = file.parent;;) {
        alive(t);
        if (id == volume.publicValue.id) { if (bound.parent.id.isEmpty()) { bound.parent.id = id; bound.parent.puid = volume.publicValue.puid; } break; }
        if (id.isEmpty() || seen.contains(id)) fail(Code::Identity, "WPD 父目录不属于该存储卷");
        seen.insert(id); const auto folder = v.object(id);
        if (!folder.folder() || folder.name.isEmpty()) fail(Code::Identity, "WPD 父对象不是可识别目录");
        if (bound.parent.id.isEmpty()) bound.parent = folder;
        bound.directories.prepend(folder.name); id = folder.parent;
    }
    return bound;
}
QByteArray native(View &v, ULONG op, std::initializer_list<ULONG> p, const Ticket &t, quint64 limit = BlockSize) { return nativeRead(*v.device.Get(), op, p, t, limit, v.readOnly); }
std::optional<NativeObject> nativeInfoOpt(View &v, quint32 id, const Ticket &t) {
    try { const auto d = native(v, GetInfo, {id}, t); qsizetype at = 52; return NativeObject{id, le<quint32>(d, 0), le<quint32>(d, 38), le<quint16>(d, 4), nativeString(d, at)}; }
    catch (const Failure &e) { if (e.status.code != Code::NotFound) throw; return {}; }
}
QByteArray nativeId(View &v, quint32 id, const Ticket &t) {
    const auto d = native(v, GetValue, {id, 0xdc41}, t, 16);
    if (d.size() != 16 || d == QByteArray(16, '\0')) fail(Code::Identity, "设备没有有效的 128 位 PUID");
    return d;
}
quint64 nativeSize(View &v, quint32 id, const Ticket &t) {
    const auto d = native(v, GetValue, {id, 0xdc04}, t, 8);
    if (d.size() != 8) fail(Code::Io, "原生 MTP 未返回 64 位对象大小");
    return le<quint64>(d, 0);
}
QByteArray parentAnchor(View &v, const NativeObject &obj, const Ticket &t) {
    if (!obj.parent || obj.parent == Root) return {};
    try { return nativeId(v, obj.parent, t); }
    catch (const Failure &e) { if (e.status.code == Code::Cancelled || e.status.code == Code::Disconnected) throw; return {}; }
}
NativeObject findNative(View &v, quint32 storage, quint32 parent, const QString &name, bool folder, const Ticket &t) {
    const auto list = [&](ULONG filter) { return handles(native(v, GetHandles, {storage, filter, parent}, t, 1024 * 1024)); };
    QVector<quint32> ids;
    if (folder) { try { ids = list(FolderFormat); } catch (const Failure &e) { if (e.status.code != Code::Unsupported) throw; ids = list(0); } }
    else ids = list(0);
    std::optional<NativeObject> match;
    for (const auto id : ids) {
        const auto o = nativeInfoOpt(v, id, t);
        if (!o || o->storage != storage || !(o->parent == parent || (parent == Root && o->parent == 0)) || o->name != name || (o->format == FolderFormat) != folder) continue;
        if (match) fail(Code::Identity, "原生 MTP 父目录或对象不唯一");
        match = o;
    }
    if (!match) fail(Code::Identity, "原生 MTP 父目录或对象不唯一");
    return *match;
}
struct NativeBinding { NativeObject object; QByteArray puid; };
NativeBinding bindNative(View &v, const Binding &b, const Ticket &t, const QByteArray &expected = {}) {
    QVector<quint32> namedMatches, unnamedMatches;
    for (const auto id : handles(native(v, GetStorageIds, {}, t))) {
        const auto info = native(v, GetStorageInfo, {id}, t);
        if (le<quint16>(info, 0) != b.volume.type ||
            (b.volume.publicValue.capacity && le<quint64>(info, 6) != *b.volume.publicValue.capacity)) continue;
        qsizetype at = 26;
        const auto desc = nativeString(info, at);
        const auto volLabel = at < info.size() ? nativeString(info, at) : QString{};
        const bool matchDesc = !desc.isEmpty() && (desc == b.volume.publicValue.label || desc == b.volume.description);
        const bool matchVol = !volLabel.isEmpty() && (volLabel == b.volume.publicValue.label || volLabel == b.volume.description);
        if (matchDesc || matchVol) {
            namedMatches << id;
        } else if ((desc.isEmpty() && volLabel.isEmpty()) ||
                   (b.volume.publicValue.label.isEmpty() && b.volume.description.isEmpty())) {
            unnamedMatches << id;
        }
    }
    std::optional<quint32> storage;
    if (namedMatches.size() == 1) storage = namedMatches.front();
    else if (namedMatches.isEmpty() && unnamedMatches.size() == 1) storage = unnamedMatches.front();
    if (!storage) fail(Code::Identity, "原生 MTP 存储卷无法唯一绑定");
    quint32 parent = Root; for (const auto &folder : b.directories) parent = findNative(v, *storage, parent, folder, true, t).id;
    const auto guid = QUuid(b.file.format); const auto file = findNative(v, *storage, parent, b.file.name, false, t);
    const auto wpdCode = quint32(guid.data1 >> 16);
    const bool fmtOk = !guid.isNull() && ((guid.data1 == (quint32(file.format) << 16)) ||
        ((wpdCode == 0x3801u || wpdCode == 0x3808u) && (file.format == 0x3801u || file.format == 0x3808u)));
    if (!fmtOk || nativeSize(v, file.id, t) != b.file.size) fail(Code::Identity, "WPD 与原生 MTP 的格式或大小不符");
    const auto puid = nativeId(v, file.id, t);
    if (!expected.isEmpty() && expected != puid) fail(Code::Identity, "原生对象 PUID 已变化；不按同名重绑");
    return {file, puid};
}
class NativeEdit final : public Edit {
    std::unique_ptr<View> view; Binding binding; NativeObject object; QByteArray initialPuid; const QByteArray nativeParent; Ticket ticket;
    enum class State { Idle, Active, Ended, Aborted } session = State::Idle;
    void guard() { alive(ticket); if (session != State::Active) fail(Code::Identity, "尚未确认打开该原位编辑"); }
public:
    NativeEdit(std::unique_ptr<View> v, Binding b, NativeBinding raw, QByteArray parent, Ticket t)
        : view(std::move(v)), binding(std::move(b)), object(std::move(raw.object)), initialPuid(std::move(raw.puid)), nativeParent(std::move(parent)), ticket(std::move(t)) {}
    ~NativeEdit() override { abort(); }
    quint64 freeBytes() override {
        const auto info = native(*view, GetStorageInfo, {object.storage}, ticket);
        const auto cap = le<quint64>(info, 6), free = le<quint64>(info, 14);
        if (le<quint16>(info, 0) != binding.volume.type || free > cap || (binding.volume.publicValue.capacity && *binding.volume.publicValue.capacity != cap))
            fail(Code::Identity, "设备存储卷容量无法复核");
        return free;
    }
    MtpSnapshot observe() override {
        if (session == State::Aborted) fail(Code::Identity, "原位编辑会话已异常中止");
        const auto puid = nativeId(*view, object.id, ticket); const auto nSize = nativeSize(*view, object.id, ticket);
        if (session == State::Ended) {
            static constexpr DWORD kDelaysMs[] = {100, 200, 350, 550};
            for (int attempt = 0;; ++attempt) {
                View fresh(view->dispatcher, view->interfacePath, true, &ticket);
                const auto cancel = fresh.cancelRead(ticket);
                alive(ticket);
                if (fresh.reference.key != view->reference.key) fail(Code::Identity, "写回后 WPD 设备身份不匹配");
                const auto freshId = fresh.resolve(binding.file.puid);
                const auto actual = fresh.object(freshId);
                const auto expectedParentId = binding.parent.puid == binding.volume.publicValue.puid
                    ? unique<StoreView>(fresh.stores(ticket), [&](const auto &s) { return s.publicValue.puid == binding.volume.publicValue.puid; }, "WPD 存储卷缺失").publicValue.id
                    : fresh.resolve(binding.parent.puid);
                if (actual.puid != binding.file.puid || actual.parent != expectedParentId ||
                    actual.name != binding.file.name || !sameMtpFormat(actual.format, binding.file.format))
                    fail(Code::Identity, "写回后 WPD 与原生对象不匹配");
                if (actual.size == nSize) {
                    const auto out = makeSnapshot(binding.volume, binding.parent, actual, puid, nativeParent);
                    if (!out.valid()) fail(Code::Identity, "无法核对写回后的对象快照");
                    return out;
                }
                if (attempt >= 4) fail(Code::Identity, "写回后 WPD 与原生对象不匹配");
                for (DWORD waited = 0; waited < kDelaysMs[attempt]; waited += 25) {
                    alive(ticket);
                    Sleep(qMin<DWORD>(25, kDelaysMs[attempt] - waited));
                }
                alive(ticket);
            }
        }
        const auto actual = view->object(binding.file.id);
        if (actual.parent != binding.parent.id || actual.name != binding.file.name || !sameMtpFormat(actual.format, binding.file.format) || actual.size != nSize)
            fail(Code::Identity, "写回后 WPD 与原生对象不匹配");
        const auto out = makeSnapshot(binding.volume, binding.parent, actual, puid, nativeParent);
        if (!out.valid()) fail(Code::Identity, "无法核对写回后的对象快照");
        return out;
    }
    void streamVisible(const Chunk &out) override {
        const auto expected = nativeSize(*view, object.id, ticket);
        if (session == State::Ended) {
            View fresh(view->dispatcher, view->interfacePath, true, &ticket);
            const auto cancel = fresh.cancelRead(ticket);
            alive(ticket);
            if (fresh.reference.key != view->reference.key) fail(Code::Identity, "写回后 WPD 设备身份不匹配");
            const auto freshId = fresh.resolve(binding.file.puid);
            if (fresh.resource(freshId, WPD_RESOURCE_DEFAULT, ticket, expected, out) != expected) fail(Code::Io, "普通 WPD 回读不完整");
            return;
        }
        if (view->resource(binding.file.id, WPD_RESOURCE_DEFAULT, ticket, expected, out) != expected) fail(Code::Io, "普通 WPD 回读不完整");
    }
    QByteArray read(quint64 offset, int n) override {
        if (n <= 0 || n > MaxChunk || offset > std::numeric_limits<quint64>::max() - quint64(n)) fail(Code::Io, "MTP 区间越界");
        const auto b = native(*view, Read, {object.id, ULONG(offset), ULONG(offset >> 32), ULONG(n)}, ticket, quint64(n));
        if (b.size() != n) fail(Code::Io, "MTP 区间回读不完整");
        return b;
    }
    void begin() override {
        alive(ticket);
        if (session != State::Idle || nativeId(*view, object.id, ticket) != initialPuid) fail(Code::Identity, "不能重复打开或认领已变化的原位编辑");
        editCommand(*view->device.Get(), Begin, {object.id}); session = State::Active;
    }
    bool write(quint64 offset, QByteArray bytes) override {
        guard();
        if (bytes.isEmpty() || bytes.size() > MaxChunk || offset > std::numeric_limits<quint64>::max() - quint64(bytes.size())) fail(Code::Io, "MTP 写入区间越界");
        Transfer tr(*view->device.Get(), Write, {object.id, ULONG(offset), ULONG(offset >> 32), ULONG(bytes.size())}, quint64(bytes.size()), &bytes, false);
        const bool transportOk = tr.write(bytes, ticket); const auto res = tr.finish();
        ComPtr<IPortableDevicePropVariantCollection> p; Variant cnt;
        const bool mtuOk = SUCCEEDED(res->GetIPortableDevicePropVariantCollectionValue(responseArgs, &p)) && p && SUCCEEDED(p->GetAt(0, &cnt.v)) && cnt.v.vt == VT_UI4 && cnt.v.ulVal == ULONG(bytes.size());
        if ((!transportOk || !mtuOk) && read(offset, int(bytes.size())) != bytes) fail(Code::Io, "MTP 写入计数不足且区间回读不符");
        return true;
    }
    void truncate(quint64 size) override { guard(); editCommand(*view->device.Get(), Truncate, {object.id, ULONG(size), ULONG(size >> 32)}); }
    void end() override { guard(); session = State::Aborted; editCommand(*view->device.Get(), End, {object.id}); session = State::Ended; }
    void abort() noexcept override { if (session == State::Active) { session = State::Aborted; if (view && view->device) try { editCommand(*view->device.Get(), End, {object.id}); } catch (...) {} } }
};
qsizetype scanChildren(View &v, const Folder &dir, QSet<QString> &seen, const Ticket &t, bool includeDirs, bool inAndroidRoot, const std::function<void(Batch)> &send) {
    qsizetype omitted = 0;
    v.enumerate(dir.id, t, [&](QStringList ids) {
        QStringList fresh; fresh.reserve(ids.size());
        for (const auto &id : ids) { alive(t); if (seen.contains(id)) ++omitted; else { seen.insert(id); fresh << id; } }
        if (fresh.isEmpty()) return;
        Batch batch;
        auto accept = [&](const ObjectView &obj) {
            if (obj.parent != dir.id || obj.name.isEmpty()) { ++omitted; return; }
            if (obj.hidden || obj.system) return;
            const auto type = mediaType(obj);
            if (!type || (!includeDirs && *type == EntryType::Directory)) return;
            if (*type == EntryType::Directory && isPrunedFolderName(obj.name, inAndroidRoot)) return;
            batch.entries << Entry{obj.id, dir.id, dir.volumeId, *type, {{dir.volumePuid, dir.puid, obj.puid, {}}, obj.name, obj.modified, obj.format, obj.size}, obj.media};
        };
        if (v.bulk && fresh.size() > 1) {
            v.scanChildrenBulk(dir.id, fresh, includeDirs, inAndroidRoot, t, accept, omitted);
        } else {
            for (const auto &id : fresh) {
                alive(t);
                try { accept(v.object(id)); }
                catch (const Failure &e) { if (e.status.code == Code::Disconnected || e.status.code == Code::Cancelled) throw; ++omitted; }
            }
        }
        if (!batch.entries.isEmpty()) send(std::move(batch));
    });
    return omitted;
}
class WpdDriver final : public Driver {
    Apartment com; CancelDispatcher dispatcher;
    ComPtr<IPortableDeviceManager> manager = create<IPortableDeviceManager>(CLSID_PortableDeviceManager, IID_IPortableDeviceManager);
    struct Connected { QString path; std::unique_ptr<View> view; };
    std::map<QString, Connected> open;
    Connected &connected(const MtpDeviceRef &r) {
        auto it = open.find(r.key.pnpInstance);
        if (it == open.end() || it->second.view->reference != r) fail(Code::Disconnected, "WPD 会话已变化，请重连");
        return it->second;
    }
    ObjectView verifyFrozen(View &v, const MtpSnapshot &s, bool checkParent) {
        if (!s.valid()) fail(Code::Identity, "缺少冻结的 MTP 对象身份");
        const auto obj = v.object(v.resolve(s.object.wpdPuid));
        if (obj.folder() || obj.puid != s.object.wpdPuid || obj.name != s.originalName || !sameMtpFormat(obj.format, s.format) || obj.size != s.bytes || obj.modified != s.modified)
            fail(Code::Identity, "源对象快照已变化；请刷新并重新选择");
        if (checkParent && s.object.parentPuid != s.object.volumePuid && v.resolve(s.object.parentPuid) != obj.parent) fail(Code::Identity, "源对象父目录已变化");
        return obj;
    }
    ObjectView verifyCreated(View &v, const MtpSnapshot &s, const Ticket &t) {
        if (!s.valid()) fail(Code::Identity, "缺少新建副本的 MTP 对象身份");
        const auto obj = v.object(v.resolve(s.object.wpdPuid));
        if (obj.folder()) fail(Code::Identity, "新建副本回读对象不是媒体文件");
        const auto expectedParentId = s.object.parentPuid == s.object.volumePuid
            ? unique<StoreView>(v.stores(t), [&](const auto &st) { return st.publicValue.puid == s.object.volumePuid; }, "WPD 存储卷缺失").publicValue.id
            : v.resolve(s.object.parentPuid);
        if (obj.parent != expectedParentId) fail(Code::Identity, "新建副本父目录不符");
        const MtpSnapshot observed{{s.object.volumePuid, s.object.parentPuid, obj.puid, {}, s.object.nativeParentPuid},
                                   obj.name, obj.modified, obj.format, obj.size};
        if (!observed.sameEditIdentity(s) || observed.bytes != s.bytes)
            fail(Code::Identity, "新建副本属性或大小与回执不符");
        return obj;
    }
public:
    QVector<MtpDeviceRef> inventory(const Ticket &t) override { return probeInventory(t).devices; }
    Inventory probeInventory(const Ticket &t) override {
        alive(t); check(manager->RefreshDeviceList(), u"刷新 WPD 清单");
        DWORD count = 0; check(manager->GetDevices(nullptr, &count), u"WPD 清单大小");
        struct Ids { std::vector<PWSTR> d; ~Ids() { for (auto p : d) CoTaskMemFree(p); } } ids{std::vector<PWSTR>(count, nullptr)};
        if (count) check(manager->GetDevices(ids.d.data(), &count), u"WPD 设备清单");
        Inventory result; QHash<QString, QStringList> paths;
        for (const auto id : ids.d) if (id) {
            const auto path = QString::fromWCharArray(id), pnp = pnpId(path);
            if (pnp.isEmpty()) ++result.problems.incompatible; else paths[pnp] << path;
        }
        for (auto it = open.begin(); it != open.end();) { const auto p = paths.value(it->first); it = (p.size() != 1 || p.front() != it->second.path) ? open.erase(it) : std::next(it); }
        for (auto it = paths.cbegin(); it != paths.cend(); ++it) {
            alive(t); if (it.value().size() != 1) { ++result.problems.incompatible; continue; }
            try {
                auto existing = open.find(it.key());
                if (existing != open.end()) {
                    auto &v = *existing->second.view;
                    try {
                        const auto c = v.cancelRead(t);
                        alive(t);
                        v.probeConnection();
                        alive(t);
                        v.stores(t);
                    } catch (const Failure &e) {
                        alive(t);
                        if (e.status.code == Code::Cancelled) throw;
                        forget(v.reference);
                        existing = open.end();
                        if (e.status.code != Code::Disconnected) throw;
                    }
                }
                if (existing == open.end()) {
                    const auto path = it.value().front(); auto v = std::make_unique<View>(dispatcher, path, true, &t);
                    { const auto c = v->cancelRead(t); alive(t); v->stores(t); alive(t); v->probeInPlaceEdit(t); alive(t); }
                    existing = open.emplace(it.key(), Connected{path, std::move(v)}).first;
                }
                result.devices << existing->second.view->reference;
                if (!existing->second.view->supportsInPlaceEdit) result.noInPlaceEditSessions.insert(existing->second.view->reference.sessionId);
            } catch (const Failure &e) {
                if (e.status.code == Code::Cancelled) throw;
                open.erase(it.key());
                ++(e.status.code == Code::Permission ? result.problems.inaccessible : (e.status.code == Code::Unsupported || e.status.code == Code::Identity) ? result.problems.incompatible : result.problems.unavailable);
            }
        }
        alive(t); return result;
    }
    void forget(const MtpDeviceRef &r) override { const auto it = open.find(r.key.pnpInstance); if (it != open.end() && it->second.view->reference == r) open.erase(it); }
    Status scan(const MtpDeviceRef &r, const Ticket &t, const std::function<void(Batch)> &send) override {
        auto &v = *connected(r).view; const auto c = v.cancelRead(t); alive(t);
        const auto stores = v.stores(t); QVector<Volume> vols; for (const auto &s : stores) vols << s.publicValue; send({vols, {}});
        qsizetype omitted = 0; struct ScanDir { Folder folder; bool isRoot = false, isAndroid = false; };
        for (const auto &s : stores) {
            QQueue<ScanDir> pending; pending.enqueue({{s.publicValue.id, s.publicValue.puid, s.publicValue.id, s.publicValue.puid}, true, false});
            QSet<QString> seen{s.publicValue.id};
            while (!pending.isEmpty()) {
                alive(t); const auto cur = pending.dequeue();
                try {
                    omitted += scanChildren(v, cur.folder, seen, t, true, cur.isAndroid, [&](Batch batch) {
                        for (const auto &e : batch.entries) if (e.type == EntryType::Directory)
                            pending.enqueue({{e.id, e.view.object.wpdPuid, cur.folder.volumeId, cur.folder.volumePuid},
                                             false, cur.isRoot && e.view.originalName.compare(u"Android", Qt::CaseInsensitive) == 0});
                        send(std::move(batch));
                    });
                } catch (const Failure &e) { if (e.status.code == Code::Disconnected || e.status.code == Code::Cancelled) throw; ++omitted; }
            }
        }
        return omitted ? Status{Code::Partial, QString("部分目录或对象不可读取（至少 %1 项）").arg(omitted)} : Status{};
    }
    Status scanFolder(const MtpDeviceRef &r, const Folder &dir, const Ticket &t, QVector<Entry> &rows) override {
        auto &v = *connected(r).view; const auto c = v.cancelRead(t); alive(t);
        if (dir.id.isEmpty() || dir.volumeId.isEmpty()) fail(Code::Identity, "文件夹标识已失效");
        if (dir.id == dir.volumeId) {
            const auto p = v.get(dir.id, {WPD_OBJECT_PERSISTENT_UNIQUE_ID});
            if (auto e = propError(*p.Get(), WPD_OBJECT_PERSISTENT_UNIQUE_ID)) check(*e, u"读取存储卷标识");
            if (!dir.puid.isEmpty() && string(*p.Get(), WPD_OBJECT_PERSISTENT_UNIQUE_ID) != dir.puid) fail(Code::Identity, "存储卷已变化");
        } else {
            const auto p = v.object(dir.id);
            if (!p.folder() || p.hidden || p.system || (!dir.puid.isEmpty() && p.puid != dir.puid)) fail(Code::Identity, "文件夹已变化");
        }
        QSet<QString> seen{dir.id};
        const auto omitted = scanChildren(v, dir, seen, t, false, false, [&](Batch b) { rows += std::move(b.entries); });
        return omitted ? Status{Code::Partial, "部分文件无法读取"} : Status{};
    }
    MtpSnapshot identify(const MtpDeviceRef &r, const Entry &entry, const Ticket &t) override {
        auto &v = *connected(r).view; const auto c = v.cancelRead(t); alive(t);
        const auto obj = v.object(entry.id);
        if (obj.folder() || obj.parent != entry.parentId || obj.puid != entry.view.object.wpdPuid ||
            obj.name != entry.view.originalName || obj.size != entry.view.bytes || obj.format != entry.view.format || obj.modified != entry.view.modified)
            fail(Code::Identity, "浏览对象已变化，请刷新并重新选择");
        if (v.resolve(obj.puid) != obj.id) fail(Code::Identity, "WPD PUID 绑定不一致");
        return {{entry.view.object.volumePuid, entry.view.object.parentPuid, obj.puid, {}, {}}, obj.name, obj.modified, obj.format, obj.size};
    }
    MtpSnapshot rebind(const MtpOrigin &r, const Ticket &t) override {
        auto &v = *connected(r.device).view; const auto c = v.cancelRead(t); alive(t); verifyFrozen(v, r.file, true); return r.file;
    }
    Entry locateEdited(const MtpOrigin &r, const Ticket &t) override {
        auto &v = *connected(r.device).view; const auto c = v.cancelRead(t); alive(t);
        const auto obj = v.object(v.resolve(r.file.object.wpdPuid)); const auto kind = mediaType(obj);
        if (!kind || *kind == EntryType::Directory) fail(Code::Identity, "写回对象不再是可浏览的媒体");
        const auto vol = unique<StoreView>(v.stores(t), [&](const auto &s) { return s.publicValue.puid == r.file.object.volumePuid; }, "WPD 存储卷缺失");
        const auto parentPuid = obj.parent == vol.publicValue.id ? vol.publicValue.puid : v.object(obj.parent).puid;
        return {obj.id, obj.parent, vol.publicValue.id, *kind, {{vol.publicValue.puid, parentPuid, obj.puid, {}, {}}, obj.name, obj.modified, obj.format, obj.size}, obj.media};
    }
    void stream(const MtpDeviceRef &r, const Entry *row, const MtpSnapshot *frozen, const Ticket &t, const Chunk &chunk) override {
        auto &v = *connected(r).view; const auto c = v.cancelRead(t); alive(t);
        const auto id = row ? row->id : (frozen ? verifyFrozen(v, *frozen, false).id : QString{});
        const auto bytes = row ? row->view.bytes : (frozen ? frozen->bytes : 0);
        if (id.isEmpty()) fail(Code::Identity, "缺少冻结的 MTP 对象身份");
        if (v.resource(id, WPD_RESOURCE_DEFAULT, t, bytes, chunk) != bytes) fail(Code::Io, "MTP 流读取不完整");
    }
    void streamCopyReadback(const MtpDeviceRef &r, const MtpSnapshot &entry, const Ticket &t, const Chunk &chunk) override {
        auto &conn = connected(r);
        auto &v = *conn.view;
        QString id;
        bool useFresh = false;
        {
            const auto c = v.cancelRead(t);
            alive(t);
            try {
                id = verifyCreated(v, entry, t).id;
            } catch (const Failure &e) {
                if (e.status.code == Code::Identity || e.status.code == Code::NotFound) useFresh = true;
                else throw;
            }
            if (!useFresh) {
                if (v.resource(id, WPD_RESOURCE_DEFAULT, t, entry.bytes, chunk) != entry.bytes)
                    fail(Code::Io, "MTP 流读取不完整");
                return;
            }
        }
        View fresh(dispatcher, conn.path, true, &t);
        const auto c = fresh.cancelRead(t);
        alive(t);
        if (fresh.reference.key != r.key) fail(Code::Identity, "新建副本回读设备身份不匹配");
        const auto freshId = verifyCreated(fresh, entry, t).id;
        if (fresh.resource(freshId, WPD_RESOURCE_DEFAULT, t, entry.bytes, chunk) != entry.bytes)
            fail(Code::Io, "MTP 流读取不完整");
    }
    QByteArray thumbnail(const MtpDeviceRef &r, const Entry &entry, const Ticket &t) override {
        auto &v = *connected(r).view; const auto c = v.cancelRead(t); alive(t); QByteArray out;
        try { v.resource(entry.id, WPD_RESOURCE_THUMBNAIL, t, 1024 * 1024, [&](const auto &part) { out += part; }); }
        catch (const Failure &e) { if (e.status.code == Code::Disconnected || e.status.code == Code::Cancelled) throw; fail(Code::Unavailable, "设备未提供可用缩略图"); }
        if (out.isEmpty()) fail(Code::Unavailable, "设备未提供缩略图");
        return out;
    }
    void streamPrefix(const MtpDeviceRef &r, const Entry &entry, const Ticket &t, quint64 limit, const Prefix &consume) override {
        auto &v = *connected(r).view; const auto c = v.cancelRead(t); alive(t);
        if (limit > entry.view.bytes) fail(Code::Identity, "预览范围超过文件大小");
        v.resource(entry.id, WPD_RESOURCE_DEFAULT, t, limit, {}, consume);
    }
    MtpSnapshot createCopy(const MtpOrigin &origin, const QString &name, queue::VerifiedFile &source, const Ticket &t) override { return createCopy(origin, name, source, t, {}, {}); }
    MtpSnapshot createCopy(const MtpOrigin &origin, const QString &name, queue::VerifiedFile &source, const Ticket &t, const BeforeCreate &beforeCreate) override { return createCopy(origin, name, source, t, beforeCreate, {}); }
    MtpSnapshot createCopy(const MtpOrigin &origin, const QString &name, queue::VerifiedFile &source, const Ticket &t, const BeforeCreate &beforeCreate, const Progress &onProgress) override {
        View v(dispatcher, connected(origin.device).path, false, &t);
        StoreView vol;
        QString parentId;
        const auto n = source.stamp().bytes;
        {
            const auto preCancel = v.cancelPreCommit(t);
            alive(t);
            if (v.reference.key != origin.device.key) fail(Code::Identity, "排他新建需要原设备");
            vol = unique<StoreView>(v.stores(t), [&](const auto &s) { return s.publicValue.puid == origin.file.object.volumePuid; }, "WPD 存储卷缺失");
            parentId = origin.file.object.parentPuid == origin.file.object.volumePuid ? vol.publicValue.id : v.resolve(origin.file.object.parentPuid);
            if (origin.file.object.parentPuid != origin.file.object.volumePuid) {
                QSet<QString> seen;
                for (auto cur = parentId; cur != vol.publicValue.id;) {
                    alive(t);
                    if (cur.isEmpty() || seen.contains(cur)) fail(Code::Identity, "目标父目录不属于原存储卷");
                    seen.insert(cur);
                    const auto folder = v.object(cur);
                    if (!folder.folder() || folder.name.isEmpty()) fail(Code::Identity, "目标父对象不是可识别目录");
                    cur = folder.parent;
                }
            }
            if (!vol.publicValue.available || *vol.publicValue.available < quint64(n)) fail(Code::Unavailable, "原存储卷剩余空间不足");
            v.enumerate(parentId, t, [&](const QStringList &ids) {
                qsizetype unreadable = 0; bool badParent = false, dup = false;
                v.childNames(ids, t, [&](const QString &pId, const QString &origName, const QString &dispName) {
                    if (pId != parentId) badParent = true;
                    else if (origName.compare(name, Qt::CaseInsensitive) == 0 || dispName.compare(name, Qt::CaseInsensitive) == 0) dup = true;
                }, unreadable);
                if (badParent) fail(Code::Identity, "列出原目录时父对象已变化");
                if (dup) fail(Code::Identity, "手机目标名已占用；未覆盖文件");
                if (unreadable > 0) fail(Code::Io, "无法完整检查原目录中的现有文件名；未新建副本");
            });
        }
        const bool isMp4 = name.endsWith(".mp4", Qt::CaseInsensitive), isPng = name.endsWith(".png", Qt::CaseInsensitive),
                   isJpg = name.endsWith(".jpg", Qt::CaseInsensitive) || name.endsWith(".jpeg", Qt::CaseInsensitive);
        const auto fmt = isMp4 ? WPD_OBJECT_FORMAT_MP4 : isPng ? WPD_OBJECT_FORMAT_PNG : isJpg ? WPD_OBJECT_FORMAT_EXIF : WPD_OBJECT_FORMAT_UNSPECIFIED;
        const auto fields = values();
        check(fields->SetStringValue(WPD_OBJECT_PARENT_ID, wide(parentId)), u"设定目录");
        check(fields->SetStringValue(WPD_OBJECT_NAME, wide(name)), u"设定名称");
        check(fields->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME, wide(name)), u"设定文件名");
        check(fields->SetUnsignedLargeIntegerValue(WPD_OBJECT_SIZE, ULONGLONG(n)), u"设定大小");
        check(fields->SetGuidValue(WPD_OBJECT_FORMAT, fmt), u"设定格式");
        check(fields->SetGuidValue(WPD_OBJECT_CONTENT_TYPE, isMp4 ? WPD_CONTENT_TYPE_VIDEO : WPD_CONTENT_TYPE_IMAGE), u"设定类别");
        setModifiedProperty(*fields.Get(), origin.file.modified);
        alive(t); if (beforeCreate && !beforeCreate()) fail(Code::Cancelled, "已停止或无法登记新建意图；未新建手机文件");
        ComPtr<IStream> stream; DWORD opt = 0; check(v.content->CreateObjectWithPropertiesAndData(fields.Get(), &stream, &opt, nullptr), u"MTP 新建副本");
        if (!stream) fail(Code::Io, "驱动没有提供新对象写入流");
        const qint64 chunkMax = opt ? std::clamp<qint64>(qint64(opt), 4096, 1024 * 1024) : BlockSize;
        bool committing = false; struct Abort { ComPtr<IStream> &s; bool &c; ~Abort() { if (s && !c) s->Revert(); } } abortGuard{stream, committing};
        QElapsedTimer clock; clock.start();
        if (onProgress) onProgress(0, quint64(n));
        for (qint64 at = 0; at < n;) {
            alive(t); auto chunk = source.read(at, int(qMin<qint64>(n - at, chunkMax)));
            if (chunk.isEmpty()) fail(Code::Io, "无法读取锁定的电脑成品");
            qsizetype sent = 0;
            while (sent < chunk.size()) {
                alive(t);
                const ULONG rem = ULONG(chunk.size() - sent);
                ULONG count = 0;
                check(stream->Write(chunk.constData() + sent, rem, &count), u"MTP 写入新对象");
                if (count == 0 || count > rem) fail(Code::Io, "MTP 写入字节数不符");
                sent += qsizetype(count);
                at += qint64(count);
                if (onProgress && (at == n || clock.elapsed() >= 150)) {
                    clock.restart();
                    onProgress(quint64(at), quint64(n));
                }
            }
        }
        alive(t); committing = true; check(stream->Commit(STGC_DEFAULT), u"提交新对象");
        ComPtr<IPortableDeviceDataStream> wrote; check(stream.As(&wrote), u"取得创建凭据");
        LPWSTR raw = nullptr; const auto get = wrote->GetObjectID(&raw); const auto id = ownString(raw); check(get, u"取得新建对象 ID");
        if (id.isEmpty()) fail(Code::Identity, "驱动未返回新对象身份");
        const auto file = v.object(id);
        const bool fmtOk = sameMtpFormat(file.format, guidString(fmt)) || (!isMp4 && !isPng && !isJpg && !file.format.isEmpty());
        if (file.name != name || file.size != quint64(n) || !fmtOk || file.parent != parentId || !mediaType(file) || file.puid.isEmpty() || file.puid == origin.file.object.wpdPuid || v.resolve(file.puid) != id)
            fail(Code::Identity, "驱动返回的新对象属性不一致");
        return {{vol.publicValue.puid, origin.file.object.parentPuid, file.puid, {}, origin.file.object.nativeParentPuid}, file.name, file.modified, file.format, file.size};
    }
    std::unique_ptr<Edit> openEdit(const MtpOrigin &r, const Ticket &t) override { return bindEdit(r, t, false); }
    std::unique_ptr<Edit> openJournaledEdit(const MtpOrigin &r, const Ticket &t) override { return bindEdit(r, t, true); }
private:
    std::unique_ptr<Edit> bindEdit(const MtpOrigin &r, const Ticket &t, bool journaled) {
        const auto &conn = connected(r.device); alive(t);
        auto v = std::make_unique<View>(dispatcher, conn.path, false, &t);
        Binding b;
        NativeBinding raw;
        QByteArray parent;
        {
            const auto preCancel = v->cancelPreCommit(t);
            alive(t);
            if (v->reference.key != r.device.key) fail(Code::Identity, "读写句柄不属于已选择设备");
            if (!hasAndroidEditOps(*v->device.Get(), false, t)) fail(Code::Unsupported, "设备未公布完整 Android 原位编辑命令");
            b = bindWpd(*v, r.file.object.volumePuid, v->object(v->resolve(r.file.object.wpdPuid)), t);
            raw = bindNative(*v, b, t, r.file.object.nativePuid);
            parent = parentAnchor(*v, raw.object, t);
            if (!r.file.object.nativeParentPuid.isEmpty() && parent != r.file.object.nativeParentPuid) fail(Code::Identity, "原生父目录身份不符");
            const auto seen = makeSnapshot(b.volume, b.parent, b.file, raw.puid, parent);
            if (!seen.valid() || !(journaled ? seen.sameEditIdentity(r.file) : seen.matchesFrozen(r.file))) fail(Code::Identity, "WPD 对象、原生父目录或冻结快照不符");
        }
        return std::make_unique<NativeEdit>(std::move(v), std::move(b), std::move(raw), parent, t);
    }
};
}
std::unique_ptr<Driver> makeWpdDriver() { return std::make_unique<WpdDriver>(); }
}
