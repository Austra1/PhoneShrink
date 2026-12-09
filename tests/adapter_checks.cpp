#include "media/adapters.h"
#include "media/media.h"
#include "queue/queue.h"
#include "ui/appearance/widgets.h"
#include "ui/hardware_dialog.h"
#include <QApplication>
#include <QDialog>
#include <QHash>
#include <QPlainTextEdit>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <cstdio>
#include <stdexcept>

namespace phoneshrink {
template<> struct TestAccess<queue::Queue> {
    static void setCapabilities(queue::Queue &q, media::Capabilities caps) {
        q.caps = std::move(caps);
        q.capsKnown = true;
        q.discovering = false;
        emit q.changed();
    }
};
} // namespace phoneshrink

namespace {
using namespace phoneshrink;
using namespace phoneshrink::media;

void require(bool ok, const QString &what) {
    if (!ok) throw std::runtime_error(what.toStdString());
}

RawAdapter makeRaw(int dxgiIndex, quint32 vendor, quint32 device, quint32 subSys, quint32 rev,
                   qint32 luidHigh, quint32 luidLow, const QString &desc,
                   quint64 dedicatedMem = 8ull * 1024 * 1024 * 1024,
                   quint64 sharedMem = 16ull * 1024 * 1024 * 1024,
                   quint32 flags = 0,
                   bool hasKernelType = true,
                   bool renderSupported = true,
                   bool softwareDevice = false,
                   bool indirectDisplay = false,
                   bool computeOnly = false) {
    RawAdapter r;
    r.dxgiIndex = dxgiIndex;
    r.vendorId = vendor;
    r.deviceId = device;
    r.subSysId = subSys;
    r.revision = rev;
    r.luidHigh = luidHigh;
    r.luidLow = luidLow;
    r.dedicatedVideoMemory = dedicatedMem;
    r.sharedSystemMemory = sharedMem;
    r.dxgiFlags = flags;
    r.description = desc;
    r.hasKernelType = hasKernelType;
    r.renderSupported = renderSupported;
    r.softwareDevice = softwareDevice;
    r.indirectDisplay = indirectDisplay;
    r.computeOnly = computeOnly;
    return r;
}

void testIddVirtualDisplayClone() {
    // Mirrors a real host with 1x RTX 4070 SUPER + GameViewer / Parsec / Sunshine IDD clone
    // (different LUID, identical PCI IDs / VRAM / Description / Flags=0, WDDM IndirectDisplay=1 Render=0) + WARP.
    const QList<RawAdapter> raw{
        makeRaw(0, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x000153B4, "NVIDIA GeForce RTX 4070 SUPER",
                12581863424ull, 17025951744ull, 0, true, true, false, false, false),
        makeRaw(1, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x0001CF5D, "NVIDIA GeForce RTX 4070 SUPER",
                12581863424ull, 17025951744ull, 0, true, false, false, true, false),
        makeRaw(2, 0x1414, 0x008C, 0x00000000, 0x00, 0, 0x000162B8, "Microsoft Basic Render Driver",
                0, 17025951744ull, DxgiAdapterFlagSoftware, true, true, true, false, false),
    };
    const auto out = selectVideoAdapters(raw);
    require(out.size() == 1, QString("IDD clone must be filtered; expected 1 adapter, got %1").arg(out.size()));
    require(out[0].kind == AdapterKind::Nvidia &&
            out[0].id == "pci:10de:2783:18ca1771:a1:0" &&
            out[0].name == "NVIDIA GeForce RTX 4070 SUPER" &&
            out[0].dxgiIndex == 0 && out[0].deviceIndex == 0,
            "single physical RTX 4070 SUPER preserved cleanly without (#1) suffix");
}

void testIddPrimaryDisplayHeadless() {
    // Headless PC where virtual display (IDD) owns the primary output at DXGI index 0,
    // real NVIDIA GPU is at DXGI index 1, and real Intel iGPU is at DXGI index 2.
    const QList<RawAdapter> raw{
        makeRaw(0, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x00020001, "NVIDIA GeForce RTX 4070 SUPER",
                12581863424ull, 17025951744ull, 0, true, false, false, true, false),
        makeRaw(1, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x000153B4, "NVIDIA GeForce RTX 4070 SUPER",
                12581863424ull, 17025951744ull, 0, true, true, false, false, false),
        makeRaw(2, 0x8086, 0x4680, 0x00000000, 0x0C, 0, 0x000153B5, "Intel(R) UHD Graphics 770",
                134217728ull, 17025951744ull, 0, true, true, false, false, false),
        makeRaw(3, 0x1414, 0x008C, 0x00000000, 0x00, 0, 0x000162B8, "Microsoft Basic Render Driver",
                0, 17025951744ull, DxgiAdapterFlagSoftware, true, true, true, false, false),
    };
    const auto out = selectVideoAdapters(raw);
    require(out.size() == 2, QString("headless IDD at index 0: expected 2 real GPUs, got %1").arg(out.size()));
    require(out[0].kind == AdapterKind::Nvidia && out[0].id == "pci:10de:2783:18ca1771:a1:0" &&
            out[0].dxgiIndex == 1 && out[0].deviceIndex == 0,
            "real NVIDIA after primary IDD keeps raw dxgiIndex=1 and deviceIndex=0");
    require(out[1].kind == AdapterKind::Intel && out[1].id == "pci:8086:4680:00000000:0c:0" &&
            out[1].dxgiIndex == 2 && out[1].deviceIndex == 0,
            "real Intel iGPU after primary IDD keeps raw dxgiIndex=2 (for d3d11va) and deviceIndex=0");
}

void testDuplicateLuidAndNonPoisoning() {
    // 1. Exact same non-zero LUID emitted twice by DXGI -> deduplicated to first valid entry.
    const QList<RawAdapter> dupLuid{
        makeRaw(0, 0x1002, 0x73DF, 0x0E361002, 0xC5, 0, 0x0001AA01, "AMD Radeon RX 6700 XT"),
        makeRaw(1, 0x1002, 0x73DF, 0x0E361002, 0xC5, 0, 0x0001AA01, "AMD Radeon RX 6700 XT"),
    };
    const auto deduped = selectVideoAdapters(dupLuid);
    require(deduped.size() == 1 && deduped[0].dxgiIndex == 0 && deduped[0].deviceIndex == 0 &&
            deduped[0].id == "pci:1002:73df:0e361002:c5:0" && deduped[0].name == "AMD Radeon RX 6700 XT",
            "duplicate non-zero LUID must be deduplicated cleanly");

    // 2. Rejected entry sharing a LUID must NOT poison seenLuids for a subsequent real adapter.
    const QList<RawAdapter> rejectedFirst{
        makeRaw(0, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x0001BB02, "NVIDIA GeForce RTX 4070 SUPER",
                12581863424ull, 17025951744ull, DxgiAdapterFlagRemote, true, false, false, true, false),
        makeRaw(1, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x0001BB02, "NVIDIA GeForce RTX 4070 SUPER",
                12581863424ull, 17025951744ull, 0, true, true, false, false, false),
    };
    const auto afterReject = selectVideoAdapters(rejectedFirst);
    require(afterReject.size() == 1 && afterReject[0].dxgiIndex == 1 && afterReject[0].deviceIndex == 0,
            "rejected entry must not block valid adapter with same LUID");

    // 3. Zero LUIDs (0, 0) are not erroneously collapsed against each other.
    const QList<RawAdapter> zeroLuids{
        makeRaw(0, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0, "NVIDIA GeForce RTX 4070 SUPER", 12581863424ull, 17025951744ull, 0, false),
        makeRaw(1, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0, "NVIDIA GeForce RTX 4070 SUPER", 12581863424ull, 17025951744ull, 0, false),
    };
    const auto keptZeros = selectVideoAdapters(zeroLuids);
    require(keptZeros.size() == 2, "zero LUIDs must not be wrongly collapsed");
}

void testSoftwareRemoteDisplayOnlyAndComputeOnlyFiltered() {
    const QList<RawAdapter> raw{
        // Software flag in DXGI
        makeRaw(0, 0x10DE, 0x2783, 0x0, 0xA1, 0, 0x1001, "Fake SW NV", 0, 0, DxgiAdapterFlagSoftware),
        // Remote flag in DXGI (RDP remote adapter)
        makeRaw(1, 0x10DE, 0x2783, 0x0, 0xA1, 0, 0x1002, "Remote NV", 0, 0, DxgiAdapterFlagRemote),
        // Kernel softwareDevice flag even when dxgiFlags == 0
        makeRaw(2, 0x8086, 0x4680, 0x0, 0x0C, 0, 0x1003, "Kernel SW Intel", 0, 0, 0, true, true, true, false, false),
        // Legacy WDDM KMDOD display-only driver (renderSupported == false, indirectDisplay == false)
        makeRaw(3, 0x1002, 0x73DF, 0x0, 0xC5, 0, 0x1004, "Display-Only KMDOD", 0, 0, 0, true, false, false, false, false),
        // MCDM compute-only NPU (Intel vendor ID 0x8086, computeOnly == true)
        makeRaw(4, 0x8086, 0x7D1D, 0x0, 0x04, 0, 0x1005, "Intel(R) AI Boost", 0, 0, 0, true, false, false, false, true),
        // Unknown vendor (VMware SVGA)
        makeRaw(5, 0x15AD, 0x0405, 0x0, 0x00, 0, 0x1006, "VMware SVGA 3D", 134217728ull, 0, 0, true, true, false, false, false),
        // One real GPU at the end
        makeRaw(6, 0x8086, 0x56A0, 0x10298086, 0x08, 0, 0x1007, "Intel(R) Arc(TM) A770 Graphics"),
    };
    const auto out = selectVideoAdapters(raw);
    require(out.size() == 1 && out[0].kind == AdapterKind::Intel &&
            out[0].dxgiIndex == 6 && out[0].deviceIndex == 0 &&
            out[0].id == "pci:8086:56a0:10298086:08:0",
            "software/remote/display-only/compute-only/unknown-vendor entries filtered while preserving real dxgiIndex=6");
}

void testDualIdenticalPhysicalGpusNeverMerged() {
    // True multi-GPU desktop: 2 identical physical RTX 4070 SUPER cards (different LUIDs, both Render=1 IDD=0)
    // plus an active IDD virtual display cloning them.
    const QList<RawAdapter> raw{
        makeRaw(0, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x000153B4, "NVIDIA GeForce RTX 4070 SUPER"),
        makeRaw(1, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x00016002, "NVIDIA GeForce RTX 4070 SUPER"),
        makeRaw(2, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x0001CF5D, "NVIDIA GeForce RTX 4070 SUPER",
                12581863424ull, 17025951744ull, 0, true, false, false, true, false),
    };
    const auto out = selectVideoAdapters(raw);
    require(out.size() == 2, QString("dual identical physical GPUs must not merge; got %1").arg(out.size()));
    require(out[0].id == "pci:10de:2783:18ca1771:a1:0" && out[0].dxgiIndex == 0 && out[0].deviceIndex == 0 &&
            out[0].name == "NVIDIA GeForce RTX 4070 SUPER (#1)",
            "first physical RTX 4070 SUPER gets :0, deviceIndex=0, (#1)");
    require(out[1].id == "pci:10de:2783:18ca1771:a1:1" && out[1].dxgiIndex == 1 && out[1].deviceIndex == 1 &&
            out[1].name == "NVIDIA GeForce RTX 4070 SUPER (#2)",
            "second physical RTX 4070 SUPER gets :1, deviceIndex=1, (#2)");
}

void testLaptopHybridAndPureIgpu() {
    // 1. Laptop Intel iGPU + NVIDIA dGPU + two IDD virtual display adapters.
    const QList<RawAdapter> laptop{
        makeRaw(0, 0x8086, 0xA7A0, 0x12341028, 0x04, 0, 0x2001, "Intel(R) Iris(R) Xe Graphics", 134217728ull, 8589934592ull),
        makeRaw(1, 0x10DE, 0x28E0, 0x12341028, 0xA1, 0, 0x2002, "NVIDIA GeForce RTX 4060 Laptop GPU", 8589934592ull, 8589934592ull),
        makeRaw(2, 0x8086, 0xA7A0, 0x12341028, 0x04, 0, 0x2003, "Intel(R) Iris(R) Xe Graphics", 134217728ull, 8589934592ull, 0, true, false, false, true, false),
        makeRaw(3, 0x10DE, 0x28E0, 0x12341028, 0xA1, 0, 0x2004, "NVIDIA GeForce RTX 4060 Laptop GPU", 8589934592ull, 8589934592ull, 0, true, false, false, true, false),
    };
    const auto lOut = selectVideoAdapters(laptop);
    require(lOut.size() == 2, "laptop hybrid + IDD keeps exactly 2 GPUs");
    require(lOut[0].kind == AdapterKind::Intel && lOut[0].dxgiIndex == 0 && lOut[0].deviceIndex == 0 &&
            lOut[0].name == "Intel(R) Iris(R) Xe Graphics", "laptop Intel iGPU preserved");
    require(lOut[1].kind == AdapterKind::Nvidia && lOut[1].dxgiIndex == 1 && lOut[1].deviceIndex == 0 &&
            lOut[1].name == "NVIDIA GeForce RTX 4060 Laptop GPU", "laptop NVIDIA dGPU preserved");

    // 2. Pure iGPU with 0 MiB or 128 MiB dedicated VRAM must NEVER be falsely dropped.
    const QList<RawAdapter> igpus{
        makeRaw(0, 0x8086, 0x3E92, 0x0, 0x00, 0, 0x3001, "Intel(R) UHD Graphics 630", 0ull, 8589934592ull),
        makeRaw(1, 0x1002, 0x15BF, 0x0, 0xC1, 0, 0x3002, "AMD Radeon(TM) 780M Graphics", 134217728ull, 8589934592ull),
    };
    const auto iOut = selectVideoAdapters(igpus);
    require(iOut.size() == 2 && iOut[0].kind == AdapterKind::Intel && iOut[1].kind == AdapterKind::Amd,
            "pure iGPUs with 0 MiB or 128 MiB dedicated VRAM must never be dropped");

    // 3. Dual different-model same-vendor GPUs (AMD iGPU + AMD dGPU with IDD in between).
    const QList<RawAdapter> dualAmd{
        makeRaw(0, 0x1002, 0x15BF, 0x0, 0xC1, 0, 0x4001, "AMD Radeon(TM) 780M Graphics", 536870912ull),
        makeRaw(1, 0x1002, 0x7480, 0x0, 0xC0, 0, 0x4002, "AMD Radeon RX 7700S", 8589934592ull, 8589934592ull, 0, true, false, false, true, false),
        makeRaw(2, 0x1002, 0x7480, 0x0, 0xC0, 0, 0x4003, "AMD Radeon RX 7700S", 8589934592ull),
    };
    const auto aOut = selectVideoAdapters(dualAmd);
    require(aOut.size() == 2 &&
            aOut[0].dxgiIndex == 0 && aOut[0].deviceIndex == 0 && aOut[0].name == "AMD Radeon(TM) 780M Graphics" &&
            aOut[1].dxgiIndex == 2 && aOut[1].deviceIndex == 1 && aOut[1].name == "AMD Radeon RX 7700S",
            "dual different-model AMD GPUs keep exact dxgiIndex (0, 2), deviceIndex (0, 1), and clean names");
}

void testFallbackWhenKernelTypeUnavailable() {
    // Fail-open when D3DKMT query is unavailable (hasKernelType == false): real hardware kept,
    // DXGI software/remote flags and duplicate LUID still filtered.
    const QList<RawAdapter> raw{
        makeRaw(0, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x5001, "NVIDIA GeForce RTX 4070 SUPER", 12581863424ull, 17025951744ull, 0, false),
        makeRaw(1, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x5001, "NVIDIA GeForce RTX 4070 SUPER", 12581863424ull, 17025951744ull, 0, false),
        makeRaw(2, 0x10DE, 0x2783, 0x18CA1771, 0xA1, 0, 0x5002, "Remote NV", 0, 0, DxgiAdapterFlagRemote, false),
        makeRaw(3, 0x1414, 0x008C, 0x0, 0x0, 0, 0x5003, "Microsoft Basic Render Driver", 0, 0, DxgiAdapterFlagSoftware, false),
    };
    const auto out = selectVideoAdapters(raw);
    require(out.size() == 1 && out[0].dxgiIndex == 0 && out[0].deviceIndex == 0,
            "fallback without kernel type still keeps real GPU and filters software/remote/duplicate LUID");
}

void testSummarizeProbeFailure() {
    require(summarizeProbeFailure("   \r\n  ").isEmpty(), "blank error summarizes to empty");
    require(summarizeProbeFailure("编码探测超时") == "编码探测超时", "short message preserved verbatim");

    const QString realNvencErr = QStringLiteral(
        "媒体工具退出 -542398533\r\n"
        "[hevc_nvenc @ 000001e6d8409ec0] No capable devices found\r\n"
        "[vost#0:0/hevc_nvenc @ 000001e6d8409a40] [enc:hevc_nvenc @ 000001e6d83b4280] Error while opening encoder - maybe incorrect parameters such as bit_rate, rate, width or height.\r\n"
        "[vf#0:0 @ 000001e6d8424e80] Error sending frames to consumers: Generic error in an external library\r\n"
        "[vf#0:0 @ 000001e6d8424e80] Task finished with error: Generic error in an external library\r\n"
        "[vf#0:0 @ 000001e6d8424e80] Terminating thread with error: Generic error in an external library\r\n"
        "[vost#0:0/hevc_nvenc @ 000001e6d8409a40] [enc:hevc_nvenc @ 000001e6d83b4280] Could not open encoder before EOF\r\n"
        "[vost#0:0/hevc_nvenc @ 000001e6d8409a40] Task finished with error: Invalid argument\r\n"
        "[vost#0:0/hevc_nvenc @ 000001e6d8409a40] Terminating thread with error: Invalid argument\r\n"
        "[out#0/null @ 000001e6d83e0940] Nothing was written into output file, because at least one of its streams received no packets.");
    const QString nvSummary = summarizeProbeFailure(realNvencErr, 600);
    require(nvSummary.size() <= 600 &&
            nvSummary.startsWith("媒体工具退出 -542398533\n[hevc_nvenc @ 000001e6d8409ec0] No capable devices found") &&
            nvSummary.contains("…") &&
            nvSummary.contains("Nothing was written into output file"),
            "real NVENC failure summary must keep leading root cause and trailing context within 600 chars, got: " + nvSummary);

    const QString oldDriverErr = QStringLiteral(
        "媒体工具退出 -542398533\n"
        "[hevc_nvenc @ 00000123] Driver does not support the required nvenc API version. Required: 12.2 Found: 11.1\n"
        "[hevc_nvenc @ 00000123] The minimum required Nvidia driver for nvenc is 551.76 or newer\n")
        + QString("[vf#0:0] cascade error line padding to force truncation beyond 600 characters\n").repeated(10)
        + QStringLiteral("[out#0/null] Nothing was written into output file.");
    const QString drvSummary = summarizeProbeFailure(oldDriverErr, 600);
    require(drvSummary.size() <= 600 &&
            drvSummary.contains("Required: 12.2 Found: 11.1") &&
            drvSummary.contains("551.76 or newer"),
            "driver version root-cause lines must be preserved at top of summary");

    // Duplicate consecutive lines collapse cleanly.
    const QString dupLines = "line A\nline A\nline B\nline B\n";
    require(summarizeProbeFailure(dupLines, 600) == "line A\nline B", "consecutive duplicate lines collapsed");

    // Single huge line without newlines keeps both head and tail within budget.
    const QString hugeSingle = "HEAD_ROOT_CAUSE_" + QString(900, 'x') + "_TAIL_MARKER";
    const QString singleSummary = summarizeProbeFailure(hugeSingle, 600);
    require(singleSummary.size() <= 600 &&
            singleSummary.startsWith("HEAD_ROOT_CAUSE_") &&
            singleSummary.endsWith("_TAIL_MARKER") &&
            singleSummary.contains("…"),
            "single huge line keeps head and tail within maxChars");

    // Short exit header + single huge stderr line keeps header, start of stderr line, and tail.
    const QString headerPlusHuge = "媒体工具退出 1\n[hevc_qsv] ROOT_QSV_ERR_" + QString(800, 'y') + "_END_QSV";
    const QString hSummary = summarizeProbeFailure(headerPlusHuge, 600);
    require(hSummary.size() <= 600 &&
            hSummary.contains("媒体工具退出 1") &&
            hSummary.contains("ROOT_QSV_ERR_") &&
            hSummary.endsWith("_END_QSV"),
            "header + huge line keeps header, root cause head, and tail");
}

struct DummySource final : queue::Source {
    bool current(const DeviceRef &) const override { return false; }
    void pull(const queue::Job &, const QString &, Done done) override { done({QStringLiteral("unused")}); }
    void stop() override {}
};

void testHardwareDialogMultiGpuDisambiguation() {
    QTemporaryDir tmp;
    require(tmp.isValid(), "create temp dir for hardware dialog test");
    DummySource src;
    media::Tools tools;
    queue::Queue jobs(tmp.path(), tools, src);

    QPointer<QDialog> slot;
    showHardwareDialog(nullptr, jobs, slot);
    require(slot != nullptr, "hardware dialog created");

    // 1. Single GPU: clean display without #1 clutter.
    TestAccess<queue::Queue>::setCapabilities(jobs, {
        {"hevc_nvenc", "NVIDIA GeForce RTX 4070 SUPER", "可用（2 帧快速探测通过）", true, true, "pci:10de:2783:18ca1771:a1:0", true, false},
        {"libx264", {}, "可用（2 帧快速探测通过）", true, false, {}, false, false},
    });
    auto *details = slot->findChild<QPlainTextEdit *>("productHardwareDetails");
    require(details != nullptr, "hardware details editor present");
    const QString singleText = details->toPlainText();
    require(singleText.contains("HEVC · NVENC · NVIDIA GeForce RTX 4070 SUPER · 可用") &&
            !singleText.contains("(#1)"),
            "single-GPU hardware details must stay clean without (#1): " + singleText);
    auto badges = slot->findChildren<appearance::StatusBadge *>();
    require(badges.size() == 2 && badges[0]->text() == "NVENC HEVC 10-bit",
            "single-GPU chip text stays clean without #1");

    // 2. Dual identical GPUs (pre-suffixed from selectVideoAdapters): distinct chips #1/#2, NO double (#1) (#1).
    TestAccess<queue::Queue>::setCapabilities(jobs, {
        {"hevc_nvenc", "NVIDIA GeForce RTX 4070 SUPER (#1)", "可用（2 帧快速探测通过）", true, true, "pci:10de:2783:18ca1771:a1:0", true, false},
        {"hevc_nvenc", "NVIDIA GeForce RTX 4070 SUPER (#2)", "可用（2 帧快速探测通过）", true, true, "pci:10de:2783:18ca1771:a1:1", true, false},
    });
    const QString dualPrefixed = details->toPlainText();
    require(dualPrefixed.contains("NVIDIA GeForce RTX 4070 SUPER (#1) · 可用") &&
            dualPrefixed.contains("NVIDIA GeForce RTX 4070 SUPER (#2) · 可用") &&
            !dualPrefixed.contains("(#1) (#1)"),
            "dual pre-suffixed GPUs display cleanly without double suffix: " + dualPrefixed);
    badges = slot->findChildren<appearance::StatusBadge *>();
    require(badges.size() == 2 &&
            badges[0]->text() == "NVENC HEVC #1 10-bit" &&
            badges[1]->text() == "NVENC HEVC #2 10-bit",
            "dual GPU chips show #1 and #2");

    // 3. Dual identical GPUs with identical raw gpu names (synthetic): dialog itself still disambiguates with (#1)/(#2).
    TestAccess<queue::Queue>::setCapabilities(jobs, {
        {"hevc_nvenc", "NVIDIA GeForce RTX 4070 SUPER", "可用（2 帧快速探测通过）", true, true, "pci:10de:2783:18ca1771:a1:0", true, false},
        {"hevc_nvenc", "NVIDIA GeForce RTX 4070 SUPER", "可用（2 帧快速探测通过）", true, true, "pci:10de:2783:18ca1771:a1:1", true, false},
    });
    const QString dualRaw = details->toPlainText();
    require(dualRaw.contains("NVIDIA GeForce RTX 4070 SUPER (#1) · 可用") &&
            dualRaw.contains("NVIDIA GeForce RTX 4070 SUPER (#2) · 可用"),
            "hardware dialog disambiguates identical raw GPU labels: " + dualRaw);

    slot->close();
    QCoreApplication::processEvents();
}

void testLiveVideoAdaptersContract() {
    const auto adapters = videoAdapters();
    const QRegularExpression pciRe(QStringLiteral(R"(\Apci:[0-9a-f]{4}:[0-9a-f]{4}:[0-9a-f]{8}:[0-9a-f]{2}:\d+\z)"));
    QSet<int> seenDxgi;
    QSet<QString> seenIds;
    QHash<int, int> perVendorCount;
    for (const auto &a : adapters) {
        require(pciRe.match(a.id).hasMatch(), "F-P0-15 live pci:... ID format: " + a.id);
        require(!seenIds.contains(a.id), "live adapter IDs must be unique: " + a.id);
        seenIds.insert(a.id);
        require(a.dxgiIndex >= 0 && !seenDxgi.contains(a.dxgiIndex), "live dxgiIndex must be non-negative and unique");
        seenDxgi.insert(a.dxgiIndex);
        const int expectedOrd = perVendorCount[int(a.kind)]++;
        require(a.deviceIndex == expectedOrd, "live per-vendor deviceIndex must be sequential 0..k");
        std::printf("live adapter: kind=%d id=%s name=%s dxgi=%d dev=%d\n",
                    int(a.kind), qPrintable(a.id), qPrintable(a.name), a.dxgiIndex, a.deviceIndex);
    }
}
} // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    try {
        testIddVirtualDisplayClone();
        testIddPrimaryDisplayHeadless();
        testDuplicateLuidAndNonPoisoning();
        testSoftwareRemoteDisplayOnlyAndComputeOnlyFiltered();
        testDualIdenticalPhysicalGpusNeverMerged();
        testLaptopHybridAndPureIgpu();
        testFallbackWhenKernelTypeUnavailable();
        testSummarizeProbeFailure();
        testHardwareDialogMultiGpuDisambiguation();
        testLiveVideoAdaptersContract();
        std::printf("adapter_checks: all 10 suites passed\n");
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "adapter_checks failed: %s\n", e.what());
        return 1;
    }
}
