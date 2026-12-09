#include "adapters.h"
#include <QHash>
#include <QSet>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_2.h>

namespace phoneshrink::media {
namespace {
using D3dkmtHandle = UINT;
using NtStatus = LONG;

struct D3dkmtOpenAdapterFromLuid {
    LUID adapterLuid;
    D3dkmtHandle hAdapter;
};

struct D3dkmtCloseAdapter {
    D3dkmtHandle hAdapter;
};

struct D3dkmtQueryAdapterInfo {
    D3dkmtHandle hAdapter;
    UINT type;
    VOID *privateDriverData;
    UINT privateDriverDataSize;
};

constexpr UINT kKmtQaiTypeAdapterType = 15;
constexpr UINT kAdapterTypeRenderSupported = 1u << 0;
constexpr UINT kAdapterTypeSoftwareDevice = 1u << 2;
constexpr UINT kAdapterTypeIndirectDisplayDevice = 1u << 6;
constexpr UINT kAdapterTypeComputeOnly = 1u << 11;

using PfnOpenAdapterFromLuid = NtStatus(APIENTRY *)(D3dkmtOpenAdapterFromLuid *);
using PfnQueryAdapterInfo = NtStatus(APIENTRY *)(const D3dkmtQueryAdapterInfo *);
using PfnCloseAdapter = NtStatus(APIENTRY *)(const D3dkmtCloseAdapter *);

struct D3dkmtApi {
    PfnOpenAdapterFromLuid openFromLuid = nullptr;
    PfnQueryAdapterInfo queryAdapterInfo = nullptr;
    PfnCloseAdapter closeAdapter = nullptr;
    HMODULE ownedModule = nullptr;

    D3dkmtApi() {
        HMODULE mod = GetModuleHandleW(L"gdi32.dll");
        if (!mod) {
            ownedModule = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            mod = ownedModule;
        }
        if (!mod) return;
        openFromLuid = reinterpret_cast<PfnOpenAdapterFromLuid>(
            reinterpret_cast<void *>(GetProcAddress(mod, "D3DKMTOpenAdapterFromLuid")));
        queryAdapterInfo = reinterpret_cast<PfnQueryAdapterInfo>(
            reinterpret_cast<void *>(GetProcAddress(mod, "D3DKMTQueryAdapterInfo")));
        closeAdapter = reinterpret_cast<PfnCloseAdapter>(
            reinterpret_cast<void *>(GetProcAddress(mod, "D3DKMTCloseAdapter")));
    }

    ~D3dkmtApi() {
        if (ownedModule) FreeLibrary(ownedModule);
    }

    D3dkmtApi(const D3dkmtApi &) = delete;
    D3dkmtApi &operator=(const D3dkmtApi &) = delete;

