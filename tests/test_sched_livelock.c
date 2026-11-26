/* tests/test_sched_livelock.c -- audit E-003 and E-014.2:
 *   E-003: a preempted request whose target grew past (cap - SCHED_W_FLOOR)
 *          must still be readmitted into an empty pool instead of livelocking
 *          WAITING forever on a max_seqs=1 engine.
 *   E-014.2: sched_submit_ex distinguishes TOO_LONG / INVALID / DUPLICATE_ID.
 */
#include "common.h"

#include "kv.h"
#include "sched.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

static int checks = 0, failures = 0;

static void ok(const char* what, bool cond) {
    checks++;
    if (!cond) { failures++; printf("  FAIL: %s\n", what); }
}

static double test_now(void* ctx) {
    (void)ctx;
    return now_ms();
}

static bool test_step(void* ctx, const SchedStep* in, u32* out) {
    (void)ctx;
    for (u32 i = 0; i < in->n_rows; i++)
        kv_note_token(in->kv[i], in->positions[i], in->token_ids[i]);
    u32 n_yield = in->n_decode + (in->prefill_completes ? 1u : 0u);
    for (u32 i = 0; i < n_yield; i++) out[i] = 42u;
    return true;
}

int main(void) {
    /* 1. E-003 livelock reproduction: 256 blocks = blocks(4096) for max_seqs=1. */
    KvStore* store = kv_store_open(2, 256, 1, 4, KV_F32);
    if (!store) { printf("  FAIL: kv_store_open\n"); return 1; }

    SchedHost host = {test_step, test_now, NULL};
    Sched* s = sched_open(store, 4096, &host, false);
    if (!s) { printf("  FAIL: sched_open\n"); kv_store_close(store); return 1; }

    u32* prompt = (u32*)xcalloc(4096, sizeof(u32));
    for (u32 i = 0; i < 4096; i++) prompt[i] = (i % 97u) + 1u;

    /* Short request starts first and holds ~17 blocks while generating. */
    SchedRequest r1 = {1u, prompt, 16u, 250u, -1};
    /* Long request: 3952 tokens = 247 blocks (247 + 8 = 255 <= 256),
     * max_tokens = 140 (total 4092 <= 4096). Preempted when pool hits 256;
     * its target grows past 248 blocks, so it cannot clear W=8 on readmit. */
    SchedRequest r2 = {2u, prompt, 3952u, 140u, -1};
    /* Third short request behind r2 in FIFO WAITING. */
    SchedRequest r3 = {3u, prompt, 8u, 4u, -1};

    ok("submit r1", sched_submit(s, &r1));
    ok("submit r2", sched_submit(s, &r2));

    /* Step enough for r1+r2 to overlap and preempt r2, then submit r3. */
    for (u32 i = 0; i < 30u; i++) sched_step(s);
    ok("submit r3", sched_submit(s, &r3));

    u32 guard = 0;
    u32 zero_steps = 0;
    while (sched_pending(s) && guard++ < 5000u) {
        u32 rows = sched_step(s);
        if (rows == 0) {
            zero_steps++;
            if (zero_steps > 10u) break; /* livelocked */
        } else {
            zero_steps = 0;
        }
    }

    ok("scheduler did not livelock (zero_steps <= 10)", zero_steps <= 10u);
    ok("all three requests drained", !sched_pending(s));

    u32 out[256];
    SchedFinish f1 = SCHED_FINISH_NONE, f2 = SCHED_FINISH_NONE, f3 = SCHED_FINISH_NONE;
    u32 g1 = sched_poll(s, 1u, out, 256u, &f1);
    u32 g2 = sched_poll(s, 2u, out, 256u, &f2);
    u32 g3 = sched_poll(s, 3u, out, 256u, &f3);
    ok("r1 finished with 250 tokens", g1 == 250u && f1 == SCHED_FINISH_MAX_TOKENS);
    ok("r2 finished with 140 tokens", g2 == 140u && f2 == SCHED_FINISH_MAX_TOKENS);
    ok("r3 finished with 4 tokens", g3 == 4u && f3 == SCHED_FINISH_MAX_TOKENS);

    /* 2. E-014.2: sched_submit_ex reason codes. */
    SchedRequest inv = {10u, prompt, 0u, 4u, -1};
    ok("sched_submit_ex INVALID on n_prompt==0",
       sched_submit_ex(s, &inv) == SCHED_SUBMIT_INVALID);
    SchedRequest too_long = {11u, prompt, 4090u, 20u, -1};
    ok("sched_submit_ex TOO_LONG on n_prompt+max_tokens > max_ctx",
       sched_submit_ex(s, &too_long) == SCHED_SUBMIT_TOO_LONG);
    SchedRequest unadm = {12u, prompt, 4000u, 10u, -1}; /* 250 blocks + 8 > 256 */
    ok("sched_submit_ex TOO_LONG on prompt > cap - W_FLOOR",
       sched_submit_ex(s, &unadm) == SCHED_SUBMIT_TOO_LONG);
    SchedRequest live = {13u, prompt, 8u, 4u, -1};
    ok("sched_submit_ex OK on valid request",
       sched_submit_ex(s, &live) == SCHED_SUBMIT_OK);
    ok("sched_submit_ex DUPLICATE_ID on live id",
       sched_submit_ex(s, &live) == SCHED_SUBMIT_DUPLICATE_ID);

    sched_close(s);
    kv_store_close(store);
    free(prompt);

    printf("test_sched_livelock: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
