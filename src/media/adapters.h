#pragma once
#include <QList>
#include <QString>
#include <QtGlobal>

namespace phoneshrink::media {
enum class AdapterKind { Nvidia, Amd, Intel };

inline constexpr quint32 DxgiAdapterFlagRemote = 0x1u;
inline constexpr quint32 DxgiAdapterFlagSoftware = 0x2u;

struct Adapter {
    AdapterKind kind;
    QString id, name;
    int dxgiIndex = 0;   // DXGI adapter index for d3d11va
    int deviceIndex = 0; // Per-vendor ordinal for NVENC -gpu
};

struct RawAdapter {
    int dxgiIndex = 0;
    quint32 vendorId = 0;
    quint32 deviceId = 0;
    quint32 subSysId = 0;
    quint32 revision = 0;
    qint32 luidHigh = 0;
    quint32 luidLow = 0;
    quint64 dedicatedVideoMemory = 0;
    quint64 sharedSystemMemory = 0;
    quint32 dxgiFlags = 0;
    QString description;
    bool hasKernelType = false;
    bool renderSupported = true;
    bool softwareDevice = false;
    bool indirectDisplay = false;
    bool computeOnly = false;
};

QList<Adapter> selectVideoAdapters(const QList<RawAdapter> &rawAdapters);
QList<Adapter> videoAdapters();
}
