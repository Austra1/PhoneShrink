#include "device/protocol.h"
#include <windows.h>
#include <QRegularExpression>
#include <QStringDecoder>

namespace phoneshrink {
std::optional<QString> decodePath(const QByteArray &raw) {
    QStringDecoder dec(QStringDecoder::Utf8, QStringConverter::Flag::Stateless | QStringConverter::Flag::ConvertInitialBom);
    QString text = dec.decode(raw);
    return dec.hasError() || raw.contains('\0') || text.toUtf8() != raw ? std::nullopt : std::optional{std::move(text)};
}
QString displayPath(const QByteArray &raw) {
    auto decoded = decodePath(raw);
    if (!decoded) return QStringLiteral("无法显示的路径");
    QString result; result.reserve(decoded->size());
    for (const auto c : *decoded) {
        if (c.category() == QChar::Other_Control || c.category() == QChar::Other_Format)
            result += QStringLiteral("\\u%1").arg(unsigned(c.unicode()), 4, 16, QLatin1Char('0'));
        else result += c;
    }
    return result;
}
bool inRoot(const QByteArray &path, const QByteArray &root) {
    if (!root.startsWith('/') || !(path == root || path.startsWith(root + '/')) || !decodePath(path)) return false;
    for (const auto &part : path.mid(1).split('/')) if (part.isEmpty() || part == "." || part == "..") return false;
    return true;
}
QByteArray quotePath(const QByteArray &path) { auto s = path; return '\'' + s.replace("'", "'\\''") + '\''; }
static bool isDotFileName(const QByteArray &path) {
    const auto slash = path.lastIndexOf('/');
    const auto leaf = slash >= 0 ? QByteArrayView(path).sliced(slash + 1) : QByteArrayView(path);
    return leaf.startsWith('.');
}
bool mediaName(const QByteArray &path, MediaKind kind) {
    if (isDotFileName(path) || isTrashedFileName(QByteArrayView(path))) return false;
    const auto e = pathExtension(path);
    return kind == MediaKind::Image ? isImageExtension(e) : isVideoExtension(e);
}
std::optional<MediaKind> mediaKindForPath(const QByteArray &path) {
    if (isDotFileName(path)) return std::nullopt;
    return mediaKindForName(QByteArrayView(path));
}
bool videoName(const QByteArray &path) { return mediaName(path, MediaKind::Video); }
QString imageNameFormat(const QByteArray &path) {
    const auto ext = pathExtension(path).toByteArray().toLower();
    if (ext == "jpg" || ext == "jpeg") return QStringLiteral("JPEG");
    if (ext == "tif") return QStringLiteral("TIFF");
    if (ext == "hif") return QStringLiteral("HEIF");
    return QString::fromLatin1(ext.toUpper());
}
std::optional<QVector<DeviceRef>> parseDevices(const QByteArray &output, const QString &session) {
    auto lines = output.split('\n');
    if (lines.takeFirst().trimmed() != "List of devices attached") return std::nullopt;
    QVector<DeviceRef> devices;
    for (auto line : lines) {
        if (line.trimmed().isEmpty()) continue;
        const bool noSerial = line.startsWith("(no serial number)");
        if (noSerial) line.replace(0, 18, "-");
        const auto split = line.simplified().split(' ');
        if (split.size() < 2) return std::nullopt;
        DeviceRef ref{session, noSerial ? QByteArray{} : split[0], 0, Connection::Unavailable, {}};
        if (split[1] == "device") ref.state = Connection::Ready;
        else if (split[1] == "unauthorized" || split[1] == "authorizing") ref.state = Connection::Unauthorized;
        else if (split[1] == "offline") ref.state = Connection::Offline;
        for (qsizetype i = 2; i < split.size(); ++i) {
            if (split[i].startsWith("transport_id:")) ref.transportId = split[i].mid(13).toULongLong();
            else if (split[i].startsWith("model:")) ref.model = displayPath(split[i].mid(6)).replace('_', ' ');
        }
        if ((!ref.transportId || noSerial) && ref.state == Connection::Ready) ref.state = Connection::Unavailable;
        devices.append(std::move(ref));
    }
    return devices;
}
std::optional<FileObservation> parseStat(const QByteArray &root, const QByteArray &path, const QByteArray &raw) {
    if (!inRoot(path, root)) return std::nullopt;
    const auto f = raw.trimmed().split('|');
    if (f.size() != 6 || f[5].isEmpty()) return std::nullopt;
    bool sOk, mOk, dOk, iOk, tOk;
    const auto size = f[0].toULongLong(&sOk), dev = f[2].toULongLong(&dOk), inode = f[3].toULongLong(&iOk);
    const auto mtime = f[1].toLongLong(&mOk);
    const auto type = f[4].toUInt(&tOk, 16) & 0170000;
    if (!sOk || !mOk || !dOk || !iOk || !tOk || (type != 0100000 && type != 0040000)) return std::nullopt;
    return FileObservation{root, path, size, dev, inode, mtime, f[5], type == 0040000};
}
std::optional<quint64> adbModificationTime(const FileObservation &snapshot) {
    constexpr qint64 kEpoch = 11644473600LL;
    if (snapshot.mtimeSeconds <= -kEpoch) return std::nullopt;
    const quint64 ticks = quint64(snapshot.mtimeSeconds + kEpoch) * 10000000ULL;
    const FILETIME native{DWORD(ticks), DWORD(ticks >> 32)};
    SYSTEMTIME utc{};
    return ticks && FileTimeToSystemTime(&native, &utc) ? std::optional{ticks} : std::nullopt;
}
static QByteArray guard(const QByteArray &path) {
    return "export LC_ALL=C; p=" + quotePath(path) + "; r=$(readlink -fn \"$p\" && printf .) || exit 20; [ \"$r\" = \"$p.\" ] || exit 21; ";
}
QByteArray inspectCommand(const QByteArray &path) { return guard(path) + "[ -f \"$p\" ] && [ ! -L \"$p\" ] || exit 22; stat -c " + StatFormat + " \"$p\""; }
QByteArray thumbnailReadCommand(const FileObservation &source, quint64 offset, quint64 bytes) {
    if (offset > source.bytes || bytes > source.bytes - offset) return "exit 24";
    const QByteArray expected = QByteArray::number(source.bytes) + '|' + QByteArray::number(source.mtimeSeconds) + '|' +
        QByteArray::number(source.dev) + '|' + QByteArray::number(source.inode);
    QByteArray script = "exec 2>/dev/null; " + guard(source.path) + "[ -f \"$p\" ] && [ ! -L \"$p\" ] || exit 22; exec 3< \"$p\" || exit 22; "
        "s=$(stat -L -c '%s|%Y|%d|%i' /proc/self/fd/3 2>/dev/null || stat -c '%s|%Y|%d|%i' \"$p\") && [ \"$s\" = " + quotePath(expected) + " ] || exit 24; ";
    static const QByteArray kTrailerCmd = "printf '\\000PSTOK\\001\\n'";
    if (!bytes) return script + kTrailerCmd;
    constexpr quint64 block = 65536;
    const auto dd = [](quint64 sz, quint64 sk, quint64 cnt) {
        return "toybox dd bs=" + QByteArray::number(sz) + " skip=" + QByteArray::number(sk) + " count=" + QByteArray::number(cnt) + " <&3";
    };
    auto skip = offset / block;
    if (const auto rem = offset % block) { if (skip) script += dd(block, skip, 0) + " && "; script += dd(rem, 1, 0) + " && "; skip = 0; }
    if (bytes >= block || skip) { script += dd(block, skip, bytes / block); if (bytes % block) script += " && "; }
    if (const auto rem = bytes % block) script += dd(rem, 0, 1);
    return script + " && " + kTrailerCmd;
}
QByteArray sharedRootCommand() {
    return "export LC_ALL=C; record() { printf '%s\\0' \"$1\" \"$2\"; }; "
        "attrs() { [ -d \"$1\" ] && [ -r \"$1\" ] && [ -x \"$1\" ] && stat -c " + QByteArray(StatFormat) + " \"$1\"; }; "
        "is_uuid() { case \"${1#/storage/}\" in "
        "[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]|"
        "[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-"
        "[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-"
        "[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-"
        "[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]) return 0;; "
        "*) return 1;; esac; }; "
        "u=$(readlink -fn /sdcard && printf .); main=${u%.}; "
        "case \"$main\" in /storage/*) a=$(attrs \"$main\") || a=;; *) a=;; esac; "
        "if [ -n \"$a\" ]; then record \"$main\" \"$a\"; else record /sdcard unreadable; fi; "
        "if ! [ -r /storage ] || ! [ -x /storage ] || ! [ -r /proc/self/mountinfo ]; then record /storage unreadable; exit 0; fi; "
        "mounted() { while IFS=' ' read -r _ _ _ _ point _; do "
        "case \"$point\" in /storage/*) ;; *) continue;; esac; "
        R"sh(case "$point" in *\\*) point=$(printf '%b.' "$(printf '%s' "$point" | sed 's/\\\([0-7][0-7][0-7]\)/\\0\1/g')") || continue; point=${point%.};; esac; )sh"
        "[ \"$point\" = \"$1\" ] && return 0; done < /proc/self/mountinfo; return 1; }; "
        "for p in /storage/*; do "
        "[ -e \"$p\" ] || [ -L \"$p\" ] || continue; "
        "case \"$p\" in /storage/.*|/storage/emulated|/storage/self|/storage/enc_emulated|/storage/knox-emulated|/storage/container|\"$main\") continue;; esac; "
        "if [ -L \"$p\" ]; then r=$(readlink -fn \"$p\" && printf .); r=${r%.}; case \"$r\" in "
        "\"$main\"|/storage/emulated/*|/storage/self/*) [ -n \"$r\" ] && continue;; esac; "
        "case \"$r\" in /storage/*) if [ \"$r\" != \"$p\" ] && mounted \"$r\"; then continue; fi;; esac; "
        "is_uuid \"$p\" && record \"$p\" unknown; continue; fi; [ -d \"$p\" ] || continue; "
        "if ! mounted \"$p\"; then is_uuid \"$p\" && record \"$p\" unknown; continue; fi; "
        "a=$(attrs \"$p\") || a=unreadable; record \"$p\" \"$a\"; done";
}
bool publicVolumePath(const QByteArray &path) {
    static const QRegularExpression uuid(QStringLiteral("\\A/storage/(?:[0-9a-fA-F]{4}-[0-9a-fA-F]{4}|[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12})\\z"));
    return uuid.match(QString::fromLatin1(path)).hasMatch();
}
QByteArray shellDiagnostics(const QByteArray &toolError) {
    QByteArray out;
    for (const auto &line : toolError.split('\n')) if (const auto t = line.trimmed(); !t.isEmpty()) out += t + '\n';
    return out;
}
bool adbLinkLost(const QByteArray &diagnostics) {
    static constexpr const char *kPrefixes[] = {
        "device ", "transport ", "no device with transport id", "closed ", "protocol fault",
        "cannot connect to daemon", "protocol failure", "failed to read copy response",
        "couldn't read from device", "couldn't write to device", "remote read failed", "remote write failed"
    };
    static constexpr const char *kSubstrings[] = {
        "failed to read copy response", "couldn't read from device", "couldn't write to device",
        "protocol failure", "remote read failed", "remote write failed"
    };
    static constexpr const char *kCopyLoss[] = {
        ": device ", ": closed", ": protocol fault", ": transport ", ": broken pipe", ": connection reset"
    };
    for (const auto &rawLine : diagnostics.split('\n')) {
        auto line = rawLine.trimmed().toLower();
        if (line.isEmpty()) continue;
        bool tagged = false;
        if (line.startsWith("adb.exe:")) { tagged = true; line = line.mid(8).trimmed(); }
        else if (line.startsWith("adb:")) { tagged = true; line = line.mid(4).trimmed(); }
        if (line.startsWith("error:")) { tagged = true; line = line.mid(6).trimmed(); }
        if (!tagged) continue;
        if (line.startsWith("failed to get feature set:")) line = line.mid(26).trimmed();
        if (line == "closed" || line == "no devices/emulators found") return true;
        for (const auto *p : kPrefixes) if (line.startsWith(p)) return true;
        for (const auto *s : kSubstrings) if (line.contains(s)) return true;
        if (line.startsWith("failed to copy ")) {
            for (const auto *c : kCopyLoss) if (line.contains(c)) return true;
        }
    }
    return false;
}
bool adbPermissionDenied(const QByteArray &diagnostics) {
    for (const auto &raw : diagnostics.split('\n')) {
        const auto l = raw.trimmed().toLower();
        if (l.contains("permission denied") || l.contains("operation not permitted")) return true;
    }
    return false;
}
static QByteArray rootGuard(const QByteArray &dir) { return guard(dir) + "[ -d \"$p\" ] && [ -r \"$p\" ] && [ -x \"$p\" ] || exit 22; "; }
static QByteArray mediaPredicate(std::optional<MediaKind> kind) {
    QByteArray cmd = "\\( -type f ! -name '.*' \\( "; bool first = true;
    auto add = [&](std::string_view ext) { if (!first) cmd += " -o "; first = false; cmd += "-iname '?*."; cmd.append(ext.data(), qsizetype(ext.size())); cmd += '\''; };
    if (!kind || *kind == MediaKind::Video) for (auto e : kVideoExtensions) add(e);
    if (!kind || *kind == MediaKind::Image) for (auto e : kImageExtensions) add(e);
    return cmd + " \\) \\) ";
}
static QByteArray batchedStat() {
    const QByteArray attrs = QByteArray("stat -c ") + StatFormat;
    QByteArray chunkArgs;
    chunkArgs.reserve(256 * 7);
    for (int i = 1; i <= 256; ++i) {
        if (i > 1) chunkArgs += ' ';
        chunkArgs += i < 10 ? ("\"$" + QByteArray::number(i) + '"')
                            : ("\"${" + QByteArray::number(i) + "}\"");
    }
    return "[ \"$#\" -gt 0 ] || exit 0; [ \"$#\" -eq 1 ] && [ -z \"$1\" ] && exit 0; "
           "run() { if a=$(" + attrs + " \"$@\"); then printf '%s\\0' \"$#\" \"$@\" \"$a\"; "
           "else for p do a=$(" + attrs + " \"$p\") || a=; printf '%s\\0' 1 \"$p\" \"$a\" || return; done; fi; }; "
           "while [ \"$#\" -gt 256 ]; do run " + chunkArgs + " || exit; shift 256; done; run \"$@\"";
}
static QByteArray pipedFindStat(const QByteArray &findExpr) {
    return "exec 3>&1; find_rc=$({ { " + findExpr + "-print0 3>&-; echo \"$?\" >&4; } | "
           "toybox xargs -0 sh -c " + quotePath(batchedStat()) + " phoneshrink >&3 4>&-; } 4>&1); "
           "xargs_rc=$?; [ \"$xargs_rc\" -eq 0 ] || exit \"$xargs_rc\"; [ \"$find_rc\" = 0 ] || exit \"${find_rc:-1}\"";
}
QByteArray libraryScanCommand(const QByteArray &root, std::optional<MediaKind> kind) {
    return rootGuard(root) +
        "pattern() { printf '%s' \"$1\" | sed 's/[][?*\\\\]/\\\\&/g'; }; base=$(pattern \"$p\" && printf .) || exit 23; base=${base%.}; "
        "set -- -type d -name '.*' -o -path \"$base/[Aa][Nn][Dd][Rr][Oo][Ii][Dd]/[Dd][Aa][Tt][Aa]\" "
        "-o -path \"$base/[Aa][Nn][Dd][Rr][Oo][Ii][Dd]/[Oo][Bb][Bb]\" "
        "-o -path \"$base/[Aa][Nn][Dd][Rr][Oo][Ii][Dd]/[Ss][Aa][Nn][Dd][Bb][Oo][Xx]\"; "
        "if [ -r /proc/self/mountinfo ]; then while IFS=' ' read -r _ _ _ _ point _; do "
        "case \"$point\" in /storage/*) ;; *) continue;; esac; "
        R"sh(point=$(printf '%b.' "$(printf '%s' "$point" | sed 's/\\\([0-7][0-7][0-7]\)/\\0\1/g')") || continue; )sh"
        "point=${point%.}; case \"$point\" in \"$p\"/*) q=$(pattern \"$point\" && printf .) || continue; set -- \"$@\" -o -path \"${q%.}\";; esac; "
        "done < /proc/self/mountinfo; fi; " +
        pipedFindStat("find \"$p\" -xdev -mindepth 1 \\( \"$@\" \\) -prune -o " + mediaPredicate(kind));
}
QByteArray libraryFolderCommand(const QByteArray &dir, quint64 dev) {
    return rootGuard(dir) +
        "d=$(stat -c '%d' \"$p\") && [ \"$d\" = " + QByteArray::number(dev) + " ] || exit 22; " +
        pipedFindStat("find \"$p\" -xdev -mindepth 1 -maxdepth 1 " + mediaPredicate(std::nullopt));
}
CatalogFrames::CatalogFrames(QByteArray root, QByteArray dir, bool recursive, std::optional<MediaKind> kind)
    : root(std::move(root)), dir(std::move(dir)), recursive(recursive), kind(kind) {}
bool CatalogFrames::feed(QByteArray data, const std::function<void(FileObservation)> &deliver) {
    pending += data;
    qsizetype start = 0;
    for (qsizetype end; (end = pending.indexOf('\0', start)) >= 0; start = end + 1) {
        const auto part = pending.sliced(start, end - start);
        if (!expected) {
            bool ok = false; expected = part.toLongLong(&ok);
            if (!ok || expected <= 0 || expected > 32768) return false;
        } else if (paths.size() < expected) {
            if (part.size() > 4096) return false;
            paths.append(part);
        } else {
            const auto stats = part.split('\n');
            if (stats.size() != expected) return false;
            for (qsizetype i = 0; i < expected; ++i) {
                const auto &path = paths[i];
                if (!path.startsWith(dir + '/') || (!recursive && path.lastIndexOf('/') != dir.size())) { ++omitted; continue; }
                auto statLine = stats[i];
                if (statLine.endsWith('\r')) statLine.chop(1);
                auto file = parseStat(root, path, statLine);
                if (file && ((!recursive && file->directory) || (!file->directory && (kind ? mediaName(path, *kind) : mediaKindForPath(path).has_value()))))
                    deliver(std::move(*file));
                else ++omitted;
            }
            expected = 0; paths.clear();
        }
    }
    pending.remove(0, start);
    return pending.size() <= 4 * 1024 * 1024;
}
}
