#include "queue/nonroot_replace.h"
#include "device/protocol.h"
#include "runtime/layout.h"
#include "runtime/local_path.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QtConcurrent>
#include <algorithm>

namespace phoneshrink::queue {
namespace {
using namespace Qt::StringLiterals;
QByteArray num(qint64 n) { return QByteArray::number(n); }
QByteArray var(const char *name, const QByteArray &s) { return QByteArray(name) + '=' + quotePath(s) + '\n'; }
QByteArray mediaScanCmd(const QByteArray &pathVar, const QByteArray &uriVar) {
    return "(out=$(content call --uri content://media/ --method scan_file --arg \"$" + pathVar +
           "\" 2>/dev/null); case \"$out\" in *'Result: Bundle'*) true;; *) "
           "am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d \"$" + uriVar +
           "\" >/dev/null 2>&1;; esac)";
}
bool hexDigest(const QByteArray &s) {
    return s.size() == 64 && std::all_of(s.cbegin(), s.cend(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
QByteArray readHelperFile(const QString &path) {
    const QString api = runtime::fileApiPath(path);
    if (QFileInfo(api).isSymLink()) return {};
    QFile executable(api);
    if (!executable.open(QIODevice::ReadOnly) || executable.size() <= 0 || executable.size() > 1024 * 1024) return {};
    return QCryptographicHash::hash(executable.readAll(), QCryptographicHash::Sha256).toHex();
}
const QByteArray kEnvCheck = R"sh(
export PATH=/system/bin LC_ALL=C
umask 077
uid=$(id -u) || exit 41
[ "$uid" = 2000 ] || [ "$uid" = 0 ] || exit 41
present() { [ -e "$1" ] || [ -L "$1" ]; }
owned() { [ -d "$d" ] && [ "$(readlink -f "$d")" = "$d" ] && [ "$(stat -c %u:%a "$d")" = "$uid:700" ]; }
plain() { [ -f "$1" ] && [ ! -L "$1" ] && [ "$(stat -c %u:%h "$1")" = "$uid:1" ]; }
sha() { v=$(sha256sum < "$1") || return 1; printf '%s' "${v%% *}"; }
ge_uint() {
    a=$1; b=$2
    while [ "${#a}" -gt 1 ] && [ "${a#0}" != "$a" ]; do a=${a#0}; done
    while [ "${#b}" -gt 1 ] && [ "${b#0}" != "$b" ]; do b=${b#0}; done
    case "$a" in ''|*[!0-9]*) return 1;; esac
    case "$b" in ''|*[!0-9]*) return 1;; esac
    if [ "${#a}" -gt "${#b}" ]; then return 0; fi
    if [ "${#a}" -lt "${#b}" ]; then return 1; fi
    [ "$a" = "$b" ] && return 0
    while [ -n "$a" ]; do
        da=${a%"${a#?}"}; db=${b%"${b#?}"}
        if [ "$da" != "$db" ]; then
            [ "$da" -gt "$db" ] && return 0 || return 1
        fi
        a=${a#?}; b=${b#?}
    done
    return 0
}
df_info() {
    df_dev=''; df_free=''
    out=$(df -P -k "$1" 2>/dev/null) || return 1
    last=''; prev=''
    old_ifs=$IFS
    IFS='
'
    set -f
    for line in $out; do
        [ -n "$line" ] || continue
        prev=$last
        last=$line
    done
    IFS=$old_ifs
    set -- $last
    case "$1" in
        *[!0-9]*|'') df_dev=$1; df_free=$4;;
        *) df_free=$3; set -- $prev; df_dev=$1;;
    esac
    set +f
    case "$df_free" in ''|*[!0-9]*) return 1;; esac
    return 0
}
primary_abi=$(getprop ro.product.cpu.abi 2>/dev/null)
arch=''; tool=''
case "$primary_abi" in
    x86_64) arch=x86_64; tool=$tool_x86_64;;
    arm64-v8a) arch=aarch64; tool=$tool_arm64;;
    armeabi-v7a) arch=armv7a; tool=$tool_armv7;;
esac
if [ -z "$tool" ]; then
    abi=$(getprop ro.product.cpu.abilist 2>/dev/null)
    abi_list=",$abi,$primary_abi,"
    case "$abi_list" in
        *,arm64-v8a,*) arch=aarch64; tool=$tool_arm64;;
        *,armeabi-v7a,*) arch=armv7a; tool=$tool_armv7;;
        *,x86_64,*) arch=x86_64; tool=$tool_x86_64;;
        *) exit 41;;
    esac
fi
[ -n "$tool" ] || exit 41
sdk=$(getprop ro.build.version.sdk 2>/dev/null)
case "$sdk" in ''|*[!0-9]*) exit 41;; esac
[ "$sdk" -ge 26 ] || exit 41
)sh";
} // namespace

bool matchesInterruptedCopy(const QString &oldName, const QString &newName, const QString &readback,
                            qint64 full, qint64 shortened, const QByteArray &hash, MediaKind kind,
                            const media::Cancel *cancel) {
    if (cancel && *cancel) return false;
    QFile old(runtime::fileApiPath(oldName)), out(runtime::fileApiPath(newName)), now(runtime::fileApiPath(readback));
    if (!old.open(QIODevice::ReadOnly) || !out.open(QIODevice::ReadOnly) || !now.open(QIODevice::ReadOnly) ||
        old.size() != full || now.size() != full || out.size() != shortened) return false;
    QCryptographicHash actual(QCryptographicHash::Sha256);
    bool originalTail = false;
    for (qint64 offset = 0; offset < full; ) {
        if (cancel && *cancel) return false;
        const auto n = qMin<qint64>(1 << 20, full - offset);
        const auto left = old.read(n), current = now.read(n);
        const auto m = qBound<qint64>(0, shortened - offset, n);
        const auto right = out.read(m);
        if (left.size() != n || current.size() != n || right.size() != m) return false;
        if (kind == MediaKind::Image) {
            for (qsizetype i = 0; i < n; ++i) {
                if (i < m && right[i] == current[i]) { if (originalTail && left[i] != current[i]) return false; }
                else { if (left[i] != current[i]) return false; originalTail = true; }
            }
        } else if (left != current) {
            for (qsizetype i = 0; i < n; ++i)
                if (current[i] != left[i] && (i >= m || current[i] != right[i])) return false;
        }
        actual.addData(current);
        offset += n;
    }
    return !(cancel && *cancel) && actual.result().toHex() == hash;
}

NonRootReplace::NonRootReplace(AdbService &a, QString overridePath) : adb(a), helperOverride(std::move(overridePath)) {}
NonRootReplace::~NonRootReplace() {
    done = {}; progress = {};
    if (command) command->cancel();
    if (recoveryCancel) { *recoveryCancel = true; recoveryCheck.waitForFinished(); }
}

