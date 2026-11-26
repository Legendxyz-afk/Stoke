/* tests/test_step_oom.c -- a step that cannot grow its buffers returns
 * STOKE_ERR_OUT_OF_MEMORY, runs nothing, and the engine carries on. Audit
 * 2026-11-12, E-031 item 1.
 *
 * The step-time buffers -- every batch row's scratch, the row views, the
 * activations and logits the host hands the model -- are grown on first use,
 * not at open: the batch width belongs to the caller and to how many
 * requests fit the KV pool, which nothing knows at open. The first long
 * prompt asks for most of them at once. Each was grown with xrealloc, whose
 * failure is fatal(), and no trap is armed in stoke_step, so a step that
 * could not get its memory ended the HOST process. The step now grows them
 * all before it computes anything, and a refusal there means the step ran
 * nothing: stoke_step says so, and the next one tries again.
 *
 * ▶ HOW A REFUSAL IS MADE: this binary is linked with calloc / realloc /
 * malloc WRAPPED (-Wl,--wrap=..., the Makefile's rule for it). While armed,
 * every request of at least `g_fail_at` bytes is refused. Each case arms a
 * different threshold, or arms it from a later step, so that a different
 * buffer is the first to be refused; the case then disarms, steps the
 * request to its end, and must produce exactly the tokens a run that was
 * never refused produced -- the proof that "nothing ran" was true.
 *
 * Needs the real model; SKIPS (passing) without it, as the golden gates do.
 */
/* setenv is POSIX, not ISO: glibc declares it under -std=c11 only with this
 * (test_model.c met the same with putenv, which glibc hides even then). */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "stoke.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test.h"

void* __real_calloc(size_t n, size_t size);
void* __real_realloc(void* p, size_t size);
void* __real_malloc(size_t size);

static size_t g_fail_at;  /* 0 = disarmed */
static int    g_refused;  /* requests refused while armed */

static int refuse(size_t bytes) {
    if (g_fail_at != 0 && bytes >= g_fail_at) {
        g_refused++;
        return 1;
    }
    return 0;
}

void* __wrap_calloc(size_t n, size_t size) {
    if (refuse(size && n > SIZE_MAX / size ? SIZE_MAX : n * size)) return NULL;
    return __real_calloc(n, size);
}
void* __wrap_realloc(void* p, size_t size) {
    if (refuse(size)) return NULL;
    return __real_realloc(p, size);
}
void* __wrap_malloc(size_t size) {
    if (refuse(size)) return NULL;
    return __real_malloc(size);
}

#define MODEL   "models/Qwen3-4B-Instruct-2507-Q4_K_M.gguf"
#define MAX_GEN 4

static uint32_t g_prompt[512];
static int32_t  g_n_prompt;

