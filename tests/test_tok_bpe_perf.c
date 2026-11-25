/* tests/test_tok_bpe_perf.c -- audit E-020:
 *   BPE merge must be O(N log N) rather than O(N^2) in fragment length.
 *   Tests tiny_tok.gguf (always present) and Qwen3-4B if present.
 */
#include "common.h"

#include "gguf.h"
#include "tok.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, failures = 0;

static void ok(const char* what, bool cond) {
    checks++;
    if (!cond) { failures++; printf("  FAIL: %s\n", what); }
}

int main(void) {
    /* 1. tiny_tok.gguf: 32,768 'l's (or 'a's) -- even if only 1 merge rule fires
     *    repeatedly, O(N^2) shifts take seconds; O(N log N) takes < 50 ms. */
    {
        GgufFile* f = gguf_open("tests/data/tiny_tok.gguf");
        Tok* t = tok_from_gguf(f);
        gguf_close(f);

        const u64 N = 32768u;
        char* buf = (char*)xmalloc(N + 1u);
        memset(buf, 'l', N);
        buf[N] = '\0';

        u32* ids = (u32*)xmalloc(N * sizeof(u32));
        double t0 = now_ms();
        u32 got = tok_encode(t, buf, N, ids, (u32)N, false);
        double dt = now_ms() - t0;

        ok("tiny_tok encoded 32k 'l's", got > 0 && got <= N);
        ok("tiny_tok 32k 'l's completed in < 250 ms", dt < 250.0);
        printf("  tiny_tok 32k 'l's: got=%u time=%.2fms\n", got, dt);

        free(ids);
        free(buf);
        tok_free(t);
    }

    /* 2. Real model if present: 40,000 'a's (1.1s+ before fix, ~5ms after). */
    FILE* probe = fopen("models/Qwen3-4B-Instruct-2507-Q4_K_M.gguf", "rb");
    if (probe) {
        fclose(probe);
        GgufFile* f = gguf_open("models/Qwen3-4B-Instruct-2507-Q4_K_M.gguf");
        Tok* t = tok_from_gguf(f);
        gguf_close(f);

        const u64 N = 40000u;
        char* buf = (char*)xmalloc(N + 1u);
        memset(buf, 'a', N);
        buf[N] = '\0';

        u32* ids = (u32*)xmalloc(N * sizeof(u32));
        double t0 = now_ms();
        u32 got = tok_encode(t, buf, N, ids, (u32)N, false);
        double dt = now_ms() - t0;

        ok("qwen3 40k 'a's encoded", got > 0 && got < N);
        ok("qwen3 40k 'a's completed in < 250 ms", dt < 250.0);
        printf("  qwen3 40k 'a's: got=%u time=%.2fms\n", got, dt);

        free(ids);
        free(buf);
        tok_free(t);
    }

    printf("test_tok_bpe_perf: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
