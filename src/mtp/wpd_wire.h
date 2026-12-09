#pragma once
#include "mtp/library.h"
#include <windows.h>
#include <winioctl.h>
#include <portabledevice.h>
#include <portabledeviceapi.h>
#include <wrl/client.h>

namespace phoneshrink::mtp::wpd {
using Microsoft::WRL::ComPtr;
inline constexpr int BlockSize = 64 * 1024;
inline constexpr ULONG Root = 0xffffffff;
inline constexpr ULONG GetStorageIds = 0x1004, GetStorageInfo = 0x1005, GetHandles = 0x1007, GetInfo = 0x1008,
                       GetValue = 0x9803, Read = 0x95c1, Write = 0x95c2, Truncate = 0x95c3, Begin = 0x95c4, End = 0x95c5;

[[noreturn]] inline void fail(Code c, QString message) { throw Failure{{c, std::move(message)}}; }
inline void alive(const Ticket &t) { if (*t) fail(Code::Cancelled, "已取消文件传输操作"); }
inline QString hex(quint32 n) { return QStringLiteral("0x%1").arg(n, 8, 16, QLatin1Char('0')); }
inline Code winError(HRESULT hr) {
    const quint32 code = quint32(hr);
    if (hr == HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED) || hr == HRESULT_FROM_WIN32(ERROR_NOT_READY) ||
        hr == HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE) || hr == HRESULT_FROM_WIN32(ERROR_DEV_NOT_EXIST) ||
        hr == HRESULT_FROM_WIN32(ERROR_GEN_FAILURE) || hr == HRESULT_FROM_WIN32(ERROR_BAD_UNIT) ||
        hr == HRESULT_FROM_WIN32(ERROR_SEM_TIMEOUT) || hr == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED) ||
        code == 0x80070651U /* ERROR_DEVICE_REMOVED */ || code == 0x800701B1U /* ERROR_NO_SUCH_DEVICE */ ||
        hr == RPC_E_DISCONNECTED || code == 0x80042003U) return Code::Disconnected;
    if (hr == HRESULT_FROM_WIN32(ERROR_BUSY) || hr == HRESULT_FROM_WIN32(ERROR_DISK_FULL) ||
        hr == STG_E_MEDIUMFULL || code == 0x8004200CU) return Code::Unavailable;
    if (hr == E_ACCESSDENIED || hr == STG_E_ACCESSDENIED) return Code::Permission;
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) || hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
        hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND) || code == 0x80042009U) return Code::NotFound;
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return Code::Cancelled;
    if (hr == E_NOTIMPL || hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) || code == 0x80042005U) return Code::Unsupported;
    return Code::Io;
}
inline void check(HRESULT hr, QStringView where) { if (FAILED(hr)) fail(winError(hr), where.toString() + ": " + hex(hr)); }
inline LPCWSTR wide(const QString &s) { return reinterpret_cast<LPCWSTR>(s.utf16()); }
inline QString ownString(LPWSTR raw) { const auto r = raw ? QString::fromWCharArray(raw) : QString{}; CoTaskMemFree(raw); return r; }
using ComCreateFn = HRESULT (WINAPI *)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID *);
ComCreateFn comCreateHook();
ComCreateFn setComCreateHook(ComCreateFn fn);
template<class T> ComPtr<T> create(REFCLSID cls, REFIID iid) {
    const auto fn = comCreateHook();
    ComPtr<T> p;
    check((fn ? fn : &::CoCreateInstance)(cls, nullptr, CLSCTX_INPROC_SERVER, iid, reinterpret_cast<void **>(p.GetAddressOf())), u"创建 WPD 组件");
    return p;
}
inline auto values() { return create<IPortableDeviceValues>(CLSID_PortableDeviceValues, IID_IPortableDeviceValues); }
inline auto variants() { return create<IPortableDevicePropVariantCollection>(CLSID_PortableDevicePropVariantCollection, IID_IPortableDevicePropVariantCollection); }
struct Variant {
    PROPVARIANT v{};
    ~Variant() { PropVariantClear(&v); }
    QString string() const { return v.vt == VT_LPWSTR && v.pwszVal ? QString::fromWCharArray(v.pwszVal) : QString{}; }
};
inline QString string(IPortableDeviceValues &p, REFPROPERTYKEY k) { LPWSTR raw = nullptr; p.GetStringValue(k, &raw); return ownString(raw); }
inline std::optional<quint64> large(IPortableDeviceValues &p, REFPROPERTYKEY k) {
    ULONGLONG n = 0; return SUCCEEDED(p.GetUnsignedLargeIntegerValue(k, &n)) ? std::optional{quint64(n)} : std::nullopt;
}
inline constexpr GUID ext{0x4d545058, 0x1a2e, 0x4106, {0xa3, 0x57, 0x77, 0x1e, 0x08, 0x19, 0xfc, 0x56}};
inline constexpr PROPERTYKEY supported{ext, 11}, noData{ext, 12}, openRead{ext, 13}, openWrite{ext, 14},
    readData{ext, 15}, writeData{ext, 16}, endData{ext, 17}, description{ext, 18},
    opcode{ext, 1001}, args{ext, 1002}, response{ext, 1003}, responseArgs{ext, 1004}, supportedCodes{ext, 1005},
    context{ext, 1006}, total{ext, 1007}, bytesToRead{ext, 1008}, bytesRead{ext, 1009},
    bytesToWrite{ext, 1010}, bytesWritten{ext, 1011}, buffer{ext, 1012}, descriptionValue{ext, 1014};
