#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

// The child has the same system-only PATH as the real optimizer.
int wmain(int argc, wchar_t **argv) {
    if (argc==2 && wcscmp(argv[1],L"--version")==0) {
        puts("oxipng 10.2.1");
        return 0;
    }
    if (argc<3 || wcscmp(argv[argc-2],L"--stdout") || wcscmp(argv[argc-1],L"-")) return 17;
    _setmode(_fileno(stdin),_O_BINARY);
    _setmode(_fileno(stdout),_O_BINARY);
    char bytes[4096];
    if (fread(bytes,1,8,stdin)!=8 || memcmp(bytes,"\x89PNG\r\n\x1a\n",8)) return 18;
    if (wcsstr(argv[0],L"cancel-in-process.exe")) {
        if (putchar('!')==EOF || fflush(stdout)) return 19;
        Sleep(15000);
        return 9;
    }
    // Emit the sibling fixture, a legal PNG with one changed sample.
    const size_t length=wcslen(argv[0]);
    if (length<4) return 20;
    wcscpy(argv[0]+length-4,L".png");
    FILE *file=_wfopen(argv[0],L"rb");
    if (!file) return 21;
    size_t n;
    int ok=1;
    while ((n=fread(bytes,1,sizeof(bytes),file)) && (ok=fwrite(bytes,1,n,stdout)==n)) {}
    ok=ok && !ferror(file) && fflush(stdout)==0;
    fclose(file);
    return ok ? 0 : 22;
}
