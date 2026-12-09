#include "catalog/preview.h"
#include "device/protocol.h"
#include <cstdio>
#include <cstdlib>

using namespace phoneshrink;
static void check(bool condition, const char *what) {
    if (!condition) { std::fprintf(stderr, "%s\n", what); std::exit(1); }
}
int main(int argc, char **argv) {
    const QByteArray root = "/storage/emulated/0";
    if (argc == 2) {
        const QByteArray mode(argv[1]);
        if (mode != "--root-script" && mode != "--image-script" && mode != "--video-script") return 2;
        const auto script = mode == "--root-script" ? sharedRootCommand() :
            libraryScanCommand(root, mode == "--image-script" ? MediaKind::Image : MediaKind::Video);
        std::fputs(script.constData(), stdout);
        return 0;
    }
    const QByteArray dir = root + "/Movies";
    const QByteArray first = dir + "/sub/春 (日本語) & '- ; $ e\u0301.mp4";
    const QByteArray second = dir + "/sub/春 (日本語) & '- ; $ é.mp4";
    const QByteArray newline = dir + "/line\nbreak.mp4";
    const QByteArray attr = "321|1714566896|70|787|81a4|2024-05-01 12:34:56.123456789 +0000";
    check(inRoot(first, root) && !inRoot(root + "0/a", root) && !inRoot(dir + "/../a", root), "path scope");
    check(!decodePath(QByteArray("\xc0\x80", 2)), "bad UTF-8");
    check(first != second && decodePath(first)->toUtf8() == first && decodePath(second)->toUtf8() == second,
          "no Unicode normalization");
    check(quotePath("a'b;$x\n") == "'a'\\''b;$x\n'", "shell quoting");
    check(displayPath(newline).contains("\\u000a"), "control characters visible");
    check(displayIdentity(displayPath(first)) == displayPath(first) &&
          displayIdentity(displayPath(second)) == displayPath(second), "display identity passes through cleanly");
    check(!parseStat(root, first, "321|1|70|787|a1ff|as a link"), "symlink rejected");
    check(!mediaKindForPath(dir + "/.mp4") && !mediaKindForPath(dir + "/.jpg") &&
          !mediaKindForPath(".mp4") && !mediaKindForPath(".jpg") &&
          !videoName(dir + "/.mp4") && !videoName(".mp4") &&
          !mediaName(dir + "/.jpg", MediaKind::Image) && !mediaName(".jpg", MediaKind::Image),
          "leading-dot extension-only filenames are rejected");
    check(!mediaKindForPath(dir + "/clip.lrv") && !mediaKindForPath(dir + "/raw.hevc") &&
          !mediaKindForPath(dir + "/clip.mxf") &&
          !mediaKindForPath(dir + "/.trashed-1700000000-clip.mp4") &&
          !mediaKindForPath(dir + "/.TRASHED-1700000000-photo.jpg") &&
          !mediaKindForPath(dir + "/.pending-1700000000-clip.mp4") &&
          !mediaKindForPath(dir + "/._photo.jpg") &&
          !mediaKindForPath(dir + "/.hidden.mp4") &&
          !videoName(dir + "/.trashed-1-a.mp4") &&
          !videoName(dir + "/.hidden.mp4") &&
          !mediaName(dir + "/.trashed-1-a.jpg", MediaKind::Image) &&
          !mediaName(dir + "/.pending-1-a.jpg", MediaKind::Image) &&
          mediaKindForPath(dir + "/motion.JPG") == MediaKind::Image &&
          mediaKindForPath(dir + "/clip.mp4") == MediaKind::Video,
          "non-whitelisted and all dot-prefixed files rejected; normal media classified");

    QByteArray frames;
    for (const auto &part : QList<QByteArray>{"3", first, second, newline, attr + "\r\n" + attr + "\r\n" + attr + "\r",
                                              "3", dir + "/.mp4", dir + "/.jpg", dir + "/.trashed-123-del.mp4",
                                              attr + '\n' + attr + '\n' + attr,
                                              "1", dir + "/disappeared.mp4", ""})
        frames += part + '\0';
    CatalogFrames decoder(root, dir, true);
    QVector<FileObservation> read;
    for (qsizetype i = 0; i < frames.size(); i += 13)
        check(decoder.feed(frames.mid(i, 13), [&](auto f){ read << f; }), "chunked frames");
    check(decoder.complete() && decoder.omitted == 4 && read.size() == 3, "stream termination");
    check(read[0].path == first && read[1].path == second && read[2].path == newline &&
          read[0].bytes == 321 && read[0].mtimeText.contains(".123456789"), "ordered exact identities");
    CatalogFrames truncated(root, dir, true);
    check(truncated.feed(frames.chopped(1), [](auto) {}) && !truncated.complete(), "truncation not success");
    CatalogFrames invalid(root, dir, true);
    QByteArray bad("2");
    bad += '\0' + first + '\0' + second + '\0' + attr + '\0';
    check(!invalid.feed(bad, [](auto) {}), "count mismatch does not mispair paths");

    auto devices = parseDevices("List of devices attached\r\nA  offline transport_id:1\r\n"
                                "B unauthorized transport_id:2\nC device model:Test_Phone transport_id:3\n"
                                "D authorizing transport_id:4\n", "test");
    check(devices && devices->size() == 4 && devices->at(0).state == Connection::Offline &&
          devices->at(1).state == Connection::Unauthorized && devices->at(2).state == Connection::Ready &&
          devices->at(2).transportId == 3 && devices->at(3).state == Connection::Unauthorized,
          "device state (including authorizing) and transport");
    check(parseDevices("List of devices attached\n\n", "empty")->isEmpty(), "empty is not error");
    check(!parseDevices("error", {}), "error is not empty");
    check(shellDiagnostics("find: Permission denied\r\n") == "find: Permission denied\n",
          "shellDiagnostics normalizes CRLF diagnostics");
    check(!adbLinkLost("find: /storage/emulated/0/Private: Permission denied\r\nstat: cannot stat: Permission denied\n"),
          "permission warnings alone are not link loss");
    check(adbLinkLost("find: /storage/emulated/0/Private: Permission denied\r\nadb: error: closed\r\n"),
          "CRLF multiline permission warning followed by adb: error: closed is link loss");
    check(adbLinkLost("find: /storage/emulated/0/Private: Permission denied\nerror: closed\n"),
          "LF multiline permission warning followed by error: closed is link loss");
    check(adbLinkLost("stat: Permission denied\nadb: error: device 'XYZ' not found"),
          "multiline warning followed by device not found without trailing newline is link loss");
    check(adbLinkLost(shellDiagnostics(
              "find: /storage/emulated/0/Private: Permission denied\r\n"
              "adb: error: closed\r\n")),
          "shellDiagnostics + adbLinkLost detects trailing link loss");
    // S05: Windows adb.exe: prefix & transport-id disconnect forms vs permission/path errors.
    check(adbLinkLost("adb.exe: error: closed\r\n"), "Windows adb.exe: error: closed");
    check(adbLinkLost("adb.exe: closed\r\n"), "Windows adb.exe: closed");
    check(adbLinkLost("adb.exe: error: device 'ABC123' not found\r\n"), "Windows adb.exe: device not found");
    check(adbLinkLost("adb.exe: device offline\r\n"), "Windows adb.exe: device offline");
    check(adbLinkLost("adb.exe: no device with transport id '7'\r\n"), "Windows adb.exe: no device with transport id");
    check(adbLinkLost("adb.exe: error: no device with transport id '7'\r\n"), "Windows adb.exe: error: no device with transport id");
    check(adbLinkLost("error: no device with transport id '7'\n"), "bare error: no device with transport id");
    check(adbLinkLost("adb.exe: error: failed to get feature set: no device with transport id '7'\r\n"),
          "Windows adb.exe: failed to get feature set + transport id");
    check(adbLinkLost("adb.exe: error: failed to get feature set: device offline\r\n"),
          "Windows adb.exe: failed to get feature set + device offline");
    check(adbLinkLost("adb.exe: error: transport closed\r\n"), "Windows adb.exe: transport closed");
    check(adbLinkLost("adb.exe: error: protocol fault (couldn't read status): connection reset\r\n"),
          "Windows adb.exe: protocol fault");
    // F1 P1-1: Official ADB 37.0.3 sync disconnect messages
    check(adbLinkLost("adb.exe: error: failed to read copy response\r\n"), "ADB 37.0.3 failed to read copy response");
    check(adbLinkLost("adb.exe: error: failed to copy '/sdcard/a.mp4' to 'x': couldn't read from device\r\n"),
          "ADB 37.0.3 couldn't read from device");
    check(adbLinkLost("adb.exe: error: failed to copy 'x' to '/data/local/tmp/y': couldn't write to device\r\n"),
          "ADB 37.0.3 couldn't write to device");
    check(adbLinkLost("adb.exe: error: protocol failure\r\n"), "ADB 37.0.3 protocol failure");
    check(adbLinkLost("adb.exe: error: failed to copy '/sdcard/a.mp4' to 'x': remote read failed: Broken pipe\r\n"),
          "ADB 37.0.3 remote read failed");
    check(adbLinkLost("adb.exe: error: failed to copy 'x' to '/data/local/tmp/y': remote write failed: Connection reset\r\n"),
          "ADB 37.0.3 remote write failed");
    check(adbLinkLost("adb.exe: error: failed to copy '/sdcard/a.mp4' to 'x': device offline\r\n"),
          "ADB 37.0.3 failed to copy: device offline");
    check(adbLinkLost("adb.exe: error: failed to copy '/sdcard/a.mp4' to 'x': closed\r\n"),
          "ADB 37.0.3 failed to copy: closed");
    check(adbLinkLost("adb.exe: error: failed to copy '/sdcard/a.mp4' to 'x': transport closed\r\n"),
          "ADB 37.0.3 failed to copy: transport closed");
    check(!adbLinkLost("adb.exe: error: failed to copy '/sdcard/a.mp4' to 'x': remote open failed: Permission denied\r\n"),
          "adb.exe permission error is not link loss");
    check(!adbLinkLost("adb.exe: error: remote object '/sdcard/missing.mp4' does not exist\r\n"),
          "adb.exe remote missing object is not link loss");
    check(!adbLinkLost("adb.exe: error: command unavailable in project ADB\r\n"),
          "adb.exe policy error is not link loss");
    check(!adbLinkLost("error: Permission denied\n"), "bare permission denied is not link loss");
    check(adbPermissionDenied("stat: cannot stat '/storage/emulated/0/DCIM/a.mp4': Permission denied\r\n") &&
          adbPermissionDenied("adb.exe: error: Operation not permitted\n") &&
          !adbPermissionDenied("adb.exe: no device with transport id '7'\r\n"),
          "adbPermissionDenied distinguishes permission failures from link loss");
    const auto videoScan = libraryScanCommand(root, MediaKind::Video);
    const auto folderScan = libraryFolderCommand(dir, 70);
    const FileObservation sampleObs{root, dir + "/clip.mp4", 1024, 70, 787, 1714566896, "stamp", false};
    check(!thumbnailReadCommand(sampleObs, 0, 512).contains("status=none"),
          "F-P0-06: thumbnailReadCommand omits Android 12+ status=none");
    check(libraryScanCommand(root, MediaKind::Image).contains("-iname '?*.jpg'") &&
          !libraryScanCommand(root, MediaKind::Image).contains("-iname '*.jpg'") &&
          folderScan.contains("-iname '?*.mp4'") &&
          videoScan.contains("! -name '.*'") &&
          videoScan.contains("-path \"$base/[Aa][Nn][Dd][Rr][Oo][Ii][Dd]/[Dd][Aa][Tt][Aa]\"") &&
          videoScan.contains("-path \"$base/[Aa][Nn][Dd][Rr][Oo][Ii][Dd]/[Oo][Bb][Bb]\"") &&
          videoScan.contains("-path \"$base/[Aa][Nn][Dd][Rr][Oo][Ii][Dd]/[Ss][Aa][Nn][Dd][Bb][Oo][Xx]\"") &&
          !videoScan.contains("-ipath") &&
          !folderScan.contains("-ipath") &&
          !videoScan.contains("-exec ") &&
          !folderScan.contains("-exec ") &&
          !videoScan.contains("{} +") &&
          !folderScan.contains("{} +") &&
          videoScan.contains("toybox xargs -0 sh -c ") &&
          videoScan.contains("phoneshrink >&3") &&
          videoScan.contains("exec 3>&1; find_rc=") &&
          videoScan.contains("xargs_rc=$?") &&
          videoScan.contains("while [ \"$#\" -gt 256 ]") &&
          videoScan.contains("shift 256") &&
          videoScan.contains("\"${256}\"") &&
          !videoScan.contains("xargs -0 -") &&
          !videoScan.contains("xargs -n") &&
          !videoScan.contains("xargs -r") &&
          !videoScan.contains("xargs -s") &&
          folderScan.contains("toybox xargs -0 sh -c ") &&
          folderScan.contains("phoneshrink >&3") &&
          folderScan.contains("exec 3>&1; find_rc=") &&
          folderScan.contains("xargs_rc=$?") &&
          folderScan.contains("while [ \"$#\" -gt 256 ]") &&
          folderScan.contains("shift 256") &&
          folderScan.contains("\"${256}\"") &&
          !folderScan.contains("xargs -0 -") &&
          !folderScan.contains("xargs -n") &&
          !folderScan.contains("xargs -r") &&
          !folderScan.contains("xargs -s") &&
          videoScan.contains("-r /proc/self/mountinfo") &&
          videoScan.contains("-type d -name '.*'") &&
          !videoScan.contains("base64"),
          "find predicates require stem, exclude all dotfiles, prune Android private dirs with POSIX -path, use toybox xargs -0 sh -c (no -n/-r/-s, no -exec {} +), propagate find_rc via fd 3/4, and chunk batchedStat by 256");

    auto media = parseMedia(R"({
      "format":{"duration":"2.5"},"streams":[
      {"codec_type":"video","codec_name":"mjpeg","disposition":{"attached_pic":1}},
      {"codec_type":"video","codec_name":"hevc","width":1920,"height":1080,"avg_frame_rate":"30000/1001"}]
    })", 1000000);
    check(media && media->codec.value == "hevc" && media->dimensions.value == QSize(1920, 1080) &&
          media->captured.state == FieldState::Unavailable && media->bitsPerSecond.value == 3200000 &&
          media->averageFps.value > 29.9, "FFprobe video selection, estimate, no synthetic capture time");
    return 0;
}
