#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

int wmain(int argc,wchar_t **argv) {
    if (argc==2) {
        if (!wcscmp(argv[1],L"idle")) { Sleep(3000); return 0; }
        const int stall=!wcscmp(argv[1],L"stall");
        if (!stall && wcscmp(argv[1],L"active")) return 2;
        HANDLE file=CreateFileW(L"io.bin",GENERIC_WRITE,0,NULL,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,NULL);
        if (file==INVALID_HANDLE_VALUE) return 3;
        const char block[4096]={0};
        for (int i=0;i<(stall ? 12 : 40);++i) {
            DWORD written;
            if (!WriteFile(file,block,sizeof(block),&written,NULL) || written!=sizeof(block)) {
                CloseHandle(file);
                return 4;
            }
            Sleep(50);
        }
        CloseHandle(file);
        if (stall) Sleep(3000);
        return 0;
    }
    for (int i=1;i+1<argc;++i) {
        if (!wcscmp(argv[i],L"-window_title")) {
            FILE *log=_wfopen(L"player-args.txt",L"wb");
            if (log) {
                for (int k=1;k<argc;++k) fwprintf(log,L"%ls\n",argv[k]);
                fclose(log);
            }
            for (int j=1;j+1<argc;++j) if (!wcscmp(argv[j],L"-i")) {
                HANDLE file=CreateFileW(argv[j+1],GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
                if (file==INVALID_HANDLE_VALUE) return 7;
                Sleep(30000);
                CloseHandle(file);
                return 0;
            }
        }
    }
    FILE *log=_wfopen(L"encoder-args.txt",L"wb");
    if (!log) return 5;
    for (int i=1;i<argc;++i) fwprintf(log,L"%ls\n",argv[i]);
    fclose(log);
    FILE *hist=_wfopen(L"encoder-args-history.txt",L"ab");
    if (hist) {
        fwprintf(hist,L"---CALL---\n");
        for (int i=1;i<argc;++i) fwprintf(hist,L"%ls\n",argv[i]);
        fclose(hist);
    }
    FILE *diag=_wfopen(L"fake-stderr.txt",L"rb");
    if (diag) {
        char buf[4096];
        size_t n;
        while ((n=fread(buf,1,sizeof(buf),diag))>0) fwrite(buf,1,n,stderr);
        fclose(diag);
        fflush(stderr);
        if (argc>=2) {
            FILE *out=_wfopen(argv[argc-1],L"wb");
            if (out) {
                fwrite("fake",1,4,out);
                fclose(out);
            }
        }
        fputs("progress=end\n",stdout);
        fflush(stdout);
        return 0;
    }
    // The fixture only captures argv; never allow this to count as an encode.
    return 6;
}
