/* tests/test_sched_reclaim.c -- audit E-001 and E-002:
 *   E-001: finished requests must be reclaimed once their finish is reported,
 *          per-step bookkeeping must not walk retired requests, and lookup
 *          must be O(1) rather than O(lifetime requests).
 *   E-002: request ids are unique among LIVE requests only, so a finished id
 *          must be reusable (whether polled to a tombstone or still unpolled).
 */
#include "common.h"

#include "kv.h"
#include "sched.h"

#include <stdbool.h>
#include <stdio.h>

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
    for (u32 i = 0; i < n_yield; i++) out[i] = (u32)(100u + (in->req_ids[0] & 0xFFu));
    return true;
}

static SchedFinish run_to_finish(Sched* s, u64 id, const u32* prompt, u32 n_prompt,
                                 u32 max_tokens, u32* out_buf, u32* out_got) {
    SchedRequest req = {id, prompt, n_prompt, max_tokens, -1};
    if (!sched_submit(s, &req)) return SCHED_FINISH_NONE;

    u32 got = 0;
    SchedFinish f = SCHED_FINISH_NONE;
    for (u32 step = 0; step < 256u && f == SCHED_FINISH_NONE; step++) {
        sched_step(s);
        u32 n = sched_poll(s, id, out_buf + got, max_tokens - got + 4u, &f);
        got += n;
    }
    if (out_got) *out_got = got;
    return f;
}

int main(void) {
    KvStore* store = kv_store_open(2, 64, 1, 4, KV_F32);
    if (!store) { printf("  FAIL: kv_store_open\n"); return 1; }

    SchedHost host = {test_step, test_now, NULL};
    Sched* s = sched_open(store, 128, &host, false);
    if (!s) { printf("  FAIL: sched_open\n"); kv_store_close(store); return 1; }

    u32 prompt[4] = {1u, 2u, 3u, 4u};
    u32 buf[16];
    u32 got = 0;

    /* 1. Basic completion + repeated poll on tombstone (E-001). */
    SchedFinish f = run_to_finish(s, 7u, prompt, 4u, 2u, buf, &got);
    ok("id 7 finished with MAX_TOKENS", f == SCHED_FINISH_MAX_TOKENS);
    ok("id 7 yielded 2 tokens", got == 2u);
    ok("id 7 is no longer live", !sched_is_live(s, 7u));
    ok("id 7 remains known via tombstone", sched_known(s, 7u));

    SchedFinish f2 = SCHED_FINISH_NONE;
    u32 n2 = sched_poll(s, 7u, buf, 16u, &f2);
    ok("second poll on finished id 7 returns 0", n2 == 0u);
    ok("second poll on finished id 7 still reports MAX_TOKENS",
       f2 == SCHED_FINISH_MAX_TOKENS);

    /* 2. Reuse id 7 after tombstone (E-002). */
    got = 0;
    f = run_to_finish(s, 7u, prompt, 4u, 3u, buf, &got);
    ok("reused id 7 accepted and finished", f == SCHED_FINISH_MAX_TOKENS);
    ok("reused id 7 yielded 3 tokens", got == 3u);

    /* 3. Reuse id 8 when finished but NOT yet polled (E-002). */
    SchedRequest r8 = {8u, prompt, 4u, 2u, -1};
    ok("submit id 8", sched_submit(s, &r8));
    for (u32 step = 0; step < 16u && sched_pending(s); step++) sched_step(s);
    ok("id 8 finished before poll", !sched_is_live(s, 8u) && sched_known(s, 8u));

    SchedRequest r8_new = {8u, prompt, 4u, 4u, -1};
    ok("reuse unpolled finished id 8 succeeds", sched_submit(s, &r8_new));
    got = 0;
    f = SCHED_FINISH_NONE;
    for (u32 step = 0; step < 32u && f == SCHED_FINISH_NONE; step++) {
        sched_step(s);
        got += sched_poll(s, 8u, buf + got, 16u - got, &f);
    }
    ok("reused id 8 finished", f == SCHED_FINISH_MAX_TOKENS);
    ok("reused id 8 yielded 4 tokens (not old 2)", got == 4u);

    /* 4. Duplicate live id must still be rejected. */
    SchedRequest r9 = {9u, prompt, 4u, 4u, -1};
    ok("submit id 9", sched_submit(s, &r9));
    ok("duplicate id 9 in submit queue rejected", !sched_submit(s, &r9));
    sched_step(s);
    ok("duplicate id 9 while running rejected", !sched_submit(s, &r9));
    ok("cancel id 9", sched_cancel(s, 9u));
    sched_step(s);
    f = SCHED_FINISH_NONE;
    got = sched_poll(s, 9u, buf, 16u, &f);
    ok("cancelled id 9 reports CANCELLED", f == SCHED_FINISH_CANCELLED);
    ok("cancelled id 9 remains known", sched_known(s, 9u));
    ok("reuse cancelled id 9 succeeds", sched_submit(s, &r9));
    for (u32 step = 0; step < 32u && sched_pending(s); step++) sched_step(s);
    f = SCHED_FINISH_NONE;
    sched_poll(s, 9u, buf, 16u, &f);
    ok("reused id 9 finishes cleanly", f == SCHED_FINISH_MAX_TOKENS);

    /* 5. Bounded tombstones + O(1) lifetime scaling (E-001).
     * Run 20,000 distinct requests (well above any reasonable tombstone cap).
     * Measure first 2,000 vs last 2,000: must not grow linearly. */
    double t_first = 0.0, t_last = 0.0;
    const u32 N_SCALE = 20000u;
    for (u32 i = 0; i < N_SCALE; i++) {
        u64 id = 1000ull + i;
        double t0 = (i == 0u || i == N_SCALE - 2000u) ? now_ms() : 0.0;
        if (i == 0u) t_first = t0;
        if (i == N_SCALE - 2000u) t_last = t0;
        SchedFinish fi = run_to_finish(s, id, prompt, 4u, 1u, buf, &got);
        if (fi != SCHED_FINISH_MAX_TOKENS || got != 1u) {
            failures++;
            printf("  FAIL: scale req %u failed (f=%d got=%u)\n", i, (int)fi, got);
            break;
        }
        if (i == 1999u) t_first = now_ms() - t_first;
        if (i == N_SCALE - 1u) t_last = now_ms() - t_last;
    }
    ok("first 2k and last 2k timings valid", t_first > 0.0 && t_last > 0.0);
    /* The leak this guards against measured 25 ms -> 505 ms across these two
     * windows (20x). The bound leaves room for a preemption spike on a busy box
     * or a sanitizer leg -- 4x plus 50 ms -- and still fails that by a wide
     * margin (2026-11-25 audit, G-14: 3x + 5 ms against ~1 ms windows was one
     * scheduler hiccup away from a false red). */
    ok("last 2k requests not O(N)-slower than first 2k", t_last < t_first * 4.0 + 50.0);
    ok("oldest distinct id evicted from bounded tombstones", !sched_known(s, 1000ull));
    ok("newest distinct id still known in tombstones",
       sched_known(s, 1000ull + N_SCALE - 1u));

    sched_close(s);
    kv_store_close(store);

    printf("test_sched_reclaim: %d/%d checks passed (first2k=%.2fms last2k=%.2fms)\n",
           checks - failures, checks, t_first, t_last);
    return failures ? 1 : 0;
}