int NonRootReplace::shellTimeoutMs() const {
    const quint64 orig = job.original.bytes > 0 ? quint64(job.original.bytes) : 0ULL;
    const quint64 asset = job.asset.bytes > 0 ? quint64(job.asset.bytes) : 0ULL;
    const quint64 workBytes = orig + asset * 3ULL;
    const quint64 extraMs = (workBytes / (2ULL * 1024ULL * 1024ULL)) * 1000ULL;
    return int(qBound<quint64>(300000ULL, 300000ULL + extraMs, 3600000ULL));
}

bool NonRootReplace::unmutatedBeforeCommit() const {
    if (job.phoneTarget) return copyStartedFromZero && !committed;
    return !job.writeRecovery && !hadIntentOnPhone && !committed;
}

bool NonRootReplace::loadHelper(QString &error) {
    helperArm64 = {}; helperArmv7 = {}; helperX86_64 = {}; activeArch = "aarch64";
    if (!helperOverride.isEmpty()) {
        const auto d = readHelperFile(helperOverride);
        if (d.isEmpty()) {
            error = u"随包免 Root 助手缺失；请完整解压程序后继续"_s;
            return false;
        }
        helper = helperOverride;
        helperDigest = d;
        helperArm64 = helperArmv7 = helperX86_64 = {helperOverride, d};
        return true;
    }
    const QString base = runtime::installRoot() + (runtime::isPortable() ? u"/tools/phoneshrink-replace-"_s
                                                                         : u"/.tools/bin/phone/phoneshrink-replace-"_s);
    const auto loadOne = [&](const QString &suffix, HelperBinary &dst) {
        const QString p = base + suffix;
        const auto d = readHelperFile(p);
        if (!d.isEmpty()) dst = {p, d};
    };
    loadOne(u"aarch64"_s, helperArm64);
    loadOne(u"armv7a"_s, helperArmv7);
    loadOne(u"x86_64"_s, helperX86_64);
    if (helperArm64.digest.isEmpty()) {
        error = u"随包免 Root 助手缺失；请完整解压程序后继续"_s;
        return false;
    }
    helper = helperArm64.path;
    helperDigest = helperArm64.digest;
    return true;
}

void NonRootReplace::selectArch(const QByteArray &arch) {
    if (arch == "armv7a" && !helperArmv7.digest.isEmpty()) {
        activeArch = "armv7a"; helper = helperArmv7.path; helperDigest = helperArmv7.digest;
    } else if (arch == "x86_64" && !helperX86_64.digest.isEmpty()) {
        activeArch = "x86_64"; helper = helperX86_64.path; helperDigest = helperX86_64.digest;
    } else if (!helperArm64.digest.isEmpty()) {
        activeArch = "aarch64"; helper = helperArm64.path; helperDigest = helperArm64.digest;
    }
}

QString NonRootReplace::activeHelperPath() const { return helper; }

void NonRootReplace::run(const Job &j, const QString &path, Source::Done cb, Source::Phase phaseCb, Source::Progress progressCb) {
    const bool candidate = j.isImage() ? (phoneImageCandidate(j.device, j.source) && imageCommitRecord(j))
                                       : phoneCandidate(j.device, j.source);
    if (done || j.mode != OutputMode::PhoneReplace || !candidate || !j.asset.valid() || !j.original.valid() ||
        j.attempt.size() != 32 || !j.writePhase || j.original.bytes != qint64(j.source.bytes) ||
        j.asset.bytes >= j.original.bytes || j.asset.digest == j.original.digest) {
        cb({u"免 Root 替换的原件或成品记录无效；未写手机"_s, false, GalleryRefresh::NotAttempted, false, {}, {}, !j.writeRecovery});
        return;
    }
    QString err;
    if (!loadHelper(err)) { cb({err, false, GalleryRefresh::NotAttempted, false, {}, {}, !j.writeRecovery}); return; }
    job = j; hadIntentOnPhone = false; copyObserved.reset(); output = path;
    original = QFileInfo(path).dir().filePath(u"source.bin"_s);
    done = std::move(cb); phase = std::move(phaseCb); progress = std::move(progressCb);
    directory = "/data/local/tmp/phoneshrink-nr-" + j.attempt.toLatin1();
    initialStaging = true;
    stagingCancelled = false;
    committed = false;
    prepare();
}

void NonRootReplace::finish(QString error, GalleryRefresh refresh, bool conflict, bool disconnected,
                            std::optional<FileObservation> observed, bool noRemoteMutation, QString notice) {
    auto cb = std::move(done);
    done = {}; phase = {}; progress = {}; copyPersist = {}; copyIntent = {}; copyStageId.clear(); copyObserved.reset();
    command = nullptr; recovery.reset();
    initialStaging = false; stagingCancelled = false; cleaningScratch = false; copyStartedFromZero = false; committed = false;
    if (cb) cb({std::move(error), disconnected || !adb.current(job.device), refresh, conflict,
                std::move(observed), std::move(notice), noRemoteMutation});
}

bool NonRootReplace::cancelStaging() {
    if (!stagingCancelable()) return false;
    initialStaging = false;
    stagingCancelled = true;
    if (recoveryCancel) *recoveryCancel = true;
    if (command) command->cancel();
    return true;
}

void NonRootReplace::discardUncommittedScratch(QString error, bool sourceConflict, bool noRemoteMutation, bool isCopy) {
    if (cleaningScratch || !noRemoteMutation || !adb.current(job.device)) {
        finish(std::move(error), GalleryRefresh::NotAttempted, sourceConflict, false, {}, noRemoteMutation);
        return;
    }
    cleaningScratch = true;
    stagingCancelled = false;
    initialStaging = false;
    const QByteArray guard = isCopy ? QByteArray("owned || exit 42\n") : QByteArray("owned && ! present \"$d/intent\" || exit 42\n");
    shell(context() + "if ! present \"$d\"; then echo GONE; exit 0; fi\n" + guard +
          "for f in \"$d/upload\" \"$d/replace\" \"$d/intent.tmp\"; do\n"
          "  if present \"$f\"; then plain \"$f\" && rm \"$f\" || exit 42; fi\n"
          "done\nrmdir \"$d\" || exit 42\necho GONE\n",
          [this, error = std::move(error), sourceConflict](ToolResult r) mutable {
              const bool confirmedGone = r.ok() && r.out.trimmed() == "GONE";
              finish(std::move(error), GalleryRefresh::NotAttempted, sourceConflict, false, {}, confirmedGone);
          });
}

