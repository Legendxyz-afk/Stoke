/* src/serve.c -- the model-backed SchedHost. See serve.h. */
#include "common.h"

#include "serve.h"

#include "kernels/kernels.h"

struct ServeHost {
    Model* m;
    u32    n_embd, n_vocab;

    /* Sized to the widest batch seen, grown on demand, never shrunk -- the step
     * must not allocate. */
    f32*  xbuf;  /* [cap][n_embd]  hidden state out of the forward   */
    f32** xp;    /* [cap]                                            */
    f32** yp;    /* [l_cap] the subset of rows that yield an id      */
    f32*  lbuf;  /* [l_cap][n_vocab] logits                          */
    f32** lp;    /* [l_cap]                                          */
    u32   cap;
    u32   l_cap;

    u64 rows, steps;

    /* NULL = greedy, which is the default and the M5 measurement path. */
    ServeSampleFn sample;
    void*         sctx;
};

/* ⚠ BOTH ensure_* RETURN FALSE RATHER THAN fatal() (audit 2026-11-12, E-031
 * item 1): they run inside stoke_step, where fatal() is exit(1) for the host.
 * A failure keeps whatever DID grow (it is only larger) and leaves the
 * capacity field, and with it every pointer table, as it was. */
static bool ensure_x(ServeHost* h, u32 n) {
    if (n <= h->cap) return true;
    f32* xbuf = (f32*)realloc(h->xbuf, (size_t)n * h->n_embd * sizeof(f32));
    if (!xbuf) return false;
    h->xbuf = xbuf;
    f32** xp = (f32**)realloc(h->xp, (size_t)n * sizeof(f32*));
    if (!xp) {
        /* xbuf may have MOVED: the old rows' pointers must follow it. */
        for (u32 i = 0; i < h->cap; i++) h->xp[i] = h->xbuf + (size_t)i * h->n_embd;
        return false;
    }
    h->xp = xp;
    h->cap = n;
    /* EVERY pointer is rebuilt, not just the new ones: the realloc above may
     * have MOVED the buffer, which leaves every previously stored row pointer
     * dangling. Same hazard, and same answer, as model.c's scratch_n_ensure --
     * reachable only by a batch that grows, so a fixed-width test never sees
     * it. (Restored 2026-11-25; 4af8183 deleted it. ensure_l below has the
     * same hazard and the same loop.) */
    for (u32 i = 0; i < n; i++) {
        h->xp[i] = h->xbuf + (size_t)i * h->n_embd;
    }
    return true;
}

/* Logits buffers sized by yield count (n_decode + at most 1), never by
 * n_rows (which includes up to 256 non-yielding prefill rows -- audit E-010). */
static bool ensure_l(ServeHost* h, u32 n_yield) {
    if (n_yield <= h->l_cap) return true;
    f32* lbuf = (f32*)realloc(h->lbuf, (size_t)n_yield * h->n_vocab * sizeof(f32));
    if (!lbuf) return false;
    h->lbuf = lbuf;
    /* lbuf may have MOVED: until l_cap does, the old logits pointers follow it. */
    for (u32 i = 0; i < h->l_cap; i++) h->lp[i] = h->lbuf + (size_t)i * h->n_vocab;
    f32** yp = (f32**)realloc(h->yp, (size_t)n_yield * sizeof(f32*));
    if (!yp) return false;
    h->yp = yp;
    f32** lp = (f32**)realloc(h->lp, (size_t)n_yield * sizeof(f32*));
    if (!lp) return false;
    h->lp = lp;
    h->l_cap = n_yield;
    for (u32 i = 0; i < n_yield; i++) {
        h->lp[i] = h->lbuf + (size_t)i * h->n_vocab;
    }
    return true;
}

/* ▶▶ WHICH ROWS YIELD AN ID, AND WHY IT IS NOT "ALL OF THEM". A step carries
 * every runnable decode (rows [0, n_decode)) plus at most one prefill chunk
 * (the rest). A decode row always yields the next token. A prefill row yields
 * nothing EXCEPT the chunk's last row, and only when that chunk completes the
 * prompt -- the interior of a prompt is being ingested, not predicted. The
 * scheduler states both facts in SchedStep rather than leaving this file to
 * infer them from row counts, because inferring them is how a host ends up
 * sampling a token from the middle of somebody's prompt. */
/* ▶ STOKE_STEP_TRACE=1 (2026-09-15): one stderr line per step -- wall-clock
 * offset, rows, decode rows, prefill rows, forward ms, logits ms -- so a
 * serving run's WALL can be decomposed into its phases (serialized prefill
 * with riding decodes, the full-width decode tail, the drain) instead of
 * argued about. Off by default: one branch per step. The line is written
 * AFTER the step's work, so it cannot perturb what it times. */