    bool ready() const { return openFromLuid && queryAdapterInfo && closeAdapter; }
};

void queryKernelAdapterType(const D3dkmtApi &api, LUID luid, RawAdapter &out) {
    if (!api.ready() || (luid.HighPart == 0 && luid.LowPart == 0)) return;
    D3dkmtOpenAdapterFromLuid open{};
    open.adapterLuid = luid;
    if (api.openFromLuid(&open) < 0 || open.hAdapter == 0) return;

    UINT adapterTypeBits = 0;
    D3dkmtQueryAdapterInfo query{};
    query.hAdapter = open.hAdapter;
    query.type = kKmtQaiTypeAdapterType;
    query.privateDriverData = &adapterTypeBits;
    query.privateDriverDataSize = sizeof(adapterTypeBits);
    const NtStatus status = api.queryAdapterInfo(&query);

    const D3dkmtCloseAdapter close{open.hAdapter};
    api.closeAdapter(&close);

    if (status < 0 || adapterTypeBits == 0) return;
    out.hasKernelType = true;
    out.renderSupported = (adapterTypeBits & kAdapterTypeRenderSupported) != 0;
    out.softwareDevice = (adapterTypeBits & kAdapterTypeSoftwareDevice) != 0;
    out.indirectDisplay = (adapterTypeBits & kAdapterTypeIndirectDisplayDevice) != 0;
    out.computeOnly = (adapterTypeBits & kAdapterTypeComputeOnly) != 0;
}

static_assert(DxgiAdapterFlagRemote == static_cast<quint32>(DXGI_ADAPTER_FLAG_REMOTE));
static_assert(DxgiAdapterFlagSoftware == static_cast<quint32>(DXGI_ADAPTER_FLAG_SOFTWARE));
} // namespace

QList<Adapter> selectVideoAdapters(const QList<RawAdapter> &rawAdapters) {
    QList<Adapter> found;
    int nvCount = 0, amdCount = 0, intelCount = 0;
    QHash<QString, int> modelOrdinals;
    QSet<quint64> seenLuids;

    for (const auto &raw : rawAdapters) {
        if (raw.dxgiFlags & (DxgiAdapterFlagSoftware | DxgiAdapterFlagRemote)) continue;
        if (raw.hasKernelType && (raw.indirectDisplay || raw.softwareDevice || !raw.renderSupported || raw.computeOnly))
            continue;

        AdapterKind kind;
        int *counter = nullptr;
        if (raw.vendorId == 0x10DEu) { kind = AdapterKind::Nvidia; counter = &nvCount; }
        else if (raw.vendorId == 0x1002u) { kind = AdapterKind::Amd; counter = &amdCount; }
        else if (raw.vendorId == 0x8086u) { kind = AdapterKind::Intel; counter = &intelCount; }
        else continue;

        const bool hasLuid = raw.luidHigh != 0 || raw.luidLow != 0;
        const quint64 luidKey = (quint64(quint32(raw.luidHigh)) << 32) | quint64(raw.luidLow);
        if (hasLuid) {
            if (seenLuids.contains(luidKey)) continue;
            seenLuids.insert(luidKey);
        }

        const int ordinal = (*counter)++;
        const auto baseId = QStringLiteral("pci:%1:%2:%3:%4")
            .arg(raw.vendorId, 4, 16, QChar('0'))
            .arg(raw.deviceId, 4, 16, QChar('0'))
            .arg(raw.subSysId, 8, 16, QChar('0'))
            .arg(raw.revision, 2, 16, QChar('0'));
        const int sameModelOrd = modelOrdinals[baseId]++;
        const auto id = baseId + QLatin1Char(':') + QString::number(sameModelOrd);
        found << Adapter{kind, id, raw.description.trimmed(), raw.dxgiIndex, ordinal};
    }

    QHash<QString, int> nameTotals;
    for (const auto &a : found) {
        if (!a.name.isEmpty()) ++nameTotals[a.name.toLower()];
    }
    QHash<QString, int> nameSeen;
    for (auto &a : found) {
        const auto key = a.name.toLower();
        if (!key.isEmpty() && nameTotals.value(key) > 1) {
            const int n = ++nameSeen[key];
            a.name += QStringLiteral(" (#%1)").arg(n);
        }
    }
    return found;
}

QList<Adapter> videoAdapters() {
    QList<RawAdapter> rawAdapters;
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory)))) return {};

    const D3dkmtApi d3dkmt;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1 *adapter = nullptr;
        if (FAILED(factory->EnumAdapters1(i, &adapter))) break;
        DXGI_ADAPTER_DESC1 d{};
        const auto hr = adapter->GetDesc1(&d);
        adapter->Release();
        if (FAILED(hr)) continue;

        RawAdapter raw;
        raw.dxgiIndex = int(i);
        raw.vendorId = quint32(d.VendorId);
        raw.deviceId = quint32(d.DeviceId);
        raw.subSysId = quint32(d.SubSysId);
        raw.revision = quint32(d.Revision);
        raw.luidHigh = qint32(d.AdapterLuid.HighPart);
        raw.luidLow = quint32(d.AdapterLuid.LowPart);
        raw.dedicatedVideoMemory = quint64(d.DedicatedVideoMemory);
        raw.sharedSystemMemory = quint64(d.SharedSystemMemory);
        raw.dxgiFlags = quint32(d.Flags);
        raw.description = QString::fromWCharArray(d.Description).trimmed();
        if (!(raw.dxgiFlags & (DxgiAdapterFlagSoftware | DxgiAdapterFlagRemote)))
            queryKernelAdapterType(d3dkmt, d.AdapterLuid, raw);
        rawAdapters << std::move(raw);
    }
    factory->Release();
    return selectVideoAdapters(rawAdapters);
}
}