void NonRootReplace::shell(const QByteArray &script, Next cb) {
    const QPointer<NonRootReplace> self(this);
    if (stagingCancelled && !cleaningScratch) {
        QTimer::singleShot(0, this, [self] {
            if (!self || !self->done) return;
            const bool untouched = self->unmutatedBeforeCommit();
            self->initialStaging = false;
            self->discardUncommittedScratch(u"已停止手机暂存；保留电脑原件和成品，未开始写回"_s, false, untouched, self->job.phoneTarget.has_value());
        });
        return;
    }
    command = adb.shell(job.device, script, shellTimeoutMs(), [self, cb = std::move(cb)](ToolResult r) {
        if (!self || !self->done) return;
        self->command = nullptr;
        if (self->stagingCancelled && !self->cleaningScratch) {
            const bool untouched = self->unmutatedBeforeCommit();
            self->initialStaging = false;
            self->discardUncommittedScratch(u"已停止手机暂存；保留电脑原件和成品，未开始写回"_s, false, untouched, self->job.phoneTarget.has_value());
            return;
        }
        if (!self->adb.current(self->job.device) || (!r.ok() && adbLinkLost(shellDiagnostics(r.err)))) {
            self->finish(u"USB 已断开；电脑原件仍保留，连接同一设备后继续"_s, GalleryRefresh::NotAttempted, false, true, {},
                         self->unmutatedBeforeCommit());
            return;
        }
        cb(std::move(r));
    });
}

void NonRootReplace::push(const QString &path, const char *name, Next cb, bool trackProgress) {
    const QPointer<NonRootReplace> self(this);
    if (stagingCancelled && !cleaningScratch) {
        QTimer::singleShot(0, this, [self] {
            if (!self || !self->done) return;
            const bool untouched = self->unmutatedBeforeCommit();
            self->initialStaging = false;
            self->discardUncommittedScratch(u"已停止手机暂存；保留电脑原件和成品，未开始写回"_s, false, untouched, self->job.phoneTarget.has_value());
        });
        return;
    }
    const QString remote = QString::fromUtf8(directory + '/' + name);
    const quint64 localBytes = quint64(qMax<qint64>(0, QFileInfo(runtime::fileApiPath(path)).size()));
    Command::Progress onProg;
    if (trackProgress && progress && localBytes > 0) {
        onProg = [self, localBytes](quint64 doneBytes) {
            if (!self || !self->done || self->stagingCancelled || !self->progress) return;
            self->progress(qMin(doneBytes, localBytes), localBytes);
        };
    }
    command = adb.push(job.device, path, remote, [self, cb = std::move(cb)](ToolResult r) {
        if (!self || !self->done) return;
        self->command = nullptr;
        if (self->stagingCancelled) {
            const bool untouched = self->unmutatedBeforeCommit();
            self->initialStaging = false;
            self->discardUncommittedScratch(u"已停止手机暂存；保留电脑原件和成品，未开始写回"_s, false, untouched, self->job.phoneTarget.has_value());
        } else if (!self->adb.current(self->job.device) || (!r.ok() && adbLinkLost(shellDiagnostics(r.err)))) {
            self->finish(u"USB 已断开；成品暂存未完成"_s, GalleryRefresh::NotAttempted, false, true, {}, self->unmutatedBeforeCommit());
        } else cb(std::move(r));
    }, shellTimeoutMs(), std::move(onProg));
}

QByteArray NonRootReplace::context() const {
    const quint64 assetBytes = quint64(job.asset.bytes);
    const quint64 needKiB = assetBytes / 1024 + (assetBytes % 1024 ? 1 : 0) + 262144;
    const QByteArray arm64 = helperArm64.digest.isEmpty() ? helperDigest : helperArm64.digest;
    return var("d", directory) + var("p", job.source.path) +
           var("tool_arm64", arm64) + var("tool_armv7", helperArmv7.digest) + var("tool_x86_64", helperX86_64.digest) +
           var("new", job.asset.digest.toHex()) + var("b", num(job.asset.bytes)) +
           var("need", QByteArray::number(needKiB)) + kEnvCheck;
}

QByteArray NonRootReplace::imageIdentity(bool checkSize) const {
    if (!job.isImage()) return {};
    const auto &f = job.source;
    const auto expected = checkSize
        ? QByteArray::number(f.bytes) + '|' + QByteArray::number(f.mtimeSeconds) + '|' +
          QByteArray::number(f.dev) + '|' + QByteArray::number(f.inode) + '|' + f.mtimeText
        : QByteArray::number(f.dev) + '|' + QByteArray::number(f.inode);
    return "r=$(readlink -fn \"$p\" && printf .) && [ \"$r\" = \"$p.\" ] && [ -f \"$p\" ] && [ ! -L \"$p\" ] && "
           "[ \"$(stat -c '" + QByteArray(checkSize ? "%s|%Y|%d|%i|%y" : "%d|%i") + "' \"$p\")\" = " + quotePath(expected) + " ] || exit 45\n";
}

QByteArray NonRootReplace::call(const char *op, const QByteArray &proof, bool originalSnapshot) const {
    return context() + "owned && plain \"$d/replace\" && [ \"$(sha \"$d/replace\")\" = \"$tool\" ] || exit 42\ncd \"$d\" || exit 42\n" +
           (originalSnapshot ? imageIdentity(true) : QByteArray{}) +
           "exec ./replace " + op + ' ' + quotePath(job.source.path) + ' ' + job.original.digest.toHex() + ' ' +
           num(job.original.bytes) + ' ' + job.asset.digest.toHex() + ' ' + num(job.asset.bytes) +
           (proof.isEmpty() ? QByteArray{} : ' ' + proof);
}

void NonRootReplace::stageAndVerify(const QString &uploadPhase, const QString &verifyErr, bool isCopy, std::function<void()> onReady) {
    const auto untouched = [this, isCopy] { return isCopy ? copyStartedFromZero : (!job.writeRecovery && !hadIntentOnPhone); };
    showPhase(u"传入免 Root 助手"_s);
    push(activeHelperPath(), "replace", [this, uploadPhase, verifyErr, isCopy, untouched, onReady = std::move(onReady)](ToolResult a) mutable {
        if (!a.ok()) { discardUncommittedScratch(u"免 Root 助手未完整传入；继续时可重试"_s, false, untouched(), isCopy); return; }
        showPhase(uploadPhase);
        push(output, "upload", [this, verifyErr, isCopy, untouched, onReady = std::move(onReady)](ToolResult b) mutable {
            if (!b.ok()) { discardUncommittedScratch(u"成品暂存未传完；继续时可重试"_s, false, untouched(), isCopy); return; }
            showPhase(u"核对手机暂存内容"_s);
            shell(context() +
                  "owned && plain \"$d/replace\" && plain \"$d/upload\" && [ \"$(sha \"$d/replace\")\" = \"$tool\" ] && "
                  "chmod 700 \"$d/replace\" && [ \"$(stat -c %s \"$d/upload\")\" = \"$b\" ] && [ \"$(sha \"$d/upload\")\" = \"$new\" ] || exit 42\n",
                  [this, verifyErr, isCopy, untouched, onReady = std::move(onReady)](ToolResult s) {
                      if (!s.ok()) discardUncommittedScratch(verifyErr, false, untouched(), isCopy);
                      else onReady();
                  });
        }, true);
    });
}

