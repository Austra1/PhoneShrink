#include "mtp/transaction.h"
#include "mtp/wpd_wire.h"
#include "ui/browser.h"
#include "ui/gallery.h"
#include "ui/product.h"
#include <QApplication>
#include <QDialog>
#include <QDir>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QListView>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace phoneshrink;
using namespace phoneshrink::mtp;
using namespace phoneshrink::mtp::wpd;

namespace {
void require(bool ok,const char *message) {
    if (!ok) throw std::runtime_error(message);
}
bool until(const std::function<bool()> &ready,int budget=2000) {
    QElapsedTimer clock;
    clock.start();
    while (!ready() && clock.elapsed()<budget) {
        QCoreApplication::processEvents();
        QThread::msleep(2);
    }
    return ready();
}
template<class F> void rejects(Code expected,const F &run) {
    try { run(); }
    catch (const Failure &e) {
        if (e.status.code!=expected) throw;
        return;
    }
    throw std::runtime_error("expected failure did not occur");
}
template<class... Interfaces> struct Stub : Interfaces... {
    std::atomic<ULONG> refs{1};
    virtual ~Stub()=default;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID,void **out) override { *out=nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto n=--refs;
        if (!n) delete this;
        return n;
    }
    template<class I> HRESULT give(I **out) { *out=static_cast<I *>(this); AddRef(); return S_OK; }
};
#define STUB(name,...) HRESULT STDMETHODCALLTYPE name(__VA_ARGS__) override { return E_NOTIMPL; }

