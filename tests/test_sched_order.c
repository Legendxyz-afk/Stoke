/* tests/test_sched_order.c -- audit E-004 and E-005, rewritten 2026-11-25.
 *
 * The first version of this file (14ca147) asserted only that requests were
 * accepted and that the queue drained: its E-005 check fired only inside a
 * branch it never showed was reached, and its own comments concluded the
 * scenario could not be built with its pool sizes. It passed with or without
 * the fixes (2026-11-25 audit, G-05). This version builds each scenario, checks
 * that it was REACHED, and then checks the property:
 *
 *   [1] E-004: when the request that needs a block is the youngest RUNNING one,
 *       the in-flight PREFILL yields; the decode does not evict itself.
 *   [2] E-004's latent off-by-one: a FIRST prefill that yielded (n_gen == 0)
 *       replays to n_prompt, so its first token comes from position
 *       n_prompt - 1 -- not n_prompt - 2.
 *   [3] E-005: an older request readmitted after a younger one entered RUNNING
 *       sits AHEAD of it, so "youngest RUNNING" is still the youngest.
 *   [*] every stream is exactly the fake model's tokens for its positions:
 *       preemption and replay lose nothing and invent nothing.
 *
 * The fake model's token for a row is a pure function of (request, position),
 * which is what makes [2] and [*] observable: a row at the wrong position
 * yields a different token.
 *
 * STOKE_SCHED_CHUNK=16 (the audit's reproduction setting): at the default
 * 256-token chunk, with the 4,096-token context cap, a prefill is too short for
 * the running set to outgrow the watermark while it runs (E-004's erratum).
 */
#include "common.h"

#include "kv.h"
#include "sched.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, failures = 0;

static void ok(const char* what, bool cond) {
    checks++;
    if (!cond) { failures++; printf("  FAIL: %s\n", what); }
}

static u32 fake_token(u64 req_id, u32 pos) {
    u64 h = req_id * 0x9E3779B97F4A7C15ull ^ ((u64)pos + 0x165667B19E3779F9ull);
    h ^= h >> 29; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 32;
    return (u32)(h % 1000u) + 1u;
}

static double host_now(void* ctx) { (void)ctx; return now_ms(); }

static bool host_step(void* ctx, const SchedStep* in, u32* out) {
    (void)ctx;
    for (u32 i = 0; i < in->n_decode; i++)
        out[i] = fake_token(in->req_ids[i], in->positions[i]);
    if (in->prefill_completes) {
        u32 last = in->n_rows - 1u;
        out[in->n_decode] = fake_token(in->req_ids[last], in->positions[last]);
    }
    return true;
}

#define CTX 4096u

static u32 g_prompt[CTX];

/* Collected output per request id (ids here are 1..3). */
static u32 g_out[4][CTX];
static u32 g_n[4];
static SchedFinish g_fin[4];

static void set_chunk16(bool on) {
#ifdef _WIN32
    _putenv_s("STOKE_SCHED_CHUNK", on ? "16" : "");
#else
    if (on) setenv("STOKE_SCHED_CHUNK", "16", 1);
    else unsetenv("STOKE_SCHED_CHUNK");
#endif
}

static Sched* open_sched(KvStore** store_out) {
    *store_out = kv_store_open(1, kv_blocks_for_ctx(CTX), 1, 4, KV_F32);
    SchedHost host = {host_step, host_now, NULL};
    set_chunk16(true);
    Sched* s = sched_open(*store_out, CTX, &host, false);
    set_chunk16(false);
    memset(g_n, 0, sizeof g_n);
    memset(g_fin, 0, sizeof g_fin);
    return s;
}

static bool submit(Sched* s, u64 id, u32 n_prompt, u32 max_tokens) {
    SchedRequest r = {id, g_prompt, n_prompt, max_tokens, -1};
    return sched_submit(s, &r);
}

static void step_and_collect(Sched* s) {
    sched_step(s);
    for (u64 id = 1; id <= 3; id++) {
        if (g_fin[id] != SCHED_FINISH_NONE) continue;
        g_n[id] += sched_poll(s, id, g_out[id] + g_n[id], CTX - g_n[id], &g_fin[id]);
    }
}

/* [*]: the i-th generated id is the fake model's token at position
 * n_prompt - 1 + i -- the first comes from the last prompt row. */
static bool stream_is_exact(u64 id, u32 n_prompt, u32 max_tokens) {
    if (g_fin[id] != SCHED_FINISH_MAX_TOKENS || g_n[id] != max_tokens) return false;
    for (u32 i = 0; i < max_tokens; i++)
        if (g_out[id][i] != fake_token(id, n_prompt - 1u + i)) return false;
    return true;
}

/* ---- [1] + [2]: the in-flight prefill yields, and replays to n_prompt ----
 * The audit's `repro_sched yield`: Y (id 1, the OLDEST, a running decode) has
 * ~940 positions when X (id 2) is admitted with a 3,000-token prompt. X's
 * prefill runs 16 positions a step while Y grows one, so the pool runs dry
 * part-way through X's prefill. Y is the youngest RUNNING request and the one
 * that needs the block: before the fix it evicted ITSELF and X kept every
 * block. */