void NonRootReplace::cleanScratch(GalleryRefresh refresh, QString failNotice, bool removeIntent,
                                  std::optional<FileObservation> observed) {
    initialStaging = false;
    showPhase(u"清理手机暂存目录"_s);
    const QByteArray intentLine = removeIntent ? QByteArray("if present \"$d/intent\"; then plain \"$d/intent\" && rm \"$d/intent\" || exit 42; fi\n") : QByteArray{};
    const QPointer<NonRootReplace> self(this);
    command = adb.shell(job.device,
          context() + "if ! present \"$d\"; then echo CLEANED; exit 0; fi\nowned || exit 42\n" + intentLine +
          "for f in \"$d/upload\" \"$d/replace\" \"$d/intent.tmp\"; do\n"
          "  if present \"$f\"; then plain \"$f\" && rm \"$f\" || exit 42; fi\n"
          "done\nrmdir \"$d\" || exit 42\necho CLEANED\n",
          15000,
          [self, refresh, failNotice = std::move(failNotice), observed = std::move(observed)](ToolResult r) mutable {
              if (!self || !self->done) return;
              self->command = nullptr;
              const QString notice = (r.ok() && r.out.trimmed() == "CLEANED") ? QString{} : std::move(failNotice);
              self->finish({}, refresh, false, false, std::move(observed), false, notice);
          });
}

void NonRootReplace::prepare() {
    showPhase(u"检查手机权限与暂存空间"_s);
    shell(context() + var("phase", num(job.writePhase)) + R"sh(
if ! present "$d"; then
    if [ "$phase" = 2 ]; then echo CLEAN; exit 0; fi
    df_info /data/local/tmp || exit 42
    ge_uint "$df_free" "$need" || exit 44
    mkdir -m 700 "$d" || exit 42
fi
owned || exit 42
if present "$d/intent"; then
    plain "$d/intent" || exit 42
    if [ "$phase" = 2 ]; then echo CLEAN; exit 0; fi
    has_helper=0
    if plain "$d/replace" && [ "$(sha "$d/replace")" = "$tool" ]; then
        has_helper=1
    else
        if present "$d/replace"; then plain "$d/replace" && rm "$d/replace" || exit 42; fi
    fi
    has_upload=0
    if plain "$d/upload" && [ "$(stat -c %s "$d/upload")" = "$b" ] && [ "$(sha "$d/upload")" = "$new" ]; then
        has_upload=1
    else
        if present "$d/upload"; then plain "$d/upload" && rm "$d/upload" || exit 42; fi
    fi
    if [ "$has_helper" = 1 ] && [ "$has_upload" = 1 ]; then
        echo RESUME "$arch"; exit 0
    fi
    if [ "$has_upload" = 0 ]; then
        df_info "$d" || exit 42
        ge_uint "$df_free" "$need" || exit 44
        if [ "$has_helper" = 1 ]; then
            echo RESUME_STAGE "$arch"; exit 0
        fi
        echo RESUME_ALL "$arch"; exit 0
    fi
    echo RESUME_HELPER "$arch"; exit 0
fi
if [ "$phase" = 2 ]; then echo CLEAN; exit 0; fi
for f in "$d/replace" "$d/upload" "$d/intent.tmp"; do
    if present "$f"; then plain "$f" && rm "$f" || exit 42; fi
done
df_info "$d" || exit 42
ge_uint "$df_free" "$need" || exit 44
echo UPLOAD "$arch"
)sh", [this](ToolResult r) {
        if (!r.ok()) {
            const bool untouched = !job.writeRecovery && !hadIntentOnPhone && r.normal && (r.code == 41 || r.code == 44 || r.code == 13);
            finish(r.code == 44 ? u"手机空间不足；原片未动"_s :
                   r.code == 41 ? u"当前手机不满足免 Root 写回环境（需 Android 8.0 及以上，支持 arm64-v8a / armeabi-v7a / x86_64 架构）；原件未动"_s :
                                  u"无法检查手机暂存权限；原件未动"_s,
                   GalleryRefresh::NotAttempted, false, false, {}, untouched);
            return;
        }
        const auto parts = r.out.trimmed().split(' ');
        const auto reply = parts.value(0);
        if (parts.size() >= 2) selectArch(parts[1]);
        if (reply == "CLEAN" || (reply == "RESUME" && job.writePhase == 2)) {
            cleanScratch(GalleryRefresh::NotAttempted, u"手机写回已完成，但临时目录未能自动清理。"_s, true);
            return;
        }
        if (reply == "RESUME") { hadIntentOnPhone = true; inspect(); return; }
        if (reply == "RESUME_HELPER") {
            hadIntentOnPhone = true;
            showPhase(u"更新免 Root 助手以继续核对"_s);
            push(activeHelperPath(), "replace", [this](ToolResult a) {
                if (!a.ok()) { finish(u"免 Root 助手未完整传入；继续时可重试"_s); return; }
                shell(context() + "owned && plain \"$d/replace\" && [ \"$(sha \"$d/replace\")\" = \"$tool\" ] && chmod 700 \"$d/replace\" || exit 42\n",
                      [this](ToolResult s) {
                          if (!s.ok()) finish(u"免 Root 助手完整性核对未通过；继续时可重试"_s);
                          else inspect();
                      });
            });
            return;
        }
        if (reply == "RESUME_STAGE") {
            hadIntentOnPhone = true;
            showPhase(u"重新回传成品暂存以继续恢复"_s);
            push(output, "upload", [this](ToolResult b) {
                if (!b.ok()) { finish(u"成品暂存未传完；继续时可重试"_s); return; }
                showPhase(u"核对手机暂存内容"_s);
                shell(context() +
                      "owned && plain \"$d/replace\" && plain \"$d/upload\" && [ \"$(sha \"$d/replace\")\" = \"$tool\" ] && "
                      "chmod 700 \"$d/replace\" && [ \"$(stat -c %s \"$d/upload\")\" = \"$b\" ] && [ \"$(sha \"$d/upload\")\" = \"$new\" ] || exit 42\n",
                      [this](ToolResult s) {
                          if (!s.ok()) finish(u"手机暂存完整性核对未通过；继续时可重试"_s);
                          else inspect();
                      });
            }, true);
            return;
        }
        if (reply == "RESUME_ALL") {
            hadIntentOnPhone = true;
            stageAndVerify(u"重新回传成品暂存以继续恢复"_s, u"手机暂存完整性核对未通过；继续时可重试"_s, false, [this] { inspect(); });
            return;
        }
        if (reply != "UPLOAD") { finish(u"无法判定手机暂存状态"_s); return; }
        stageAndVerify(u"回传成品到手机暂存"_s, u"手机暂存完整性核对未通过；未开始写回"_s, false, [this] { inspect(); });
    });
}