inline auto commandArgs(ULONG op, std::initializer_list<ULONG> params) {
    auto in = values(); const auto c = variants();
    for (const auto n : params) { PROPVARIANT arg{}; arg.vt = VT_UI4; arg.ulVal = n; check(c->Add(&arg), u"MTP 参数"); }
    check(in->SetUnsignedIntegerValue(opcode, op), u"MTP 操作码");
    check(in->SetIPortableDevicePropVariantCollectionValue(args, c.Get()), u"MTP 参数列表");
    return in;
}
inline auto call(IPortableDevice &d, REFPROPERTYKEY k, IPortableDeviceValues &in, bool readonly) {
    check(in.SetGuidValue(WPD_PROPERTY_COMMON_COMMAND_CATEGORY, k.fmtid), u"WPD 命令类别");
    check(in.SetUnsignedIntegerValue(WPD_PROPERTY_COMMON_COMMAND_ID, k.pid), u"WPD 命令");
    check(in.SetUnsignedIntegerValue(WPD_API_OPTION_IOCTL_ACCESS, readonly ? FILE_READ_ACCESS : FILE_READ_ACCESS | FILE_WRITE_ACCESS), u"WPD 权限");
    ComPtr<IPortableDeviceValues> out; check(d.SendCommand(0, &in, &out), u"WPD 发送命令");
    if (!out) fail(Code::Io, "WPD 未返回命令结果");
    HRESULT hr = E_UNEXPECTED; check(out->GetErrorValue(WPD_PROPERTY_COMMON_HRESULT, &hr), u"WPD 命令状态"); check(hr, u"WPD 驱动命令");
    return out;
}
inline void responseStatus(ULONG result, ULONG operation) {
    if (result == 0x2001) return;
    const auto code = result == 0x2003 ? Code::Disconnected :
        result == 0x200c ? Code::Unavailable :
        (result == 0x2005 || result == 0xa801 || result == 0xa80a ||
         (operation == GetHandles && (result == 0x2006 || result == 0x2014 || result == 0x201d))) ? Code::Unsupported :
        result == 0x2009 ? (operation == GetInfo ? Code::NotFound : Code::Identity) :
        result == 0x201f ? Code::Cancelled : result == 0x200f ? Code::Permission : Code::Io;
    fail(code, "MTP 响应 " + hex(result));
}
inline void status(IPortableDeviceValues &out, ULONG operation = 0) {
    ULONG result = 0; check(out.GetUnsignedIntegerValue(response, &result), u"MTP 响应"); responseStatus(result, operation);
}
inline void editCommand(IPortableDevice &d, ULONG op, std::initializer_list<ULONG> p) {
    status(*call(d, noData, *commandArgs(op, p).Get(), false).Get());
}
class Transfer {
    IPortableDevice &device;
    const ULONG operation;
    bool readOnly, finished = false;
    QString ctxt;
    auto params() const { auto in = values(); check(in->SetStringValue(context, wide(ctxt)), u"MTP 上下文"); return in; }
public:
    quint64 size = 0;
    Transfer(IPortableDevice &d, ULONG op, std::initializer_list<ULONG> p, quint64 maximum,
             const QByteArray *payload = nullptr, bool readonly = true) : device(d), operation(op), readOnly(readonly) {
        auto in = commandArgs(op, p);
        if (payload) check(in->SetUnsignedLargeIntegerValue(total, quint64(payload->size())), u"MTP 待发大小");
        const auto out = call(d, payload ? openWrite : openRead, *in.Get(), readOnly);
        ctxt = string(*out.Get(), context);
        if (ctxt.isEmpty()) {
            ULONG res = 0; if (SUCCEEDED(out->GetUnsignedIntegerValue(response, &res))) responseStatus(res, operation);
            fail(Code::Io, "MTP 缺少传输上下文");
        }
        if (!payload) {
            const auto n = large(*out.Get(), total);
            if (!n || *n > maximum || *n == 0xffffffff) { finish(); fail(Code::Io, "MTP 返回未知或超出范围的数据大小"); }
            size = *n;
        }
    }
    Transfer(const Transfer &) = delete;
    ~Transfer() { if (!finished) { try { finish(); } catch (const Failure &) {} } }
    ComPtr<IPortableDeviceValues> finish() {
        finished = true; const auto out = call(device, endData, *params().Get(), readOnly);
        status(*out.Get(), operation); return out;
    }
    QByteArray read(const Ticket &t) {
        QByteArray result;
        while (quint64(result.size()) < size) {
            alive(t);
            const ULONG n = ULONG(qMin<quint64>(BlockSize, size - quint64(result.size())));
            QByteArray empty(n, '\0'); auto in = params();
            check(in->SetUnsignedIntegerValue(bytesToRead, n), u"MTP 读取长度");
            check(in->SetBufferValue(buffer, reinterpret_cast<BYTE *>(empty.data()), n), u"MTP 读取缓冲");
            const auto out = call(device, readData, *in.Get(), readOnly);
            ULONG got = 0; DWORD actual = 0; BYTE *raw = nullptr;
            check(out->GetUnsignedIntegerValue(bytesRead, &got), u"MTP 已读长度");
            const auto hr = out->GetBufferValue(buffer, &raw, &actual);
            const bool valid = SUCCEEDED(hr) && raw && got && got <= n && actual >= got;
            if (valid) result.append(reinterpret_cast<const char *>(raw), got);
            CoTaskMemFree(raw);
            if (!valid) fail(Code::Io, "MTP 回读数据或长度无效");
        }
        return result;
    }
    bool write(const QByteArray &block, const Ticket &t = {}) {
        qsizetype sent = 0;
        while (sent < block.size()) {
            if (t) alive(t);
            const ULONG n = ULONG(block.size() - sent);
            auto in = params();
            check(in->SetUnsignedIntegerValue(bytesToWrite, n), u"MTP 写入长度");
            check(in->SetBufferValue(buffer, const_cast<BYTE *>(reinterpret_cast<const BYTE *>(block.constData() + sent)), n), u"MTP 写入缓冲");
            const auto out = call(device, writeData, *in.Get(), false);
            ULONG got = 0;
            if (FAILED(out->GetUnsignedIntegerValue(bytesWritten, &got)) || got == 0 || got > n) return false;
            sent += qsizetype(got);
        }
        return true;
    }
};
inline QByteArray nativeRead(IPortableDevice &d, ULONG op, std::initializer_list<ULONG> p, const Ticket &t, quint64 limit = BlockSize, bool readonly = true) {
    alive(t); Transfer data(d, op, p, limit, nullptr, readonly); const auto result = data.read(t); data.finish(); alive(t); return result;
}
template<class T> T le(QByteArrayView p, qsizetype at) {
    if (at < 0 || at > p.size() - qsizetype(sizeof(T))) fail(Code::Io, "MTP 属性数据过短");
    quint64 n = 0; for (size_t i = 0; i < sizeof(T); ++i) n |= quint64(quint8(p[at + i])) << (8 * i); return T(n);
}
inline QString nativeString(QByteArrayView p, qsizetype &pos) {
    const auto chars = le<quint8>(p, pos++); if (!chars) return {};
    if (pos + 2 * chars > p.size() || le<quint16>(p, pos + 2 * (chars - 1)) != 0) fail(Code::Io, "MTP 字符串损坏");
    QString out; for (int i = 0; i < chars - 1; ++i) out += QChar(le<quint16>(p, pos + 2 * i)); pos += 2 * chars; return out;
}
inline QVector<quint32> handles(QByteArrayView p) {
    const auto n = le<quint32>(p, 0);
    if (quint64(p.size()) != 4 + 4 * quint64(n)) fail(Code::Io, "MTP 句柄列表长度不符");
    QVector<quint32> out; out.reserve(n); for (quint32 i = 0; i < n; ++i) out << le<quint32>(p, 4 + 4 * qsizetype(i)); return out;
}
}
