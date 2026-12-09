#include "mtp/transaction.h"
#include <QElapsedTimer>
#include <QUuid>
#include <algorithm>

namespace phoneshrink::mtp {
using namespace queue;
namespace {
using Kind = MtpCheckpointKind;
std::optional<WriteFormat> formatOf(const MtpSnapshot &s) {
    const auto c = QUuid(s.format);
    if (s.originalName.endsWith(".mp4", Qt::CaseInsensitive) && c == QUuid("{B9820000-AE6C-4804-98BA-C57B46965FE7}")) return WriteFormat::Mp4;
    const auto f = imageFormat(s.originalName.toUtf8());
    if (f == image::Format::Jpeg && (c == QUuid("{38010000-AE6C-4804-98BA-C57B46965FE7}") || c == QUuid("{38080000-AE6C-4804-98BA-C57B46965FE7}"))) return WriteFormat::Jpeg;
    if (f == image::Format::Png && c == QUuid("{380B0000-AE6C-4804-98BA-C57B46965FE7}")) return WriteFormat::Png;
    return {};
}
[[noreturn]] void failWith(Code c, QString reason) { throw Failure{{c, std::move(reason)}}; }
QByteArray readLocal(VerifiedFile &file, quint64 at, int count) {
    auto out = file.read(qint64(at), count);
    if (out.size() != count) failWith(Code::Io, "已锁定的电脑原件或成品无法完整读取");
    return out;
}
void matchVisible(Edit &edit, VerifiedFile &file, const MtpWriter::Progress &onProgress = {}) {
    quint64 at = 0, expected = quint64(file.stamp().bytes);
    QElapsedTimer clock; clock.start();
    if (onProgress) onProgress(0, expected);
    edit.streamVisible([&](const QByteArray &block) {
        if (block.size() > Edit::MaxChunk * 4 || quint64(block.size()) > expected - at || block != readLocal(file, at, int(block.size())))
            failWith(Code::Identity, "普通文件传输视图回读与已验证电脑文件不符");
        at += quint64(block.size());
        if (onProgress && (at == expected || clock.elapsed() >= 150)) {
            clock.restart();
            onProgress(at, expected);
        }
    });
    if (at != expected) failWith(Code::Io, "普通文件传输视图回读不完整");
}
void verifyRemoteFile(Driver &d, const MtpDeviceRef &device, const MtpSnapshot &entry, VerifiedFile &local,
                      const Ticket &t, const MtpWriter::Progress &onProgress = {}) {
    if (!entry.valid() || entry.bytes != quint64(local.stamp().bytes))
        failWith(Code::Identity, "新建手机副本大小或身份与本地成品不符");
    qint64 at = 0;
    const qint64 expected = local.stamp().bytes;
    QElapsedTimer clock; clock.start();
    if (onProgress) onProgress(0, quint64(expected));
    d.streamCopyReadback(device, entry, t, [&](const QByteArray &data) {
        if (data.isEmpty() || data.size() > expected - at || data != local.read(at, int(data.size())))
            failWith(Code::Identity, "MTP 回读内容与电脑文件不符");
        at += data.size();
        if (onProgress && (at == expected || clock.elapsed() >= 150)) {
            clock.restart();
            onProgress(quint64(at), quint64(expected));
        }
    });
    if (at != expected) failWith(Code::Identity, "MTP 回读未达到完整字节数");
}
void recordPoint(const Library::OwnerCall &owner, const MtpWriter::Record &record, const MtpCheckpoint &point) {
    if (!owner([record, point] { return record(point); })) failWith(Code::Io, "无法保存写回检查点，已停止改变手机内容");
}
MtpWriteResult transact(Edit &edit, const MtpWriteRequest &r, const MtpWriter::Record &record,
                        const Library::OwnerCall &owner, const MtpWriter::Phase &phase,
                        const MtpWriter::Progress &onProgress, const MtpWriter::PublishIntent &intent,
                        bool &mutated, const std::shared_ptr<std::atomic_bool> &activeMutated) {
    const auto start = r.checkpoint ? r.checkpoint->observed : r.origin.file;
    const auto original = quint64(r.original.bytes), candidate = quint64(r.candidate.bytes);
    const auto current = edit.observe();
    const bool armed = r.checkpoint && r.checkpoint->armed();
    const bool hasCheckpoint = r.checkpoint.has_value();
    if (!current.valid() || !(hasCheckpoint ? current.sameEditIdentity(start) : current.matchesFrozen(start)))
        failWith(Code::Identity, "手机对象身份或当前快照不符，不按同名认领");
    auto &target = r.rollback ? *r.lockedOriginal : *r.lockedCandidate;
    const auto terminal = r.rollback ? Kind::Restored : Kind::Installed;
    const auto desired = r.rollback ? original : candidate;
    const auto finish = [&](const MtpSnapshot &seen) {
        if (!seen.valid() || !seen.sameLocation(r.origin.file) || seen.bytes != desired)
            failWith(Code::Identity, "写回后的目录、原名、格式或大小无法核对");
        matchVisible(edit, target, onProgress);
        const MtpCheckpoint receipt{seen, desired, terminal, 0};
        if (!r.checkpoint || receipt != *r.checkpoint) recordPoint(owner, record, receipt);
        return MtpWriteResult{r.rollback ? MtpWriteStatus::RolledBack : MtpWriteStatus::Verified, {}, seen};
    };
    if (r.rollback && !armed && current.bytes == original && current.matchesFrozen(r.origin.file)) return finish(current);
    if (r.checkpoint && (r.checkpoint->kind == terminal || (!r.rollback && r.checkpoint->truncatePending)) && current.bytes == desired) return finish(current);
    const auto growth = desired > current.bytes ? desired - current.bytes : 0;
    if (edit.freeBytes() < growth) failWith(Code::Unavailable, "手机存储卷无法容纳写入所需字节；电脑备份仍在");
    Kind planKind = Kind::Replacing; quint64 verifiedPrefix = 0, previousCandidate = 0;
    if (r.rollback) {
        if (r.checkpoint && (r.checkpoint->kind == Kind::Installed || r.checkpoint->truncatePending || current.bytes == candidate))
            planKind = Kind::RestoringCandidate;
        else if (r.checkpoint && (r.checkpoint->kind == Kind::RestoringCandidate || r.checkpoint->kind == Kind::RestoringPartial)) {
            planKind = r.checkpoint->kind; verifiedPrefix = r.checkpoint->verifiedPrefix; previousCandidate = r.checkpoint->previousCandidatePrefix;
        } else {
            planKind = Kind::RestoringPartial;
            previousCandidate = r.checkpoint ? qMax<quint64>(1, qMin(candidate, r.checkpoint->verifiedPrefix ? r.checkpoint->verifiedPrefix : r.checkpoint->pendingThrough)) : candidate;
        }
    } else if (r.checkpoint && r.checkpoint->kind == Kind::Replacing) verifiedPrefix = r.checkpoint->verifiedPrefix;
    if (!r.recovery && intent) {
        if (!owner([intent] { return intent(); })) failWith(Code::Io, "无法保存写回意图，已停止改变手机内容");
    }
    const MtpCheckpoint preWrite{current, verifiedPrefix, planKind, previousCandidate, desired};
    if (!armed || r.checkpoint->kind != planKind || r.checkpoint->pendingThrough < desired) recordPoint(owner, record, preWrite);
    struct EditGuard { Edit &e; bool active = false; ~EditGuard() { if (active) e.abort(); } } guard{edit};
    mutated = true;
    activeMutated->store(true, std::memory_order_release);
    edit.begin(); guard.active = true;
    QElapsedTimer clock; clock.start();
    if (onProgress) onProgress(0, desired);
    for (quint64 at = 0; at < desired;) {
        const auto n = int(qMin<quint64>(Edit::MaxChunk, desired - at));
        (void)edit.write(at, readLocal(target, at, n));
        at += quint64(n);
        if (onProgress && (at == desired || clock.elapsed() >= 150)) {
            clock.restart();
            onProgress(at, desired);
        }
    }
    if (current.bytes > desired) edit.truncate(desired);
    edit.end(); guard.active = false;
    if (phase) owner([phase] { phase("核对写回文件 · 单次完整回读"); return true; });
    return finish(edit.observe());
}
}
TransactionWriter::TransactionWriter(Library &connection, bool allowWrites) : library(connection), writable(allowWrites) {}
TransactionWriter::~TransactionWriter() {
    alive->store(false, std::memory_order_release);
    Library::cancel(*operation);
}
void TransactionWriter::stop() {
    if (*operation && !activeMutated->load(std::memory_order_acquire))
        Library::cancel(*operation);
}
bool TransactionWriter::accepts(const MtpDeviceRef &d, const MtpSnapshot &o, MediaKind k) const { return o.valid() && permitted(d, o, k, true); }
bool TransactionWriter::permitsBrowse(const MtpDeviceRef &d, const MtpSnapshot &o, MediaKind k) const { return permitted(d, o, k, false); }
bool TransactionWriter::permitsCopyBrowse(const MtpOrigin &e) const {
    return writable && library.current(e.device) && !e.file.object.volumePuid.isEmpty() &&
           !e.file.object.parentPuid.isEmpty();
}
QString TransactionWriter::copyIssue(const MtpOrigin &entry, const QString &extension) const {
    if (!entry.file.valid()) return "原对象缺少可复核的 MTP 持久标识";
    if (!writable) return "当前文件传输模式为只读，无法新建手机副本";
    if (!permitsCopyBrowse(entry)) return "当前文件所在目录不支持通过文件传输新建副本";
    if (!QStringList{".mp4", ".webp", ".jpg", ".jpeg", ".png"}.contains(extension.toLower()))
        return "此输出格式暂不支持通过文件传输新建副本，可改为保存到电脑";
    return {};
}
void TransactionWriter::publish(const Job &j, std::shared_ptr<VerifiedFile> original, std::shared_ptr<VerifiedFile> candidate,
                                PublishRecord record, PublishDone done, Phase phase, PublishIntent intent) {
    publishTracked(j, std::move(original), std::move(candidate), std::move(record), std::move(done), std::move(phase), std::move(intent), {});
}
void TransactionWriter::publishTracked(const Job &j, std::shared_ptr<VerifiedFile> original, std::shared_ptr<VerifiedFile> candidate,
                                       PublishRecord record, PublishDone done, Phase phase, PublishIntent intent, Progress progress) {
    if (*operation || !j.mtp || !validPhoneTarget(j) || (!j.writePhase && !intent) || j.phoneTarget->retireSource ||
        !record || (original && original->stamp() != j.original) || !candidate || candidate->stamp() != j.asset) {
        done({"MTP 副本事务、电脑原件或成品身份不可用", false, GalleryRefresh::NotAttempted, false, {}, {}, !j.writePhase}); return;
    }
    if (j.writePhase == 1 && j.phoneTarget->receipt.isEmpty()) { done({"上次文件传输新建副本未取得对象回执；不按同名认领、覆盖或重复创建", false, GalleryRefresh::NotAttempted, false, {}, {}, false}); return; }
    if (!library.current(j.mtp->device)) { done({"请重连原设备以继续新建手机副本", true, GalleryRefresh::NotAttempted, false, {}, {}, !j.writePhase}); return; }
    if (const auto issue = copyIssue(*j.mtp, phoneExtension(j)); !issue.isEmpty()) { done({issue, false, GalleryRefresh::NotAttempted, false, {}, {}, !j.writePhase}); return; }
    if (phase) phase("文件传输 · 新建手机副本");
    auto mutated = std::make_shared<bool>(j.writePhase != 0);
    activeMutated->store(j.writePhase != 0, std::memory_order_release);
    auto live = alive;
    auto mutFlag = activeMutated;
    *operation = library.copyTracked(*j.mtp, [j, candidate, record, phase, intent, progress, mutated, mutFlag, live](Driver &d, const Ticket &t, const Library::OwnerCall &owner, const Library::PostCall &post) {
        auto guarded = [live, &owner](std::function<bool()> fn) {
            return owner([live, fn = std::move(fn)] { return live->load(std::memory_order_acquire) && fn(); });
        };
        const MtpWriter::Progress postProgress = progress
            ? MtpWriter::Progress([live, &post, progress](quint64 doneBytes, quint64 totalBytes) {
                post([live, progress, doneBytes, totalBytes] {
                    if (live->load(std::memory_order_acquire)) progress(doneBytes, totalBytes);
                });
            })
            : MtpWriter::Progress{};
        auto target = fromPhoneObjectReceipt(j.phoneTarget->receipt);
        if (!target) {
            if (*mutated) failWith(Code::Identity, "上次新建副本尚未取得对象回执；不按同名认领、覆盖或重复创建");
            const auto beforeCreate = [&] {
                if (phase && !guarded([&] { phase("文件传输 · 排他新建副本"); return true; })) return false;
                if (intent && !guarded([&] { return intent(); })) return false;
                *mutated = true;
                mutFlag->store(true, std::memory_order_release);
                return true;
            };
            target = d.createCopy(*j.mtp, j.phoneTarget->name, *candidate, t, beforeCreate, postProgress);
            auto binding = j; binding.writePhase = 1; binding.phoneTarget->receipt = phoneObjectReceipt(*target);
            if (!validPhoneTarget(binding)) failWith(Code::Identity, "新对象的位置、格式或身份无效；不按同名认领");
            if (!guarded([&] { return record(binding.phoneTarget->receipt); })) failWith(Code::Cancelled, "新对象未登记；不按同名认领或覆盖");
        }
        if (phase && !guarded([&] { phase("核对写入文件 · 单次回读验证"); return true; })) failWith(Code::Cancelled, "未确认回读");
        verifyRemoteFile(d, j.mtp->device, *target, *candidate, t, postProgress);
    }, [state = operation, mutFlag, live, mutated, done = std::move(done)](Status s) {
        state->reset();
        mutFlag->store(false, std::memory_order_release);
        if (!live->load(std::memory_order_acquire)) return;
        done({s.detail, s.code == Code::Disconnected || s.code == Code::Cancelled, GalleryRefresh::NotAttempted, s.code == Code::Identity, {}, {}, !s.ok() && !*mutated});
    });
}
bool TransactionWriter::permitted(const MtpDeviceRef &device, const MtpSnapshot &object, MediaKind kind, bool) const {
    if (!writable || !library.current(device) || !object.bytes) return false;
    const auto fmt = formatOf(object);
    if (!fmt || ((*fmt == WriteFormat::Mp4) != (kind == MediaKind::Video)) || (kind == MediaKind::Image && object.bytes > imageInputMax)) return false;
    return library.supportsInPlaceEdit(device) && !object.object.volumePuid.isEmpty() && !object.object.parentPuid.isEmpty();
}
void TransactionWriter::run(MtpWriteRequest request, Record record, Done done, Phase phase) {
    runTracked(std::move(request), std::move(record), std::move(done), std::move(phase), {}, {});
}
void TransactionWriter::runTracked(MtpWriteRequest request, Record record, Done done, Phase phase, Progress progress, PublishIntent intent) {
    const auto fail = [&](MtpWriteStatus s, QString detail, bool untouched = false) { done({s, std::move(detail), {}, untouched}); };
    const auto kind = request.origin.file.originalName.endsWith(".mp4", Qt::CaseInsensitive) ? MediaKind::Video : MediaKind::Image;
    if (*operation) { fail(MtpWriteStatus::Unavailable, "另一项手机写回尚未完成", !request.recovery); return; }
    if (!library.current(request.origin.device)) { fail(MtpWriteStatus::Paused, "请重连原设备并确认继续", !request.recovery); return; }
    if (!accepts(request.origin.device, request.origin.file, kind)) { fail(MtpWriteStatus::Unavailable, "当前设备、存储卷或格式不支持通过文件传输原位写回", !request.recovery); return; }
    const bool restoring = request.checkpoint && (request.checkpoint->kind == Kind::RestoringCandidate || request.checkpoint->kind == Kind::RestoringPartial || request.checkpoint->kind == Kind::Restored);
    if (request.jobId.isEmpty() || request.attempt.isEmpty() || !record || !request.lockedOriginal || !request.lockedCandidate ||
        request.original != request.lockedOriginal->stamp() || request.candidate != request.lockedCandidate->stamp() ||
        request.original.bytes != qint64(request.origin.file.bytes) || request.candidate.bytes >= request.original.bytes ||
        request.candidate.digest == request.original.digest || ((request.checkpoint || request.rollback) && !request.recovery) || (restoring && !request.rollback)) {
        fail(MtpWriteStatus::Attention, "写回意图、电脑材料或恢复记录无法核对", !request.recovery); return;
    }
    auto binding = request.origin;
    if (request.checkpoint) binding.file = request.checkpoint->observed;
    const bool journaled = request.checkpoint.has_value(), wasRecovery = request.recovery;
    auto result = std::make_shared<MtpWriteResult>(); auto mutated = std::make_shared<bool>(request.recovery);
    activeMutated->store(request.recovery, std::memory_order_release);
    auto live = alive;
    auto mutFlag = activeMutated;
    if (phase) phase(request.rollback ? "文件传输 · 核对并恢复手机原件" : "文件传输 · 核对原对象并写回");
    *operation = library.editTracked(std::move(binding),
        [request = std::move(request), record = std::move(record), result, mutated, mutFlag, phase = std::move(phase), progress = std::move(progress), intent = std::move(intent), live](Edit &edit, const Library::OwnerCall &call, const Library::PostCall &post) {
            const Library::OwnerCall guarded = [live, &call](std::function<bool()> fn) {
                return call([live, fn = std::move(fn)] { return live->load(std::memory_order_acquire) && fn(); });
            };
            const MtpWriter::Progress postProgress = progress
                ? MtpWriter::Progress([live, &post, progress](quint64 doneBytes, quint64 totalBytes) {
                    post([live, progress, doneBytes, totalBytes] {
                        if (live->load(std::memory_order_acquire)) progress(doneBytes, totalBytes);
                    });
                })
                : MtpWriter::Progress{};
            *result = transact(edit, request, record, guarded, phase, postProgress, intent, *mutated, mutFlag);
        }, [state = operation, mutFlag, live, result, mutated, wasRecovery, done = std::move(done)](Status s) {
            state->reset();
            mutFlag->store(false, std::memory_order_release);
            if (!live->load(std::memory_order_acquire)) return;
            if (!s.ok()) {
                const auto st = s.code == Code::Disconnected || s.code == Code::Cancelled || s.code == Code::Unavailable ? MtpWriteStatus::Paused : MtpWriteStatus::Attention;
                done({st, s.detail + "；电脑原件与成品保留", {}, !wasRecovery && !*mutated});
            } else done(std::move(*result));
        }, journaled);
}
}