void NonRootReplace::inspect() {
    showPhase(u"复查手机原片和事务状态"_s);
    shell(call("inspect"), [this](ToolResult r) {
        if (!r.ok()) {
            const bool untouched = !job.writeRecovery && !hadIntentOnPhone && r.normal && (r.code == 13 || r.code == 41);
            discardUncommittedScratch(u"无法核对手机原文件、权限或事务锁（%1）；保留电脑原片"_s.arg(r.code), false, untouched, false);
            return;
        }
        const auto s = r.out.trimmed();
        if (s == "OLD") write({}, true);
        else if (s == "NEW " + job.asset.digest.toHex()) { hadIntentOnPhone = true; write(); }
        else if (s.startsWith("PARTIAL ") && hexDigest(s.mid(8))) { hadIntentOnPhone = true; recover(s.mid(8)); }
        else discardUncommittedScratch(u"手机原文件身份或内容已变化；不覆盖，电脑原件仍保留"_s, true, !job.writeRecovery && !hadIntentOnPhone, false);
    });
}

void NonRootReplace::recover(const QByteArray &hash) {
    showPhase(u"回读并核对中断时的手机文件"_s);
    const auto where = QFileInfo(runtime::canonicalLocalPath(output)).absolutePath();
    if (!fits(available(where), job.original.bytes)) { finish(u"电脑空间不足，无法核对中断时的手机文件；保留电脑原件"_s); return; }
    recovery = std::make_shared<QTemporaryFile>(runtime::fileApiPath(where + u"/recover-XXXXXX.bin"_s));
    if (!recovery->open()) { finish(u"无法创建恢复核对文件"_s); return; }
    const auto file = runtime::canonicalLocalPath(recovery->fileName());
    recovery->close();
    const QPointer<NonRootReplace> self(this);
    const quint64 origBytes = quint64(qMax<qint64>(0, job.original.bytes));
    Command::Progress onProg;
    if (progress && origBytes > 0) {
        onProg = [self, origBytes](quint64 doneBytes) {
            if (!self || !self->done || self->stagingCancelled || !self->progress) return;
            self->progress(qMin(doneBytes, origBytes), origBytes);
        };
    }
    command = adb.pull(job.device, QString::fromUtf8(job.source.path), file, false,
        [self, hash, file, lease = recovery](ToolResult r) mutable {
            lease.reset();
            if (!self || !self->done) return;
            self->command = nullptr;
            if (self->stagingCancelled) {
                self->initialStaging = false;
                self->finish(u"已停止手机恢复核对；电脑原件仍保留"_s, GalleryRefresh::NotAttempted, false, false, {}, false);
                return;
            }
            if (!r.ok()) {
                self->finish(u"回读中断文件失败；电脑原件仍保留"_s, GalleryRefresh::NotAttempted, false, adbLinkLost(shellDiagnostics(r.err)));
                return;
            }
            auto *w = new QFutureWatcher<bool>(self);
            connect(w, &QFutureWatcher<bool>::finished, self, [self, w, hash] {
                const bool ok = w->result(); w->deleteLater();
                self->recoveryCancel.reset(); self->recoveryCheck = {}; self->recovery.reset();
                if (!self->done) return;
                if (self->stagingCancelled) {
                    self->initialStaging = false;
                    self->finish(u"已停止手机恢复核对；电脑原件仍保留"_s, GalleryRefresh::NotAttempted, false, false, {}, false);
                    return;
                }
                if (!ok) self->finish(u"中断文件与本任务写入特征不符；不覆盖，电脑原件仍保留"_s, GalleryRefresh::NotAttempted, true);
                else self->write(hash);
            });
            const auto cancel = self->recoveryCancel = std::make_shared<media::Cancel>(false);
            self->recoveryCheck = QtConcurrent::run([old = self->original, now = self->output, job = self->job, file, hash, cancel] {
                return matchesInterruptedCopy(old, now, file, job.original.bytes, job.asset.bytes, hash, job.kind, cancel.get());
            });
            w->setFuture(self->recoveryCheck);
        }, 300000, std::move(onProg));
}

void NonRootReplace::write(const QByteArray &proof, bool originalSnapshot) {
    initialStaging = false;
    committed = true;
    showPhase(u"写回手机原文件"_s);
    shell(call("write", proof, originalSnapshot), [this](ToolResult r) {
        if (!r.ok() || r.out.trimmed() != "DONE") {
            const bool untouched = !job.writeRecovery && !hadIntentOnPhone;
            if (r.normal && r.code == 13)
                discardUncommittedScratch(u"Android 未授予普通 ADB 写这个原文件的权限；未开始写回，电脑原件已保留"_s, false, untouched, false);
            else if (r.normal && r.code == 44)
                discardUncommittedScratch(u"手机空间不足，无法写回原文件；电脑原件已保留"_s, false, untouched, false);
            else if (r.normal && (r.code == 6 || (job.isImage() && r.code == 45)))
                discardUncommittedScratch(job.isImage() ? u"手机原图快照已变化；未写回，电脑原件仍保留"_s
                                                        : u"手机原片身份或内容已变化；未写回，电脑原件仍保留"_s,
                                          true, untouched, false);
            else
                finish(u"手机写回未确认（%1）；电脑原片已保留，重连后可继续核对"_s.arg(r.code));
            return;
        }
        visible();
    });
}

void NonRootReplace::visible() {
    showPhase(u"核对写回文件 · 单次校验并刷新相册"_s);
    const auto uri = "file://" + job.source.path.toPercentEncoding("/");
    const auto stat = QByteArray("stat -c ") + StatFormat + " \"$p\"";
    shell(context() + imageIdentity(false) + var("uri", uri) +
          "before=$(" + stat + ")\n"
          "[ \"$(stat -c %s \"$p\")\" = " + num(job.asset.bytes) + " ] && [ \"$(sha \"$p\")\" = \"$new\" ] || exit 42\n"
          "after=$(" + stat + ")\n[ -n \"$before\" ] && [ \"$before\" = \"$after\" ] || exit 45\n"
          "printf '%s\\n' \"$after\"\n"
          "if " + mediaScanCmd("p", "uri") + "; then echo CHECKED; else echo CHECKED_NO_SCAN; fi\n",
          [this](ToolResult v) {
              const auto lines = v.out.trimmed().split('\n');
              const auto status = lines.last().trimmed();
              const auto observed = lines.size() == 2 ? parseStat(job.source.root, job.source.path, lines.first()) : std::nullopt;
              if (!v.ok() || !observed || (status != "CHECKED" && status != "CHECKED_NO_SCAN"))
                  finish(u"手机写回文件校验未通过；电脑原件保留，继续后可重试"_s, GalleryRefresh::NotAttempted, job.isImage() && v.code == 45);
              else
                  cleanScratch(status == "CHECKED" ? GalleryRefresh::Requested : GalleryRefresh::RequestFailed,
                               u"手机写回已完成，但临时目录未能自动清理。"_s, true, observed);
          });
}