LPWSTR copyString(const QString &text) {
    const auto bytes=(text.size()+1)*sizeof(wchar_t);
    auto p=static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
    if (!p) throw std::bad_alloc();
    std::memcpy(p,wide(text),bytes);
    return p;
}
auto strings(const QStringList &ids) {
    auto result=variants();
    for (const auto &id:ids) {
        PROPVARIANT arg{}; arg.vt=VT_LPWSTR; arg.pwszVal=const_cast<LPWSTR>(wide(id));
        check(result->Add(&arg),u"fake string collection");
    }
    return result;
}
constexpr ULONG videoFormat=0x300b, photoFormat=0x3801, NativeFolder=0x3001;
constexpr ULONG propListOp=0x9805, fileNameProperty=0xdc07;
const GUID wpdFormat{videoFormat<<16,0,0x0010,{0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
const QByteArray payload("one-two-three");
struct Fixture {
    QString path=QStringLiteral(R"(\\?\usb#vid_1234&pid_5678#unit#{fake})");
    QString model="OEM Phone", protocol="MTP: 1.0", extension="android.com: 1.0", fileId="target";
    ULONG deviceType=WPD_DEVICE_TYPE_PHONE, nativeFormat=videoFormat;
    HRESULT openError=S_OK, sdError=E_ACCESSDENIED, internalError=S_OK;
    bool sdErrorInProperty=false, internalErrorInProperty=false;
    bool sdEmptyPuid=false, internalEmptyPuid=false, optionalStorePropError=false;
    ULONG nativeSdResponse=0x200f, nativeInternalResponse=0x2001;
    bool matchingSd=false;
    bool hasSd=false, noStores=false, nullStores=false, nullCodes=false, shortCodes=false;
    bool filterEmpty=false, filterUnsupported=false, bulkUnsupported=false, bulkIncomplete=false, bulkMalformed=false;
    bool inSubfolder=false, folderFilterUnsupported=false;
    ULONG folderPuidResponse=0x2001, filePuidResponse=0x2001;
    bool duplicate=false, crossFormat=false, detached=false, cancelInfo=false, missingAtEnd=false, exportPair=false;
    bool allowEditCommands=false;
    QHash<QString,HRESULT> objectErrors;
    QHash<QString,QVector<QPair<PROPERTYKEY,HRESULT>>> propErrors;
    quint64 storageCapacity=0, storageFree=0;
    bool blockStores=false;
    // Mutable in-place edit state (Window 3)
    QByteArray liveBytes;
    bool editSessionOpen=false, editTruncateFail=false, editTruncateDisconnect=false;
    int editBegins=0, editEnds=0, editWriteFailAt=0, editWrites=0;
    ULONG editWriteMtpResponse=0x2002, endError=0x2001;
    bool editWriteDisconnect=false;
    Ticket editWriteCancelTicket;
    HRESULT writeOpenError=S_OK;
    // New-copy creation state (Window 4 & Window 5D)
    struct CreatedObject {
        QString id, puid, parentId, name;
        GUID format{};
        GUID contentType{};
        ULONG nativeHandle=0;
        QByteArray nativePuid;
        QByteArray bytes;
    };
    QVector<CreatedObject> createdObjects;
    int createOpens=0, createCommits=0, createReverts=0;
    GUID lastCreateFormat{}, lastCreateContentType{};
    std::optional<double> lastCreateModifiedDate;
    HRESULT createOpenError=S_OK, createWriteError=S_OK, createCommitError=S_OK, createGetIdError=S_OK;
    bool skipNewObjectInGetValues=false, failCreatedStreamOnce=false;
    ULONG createWriteChunkLimit=0;
    bool failCreatedResolveOnCached=false;
    QString createdModifiedOverride;
    bool unnamedStorage=false;
    ULONG editWriteChunkLimit=0; // >0 simulates partial WPD_COMMAND_MTP_EXT_WRITE_DATA writes (P0-18)
    quint64 staleWriteViewSize=0; // >0 simulates stale pre-edit cached size on raw-passthrough write handle after EndEditObject (P0-19)
    HRESULT descError=S_OK; // simulates Code::Io / Code::Permission on probeInPlaceEdit (P1-9)
    ULONG postInfoResponse=0x2001, postSize=payload.size(), postParent=0;
    char postPuid='p';
    bool postWpdChange=false, noFileTime=false;
    std::optional<double> vtDate;
    int descriptions=0, writeOpens=0, codeProbes=0, bulk=0, reads=0, batches=0, resolves=0, postResolves=0;
    bool startedReading=false;
    QHash<QString,QString> names;
    QHash<QString,quint64> durations;
    bool genericContent=false, imageContent=false, allowThumbnail=false;
    ULONG generation=0;
    HRESULT oldHandleError=S_OK;
    bool errorInProperty=false;
    int readOpens=0, oldHandleCloses=0, healthProbes=0;
    bool blockProperties=false, blockStream=false, responds=false;
    std::atomic_bool blocked=false;
    std::atomic_int cancels=0, badComCalls=0;
    QSemaphore release;
    HRESULT blockOnce() {
        if (blocked.exchange(true)) return S_OK;
        // Even a failing test lets the synthetic driver eventually return.
        return release.tryAcquire(1,6000) ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : E_FAIL;
    }
    QVector<ULONG> filters;
    QVector<ULONG> beforeInfo,afterInfo,readRequests;
    QStringList streamedObjects, enumeratedParents;
    // WPD scan pruning & IPortableDevicePropertiesBulk mock state
    bool enumBatchMulti=false;
    bool enableWpdBulk=false;
    bool wpdBulkDropObjectId=false;
    bool wpdBulkAsyncProgress=false;
    QString wpdBulkOmitId;
    HRESULT wpdBulkQueueError=S_OK, wpdBulkStartError=S_OK, wpdBulkEndError=S_OK;
    int wpdBulkQueueCalls=0, wpdBulkStarts=0, wpdBulkItems=0, wpdBulkMaxBatch=0, singleGetValues=0;
    bool wpdBulkRequestedParentId=false;
    QSet<QString> wpdBulkSizeIds, wpdBulkPuidIds, wpdBulkModifiedIds, wpdBulkFallbackNameIds;
    QList<QThread *> bulkThreads;
    ~Fixture() {
        for (auto *th : bulkThreads) {
            if (th) { th->wait(); delete th; }
        }
    }
    struct CustomObj { QString parentId, name; bool folder=false; bool omitOriginalFileName=false; };
    QHash<QString,QStringList> customChildren;
    QHash<QString,CustomObj> customObjects;
};
Fixture *fixture=nullptr; // The test's only fake device/manager, owned by the calling test case.
struct Manager final : Stub<IPortableDeviceManager> {
    HRESULT STDMETHODCALLTYPE GetDevices(LPWSTR *out,DWORD *count) override {
        if (out) out[0]=copyString(fixture->path);
        *count=1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE RefreshDeviceList() override { return S_OK; }
    STUB(GetDeviceFriendlyName,LPCWSTR,WCHAR *,DWORD *)
    STUB(GetDeviceDescription,LPCWSTR,WCHAR *,DWORD *)
    STUB(GetDeviceManufacturer,LPCWSTR,WCHAR *,DWORD *)
    STUB(GetDeviceProperty,LPCWSTR,LPCWSTR,BYTE *,DWORD *,DWORD *)
    STUB(GetPrivateDevices,LPWSTR *,DWORD *)
};
struct Enum final : Stub<IEnumPortableDeviceObjectIDs> {
    QStringList ids{"target","second","third"};
    int index=0;
    explicit Enum(QStringList list={"target","second","third"}) : ids(std::move(list)) {}
    HRESULT STDMETHODCALLTYPE Next(ULONG max,LPWSTR *out,ULONG *count) override {
        require(max==256,"enumeration request size");
        if (index>=ids.size()) { *count=0; return S_FALSE; }
        if (fixture->enumBatchMulti) {
            ULONG n=0;
            while (index<ids.size() && n<max) out[n++]=copyString(ids[index++]);
            *count=n;
            ++fixture->batches;
            return index<ids.size() ? S_OK : S_FALSE;
        }
        out[0]=copyString(ids[index]);
        *count=1;
        ++fixture->batches;
        return ++index<ids.size() ? S_OK : S_FALSE;
    }
    STUB(Skip,ULONG)
    STUB(Reset)
    STUB(Clone,IEnumPortableDeviceObjectIDs **)
    STUB(Cancel)
};
struct Resource final : Stub<IStream> {
    QByteArray content;
    bool isCreated=false;
    ULONG start=0;
    explicit Resource(QByteArray bytes=payload,bool created=false) : content(std::move(bytes)), isCreated(created) {}
    HRESULT STDMETHODCALLTYPE Read(void *out,ULONG want,ULONG *got) override {
        auto &f=*fixture;
        if (isCreated && f.failCreatedStreamOnce) {
            f.failCreatedStreamOnce=false;
            return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
        }
        if (start && f.blockStream) {
            const auto result=f.blockOnce();
            if (FAILED(result)) return result;
        }
        f.startedReading=true;
        ++f.reads;
        f.readRequests << want;
        *got=qMin(qMin(ULONG(content.size())-start,4ul),want);
        std::memcpy(out,content.constData()+start,*got);
        start+=*got;
        return S_FALSE;
    }
    STUB(Write,const void *,ULONG,ULONG *)
    STUB(Seek,LARGE_INTEGER,DWORD,ULARGE_INTEGER *)
    STUB(SetSize,ULARGE_INTEGER)
    STUB(CopyTo,IStream *,ULARGE_INTEGER,ULARGE_INTEGER *,ULARGE_INTEGER *)
    STUB(Commit,DWORD)
    STUB(Revert)
    STUB(LockRegion,ULARGE_INTEGER,ULARGE_INTEGER,DWORD)
    STUB(UnlockRegion,ULARGE_INTEGER,ULARGE_INTEGER,DWORD)
    STUB(Stat,STATSTG *,DWORD)
    STUB(Clone,IStream **)
};
struct CreateStream final : Stub<IPortableDeviceDataStream> {
    Fixture &f=*fixture;
    QString parentId, name, assignedId;
    GUID format{}, contentType{};
    QByteArray written;
    bool committed=false;
    CreateStream(QString parent,QString fileName,GUID fmt,GUID ctype)
        : parentId(std::move(parent)), name(std::move(fileName)), format(fmt), contentType(ctype) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,void **out) override {
        if (iid==IID_IUnknown || iid==IID_IStream || iid==IID_ISequentialStream || iid==IID_IPortableDeviceDataStream)
            return give(reinterpret_cast<IPortableDeviceDataStream **>(out));
        *out=nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Write(const void *pv,ULONG cb,ULONG *pcbWritten) override {
        if (FAILED(f.createWriteError)) return f.createWriteError;
        const ULONG take = f.createWriteChunkLimit ? qMin(cb, f.createWriteChunkLimit) : cb;
        written.append(static_cast<const char *>(pv),qsizetype(take));
        if (pcbWritten) *pcbWritten=take;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override {
        if (FAILED(f.createCommitError)) return f.createCommitError;
        if (!committed) {
            committed=true;
            ++f.createCommits;
            const int n=int(f.createdObjects.size())+1;
            assignedId=QString("created-%1").arg(n);
            Fixture::CreatedObject obj;
            obj.id=assignedId;
            obj.puid=QString("created-puid-%1").arg(n);
            obj.parentId=parentId;
            obj.name=name;
            obj.format=format;
            obj.contentType=contentType;
            obj.nativeHandle=ULONG(5000+n);
            obj.nativePuid=QByteArray(16,char('c'+n));
            obj.bytes=written;
            f.createdObjects.push_back(std::move(obj));
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Revert() override {
        ++f.createReverts;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetObjectID(LPWSTR *ppszObjectID) override {
        if (FAILED(f.createGetIdError)) return f.createGetIdError;
        *ppszObjectID=copyString(assignedId);
        return S_OK;
    }
    STUB(Read,void *,ULONG,ULONG *)
    STUB(Seek,LARGE_INTEGER,DWORD,ULARGE_INTEGER *)
    STUB(SetSize,ULARGE_INTEGER)
    STUB(CopyTo,IStream *,ULARGE_INTEGER,ULARGE_INTEGER *,ULARGE_INTEGER *)
    STUB(LockRegion,ULARGE_INTEGER,ULARGE_INTEGER,DWORD)
    STUB(UnlockRegion,ULARGE_INTEGER,ULARGE_INTEGER,DWORD)
    STUB(Stat,STATSTG *,DWORD)
    STUB(Clone,IStream **)
    STUB(Cancel)
};
void putLe(QByteArray &out,quint64 value,int bytes) {
    for (int i=0;i<bytes;++i) out+=char(value>>(i*8));
}
void putName(QByteArray &out,const QString &name) {
    out+=char(name.size()+1);
    for (const auto c:name) putLe(out,c.unicode(),2);
    putLe(out,0,2);
}
struct Device final : Stub<IPortableDevice,IPortableDeviceContent,IPortableDeviceProperties,
                            IPortableDevicePropertiesBulk,IPortableDeviceResources,IPortableDeviceCapabilities> {
    Fixture &f=*fixture;
    const DWORD creator=GetCurrentThreadId();
    const ULONG generation=f.generation;
    QByteArray data;
    ULONG result=0x2001, writeOp=0, writeLen=0, writeDone=0;
    quint64 writeOffset=0;
    bool readOnly=true;
    bool firstReadHandle=false;
    struct PendingBulk {
        QStringList ids;
        ComPtr<IPortableDeviceKeyCollection> keys;
        ComPtr<IPortableDevicePropertiesBulkCallback> cb;
    };
    std::map<QString,PendingBulk> pendingBulk;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,void **out) override {
        if (f.enableWpdBulk && iid==IID_IPortableDevicePropertiesBulk)
            return give(reinterpret_cast<IPortableDevicePropertiesBulk **>(out));
        *out=nullptr;
        return E_NOINTERFACE;
    }
    const Fixture::CreatedObject *findCreatedById(const QString &id) const {
        for (const auto &c:f.createdObjects) if (c.id==id) return &c;
        return nullptr;
    }
    const Fixture::CreatedObject *findCreatedByPuid(const QString &puid) const {
        for (const auto &c:f.createdObjects) if (c.puid==puid) return &c;
        return nullptr;
    }
    const Fixture::CreatedObject *findCreatedByHandle(ULONG handle) const {
        for (const auto &c:f.createdObjects) if (c.nativeHandle==handle) return &c;
        return nullptr;
    }
    HRESULT STDMETHODCALLTYPE Open(LPCWSTR,IPortableDeviceValues *info) override {
        ULONG access=0;
        check(info->GetUnsignedIntegerValue(WPD_CLIENT_DESIRED_ACCESS,&access),u"fake access");
        readOnly=(access & GENERIC_WRITE)==0;
        if (readOnly) { ++f.readOpens; firstReadHandle=(f.readOpens==1); } else ++f.writeOpens;
        if (!readOnly && FAILED(f.writeOpenError)) return f.writeOpenError;
        return f.openError;
    }
    HRESULT STDMETHODCALLTYPE Close() override {
        if (generation!=f.generation) ++f.oldHandleCloses;
        return S_OK;
    }
    void checkSignalApartment() {
        APTTYPE type{};
        APTTYPEQUALIFIER qualifier{};
        if (FAILED(CoGetApartmentType(&type,&qualifier)) || type!=APTTYPE_MTA ||
            qualifier!=APTTYPEQUALIFIER_NONE) ++f.badComCalls;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        if (GetCurrentThreadId()!=creator) checkSignalApartment();
        return Stub::Release();
    }
    HRESULT STDMETHODCALLTYPE Cancel() override {
        checkSignalApartment();
        if (++f.cancels==1 && f.responds) f.release.release();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Content(IPortableDeviceContent **out) override { return give(out); }
    HRESULT STDMETHODCALLTYPE Capabilities(IPortableDeviceCapabilities **out) override { return give(out); }
    HRESULT STDMETHODCALLTYPE Properties(IPortableDeviceProperties **out) override { return give(out); }
    HRESULT STDMETHODCALLTYPE Transfer(IPortableDeviceResources **out) override { return give(out); }
    HRESULT STDMETHODCALLTYPE EnumObjects(DWORD,LPCWSTR parent,IPortableDeviceValues *,IEnumPortableDeviceObjectIDs **out) override {
        const auto parentId=QString::fromWCharArray(parent);
        f.enumeratedParents << parentId;
        if (!f.customChildren.isEmpty()) {
            *out=new Enum(f.customChildren.value(parentId));
            return S_OK;
        }
        QStringList list{"target","second","third"};
        for (const auto &c:f.createdObjects) if (c.parentId==parentId) list << c.id;
        *out=new Enum(std::move(list));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStream(LPCWSTR id,REFPROPERTYKEY key,DWORD mode,DWORD *hint,IStream **out) override {
        const auto objId=QString::fromWCharArray(id);
        const bool allowedKey=IsEqualPropertyKey(key,WPD_RESOURCE_DEFAULT) ||
            (f.allowThumbnail && IsEqualPropertyKey(key,WPD_RESOURCE_THUMBNAIL));
        const auto *created=findCreatedById(objId);
        require((objId==f.fileId || created!=nullptr) && allowedKey && mode==STGM_READ,
                "read only the selected WPD resource");
        f.streamedObjects << objId;
        *hint=8192;
        *out=new Resource(created ? created->bytes : (!f.liveBytes.isEmpty() ? f.liveBytes : payload), created!=nullptr);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFunctionalObjects(REFGUID category,IPortableDevicePropVariantCollection **out) override {
        require(category==WPD_FUNCTIONAL_CATEGORY_STORAGE,"storage category");
        if (f.blockStores) {
            const auto hr=f.blockOnce();
            if (FAILED(hr)) { *out=nullptr; return hr; }
        }
        *out=nullptr;
        if (!f.nullStores) {
            QStringList ids;
            if (f.hasSd) ids << "sd"; // broken volume deliberately comes first
            if (!f.noStores) ids << "internal";
            *out=strings(ids).Detach();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetObjectIDsFromPersistentUniqueIDs(IPortableDevicePropVariantCollection *in,
                                                                   IPortableDevicePropVariantCollection **out) override {
        ++f.resolves;
        if (f.startedReading) ++f.postResolves;
        Variant item;
        check(in->GetAt(0,&item.v),u"fake PUID");
        const auto want=item.string();
        QString resolved;
        if (want=="file-puid") resolved=f.fileId;
        else if (f.exportPair && want=="second") resolved=QStringLiteral("second");
        else if (f.inSubfolder && want=="dcim-puid") resolved=QStringLiteral("dcim");
        else if (want.startsWith(QStringLiteral("puid-")) && f.customObjects.contains(want.mid(5))) resolved=want.mid(5);
        else if (const auto *created=findCreatedByPuid(want)) {
            if (!(f.failCreatedResolveOnCached && firstReadHandle)) resolved=created->id;
        }
        *out=strings({resolved}).Detach();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetValues(LPCWSTR id,IPortableDeviceKeyCollection *keys,IPortableDeviceValues **out) override {
        const auto name=QString::fromWCharArray(id);
        if (name!=QString::fromWCharArray(WPD_DEVICE_OBJECT_ID) && name!="internal" && name!="sd")
            ++f.singleGetValues;
        return fillObjectValues(name,keys,out);
    }
    HRESULT fillObjectValues(const QString &name,IPortableDeviceKeyCollection *keys,IPortableDeviceValues **out) {
        if (f.objectErrors.contains(name)) return f.objectErrors.value(name);
        if (name==f.fileId && f.blockProperties) {
            const auto result=f.blockOnce();
            if (FAILED(result)) return result;
        }
        if (name=="sd" && FAILED(f.sdError) && !f.sdErrorInProperty) return f.sdError;
        if (name=="internal" && FAILED(f.internalError) && !f.internalErrorInProperty) return f.internalError;
        auto row=values();
        if (name==QString::fromWCharArray(WPD_DEVICE_OBJECT_ID)) {
            DWORD fields=0;
            check(keys->GetCount(&fields),u"fake health probe key count");
            if (fields==1) {
                PROPERTYKEY key{};
                check(keys->GetAt(0,&key),u"fake health probe key");
                require(IsEqualPropertyKey(key,WPD_DEVICE_PROTOCOL),"cached connection probes only its root protocol");
                ++f.healthProbes;
            }
            if (generation!=f.generation && !f.errorInProperty) return f.oldHandleError;
            row->SetStringValue(WPD_DEVICE_MODEL,wide(f.model));
            row->SetStringValue(WPD_DEVICE_SERIAL_NUMBER,L"synthetic-serial");
            if (generation!=f.generation && f.errorInProperty)
                row->SetErrorValue(WPD_DEVICE_PROTOCOL,f.oldHandleError);
            else row->SetStringValue(WPD_DEVICE_PROTOCOL,wide(f.protocol));
            row->SetStringValue(WPD_DEVICE_MANUFACTURER,L"Xiaomi"); // exercises removal of the old model shortcut
            row->SetUnsignedIntegerValue(WPD_DEVICE_TRANSPORT,WPD_DEVICE_TRANSPORT_USB);
            row->SetUnsignedIntegerValue(WPD_DEVICE_TYPE,f.deviceType);
        } else if (name=="internal" || name=="sd") {
            const bool propErr=(name=="sd" && FAILED(f.sdError) && f.sdErrorInProperty) ||
                (name=="internal" && FAILED(f.internalError) && f.internalErrorInProperty);
            if (propErr) {
                const auto err=name=="sd" ? f.sdError : f.internalError;
                row->SetErrorValue(WPD_OBJECT_PERSISTENT_UNIQUE_ID,err);
                row->SetErrorValue(WPD_OBJECT_NAME,err);
            } else {
                const bool other=name=="sd" && !f.matchingSd;
                const bool emptyPuid=(name=="sd" && f.sdEmptyPuid) || (name=="internal" && f.internalEmptyPuid);
                row->SetStringValue(WPD_OBJECT_NAME,other ? L"SD card" : (f.unnamedStorage ? L"" : L"Test storage"));
                row->SetStringValue(WPD_OBJECT_PERSISTENT_UNIQUE_ID,
                                    emptyPuid ? L"" : name=="sd" ? L"sd-puid" : L"storage-puid");
                row->SetUnsignedIntegerValue(WPD_STORAGE_TYPE,other ? WPD_STORAGE_TYPE_REMOVABLE_RAM : WPD_STORAGE_TYPE_FIXED_RAM);
                if (name=="internal" && f.optionalStorePropError)
                    row->SetErrorValue(WPD_STORAGE_CAPACITY,E_NOTIMPL);
                else if (name=="internal" && f.storageCapacity>0) {
                    row->SetUnsignedLargeIntegerValue(WPD_STORAGE_CAPACITY,f.storageCapacity);
                    row->SetUnsignedLargeIntegerValue(WPD_STORAGE_FREE_SPACE_IN_BYTES,f.storageFree);
                }
            }
        } else if (f.customObjects.contains(name)) {
            const auto &co=f.customObjects[name];
            row->SetStringValue(WPD_OBJECT_PARENT_ID,wide(co.parentId));
            row->SetStringValue(WPD_OBJECT_NAME,wide(co.name));
            if (!co.omitOriginalFileName) row->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME,wide(co.name));
            row->SetStringValue(WPD_OBJECT_PERSISTENT_UNIQUE_ID,wide("puid-"+name));
            if (co.folder) {
                row->SetGuidValue(WPD_OBJECT_CONTENT_TYPE,WPD_CONTENT_TYPE_FOLDER);
            } else {
                row->SetUnsignedLargeIntegerValue(WPD_OBJECT_SIZE,quint64(payload.size()));
                row->SetGuidValue(WPD_OBJECT_FORMAT,wpdFormat);
                row->SetGuidValue(WPD_OBJECT_CONTENT_TYPE,WPD_CONTENT_TYPE_VIDEO);
                row->SetStringValue(WPD_OBJECT_DATE_MODIFIED,L"original");
            }
        } else if (f.inSubfolder && name=="dcim") {
            row->SetStringValue(WPD_OBJECT_PARENT_ID,L"internal");
            row->SetStringValue(WPD_OBJECT_NAME,L"DCIM");
            row->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME,L"DCIM");
            row->SetStringValue(WPD_OBJECT_PERSISTENT_UNIQUE_ID,L"dcim-puid");
            row->SetGuidValue(WPD_OBJECT_CONTENT_TYPE,WPD_CONTENT_TYPE_FOLDER);
        } else if (const auto *created=findCreatedById(name)) {
            if (f.skipNewObjectInGetValues) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
            row->SetStringValue(WPD_OBJECT_PARENT_ID,wide(created->parentId));
            row->SetStringValue(WPD_OBJECT_NAME,wide(created->name));
            row->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME,wide(created->name));
            row->SetStringValue(WPD_OBJECT_PERSISTENT_UNIQUE_ID,wide(created->puid));
            row->SetUnsignedLargeIntegerValue(WPD_OBJECT_SIZE,quint64(created->bytes.size()));
            row->SetGuidValue(WPD_OBJECT_FORMAT,created->format);
            row->SetGuidValue(WPD_OBJECT_CONTENT_TYPE,created->contentType);
            row->SetStringValue(WPD_OBJECT_DATE_MODIFIED,f.createdModifiedOverride.isEmpty() ? L"created-time" : wide(f.createdModifiedOverride));
        } else {
            row->SetStringValue(WPD_OBJECT_PARENT_ID,f.inSubfolder ? L"dcim" : L"internal");
            row->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME,wide(f.names.value(name,name+".mp4")));
            row->SetStringValue(WPD_OBJECT_PERSISTENT_UNIQUE_ID,name==f.fileId ? L"file-puid" : wide(name));
            const quint64 reportedSize = (name==f.fileId && f.staleWriteViewSize>0 && !readOnly && f.editEnds>0)
                ? f.staleWriteViewSize
                : ((name==f.fileId && !f.liveBytes.isEmpty()) ? quint64(f.liveBytes.size()) : quint64(payload.size()));
            row->SetUnsignedLargeIntegerValue(WPD_OBJECT_SIZE, reportedSize);
            row->SetGuidValue(WPD_OBJECT_FORMAT,
                (name==f.fileId && f.nativeFormat==0xb982) ? WPD_OBJECT_FORMAT_MP4 : wpdFormat);
            row->SetGuidValue(WPD_OBJECT_CONTENT_TYPE,
                              f.genericContent ? WPD_CONTENT_TYPE_GENERIC_FILE :
                              f.imageContent ? WPD_CONTENT_TYPE_IMAGE : WPD_CONTENT_TYPE_VIDEO);
            if (f.vtDate) {
                PROPVARIANT v{};
                v.vt=VT_DATE;
                v.date=*f.vtDate;
                row->SetValue(WPD_OBJECT_DATE_MODIFIED,&v);
            } else if (!f.noFileTime)
                row->SetStringValue(WPD_OBJECT_DATE_MODIFIED,f.startedReading && f.postWpdChange ? L"changed" : L"original");
            if (f.durations.contains(name)) row->SetUnsignedLargeIntegerValue(WPD_MEDIA_DURATION,f.durations.value(name));
        }
        HRESULT hr=S_OK;
        if (f.propErrors.contains(name)) {
            for (const auto &[key,errHr]:f.propErrors.value(name)) row->SetErrorValue(key,errHr);
            hr=S_FALSE;
        }
        *out=row.Detach();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE QueueGetValuesByObjectList(IPortableDevicePropVariantCollection *objectIds,
                                                         IPortableDeviceKeyCollection *keys,
                                                         IPortableDevicePropertiesBulkCallback *cb,
                                                         GUID *ctx) override {
        ++f.wpdBulkQueueCalls;
        if (FAILED(f.wpdBulkQueueError)) return f.wpdBulkQueueError;
        if (!objectIds || !cb || !ctx) return E_INVALIDARG;
        DWORD count=0;
        check(objectIds->GetCount(&count),u"fake bulk ids count");
        f.wpdBulkMaxBatch=qMax(f.wpdBulkMaxBatch,int(count));
        PendingBulk pb;
        pb.keys=keys;
        pb.cb=cb;
        for (DWORD i=0;i<count;++i) {
            Variant v;
            check(objectIds->GetAt(i,&v.v),u"fake bulk id");
            pb.ids << v.string();
        }
        if (keys) {
            DWORD kc=0;
            if (SUCCEEDED(keys->GetCount(&kc))) {
                for (DWORD i=0;i<kc;++i) {
                    PROPERTYKEY pk{};
                    if (FAILED(keys->GetAt(i,&pk))) continue;
                    if (IsEqualPropertyKey(pk,WPD_OBJECT_PARENT_ID)) f.wpdBulkRequestedParentId=true;
                    else if (IsEqualPropertyKey(pk,WPD_OBJECT_SIZE)) for (const auto &oid : pb.ids) f.wpdBulkSizeIds.insert(oid);
                    else if (IsEqualPropertyKey(pk,WPD_OBJECT_PERSISTENT_UNIQUE_ID)) for (const auto &oid : pb.ids) f.wpdBulkPuidIds.insert(oid);
                    else if (IsEqualPropertyKey(pk,WPD_OBJECT_DATE_MODIFIED)) for (const auto &oid : pb.ids) f.wpdBulkModifiedIds.insert(oid);
                    else if (IsEqualPropertyKey(pk,WPD_OBJECT_NAME)) for (const auto &oid : pb.ids) f.wpdBulkFallbackNameIds.insert(oid);
                }
            }
        }
        const auto uid=QUuid::createUuid();
        *ctx=GUID(uid);
        pendingBulk[uid.toString()]=std::move(pb);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Start(REFGUID ctx) override {
        const auto key=QUuid(ctx).toString();
        auto it=pendingBulk.find(key);
        if (it==pendingBulk.end()) return E_INVALIDARG;
        auto pb=std::move(it->second);
        pendingBulk.erase(it);
        if (FAILED(f.wpdBulkStartError)) return f.wpdBulkStartError;
        ++f.wpdBulkStarts;
        pb.cb->OnStart(ctx);
        if (SUCCEEDED(f.wpdBulkEndError)) {
            auto col=create<IPortableDeviceValuesCollection>(CLSID_PortableDeviceValuesCollection,
                                                             IID_IPortableDeviceValuesCollection);
            for (const auto &oid:pb.ids) {
                if (oid==f.wpdBulkOmitId) continue;
                ComPtr<IPortableDeviceValues> row;
                const auto hr=fillObjectValues(oid,pb.keys.Get(),&row);
                if (FAILED(hr) || !row) continue;
                if (!f.wpdBulkDropObjectId) row->SetStringValue(WPD_OBJECT_ID,wide(oid));
                check(col->Add(row.Get()),u"fake bulk add");
                ++f.wpdBulkItems;
            }
            if (f.wpdBulkAsyncProgress) {
                auto *th = QThread::create([cb = pb.cb, ctx, col]() mutable {
                    QThread::msleep(30);
                    cb->OnProgress(ctx, col.Get());
                    QThread::msleep(30);
                    cb->OnEnd(ctx, S_OK);
                });
                f.bulkThreads << th;
                th->start();
                return S_OK;
            }
            pb.cb->OnProgress(ctx,col.Get());
        }
        pb.cb->OnEnd(ctx,f.wpdBulkEndError);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Cancel(REFGUID ctx) override {
        pendingBulk.erase(QUuid(ctx).toString());
        return S_OK;
    }
    STUB(QueueGetValuesByObjectFormat,REFGUID,LPCWSTR,const DWORD,IPortableDeviceKeyCollection *,
         IPortableDevicePropertiesBulkCallback *,GUID *)
    STUB(QueueSetValuesByObjectList,IPortableDeviceValuesCollection *,IPortableDevicePropertiesBulkCallback *,GUID *)
    QString nativeName(ULONG id) const {
        if (id==10 || (id==12 && f.duplicate)) return "target.mp4";
        if (id==100 && f.exportPair) return "second.mp4";
        return QString("other-%1.jpg").arg(id);
    }
    void openTransfer(ULONG op,const QVector<ULONG> &p) {
        data.clear(); result=0x2001;
        if (op==GetStorageIds) {
            require(p.isEmpty(),"GetStorageIDs arguments");
            putLe(data,f.hasSd ? 2 : 1,4); putLe(data,7,4);
            if (f.hasSd) putLe(data,8,4); // Probe it even after finding a match.
        } else if (op==GetStorageInfo) {
            const bool sd=p==QVector<ULONG>{8};
            require(p==QVector<ULONG>{7} || (sd && f.hasSd),"native storage identity");
            result=sd ? f.nativeSdResponse : f.nativeInternalResponse;
            if (result!=0x2001) return;
            data=QByteArray(26,'\0');
            const bool other=sd && !f.matchingSd;
            data[0]=char(other ? WPD_STORAGE_TYPE_REMOVABLE_RAM : WPD_STORAGE_TYPE_FIXED_RAM);
            if (!other && f.storageCapacity>0) {
                for (int i=0;i<8;++i) data[6+i]=char(f.storageCapacity>>(i*8));
                for (int i=0;i<8;++i) data[14+i]=char(f.storageFree>>(i*8));
            }
            if (!other && f.unnamedStorage) {
                putName(data, QString{});
                putName(data, QString{});
            } else {
                putName(data,other ? "SD card" : "Test storage");
            }
        } else if (op==GetHandles) {
            if (f.inSubfolder && p.size()==3 && p[0]==7 && p[2]==Root) {
                f.filters << p[1];
                if (p[1]==NativeFolder && f.folderFilterUnsupported) { result=0x2014; return; }
                QVector<ULONG> ids{20};
                if (!p[1]) ids << 21; // Non-folder with same name "DCIM" must be ignored when binding folder.
                putLe(data,ids.size(),4);
                for (const auto id:ids) putLe(data,id,4);
                return;
            }
            const ULONG expectedParent=f.inSubfolder ? 20u : Root;
            require(p.size()==3 && p[0]==7 && p[2]==expectedParent,"native handles on expected storage/parent");
            f.filters << p[1];
            if (p[1] && f.filterUnsupported) { result=0x2014; return; }
            QVector<ULONG> ids;
            if (!p[1] || !f.filterEmpty) {
                ids={10,11};
                if (!p[1] || !f.crossFormat) ids<<12;
                for (const auto &c:f.createdObjects) {
                    const ULONG fmt=c.format.Data1>>16;
                    if (!p[1] || p[1]==fmt) ids << c.nativeHandle;
                }
                if (!p[1]) for (ULONG id=100;id<2100;++id) ids<<id;
            }
            putLe(data,ids.size(),4);
            for (const auto id:ids) putLe(data,id,4);
        } else if (op==propListOp) {
            ++f.bulk;
            const ULONG expectedParent=f.inSubfolder ? 20u : 0u;
            require(p==QVector<ULONG>{expectedParent,0,fileNameProperty,0,1},"only bulk filenames of direct children");
            if (f.bulkUnsupported) { result=0x2005; return; }
            putLe(data,2001+f.createdObjects.size(),4);
            for (ULONG id=12;id<2100;id=(id==12 ? 100 : id+1)) {
                putLe(data,id,4); putLe(data,fileNameProperty,2); putLe(data,0xffff,2);
                putName(data,f.bulkIncomplete && id==12 ? QString{} : nativeName(id));
            }
            for (const auto &c:f.createdObjects) {
                putLe(data,c.nativeHandle,4); putLe(data,fileNameProperty,2); putLe(data,0xffff,2);
                putName(data,c.name);
            }
            if (f.bulkMalformed) data.chop(1);
        } else if (op==GetInfo) {
            require(p.size()==1,"GetObjectInfo arguments");
            const auto id=p[0];
            (f.startedReading ? f.afterInfo : f.beforeInfo) << id;
            if (const auto *created=findCreatedByHandle(id)) {
                const ULONG fmt=created->format.Data1>>16;
                data=QByteArray(52,'\0');
                data[0]=7;
                data[4]=char(fmt); data[5]=char(fmt>>8);
                const ULONG parentHandle=f.inSubfolder ? 20u : 0u;
                data[38]=char(parentHandle);
                putName(data,created->name);
                return;
            }
            if (f.inSubfolder && (id==20 || id==21)) {
                const ULONG format=id==20 ? NativeFolder : photoFormat;
                data=QByteArray(52,'\0');
                data[0]=7;
                data[4]=char(format); data[5]=char(format>>8);
                putName(data,"DCIM");
                return;
            }
            if (id==11 || (id==10 && f.startedReading && f.postInfoResponse!=0x2001)) {
                result=id==10 ? f.postInfoResponse : f.detached ? 0x2003 : f.cancelInfo ? 0x201f : 0x2009;
                return;
            }
            const ULONG format=id==10 ? f.nativeFormat :
                (id==12 && !f.crossFormat) || (id==100 && f.exportPair) ? videoFormat : photoFormat;
            data=QByteArray(52,'\0');
            data[0]=7;
            data[4]=char(format); data[5]=char(format>>8);
            const ULONG parentHandle=(id==10 && f.startedReading && f.postParent) ? f.postParent : (f.inSubfolder ? 20u : 0u);
            data[38]=char(parentHandle);
            putName(data,nativeName(id));
        } else if (op==GetValue) {
            if (f.inSubfolder && p.size()==2 && p[0]==20 && p[1]==0xdc41) {
                if (f.folderPuidResponse!=0x2001) { result=f.folderPuidResponse; return; }
                data=QByteArray(16,'d');
                return;
            }
            if (p.size()==2) if (const auto *created=findCreatedByHandle(p[0])) {
                if (p[1]==0xdc04) putLe(data,quint64(created->bytes.size()),8);
                else if (p[1]==0xdc41) data=created->nativePuid;
                else throw std::runtime_error("unexpected created MTP property");
                return;
            }
            require(p.size()==2 && (p[0]==10 || (p[0]==100 && f.exportPair)),
                "native value checks only the bound media handle");
            if (p[1]==0xdc04) {
                const quint64 sz=!f.liveBytes.isEmpty() ? quint64(f.liveBytes.size()) :
                    (f.startedReading ? f.postSize : quint64(payload.size()));
                putLe(data,sz,8);
            } else if (p[1]==0xdc41) {
                if (f.filePuidResponse!=0x2001) { result=f.filePuidResponse; return; }
                data=QByteArray(16,p[0]==100 ? 's' : f.startedReading ? f.postPuid : 'p');
            }
            else throw std::runtime_error("unexpected MTP property");
        } else if (f.allowEditCommands && op==wpd::Read) {
            require(p.size()==4 && p[0]==10,"native Read args");
            const quint64 off=quint64(p[1])|(quint64(p[2])<<32);
            const ULONG n=p[3];
            const QByteArray &buf=!f.liveBytes.isEmpty() ? f.liveBytes : payload;
            if (off+n>quint64(buf.size())) { result=0x2002; return; }
            data=buf.mid(qsizetype(off),qsizetype(n));
        } else throw std::runtime_error("unexpected native operation");
    }
    HRESULT STDMETHODCALLTYPE SendCommand(DWORD,IPortableDeviceValues *in,IPortableDeviceValues **out) override {
        ULONG cmd=0,access=0;
        check(in->GetUnsignedIntegerValue(WPD_PROPERTY_COMMON_COMMAND_ID,&cmd),u"fake command");
        check(in->GetUnsignedIntegerValue(WPD_API_OPTION_IOCTL_ACCESS,&access),u"fake IOCTL access");
        require(access==(readOnly ? FILE_READ_ACCESS : FILE_READ_ACCESS|FILE_WRITE_ACCESS),"IOCTL session access");
        auto reply=values();
        reply->SetErrorValue(WPD_PROPERTY_COMMON_HRESULT,S_OK);
        if (cmd==description.pid) {
            ++f.descriptions;
            if (FAILED(f.descError)) return f.descError;
            reply->SetStringValue(descriptionValue,wide(f.extension));
        } else if (cmd==supported.pid) {
            ++f.codeProbes;
            if (!f.nullCodes) {
                auto codes=variants();
                for (ULONG n:{wpd::Read,wpd::Write,Truncate,Begin,End}) {
                    if (f.shortCodes && n==End) continue;
                    PROPVARIANT arg{}; arg.vt=VT_UI4; arg.ulVal=n;
                    check(codes->Add(&arg),u"fake edit command");
                }
                reply->SetIPortableDevicePropVariantCollectionValue(supportedCodes,codes.Get());
            }
        } else if (cmd==openRead.pid) {
            ULONG op=0;
            check(in->GetUnsignedIntegerValue(opcode,&op),u"fake native opcode");
            ComPtr<IPortableDevicePropVariantCollection> parameters;
            check(in->GetIPortableDevicePropVariantCollectionValue(args,&parameters),u"fake native arguments");
            DWORD count=0;
            check(parameters->GetCount(&count),u"fake native argument count");
            QVector<ULONG> p;
            for (DWORD i=0;i<count;++i) {
                Variant arg;
                check(parameters->GetAt(i,&arg.v),u"fake native argument");
                p<<arg.v.ulVal;
            }
            openTransfer(op,p);
            if (result==0x2001 || (op==GetInfo && f.missingAtEnd && result==0x2009)) {
                reply->SetStringValue(context,L"fake-context");
                reply->SetUnsignedLargeIntegerValue(total,data.size());
            } else reply->SetUnsignedIntegerValue(response,result);
        } else if (cmd==readData.pid) {
            ULONG want=0;
            check(in->GetUnsignedIntegerValue(bytesToRead,&want),u"fake native chunk length");
            require(want<=ULONG(data.size()),"native read length");
            reply->SetBufferValue(buffer,reinterpret_cast<BYTE *>(data.data()),want);
            reply->SetUnsignedIntegerValue(bytesRead,want);
            data.remove(0,want);
        } else if (cmd==endData.pid) {
            reply->SetUnsignedIntegerValue(response,result);
            if (writeOp==wpd::Write) {
                auto rargs=variants();
                PROPVARIANT arg{}; arg.vt=VT_UI4; arg.ulVal=writeDone;
                check(rargs->Add(&arg),u"fake write response arg");
                reply->SetIPortableDevicePropVariantCollectionValue(responseArgs,rargs.Get());
                writeOp=0;
            }
        } else if (f.allowEditCommands && cmd==openWrite.pid) {
            ULONG op=0;
            check(in->GetUnsignedIntegerValue(opcode,&op),u"fake write opcode");
            ComPtr<IPortableDevicePropVariantCollection> parameters;
            check(in->GetIPortableDevicePropVariantCollectionValue(args,&parameters),u"fake write args");
            DWORD count=0;
            check(parameters->GetCount(&count),u"fake write arg count");
            QVector<ULONG> p;
            for (DWORD i=0;i<count;++i) {
                Variant arg;
                check(parameters->GetAt(i,&arg.v),u"fake write arg");
                p<<arg.v.ulVal;
            }
            require(op==wpd::Write && p.size()==4 && p[0]==10,"native Write open args");
            writeOp=op;
            writeOffset=quint64(p[1])|(quint64(p[2])<<32);
            writeLen=p[3];
            writeDone=0;
            result=0x2001;
            reply->SetStringValue(context,L"fake-write-context");
        } else if (f.allowEditCommands && cmd==writeData.pid) {
            ++f.editWrites;
            ULONG want=0; DWORD actual=0; BYTE *raw=nullptr;
            check(in->GetUnsignedIntegerValue(bytesToWrite,&want),u"fake write len");
            check(in->GetBufferValue(buffer,&raw,&actual),u"fake write buffer");
            const auto guardFree=qScopeGuard([raw]{ CoTaskMemFree(raw); });
            if (f.editWriteFailAt>0 && f.editWrites==f.editWriteFailAt) {
                if (f.editWriteCancelTicket) {
                    *f.editWriteCancelTicket=true;
                    return HRESULT_FROM_WIN32(ERROR_CANCELLED);
                }
                if (f.editWriteDisconnect) return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
                result=f.editWriteMtpResponse;
                reply->SetUnsignedIntegerValue(bytesWritten,want);
                *out=reply.Detach();
                return S_OK;
            }
            const ULONG take = f.editWriteChunkLimit ? qMin(want, f.editWriteChunkLimit) : want;
            const quint64 endPos=writeOffset+take;
            if (quint64(f.liveBytes.size())<endPos) f.liveBytes.resize(qsizetype(endPos));
            std::memcpy(f.liveBytes.data()+writeOffset,raw,take);
            writeOffset+=take;
            writeDone+=take;
            reply->SetUnsignedIntegerValue(bytesWritten,take);
        } else if (f.allowEditCommands && cmd==noData.pid) {
            ULONG op=0;
            check(in->GetUnsignedIntegerValue(opcode,&op),u"fake noData opcode");
            ComPtr<IPortableDevicePropVariantCollection> parameters;
            check(in->GetIPortableDevicePropVariantCollectionValue(args,&parameters),u"fake noData args");
            DWORD count=0;
            check(parameters->GetCount(&count),u"fake noData arg count");
            QVector<ULONG> p;
            for (DWORD i=0;i<count;++i) {
                Variant arg;
                check(parameters->GetAt(i,&arg.v),u"fake noData arg");
                p<<arg.v.ulVal;
            }
            if (op==Begin) {
                if (f.editSessionOpen) reply->SetUnsignedIntegerValue(response,0x2002);
                else { f.editSessionOpen=true; ++f.editBegins; reply->SetUnsignedIntegerValue(response,0x2001); }
            } else if (op==End) {
                f.editSessionOpen=false; ++f.editEnds;
                reply->SetUnsignedIntegerValue(response,f.endError);
            } else if (op==Truncate) {
                if (f.editTruncateDisconnect) return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
                if (f.editTruncateFail) reply->SetUnsignedIntegerValue(response,0x2002);
                else {
                    const quint64 sz=quint64(p.value(1))|(quint64(p.value(2))<<32);
                    f.liveBytes.resize(qsizetype(sz));
                    reply->SetUnsignedIntegerValue(response,0x2001);
                }
            } else reply->SetUnsignedIntegerValue(response,0x2001);
        } else throw std::runtime_error("unexpected (possibly mutating) WPD command");
        *out=reply.Detach();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateObjectWithPropertiesAndData(IPortableDeviceValues *vals,IStream **out,DWORD *optimal,LPWSTR *) override {
        ++f.createOpens;
        if (FAILED(f.createOpenError)) return f.createOpenError;
        const auto parent=string(*vals,WPD_OBJECT_PARENT_ID);
        const auto name=string(*vals,WPD_OBJECT_ORIGINAL_FILE_NAME);
        GUID fmt{}, ctype{};
        vals->GetGuidValue(WPD_OBJECT_FORMAT,&fmt);
        vals->GetGuidValue(WPD_OBJECT_CONTENT_TYPE,&ctype);
        f.lastCreateFormat=fmt;
        f.lastCreateContentType=ctype;
        Variant modV;
        if (SUCCEEDED(vals->GetValue(WPD_OBJECT_DATE_MODIFIED,&modV.v)) && modV.v.vt==VT_DATE)
            f.lastCreateModifiedDate=modV.v.date;
        else f.lastCreateModifiedDate.reset();
        if (optimal) *optimal=8192;
        auto *cs=new CreateStream(parent,name,fmt,ctype);
        *out=static_cast<IStream *>(cs);
        return S_OK;
    }
    STUB(Advise,DWORD,IPortableDeviceEventCallback *,IPortableDeviceValues *,LPWSTR *)
    STUB(Unadvise,LPCWSTR)
    STUB(GetPnPDeviceID,LPWSTR *)
    STUB(CreateObjectWithPropertiesOnly,IPortableDeviceValues *,LPWSTR *)
    STUB(Delete,DWORD,IPortableDevicePropVariantCollection *,IPortableDevicePropVariantCollection **)
    STUB(Move,IPortableDevicePropVariantCollection *,LPCWSTR,IPortableDevicePropVariantCollection **)
    STUB(Copy,IPortableDevicePropVariantCollection *,LPCWSTR,IPortableDevicePropVariantCollection **)
    STUB(GetSupportedProperties,LPCWSTR,IPortableDeviceKeyCollection **)
    STUB(GetPropertyAttributes,LPCWSTR,REFPROPERTYKEY,IPortableDeviceValues **)
    STUB(SetValues,LPCWSTR,IPortableDeviceValues *,IPortableDeviceValues **)
    STUB(Delete,LPCWSTR,IPortableDeviceKeyCollection *)
    STUB(GetSupportedResources,LPCWSTR,IPortableDeviceKeyCollection **)
    STUB(GetResourceAttributes,LPCWSTR,REFPROPERTYKEY,IPortableDeviceValues **)
    STUB(CreateResource,IPortableDeviceValues *,IStream **,DWORD *,LPWSTR *)
    STUB(GetSupportedCommands,IPortableDeviceKeyCollection **)
    STUB(GetCommandOptions,REFPROPERTYKEY,IPortableDeviceValues **)
    STUB(GetFunctionalCategories,IPortableDevicePropVariantCollection **)
    STUB(GetSupportedContentTypes,REFGUID,IPortableDevicePropVariantCollection **)
    STUB(GetSupportedFormats,REFGUID,IPortableDevicePropVariantCollection **)
    STUB(GetSupportedFormatProperties,REFGUID,IPortableDeviceKeyCollection **)
    STUB(GetFixedPropertyAttributes,REFGUID,REFPROPERTYKEY,IPortableDeviceValues **)
    STUB(GetSupportedEvents,IPortableDevicePropVariantCollection **)
    STUB(GetEventOptions,REFGUID,IPortableDeviceValues **)
};
#undef STUB

struct Session {
    Fixture &f;
    const Ticket ticket=std::make_shared<std::atomic_bool>(false);
    std::unique_ptr<Driver> driver;
    explicit Session(Fixture &data) : f(data) {
        fixture=&data;
        driver=makeWpdDriver();
    }
    ~Session() { driver.reset(); fixture=nullptr; }
    MtpDeviceRef device() {
        const auto inventory=driver->probeInventory(ticket);
        require(inventory.devices.size()==1,"expected one synthetic MTP device");
        return inventory.devices.front();
    }
    MtpSnapshot snapshot() const {
        return {{"storage-puid","storage-puid","file-puid",QByteArray(16,'p')},"target.mp4","original",
            QUuid(wpdFormat.Data1,wpdFormat.Data2,wpdFormat.Data3,0x80,0,0,0xaa,0,0x38,0x9b,0x71).toString().toUpper(),
            quint64(payload.size())};
    }
    MtpSnapshot wpdSnapshot() const {
        auto s=snapshot();
        s.object.nativePuid.clear();
        return s;
    }
    QByteArray stream(const MtpDeviceRef &r) {
        QByteArray out;
        const auto saved=wpdSnapshot();
        driver->stream(r,nullptr,&saved,ticket,[&](const auto &chunk){ out+=chunk; });
        return out;
    }
    QVector<Entry> list(const MtpDeviceRef &r) {
        QVector<Entry> entries;
        require(driver->scanFolder(r,{"internal","storage-puid","internal","storage-puid"},ticket,entries).ok(),
                "scan folder status");
        return entries;
    }
};
void exportSelection(const QString &work) {
    for (const auto count:{1,2}) {
        Fixture f;
        f.crossFormat=true;
        f.exportPair=count==2;
        fixture=&f;
        const auto clearFixture=qScopeGuard([]{fixture=nullptr;});
        Library lib(nullptr,makeWpdDriver);
        auto paths=RunPaths::locate();
        paths.work=work+QString("/case-%1").arg(count);
        paths.adb=paths.work+"/never-launch.exe";
        paths.adbHome=paths.work+"/adb";
        require(QDir().mkpath(paths.work+"/runtime") && QDir().mkpath(paths.work+"/home") &&
            QDir().mkpath(paths.work+"/tmp"),"isolated desktop workspace");
        const media::Tools tools{paths.base,paths.work+"/runtime",paths.ffmpeg,paths.ffprobe,paths.ffplay,paths.work};
        Browser browser(paths);
        queue::PhoneSource source(browser.readService(),queue::PhoneSource::Access::ReadOnly);
        queue::Queue queue(paths.work+"/queue",tools,source,{},&lib);
        Product product(browser,queue,source,tools,paths.work+"/desktop.json");
        browser.enableConnections(lib,[&](auto mode){return product.selectConnectionMode(mode);},ConnectionMode::Mtp,true,
            std::make_unique<VideoLibrary>(VideoLibrary::Read{}));
        browser.show();
        require(until([&]{return browser.mtpDevice().ready() && !browser.scanning() && !queue.checking();},14000),
            "ready WPD browser and local encoder");
        Gallery::View view;
        view.page=Gallery::Page::Folder;
        view.directory="internal";
        browser.videoGallery()->restoreView(view);
        auto *model=browser.catalog();
        require(until([&]{return !model->updating() && model->rowCount()>=2;}),"real MTP gallery rows");
        auto *selection=browser.videoGallery()->videoView()->selectionModel();
        for (int row=0;row<model->rowCount();++row) {
            const auto &name=model->entry(model->idAt(row)).title;
            if (name=="target.mp4" || (count==2 && name=="second.mp4"))
                selection->select(model->index(row,0),QItemSelectionModel::Select);
        }
        auto *save=browser.findChild<QPushButton *>("productEnqueueComputer");
        require(save && until([&]{
            const auto pick=browser.mtpPick(false);
            return pick && pick->rows.size()==count && save->isEnabled();
        }),"select requested WPD rows and enable Save to computer");
        bool unexpected=false;
        QTimer answer;
        QObject::connect(&answer,&QTimer::timeout,&browser,[&] {
            auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!dialog) return;
            if (auto *add=dialog->findChild<QPushButton *>("addEligibleVideos"); add && add->isEnabled()) {
                add->click();
            } else {
                unexpected=true;
                dialog->reject();
            }
        });
        answer.start(10);
        save->click();
        require(until([&]{return unexpected || queue.jobs().size()==count;},5000),
            "complete the Save to computer admission dialog");
        require(!unexpected && !f.writeOpens && !f.startedReading && f.beforeInfo.isEmpty() && f.bulk==0,
            "pure-WPD export admission performs 0 raw MTP queries, 0 stream reads, 0 write opens");
        if (count==1) {
            const auto &job=queue.jobs().front();
            require(job.mtp && job.mtp->file.object.wpdPuid=="file-puid" && job.mtp->file.object.nativePuid.isEmpty() &&
                    job.mode==queue::OutputMode::Computer,"single export freezes pure-WPD identity");
        } else {
            require(queue.jobs().size()==2 && std::any_of(queue.jobs().cbegin(),queue.jobs().cend(),[](const auto &j) {
                return j.mtp && j.mtp->file.originalName=="second.mp4" && j.mtp->file.object.nativePuid.isEmpty();
            }),"multi export freezes pure-WPD identities with 0 raw MTP queries");
        }
    }
}

void binding() {
    {
        // Folded from legacy M06/parent-contract.cpp: stable parent accepts alias drift while rejecting anchor/media changes.
        const MtpSnapshot frozen{{"volume","old-parent","media",QByteArray(16,'f'),QByteArray(16,'p')},
                                 "clip.mp4","date","format",123};
        auto changed=frozen;
        changed.object.parentPuid="new-parent";
        require(changed.matchesFrozen(frozen),"stable parent accepts alias drift");
        changed.object.nativeParentPuid=QByteArray(16,'q');
        require(!changed.matchesFrozen(frozen) && !changed.sameLocation(frozen),"wrong native parent anchor rejected");
        changed.object.parentPuid=frozen.object.parentPuid;
        require(!changed.matchesFrozen(frozen),"wrong anchor rejected even with same parent PUID");
        changed=frozen; changed.object.wpdPuid="another-media";
        require(!changed.matchesFrozen(frozen),"wrong media PUID rejected");
        changed=frozen; changed.object.nativePuid=QByteArray(16,'g');
        require(!changed.matchesFrozen(frozen),"wrong native media PUID rejected");
        changed=frozen; changed.object.nativeParentPuid.clear();
        require(changed.matchesFrozen(frozen) && frozen.matchesFrozen(changed),
                "sameParent is symmetric when one side omits nativeParentPuid and parentPuid matches");
        auto legacy=changed; changed.object.parentPuid="new-parent";
        require(!changed.matchesFrozen(frozen) && !frozen.matchesFrozen(changed),
                "missing native parent anchor with drifted parentPuid rejected symmetrically");
        require(!changed.matchesFrozen(legacy) && legacy.matchesFrozen(legacy),"legacy snapshot without native parent anchor");
        changed=frozen; changed.object.nativeParentPuid=QByteArray(16,'\0');
        require(!changed.valid() && !changed.matchesFrozen(changed),"zeroed native parent anchor invalid");
        changed=frozen; ++changed.bytes;
        require(!changed.matchesFrozen(frozen),"altered size rejected");
    }
    // Pure-WPD identify() and stream() perform 0 raw MTP passthrough queries.
    {
        Fixture f; f.crossFormat=true;
        Session s(f);
        const auto r=s.device();
        const auto row=s.list(r).front();
        const auto result=s.driver->identify(r,row,s.ticket);
        require(result==s.wpdSnapshot() && f.beforeInfo.isEmpty() && f.bulk==0,
                "pure-WPD identify returns WPD snapshot with 0 raw MTP queries");
        f.resolves=0;
        require(s.stream(r)==payload && f.beforeInfo.isEmpty() && f.afterInfo.isEmpty() && f.resolves>=1,
                "pure-WPD stream resolves by WPD PUID and performs 0 raw MTP queries");
    }
    // Raw MTP passthrough is invoked on demand ONLY inside openEdit() (in-place edit binding).
    for (int mode=0;mode<5;++mode) {
        Fixture f;
        f.allowEditCommands=true; f.crossFormat=true;
        f.duplicate=mode==0;
        f.detached=mode==1;
        f.cancelInfo=mode==2;
        f.filePuidResponse=mode==3 ? 0xa80aul : 0x2001ul;
        f.folderFilterUnsupported=mode==4;
        f.inSubfolder=mode==4;
        Session s(f);
        const auto r=s.device();
        auto snap=s.snapshot();
        if (mode==4) { snap.object.parentPuid="dcim-puid"; snap.object.nativeParentPuid=QByteArray(16,'d'); }
        if (mode<4) {
            const auto expect = mode==1 ? Code::Disconnected : mode==2 ? Code::Cancelled :
                                mode==3 ? Code::Unsupported : Code::Identity;
            rejects(expect,[&]{ s.driver->openEdit({r,snap},s.ticket); });
        } else {
            auto edit=s.driver->openEdit({r,snap},s.ticket);
            require(bool(edit) && f.filters.size()>=2 && f.filters[0]==NativeFolder && f.filters[1]==0,
                    "openEdit binds native handle on demand and handles FolderFormat 0x2014 fallback");
        }
    }
}
void batches() {
    Fixture f; f.extension="android.com: 1.0";
    Session s(f);
    const auto r=s.device();
    const auto entries=s.list(r);
    require(f.batches==3 && entries.size()==3 && entries.back().id=="third","S_OK partial batches and final S_FALSE partial batch");
    QByteArray bytes;
    s.driver->stream(r,&entries.front(),nullptr,s.ticket,[&](const auto &part){bytes+=part;});
    require(bytes==payload && f.readRequests==QVector<ULONG>(5,8192),
            "S_FALSE data reads complete with the hinted block size, followed by zero-byte EOF");
    f.readRequests.clear();
    bytes.clear();
    s.driver->streamPrefix(r,entries.front(),s.ticket,7,[&](const auto &part){bytes+=part; return true;});
    require(bytes==payload.first(7) && f.readRequests==QVector<ULONG>{7,3},
            "prefix read asks WPD for exactly the bounded length and never reads the tail");
    f.readRequests.clear();
    bytes.clear();
    s.driver->streamPrefix(r,entries.front(),s.ticket,7,[&](const auto &part){bytes+=part; return false;});
    require(bytes==payload.first(4) && f.readRequests==QVector<ULONG>{7},
            "prefix decoder stops the read immediately on the first usable block");
}
void volumeExport() {
    for (const bool withSd:{false,true}) {
        Fixture f; f.hasSd=withSd; f.crossFormat=true;
        Session s(f);
        const auto r=s.device();
        const auto rows=s.list(r);
        require(rows.size()==3 && rows.front().id=="target" && rows.front().volumeId=="internal",
                "same internal item is listed with or without the denied SD card");
        const auto selected=s.driver->identify(r,rows.front(),s.ticket);
        require(selected==s.wpdSnapshot() && f.beforeInfo.isEmpty(),"selection freezes pure-WPD identity");
        QByteArray bytes;
        s.driver->stream(r,nullptr,&selected,s.ticket,[&](const auto &part){bytes+=part;});
        require(bytes==payload && f.streamedObjects==QStringList{"target"} &&
                f.beforeInfo.isEmpty() && f.afterInfo.isEmpty() && f.writeOpens==0,
                "frozen pure-WPD read opens only target with 0 raw MTP queries and 0 write opens");
        std::printf("%s: internal/target pure-WPD bytes=%lld writeOpens=%d\n",
                    withSd ? "denied SD" : "single volume",static_cast<long long>(bytes.size()),f.writeOpens);
    }
    struct Rejection { const char *name; Code code; HRESULT internalError; };
    for (const auto &c:{
            Rejection{"selected WPD volume denied",Code::Permission,E_ACCESSDENIED},
            Rejection{"disconnected",Code::Disconnected,HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED)},
            Rejection{"cancelled",Code::Cancelled,HRESULT_FROM_WIN32(ERROR_CANCELLED)}}) {
        Fixture f; f.hasSd=true;
        Session s(f);
        const auto r=s.device();
        f.internalError=c.internalError;
        rejects(c.code,[&]{ s.driver->scan(r,s.ticket,[](Batch){}); });
        require(f.streamedObjects.isEmpty() && f.beforeInfo.isEmpty() && f.writeOpens==0,
                "unproven WPD volume stops before object discovery, open or read");
        std::printf("%s: WPD scan rejected cleanly, object opens=0 writeOpens=0\n",c.name);
    }
}
void untimedRead() {
    Fixture f; f.noFileTime=true;
    Session s(f);
    const auto r=s.device();
    const auto row=s.list(r).front();
    require(f.streamedObjects.isEmpty(),"browsing does not open the movie");
    const auto saved=s.driver->identify(r,row,s.ticket);
    require(saved.modified.isEmpty() && saved.valid(),
            "B04: empty WPD modification time is valid for read/export without extra hash reads");
    QByteArray bytes;
    s.driver->stream(r,nullptr,&saved,s.ticket,[&](const auto &part){bytes+=part;});
    require(bytes==payload && f.streamedObjects==QStringList{"target"} &&
            f.beforeInfo.isEmpty() && f.writeOpens==0,
            "untimed pure-WPD read streams exact bytes with 0 raw MTP queries and 0 write opens");

    for (const std::optional<double> vtVal : {std::optional<double>{45500.0}, std::optional<double>{}}) {
        Fixture fx;
        if (vtVal) fx.vtDate=*vtVal; else fx.noFileTime=true;
        fixture=&fx;
        const auto clear=qScopeGuard([]{fixture=nullptr;});
        Library lib;
        lib.refreshDevices();
        require(until([&]{return lib.devices().size()==1;}),"inventory");
        const auto dev=lib.devices().front();
        const auto scope=lib.select(dev);
        QVector<Entry> rows;
        lib.scanFolder(scope,{"internal","storage-puid","internal","storage-puid"},[&](Status st,QVector<Entry> listed) {
            if (st.ok()) rows=std::move(listed);
        });
        require(until([&]{return rows.size()==3;}),"folder scan");
        std::optional<Status> pickStatus;
        MtpSelection picked;
        lib.identifyForExport(scope,{rows.front()},MediaKind::Video,[&](Status st,MtpSelection sel,auto rejected) {
            require(rejected.isEmpty(),"selection must not reject");
            picked=std::move(sel);
            pickStatus=std::move(st);
        });
        require(until([&]{return pickStatus.has_value();}) && pickStatus->ok() && picked.files.size()==1,
                "identifyForExport succeeded");
        const auto &snap=picked.files.front();
        require(snap.valid() && fx.reads==0 && fx.streamedObjects.isEmpty() && fx.writeOpens==0,
                "identifyForExport stays metadata-only with zero stream reads");
        std::optional<Status> rebindStatus;
        lib.rebind({dev,snap},[&](Status st){rebindStatus=std::move(st);});
        require(until([&]{return rebindStatus.has_value();}) && rebindStatus->ok() &&
                fx.reads==0 && fx.streamedObjects.isEmpty() && fx.writeOpens==0,
                "rebind stays metadata-only with zero stream reads");
    }
}
void session() {
    for (const QString model:{"OEM Phone","Android Phone"}) {
        Fixture f; f.model=model; f.extension.clear();
        Session s(f);
        const auto inv=s.driver->probeInventory(s.ticket);
        require(inv.devices.size()==1 && inv.noInPlaceEditSessions.contains(inv.devices.front().sessionId),
                "non-extension device connects read-only and reports no in-place edit support");
        const auto r=inv.devices.front();
        require(f.descriptions==1 && f.writeOpens==0 && f.codeProbes==0,
                "standard read-only session probes Android extension read-only with zero write opens");
        require(s.stream(r)==payload,"non-extension device can export with normal identity checks");
        rejects(Code::Unsupported,[&]{s.driver->openEdit({r,s.snapshot()},s.ticket);});
        require(f.descriptions==2 && f.writeOpens==1 && f.codeProbes==0,"write requires Android extension before command probe");
        f.extension="other.example: 1.0; ANDROID.COM: 1.0"; f.shortCodes=true;
        rejects(Code::Unsupported,[&]{s.driver->openEdit({r,s.snapshot()},s.ticket);});
        require(f.codeProbes==1,"write also requires the complete edit command list");
        f.shortCodes=false; f.startedReading=false;
        require(bool(s.driver->openEdit({r,s.snapshot()},s.ticket)),"supported writable session still binds without issuing writes");
    }
    {
        Fixture f; f.hasSd=true;
        Session s(f);
        const auto r=s.device();
        rejects(Code::Permission,[&]{s.driver->openEdit({r,s.snapshot()},s.ticket);});
        require(f.writeOpens==1 && f.beforeInfo.isEmpty(),
                "paired edit refuses a partial native volume inventory before binding an object");
    }
    for (int mode=0;mode<4;++mode) {
        Fixture f;
        if (mode==0) f.path=QStringLiteral(R"(\\?\usb#vid_05ac&pid_5678#unit#{fake})");
        if (mode==1) f.deviceType=WPD_DEVICE_TYPE_CAMERA;
        if (mode==2) f.protocol="PTP";
        if (mode==3) f.openError=E_ACCESSDENIED;
        Session s(f);
        const auto out=s.driver->probeInventory(s.ticket);
        require(out.devices.isEmpty() && out.problems.inaccessible==(mode==3) &&
                out.problems.incompatible==(mode!=3),"Apple/camera/PTP remain incompatible; denied access is separate");
    }
}
void stores() {
    for (const auto error:{E_ACCESSDENIED,E_FAIL}) {
        Fixture f; f.hasSd=true; f.sdError=error;
        Session s(f);
        const auto r=s.device();
        QVector<Volume> volumes;
        require(s.driver->scan(r,s.ticket,[&](Batch batch){ volumes+=batch.volumes; }).ok() &&
                volumes.size()==1 && volumes.front().id=="internal","bad card does not hide good internal storage");
    }
    for (int mode=0;mode<5;++mode) {
        Fixture f; f.hasSd=mode!=1; f.noStores=true;
        if (mode==2) f.nullStores=true;
        if (mode==3) { f.noStores=false; f.sdError=HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED); }
        Session s(f);
        if (mode==4) {
            f.noStores=false;
            const auto r=s.device();
            f.sdError=HRESULT_FROM_WIN32(ERROR_CANCELLED);
            rejects(Code::Cancelled,[&]{s.driver->scan(r,s.ticket,[](Batch){});});
        } else {
            const auto out=s.driver->probeInventory(s.ticket);
            require(out.devices.isEmpty() && out.problems.inaccessible==(mode<2) &&
                    out.problems.unavailable==(mode>=2),"all unreadable, null collection, and disconnect are not selectable");
        }
    }
    Fixture f; f.extension="android.com: 1.0"; f.nullCodes=true;
    Session s(f);
    const auto inv=s.driver->probeInventory(s.ticket);
    require(inv.devices.size()==1 && inv.noInPlaceEditSessions.contains(inv.devices.front().sessionId) &&
            f.codeProbes==1 && f.writeOpens==0,"missing edit collection marks device without in-place edit support");
    const auto r=inv.devices.front();
    // Drivers may omit the property (the getter itself fails) rather than returning a null collection.
    rejects(Code::NotFound,[&]{s.driver->openEdit({r,s.snapshot()},s.ticket);});
    require(f.codeProbes==2 && f.writeOpens==1,"missing edit collection fails before any edit");

    // R6-06: Single volume returning S_OK + VT_ERROR(E_ACCESSDENIED) must not appear as Ready;
    // it must be excluded from devices and counted as inaccessible.
    {
        Fixture locked;
        locked.internalError=E_ACCESSDENIED;
        locked.internalErrorInProperty=true;
        Session ls(locked);
        const auto out=ls.driver->probeInventory(ls.ticket);
        require(out.devices.isEmpty() && out.problems.inaccessible==1 &&
                out.problems.incompatible==0 && out.problems.unavailable==0,
                "single store with S_OK + VT_ERROR(E_ACCESSDENIED) is inaccessible, never a ghost Ready device");
    }
    // Single volume returning S_OK + empty PUID must not enter devices.
    {
        Fixture ghost;
        ghost.internalEmptyPuid=true;
        Session gs(ghost);
        const auto out=gs.driver->probeInventory(gs.ticket);
        require(out.devices.isEmpty() && out.problems.incompatible==1 && out.problems.inaccessible==0,
                "single store with empty PUID is rejected rather than creating a ghost volume");
    }
    // Dual volume: healthy internal + bad SD returning S_OK + VT_ERROR(E_ACCESSDENIED) or empty PUID.
    for (const bool emptyPuid:{false,true}) {
        Fixture dual;
        dual.hasSd=true;
        dual.crossFormat=true;
        dual.optionalStorePropError=true;
        if (emptyPuid) {
            dual.sdError=S_OK;
            dual.sdEmptyPuid=true;
        } else {
            dual.sdError=E_ACCESSDENIED;
            dual.sdErrorInProperty=true;
        }
        Session ds(dual);
        const auto dev=ds.device();
        QVector<Volume> volumes;
        QVector<Entry> scanned;
        const auto st=ds.driver->scan(dev,ds.ticket,[&](Batch batch) {
            volumes+=batch.volumes;
            scanned+=batch.entries;
        });
        require(st.ok() && volumes.size()==1 && volumes.front().id=="internal" &&
                dual.enumeratedParents==QStringList{"internal"} && scanned.size()==3,
                "good internal storage scans cleanly without Partial or enumerating ghost SD");
        const auto selected=ds.driver->identify(dev,scanned.front(),ds.ticket);
        require(selected==ds.wpdSnapshot(),"internal item selects cleanly despite VT_ERROR/empty-PUID SD");
        QByteArray bytes;
        ds.driver->stream(dev,nullptr,&selected,ds.ticket,[&](const auto &part){ bytes+=part; });
        require(bytes==payload && dual.writeOpens==0,"internal item exports cleanly");
    }
    // VT_ERROR(ERROR_DEVICE_NOT_CONNECTED) / VT_ERROR(ERROR_CANCELLED) must propagate Disconnected / Cancelled.
    {
        Fixture disc;
        disc.hasSd=true;
        disc.sdError=HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
        disc.sdErrorInProperty=true;
        Session ds(disc);
        const auto out=ds.driver->probeInventory(ds.ticket);
        require(out.devices.isEmpty() && out.problems.unavailable==1 && out.problems.inaccessible==0,
                "VT_ERROR(ERROR_DEVICE_NOT_CONNECTED) rejects device as unavailable/disconnected");
    }
    {
        Fixture discScan;
        discScan.hasSd=true;
        discScan.sdError=E_ACCESSDENIED;
        discScan.sdErrorInProperty=true;
        Session ds(discScan);
        const auto dev=ds.device();
        discScan.sdError=HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
        rejects(Code::Disconnected,[&]{ ds.driver->scan(dev,ds.ticket,[](Batch){}); });
        discScan.sdError=HRESULT_FROM_WIN32(ERROR_CANCELLED);
        rejects(Code::Cancelled,[&]{ ds.driver->scan(dev,ds.ticket,[](Batch){}); });
    }
}
void parsing() {
    Fixture f;
    f.genericContent=true;
    f.names={{"target","mp4"},{"second",".mp4"},{"third","raw"}};
    Session s(f);
    const auto r=s.device();
    const auto rejected=s.list(r).size();
    f.batches=0;
    f.names={{"target","clip.MP4"},{"second","scan.raw"},{"third","frame.png"}};
    f.durations={{"target",0},{"second",1250}};
    const auto rows=s.list(r);
    require(rows.size()==3 && rows[0].type==EntryType::Video && rows[1].type==EntryType::Image &&
            rows[2].type==EntryType::Image,"ordinary extension-based video and image detection");
    std::printf("extensionless false positives=%lld, zero duration state=%d\n",
                static_cast<long long>(rejected),int(rows[0].media.seconds.state));
    require(!rejected,"extension tokens and a leading-dot file are not media");
    require(rows[0].media.seconds.state==FieldState::Pending && rows[2].media.seconds.state==FieldState::Pending,
            "zero and missing WPD duration are both unknown");
    require(rows[1].media.seconds.state==FieldState::Known && rows[1].media.seconds.value==1.25,
            "positive WPD duration is converted from milliseconds");

    // R6-09 (Part 2): WPD_CONTENT_TYPE_VIDEO must not admit non-whitelisted extensions (.lrv/.hevc/.mxf)
    // or override image extensions (.jpg/.gif), and WPD_CONTENT_TYPE_IMAGE must not admit unknown extensions.
    f.genericContent=false;
    f.imageContent=false;
    f.batches=0;
    f.names={{"target","clip.lrv"},{"second","raw.hevc"},{"third","motion.jpg"}};
    const auto videoTagged=s.list(r);
    require(videoTagged.size()==1 && videoTagged.front().id=="third" && videoTagged.front().type==EntryType::Image,
            "WPD_CONTENT_TYPE_VIDEO rejects .lrv/.hevc and classifies motion.jpg as Image");
    f.batches=0;
    f.names={{"target",".mp4"},{"second",".jpg"},{"third","clip.mxf"}};
    require(s.list(r).isEmpty(),"leading-dot files and .mxf rejected even under WPD_CONTENT_TYPE_VIDEO");
    f.imageContent=true;
    f.batches=0;
    f.names={{"target","cache.tmp"},{"second","clip.mp4"},{"third","photo.webp"}};
    const auto imageTagged=s.list(r);
    require(imageTagged.size()==2 && imageTagged[0].id=="second" && imageTagged[0].type==EntryType::Video &&
            imageTagged[1].id=="third" && imageTagged[1].type==EntryType::Image,
            "WPD_CONTENT_TYPE_IMAGE rejects .tmp and classifies by whitelisted extension");
}
void cancelApartment() {
    Fixture f;
    Session s(f);
    const auto r=s.device();
    require(s.list(r).size()==3 && !f.cancels,"ordinary read needs no Cancel");
    require(!f.badComCalls,"read guard must not release a COM device outside its apartment when no cancellation occurs");
}
void reconnect() {
    for (const auto error:{HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED),HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE),
                          RPC_E_DISCONNECTED,E_ACCESSDENIED}) {
        for (const bool property:{false,true}) {
            Fixture f;
            f.errorInProperty=property;
            f.oldHandleError=error;
            Session s(f);
            const auto first=s.device();
            require(s.device()==first && f.readOpens==1,"healthy same-path session stays cached");
            ++f.generation; // Manager still enumerates the same path and PnP identity.
            if (error==E_ACCESSDENIED) {
                const auto inv=s.driver->probeInventory(s.ticket);
                require(inv.devices.isEmpty() && inv.problems.inaccessible==1 && f.readOpens==1 && f.oldHandleCloses==1 && !f.writeOpens,
                        "cached permission failure is not swallowed; drops locked/inaccessible handle");
                const auto recovered=s.device();
                require(recovered.key==first.key && recovered.sessionId!=first.sessionId && f.readOpens==2 && !f.writeOpens,
                        "subsequent probe opens a fresh session once device becomes accessible again");
            } else {
                const auto next=s.device();
                require(next.key==first.key && !f.writeOpens,"connection identity stays stable and read-only");
                require(next.sessionId!=first.sessionId && f.readOpens==2 && f.oldHandleCloses==1,
                        "same-path disconnect closes old handle and opens a fresh session immediately");
                rejects(Code::Disconnected,[&]{s.driver->rebind({first,s.snapshot()},s.ticket);});
                s.driver->checkPreview(next,s.list(next).front(),s.ticket);
            }
            require(f.healthProbes==2,"exactly one lightweight property probe per cached inventory");
        }
    }
}
void cancelRead(const QString &op,bool responds) {
    Fixture f;
    fixture=&f;
    const auto clearFixture=qScopeGuard([]{fixture=nullptr;});
    QTemporaryDir local;
    require(local.isValid(),"isolated staging directory");
    Library lib;
    const auto releaseDriver=qScopeGuard([&] {
        f.release.release();
        QElapsedTimer clock;
        clock.start();
        while (!lib.scanAvailable() && clock.elapsed()<2000) QThread::msleep(2);
    });
    lib.refreshDevices();
    require(until([&]{return lib.devices().size()==1;}),"initial fake WPD inventory");
    const auto old=lib.devices().front();
    const auto scope=lib.select(old);
    QVector<Entry> listed;
    lib.scanFolder(scope,{"internal","storage-puid","internal","storage-puid"},[&](Status s,QVector<Entry> rows) {
        if (s.ok()) listed=std::move(rows);
    });
    require(until([&]{return listed.size()==3;}),"fake rows available for bound reads");
    const auto row=listed.front();
    auto snapshot=row.view;
    snapshot.object.nativePuid=QByteArray(16,'p');
    std::optional<Status> result,waiting;
    int callbacks=0, lost=0;
    bool dataPublished=false;
    QObject::connect(&lib,&Library::scanSessionLost,&lib,[&](const QString &detail) {
        if (detail.contains(QStringLiteral("重新连接"))) ++lost;
    });
    const auto done=[&](Status s){++callbacks; result=std::move(s);};
    f.responds=responds;
    f.allowThumbnail=op=="thumbnail";
    f.blockProperties=op!="stream" && op!="thumbnail";
    f.blockStream=op=="stream" || op=="thumbnail";
    const auto output=local.filePath("partial.mp4");
    Ticket ticket;
    if (op=="identify") {
        ticket=lib.identifyForExport(scope,{row},MediaKind::Video,[&](Status s,MtpSelection selected,auto rejected) {
            dataPublished=!selected.files.isEmpty() || !rejected.isEmpty();
            done(s);
        });
    } else if (op=="rebind") ticket=lib.rebind({old,snapshot},done);
    else if (op=="preview") ticket=lib.checkPreview(scope,row,done);
    else if (op=="locate") {
        ticket=lib.locateEdited(scope,snapshot,[&](Status s,Entry located){dataPublished=!located.id.isEmpty(); done(s);});
    } else if (op=="thumbnail") {
        ticket=lib.thumbnail(scope,row,[&](Status s,QByteArray bytes){dataPublished=!bytes.isEmpty(); done(s);});
    } else {
        ticket=lib.preview(scope,row,output,{},done);
    }
    require(until([&]{return f.blocked.load();}),"read entered the synthetic blocking WPD call");
    QElapsedTimer latency; latency.start();
    Library::cancel(ticket);
    lib.refreshDevices([&](Status s){waiting=s;});
    require(until([&]{return result && waiting;},4500),"read cancellation releases callbacks within the watchdog budget");
    const auto msec=latency.elapsed();
    require(f.cancels>0 && !f.badComCalls && callbacks==1 && !dataPublished,"native Cancel in MTA and no cancelled data");
    if (responds) {
        require(result->code==Code::Cancelled && waiting->ok() && lib.live(scope) && !lost &&
                (op!="stream" || !QFileInfo::exists(output)),"responsive read preserves device and cleans cancelled staging");
    } else {
        require(result->code==Code::ScanStalled && waiting->code==Code::Disconnected && !lib.live(scope) &&
                lib.scanAvailable() && lost==1,"unresponsive read retires old session without permanent scan deadlock");
        bool newInventory=false;
        lib.refreshDevices([&](Status s){newInventory=s.ok();});
        require(until([&]{return newInventory && lib.devices().size()==1;}),"inventory can find the replacement session");
        const auto next=lib.devices().front();
        require(next.key==old.key && next!=old,"replacement session must invalidate old session references");
        f.blockProperties=false;
        f.blockStream=false;
        bool rebound=false;
        lib.rebind({next,snapshot},[&](Status s){rebound=s.ok();});
        require(until([&]{return rebound;}) && callbacks==1 && !dataPublished,
                "fresh reads succeed immediately on replacement worker while old worker unwinds");
        f.release.release();
        require(until([&]{return op!="stream" || !QFileInfo::exists(output);}),
                "partial staged file is cleaned after blocked read has unwound");
    }
    std::printf("%s responsive=%d: %lld ms, native Cancel=%d, retired=%d\n",
                qPrintable(op),responds,msec,f.cancels.load(),lost);
}
void readCancellation() {
    bool passed=true;
    for (const QString op:{"identify","rebind","stream","preview","locate","thumbnail"}) {
        for (const bool responds:{true,false}) {
            if (!responds && (op=="preview" || op=="locate")) continue;
            try { cancelRead(op,responds); }
            catch (const std::exception &e) {
                std::fprintf(stderr,"%s responsive=%d: %s\n",qPrintable(op),responds,e.what());
                passed=false;
            }
        }
    }
    require(passed,"one or more read cancellation cases failed");
}
void connectVisibleIsolation() {
    // B04: NativeEdit::observe()/streamVisible() resolve directly by WPD PUID (ignoring sibling faults),
    // and NativeEdit::write() returns true on normal write with 0 per-64 KiB readbacks.
    {
        Fixture f;
        f.allowEditCommands=true;
        f.crossFormat=true;
        f.liveBytes=payload;
        f.objectErrors.insert("second",HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));
        f.objectErrors.insert("third",E_ACCESSDENIED);
        Session s(f);
        const auto dev=s.device();
        const auto snap=s.snapshot();
        auto edit=s.driver->openEdit({dev,snap},s.ticket);
        edit->begin();
        const QByteArray replacement("0123456789abc");
        const int readsBefore=f.reads;
        require(edit->write(0,replacement),"B04: NativeEdit::write() returns true on normal write");
        require(f.editWrites==1 && f.reads==readsBefore,"B04: NativeEdit::write() triggers 0 per-64 KiB readbacks");
        edit->end();
        const auto observed=edit->observe();
        require(observed==snap,"direct WPD PUID observe succeeds when unrelated siblings throw NotFound/Permission");
        QByteArray streamed;
        edit->streamVisible([&](const QByteArray &chunk){ streamed+=chunk; });
        require(streamed==replacement,"streamVisible reads written target directly via WPD PUID");
    }
}

void s06WpdTransactions() {
    QTemporaryDir temp;
    require(temp.isValid(),"S06 WPD temp dir");
    const auto writeLocal=[&](const QString &name,const QByteArray &bytes) {
        const auto p=temp.filePath(name);
        QFile f(p);
        require(f.open(QIODevice::WriteOnly|QIODevice::Truncate) && f.write(bytes)==bytes.size(),"write local file");
        return p;
    };
    const auto lockLocal=[&](const QString &path) {
        media::Cancel never{false};
        const auto obs=queue::observe(path,never);
        require(obs.stamp.valid(),"observe local file");
        auto vf=queue::VerifiedFile::open(path,obs.stamp,never);
        require(bool(vf),"lock local file");
        return vf;
    };

    // === 1. Window 5B: WPD S_FALSE + VT_ERROR optional vs required vs disconnect/cancel ===
    {
        // Optional properties returning S_FALSE + VT_ERROR(E_NOTIMPL) do not drop a valid object.
        Fixture f;
        f.propErrors.insert("target",{
            {WPD_OBJECT_NAME,E_NOTIMPL},
            {WPD_OBJECT_DATE_MODIFIED,E_NOTIMPL},
            {WPD_OBJECT_ISHIDDEN,E_NOTIMPL},
            {WPD_OBJECT_ISSYSTEM,E_NOTIMPL},
            {WPD_MEDIA_DURATION,E_NOTIMPL},
            {WPD_MEDIA_WIDTH,E_NOTIMPL},
            {WPD_MEDIA_HEIGHT,E_NOTIMPL},
        });
        Session s(f);
        const auto dev=s.device();
        QVector<Entry> rows;
        const auto st=s.driver->scanFolder(dev,{"internal","storage-puid","internal","storage-puid"},s.ticket,rows);
        require(st.ok() && rows.size()==3 && rows.front().id=="target" && rows.front().view.modified.isEmpty(),
                "W5B optional VT_ERROR properties keep valid file accessible");
    }
    for (const auto &reqKey : {WPD_OBJECT_SIZE,WPD_OBJECT_FORMAT,WPD_OBJECT_ORIGINAL_FILE_NAME,
                               WPD_OBJECT_PERSISTENT_UNIQUE_ID,WPD_OBJECT_PARENT_ID,WPD_OBJECT_CONTENT_TYPE}) {
        Fixture f;
        f.propErrors.insert("second",{{reqKey,E_ACCESSDENIED}});
        Session s(f);
        const auto dev=s.device();
        QVector<Entry> rows;
        const auto st=s.driver->scanFolder(dev,{"internal","storage-puid","internal","storage-puid"},s.ticket,rows);
        require(st.code==Code::Partial && rows.size()==2,
                "W5B required property VT_ERROR(E_ACCESSDENIED) rejects object and reports Partial");
    }
    for (const auto errHr : {HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED),HRESULT_FROM_WIN32(ERROR_CANCELLED)}) {
        Fixture f;
        f.propErrors.insert("second",{{WPD_OBJECT_DATE_MODIFIED,errHr}});
        Session s(f);
        const auto dev=s.device();
        QVector<Entry> rows;
        rejects(errHr==HRESULT_FROM_WIN32(ERROR_CANCELLED) ? Code::Cancelled : Code::Disconnected,[&] {
            s.driver->scanFolder(dev,{"internal","storage-puid","internal","storage-puid"},s.ticket,rows);
        });
    }
    {
        // During createCopy collision scan, a sibling's required-property VT_ERROR MUST block creation before beforeCreate!
        Fixture f;
        f.inSubfolder=true; f.crossFormat=true;
        f.enumBatchMulti=true; f.enableWpdBulk=true;
        f.storageCapacity=1024*1024; f.storageFree=512*1024;
        f.propErrors.insert("second",{{WPD_OBJECT_ORIGINAL_FILE_NAME,E_ACCESSDENIED}});
        Session s(f);
        const auto dev=s.device();
        const auto cand=lockLocal(writeLocal("w5b-cand.mp4","12345"));
        MtpSnapshot srcSnap{{"storage-puid","dcim-puid","file-puid",QByteArray(16,'p'),QByteArray(16,'d')},
                            "target.mp4","original",s.snapshot().format,quint64(payload.size())};
        bool beforeCalled=false;
        const auto created=s.driver->createCopy({dev,srcSnap},"target_copy.mp4",*cand,s.ticket,[&]{ beforeCalled=true; return true; });
        require(beforeCalled && created.originalName=="target_copy.mp4" && f.createOpens==1 && f.wpdBulkStarts>0,
                "Bug #7 createCopy uses bulk enumeration and ignores unrelated broken sibling property error");
    }
    {
        // F6-P1-C1: childNames() fallback resets broken bulk interface so subsequent EnumObjects batch skips bulk.
        Fixture f;
        f.inSubfolder=true; f.crossFormat=true;
        f.enumBatchMulti=true; f.enableWpdBulk=true;
        f.wpdBulkStartError=E_NOTIMPL;
        f.storageCapacity=1024*1024; f.storageFree=512*1024;
        QStringList kids{"target"};
        for (int i=0;i<260;++i) kids << QStringLiteral("sib-%1").arg(i);
        f.customChildren={{"internal",{"dcim"}},{"dcim",kids}};
        Session s(f);
        const auto dev=s.device();
        const auto cand=lockLocal(writeLocal("f6-bulk-reset.mp4","12345"));
        MtpSnapshot srcSnap{{"storage-puid","dcim-puid","file-puid",QByteArray(16,'p'),QByteArray(16,'d')},
                            "target.mp4","original",s.snapshot().format,quint64(payload.size())};
        f.wpdBulkQueueCalls=0;
        f.batches=0;
        const auto c1=s.driver->createCopy({dev,srcSnap},"target_copy1.mp4",*cand,s.ticket,[]{ return true; });
        require(c1.originalName=="target_copy1.mp4" && f.batches>=2 && f.wpdBulkQueueCalls==1,
                "F6-P1-C1: childNames() fallback called bulk.Reset() so second 256-item batch skipped bulk");
    }
    std::printf("S06 W5B PASS: WPD S_FALSE/VT_ERROR optional vs required vs disconnect/cancel.\n");

    // === 2. Window 5C: New-device stores() enumeration cancellation (responsive + unresponsive quarantine) ===
    for (const bool responds : {true,false}) {
        Fixture f;
        f.blockStores=true;
        f.responds=responds;
        fixture=&f;
        const auto clearF=qScopeGuard([]{ fixture=nullptr; });
        Library lib(nullptr,makeWpdDriver);
        std::optional<Status> status;
        int invLost=0;
        QObject::connect(&lib,&Library::inventorySessionLost,&lib,[&]{ ++invLost; });
        const auto ticket=lib.refreshDevices([&](Status s){ status=std::move(s); });
        require(until([&]{ return f.blocked.load(); },2000),"W5C new-device stores() entered blocking call");
        Library::cancel(ticket);
        require(until([&]{ return status.has_value(); },4500),"W5C stores() cancel settled within budget");
        require(f.cancels>0 && !f.badComCalls && lib.devices().isEmpty(),
                "W5C MTA Cancel issued, no COM apartment violations, cancelled device excluded");
        if (responds) {
            require(status->code==Code::Cancelled && !invLost,"W5C responsive stores() cancel returns Code::Cancelled");
        } else {
            require(status->code==Code::ScanStalled && invLost==1,
                    "W5C unresponsive stores() cancel quarantines worker and emits inventorySessionLost");
            f.blockStores=false;
            f.release.release();
            until([]{ return false; },80);
            require(lib.devices().isEmpty(),"W5C late unblocked stores() result did NOT pollute devices()");
            std::optional<Status> fresh;
            lib.refreshDevices([&](Status s){ fresh=std::move(s); });
            require(until([&]{ return fresh.has_value(); },2000) && fresh->ok() && lib.devices().size()==1,
                    "W5C fresh inventory succeeds after late stores() unwound");
        }
    }
    std::printf("S06 W5C PASS: new-device stores() cancellation (responsive + unresponsive quarantine).\n");

    // === 3. Window 5D: Legacy v1 uppercase .JPG/.JPEG/.PNG in WpdDriver::createCopy & TransactionWriter::copyIssue ===
    {
        Fixture f;
        f.inSubfolder=true; f.crossFormat=true;
        f.enumBatchMulti=true; f.enableWpdBulk=true;
        f.storageCapacity=1024*1024; f.storageFree=512*1024;
        fixture=&f;
        const auto clearF=qScopeGuard([]{ fixture=nullptr; });
        Library lib(nullptr,makeWpdDriver);
        std::optional<Status> inv;
        lib.refreshDevices([&](Status s){ inv=std::move(s); });
        require(until([&]{ return inv.has_value(); }) && inv->ok() && lib.devices().size()==1,"W5D device online");
        const auto dev=lib.devices().front();
        const MtpSnapshot srcSnap{{"storage-puid","dcim-puid","file-puid",QByteArray(16,'p'),QByteArray(16,'d')},
                                  "target.mp4","original",
                                  QUuid(WPD_OBJECT_FORMAT_MP4.Data1,WPD_OBJECT_FORMAT_MP4.Data2,WPD_OBJECT_FORMAT_MP4.Data3,
                                        WPD_OBJECT_FORMAT_MP4.Data4[0],WPD_OBJECT_FORMAT_MP4.Data4[1],WPD_OBJECT_FORMAT_MP4.Data4[2],
                                        WPD_OBJECT_FORMAT_MP4.Data4[3],WPD_OBJECT_FORMAT_MP4.Data4[4],WPD_OBJECT_FORMAT_MP4.Data4[5],
                                        WPD_OBJECT_FORMAT_MP4.Data4[6],WPD_OBJECT_FORMAT_MP4.Data4[7]).toString().toUpper(),
                                  quint64(payload.size())};
        TransactionWriter writer(lib,true);
        for (const QString &okExt : {QStringLiteral(".JPG"),QStringLiteral(".JPEG"),QStringLiteral(".PNG"),
                                     QStringLiteral(".WEBP"),QStringLiteral(".MP4"),QStringLiteral(".WebP"),
                                     QStringLiteral(".jpg"),QStringLiteral(".jpeg"),QStringLiteral(".png"),
                                     QStringLiteral(".webp"),QStringLiteral(".mp4")})
            require(writer.copyIssue({dev,srcSnap},okExt).isEmpty(),
                    qPrintable("W5D copyIssue accepts "+okExt));
        for (const QString &badExt : {QStringLiteral(".TIFF"),QStringLiteral(".tiff"),QStringLiteral(".heic")})
            require(!writer.copyIssue({dev,srcSnap},badExt).isEmpty(),
                    qPrintable("W5D copyIssue rejects "+badExt));
    }
    {
        Fixture f;
        f.inSubfolder=true; f.crossFormat=true;
        f.enumBatchMulti=true; f.enableWpdBulk=true;
        f.storageCapacity=1024*1024; f.storageFree=512*1024;
        Session s(f);
        const auto dev=s.device();
        const MtpSnapshot srcSnap{{"storage-puid","dcim-puid","file-puid",QByteArray(16,'p'),QByteArray(16,'d')},
                                  "target.mp4","original",s.snapshot().format,quint64(payload.size())};
        const auto cand=lockLocal(writeLocal("w5d-img.bin","IMG-DATA"));
        const struct { const char *name; GUID expectedFmt; } cases[] = {
            {"UPPER_A.JPG",WPD_OBJECT_FORMAT_EXIF},
            {"UPPER_B.JPEG",WPD_OBJECT_FORMAT_EXIF},
            {"UPPER_C.PNG",WPD_OBJECT_FORMAT_PNG},
        };
        for (const auto &c : cases) {
            const auto created=s.driver->createCopy({dev,srcSnap},c.name,*cand,s.ticket);
            require(created.originalName==c.name && IsEqualGUID(f.lastCreateFormat,c.expectedFmt) &&
                    IsEqualGUID(f.lastCreateContentType,WPD_CONTENT_TYPE_IMAGE),
                    "W5D WpdDriver::createCopy assigns exact WPD image format for uppercase extension");
        }
        // Case-insensitive collision against UPPER_A.JPG rejects BEFORE beforeCreate!
        const int opensBefore=f.createOpens;
        bool beforeCalled=false;
        rejects(Code::Identity,[&] {
            s.driver->createCopy({dev,srcSnap},"upper_a.jpg",*cand,s.ticket,[&]{ beforeCalled=true; return true; });
        });
        require(!beforeCalled && f.createOpens==opensBefore,
                "W5D case-insensitive collision rejects before beforeCreate and CreateObject");
    }
    std::printf("S06 W5D PASS: legacy v1 uppercase .JPG/.JPEG/.PNG format/permit/collision without widening whitelist.\n");

    // === 4. Window 3 (P1-4): NativeEdit BeginEditObject/EndEditObject pairing across all fault paths ===
    {
        const QByteArray origBytes("0123456789ABCDEF0123456789ABCDEF");
        const QByteArray candBytes("COMPACT-MP4-DATA");
        const auto origFile=writeLocal("w3-orig.mp4",origBytes);
        const auto candFile=writeLocal("w3-cand.mp4",candBytes);

        // 4a. Aborted NativeEdit refuses observe() with Code::Identity.
        {
            Fixture f;
            f.allowEditCommands=true; f.crossFormat=true;
            f.liveBytes=origBytes;
            f.storageCapacity=1024*1024; f.storageFree=512*1024;
            Session s(f);
            const auto dev=s.device();
            auto snap=s.snapshot(); snap.bytes=quint64(origBytes.size());
            auto edit=s.driver->openEdit({dev,snap},s.ticket);
            edit->begin();
            require(f.editBegins==1 && f.editEnds==0 && f.editSessionOpen,"W3 begin opened edit session");
            edit->abort();
            require(f.editEnds==1 && !f.editSessionOpen,"W3 abort paired EndEditObject");
            rejects(Code::Identity,[&]{ edit->observe(); });
        }

        const auto runEditCase=[&](const char *label,const std::function<void(Fixture &,const Ticket &)> &configure,
                                   queue::MtpWriteStatus expectedStatus,bool retryCleanly,bool expectNoRemoteMutation=false,
                                   bool recovery=false) {
            Fixture f;
            f.allowEditCommands=true; f.crossFormat=true;
            f.nativeFormat=0xb982;
            f.liveBytes=origBytes;
            f.storageCapacity=1024*1024; f.storageFree=512*1024;
            fixture=&f;
            const auto clearF=qScopeGuard([]{ fixture=nullptr; });
            Library lib(nullptr,makeWpdDriver);
            std::optional<Status> inv;
            lib.refreshDevices([&](Status s){ inv=std::move(s); });
            require(until([&]{ return inv.has_value(); }) && inv->ok() && lib.devices().size()==1,label);
            const auto dev=lib.devices().front();
            const MtpSnapshot snap{{"storage-puid","storage-puid","file-puid",QByteArray(16,'p')},
                                   "target.mp4","original",
                                   QStringLiteral("{B9820000-AE6C-4804-98BA-C57B46965FE7}"),
                                   quint64(origBytes.size())};
            TransactionWriter writer(lib,true);
            const auto makeReq=[&](bool rec) {
                auto lo=lockLocal(origFile), lc=lockLocal(candFile);
                queue::MtpWriteRequest req;
                req.jobId=queue::freshId(); req.attempt=queue::freshId();
                req.originalPath=origFile; req.candidatePath=candFile;
                req.origin={dev,snap};
                req.original=lo->stamp(); req.candidate=lc->stamp();
                req.lockedOriginal=lo; req.lockedCandidate=lc;
                req.recovery=rec;
                return req;
            };
            Ticket cancelTarget=std::make_shared<std::atomic_bool>(false);
            configure(f,cancelTarget);
            std::optional<queue::MtpWriteResult> first;
            std::optional<queue::MtpCheckpoint> savedCp;
            writer.run(makeReq(recovery),
                       [&](const queue::MtpCheckpoint &cp){ savedCp=cp; return true; },
                       [&](queue::MtpWriteResult r){ first=std::move(r); },
                       {});
            require(until([&]{ return first.has_value(); },5000),label);
            require(first->status==expectedStatus,
                    qPrintable(QString("%1: unexpected status %2 (%3)").arg(label).arg(int(first->status)).arg(first->detail)));
            require(first->noRemoteMutation==expectNoRemoteMutation,
                    qPrintable(QString("%1: noRemoteMutation mismatch").arg(label)));
            require(f.editBegins==f.editEnds && !f.editSessionOpen,
                    qPrintable(QString("%1: Begin(%2)/End(%3) unpaired or session leaked!")
                               .arg(label).arg(f.editBegins).arg(f.editEnds)));
            if (retryCleanly) {
                f.editWriteFailAt=0; f.editWriteDisconnect=false; f.editWriteCancelTicket.reset();
                f.editTruncateFail=false; f.editTruncateDisconnect=false; f.endError=0x2001;
                f.writeOpenError=S_OK; f.storageFree=512*1024;
                auto activeDev=dev;
                if (!lib.current(activeDev)) {
                    std::optional<Status> reInv;
                    lib.refreshDevices([&](Status s){ reInv=std::move(s); });
                    require(until([&]{ return reInv.has_value(); },5000) && reInv->ok() && lib.devices().size()==1,label);
                    activeDev=lib.devices().front();
                }
                std::optional<queue::MtpWriteResult> second;
                auto req2=makeReq(true);
                req2.origin.device=activeDev;
                req2.checkpoint=savedCp;
                writer.run(std::move(req2),
                           [&](const queue::MtpCheckpoint &cp){ savedCp=cp; return true; },
                           [&](queue::MtpWriteResult r){ second=std::move(r); },
                           {});
                require(until([&]{ return second.has_value(); },5000) &&
                        second->status==queue::MtpWriteStatus::Verified &&
                        f.editBegins==f.editEnds && !f.editSessionOpen && f.liveBytes==candBytes,
                        qPrintable(QString("%1: same-session recovery retry failed: %2")
                                   .arg(label,second ? second->detail : QString("timeout"))));
            }
        };

        runEditCase("W3 normal edit",[](Fixture &,const Ticket &){},queue::MtpWriteStatus::Verified,false);
        runEditCase("W3 write error 0x2002",[](Fixture &f,const Ticket &){ f.editWriteFailAt=1; f.editWriteMtpResponse=0x2002; },
                    queue::MtpWriteStatus::Attention,true);
        runEditCase("W3 truncate error 0x2002",[](Fixture &f,const Ticket &){ f.editTruncateFail=true; },
                    queue::MtpWriteStatus::Attention,true);
        runEditCase("W3 cancel mid-write",[](Fixture &f,const Ticket &t){ f.editWriteFailAt=1; f.editWriteCancelTicket=t; },
                    queue::MtpWriteStatus::Paused,true);
        runEditCase("W3 disconnect mid-write (end also fails 0x2003)",
                    [](Fixture &f,const Ticket &){ f.editWriteFailAt=1; f.editWriteDisconnect=true; f.endError=0x2003; },
                    queue::MtpWriteStatus::Paused,true);
        runEditCase("W3 fresh pre-begin E_ACCESSDENIED",
                    [](Fixture &f,const Ticket &){ f.writeOpenError=E_ACCESSDENIED; },
                    queue::MtpWriteStatus::Attention,false,true,false);
        runEditCase("W3 fresh pre-begin invalid storage freeBytes",
                    [](Fixture &f,const Ticket &){ f.storageFree=f.storageCapacity+1; },
                    queue::MtpWriteStatus::Attention,false,true,false);
        runEditCase("W3 legacy recovery pre-begin E_ACCESSDENIED never sets noRemoteMutation",
                    [](Fixture &f,const Ticket &){ f.writeOpenError=E_ACCESSDENIED; },
                    queue::MtpWriteStatus::Attention,false,false,true);
        // H2 P0-18 + P0-19: Partial write loop (5 bytes/call) + stale raw-passthrough write-View cache after EndEditObject!
        runEditCase("H2 P0-18/P0-19 partial write loop + fresh visible View after EndEditObject",
                    [&](Fixture &f,const Ticket &){ f.editWriteChunkLimit=5; f.staleWriteViewSize=quint64(origBytes.size()); },
                    queue::MtpWriteStatus::Verified,false);
    }
    // H2 P1-3, P1-8, P1-9, P1-13: createCopy 3-key sibling check + VT_DATE preservation; probeInventory Code::Io; probeInPlaceEdit fail-closed.
    {
        // P1-3 + P1-13: sibling "second" has broken WPD_OBJECT_SIZE (E_FAIL) yet createCopy succeeds using 3-key check & writes VT_DATE!
        Fixture f;
        f.inSubfolder=true; f.crossFormat=true;
        f.enumBatchMulti=true; f.enableWpdBulk=true;
        f.storageCapacity=1024*1024; f.storageFree=512*1024;
        f.propErrors.insert("second",{{WPD_OBJECT_SIZE,E_FAIL},{WPD_OBJECT_FORMAT,E_FAIL}});
        Session s(f);
        const auto dev=s.device();
        MtpSnapshot srcSnap{{"storage-puid","dcim-puid","file-puid",QByteArray(16,'p'),QByteArray(16,'d')},
                            "target.mp4","date:36892",s.snapshot().format,quint64(payload.size())};
        const auto cand=lockLocal(writeLocal("h2-copy-date.bin","COPY-DATE-DATA"));
        const auto created=s.driver->createCopy({dev,srcSnap},"copy_date.webp",*cand,s.ticket);
        require(created.originalName=="copy_date.webp" && f.lastCreateModifiedDate.has_value() && *f.lastCreateModifiedDate==36892.0,
                "H2 P1-3/P1-13 createCopy tolerates sibling missing SIZE/FORMAT and writes WPD_OBJECT_DATE_MODIFIED");

        // P1-8: probeInventory() does not swallow Code::Io on cached handle health probe.
        ++f.generation;
        f.oldHandleError=E_FAIL;
        f.errorInProperty=true;
        const auto invIo=s.driver->probeInventory(s.ticket);
        require(invIo.devices.isEmpty() && invIo.problems.unavailable==1,
                "H2 P1-8 probeInventory does not swallow Code::Io as Ready");

        // P1-9: probeInPlaceEdit fails closed on Code::Io and Code::Permission.
        for (const auto err : {E_FAIL, E_ACCESSDENIED}) {
            Fixture f2; f2.descError=err;
            Session s2(f2);
            const auto inv=s2.driver->probeInventory(s2.ticket);
            require(inv.devices.size()==1 && inv.noInPlaceEditSessions.contains(inv.devices.front().sessionId),
                    "H2 P1-9 probeInPlaceEdit fails closed on Io/Permission");
        }
    }
    std::printf("S06 W3 PASS: NativeEdit Begin/End paired + H2 P0-18/P0-19/P1-3/P1-8/P1-9/P1-13 verified.\n");

    // === 5. Window 4: NEW MTP new-copy committed without saved ID/receipt + full Queue/SQLite recovery ===
    {
        class NullAdbSource final : public queue::Source {
        public:
            bool current(const DeviceRef &) const override { return false; }
            void pull(const queue::Job &,const QString &,Done cb) override { cb({"unused"}); }
            void stop() override {}
        } nullAdb;

        const QByteArray origBytes("ORIGINAL-VIDEO-BYTES-1234567890");
        const QByteArray candBytes("NEW-COPY-BYTES");
        const media::Tools tools{temp.path(),temp.path(),{},{},{},temp.path()};
        const auto runW4=[&](const QString &tag,const std::function<void(Fixture &,Library &,TransactionWriter &,
                                                                        const MtpDeviceRef &,const MtpSnapshot &)> &body) {
            Fixture f;
            f.inSubfolder=true; f.crossFormat=true;
            f.nativeFormat=0xb982;
            f.liveBytes=origBytes;
            f.storageCapacity=1024*1024; f.storageFree=512*1024;
            fixture=&f;
            const auto clearF=qScopeGuard([]{ fixture=nullptr; });
            Library lib(nullptr,makeWpdDriver);
            std::optional<Status> inv;
            lib.refreshDevices([&](Status s){ inv=std::move(s); });
            require(until([&]{ return inv.has_value(); }) && inv->ok() && lib.devices().size()==1,qPrintable(tag+" inventory"));
            const auto dev=lib.devices().front();
            const MtpSnapshot snap{{"storage-puid","dcim-puid","file-puid",QByteArray(16,'p'),QByteArray(16,'d')},
                                   "target.mp4","original",
                                   QStringLiteral("{B9820000-AE6C-4804-98BA-C57B46965FE7}"),
                                   quint64(origBytes.size())};
            TransactionWriter writer(lib,true);
            body(f,lib,writer,dev,snap);
        };
        const auto seedCopyJob=[&](const QString &dbDir,const MtpDeviceRef &dev,const MtpSnapshot &snap,const QString &newName) {
            queue::Job j;
            j.id=queue::freshId(); j.attempt=queue::freshId(); j.runs=1;
            j.kind=MediaKind::Video;
            j.mtp=MtpOrigin{dev,snap};
            j.mode=queue::OutputMode::PhoneCopy; j.writePhase=0; j.state=queue::State::Paused;
            j.phoneTarget=queue::PhoneTarget{newName,"",{},{}};
            const auto origP=queue::inputPath(dbDir,j), assetP=queue::assetPath(dbDir,j);
            require(QDir().mkpath(QFileInfo(assetP).absolutePath()),"W4 attempt dir");
            { QFile a(origP); require(a.open(QIODevice::WriteOnly|QIODevice::Truncate) && a.write(origBytes)==origBytes.size(),"W4 orig"); }
            { QFile b(assetP); require(b.open(QIODevice::WriteOnly|QIODevice::Truncate) && b.write(candBytes)==candBytes.size(),"W4 asset"); }
            media::Cancel nc{false};
            j.original=queue::observe(origP,nc).stamp;
            j.backup=j.original;
            j.asset=queue::observe(assetP,nc).stamp;
            j.report=QJsonObject{{"mediaValid",true},{"savingPassed",true},{"fullValidationPassed",true},
                                 {"needsReview",false},{"outputBytes",j.asset.bytes}};
            queue::Store st(dbDir);
            require(st.open() && st.write({j}),qPrintable("W4 seed copy job: "+st.error));
            return j;
        };
        const auto getRow=[](const queue::Queue &q,const QString &id) {
            for (const auto &j:q.jobs()) if (j.id==id) return j;
            throw std::runtime_error("W4 missing row");
        };

        // 5a. Preflight collision BEFORE CreateObjectWithPropertiesAndData -> writePhase=0, cancel/saveInstead work!
        runW4("W4a-preflight-collision",[&](Fixture &f,Library &lib,TransactionWriter &writer,const MtpDeviceRef &dev,const MtpSnapshot &snap) {
            const auto db=temp.filePath("w4a-db");
            const auto j=seedCopyJob(db,dev,snap,"second.mp4"); // collides with existing child "second.mp4"!
            queue::Queue q(db,tools,nullAdb,{},&lib,&writer);
            require(q.selectConnectionMode(ConnectionMode::Mtp) && q.resume().code==queue::ActionCode::Started,"W4a resume");
            require(until([&]{ return !q.busy() && getRow(q,j.id).state==queue::State::Failed; },5000),"W4a settles Failed");
            const auto cur=getRow(q,j.id);
            require(f.createOpens==0 && cur.writePhase==0 && !cur.hasPhoneReceipt() &&
                    q.canCancel(cur) && cur.canSaveInstead(),
                    "W4a preflight collision never calls CreateObject and preserves writePhase=0");
            require(q.cancel(j.id).ok() && getRow(q,j.id).state==queue::State::Cancelled,"W4a cancels cleanly");
        });

        // 5b. Interrupt AFTER CreateObjectWithPropertiesAndData BEFORE Commit() -> Revert called, 0 commits, Paused!
        runW4("W4b-before-commit",[&](Fixture &f,Library &lib,TransactionWriter &writer,const MtpDeviceRef &dev,const MtpSnapshot &snap) {
            f.createWriteError=HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
            const auto db=temp.filePath("w4b-db");
            const auto j=seedCopyJob(db,dev,snap,"copy_before_commit.mp4");
            queue::Queue q(db,tools,nullAdb,{},&lib,&writer);
            require(q.selectConnectionMode(ConnectionMode::Mtp) && q.resume().code==queue::ActionCode::Started,"W4b resume");
            require(until([&]{ return !q.busy() && (getRow(q,j.id).state==queue::State::Paused || getRow(q,j.id).state==queue::State::Failed); },5000),"W4b settles");
            const auto cur=getRow(q,j.id);
            require(f.createOpens==1 && f.createCommits==0 && f.createReverts==1 && f.createdObjects.isEmpty() &&
                    cur.writePhase==1 && cur.phoneTarget->receipt.isEmpty(),
                    "W4b pre-commit failure reverts stream");
            require(q.discardCache(j.id).ok() && getRow(q,j.id).state==queue::State::Cancelled,"W4b discardCache closes cleanly");
        });

        // 5c. Interrupt AFTER Commit() BEFORE record(receipt) -> writePhase=1, no receipt, discardCache closes cleanly!
        runW4("W4c-after-commit-no-receipt",[&](Fixture &f,Library &lib,TransactionWriter &writer,const MtpDeviceRef &dev,const MtpSnapshot &snap) {
            f.createGetIdError=HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
            const auto db=temp.filePath("w4c-db");
            const auto j=seedCopyJob(db,dev,snap,"copy_unreceipted.mp4");
            {
                queue::Queue q(db,tools,nullAdb,{},&lib,&writer);
                require(q.selectConnectionMode(ConnectionMode::Mtp) && q.resume().code==queue::ActionCode::Started,"W4c resume");
                require(until([&]{ return !q.busy() && (getRow(q,j.id).state==queue::State::Paused || getRow(q,j.id).state==queue::State::Failed); },5000),"W4c settles");
                const auto cur=getRow(q,j.id);
                require(f.createCommits==1 && f.createdObjects.size()==1 && f.liveBytes==origBytes &&
                        cur.writePhase==1 && cur.phoneTarget->receipt.isEmpty(),
                        "W4c committed-without-receipt preserves phone file and does not create 2nd copy");
            }
            f.createGetIdError=S_OK;
            {
                queue::Queue q(db,tools,nullAdb,{},&lib,&writer);
                require(q.error().isEmpty(),"W4c reopen clean");
                q.selectConnectionMode(ConnectionMode::Mtp);
                q.resume();
                require(until([&]{ return !q.busy(); },5000),"W4c reopen resume finishes");
                require(f.createCommits==1 && f.createdObjects.size()==1,
                        "W4c reopen + resume never creates a 2nd file");
                require(q.discardCache(j.id).ok() && getRow(q,j.id).state==queue::State::Cancelled,
                        "W4c discardCache closes cleanly");
            }
        });

        // 5d. Interrupt AFTER record(receipt) BEFORE readback -> Receipted, resume verifies without 2nd file!
        runW4("W4d-after-receipt-before-readback",[&](Fixture &f,Library &lib,TransactionWriter &writer,const MtpDeviceRef &dev,const MtpSnapshot &snap) {
            f.failCreatedStreamOnce=true;
            const auto db=temp.filePath("w4d-db");
            const auto j=seedCopyJob(db,dev,snap,"copy_receipted.mp4");
            {
                queue::Queue q(db,tools,nullAdb,{},&lib,&writer);
                require(q.selectConnectionMode(ConnectionMode::Mtp) && q.resume().code==queue::ActionCode::Started,"W4d resume");
                require(until([&]{ return !q.busy() && getRow(q,j.id).state==queue::State::Paused; },5000),"W4d pauses on readback disconnect");
                const auto cur=getRow(q,j.id);
                require(f.createCommits==1 && cur.writePhase==1 && cur.hasPhoneReceipt(),
                        "W4d receipted copy preserves recorded object identity");
            }
            {
                std::optional<Status> reInv;
                lib.refreshDevices([&](Status s){ reInv=std::move(s); });
                require(until([&]{ return reInv.has_value(); },5000) && reInv->ok() && lib.devices().size()==1,
                        "W4d reconnect device before resume");
                queue::Queue q(db,tools,nullAdb,{},&lib,&writer);
                require(q.selectConnectionMode(ConnectionMode::Mtp) && q.resume().code==queue::ActionCode::Started,"W4d resume readback");
                require(until([&]{ return !q.busy() && getRow(q,j.id).state==queue::State::Completed; },5000),"W4d finishes Completed");
                require(f.createCommits==1 && f.createdObjects.size()==1,
                        "W4d recovery verifies recorded object without creating a 2nd file");
            }
        });

    }
    std::printf("S06 W4 PASS: MTP new-copy preflight/pre-commit/post-commit-unreceipted/receipted-readback.\n");

    // === 6. F2 MTP/WPD regression suite (F-P0-09 & F2 P1) ===
    {
        // F-P0-09: winError() disconnect and disk-full / busy mappings + responseStatus(0x200C).
        for (const HRESULT hr : {HRESULT_FROM_WIN32(ERROR_GEN_FAILURE), HRESULT_FROM_WIN32(ERROR_DEVICE_REMOVED),
                                 HRESULT_FROM_WIN32(ERROR_NO_SUCH_DEVICE), HRESULT_FROM_WIN32(ERROR_BAD_UNIT),
                                 HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT), HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED)})
            require(wpd::winError(hr) == Code::Disconnected, "F-P0-09 disconnect HRESULT maps to Disconnected");
        for (const HRESULT hr : {HRESULT_FROM_WIN32(ERROR_BUSY), HRESULT_FROM_WIN32(ERROR_DISK_FULL),
                                 STG_E_MEDIUMFULL, HRESULT(0x8004200CU)})
            require(wpd::winError(hr) == Code::Unavailable, "F-P0-09 busy/full HRESULT maps to Unavailable");
        rejects(Code::Unavailable, [] { wpd::responseStatus(0x200Cu, wpd::Write); });

        // F2 P1: EXIF <-> JFIF JPEG format equivalence.
        const QString exifFmt = QStringLiteral("{38010000-AE6C-4804-98BA-C57B46965FE7}");
        const QString jfifFmt = QStringLiteral("{38080000-AE6C-4804-98BA-C57B46965FE7}");
        require(sameMtpFormat(exifFmt, jfifFmt) && sameMtpFormat(jfifFmt, exifFmt) &&
                !sameMtpFormat(exifFmt, QStringLiteral("{380B0000-AE6C-4804-98BA-C57B46965FE7}")),
                "F2 sameMtpFormat treats EXIF and JFIF as equivalent JPEG formats");

        // F2 P1: setModifiedProperty() UTC->local VT_DATE + mtpModificationTime("date:...") local->UTC round-trip without timezone drift;
        // plus createCopy() partial IStream::Write() loop + Progress callback + streamCopyReadback() MediaScanner mtime drift & fresh-View fallback!
        {
            Fixture f;
            f.inSubfolder=true; f.crossFormat=true;
            f.storageCapacity=1024*1024; f.storageFree=512*1024;
            f.createWriteChunkLimit=5;
            f.failCreatedResolveOnCached=true;
            Session s(f);
            const auto dev=s.device();
            MtpSnapshot srcSnap{{"storage-puid","dcim-puid","file-puid",QByteArray(16,'p'),QByteArray(16,'d')},
                                "target.mp4","2001-01-01T00:00:00Z",s.snapshot().format,quint64(payload.size())};
            const QByteArray copyPayload("F2-PARTIAL-WRITE-AND-READBACK-PAYLOAD-0123456789");
            const auto cand=lockLocal(writeLocal("f2-copy-partial.bin", copyPayload));
            QVector<quint64> progDone;
            const auto created=s.driver->createCopy({dev,srcSnap},"copy_partial.mp4",*cand,s.ticket,{},
                                                    [&](quint64 done,quint64 total) {
                require(total==quint64(copyPayload.size()) && done<=total,"F2 createCopy progress bounds");
                if (!progDone.isEmpty()) require(done>=progDone.back(),"F2 createCopy progress monotonic");
                progDone << done;
            });
            require(created.originalName=="copy_partial.mp4" && created.bytes==quint64(copyPayload.size()) &&
                    !progDone.isEmpty() && progDone.back()==quint64(copyPayload.size()),
                    "F2 createCopy handles partial IStream::Write loop and reports monotonic byte progress");
            require(f.lastCreateModifiedDate.has_value(),"F2 createCopy wrote local VT_DATE");
            const auto rtFileTime=queue::mtpModificationTime(QStringLiteral("date:%1").arg(*f.lastCreateModifiedDate,0,'g',17));
            const auto utcRef=queue::mtpModificationTime(QStringLiteral("2001-01-01T00:00:00Z"));
            require(rtFileTime && utcRef && qAbs(qint64(*rtFileTime)-qint64(*utcRef))<=10000000LL,
                    "F2 UTC->local VT_DATE->UTC FILETIME round-trips with zero timezone drift");

            // MediaScanner alters modified timestamp AND cached View fails PUID resolve -> streamCopyReadback opens fresh View & tolerates mtime drift!
            f.createdModifiedOverride=QStringLiteral("2026-09-09T09:09:09Z");
            const int opensBefore=f.readOpens;
            QByteArray readback;
            s.driver->streamCopyReadback(dev,created,s.ticket,[&](const QByteArray &chunk){ readback+=chunk; });
            require(readback==copyPayload && f.readOpens>opensBefore,
                    "F2 streamCopyReadback tolerates MediaScanner mtime drift and falls back to fresh read-only View");
        }

        // F2 P1: probeInventory() drops cached handle when locked phone exposes 0 stores (noStores).
        {
            Fixture f;
            Session s(f);
            const auto dev=s.device();
            require(dev.state==Connection::Ready,"initial unlocked device Ready");
            f.noStores=true;
            const auto lockedInv=s.driver->probeInventory(s.ticket);
            require(lockedInv.devices.isEmpty() && lockedInv.problems.inaccessible==1,
                    "F2 probeInventory drops cached handle when locked phone hides storage volumes");
        }

        // F2 P1: bindNative() binds unnamed storage uniquely by type + capacity.
        {
            Fixture f;
            f.allowEditCommands=true; f.crossFormat=true; f.nativeFormat=0xb982;
            f.unnamedStorage=true;
            f.storageCapacity=2ULL*1024*1024*1024; f.storageFree=1ULL*1024*1024*1024;
            Session s(f);
            const auto dev=s.device();
            auto snap=s.snapshot();
            snap.format=QStringLiteral("{B9820000-AE6C-4804-98BA-C57B46965FE7}");
            auto edit=s.driver->openEdit({dev,snap},s.ticket);
            require(bool(edit),"F2 bindNative succeeds on unnamed storage matched uniquely by type + capacity");
        }

        // F2 P1: Library::reconnect() falls back to unique usbSerial + model when pnpInstance changes (different USB port).
        {
            Fixture f;
            f.path=QStringLiteral(R"(\\?\usb#vid_1234&pid_5678#portA#{fake})");
            fixture=&f;
            const auto clearF=qScopeGuard([]{ fixture=nullptr; });
            Library lib(nullptr,makeWpdDriver);
            std::optional<Status> inv1;
            lib.refreshDevices([&](Status s){ inv1=std::move(s); });
            require(until([&]{ return inv1.has_value(); }) && inv1->ok() && lib.devices().size()==1,"port A online");
            const auto oldKey=lib.devices().front().key;
            f.path=QStringLiteral(R"(\\?\usb#vid_1234&pid_5678#portB#{fake})");
            std::optional<Status> inv2;
            lib.refreshDevices([&](Status s){ inv2=std::move(s); });
            require(until([&]{ return inv2.has_value(); }) && inv2->ok() && lib.devices().size()==1,"port B online");
            const auto reconnected=lib.reconnect(oldKey);
            require(reconnected.has_value() && reconnected->key.pnpInstance!=oldKey.pnpInstance &&
                    reconnected->key.usbSerial==oldKey.usbSerial && reconnected->key.model==oldKey.model,
                    "F2 Library::reconnect falls back to unique usbSerial+model when pnpInstance changes");
        }
    }
    std::printf("F2 MTP/WPD regression checks PASS.\n");
}

void scanPruningAndBulk() {
    // 1. Directory pruning matches ADB (skips Android/data, Android/obb, Android/sandbox and '.'-prefixed folders,
    //    while keeping Android/media and non-root Android/data), tested on both single-object and bulk paths.
    for (const bool useBulk : {false,true}) {
        Fixture f;
        f.enumBatchMulti=true;
        f.enableWpdBulk=useBulk;
        f.customChildren={
            {"internal",{"android","dot_trash","dcim"}},
            {"android",{"android_data","android_obb","android_sandbox","android_media"}},
            {"android_data",{"data_vid"}},
            {"android_obb",{"obb_vid"}},
            {"android_sandbox",{"sb_vid"}},
            {"android_media",{"wa_dir"}},
            {"wa_dir",{"wa_vid","wa_hidden"}},
            {"wa_hidden",{"status_vid"}},
            {"dot_trash",{"trash_vid"}},
            {"dcim",{"dcim_thumbs","dcim_camera","dcim_android"}},
            {"dcim_thumbs",{"thumb_img"}},
            {"dcim_camera",{"cam_vid"}},
            {"dcim_android",{"dcim_android_data"}},
            {"dcim_android_data",{"nested_vid"}},
        };
        f.customObjects={
            {"android",{"internal","Android",true}},
            {"android_data",{"android","data",true}},
            {"android_obb",{"android","OBB",true}},
            {"android_sandbox",{"android","sandbox",true}},
            {"android_media",{"android","media",true}},
            {"wa_dir",{"android_media","com.whatsapp",true}},
            {"wa_vid",{"wa_dir","chat.mp4",false}},
            {"wa_hidden",{"wa_dir",".Statuses",true}},
            {"status_vid",{"wa_hidden","status.mp4",false}},
            {"data_vid",{"android_data","leak.mp4",false}},
            {"obb_vid",{"android_obb","obb.mp4",false}},
            {"sb_vid",{"android_sandbox","sb.mp4",false}},
            {"dot_trash",{"internal",".Trash",true}},
            {"trash_vid",{"dot_trash","deleted.mp4",false}},
            {"dcim",{"internal","DCIM",true}},
            {"dcim_thumbs",{"dcim",".thumbnails",true}},
            {"thumb_img",{"dcim_thumbs","thumb.jpg",false}},
            {"dcim_camera",{"dcim","Camera",true}},
            {"cam_vid",{"dcim_camera","VID_001.mp4",false}},
            {"dcim_android",{"dcim","Android",true}},
            {"dcim_android_data",{"dcim_android","data",true}},
            {"nested_vid",{"dcim_android_data","nested.mp4",false}},
        };
        Session s(f);
        const auto dev=s.device();
        QSet<QString> mediaIds;
        const auto st=s.driver->scan(dev,s.ticket,[&](Batch b) {
            for (const auto &e:b.entries) if (e.type!=EntryType::Directory) mediaIds.insert(e.id);
        });
        require(st.ok(),"pruned MTP scan succeeds");
        const QSet<QString> expected{"wa_vid","cam_vid","nested_vid"};
        require(mediaIds==expected,"MTP scan keeps Android/media & non-root Android/data while pruning Android/data|obb|sandbox & dot-folders");
        for (const char *pruned : {"android_data","android_obb","android_sandbox","dot_trash","dcim_thumbs","wa_hidden"})
            require(!f.enumeratedParents.contains(QLatin1String(pruned)),"pruned folder is never enumerated");
        if (useBulk) {
            require(f.wpdBulkStarts>=4 && f.wpdBulkItems>=12,"bulk property path handled multi-child directories");
        } else {
            require(f.wpdBulkStarts==0,"non-bulk driver uses single GetValues path");
        }
    }

    // 2. Bulk disconnect and cancel errors propagate cleanly.
    for (const auto errHr : {HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED),HRESULT_FROM_WIN32(ERROR_CANCELLED)}) {
        Fixture f;
        f.enumBatchMulti=true;
        f.enableWpdBulk=true;
        f.wpdBulkEndError=errHr;
        Session s(f);
        const auto dev=s.device();
        rejects(errHr==HRESULT_FROM_WIN32(ERROR_CANCELLED) ? Code::Cancelled : Code::Disconnected,[&] {
            QVector<Entry> rows;
            s.driver->scanFolder(dev,{"internal","storage-puid","internal","storage-puid"},s.ticket,rows);
        });
    }

    // 3. Bulk missing single ID falls back for that ID; E_NOTIMPL or missing WPD_OBJECT_ID cleanly falls back to GetValues.
    {
        Fixture f;
        f.enumBatchMulti=true;
        f.enableWpdBulk=true;
        f.wpdBulkOmitId="second";
        Session s(f);
        const auto dev=s.device();
        const auto rows=s.list(dev);
        require(rows.size()==3 && f.wpdBulkStarts>=5 && f.wpdBulkMaxBatch<=64 && !f.wpdBulkRequestedParentId && f.singleGetValues==1,
                "omitted bulk ID falls back to single GetValues only for the missing ID");
    }
    for (const int mode : {0,1,2}) {
        Fixture f;
        f.enumBatchMulti=true;
        f.enableWpdBulk=true;
        if (mode==0) f.wpdBulkQueueError=E_NOTIMPL;
        if (mode==1) f.wpdBulkStartError=E_NOTIMPL;
        if (mode==2) f.wpdBulkDropObjectId=true;
        Session s(f);
        const auto dev=s.device();
        const auto rows=s.list(dev);
        require(rows.size()==3 && f.singleGetValues==3,"unsupported/malformed bulk falls back seamlessly to GetValues");
    }

    // 4. Bulk VT_ERROR on required property omits only the broken item and reports Partial.
    {
        Fixture f;
        f.enumBatchMulti=true;
        f.enableWpdBulk=true;
        f.propErrors.insert("second",{{WPD_OBJECT_SIZE,E_ACCESSDENIED}});
        Session s(f);
        const auto dev=s.device();
        QVector<Entry> rows;
        const auto st=s.driver->scanFolder(dev,{"internal","storage-puid","internal","storage-puid"},s.ticket,rows);
        require(st.code==Code::Partial && rows.size()==2 && f.wpdBulkStarts>=5 && !f.wpdBulkRequestedParentId && f.singleGetValues==0,
                "bulk required-property VT_ERROR reports Partial without falling back");
    }

    // 5. F6-P1-C1: Async BulkCallback progress loop never underflows unsigned timestamps or spuriously times out.
    {
        Fixture f;
        f.enumBatchMulti=true;
        f.enableWpdBulk=true;
        f.wpdBulkAsyncProgress=true;
        Session s(f);
        const auto dev=s.device();
        const auto rows=s.list(dev);
        require(rows.size()==3 && f.wpdBulkStarts>=5 && !f.wpdBulkRequestedParentId && f.singleGetValues==0,
                "F6-P1-C1: async BulkCallback progress succeeds without false timeout or underflow");
    }

    // 6. F6-补2 / F6-补3: Large folders (>64 items) chunk WPD bulk requests to at most 64 objects per Start() call
    //    and never request WPD_OBJECT_PARENT_ID on the bulk scan path.
    {
        Fixture f;
        f.enumBatchMulti=true;
        f.enableWpdBulk=true;
        QStringList ids;
        ids.reserve(130);
        for (int i=0;i<130;++i) {
            const QString id=QStringLiteral("bulk-%1").arg(i);
            ids << id;
            f.customObjects.insert(id,{"internal",QStringLiteral("clip_%1.mp4").arg(i,4,10,QLatin1Char('0')),false});
        }
        f.customChildren.insert("internal",ids);
        Session s(f);
        const auto dev=s.device();
        QVector<Entry> rows;
        const auto st=s.driver->scanFolder(dev,{"internal","storage-puid","internal","storage-puid"},s.ticket,rows);
        require(st.ok() && rows.size()==130 && f.wpdBulkStarts==15 && f.wpdBulkMaxBatch==64 &&
                !f.wpdBulkRequestedParentId && f.singleGetValues==0,
                "F6-补3: two-pass bulk scan splits 130 items into 64+64+2 chunks (5 passes each) without PARENT_ID or single GetValues");
    }

    // 7. F6-补3: Two-pass lightweight bulk scan prunes 50 non-media files in Pass 1 (never fetching SIZE/PUID/MODIFIED),
    //    falls back to WPD_OBJECT_NAME only when ORIGINAL_FILE_NAME is missing, never requests WPD_OBJECT_PARENT_ID,
    //    and produces Entries that pass identify() 100%.
    {
        Fixture f;
        f.enumBatchMulti=true;
        f.enableWpdBulk=true;
        QStringList children;
        QSet<QString> nonMediaIds, mediaIds;
        for (int i=0;i<50;++i) {
            const QString id=QStringLiteral("junk-%1").arg(i);
            const QString nm=(i % 2 == 0) ? QStringLiteral("note_%1.txt").arg(i) : QStringLiteral("meta_%1.json").arg(i);
            children << id;
            nonMediaIds.insert(id);
            f.customObjects.insert(id,{"internal",nm,false,false});
        }
        for (int i=0;i<10;++i) {
            const QString id=QStringLiteral("vid-%1").arg(i);
            const bool omitOrig=(i == 3);
            children << id;
            mediaIds.insert(id);
            f.customObjects.insert(id,{"internal",QStringLiteral("movie_%1.mp4").arg(i),false,omitOrig});
        }
        f.customChildren.insert("internal",children);
        Session s(f);
        const auto dev=s.device();
        QVector<Entry> entries;
        const auto st=s.driver->scan(dev,s.ticket,[&](Batch b) {
            for (const auto &e : b.entries) if (e.type != EntryType::Directory) entries << e;
        });
        require(st.ok() && entries.size()==10 && f.singleGetValues==0 && f.wpdBulkMaxBatch<=64 && !f.wpdBulkRequestedParentId,
                "F6-补3: mixed folder bulk scan delivers only the 10 media files without PARENT_ID or single GetValues");
        require(f.wpdBulkSizeIds==mediaIds && f.wpdBulkPuidIds==mediaIds && f.wpdBulkModifiedIds==mediaIds,
                "F6-补3: Pass 2 SIZE/PUID/DATE_MODIFIED requests never include any non-media object IDs");
        for (const auto &bad : nonMediaIds) {
            require(!f.wpdBulkSizeIds.contains(bad) && !f.wpdBulkPuidIds.contains(bad) && !f.wpdBulkModifiedIds.contains(bad),
                    "F6-补3: non-media object IDs strictly excluded from Pass 2");
        }
        require(f.wpdBulkFallbackNameIds==QSet<QString>{"vid-3"},
                "F6-补3: WPD_OBJECT_NAME fallback queried strictly for objects missing ORIGINAL_FILE_NAME");
        for (const auto &e : entries) {
            const auto snap=s.driver->identify(dev,e,s.ticket);
            require(snap.object.wpdPuid==e.view.object.wpdPuid && snap.originalName==e.view.originalName &&
                    snap.bytes==e.view.bytes && snap.modified==e.view.modified,
                    "F6-补3: every bulk-scanned Entry (including fallback-named vid-3) passes identify() 100%");
        }
    }
    std::printf("MTP scan pruning & WPD bulk property read PASS.\n");
}
}

static HRESULT WINAPI fakeCreate(REFCLSID cls,LPUNKNOWN outer,DWORD ctx,REFIID iid,LPVOID *out) {
    if (cls==CLSID_PortableDeviceManager) { *out=static_cast<IPortableDeviceManager *>(new Manager); return S_OK; }
    if (cls==CLSID_PortableDeviceFTM) { *out=static_cast<IPortableDevice *>(new Device); return S_OK; }
    // Only inert COM containers may be created by Windows in this test.
    if (cls==CLSID_PortableDeviceValues || cls==CLSID_PortableDeviceKeyCollection ||
        cls==CLSID_PortableDevicePropVariantCollection || cls==CLSID_PortableDeviceValuesCollection)
        return ::CoCreateInstance(cls,outer,ctx,iid,out);
    return E_NOTIMPL;
}
int main(int argc,char **argv) {
    phoneshrink::mtp::wpd::setComCreateHook(fakeCreate);
    const bool gui=argc==3 && QByteArrayView(argv[1])=="s03-export-selection";
    std::unique_ptr<QCoreApplication> app;
    if (gui) app=std::make_unique<QApplication>(argc,argv);
    else app=std::make_unique<QCoreApplication>(argc,argv);
    try {
        const auto mode=app->arguments().value(1);
        if (gui) exportSelection(app->arguments().value(2));
        else if (mode=="binding") binding();
        else if (mode=="batches") batches();
        else if (mode=="session") session();
        else if (mode=="stores") stores();
        else if (mode=="volume_export") volumeExport();
        else if (mode=="untimed_read") untimedRead();
        else if (mode=="read_cancel") readCancellation();
        else if (mode=="media_parse") parsing();
        else if (mode=="cancel_apartment") cancelApartment();
        else if (mode=="same_path_reconnect") reconnect();
        else if (mode=="connect_visible") connectVisibleIsolation();
        else if (mode=="s06_wpd_transactions") s06WpdTransactions();
        else if (mode=="scan_pruning_bulk") scanPruningAndBulk();
        else throw std::runtime_error("unknown S03 case");
    } catch (const Failure &e) {
        std::fprintf(stderr,"Unexpected MTP failure %d: %s\n",int(e.status.code),qPrintable(e.status.detail));
        return 1;
    } catch (const std::exception &e) {
        std::fprintf(stderr,"%s\n",e.what());
        return 1;
    }
}
