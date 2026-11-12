/* src/sample.c -- token selection from logits. See sample.h for the contract
 * and for why every function here is pure.
 */
#include "common.h"

#include "sample.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

/* The candidate cap of the FAST path: a top_k at or below it is selected by
 * partial insertion into stack arrays of this size. Above it (top_k 0
 * included) sample_wide runs instead -- it is a cost boundary, NOT a cap on
 * what a caller may ask for (audit 2026-11-12, E-008). */
#define SAMPLE_FAST_K 512u

static void top_k_indices(const f32* v, u32 n, u32 k, u32* idx);

/* splitmix64. Chosen because a draw must be a PURE function of (seed, pos) --
 * see sample.h -- and splitmix64 turns a counter into a well-distributed 64-bit
 * value in four operations with no state to carry. Mixing the position INTO the
 * seed rather than iterating from it is what makes position 900 as cheap and as
 * reproducible as position 1, which matters because a replayed sequence asks
 * for its positions in whatever order the scheduler rebuilds them. */
u64 sample_rng(u64 seed, u32 pos) {
    u64 z = seed + 0x9E3779B97F4A7C15ULL * ((u64)pos + 1u);
    z     = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z     = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static u32 greedy(const f32* logits, u32 n) {
    u32 best = 0;
    for (u32 i = 1; i < n; i++) {
        if (logits[i] > logits[best]) best = i;
    }
    return best;
}

/* The repeat penalty, applied to LOGITS before anything else reads them.
 *
 * ⚠ THE SIGN RULE IS NOT COSMETIC. llama.cpp divides a positive logit by the
 * penalty and MULTIPLIES a negative one; halving a logit of -8 to -4 would
 * otherwise make a disfavoured token MORE likely, which is the opposite of a
 * penalty and shows up as the model repeating exactly the words you asked it to
 * avoid.
 *
 * ▶▶ ONCE PER DISTINCT TOKEN IN THE LAST SAMPLE_PENALTY_LAST_N POSITIONS --
 * llama.cpp's rule (llama-sampler.cpp, penalties_apply over a ring of
 * penalty_last_n = 64), prompt included because its server feeds every prompt
 * token into the sampler before the first draw. Audit 2026-11-12, E-007: this
 * applied the penalty once per OCCURRENCE over the whole generation, prompt
 * excluded, so a token generated n times was hit by penalty^n -- spaces,
 * commas, "the" sank exponentially as an answer grew, and a client carrying
 * llama.cpp's customary 1.1 over got a far stronger, ever-growing penalty.
 *
 * The window ends at `pos`, the row's own input token: [pos - 63, pos]. A
 * distinct-check over at most 64 entries is ~2k comparisons, nothing beside a
 * forward pass, and it needs no allocation. */
static void apply_repeat_penalty(f32* v, u32 n, const u32* history,
                                 u32 n_history, u32 pos, f32 penalty) {
    if (penalty <= 1.0f || !history || n_history == 0) return;
    u32 hi = pos + 1u;
    if (hi > n_history) hi = n_history;
    u32 lo = hi > SAMPLE_PENALTY_LAST_N ? hi - SAMPLE_PENALTY_LAST_N : 0u;
    for (u32 q = lo; q < hi; q++) {
        u32 id = history[q];
        if (id >= n) continue; /* an unset position */
        bool seen = false;
        for (u32 j = lo; j < q; j++) {
            if (history[j] == id) {
                seen = true;
                break;
            }
        }
        if (seen) continue;
        v[id] = (v[id] > 0.0f) ? v[id] / penalty : v[id] * penalty;
    }
}

/* ---- the wide path: top_k 0 (no rank truncation) or above the fast cap ------
 *
 * "a ranks before b": higher value first, and the LOWER index first among
 * equals -- the same order top_k_indices produces, so a prefix taken from
 * either is the same prefix. A total order, which is what makes the result a
 * pure function of the inputs. */
static bool ranks_before(const f32* v, u32 a, u32 b) {
    return v[a] > v[b] || (v[a] == v[b] && a < b);
}

/* Heap over h[0..end) in which a parent ranks AFTER its children. */
static void sift_down(const f32* v, u32* h, u32 root, u32 end) {
    for (;;) {
        u32 child = 2u * root + 1u;
        if (child >= end) return;
        if (child + 1u < end && ranks_before(v, h[child], h[child + 1u])) child++;
        if (!ranks_before(v, h[root], h[child])) return;
        u32 t = h[root];
        h[root] = h[child];
        h[child] = t;
        root = child;
    }
}

/* h[0..n) := every index, in rank order. Heapsort: O(n log n), in place, no
 * recursion and no allocation -- it runs only for a top_k above the fast cap
 * or a nucleus wider than it, both of which a caller has to ask for. */
static void rank_sort(const f32* v, u32* h, u32 n) {
    for (u32 i = 0; i < n; i++) h[i] = i;
    if (n < 2u) return;
    for (u32 s = n / 2u; s-- > 0u;) sift_down(v, h, s, n);
    for (u32 end = n - 1u; end > 0u; end--) {
        u32 t = h[0];
        h[0] = h[end];
        h[end] = t;
        sift_down(v, h, 0, end);
    }
}

/* Draws from h[0..m) with weights v[h[i]], whose total is `mass`. */
static u32 draw_ranked(const f32* v, const u32* h, u32 m, double mass, f32 r) {
    double t = (double)r * mass, acc = 0.0;
    for (u32 i = 0; i < m; i++) {
        acc += (double)v[h[i]];
        if (t <= acc) return h[i];
    }
    return h[m - 1u]; /* only through rounding at the very top */
}

/* Shortest prefix of h[0..m) whose mass reaches `want`; at least one. */
static u32 nucleus_len(const f32* v, const u32* h, u32 m, double want,
                       double* mass_out) {
    double acc  = 0.0;
    u32    keep = 0;
    for (u32 i = 0; i < m; i++) {
        acc += (double)v[h[i]];
        keep = i + 1u;
        if (acc >= want) break;
    }
    *mass_out = acc;
    return keep;
}

/* Audit 2026-11-12, E-008: sampling was ALWAYS cut to the top 512, whatever
 * top_k said, while stoke.h and sample.h document top_k 0 as "no truncation by
 * rank" -- and at a high temperature the mass past rank 512 is not negligible.
 * This path honours both. `v` holds the penalised logits and is overwritten
 * with exp((v - max) / T); `k` is the candidate count (n for "all").
 *
 * The common shapes stay cheap: no truncation at all is one O(n) pass drawing
 * in index order, and a nucleus over everything first checks the top 512 --
 * the same exact prefix a full sort would give whenever the mass is reached
 * inside it, which is almost always at an ordinary temperature. Only a nucleus
 * wider than 512, or an explicit top_k above it, pays for the full sort. */
static u32 sample_wide(const SampleParams* p, f32* v, u32* idx, u32 n, u32 k,
                       f32 r) {
    f32 maxv = v[0];
    for (u32 i = 1; i < n; i++) {
        if (v[i] > maxv) maxv = v[i];
    }
    double total = 0.0;
    for (u32 i = 0; i < n; i++) {
        v[i] = expf((v[i] - maxv) / p->temperature);
        total += (double)v[i];
    }
    if (!(total > 0.0)) return greedy(v, n);

    bool nucleus = p->top_p > 0.0f && p->top_p < 1.0f;

    if (k >= n && !nucleus) {
        double t = (double)r * total, acc = 0.0;
        for (u32 i = 0; i < n; i++) {
            acc += (double)v[i];
            if (t <= acc) return i;
        }
        return greedy(v, n); /* only through rounding at the very top */
    }

    if (k >= n) {
        /* A nucleus over the whole vocabulary: try the top 512 first. */
        top_k_indices(v, n, SAMPLE_FAST_K, idx);
        double mass;
        u32    keep = nucleus_len(v, idx, SAMPLE_FAST_K, (double)p->top_p * total,
                                  &mass);
        if (mass >= (double)p->top_p * total) return draw_ranked(v, idx, keep, mass, r);
        rank_sort(v, idx, n);
        keep = nucleus_len(v, idx, n, (double)p->top_p * total, &mass);
        return draw_ranked(v, idx, keep, mass, r);
    }

    /* An explicit top_k above the fast cap: the candidates are the top k, and
     * the nucleus (if any) is taken over THEIR mass, as the fast path does. */
    rank_sort(v, idx, n);
    double cand = 0.0;
    for (u32 i = 0; i < k; i++) cand += (double)v[idx[i]];
    if (!nucleus) return draw_ranked(v, idx, k, cand, r);
    double mass;
    u32    keep = nucleus_len(v, idx, k, (double)p->top_p * cand, &mass);
    return draw_ranked(v, idx, keep, mass, r);
}

/* Partial selection: leaves the `k` largest values of `v` in `idx[0..k)`,
 * descending. O(n*k) and k is small in practice; a full sort of a 152k-entry
 * vocabulary per token would cost more than the truncation saves. */
static void top_k_indices(const f32* v, u32 n, u32 k, u32* idx) {
    for (u32 i = 0; i < k; i++) idx[i] = 0;
    u32 filled = 0;
    for (u32 i = 0; i < n; i++) {
        if (filled < k) {
            u32 j = filled++;
            while (j > 0 && v[idx[j - 1]] < v[i]) { idx[j] = idx[j - 1]; j--; }
            idx[j] = i;
        } else if (v[i] > v[idx[k - 1]]) {
            u32 j = k - 1;
            while (j > 0 && v[idx[j - 1]] < v[i]) { idx[j] = idx[j - 1]; j--; }
            idx[j] = i;
        }
    }
}

u32 sample_token(const SampleParams* p, u32 pos, const f32* logits, u32 n_vocab,
                 const u32* history, u32 n_history, SampleScratch* sc) {
    if (!p || !logits || n_vocab == 0) return 0;
    f32* scratch = sc ? sc->v : NULL;

    /* ▶ GREEDY IS THE FIRST BRANCH AND IT TOUCHES NOTHING ELSE. temperature 0
     * is what the M0 harness sends on every request, so it is the hot path, and
     * it must be bit-identical to the argmax it replaces -- no penalty pass, no
     * copy, no softmax, no rounding introduced on the way past. */
    if (p->temperature <= 0.0f) {
        if (p->repeat_penalty > 1.0f && history && n_history > 0 && scratch) {
            memcpy(scratch, logits, (size_t)n_vocab * sizeof(f32));
            apply_repeat_penalty(scratch, n_vocab, history, n_history, pos,
                                 p->repeat_penalty);
            return greedy(scratch, n_vocab);
        }
        return greedy(logits, n_vocab);
    }
    if (!scratch || !sc->idx) return greedy(logits, n_vocab);

    memcpy(scratch, logits, (size_t)n_vocab * sizeof(f32));
    apply_repeat_penalty(scratch, n_vocab, history, n_history, pos,
                         p->repeat_penalty);

    /* The draw. 53 bits of the 64 is more than an f32 accumulation can
     * distinguish, and taking the HIGH bits avoids the weak low bits of any
     * multiplicative generator. One draw per (seed, pos), whichever path. */
    f32 r = (f32)((sample_rng(p->seed, pos) >> 11) * (1.0 / 9007199254740992.0));

    /* The candidate set, by rank. top_k 0 means the whole vocabulary; a k past
     * the fast path's cap goes to sample_wide, which honours it exactly. */
    u32 k = (p->top_k == 0u || p->top_k > n_vocab) ? n_vocab : p->top_k;
    if (k > SAMPLE_FAST_K) return sample_wide(p, scratch, sc->idx, n_vocab, k, r);

    u32 idx[SAMPLE_FAST_K];
    top_k_indices(scratch, n_vocab, k, idx);

    /* Softmax over the candidates, shifted by the max for numerical stability
     * -- exp(8/temperature) overflows f32 for a small temperature and would
     * turn the whole distribution into NaN, which then samples as index 0. */
    f32 maxv = scratch[idx[0]];
    f32 sum  = 0.0f;
    f32 prob[SAMPLE_FAST_K];
    for (u32 i = 0; i < k; i++) {
        prob[i] = expf((scratch[idx[i]] - maxv) / p->temperature);
        sum += prob[i];
    }
    if (!(sum > 0.0f)) return idx[0];
    for (u32 i = 0; i < k; i++) prob[i] /= sum;

    /* top_p: keep the shortest prefix whose mass reaches p, and ALWAYS keep at
     * least one -- a threshold below the winner's own share must collapse to
     * the winner rather than to an empty set. */
    /* ⚠ `top_p <= 0` MEANS UNSET, NOT "KEEP NOTHING". A zeroed params
     * struct has top_p 0, and reading that literally makes the nucleus one
     * token -- so every caller who zeroed a struct and set only a
     * temperature would get greedy output back and no error. The tests
     * caught exactly that: 400 draws at temperature 8 with top_k 2 never
     * once produced the runner-up. Treating it as unset is also the only
     * sane reading of a client literally asking to keep zero mass. */
    u32 keep = k;
    if (p->top_p > 0.0f && p->top_p < 1.0f) {
        f32 acc = 0.0f;
        keep    = 0;
        for (u32 i = 0; i < k; i++) {
            acc += prob[i];
            keep = i + 1;
            if (acc >= p->top_p) break;
        }
        if (keep == 0) keep = 1;
    }

    f32 kept = 0.0f;
    for (u32 i = 0; i < keep; i++) kept += prob[i];
    if (!(kept > 0.0f)) return idx[0];

    f32 t   = r * kept;
    f32 acc = 0.0f;
    for (u32 i = 0; i < keep; i++) {
        acc += prob[i];
        if (t <= acc) return idx[i];
    }
    return idx[keep - 1]; /* only reachable through f32 rounding at the very top */
}