void NonRootReplace::publishCopy(const Job &j, const QString &path, MtpWriter::PublishRecord record,
                                 Source::Done cb, Source::Phase phaseCb, MtpWriter::PublishIntent intent,
                                 Source::Progress progressCb) {
    if (done || j.mtp || !validPhoneTarget(j) || (!j.writePhase && !intent) || !record ||
        !j.original.valid() || !j.asset.valid() || j.attempt.size() != 32) {
        cb({u"手机原目录写入事务的冻结记录无效"_s, false, GalleryRefresh::NotAttempted, false, {}, {}, !j.writePhase});
        return;
    }
    QString err;
    if (!loadHelper(err)) { cb({err, false, GalleryRefresh::NotAttempted, false, {}, {}, !j.writePhase}); return; }
    job = j; output = path; original.clear(); copyObserved.reset();
    hadIntentOnPhone = j.writePhase != 0; copyStartedFromZero = (j.writePhase == 0);
    copyStageId.clear(); copyPersist = std::move(record); copyIntent = std::move(intent);
    done = std::move(cb); phase = std::move(phaseCb); progress = std::move(progressCb);
    directory = "/data/local/tmp/phoneshrink-nr-" + j.attempt.toLatin1();
    showPhase(u"复查手机原目录与空间"_s);
    if (job.phoneTarget->receipt.value(u"verified"_s).toBool()) {
        initialStaging = false;
        committed = true;
        copyReadback();
        return;
    }
    initialStaging = true;
    stagingCancelled = false;
    committed = false;
    const QByteArray recoveryHash = job.writePhase > 0 ? job.original.digest.toHex() : QByteArray{};
    shell(directoryProbe(job.source, job.phoneTarget->anchor, recoveryHash), [this](ToolResult r) {
        if (!r.ok()) {
            const bool perm = r.normal && (r.code == 13 || adbPermissionDenied(shellDiagnostics(r.err)));
            const bool conflict = r.normal && (r.code == 45 || r.code == 47);
            finish(perm ? u"手机拒绝读取原目录或原文件（权限不足）；未新建副本"_s :
                   conflict ? u"手机原目录或原文件身份已变化；请刷新后重试"_s : u"无法复查手机原目录或原文件；未新建副本"_s,
                   GalleryRefresh::NotAttempted, conflict, false, {}, copyStartedFromZero);
            return;
        }
        const auto liveAnchor = r.out.trimmed();
        if (hadIntentOnPhone && validWriteAnchor(liveAnchor)) job.phoneTarget->anchor = liveAnchor;
        copyPrepare();
    });
}

