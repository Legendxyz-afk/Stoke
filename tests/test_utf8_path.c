/* tests/test_utf8_path.c -- audit E-021:
 *   On Windows, gguf_open must accept UTF-8 paths containing characters outside
 *   the system's ANSI code page (e.g. Devanagari / Cyrillic).
 */
#include "common.h"

#include "gguf.h"

#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

int main(void) {
#ifdef _WIN32
    /* Create build/win/utf8_<Devanagari>_<Cyrillic>/m.gguf using UTF-16. */
    const wchar_t* wdir = L"build/win/utf8_\x092e\x0949\x0921\x0932_\x0442\x0435\x0441\x0442";
    const wchar_t* wfile = L"build/win/utf8_\x092e\x0949\x0921\x0932_\x0442\x0435\x0441\x0442/m.gguf";
    CreateDirectoryW(wdir, NULL);
    if (!CopyFileW(L"tests/data/valid_minimal.gguf", wfile, FALSE)) {
        printf("  FAIL: CopyFileW failed (error %lu)\n", (unsigned long)GetLastError());
        RemoveDirectoryW(wdir);
        return 1;
    }

    int u8len = WideCharToMultiByte(CP_UTF8, 0, wfile, -1, NULL, 0, NULL, NULL);
    char* u8path = (char*)xmalloc((size_t)u8len);
    WideCharToMultiByte(CP_UTF8, 0, wfile, -1, u8path, u8len, NULL, NULL);

    GgufFile* gf = gguf_open(u8path);
    int rc = (gf != NULL) ? 0 : 1;
    gguf_close(gf);

    free(u8path);
    DeleteFileW(wfile);
    RemoveDirectoryW(wdir);

    if (rc != 0) {
        printf("  FAIL: gguf_open returned NULL on UTF-8 path\n");
        return 1;
    }
    printf("test_utf8_path: 1/1 checks passed\n");
#else
    printf("test_utf8_path: SKIP (non-Windows)\n");
#endif
    return 0;
}
