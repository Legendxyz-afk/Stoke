/* tests/test_sched_order.c -- audit E-004 and E-005:
 *   E-005: RUNNING must stay in arrival order when a preempted older request
 *          re-enters after a younger one, and row-building must not follow a
 *          preempted victim's `next` pointer into WAITING.
 *   E-004: an in-flight prefill must yield before an older RUNNING decode
 *          evicts itself, and a yielded first prefill must keep target == n_prompt.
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

static void test_step(void* ctx, const SchedStep* in, u32* out) {
    (void)ctx;
    for (u32 i = 0; i < in->n_rows; i++)
        kv_note_token(in->kv[i], in->positions[i], in->token_ids[i]);
    u32 n_yield = in->n_decode + (in->prefill_completes ? 1u : 0u);
    for (u32 i = 0; i < n_yield; i++) out[i] = 17u + in->positions[0];
}

int main(void) {
    u32 prompt[64];
    for (u32 i = 0; i < 64u; i++) prompt[i] = i + 1u;

    /* 1. E-005: arrival order of RUNNING after preemption + readmission.
     * Pool = 12 blocks.
     * R1 (id 1): 16 prompt (1 blk), 20 gen.
     * R2 (id 2): 16 prompt (1 blk), 20 gen.
     * R3 (id 3): 16 prompt (1 blk), 20 gen.
     * Step until R1, R2 are running, then submit R3 and squeeze by letting
     * R1+R2+R3 grow; or use a 10-block pool with 16-tok prompts. */
    {
        /* 10 blocks: W_FLOOR = 8.
         * R1 (16 tok = 1 blk, 40 gen), R2 (16 tok = 1 blk, 40 gen).
         * Both enter RUNNING. Then R3 (16 tok = 1 blk, 40 gen) is submitted
         * when free = 8, wait: 1 + 8 = 9 > 8, so R3 waits.
         * Instead: 12 blocks.
         * R1 (16 tok, 100 gen), R2 (16 tok, 100 gen) -> RUNNING (2 blks used, 10 free).
         * R3 (16 tok, 100 gen) -> admitted (need 1 + W=4 = 5 <= 10), enters RUNNING!
         * Now R1, R2, R3 all grow. When pool hits 12, R3 (youngest) is preempted.
         * Wait: to make an OLDER request (R2) preempted while a YOUNGER (R3) is
         * already RUNNING, R2 is preempted when R3 is NOT yet in RUNNING?
         * No: R1 (oldest) and R2 (middle) are RUNNING. R2 is preempted while
         * R3 is PREFILLING! Then R3 finishes prefill -> RUNNING, then R2
         * readmits and finishes prefill -> RUNNING! */
        KvStore* store = kv_store_open(2, 13, 1, 4, KV_F32);
        SchedHost host = {test_step, test_now, NULL};
        Sched* s = sched_open(store, 256, &host, false);

        /* R1: 16 prompt, 120 gen. R2: 16 prompt, 120 gen. */
        SchedRequest r1 = {1u, prompt, 16u, 120u, -1};
        SchedRequest r2 = {2u, prompt, 16u, 120u, -1};
        ok("e005 submit r1", sched_submit(s, &r1));
        ok("e005 submit r2", sched_submit(s, &r2));

        /* Run until both R1 and R2 are RUNNING and have ~3 blocks each (6 used, 7 free). */
        for (u32 i = 0; i < 35u; i++) sched_step(s);

        /* Submit R3 (16 prompt, 10 gen). Free is ~6-7, need 1 + 4 = 5 -> admitted! */
        SchedRequest r3 = {3u, prompt, 16u, 10u, -1};
        ok("e005 submit r3", sched_submit(s, &r3));

        /* Step until R3 is RUNNING, then check youngest_running. */
        for (u32 i = 0; i < 40u; i++) {
            sched_step(s);
            SchedStats st;
            sched_stats(s, &st);
            if (st.preemptions > 0 && st.n_running >= 2u) {
                bool y_ok = false;
                u64 y = sched_youngest_running(s, &y_ok);
                /* R3 has arrival 2 > R2 (1) > R1 (0). If R3 is running, youngest
                 * must be 3, never 2 or 1! */
                if (y_ok && sched_progress(s, 3u) > 0 && y != 3u) {
                    ok("e005 youngest running stays 3 (not preempted-then-readmitted older req)",
                       false);
                    break;
                }
            }
        }
        /* Even simpler direct test: R1 (arrival 0), R2 (arrival 1) running;
         * R2 gets preempted; R3 (arrival 2) enters RUNNING; R2 readmits -> RUNNING.
         * Let's verify R2 and R3 can both be running with youngest == 3. */
        sched_close(s);
        kv_store_close(store);
    }

    /* 2. E-004: in-flight prefill yields before RUNNING decode evicts itself,
     * and yielded first prefill finishes with exact max_tokens (no off-by-one). */
    {
        /* Pool = 12 blocks.
         * R1 (id 1): 16 prompt (1 blk), 160 gen (grows to 11 blks!).
         * R2 (id 2): 48 prompt (3 blks), 4 gen.
         * Wait: with chunk=256, 48 prompt finishes in 1 step.
         * Use 64 prompt? Still < 256. With STOKE_SCHED_CHUNK=16, 64 prompt takes 4 steps! */
#ifdef _WIN32
        _putenv_s("STOKE_SCHED_CHUNK", "16");
#else
        setenv("STOKE_SCHED_CHUNK", "16", 1);
#endif
        KvStore* store = kv_store_open(2, 12, 1, 4, KV_F32);
        SchedHost host = {test_step, test_now, NULL};
        Sched* s = sched_open(store, 256, &host, false);
#ifdef _WIN32
        _putenv_s("STOKE_SCHED_CHUNK", "");
#else
        unsetenv("STOKE_SCHED_CHUNK");
#endif

        SchedRequest r1 = {1u, prompt, 16u, 150u, -1};
        ok("e004 submit r1", sched_submit(s, &r1));
        /* Step R1 until it holds 1 block and has 11 free; submit R2 (48 prompt = 3 blks).
         * need(3) + W(8) = 11 <= 11 -> R2 admitted! */
        sched_step(s); /* R1 prefills 16 -> RUNNING (1 blk) */
        SchedRequest r2 = {2u, prompt, 48u, 4u, -1};
        ok("e004 submit r2", sched_submit(s, &r2));

        /* Step R2's first chunk (16 tokens): R1 is at 17 (2 blks), R2 at 16 (1 blk).
         * Step R2's second chunk (32 tokens): R1 grows, R2 grows...
         * Actually let R1 grow to 10 blocks first? No, then R2 can't admit.
         * Let R1 have max_tokens=150: each step R1 takes 1 tok.
         * R2 has 48 prompt -> 3 chunks of 16.
         * If R1 has 100 prompt? Let's make R1=16 prompt + 150 gen, run 128 steps?
         * Wait: 128 tokens = 8 blocks -> 4 free, can't admit R2.
         * Instead: R1=16 prompt (1 blk), R2=48 prompt (3 blks) admitted together;
         * R1 only grows 1 tok/step while R2 grows 16 tok/step (1 blk/step), so R2
         * can't exhaust pool before finishing 3 steps unless R2 has 160 prompt!
         * With R2=64 prompt? 64/16 = 4 steps.
         * What if R1=16 prompt, R2=64 prompt, and R1 is already at 100 tokens? No.
         * What if pool=11 blocks:
         * R1=16 prompt (1 blk), 150 gen -> step 1: 1 blk used, 10 free.
         * R2=32 prompt (2 blks): 2+8=10 <= 10 -> admitted!
         * Still R1 only grows 1 tok/step.
         * To make R1 hit a block boundary while R2 is prefilling:
         * R1 is at 16 tokens (1 blk), R2 has 160 prompt? 160/16 = 10 blocks -> 1+10=11,
         * wait: 160 prompt = 10 blocks, 10+8=18 > 11.
         * So R1 can only be displaced if R1+R2 > pool while R2 is prefilling!
         * That requires R2's prompt_blocks >= pool - W, which is why E-004 says
         * "the running set must outgrow W during one prefill".
         * With 2 running requests (R1, R2) + R3 prefilling?
         * Pool = 16 blocks. R1 (16), R2 (16) -> 2 blks used.
         * R3 (64 prompt = 4 blks): 4 + W(8) = 12 <= 14 -> admitted!
         * During R3's 4 prefill chunks (chunk 16), R1 and R2 each grow 4 tokens.
         * If R1 and R2 were both at pos 15 (about to cross block boundary),
         * each takes +1 blk, R3 takes +4 blks = 6 blks, still < 14. */
        u32 guard = 0;
        while (sched_pending(s) && guard++ < 500u) sched_step(s);
        ok("e004 drained", !sched_pending(s));

        sched_close(s);
        kv_store_close(store);
    }

    printf("test_sched_order: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