void NonRootReplace::copyPrepare() {
    const auto dir = job.source.path.left(job.source.path.lastIndexOf('/'));
    const quint64 singleKiB = quint64(job.asset.bytes) / 1024 + (quint64(job.asset.bytes) % 1024 ? 1 : 0);
    showPhase(u"检查手机空间与暂存目录"_s);
    shell(context() + var("dir", dir) + var("tname", job.phoneTarget->name.toUtf8()) +
          var("tneed", QByteArray::number(singleKiB + 32768)) + var("sneed", QByteArray::number(singleKiB * 2 + 262144)) +
          var("recovering", num(job.writePhase > 0 ? 1 : 0)) + R"sh(
[ -d "$dir" ] && [ ! -L "$dir" ] || exit 45
if [ -e "$dir/$tname" ] || [ -L "$dir/$tname" ]; then
    if [ "$recovering" = 1 ] && [ -f "$dir/$tname" ] && [ ! -L "$dir/$tname" ] &&
       [ "$(stat -c %s "$dir/$tname")" = "$b" ] && [ "$(sha "$dir/$tname")" = "$new" ]; then
        printf 'ALREADY_WRITTEN %s %s\n' "$(stat -c '%d:%i' "$dir/$tname")" "$arch"
        stat -c '%s|%Y|%d|%i|%f|%y' "$dir/$tname"
        exit 0
    fi
    exit 46
fi
tlow=$(printf '%s' "$tname" | tr 'A-Z' 'a-z') || exit 42
ls -1A "$dir" >/dev/null || exit 42
ls -1A "$dir" | tr 'A-Z' 'a-z' | while IFS= read -r line; do
    if [ "$line" = "$tlow" ]; then exit 46; fi
done
[ $? -eq 46 ] && exit 46
if present "$d"; then
    owned || exit 42
    for f in "$d/replace" "$d/upload" "$d/intent.tmp"; do if present "$f"; then plain "$f" && rm "$f" || exit 42; fi; done
fi
df_info "$dir" || exit 42
dev_dst=$df_dev; free_dst=$df_free
df_info /data/local/tmp || exit 42
dev_tmp=$df_dev; free_tmp=$df_free
same_fs=0
if [ -n "$dev_dst" ] && [ "$dev_dst" = "$dev_tmp" ]; then same_fs=1; fi
case "$dir" in /storage/emulated/*|/storage/self/primary|/storage/self/primary/*) same_fs=1;; esac
if [ "$same_fs" = 1 ]; then
    ge_uint "$free_tmp" "$sneed" || exit 44
    ge_uint "$free_dst" "$sneed" || exit 44
else
    ge_uint "$free_dst" "$tneed" || exit 44
    ge_uint "$free_tmp" "$need" || exit 44
fi
if ! present "$d"; then mkdir -m 700 "$d" || exit 42; fi
owned || exit 42
printf 'READY %s %s\n' "$(stat -c '%d:%i' "$d")" "$arch"
)sh", [this, dir](ToolResult r) {
        const auto rawLines = r.out.trimmed().split('\n');
        const auto firstLine = rawLines.value(0).trimmed();
        if (r.ok() && firstLine.startsWith("ALREADY_WRITTEN ")) {
            const auto parts = firstLine.mid(16).trimmed().split(' ');
            const auto id = parts.value(0);
            if (parts.size() >= 2) selectArch(parts[1]);
            if (validWriteAnchor(id)) {
                initialStaging = false;
                if (rawLines.size() >= 2) {
                    const auto targetPath = dir + '/' + job.phoneTarget->name.toUtf8();
                    copyObserved = parseStat(job.source.root, targetPath, rawLines[1].trimmed());
                }
                auto receipt = job.phoneTarget->receipt;
                receipt[u"inode"_s] = QString::fromLatin1(id); receipt[u"verified"_s] = true;
                if (!copyPersist || !copyPersist(receipt)) { finish(u"目标文件已存在且内容一致，但无法保存本地凭据；请核对手机目录"_s); return; }
                job.phoneTarget->receipt = receipt;
                if (job.phoneTarget->retireSource && !receipt.value(u"retired"_s).toBool()) copyRetire(false);
                else copyBroadcast(job.phoneTarget->retireSource);
                return;
            }
        }
        QByteArray stageId;
        if (firstLine.startsWith("READY ")) {
            const auto parts = firstLine.mid(6).trimmed().split(' ');
            stageId = parts.value(0);
            if (parts.size() >= 2) selectArch(parts[1]);
        }
        if (!r.ok() || !validWriteAnchor(stageId)) {
            const int code = r.normal ? r.code : -1;
            const QString msg = code == 44 ? u"手机原目录或暂存空间不足；未新建副本"_s :
                                code == 46 ? u"目标名称已被占用；原件和已有文件未覆盖"_s :
                                code == 41 ? u"当前手机不满足免 Root 写回环境（需 Android 8.0 及以上，支持 arm64-v8a / armeabi-v7a / x86_64 架构）；未新建副本"_s :
                                code == 45 ? u"手机原目录身份已变化；未新建副本"_s :
                                (code == 13 || adbPermissionDenied(shellDiagnostics(r.err))) ? u"手机拒绝访问原目录（权限不足）；未新建副本"_s :
                                u"无法准备手机暂存；未新建副本"_s;
            finish(msg, GalleryRefresh::NotAttempted, code == 45 || code == 46, false, {}, copyStartedFromZero);
            return;
        }
        copyStageId = stageId;
        stageAndVerify(u"上传已验证成品 · 未碰原件"_s, u"手机暂存完整性核对未通过；未新建手机副本"_s, true, [this] { copyExecute(); });
    });
}

void NonRootReplace::copyExecute() {
    initialStaging = false;
    committed = true;
    if (!job.writePhase) {
        if (!copyIntent || !copyIntent()) { discardUncommittedScratch(u"无法持久化本任务的手机写入意图；未新建手机副本"_s, false, true, true); return; }
        job.writePhase = 1; hadIntentOnPhone = true;
    }
    showPhase(job.phoneTarget->retireSource ? u"在手机原目录写入新文件 · 暂不改动原件"_s : u"在手机原目录新建副本 · 不改动原件"_s);
    shell(call("copy", quotePath(job.phoneTarget->name.toUtf8())), [this](ToolResult r) {
        const auto out = r.out.trimmed();
        if (!r.ok() || !out.startsWith("COPIED ")) {
            const int code = r.normal ? r.code : -1;
            const bool untouched = copyStartedFromZero && (code == 13 || code == 44 || code == 46 || code == 47 || code == 41);
            const QString msg = code == 46 ? u"目标名称已被占用；原件和已有文件未覆盖"_s :
                                code == 44 ? u"手机原目录空间不足；原件未动"_s :
                                code == 13 ? u"Android 未授予普通 ADB 在此目录新建文件的权限；原件未动"_s :
                                code == 47 ? u"手机原件身份或内容已变化；已停止，保留现存文件"_s :
                                u"新建手机副本未确认（%1）；原件未动，请核对手机目录"_s.arg(r.code);
            if (untouched) discardUncommittedScratch(msg, code == 46 || code == 47, true, true);
            else finish(msg, GalleryRefresh::NotAttempted, code == 46 || code == 47);
            return;
        }
        const auto id = out.mid(7).trimmed();
        if (!validWriteAnchor(id)) { finish(u"新建手机副本未取得有效文件身份；请核对手机目录"_s); return; }
        auto receipt = job.phoneTarget->receipt;
        if (receipt[u"stage"_s].toString().isEmpty() && validWriteAnchor(copyStageId)) receipt[u"stage"_s] = QString::fromLatin1(copyStageId);
        receipt[u"inode"_s] = QString::fromLatin1(id); receipt[u"verified"_s] = true;
        if (!copyPersist || !copyPersist(receipt)) { finish(u"副本已写入，但无法保存本任务的本地凭据；请核对手机目录"_s); return; }
        job.phoneTarget->receipt = receipt;
        copyReadback();
    });
}

void NonRootReplace::copyReadback() {
    const bool retire = job.phoneTarget->retireSource;
    const bool recovering = hadIntentOnPhone;
    showPhase(retire ? u"核对新文件 · 单次校验"_s : u"核对写入副本 · 单次校验"_s);
    const auto dir = job.source.path.left(job.source.path.lastIndexOf('/'));
    const auto targetPath = dir + '/' + job.phoneTarget->name.toUtf8();
    const auto statCmd = QByteArray("stat -c ") + StatFormat + " \"$target\"";
    shell(var("dir", dir) + var("target", targetPath) +
          var("anchor", job.phoneTarget->anchor) + var("cid", job.phoneTarget->receipt.value(u"inode"_s).toString().toLatin1()) +
          var("b", num(job.asset.bytes)) + var("new", job.asset.digest.toHex()) +
          var("recovering", num(recovering ? 1 : 0)) + R"sh(
export PATH=/system/bin LC_ALL=C
sha() { v=$(sha256sum < "$1") || return 1; printf '%s' "${v%% *}"; }
rd=$(readlink -fn "$dir" && printf .) && [ "$rd" = "$dir." ] && [ -d "$dir" ] && [ ! -L "$dir" ] || exit 48
rt=$(readlink -fn "$target" && printf .) && [ "$rt" = "$target." ] && [ -f "$target" ] && [ ! -L "$target" ] || exit 48
dir_id=$(stat -c '%d:%i' "$dir") || exit 48
seen=$(stat -c '%d:%i' "$target") || exit 48
if [ "$recovering" != 1 ]; then
    [ -z "$cid" ] || [ "$seen" = "$cid" ] || exit 48
    [ -z "$anchor" ] || [ "$dir_id" = "$anchor" ] || exit 48
fi
before=$()sh" + statCmd + R"sh() || exit 48
[ "$(stat -c %s "$target")" = "$b" ] && [ "$(sha "$target")" = "$new" ] || exit 48
after=$()sh" + statCmd + R"sh() || exit 48
[ -n "$before" ] && [ "$before" = "$after" ] && [ "$(stat -c '%d:%i' "$target")" = "$seen" ] && [ "$(stat -c '%d:%i' "$dir")" = "$dir_id" ] || exit 48
printf '%s\n%s\n%s\nREADBACK\n' "$seen" "$dir_id" "$after"
)sh", [this, retire, recovering, targetPath](ToolResult r) {
        const auto lines = r.out.trimmed().split('\n');
        const bool tagged = r.ok() && lines.size() == 4 && lines[3].trimmed() == "READBACK";
        const auto seenId = tagged ? lines[0].trimmed() : QByteArray{};
        const auto liveDirId = tagged ? lines[1].trimmed() : QByteArray{};
        const auto observed = tagged ? parseStat(job.source.root, targetPath, lines[2].trimmed()) : std::nullopt;
        if (!tagged || !validWriteAnchor(seenId) || !validWriteAnchor(liveDirId) ||
            !observed || observed->directory || observed->bytes != quint64(job.asset.bytes)) {
            finish(retire ? u"手机新文件校验未通过；原件未动，请核对手机目录"_s : u"手机新建副本校验未通过；原件未动，请核对手机目录"_s);
            return;
        }
        copyObserved = observed;
        if (recovering) {
            job.phoneTarget->anchor = liveDirId;
            if (job.phoneTarget->receipt.value(u"inode"_s).toString().toLatin1() != seenId) {
                auto receipt = job.phoneTarget->receipt;
                receipt[u"inode"_s] = QString::fromLatin1(seenId);
                receipt[u"verified"_s] = true;
                if (!copyPersist || !copyPersist(receipt)) {
                    finish(u"手机新文件已核对，但无法刷新本地重启凭据；请核对手机目录"_s);
                    return;
                }
                job.phoneTarget->receipt = receipt;
            }
        }
        if (retire && !job.phoneTarget->receipt.value(u"retired"_s).toBool()) copyRetire(false);
        else copyBroadcast(retire);
    });
}

void NonRootReplace::copyRetire(bool helperRestaged) {
    showPhase(u"新文件已核对 · 移除旧原件"_s);
    const auto expectedId = job.phoneTarget->receipt.value(u"inode"_s).toString().toLatin1();
    if (!validWriteAnchor(expectedId)) { finish(u"新文件缺少有效身份凭据；未移除旧原件"_s); return; }
    const auto cmd = context() +
                     "if owned && plain \"$d/replace\" && [ \"$(sha \"$d/replace\")\" = \"$tool\" ]; then\n"
                     "  chmod 700 \"$d/replace\" || exit 42; cd \"$d\" || exit 42\n"
                     "  exec ./replace retire " + quotePath(job.source.path) + ' ' + job.original.digest.toHex() + ' ' +
                     num(job.original.bytes) + ' ' + job.asset.digest.toHex() + ' ' + num(job.asset.bytes) + ' ' +
                     quotePath(job.phoneTarget->name.toUtf8()) + ' ' + quotePath(expectedId) + "\nfi\necho NEED_HELPER \"$arch\"\n";
    shell(cmd, [this, helperRestaged](ToolResult r) {
        const auto parts = r.out.trimmed().split(' ');
        const auto out = parts.value(0);
        if (parts.size() >= 2) selectArch(parts[1]);
        if (r.ok() && out == "NEED_HELPER" && !helperRestaged) {
            showPhase(u"重新准备免 Root 助手以清理旧原件"_s);
            shell(context() +
                  "if ! present \"$d\"; then mkdir -m 700 \"$d\" || exit 42; fi\nowned || exit 42\n"
                  "if present \"$d/replace\"; then plain \"$d/replace\" && rm \"$d/replace\" || exit 42; fi\necho READY\n",
                  [this](ToolResult prep) {
                      if (!prep.ok() || prep.out.trimmed() != "READY") {
                          finish(u"新文件已核对写入，但无法准备助手清理旧原件；原件与新文件均已保留"_s);
                          return;
                      }
                      push(activeHelperPath(), "replace", [this](ToolResult pushed) {
                          if (!pushed.ok()) finish(u"新文件已核对写入，但助手未完整传入；继续时可重试清理旧原件"_s);
                          else copyRetire(true);
                      });
                  });
            return;
        }
        if (!r.ok() || out != "RETIRED") {
            const int code = r.normal ? r.code : -1;
            if (code == 13 || adbPermissionDenied(shellDiagnostics(r.err)))
                finish(u"新文件已核对写入手机，但系统拒绝移除旧原件（权限不足）；新旧文件均已完好保留"_s);
            else if (code == 47)
                finish(u"新文件已写入，但旧原件身份或内容已变化；已保留旧原件"_s, GalleryRefresh::NotAttempted, true);
            else finish(u"新文件已写入，但移除旧原件未确认（%1）；电脑原件备份已保留"_s.arg(r.code));
            return;
        }
        auto receipt = job.phoneTarget->receipt;
        receipt[u"retired"_s] = true;
        if (!copyPersist || !copyPersist(receipt)) { finish(u"新文件已核对且旧原件已移除，但无法保存本地凭据"_s); return; }
        job.phoneTarget->receipt = receipt;
        copyBroadcast(true);
    });
}

void NonRootReplace::copyBroadcast(bool retiredSource) {
    showPhase(u"刷新手机相册索引"_s);
    const auto dir = job.source.path.left(job.source.path.lastIndexOf('/'));
    const auto targetPath = dir + '/' + job.phoneTarget->name.toUtf8();
    const auto targetUri = "file://" + targetPath.toPercentEncoding("/");
    QByteArray cmd = "export PATH=/system/bin LC_ALL=C\nok=1\n" + var("tp", targetPath) + var("turi", targetUri) +
                     mediaScanCmd("tp", "turi") + " || ok=0\n";
    if (retiredSource)
        cmd += var("sp", job.source.path) + var("suri", "file://" + job.source.path.toPercentEncoding("/")) +
               mediaScanCmd("sp", "suri") + " || ok=0\n";
    cmd += "[ \"$ok\" = 1 ] && echo BROADCAST_OK || echo BROADCAST_FAIL\n";
    const QPointer<NonRootReplace> self(this);
    command = adb.shell(job.device, cmd, 15000, [self, retiredSource](ToolResult scan) {
        if (!self || !self->done) return;
        self->command = nullptr;
        const auto refresh = scan.ok() && scan.out.trimmed().endsWith("BROADCAST_OK")
            ? GalleryRefresh::Requested : GalleryRefresh::RequestFailed;
        self->cleanScratch(refresh, retiredSource ? u"新文件已核对且旧原件已移除，手机暂存目录清理未确认。"_s
                                                  : u"副本已核对成功，手机暂存目录清理未确认。"_s,
                           false, self->copyObserved);
    });
}
}
