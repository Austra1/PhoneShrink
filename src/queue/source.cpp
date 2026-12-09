#include "queue/source.h"
#include "contracts/media_types.h"
#include "device/adb.h"
#include "device/protocol.h"
#include "queue/files.h"
#include "queue/nonroot_replace.h"
#include "runtime/local_path.h"
#include <QDir>
#include <QFileInfo>
#include <windows.h>

namespace phoneshrink::queue {
namespace {
using namespace Qt::StringLiterals;
bool lostUsb(const ToolResult &r) { return !r.ok() && adbLinkLost(shellDiagnostics(r.err)); }
bool isHexChars(const QByteArray &s, qsizetype pos, qsizetype len) {
    if (pos + len > s.size()) return false;
    for (qsizetype i = pos; i < pos + len; ++i)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') || (s[i] >= 'A' && s[i] <= 'F'))) return false;
    return true;
}
} // namespace

bool isPublicStorageRoot(const QByteArray &root) {
    if (root == "/storage/self/primary") return true;
    if (const QByteArray p = "/storage/emulated/"; root.startsWith(p) && root.size() > p.size() && root.size() <= p.size() + 10) {
        for (qsizetype i = p.size(); i < root.size(); ++i) if (root[i] < '0' || root[i] > '9') return false;
        return true;
    }
    if (!root.startsWith("/storage/")) return false;
    const auto vol = root.mid(9);
    if (vol.size() == 9 && vol[4] == '-' && isHexChars(vol, 0, 4) && isHexChars(vol, 5, 4)) return true;
    return vol.size() == 36 && vol[8] == '-' && vol[13] == '-' && vol[18] == '-' && vol[23] == '-' &&
           isHexChars(vol, 0, 8) && isHexChars(vol, 9, 4) && isHexChars(vol, 14, 4) && isHexChars(vol, 19, 4) && isHexChars(vol, 24, 12);
}

bool publicStorageSource(const FileObservation &f) {
    if (f.directory || !isPublicStorageRoot(f.root) || !inRoot(f.path, f.root) || f.path == f.root ||
        f.path.size() >= 4096 || !f.bytes || !f.inode || f.mtimeText.isEmpty()) return false;
    const auto rel = f.path.mid(f.root.size() + 1);
    if (isPrunedRelativePath(rel)) return false;
    for (const auto &seg : rel.split('/'))
        if (seg.isEmpty() || seg.size() > 255 || seg.startsWith('.') || seg.contains('\n') || seg.contains('\r')) return false;
    return true;
}

bool phoneDevice(const DeviceRef &d) { return d.state == Connection::Ready && !d.serial.isEmpty() && !d.sessionId.isEmpty() && d.transportId != 0; }
bool phoneCandidate(const DeviceRef &d, const FileObservation &f) { return phoneDevice(d) && publicStorageSource(f) && isVideoExtension(pathExtension(f.path)); }
bool phoneImageCandidate(const DeviceRef &d, const FileObservation &f) { return phoneDevice(d) && publicStorageSource(f) && f.bytes <= imageInputMax && isImageExtension(pathExtension(f.path)); }

QByteArray directoryProbe(const FileObservation &source, const QByteArray &expectedAnchor,
                          const QByteArray &recoveryOriginalHash) {
    const auto dir = source.path.left(source.path.lastIndexOf('/'));
    const auto expectedFile = QByteArray::number(source.bytes) + '|' + QByteArray::number(source.mtimeSeconds) + '|' +
                              QByteArray::number(source.dev) + '|' + QByteArray::number(source.inode) + '|' + source.mtimeText;
    QByteArray cmd = "export PATH=/system/bin LC_ALL=C\ndir=" + quotePath(dir) + "\np=" + quotePath(source.path) +
                     "\nr=$(readlink -fn \"$dir\" && printf .) && [ \"$r\" = \"$dir.\" ] && [ -d \"$dir\" ] && [ ! -L \"$dir\" ] || exit 45\n"
                     "a=$(stat -c '%d:%i' \"$dir\") || exit 42\n";
    if (!recoveryOriginalHash.isEmpty()) {
        cmd += "sha() { v=$(sha256sum < \"$1\") || return 1; printf '%s' \"${v%% *}\"; }\n"
               "rf=$(readlink -fn \"$p\" && printf .) && [ \"$rf\" = \"$p.\" ] && [ -f \"$p\" ] && [ ! -L \"$p\" ] || exit 47\n"
               "if [ \"$(stat -c '%s|%Y|%d|%i|%y' \"$p\")\" != " + quotePath(expectedFile) + " ]; then\n"
               "  [ \"$(stat -c %s \"$p\")\" = " + QByteArray::number(source.bytes) +
               " ] && [ \"$(sha \"$p\")\" = " + quotePath(recoveryOriginalHash) + " ] || exit 47\n"
               "fi\nprintf '%s\\n' \"$a\"\n";
        return cmd;
    }
    if (!expectedAnchor.isEmpty()) cmd += "[ \"$a\" = " + quotePath(expectedAnchor) + " ] || exit 45\n";
    return cmd + "rf=$(readlink -fn \"$p\" && printf .) && [ \"$rf\" = \"$p.\" ] && [ -f \"$p\" ] && [ ! -L \"$p\" ] && "
                 "[ \"$(stat -c '%s|%Y|%d|%i|%y' \"$p\")\" = " + quotePath(expectedFile) + " ] || exit 47\nprintf '%s\\n' \"$a\"\n";
}

PhoneSource::PhoneSource(AdbService &a, Access mode)
    : adb(a), access(mode), writer(supportsReplace() ? std::make_unique<NonRootReplace>(a) : nullptr) {}
PhoneSource::~PhoneSource() {
    stopping = true;
    ++freezeSequence;
    auto dropDone = std::exchange(done, {});
    auto dropFreeze = std::exchange(freezeDone, {});
    auto dropProgress = std::exchange(progress, {});
    if (command) command->cancel();
    if (freezeCommand) freezeCommand->cancel();
    writer.reset();
}

bool PhoneSource::current(const DeviceRef &d) const { return adb.current(d); }
bool PhoneSource::bindDevice(DeviceRef &d, bool /*requireModel*/) const {
    if (d.serial.isEmpty()) return false;
    if (current(d)) return true;
    const DeviceRef *match = nullptr;
    for (const auto &now : adb.devices) {
        if (now.serial != d.serial || now.sessionId.isEmpty() || !current(now)) continue;
        if (!d.model.isEmpty() && !now.model.isEmpty() && now.model != d.model) continue;
        if (match) return false;
        match = &now;
    }
    if (!match) return false;
    d = *match;
    return true;
}
bool PhoneSource::bindForRead(DeviceRef &d) const { return bindDevice(d, false); }
bool PhoneSource::bindForReplace(DeviceRef &d) const { return supportsReplace() && bindDevice(d, false); }

bool PhoneSource::imageWriteAccepted(const DeviceRef &d, const FileObservation &f, image::Format format) const {
    if (!supportsReplace() || !phoneImageCandidate(d, f) || !current(d)) return false;
    const auto srcFmt = imagePathFormat(f.path);
    return (srcFmt == image::Format::Jpeg || srcFmt == image::Format::Png || srcFmt == image::Format::WebP) && srcFmt == format;
}

void PhoneSource::freezeDirectory(const DeviceRef &device, const FileObservation &file, AnchorDone cb) {
    if (!current(device) || !publicStorageSource(file)) { cb(u"原目录不在受支持的手机公共目录内"_s, {}); return; }
    const auto seq = ++freezeSequence;
    if (auto prior = freezeCommand) { freezeCommand = nullptr; prior->cancel(); }
    if (auto prevCb = std::exchange(freezeDone, {})) prevCb(u"已中止原目录绑定"_s, {});
    freezeDone = std::move(cb);
    const QPointer<PhoneSource> self(this);
    freezeCommand = adb.shell(device, directoryProbe(file), 10000, [self, seq](ToolResult r) {
        if (!self || seq != self->freezeSequence) return;
        self->freezeCommand = nullptr;
        auto finished = std::exchange(self->freezeDone, {});
        if (!finished) return;
        const auto anchor = r.out.trimmed();
        if (!r.ok() || !validWriteAnchor(anchor)) finished(u"无法绑定原目录或原文件身份；请刷新并重新选择"_s, {});
        else finished({}, anchor);
    });
}

QString PhoneSource::placementIssue(const DeviceRef &device, const FileObservation &file, const QString &extension, bool) const {
    if (!supportsReplace()) return u"当前连接为只读模式，无法写回手机"_s;
    if (!current(device) || !phoneDevice(device) || !publicStorageSource(file)) return u"当前手机或目录不在受支持的公共存储目录内"_s;
    if (!QStringList{u".mp4"_s, u".jpg"_s, u".jpeg"_s, u".png"_s, u".webp"_s}.contains(extension.toLower()))
        return u"此输出格式暂不支持直接写回手机原目录，可改为保存到电脑"_s;
    return {};
}

void PhoneSource::publish(const Job &j, const QString &path, MtpWriter::PublishRecord mark, Done cb, Phase phase,
                          MtpWriter::PublishIntent intent) {
    publishTracked(j, path, std::move(mark), std::move(cb), std::move(phase), std::move(intent), {});
}
void PhoneSource::publishTracked(const Job &j, const QString &path, MtpWriter::PublishRecord mark, Done cb, Phase phase,
                                 MtpWriter::PublishIntent intent, Progress onProgress) {
    if (j.mtp || !validPhoneTarget(j) || !writer) { cb({u"原目录手机事务无效"_s, false, GalleryRefresh::NotAttempted, false, {}, {}, !j.writePhase}); return; }
    if (const auto issue = placementIssue(j.device, j.source, phoneExtension(j), j.phoneTarget->retireSource); !issue.isEmpty()) {
        cb({issue, !current(j.device), GalleryRefresh::NotAttempted, false, {}, {}, !j.writePhase}); return;
    }
    writer->publishCopy(j, path, std::move(mark), std::move(cb), std::move(phase), std::move(intent), std::move(onProgress));
}

void PhoneSource::replace(const Job &j, const QString &path, Done cb, Phase phase) {
    replaceTracked(j, path, std::move(cb), std::move(phase), {});
}
void PhoneSource::replaceTracked(const Job &j, const QString &path, Done cb, Phase phase, Progress onProgress) {
    if (!supportsReplace() || !writer) { cb({u"当前连接为只读模式，不写回手机"_s, false, GalleryRefresh::NotAttempted, false, {}, {}, !j.writeRecovery}); return; }
    if (j.mtp) { cb({u"文件传输任务不能交给 USB 调试"_s, false, GalleryRefresh::NotAttempted, false, {}, {}, !j.writeRecovery}); return; }
    if (j.isImage() && (!imageCommitRecord(j) || !imageWriteAccepted(j.device, j.source, imageOutputFormat(j)))) {
        cb({u"当前设备或图片格式不支持写回，或图片提交记录无效；未写手机"_s, !current(j.device), GalleryRefresh::NotAttempted, false, {}, {}, !j.writeRecovery});
        return;
    }
    writer->run(j, path, std::move(cb), std::move(phase), std::move(onProgress));
}

void PhoneSource::pull(const Job &j, const QString &path, Done cb) { pullTracked(j, path, std::move(cb), {}); }
void PhoneSource::pullTracked(const Job &j, const QString &path, Done cb, Progress onProgress) {
    if (j.mtp) { cb({u"文件传输任务不能交给 USB 调试"_s}); return; }
    if (done || command) { QMetaObject::invokeMethod(this, [cb = std::move(cb)] { cb({u"前一项 USB 拉取尚未结束"_s}); }, Qt::QueuedConnection); return; }
    item = j; local = path; done = std::move(cb); progress = std::move(onProgress); stopping = false;
    check(false);
}

bool PhoneSource::stagingCancelable() const { return writer && writer->stagingCancelable(); }
bool PhoneSource::cancelStaging() { return writer && writer->cancelStaging(); }
void PhoneSource::stop() {
    stopping = true; ++freezeSequence;
    if (auto p = freezeCommand) { freezeCommand = nullptr; p->cancel(); }
    if (auto cb = std::exchange(freezeDone, {})) cb(u"已中止原目录绑定"_s, {});
    if (command) command->cancel();
    if (writer) writer->cancelStaging();
}
void PhoneSource::finish(PullResult r) {
    command = nullptr;
    progress = {};
    if (auto cb = std::exchange(done, {})) cb(std::move(r));
}

void PhoneSource::check(bool after) {
    if (!current(item.device)) { finish({u"设备已断开；连接同一手机后继续"_s, true}); return; }
    const QPointer<PhoneSource> self(this);
    command = adb.shell(item.device, inspectCommand(item.source.path), 10000, [self, after](ToolResult r) {
        if (!self || !self->done) return;
        auto &s = *self;
        if (s.stopping) { s.finish({u"已中止拉取"_s}); return; }
        if (!s.current(s.item.device) || lostUsb(r)) { s.finish({u"设备在拉取期间断开"_s, true}); return; }
        if (r.timedOut) { s.finish({u"复查手机源文件超时；请检查 USB 连接和设备状态后重试"_s}); return; }
        if (!r.ok() && (adbPermissionDenied(shellDiagnostics(r.err)) || (r.normal && r.code == 13))) { s.finish({u"手机拒绝读取源文件信息（权限不足）"_s}); return; }
        const auto &f = s.item.source;
        const auto actual = r.ok() ? parseStat(f.root, f.path, r.out) : std::nullopt;
        if (!actual || *actual != f) {
            s.finish({r.ok() ? u"源文件快照已变化；请重新扫描并入队"_s : u"无法复查手机源文件；请检查设备与路径"_s}); return;
        }
        if (after) { s.finish({}); return; }
        const bool longPath = QDir::toNativeSeparators(QDir::cleanPath(QDir::fromNativeSeparators(s.local))).size() >= MAX_PATH - 1;
        s.command = s.adb.pull(s.item.device, QString::fromUtf8(f.path), s.local, true, [self, longPath](ToolResult transfer) {
            if (!self || !self->done) return;
            auto &s = *self;
            if (s.stopping) { s.finish({u"已中止拉取"_s}); return; }
            const qint64 n = QFileInfo(runtime::fileApiPath(s.local)).size();
            if (!transfer.ok() || n <= 0 || quint64(n) != s.item.source.bytes) {
                s.finish({transfer.timedOut ? u"拉取等待超时；请检查数据线和设备状态后重试"_s : u"未完整拉取源文件；请检查 USB 连接和源文件"_s,
                          !s.current(s.item.device) || lostUsb(transfer)});
                return;
            }
            if (longPath) { if (const auto mtime = adbModificationTime(s.item.source)) setModificationTime(s.local, *mtime); }
            s.check(true);
        }, 300000, [self](quint64 doneBytes) {
            if (!self || !self->done || self->stopping || !self->progress) return;
            const quint64 total = self->item.inputBytes();
            self->progress(total ? qMin(doneBytes, total) : doneBytes, total);
        });
    });
}
}
