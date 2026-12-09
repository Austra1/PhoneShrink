#include <winsock2.h>
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static void appendLog(const wchar_t *path, const char *text) {
    FILE *f = _wfopen(path, L"ab");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static int findLegacyMarker(const wchar_t *profile) {
    wchar_t dir[MAX_PATH];
    wcsncpy(dir, profile, MAX_PATH - 1);
    dir[MAX_PATH - 1] = L'\0';
    for (int depth = 0; depth < 6; ++depth) {
        wchar_t marker[MAX_PATH];
        _snwprintf(marker, MAX_PATH, L"%ls\\legacy-reconnect-fixture", dir);
        if (GetFileAttributesW(marker) != INVALID_FILE_ATTRIBUTES) return 1;
        wchar_t *slash = wcsrchr(dir, L'\\');
        if (!slash) slash = wcsrchr(dir, L'/');
        if (!slash || slash == dir) break;
        *slash = L'\0';
    }
    return 0;
}

// Fixture only: loopback listener and synthetic inventory/read callbacks, no USB API or ADB code.
int wmain(int argc, wchar_t **argv) {
    wchar_t cwd[MAX_PATH], home[MAX_PATH], portEnv[16], usb[4], emu[4], mdns[4], libusb[4], rejectKill[4], logPath[MAX_PATH];
    const DWORD cn = GetCurrentDirectoryW(MAX_PATH, cwd);
    const DWORD hn = GetEnvironmentVariableW(L"HOME", home, MAX_PATH);
    const DWORD pn = GetEnvironmentVariableW(L"ANDROID_ADB_SERVER_PORT", portEnv, 16);
    const DWORD ln = GetEnvironmentVariableW(L"ANDROID_ADB_LOG_PATH", logPath, MAX_PATH);
    if (argc < 5 || wcscmp(argv[1], L"-L") || wcsncmp(argv[2], L"tcp:localhost:", 14) ||
        !cn || cn >= MAX_PATH || !hn || hn >= MAX_PATH || !pn || pn >= 16 || !ln || ln >= MAX_PATH ||
        GetEnvironmentVariableW(L"ANDROID_USER_HOME", NULL, 0) != 0 ||
        wcscmp(argv[2] + 14, portEnv) != 0 ||
        GetEnvironmentVariableW(L"AVZ_PROJECT_ROOT", NULL, 0) != 0 ||
        GetEnvironmentVariableW(L"AVZ_ADB_HOME", NULL, 0) != 0 ||
        GetEnvironmentVariableW(L"AVZ_ADB_SERVER_PID", NULL, 0) != 0 ||
        GetEnvironmentVariableW(L"ADB_USB", usb, 4) != 1 || wcscmp(usb, L"1") ||
        GetEnvironmentVariableW(L"ADB_EMU", emu, 4) != 1 || wcscmp(emu, L"0") ||
        GetEnvironmentVariableW(L"ADB_MDNS", mdns, 4) != 1 || wcscmp(mdns, L"0") ||
        GetEnvironmentVariableW(L"ADB_LIBUSB", libusb, 4) != 1 || wcscmp(libusb, L"0") ||
        GetEnvironmentVariableW(L"ADB_REJECT_KILL_SERVER", rejectKill, 4) != 1 || wcscmp(rejectKill, L"1") ||
        GetEnvironmentVariableW(L"ADB_VENDOR_KEYS", NULL, 0) != 0) return 91;

    const int legacyMode = findLegacyMarker(cwd);
    if (!legacyMode && GetFileAttributesW(L"fixture-only") == INVALID_FILE_ATTRIBUTES) return 91;

    if (argc == 5 && !wcscmp(argv[3], L"server") && !wcscmp(argv[4], L"nodaemon")) {
        WSADATA wsa;
        const int port = _wtoi(argv[2] + 14);
        if (port < 1024 || port > 65535 || port == 5037 || WSAStartup(MAKEWORD(2, 2), &wsa)) return 92;
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        struct sockaddr_in endpoint = {0};
        endpoint.sin_family = AF_INET;
        endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        endpoint.sin_port = htons((u_short)port);
        if (s == INVALID_SOCKET || bind(s, (struct sockaddr *)&endpoint, sizeof(endpoint)) || listen(s, 4)) return 93;
        FILE *mark = _wfopen(L"started", L"ab");
        if (!mark || fputs("+", mark) == EOF || fclose(mark)) return 94;
        if (legacyMode) {
            char line[4096];
            snprintf(line, sizeof(line), "server port=%d cwd=%ls\n", port, cwd);
            appendLog(L"launch.log", line);
        }
        Sleep(INFINITE); // The real launcher owns and closes this test process.
        return 0;
    }

    if (argc == 5 && !wcscmp(argv[3], L"devices") && !wcscmp(argv[4], L"-l")) {
        FILE *mark = _wfopen(L"inventory", L"ab");
        if (!mark || fputs("+", mark) == EOF || fclose(mark)) return 95;
        puts("List of devices attached");
        if (legacyMode) {
            puts("SYNTH-LEGACY-01 device model:Android_Phone transport_id:7");
        }
        return 0;
    }

    if (legacyMode && argc >= 6 && !wcscmp(argv[3], L"-t") && !wcscmp(argv[4], L"7")) {
        if (argc == 6 && !wcscmp(argv[5], L"features")) {
            appendLog(L"callbacks.log", "features\n");
            puts("shell_v2");
            return 0;
        }
        if (argc == 7 && !wcscmp(argv[5], L"exec-out")) {
            appendLog(L"callbacks.log", "exec-out\n");
            _setmode(_fileno(stdout), _O_BINARY);
            static const unsigned char payload[] = {0x00, 0x0A, 0x0D, 0x1A, 0xFF, 0x0A, 0x00, 'P', 'S', 'T', 'O', 'K', 0x01, 0x0A};
            fwrite(payload, 1, sizeof(payload), stdout);
            return 0;
        }
        if (argc == 9 && !wcscmp(argv[5], L"push") && !wcscmp(argv[6], L"-Z")) {
            appendLog(L"callbacks.log", "push\n");
            return 0;
        }
        if (argc == 9 && !wcscmp(argv[5], L"shell") && !wcscmp(argv[6], L"-T") && !wcscmp(argv[7], L"-n")) {
            if (wcsstr(argv[8], L"/proc/self/mountinfo") && wcsstr(argv[8], L"readlink -fn /sdcard")) {
                appendLog(L"callbacks.log", "root\n");
                _setmode(_fileno(stdout), _O_BINARY);
                static const char raw[] =
                    "/storage/emulated/0\0"
                    "4096|1714566896|70|2|41ff|2024-05-01 12:34:56 +0000\0";
                fwrite(raw, 1, sizeof(raw) - 1, stdout);
                return 0;
            }
            if (wcsstr(argv[8], L"toybox xargs -0 sh -c ") && wcsstr(argv[8], L"phoneshrink >&3")) {
                appendLog(L"callbacks.log", "scan\n");
                _setmode(_fileno(stdout), _O_BINARY);
                static const char raw[] =
                    "1\0/storage/emulated/0/DCIM/legacy.mp4\0"
                    "1024|1714566896|70|77|81a4|2024-05-01 12:34:56 +0000\0";
                fwrite(raw, 1, sizeof(raw) - 1, stdout);
                return 0;
            }
            if (wcsstr(argv[8], L"legacy.mp4") && wcsstr(argv[8], L"stat -c")) {
                appendLog(L"callbacks.log", "inspect\n");
                puts("1024|1714566896|70|77|81a4|2024-05-01 12:34:56 +0000");
                return 0;
            }
            return 98;
        }
    }
    return 96;
}