static int have_model(void) {
    FILE* f = fopen(MODEL, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

/* Opens a fresh engine (a buffer an earlier engine grew would be there
 * already, and nothing would be refused), submits the prompt, and steps it to
 * its end. Step k (from 1) runs with allocations of `fail_at[k-1]` bytes or
 * more refused, 0 meaning none, for the first `n_sched` steps; every armed
 * step must come back STOKE_ERR_OUT_OF_MEMORY having run nothing. Returns the
 * generated count. */
static int run(const size_t* fail_at, int n_sched, uint32_t* out) {
    /* A 64-token prefill chunk (the shipping one is 256) keeps the prompt,
     * and with it this test, short; the scheduler reads it at open. */
#ifdef _WIN32
    _putenv_s("STOKE_SCHED_CHUNK", "64");
#else
    setenv("STOKE_SCHED_CHUNK", "64", 1);
#endif
    stoke_open_opts o;
    memset(&o, 0, sizeof o);
    o.size     = sizeof o;
    o.max_ctx  = 512;
    o.max_seqs = 1;
    stoke_engine* e = stoke_open(MODEL, &o);
    ASSERT_TRUE(e != NULL);
    if (!e) return -1;

    if (g_n_prompt == 0) {
        /* About 100 tokens: one full 64-token prefill chunk, then a short
         * one that completes the prompt and yields the first token. */
        char text[1024] = "";
        for (int i = 0; i < 10; i++) {
            strcat(text, "The quick brown fox jumps over the lazy dog. ");
        }
        g_n_prompt = stoke_tokenize(e, text, -1, 0, g_prompt, 512);
    }
    ASSERT_TRUE(g_n_prompt > 64 && g_n_prompt < 128);

    stoke_request r;
    memset(&r, 0, sizeof r);
    r.size       = sizeof r;
    r.id         = 1;
    r.prompt_ids = g_prompt;
    r.n_prompt   = (uint32_t)g_n_prompt;
    r.max_tokens = MAX_GEN;
    r.eos_id     = -1;
    ASSERT_TRUE(stoke_submit(e, &r) == STOKE_OK);

    int n = 0, finish = STOKE_FINISH_NONE;
    for (int step = 1; step < 64 && finish == STOKE_FINISH_NONE; step++) {
        size_t armed = step <= n_sched ? fail_at[step - 1] : 0;
        g_refused    = 0;
        g_fail_at    = armed;
        uint32_t     rows = 0;
        stoke_status st   = stoke_step(e, &rows);
        g_fail_at         = 0;
        if (armed != 0) {
            if (st != STOKE_ERR_OUT_OF_MEMORY || g_refused == 0) {
                fprintf(stderr,
                        "  step %d, refusing %zu bytes and up: status %d after "
                        "%d refusals -- expected an OOM step\n",
                        step, armed, (int)st, g_refused);
            }
            ASSERT_TRUE(st == STOKE_ERR_OUT_OF_MEMORY && g_refused >= 1);
            /* "Nothing ran": no row moved, and nothing came out. */
            ASSERT_TRUE(rows == 0);
            uint32_t tmp[8];
            int32_t  fin = -1;
            ASSERT_TRUE(stoke_poll(e, 1, tmp, 8, &fin) == 0);
            ASSERT_TRUE(fin == STOKE_FINISH_NONE);
            continue;
        }
        ASSERT_TRUE(st == STOKE_OK);
        int32_t got = stoke_poll(e, 1, out + n, MAX_GEN - n, &finish);
        ASSERT_TRUE(got >= 0);
        if (got > 0) n += got;
    }
    ASSERT_TRUE(finish == STOKE_FINISH_MAX_TOKENS);
    stoke_close(e);
    return n;
}

/* One engine is refused four times, at four different buffers, each refusal
 * retried by the next step -- and the request must still end with exactly
 * the tokens of an engine that was never refused anything.
 *
 *   step 1, 12 KB and up: a row's 10 KB activation passes, its 16 KB query
 *           is refused -- part-way through the first row's scratch set;
 *   step 2, 32 KB and up: that row's 38 KB ffn scratch (9,728 floats);
 *   step 3, 256 KB and up: every row's scratch and the views pass, and the
 *           host's activations for 64 rows (655 KB) are refused;
 *   step 4, nothing refused: the first 64-token chunk runs;
 *   step 5, 512 KB and up: the chunk that completes the prompt needs the
 *           first token's logits (151,936 floats = 607 KB), refused. */
TEST(each_refused_step_buffer_is_an_oom_step_and_the_answer_is_unchanged) {
    if (!have_model()) {
        fprintf(stderr, "  SKIP: %s not present\n", MODEL);
        return;
    }
    uint32_t clean[MAX_GEN], got[MAX_GEN];
    int      nc = run(NULL, 0, clean);
    ASSERT_TRUE(nc == MAX_GEN);
    static const size_t sched[] = {(size_t)12 << 10, (size_t)32 << 10,
                                   (size_t)256 << 10, 0, (size_t)512 << 10};
    int ng = run(sched, (int)(sizeof sched / sizeof sched[0]), got);
    ASSERT_TRUE(ng == MAX_GEN);
    if (nc == MAX_GEN && ng == MAX_GEN) {
        ASSERT_TRUE(memcmp(clean, got, sizeof clean) == 0);
    }
}