static int    g_step_trace = -1;
static double g_step_t0 = 0.0;

static bool serve_step(void* ctx, const SchedStep* in, u32* out) {
    ServeHost* h = (ServeHost*)ctx;
    if (in->n_rows == 0) return true;
    u32 n_yield = in->n_decode + (in->prefill_completes ? 1u : 0u);
    /* ▶ EVERYTHING THIS BATCH NEEDS IS GROWN HERE, BEFORE ANY OF IT IS
     * COMPUTED, and a refusal returns false having run nothing (audit
     * 2026-11-12, E-031 item 1). The model's per-row scratch first -- it is
     * the bulk, about 180 KB a row on the 4B model -- then the activations
     * and the logits this file hands it. After these three the forward pass
     * and the logits projection find every buffer already big enough. */
    if (!model_reserve_batch(h->m, in->n_rows) || !ensure_x(h, in->n_rows) ||
        (n_yield > 0 && !ensure_l(h, n_yield))) {
        return false;
    }
    if (g_step_trace < 0) {
        const char* e = getenv("STOKE_STEP_TRACE");
        g_step_trace = (e != NULL && e[0] == '1') ? 1 : 0;
        g_step_t0 = now_ms();
    }
    double t_fwd0 = g_step_trace ? now_ms() : 0.0;

    model_forward_batch(h->m, in->kv, in->token_ids, in->positions, in->n_rows,
                        h->xp);

    double t_fwd1 = g_step_trace ? now_ms() : 0.0;

    u32 yi = 0;
    for (u32 i = 0; i < in->n_decode; i++) h->yp[yi++] = h->xp[i];
    if (in->prefill_completes) h->yp[yi++] = h->xp[in->n_rows - 1u];

    if (n_yield > 0) {
        /* ONE projection for the whole yielding set. token_embd is 319 MB on
         * the 4B model, so per-row here would cost more than the rest of the
         * forward -- see model_compute_logits_batch. */
        model_compute_logits_batch(h->m, (const f32* const*)h->yp, n_yield,
                                   h->lp);
        if (h->sample) {
            /* The row a yielding index refers to, mirroring how yp was built
             * just above: decodes are rows [0, n_decode), and the prefill's
             * contribution is the batch's LAST row. Deriving it twice from the
             * same rule rather than storing an index keeps the two in step. */
            for (u32 i = 0; i < n_yield; i++) {
                u32 row = (i < in->n_decode) ? i : in->n_rows - 1u;
                out[i]  = h->sample(h->sctx, in->req_ids[row],
                                    in->positions[row], h->lp[i], h->n_vocab);
            }
        } else {
            for (u32 i = 0; i < n_yield; i++)
                out[i] = argmax(h->lp[i], h->n_vocab);
        }
    }

    h->rows += in->n_rows;
    h->steps++;
    if (g_step_trace) {
        double t_end = now_ms();
        fprintf(stderr, "step trace: k=%llu t=%.1f rows=%u decode=%u prefill=%u "
                        "yield=%u fwd=%.1f logits=%.1f\n",
                (unsigned long long)h->steps, t_fwd0 - g_step_t0, in->n_rows,
                in->n_decode, in->n_rows - in->n_decode, n_yield,
                t_fwd1 - t_fwd0, t_end - t_fwd1);
    }
    return true;
}

static double serve_now(void* ctx) {
    (void)ctx;
    return now_ms();
}

void serve_host_set_sampler(ServeHost* h, ServeSampleFn fn, void* ctx) {
    if (!h) fatal("serve: serve_host_set_sampler -- host must be non-NULL");
    h->sample = fn;
    h->sctx   = ctx;
}

ServeHost* serve_host_open(Model* m) {
    if (!m) fatal("serve: serve_host_open -- model must be non-NULL");
    ServeHost* h = (ServeHost*)xcalloc(1, sizeof(ServeHost));
    h->m = m;
    h->n_embd = model_n_embd(m);
    h->n_vocab = model_n_vocab(m);
    return h;
}

void serve_host_close(ServeHost* h) {
    if (!h) return;
    free(h->xbuf); free(h->lbuf); free(h->xp); free(h->yp); free(h->lp);
    free(h);
}

SchedHost serve_host(ServeHost* h) {
    SchedHost sh;
    sh.step = serve_step;
    sh.now_ms = serve_now;
    sh.ctx = h;
    return sh;
}

u64 serve_host_rows(const ServeHost* h) { return h->rows; }
u64 serve_host_steps(const ServeHost* h) { return h->steps; }