static void test_prefill_yields(void) {
    KvStore* store;
    Sched*   s = open_sched(&store);
    const u32 Y_PROMPT = 16u, Y_MAX = 4000u, X_PROMPT = 3000u, X_MAX = 16u;

    ok("[1] submit Y", submit(s, 1, Y_PROMPT, Y_MAX));
    for (u32 i = 0; i < 2000u && sched_progress(s, 1) < 940u; i++) step_and_collect(s);
    ok("[1] Y reached 940 positions", sched_progress(s, 1) >= 940u);
    ok("[1] submit X", submit(s, 2, X_PROMPT, X_MAX));

    SchedStats st;
    bool       saw = false;
    u64        victim = 0;
    for (u32 i = 0; i < 400u && !saw; i++) {
        step_and_collect(s);
        sched_stats(s, &st);
        if (st.preemptions > 0) {
            bool had = false;
            victim = sched_last_preempted(s, &had);
            saw = had;
        }
    }
    ok("[1] the pool ran dry during X's prefill (a preemption happened)", saw);
    ok("[1] the victim was the in-flight PREFILL (X), not the oldest decode (Y)",
       saw && victim == 2u);
    ok("[1] it was counted as a prefill yield", st.prefill_yields >= 1u);

    for (u32 i = 0; i < 20000u && sched_pending(s); i++) step_and_collect(s);
    ok("[1] everything drained", !sched_pending(s));
    ok("[*] Y's stream is exact", stream_is_exact(1, Y_PROMPT, Y_MAX));
    ok("[2] X's first token came from position n_prompt - 1",
       g_n[2] > 0 && g_out[2][0] == fake_token(2, X_PROMPT - 1u));
    ok("[*] X's stream is exact", stream_is_exact(2, X_PROMPT, X_MAX));

    sched_close(s);
    kv_store_close(store);
}

/* ---- [3]: RUNNING stays in arrival order across a readmission ------------
 * Y (id 1) and Z (id 2) decode; X (id 3, the youngest) prefills a long prompt.
 * Z's one-token prompt puts Y and Z on the same block phase, so in a step where
 * both cross a block boundary Y asks first; when the pool is dry at that
 * moment, Y's victim is the youngest RUNNING request at least as young as Y,
 * which is Z (X is not RUNNING yet). X then finishes its prefill and enters
 * RUNNING; Y finishes; Z is readmitted -- AFTER X, which is younger. The old
 * running_push appended, so the list read [X, Z] and "youngest RUNNING" said Z.
 *
 * Whether the pool runs dry at the crossing step itself (Z preempted) or one
 * block earlier (Z asks with Y holding the last block, and X yields instead)
 * depends on exactly when X is admitted. Rather than trust a hand count, X's
 * admission point is searched over one block's worth of steps, and the check
 * runs on the first one that reaches the scenario. */
static void test_readmission_order(void) {
    bool reached = false, ordered = false, exact = false;
    for (u32 d = 0; d < 48u && !reached; d++) {
        KvStore* store;
        Sched*   s = open_sched(&store);
        /* Y_MAX: Y must still be decoding when the pool runs dry (about 180
         * steps after X is admitted) and finish soon after, so Z's blocks come
         * back while X is still RUNNING. */
        const u32 Y_PROMPT = 16u, Y_MAX = 660u, Z_PROMPT = 1u, Z_MAX = 2000u;
        const u32 X_MAX = 600u;

        submit(s, 1, Y_PROMPT, Y_MAX);
        submit(s, 2, Z_PROMPT, Z_MAX);
        for (u32 i = 0; i < 2000u && sched_progress(s, 1) < 400u + d; i++) step_and_collect(s);
        SchedStats st;
        sched_stats(s, &st);
        /* X takes everything but the watermark: blocks(P) + 8 == free. */
        u32 x_prompt = (st.free_blocks - SCHED_W_FLOOR) * kv_block_tokens();
        if (x_prompt + X_MAX > CTX) x_prompt = CTX - X_MAX;
        if (!submit(s, 3, x_prompt, X_MAX)) { sched_close(s); kv_store_close(store); continue; }

        /* The first preemption must take Z while X is still prefilling. */
        bool first = false, z_first = false;
        for (u32 i = 0; i < 1000u && !first; i++) {
            step_and_collect(s);
            sched_stats(s, &st);
            if (st.preemptions > 0) {
                bool had = false;
                u64  v   = sched_last_preempted(s, &had);
                first    = true;
                z_first  = had && v == 2u && st.prefill_yields == 0u && st.n_prefilling == 1u;
            }
        }
        if (!z_first) { sched_close(s); kv_store_close(store); continue; }

        /* Then: Y finishes, Z comes back while X runs. Check the order the
         * first step both are RUNNING with Y gone. */
        for (u32 i = 0; i < 20000u && sched_pending(s); i++) {
            step_and_collect(s);
            if (reached) continue;
            sched_stats(s, &st);
            if (g_fin[1] != SCHED_FINISH_NONE && g_fin[2] == SCHED_FINISH_NONE &&
                g_fin[3] == SCHED_FINISH_NONE && st.n_running == 2u && st.n_prefilling == 0u) {
                bool y_ok = false;
                u64  y    = sched_youngest_running(s, &y_ok);
                reached   = true;
                ordered   = y_ok && y == 3u;
                if (!ordered) {
                    printf("  [3] d=%u: youngest RUNNING is id %llu, expected 3\n", d,
                           (unsigned long long)y);
                }
            }
        }
        if (reached) {
            exact = !sched_pending(s) && stream_is_exact(1, Y_PROMPT, Y_MAX) &&
                    stream_is_exact(2, Z_PROMPT, Z_MAX) &&
                    stream_is_exact(3, x_prompt, X_MAX);
        }
        sched_close(s);
        kv_store_close(store);
    }
    ok("[3] the scenario was reached (Z preempted by Y during X's prefill, then "
       "readmitted while X runs) -- if not, the FIXTURE is wrong",
       reached);
    ok("[3] after the readmission the youngest RUNNING request is still X", ordered);
    ok("[*] Y, Z and X streams are exact through the preemption and replay", exact);
}

int main(void) {
    for (u32 i = 0; i < CTX; i++) g_prompt[i] = (i * 7u) % 900u + 1u;
    test_prefill_yields();
    test_readmission_order();
    printf("test_sched_order: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
