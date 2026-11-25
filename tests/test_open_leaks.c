/* tests/test_open_leaks.c -- audit E-022 and E-032:
 *   A failed gguf_open / model_open / stoke_open must close all file handles
 *   and mappings so the file is not locked on Windows, and must not leak.
 */
#include "common.h"

#include "gguf.h"
#include "model.h"
#include "stoke.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static int checks = 0, failures = 0;

static void ok(const char* what, bool cond) {
    checks++;
    if (!cond) { failures++; printf("  FAIL: %s\n", what); }
}

int main(void) {
#ifdef _WIN32
    /* 1. Fail inside gguf_open (bad tensor / unsupported type / missing key):
     *    copy tiny_tok_bad_model.gguf and try stoke_open -> NULL -> DeleteFileA. */
    const char* tmp1 = "build/win/test_leak_tok.gguf";
    ok("copy tmp1", CopyFileA("tests/data/tiny_tok_bad_model.gguf", tmp1, FALSE) != 0);
    stoke_engine* e1 = stoke_open(tmp1, NULL);
    ok("stoke_open fails on tiny_tok_bad_model", e1 == NULL);
    ok("tmp1 is not locked after trapped stoke_open failure",
       DeleteFileA(tmp1) != 0);
    if (e1) stoke_close(e1);

    /* 2. Fail inside gguf_open directly (e.g. corrupt header or bad_kv_count):
     *    create a file with GGUF magic + version 3 + huge kv_count so
     *    require_plausible_count fatals AFTER map_open succeeded. */
    const char* tmp2 = "build/win/test_leak_gguf.gguf";
    {
        FILE* f = fopen(tmp2, "wb");
        unsigned char hdr[24] = {
            'G','G','U','F', 3,0,0,0,
            0,0,0,0,0,0,0,0,
            0xFF,0xFF,0xFF,0xFF,0,0,0,0
        };
        fwrite(hdr, 1, sizeof hdr, f);
        fclose(f);
    }
    {
        StokeTrap trap;
        stoke_trap_push(&trap);
        if (STOKE_TRAP_ARMED(trap)) {
            gguf_open(tmp2);
            stoke_trap_pop(&trap);
            ok("gguf_open should have trapped", false);
        } else {
            ok("gguf_open trapped on implausible kv_count", true);
        }
    }
    ok("tmp2 is not locked after trapped gguf_open failure",
       DeleteFileA(tmp2) != 0);

    /* 3. Fail inside model_open (valid GGUF, missing model keys -> req_u32
     *    or gguf_meta_str fatals inside model_open). */
    const char* tmp3 = "build/win/test_leak_model.gguf";
    ok("copy tmp3", CopyFileA("tests/data/valid_minimal.gguf", tmp3, FALSE) != 0);
    {
        StokeTrap trap;
        stoke_trap_push(&trap);
        if (STOKE_TRAP_ARMED(trap)) {
            model_open(tmp3);
            stoke_trap_pop(&trap);
            ok("model_open should have trapped", false);
        } else {
            ok("model_open trapped on valid_minimal.gguf", true);
        }
    }
    ok("tmp3 is not locked after trapped model_open failure",
       DeleteFileA(tmp3) != 0);

    /* 4. Fail in model_open's env parsing (2026-11-25 audit, G-12): a refused
     *    STOKE_PREFILL_CHUNK used to fatal() before model_open_gguf armed its
     *    trap, with the GgufFile already handed over and owned by nobody, so
     *    the mapping leaked and the file stayed locked. 7 is refused: not 1
     *    and not a multiple of the KV block size. */
    const char* tmp4 = "build/win/test_leak_env.gguf";
    ok("copy tmp4", CopyFileA("tests/data/valid_minimal.gguf", tmp4, FALSE) != 0);
    _putenv_s("STOKE_PREFILL_CHUNK", "7");
    {
        StokeTrap trap;
        stoke_trap_push(&trap);
        if (STOKE_TRAP_ARMED(trap)) {
            model_open(tmp4);
            stoke_trap_pop(&trap);
            ok("model_open should have trapped on STOKE_PREFILL_CHUNK=7", false);
        } else {
            ok("model_open trapped on STOKE_PREFILL_CHUNK=7",
               strstr(stoke_errmsg, "STOKE_PREFILL_CHUNK") != NULL);
        }
    }
    _putenv_s("STOKE_PREFILL_CHUNK", "");
    ok("tmp4 is not locked after the env refusal",
       DeleteFileA(tmp4) != 0);
#else
    printf("test_open_leaks: non-Windows skip handle lock check\n");
    ok("non-windows placeholder", true);
#endif

    printf("test_open_leaks: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
