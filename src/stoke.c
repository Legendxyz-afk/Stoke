/* src/stoke.c -- the public ABI, implemented as a thin composition.
 *
 * ▶ THIN ON PURPOSE. Every function here is argument validation plus a call
 * into sched.c / tok.c / model.c. Nothing in this file decides anything about
 * inference. If a function here grows a policy, that policy belongs in the
 * layer below and this file is the wrong place to have noticed it.
 *
 * ▶▶ THE ONE PIECE OF REAL WORK IS `stoke_open`, AND IT IS THE TRAP.
 * Opening touches five subsystems, any of which fatal()s on malformed input.
 * A CLI is entitled to die there; a library is not. So the whole construction
 * runs under a StokeTrap (see common.h) and the failure path tears down
 * whatever was built. Every pointer the teardown reads is `volatile`, because a
 * non-volatile local modified between `setjmp` and `longjmp` is indeterminate
 * afterwards -- and it would be indeterminate ONLY on the failure path, which
 * is the path least likely to be exercised and most likely to be trusted.
 */
#include "common.h"

#include "gguf.h"
#include "kernels/kernels.h"
#include "kv.h"
#include "model.h"
#include "pool.h"
#include "sched.h"
#include "sample.h"
#include "serve.h"
#include "stoke.h"
#include "tok.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

#define STOKE_DEFAULT_SEQS 8u

/* The thread count an engine opened for CONCURRENCY runs with when the caller
 * asks for the default (n_threads == 0). The pool's own default is 8, from the
 * 2026-08-04 N=1 sweep (pool.h). At N=8 SERVING the optimum has moved up,
 * exactly as pool.h's note said it would when the kernels got faster: measured
 * 2026-09-11 on Qwen3-4B Q4_K_M, one server lifetime per unit, interleaved,
 * 10 threads finish the same work in 5.8% less wall than 8 (both pairs, arm
 * spreads under 0.6%) and turn clause 2's llama half from 0.980x to 1.013x
 * (docs/superpowers/gate-reports/2026-09-11-pool-ab-8.md and
 * 2026-09-11-clause2-e2e-8-10t.md). N=1 is UNCHANGED at 10 (0.993x, inside
 * noise; 10.6 vs 10.6 tok/s in the 08-04 sweep too), so a single-sequence
 * engine keeps the pool default: the optimum is a property of the WORKLOAD
 * SHAPE, not of the machine. 128 greedy tokens are byte-identical at 1, 8 and
 * 10 threads -- the count does not enter the arithmetic on this path.
 *
 * RE-MEASURED AGAIN 2026-09-15, AFTER THE MULTI-KEY ATTENTION KERNELS: 12
 * threads beat 10 by 4.0% on the in-process @8 wall (single-shot screen, drift
 * control 0.3%; ALL of it in the prefill phase, whose GEMM is compute-bound and
 * takes the P-cores' SMT siblings -- the decode tail did not move) and, with
 * the kernels and chunk 256, graded clause 2's llama half at 1.181x over five
 * pairs (docs/superpowers/gate-reports/2026-09-15-clause2-e2e-8-graded.md,
 * 2026-09-15-s2-phase-screen.txt). Cost: +15% CPU-seconds. N=1 keeps the
 * pool's 8 (12T read 9.5 vs 10.6 tok/s there in the 08-04 sweep). */
#define STOKE_DEFAULT_THREADS_CONCURRENT 12u

/* ---- sampling state ----------------------------------------------------
 *
 * One slot per LIVE sampled request, and the table GROWS. It used to be fixed
 * at max_seqs on the reasoning that "the scheduler admits at most max_seqs
 * sequences" -- which it does not: admission is by free KV blocks, and a
 * WAITING request is live too. Every sampled request past the table ran GREEDY
 * for its whole life, with no error (audit 2026-11-12, E-006; stoke serve lets
 * 48 connections hold one each). Slots are still reclaimed by the sweep, so
 * the table settles at the peak number of live sampled requests.
 *
 * ⚠ THE HISTORY IS INDEXED BY POSITION, NOT APPENDED. A preempted sequence
 * is REPLAYED, so an appending history would grow a second copy of the same
 * tokens and the repeat penalty a replay computed would differ from the one
 * the original did -- silently, since the stream stays fluent either way.
 * Writing each token to its own slot makes a replay idempotent. */
typedef struct {
    int          live;
    u64          req_id;
    SampleParams p;
    u32*         hist;    /* [max_ctx] token at each position, UNSET_TOKEN
                           * wherever nothing has been generated yet */
    u32          n_hist;  /* highest position written, + 1    */
} SampleSlot;

/* ⚠ NOT ZERO. The history is indexed by ABSOLUTE position, so everything below
 * a request's first generated position is never written -- and zero is a real
 * vocabulary id, so a zero-filled prefix would penalise token 0 on every
 * request that used a repeat penalty. This value is >= any n_vocab, which is
 * the condition sample.c already skips on. */
#define UNSET_TOKEN 0xFFFFFFFFu

/* What stoke_submit hands to the step thread. See sample_prologue: the slot
 * table itself is touched by ONE thread, and this queue is the only place the
 * two meet.
 *
 * ▶ THE PROMPT'S TAIL IS COPIED HERE, AT SUBMIT, and not read from prompt_ids
 * when the slot is claimed. The repeat penalty's window includes the prompt
 * (llama.cpp's server feeds every prompt token into its sampler; audit
 * 2026-11-12, E-007), and only its last SAMPLE_PENALTY_LAST_N ids can ever be
 * in a window. Reading the caller's buffer later would race a caller who
 * cancels, polls the finish and frees it before the next step claims the slot;
 * at submit the buffer is valid by the header's contract. */
typedef struct {
    u64          req_id;
    SampleParams p;
    u32          n_prompt;
    u32          tail_n; /* min(n_prompt, SAMPLE_PENALTY_LAST_N) */
    /* 1 = a GREEDY request: release any slot still held under this id and
     * claim none. Every accepted request posts an entry since ids became
     * reusable (E-002): a greedy request that reused the id of a just-finished
     * sampled one used to find that request's slot still live -- the sweep
     * asks sched_is_live(id), and the new request IS live -- and was sampled
     * with the old temperature, seed and history (2026-11-25 audit, G-03). */
    u32          greedy;
    u32          tail[SAMPLE_PENALTY_LAST_N];
} SamplePend;

struct stoke_engine {
    Tok*       tok;
    Model*     model;
    KvStore*   store;
    ServeHost* host;
    Sched*     sched;
    u32        max_ctx;
    u32        n_vocab;

    /* ▶▶ TOUCHED ONLY BY THE THREAD THAT CALLS stoke_step. That is what makes
     * the whole sampling path free of locks and free of races: stoke_submit is
     * documented SAFE from any thread, so it may NOT write these. */
    SampleSlot* slots;
    u32         n_slots;
    SampleScratch sample_scratch; /* [n_vocab] each, reused: no malloc per token */
    int         any_sampling;   /* the hook is installed only if a request
                                 * has ever asked for it, so a greedy-only
                                 * engine keeps serve_step's original path */

    /* ...and this is the crossing. Written by whichever thread submits, drained
     * by the step thread. One plain mutex, taken once per submit and once per
     * step -- never per token.
     *
     * ▶ IT GROWS, AND IT IS DOUBLE-BUFFERED. It was a fixed 256 entries and a
     * fuller queue DROPPED the params -- the request ran greedy (E-006). Now
     * stoke_submit grows `pend` under the lock (and refuses the submit if it
     * cannot), and the drain SWAPS `pend` with `pend_spare` under the lock,
     * then reads the batch it took with the lock released: submitters only
     * ever touch `pend`, the step thread only ever reads `pend_spare`. */
    pthread_mutex_t pend_mu;
    SamplePend*     pend;
    u32             n_pend, cap_pend;
    SamplePend*     pend_spare; /* step thread only, between swaps */
    u32             cap_spare;

    /* Bumped under pend_mu by every stoke_submit BEFORE it asks the scheduler,
     * so by the time a request can reach the sampler its bump is visible
     * (sched's mutex orders the two). The step thread records the value its
     * last drain took. A difference means a submit may have an entry to post:
     * stoke_sample_cb then drains first -- blocking on pend_mu until that
     * submit has posted -- instead of trusting a slot it finds by id (G-03).
     * One atomic load per sampled token; the lock only when one is due. */
    _Atomic u32     pend_gen;
    u32             pend_drained; /* step thread only */
};

/* ---- errors ------------------------------------------------------------
 *
 * The message buffer is common.h's `stoke_errmsg`, the same one fatal() writes
 * through when a trap is armed. Sharing it is the point: a trapped load
 * failure and an argument-validation failure are read by the caller in exactly
 * one place, so a binding never has to ask which kind it got. */
static stoke_status fail(stoke_status code, const char* msg) {
    snprintf(stoke_errmsg, sizeof stoke_errmsg, "%s", msg);
    return code;
}

const char* stoke_last_error(void) { return stoke_errmsg; }

int32_t stoke_abi_version(void) { return STOKE_ABI_VERSION; }

/* ---- open / close ------------------------------------------------------ */

/* Reads a possibly-older caller's opts struct. A caller compiled against a
 * future header may pass a LARGER struct (fields we ignore); one compiled
 * against an older header passes a SMALLER one, and every field past its `size`
 * must take the default rather than be read out of bounds. That is the entire
 * job of the `size` field and it is worth nothing unless it is checked here. */
static uint32_t opt_u32(const stoke_open_opts* o, size_t off, uint32_t dflt) {
    if (!o || o->size < off + sizeof(uint32_t)) return dflt;
    uint32_t v;
    memcpy(&v, (const char*)o + off, sizeof v);
    return v ? v : dflt;
}
static int32_t opt_i32(const stoke_open_opts* o, size_t off, int32_t dflt) {
    if (!o || o->size < off + sizeof(int32_t)) return dflt;
    int32_t v;
    memcpy(&v, (const char*)o + off, sizeof v);
    return v;
}

stoke_engine* stoke_open_abi(const char* gguf_path, const stoke_open_opts* opts,
                             int32_t caller_abi_version) {
    if (caller_abi_version != STOKE_ABI_VERSION) {
        snprintf(stoke_errmsg, sizeof stoke_errmsg,
                 "stoke_open: caller built against ABI %d, library is ABI %d",
                 (int)caller_abi_version, (int)STOKE_ABI_VERSION);
        return NULL;
    }
    if (!gguf_path || !gguf_path[0]) {
        snprintf(stoke_errmsg, sizeof stoke_errmsg,
                 "stoke_open: gguf_path must be a non-empty path");
        return NULL;
    }
    if (opts && opts->size < sizeof(size_t)) {
        snprintf(stoke_errmsg, sizeof stoke_errmsg,
                 "stoke_open: opts->size is %zu -- set it to "
                 "sizeof(stoke_open_opts)",
                 opts->size);
        return NULL;
    }

    /* ⚠ EVERY ONE OF THESE IS `volatile`. They are written between the setjmp
     * and a possible longjmp and read by the teardown afterwards; without
     * volatile their values there are indeterminate, and the compiler is
     * entitled to have kept them in registers the longjmp restored. The bug
     * that would produce -- a teardown freeing a stale pointer, only on the
     * error path -- is exactly the kind that ships. */
    GgufFile* volatile  gf    = NULL;
    Tok* volatile       tok   = NULL;
    Model* volatile     model = NULL;
    KvStore* volatile   store = NULL;
    ServeHost* volatile host  = NULL;
    Sched* volatile     sched     = NULL;
    stoke_engine* volatile e      = NULL;
    volatile int        pool_held = 0;

    StokeTrap trap;
    stoke_trap_push(&trap);
    if (STOKE_TRAP_ARMED(trap)) {
        uint32_t want_ctx  = opt_u32(opts, offsetof(stoke_open_opts, max_ctx), 0);
        uint32_t max_seqs  = opt_u32(opts, offsetof(stoke_open_opts, max_seqs),
                                     STOKE_DEFAULT_SEQS);
        uint32_t n_threads = opt_u32(opts, offsetof(stoke_open_opts, n_threads), 0);
        int32_t  kv_q8     = opt_i32(opts, offsetof(stoke_open_opts, kv_q8), 0);
        int32_t  dedup     = opt_i32(opts, offsetof(stoke_open_opts, dedup_prefix), 0);

        /* 0 = "the engine's default" (stoke.h), which depends on the shape the
         * engine is opened for: see STOKE_DEFAULT_THREADS_CONCURRENT. max_seqs
         * 0 means STOKE_DEFAULT_SEQS (8), i.e. concurrent. */
        if (n_threads == 0u && (max_seqs == 0u || max_seqs > 1u)) {
            u32 cpus = pool_cpu_count();
            n_threads = (cpus > 0u && cpus < STOKE_DEFAULT_THREADS_CONCURRENT)
                            ? cpus : STOKE_DEFAULT_THREADS_CONCURRENT;
        }

        /* Refused here, before the pool is touched, so the caller gets a
         * message that names its own field. The pool refuses it too, and is
         * careful to do so outside its lock (G-01, 2026-11-25 audit). */
        if (n_threads > POOL_MAX_THREADS) {
            fatal("stoke_open: n_threads %u exceeds the maximum of %u", n_threads,
                  POOL_MAX_THREADS);
        }

        /* Same order main.c uses for `bench --serve`, deliberately: this is a
         * second caller of a stack that is already gated, not a new one. */
        pool_acquire(n_threads);
        pool_held = 1;
        kernels_init();
        gf    = gguf_open(gguf_path);
        tok   = tok_from_gguf(gf);
        /* Transfer single GgufFile ownership into model_open_gguf so we only
         * map and pin the model once (audit E-023). */
        GgufFile* gf_pass = (GgufFile*)gf;
        gf    = NULL;
        model = model_open_gguf(gf_pass, gguf_path);

        u32 ctx = want_ctx ? want_ctx : model_max_ctx(model);
        if (ctx > model_max_ctx(model)) {
            fatal("stoke_open: max_ctx %u exceeds the engine's max_ctx %u", ctx,
                  model_max_ctx(model));
        }

        u32 ctx_blocks  = kv_blocks_for_ctx(ctx);
        u64 pool_blocks64 = (u64)max_seqs * (u64)ctx_blocks;
        if (pool_blocks64 > (u64)UINT32_MAX) {
            fatal("stoke_open: max_seqs (%u) * ctx_blocks (%u) overflows u32",
                  max_seqs, ctx_blocks);
        }
        u32 pool_blocks = (u32)pool_blocks64;
        /* Ensure even max_seqs=1 can clear SCHED_W_FLOOR for any valid prompt
         * up to ctx - max_tokens (audit E-003). */
        if (pool_blocks < ctx_blocks + SCHED_W_FLOOR) {
            pool_blocks = ctx_blocks + SCHED_W_FLOOR;
        }
        store = kv_store_open(model_n_layer(model),
                              pool_blocks,
                              model_n_head_kv(model), model_head_dim(model),
                              kv_q8 ? KV_Q8_0 : KV_F32);
        host  = serve_host_open(model);
        SchedHost sh = serve_host(host);
        sched = sched_open(store, ctx, &sh, dedup ? true : false);

        e = (stoke_engine*)xcalloc(1, sizeof(stoke_engine));
        e->tok = tok; e->model = model;
        e->store = store; e->host = host; e->sched = sched;
        e->max_ctx = ctx;
        e->n_vocab = model_n_vocab(model);

        /* One slot per admissible sequence, each with a position-indexed
         * history, plus ONE shared logits scratch -- the sampler is called from
         * the single scheduler thread, so one buffer is enough and a per-token
         * malloc is exactly what M2's op-spec forbids. Allocated at open rather
         * than on first use so the failure lands on the trapped open path. */
        e->n_slots = max_seqs ? max_seqs : STOKE_DEFAULT_SEQS;
        e->slots   = (SampleSlot*)xcalloc(e->n_slots, sizeof(SampleSlot));
        for (u32 i = 0; i < e->n_slots; i++) {
            e->slots[i].hist = (u32*)xcalloc(ctx, sizeof(u32));
        }
        e->sample_scratch.v   = (f32*)xcalloc(e->n_vocab, sizeof(f32));
        e->sample_scratch.idx = (u32*)xcalloc(e->n_vocab, sizeof(u32));
        if (pthread_mutex_init(&e->pend_mu, NULL) != 0) {
            fatal("stoke_open: pthread_mutex_init failed");
        }

#ifdef STOKE_MUT_WIDEN_SUBMIT_WINDOW
        fprintf(stderr, "stoke: MUTANT src/stoke.c -- STOKE_MUT_WIDEN_SUBMIT_WINDOW "
                        "(a spin between the sampling prologue and admission, so "
                        "a concurrent submit lands INSIDE a window that is "
                        "otherwise microseconds wide). NEVER use this binary for "
                        "anything but the mutation leg.\n");
#endif
        stoke_trap_pop(&trap);
        return (stoke_engine*)e;
    }

    /* Trapped. `stoke_errmsg` already holds fatal()'s message. Tear down in
     * reverse, skipping whatever was never built -- each handle is NULL until
     * its constructor returned, and every constructor here either returns a
     * valid pointer or fatal()s, so non-NULL means fully built. */
    if (sched) sched_close((Sched*)sched);
    if (host)  serve_host_close((ServeHost*)host);
    if (store) kv_store_close((KvStore*)store);
    if (model) model_close((Model*)model);
    if (tok)   tok_free((Tok*)tok);
    if (gf)    gguf_close((GgufFile*)gf);
    if (pool_held) pool_release();
    if (e) {
        if (e->slots) {
            for (u32 i = 0; i < e->n_slots; i++) free(e->slots[i].hist);
            free(e->slots);
        }
        free(e->sample_scratch.v);
        free(e->sample_scratch.idx);
        free((void*)e);
    }
    return NULL;
}

void stoke_close(stoke_engine* e) {
    if (!e) return;
    sched_close(e->sched);
    if (e->slots) {
        for (u32 i = 0; i < e->n_slots; i++) free(e->slots[i].hist);
        free(e->slots);
    }
    free(e->sample_scratch.v);
    free(e->sample_scratch.idx);
    free(e->pend);
    free(e->pend_spare);
    pthread_mutex_destroy(&e->pend_mu);
    serve_host_close(e->host);
    kv_store_close(e->store);
    model_close(e->model);
    tok_free(e->tok);
    pool_release();
    free(e);
}

/* ---- model facts ------------------------------------------------------- */

uint32_t stoke_n_vocab(const stoke_engine* e) {
    return e ? model_n_vocab(e->model) : 0u;
}
uint32_t stoke_max_ctx(const stoke_engine* e) { return e ? e->max_ctx : 0u; }
uint32_t stoke_eos_id(const stoke_engine* e) {
    return e ? tok_eos(e->tok) : 0u;
}

/* ---- requests ---------------------------------------------------------- */

/* The same job opt_u32 does for open opts, for the request's sampling tail: a
 * caller compiled against the older header passes a SMALLER struct, and every
 * field past its `size` must take its default instead of being read out of
 * bounds. That is what makes adding these fields a compatible change rather
 * than an ABI break. */
static f32 req_f32(const stoke_request* r, size_t off, f32 dflt) {
    if (r->size < off + sizeof(float)) return dflt;
    float v;
    memcpy(&v, (const char*)r + off, sizeof v);
    return (f32)v;
}
static u32 req_u32(const stoke_request* r, size_t off, u32 dflt) {
    if (r->size < off + sizeof(uint32_t)) return dflt;
    uint32_t v;
    memcpy(&v, (const char*)r + off, sizeof v);
    return v;
}
static u64 req_u64(const stoke_request* r, size_t off, u64 dflt) {
    if (r->size < off + sizeof(uint64_t)) return dflt;
    uint64_t v;
    memcpy(&v, (const char*)r + off, sizeof v);
    return v;
}

/* ---- the sampler, as serve.h's hook ------------------------------------ */

static SampleSlot* slot_for(stoke_engine* e, u64 req_id) {
    for (u32 i = 0; i < e->n_slots; i++) {
        if (e->slots[i].live && e->slots[i].req_id == req_id) return &e->slots[i];
    }
    return NULL;
}

/* Installed on the host only once some request has actually asked to sample --
 * see stoke_engine.any_sampling. A greedy-only engine therefore runs exactly
 * the serve_step path M5 measured, with not even the null check taken. */
/* Defined below, beside the prologue it is half of; declared here because the
 * callback calls it and the prologue installs the callback. */
static void sample_drain(stoke_engine* e);

static u32 stoke_sample_cb(void* ctx, u64 req_id, u32 pos, const f32* logits,
                           u32 n_vocab) {
    stoke_engine* e = (stoke_engine*)ctx;
    /* ⚠ A HIT IS NOT TRUSTED WHILE A SUBMIT IS OUTSTANDING (G-03, 2026-11-25).
     * A slot found by id may belong to the id's PREVIOUS request, if the id
     * was reused by a submit whose entry this thread has not drained yet --
     * and if that submit was greedy, there is no miss below to catch it. So
     * any submit since the last drain is drained first; pend_mu then waits for
     * a submit still between sched_submit and posting its entry. */
    if (atomic_load_explicit(&e->pend_gen, memory_order_acquire) != e->pend_drained) {
        sample_drain(e);
    }
    SampleSlot*   sl = slot_for(e, req_id);
    if (!sl) {
        /* ⚠⚠ THE MID-STEP SUBMIT, AND WHY THE DRAIN IS REPEATED HERE. A request
         * submitted after this step's prologue ran but before its admission is
         * admitted, prefilled and yields its FIRST token in this same step,
         * with its params still in the queue -- so this lookup misses and the
         * token would be the argmax. One token, greedily, in a stream whose
         * every later token samples exactly as asked, and nothing anywhere
         * reports it. Draining again HERE closes the window by construction:
         * whenever a token is about to be chosen for a request whose params are
         * waiting, they are installed first.
         *
         * ⚠ SAFE FROM THIS CONTEXT, and that is not incidental. The callback
         * runs on the thread inside stoke_step, which is the thread that owns
         * the slot table -- so writing it here breaks no invariant. It runs
         * with the scheduler's lock RELEASED (sched_step drops s->mu across the
         * forward pass), so taking pend_mu here cannot deadlock against it.
         *
         * ⚠ AND ONLY THE DRAIN, NEVER THE SWEEP: the sweep asks the scheduler
         * what is still live, and running it mid-step would reclaim slots from
         * sequences this very step is about to yield tokens for.
         *
         * The cost is one uncontended acquire on a MISS -- and a miss means a
         * request that is legitimately greedy, whose token costs a forward pass
         * either way. Demonstrated by tests/abi_firsttoken.c against
         * -DSTOKE_MUT_WIDEN_SUBMIT_WINDOW: 7 of 8 raced requests took the same
         * first token whatever their seed, which is what "the argmax" looks
         * like from outside. */
        sample_drain(e);
        sl = slot_for(e, req_id);
    }
    if (!sl) {
        /* Still nothing: the request never asked to sample, it finished between
         * the forward pass and here, or every slot was taken. Falling back
         * rather than failing is right -- a token is owed either way. */
        SampleParams none;
        memset(&none, 0, sizeof none);
        return sample_token(&none, pos, logits, n_vocab, NULL, 0, NULL);
    }
    u32 id = sample_token(&sl->p, pos, logits, n_vocab, sl->hist, sl->n_hist,
                          &e->sample_scratch);
    /* Recorded at ITS OWN position -- `pos` is the row whose logits chose it,
     * so it occupies pos + 1 -- and a replay of that position overwrites
     * rather than appends; see SampleSlot. (This was hist[pos] until the
     * penalty learned the prompt: one convention for prompt and generated
     * tokens, the same one model.c's CLI path uses, so the two stay
     * byte-identical for one seed.) */
    if (sl->hist && pos + 1u < e->max_ctx) {
        sl->hist[pos + 1u] = id;
        if (pos + 2u > sl->n_hist) sl->n_hist = pos + 2u;
    }
    return id;
}

static void slot_release(stoke_engine* e, u64 req_id) {
    SampleSlot* sl = slot_for(e, req_id);
    if (sl) { sl->live = 0; sl->n_hist = 0; }
}

/* Doubles the slot table and returns the first new (free) slot. Step thread
 * only. xrealloc/xcalloc fatal on exhaustion, as every other allocation on the
 * step path does (rows_ensure in sched.c). */
static SampleSlot* slots_grow(stoke_engine* e) {
    u32 old = e->n_slots;
    u32 want = old ? old * 2u : 8u;
    e->slots = (SampleSlot*)xrealloc(e->slots, (size_t)want * sizeof(SampleSlot));
    memset(e->slots + old, 0, (size_t)(want - old) * sizeof(SampleSlot));
    for (u32 i = old; i < want; i++) {
        e->slots[i].hist = (u32*)xcalloc(e->max_ctx, sizeof(u32));
    }
    e->n_slots = want;
    return &e->slots[old];
}

/* ---- the step prologue, and the whole concurrency argument --------------
 *
 * ▶▶▶ WHY THE SLOTS ARE NOT CLAIMED IN stoke_submit, WHICH IS WHERE THEY
 * OBVIOUSLY BELONG. stoke.h promises stoke_submit, stoke_poll and stoke_cancel
 * are safe from ANY thread while stoke_step runs on one. The sampler callback
 * runs INSIDE stoke_step. So a slot table written by submit and read by the
 * callback is a data race across that promise -- and so is installing the hook
 * on a host another thread is already stepping. Both would be invisible on x86
 * and both would be real.
 *
 * Guarding the table with a mutex would fix the first and not the second. So
 * instead the table belongs to the step thread outright: submit leaves params
 * in a small queue, and everything that touches a slot happens here.
 *
 * ⚠ THE ORDER OF THE TWO HALVES IS LOAD-BEARING. Sweeping BEFORE draining
 * means a request that finished last step has already returned its slot by the
 * time this step's new requests look for a free one; the other order makes a
 * burst of short requests run greedily for no reason, and it would look like a
 * capacity limit rather than like an ordering mistake.
 *
 * ⚠⚠ AND THE SWEEP ASKS THE SCHEDULER, NOT THE CALLER. Reclaiming on
 * stoke_poll would leak a slot for every request whose caller stopped polling,
 * cancelled, or simply walked away -- and would put a slot write back on an
 * any-thread function. sched_is_live answers for cancelled, retired, abandoned
 * and never-admitted alike. */
/* The prologue's SECOND half, on its own because the sampler callback calls it
 * too -- see stoke_sample_cb. Claims a slot for every request whose params are
 * waiting in the queue. Writes the slot table, so it may only ever run on the
 * thread inside stoke_step; that is true of both callers.
 *
 * ⚠ IT DOES NOT SWEEP. The sweep asks the scheduler which requests are still
 * live, and it belongs at a step BOUNDARY: running it from inside the step,
 * against sequences the step is part-way through, would reclaim slots from
 * requests that are about to yield a token. */
static void sample_drain(stoke_engine* e) {
    if (!e->slots) return;

    /* ⚠ THE EMPTY CHECK IS INSIDE THE LOCK, AND THE OBVIOUS OPTIMISATION IS A
     * DATA RACE. Reading e->n_pend here to skip the acquire is the classic
     * double-check: stoke_submit writes it under this mutex from what stoke.h
     * promises may be ANY thread, so an unsynchronised read of it is UB by the
     * C11 model -- benign on x86, invisible everywhere, and exactly the class
     * TSan exists to find (it cannot be run against this: TSan OOMs on anything
     * model-heavy on this box). The acquire it saves is one uncontended lock
     * against a step that runs a full forward pass, so the trade was never
     * real. Found 2026-08-30 while asking what A6 added to the M5 bars' path;
     * the rate half now measures the code with this in it. */
    /* The swap: the filled queue becomes this thread's to read, and the spare
     * (already drained last time) becomes the one submitters fill. Nothing is
     * copied and nothing is allocated under the lock. */
    SamplePend* batch;
    u32         n;
    pthread_mutex_lock(&e->pend_mu);
    /* Every bump so far happened under this mutex, so whatever it counted is
     * either in the batch taken below or was refused by the scheduler. */
    e->pend_drained = atomic_load_explicit(&e->pend_gen, memory_order_relaxed);
    n = e->n_pend;
    if (n) {
        batch         = e->pend;
        u32 cap       = e->cap_pend;
        e->pend       = e->pend_spare;
        e->cap_pend   = e->cap_spare;
        e->n_pend     = 0;
        e->pend_spare = batch;
        e->cap_spare  = cap;
    } else {
        batch = NULL;
    }
    pthread_mutex_unlock(&e->pend_mu);
    if (!n) return;

    for (u32 k = 0; k < n; k++) {
        /* An id submitted twice cannot be live twice -- the scheduler refuses
         * that -- but a REUSED id whose predecessor has retired can still hold
         * a slot the sweep has not reached. Take it back rather than claim a
         * second one, or the old request's history would be this one's. */
        slot_release(e, batch[k].req_id);
        /* A greedy request's entry exists only for the release above: it
         * claims nothing, and installs no sampler (G-03). */
        if (batch[k].greedy) continue;

        SampleSlot* sl = NULL;
        for (u32 i = 0; i < e->n_slots; i++) {
            if (!e->slots[i].live) { sl = &e->slots[i]; break; }
        }
        /* Every slot live: GROW rather than run this request greedily (E-006).
         * The step thread owns the table, so reallocating it here is safe --
         * no slot pointer is held across a drain (stoke_sample_cb looks its
         * slot up again after calling this). */
        if (!sl) sl = slots_grow(e);

        sl->live   = 1;
        sl->req_id = batch[k].req_id;
        sl->p      = batch[k].p;
        /* ⚠ CLEARED, NOT JUST COUNTED DOWN: the unwritten prefix below the
         * prompt's tail has to read as "no token" rather than as id 0 or as
         * the last occupant's tokens. (Since the window is filled from the
         * prompt below, no window can reach an unwritten position any more;
         * the clear is kept so the array never holds another request's ids.) */
        if (sl->hist) {
            memset(sl->hist, 0xFF, (size_t)e->max_ctx * sizeof(u32));
            /* hist[q] is the token AT position q; the prompt fills its own
             * positions, so the first draw already sees it (E-007). */
            u32 base = batch[k].n_prompt - batch[k].tail_n;
            for (u32 i = 0; i < batch[k].tail_n; i++) {
                sl->hist[base + i] = batch[k].tail[i];
            }
        }
        sl->n_hist = batch[k].n_prompt;

        /* ⚠ INSTALLED LAZILY, AND ONLY EVER ONCE -- and from the step thread,
         * which is the thread that reads it. An engine that is never asked to
         * sample runs serve_step's original argmax path, which is the path
         * every M5 number was measured through. */
        if (!e->any_sampling) {
            e->any_sampling = 1;
            serve_host_set_sampler(e->host, stoke_sample_cb, e);
        }
    }
}

/* The step's prologue: SWEEP, then drain. Both halves run at a step BOUNDARY,
 * on the thread inside stoke_step, and the order is load-bearing -- sweeping
 * first means a request that finished last step has already returned its slot
 * by the time this step's new requests look for a free one, so the table only
 * grows when that many sampled requests really are live at once. */
static void sample_prologue(stoke_engine* e) {
    if (!e->slots) return;

    for (u32 i = 0; i < e->n_slots; i++) {
        if (e->slots[i].live && !sched_is_live(e->sched, e->slots[i].req_id)) {
            slot_release(e, e->slots[i].req_id);
        }
    }

    sample_drain(e);
}

stoke_status stoke_submit(stoke_engine* e, const stoke_request* req) {
    if (!e || !req) return fail(STOKE_ERR_INVALID_ARG,
                                "stoke_submit: engine and request must be non-NULL");
    /* ⚠ A SMALLER STRUCT IS ACCEPTED, AND THAT IS THE POINT OF `size`. This
     * used to demand at least sizeof(stoke_request), which meant the moment the
     * sampling tail was added every caller compiled against the older header
     * started failing -- an ABI break dressed as a validation. What must be
     * rejected is a struct too small to hold the fields this function actually
     * requires; everything past that takes its default. */
    if (req->size < offsetof(stoke_request, eos_id) + sizeof(int64_t)) {
        return fail(STOKE_ERR_INVALID_ARG,
                    "stoke_submit: req->size is too small to contain the "
                    "required fields -- set it to sizeof(stoke_request)");
    }
    if (!req->prompt_ids || req->n_prompt == 0) {
        return fail(STOKE_ERR_INVALID_ARG,
                    "stoke_submit: prompt_ids must be non-NULL and n_prompt > 0");
    }
    if (req->max_tokens == 0) {
        return fail(STOKE_ERR_INVALID_ARG, "stoke_submit: max_tokens must be > 0");
    }
    /* Checked HERE as well as in sched_submit so the caller gets a distinct,
     * actionable code. sched_submit reports one boolean for several causes;
     * "your prompt does not fit" and "you reused a live id" are different bugs
     * with different fixes, and collapsing them into one code would make the
     * ABI worse than the internal call it wraps. */
    if ((u64)req->n_prompt + (u64)req->max_tokens > (u64)e->max_ctx) {
        return fail(STOKE_ERR_TOO_LONG,
                    "stoke_submit: n_prompt + max_tokens exceeds max_ctx");
    }

    /* The sampling tail, defaulted for a caller who predates it. */
    SampleParams sp;
    memset(&sp, 0, sizeof sp);
    sp.temperature    = req_f32(req, offsetof(stoke_request, temperature), 0.0f);
    sp.top_k          = req_u32(req, offsetof(stoke_request, top_k), 0u);
    sp.top_p          = req_f32(req, offsetof(stoke_request, top_p), 0.0f);
    sp.repeat_penalty = req_f32(req, offsetof(stoke_request, repeat_penalty), 1.0f);
    sp.seed           = req_u64(req, offsetof(stoke_request, seed), 0u);

    int wants_sampling = (sp.temperature > 0.0f) ||
                         (sp.repeat_penalty > 1.0f);

    SchedRequest sr;
    sr.id         = req->id;
    sr.prompt_ids = req->prompt_ids;
    sr.n_prompt   = req->n_prompt;
    sr.max_tokens = req->max_tokens;
    sr.eos_id     = req->eos_id;

    /* ▶ ROOM FOR THE PARAMS IS MADE BEFORE THE SCHEDULER SEES THE REQUEST, and
     * the lock is held across sched_submit, so a sampled request is queued only
     * if its params are -- it can never run without them (audit 2026-11-12,
     * E-006: a full 256-entry queue used to drop them and the request ran
     * greedy). Lock order is pend_mu, then the scheduler's; nothing takes them
     * the other way round, because the step thread drains pend_mu only while
     * the scheduler's lock is released.
     *
     * ▶ A GREEDY REQUEST TAKES THE SAME PATH and posts a RELEASE entry (G-03,
     * 2026-11-25): since E-002 an id can be reused, and a greedy request has
     * to take back a slot its id's previous, sampled holder may still hold.
     * If the queue cannot grow, a greedy request is still submitted, without
     * its entry -- it never needed params, and refusing it here would be a new
     * way for a greedy submit to fail. */
    pthread_mutex_lock(&e->pend_mu);
    int room = 1;
    if (e->n_pend == e->cap_pend) {
        u32         want  = e->cap_pend ? e->cap_pend * 2u : 16u;
        SamplePend* grown = (SamplePend*)realloc(e->pend,
                                                 (size_t)want * sizeof(SamplePend));
        if (!grown) {
            if (wants_sampling) {
                pthread_mutex_unlock(&e->pend_mu);
                return fail(STOKE_ERR_OUT_OF_MEMORY,
                            "stoke_submit: out of memory queueing the sampling "
                            "parameters");
            }
            room = 0;
        } else {
            e->pend     = grown;
            e->cap_pend = want;
        }
    }
    /* Before the scheduler can see the request -- see pend_gen. */
    atomic_fetch_add_explicit(&e->pend_gen, 1u, memory_order_release);

    SchedSubmitStatus sres = sched_submit_ex(e->sched, &sr);
    bool accepted = (sres == SCHED_SUBMIT_OK);

    /* ▶ QUEUED ONLY AFTER THE SCHEDULER ACCEPTED IT, so a rejected submit
     * leaves nothing behind to be matched by a later request that happens to
     * reuse the id. The slot itself is claimed by the step thread -- see
     * sample_prologue for why this function must not touch the table. */
    if (accepted && room) {
        SamplePend* pd = &e->pend[e->n_pend];
        pd->req_id = req->id;
        pd->greedy = wants_sampling ? 0u : 1u;
        if (wants_sampling) {
            pd->p        = sp;
            pd->n_prompt = req->n_prompt;
            pd->tail_n   = req->n_prompt < SAMPLE_PENALTY_LAST_N
                               ? req->n_prompt : SAMPLE_PENALTY_LAST_N;
            memcpy(pd->tail, req->prompt_ids + (req->n_prompt - pd->tail_n),
                   (size_t)pd->tail_n * sizeof(u32));
        } else {
            memset(&pd->p, 0, sizeof pd->p);
            pd->n_prompt = 0;
            pd->tail_n   = 0;
        }
        e->n_pend++;
    }
    pthread_mutex_unlock(&e->pend_mu);
    if (!accepted) {
        if (sres == SCHED_SUBMIT_TOO_LONG) {
            return fail(STOKE_ERR_TOO_LONG,
                        "stoke_submit: request exceeds the KV pool capacity");
        }
        if (sres == SCHED_SUBMIT_INVALID) {
            return fail(STOKE_ERR_INVALID_ARG,
                        "stoke_submit: invalid request parameters");
        }
        if (sres == SCHED_SUBMIT_OOM) {
            return fail(STOKE_ERR_OUT_OF_MEMORY,
                        "stoke_submit: out of memory allocating request state");
        }
        return fail(STOKE_ERR_DUPLICATE_ID,
                    "stoke_submit: an id already live was submitted again");
    }
    return STOKE_OK;
}

stoke_status stoke_step(stoke_engine* e, uint32_t* out_rows) {
    if (!e) return fail(STOKE_ERR_INVALID_ARG, "stoke_step: engine is NULL");
    static _Thread_local int step_qos_done = 0;
    if (!step_qos_done) {
        pool_prefer_performance_here();
        step_qos_done = 1;
    }
    sample_prologue(e);
#ifdef STOKE_MUT_WIDEN_SUBMIT_WINDOW
    /* MUTANT: the window this widens is REAL and is documented on stoke_submit
     * -- a request submitted after the prologue but before admission is
     * admitted, prefilled and yields its FIRST token in this same step with its
     * sampling params still in the queue. In a shipping build that window is
     * the few hundred nanoseconds between these two lines, which no test can
     * hit on purpose. Twenty milliseconds of it is hittable, and the width is
     * the only difference between this binary and the defect it demonstrates. */
    { double t0 = now_ms(); while (now_ms() - t0 < 20.0) { } }
#endif
    /* ▶ A STEP THAT CANNOT GET ITS MEMORY RUNS NOTHING AND SAYS SO (audit
     * 2026-11-12, E-031 item 1). Its buffers grow on first use -- the batch
     * width belongs to how many requests fit the pool, which nothing knows at
     * open -- and the first long prompt asks for most of them at once. They
     * were grown with xrealloc, and no trap is armed here, so a refusal ended
     * the host process. They are now all grown before anything is computed,
     * and a refusal leaves every request where it was. */
    bool oom  = false;
    u32  rows = sched_step_try(e->sched, &oom);
    if (out_rows) *out_rows = rows;
    if (oom) {
        return fail(STOKE_ERR_OUT_OF_MEMORY,
                    "stoke_step: out of memory growing this step's buffers -- "
                    "nothing ran and every request is where it was; step "
                    "again, or cancel requests to give memory back");
    }
    return STOKE_OK;
}

int32_t stoke_poll(stoke_engine* e, uint64_t id, uint32_t* out, int32_t cap,
                   int32_t* finish) {
    if (!e || !out) return fail(STOKE_ERR_INVALID_ARG,
                                "stoke_poll: engine and out must be non-NULL");
    if (cap <= 0) return fail(STOKE_ERR_INVALID_ARG, "stoke_poll: cap must be > 0");
    SchedFinish f = SCHED_FINISH_NONE;
    u32 n = sched_poll(e->sched, id, out, (u32)cap, &f);
    if (finish) *finish = (int32_t)f;
    /* ⚠ AN ID THIS SCHEDULER HAS NEVER SEEN IS AN ERROR, NOT SILENCE. Until the
     * A7 freeze review this returned 0/NONE for it -- byte for byte what a live
     * request that has not produced yet looks like -- so the documented loop
     * ("poll until finish != NONE") never ended for a caller who ignored a
     * failed stoke_submit or mistyped an id. stoke_cancel had always reported
     * it; poll had not.
     *
     * Asked ONLY when nothing was drained and nothing finished, so the hot path
     * pays nothing, and asked of sched_known rather than sched_is_live: a
     * RETIRED request is still pollable and must keep reporting its finish
     * reason, and a request between submit and the next step must keep
     * reporting 0/NONE. */
    if (n == 0 && f == SCHED_FINISH_NONE && !sched_known(e->sched, id)) {
        return fail(STOKE_ERR_UNKNOWN_ID, "stoke_poll: no request with that id");
    }
    return (int32_t)n;
}

stoke_status stoke_cancel(stoke_engine* e, uint64_t id) {
    if (!e) return fail(STOKE_ERR_INVALID_ARG, "stoke_cancel: engine is NULL");
    if (!sched_cancel(e->sched, id)) {
        return fail(STOKE_ERR_UNKNOWN_ID, "stoke_cancel: no live request with that id");
    }
    return STOKE_OK;
}

/* ---- text -------------------------------------------------------------- */

/* ▶ Audit 2026-11-12, E-018: both of these used to END THE HOST PROCESS on
 * ordinary misuse. tok_encode/tok_decode called fatal() the moment `cap` ran
 * out (and tok_decode on an out-of-range id), and no trap is armed outside
 * stoke_open, so fatal() was exit(1) -- while stoke.h promised a count that may
 * exceed cap and an enumerated error for misuse. The layer below now counts
 * past `cap` without writing; this one turns a caller's bad id and bad length
 * into STOKE_ERR_INVALID_ARG, and a NULL buffer with cap 0 into a size query. */
int32_t stoke_tokenize(const stoke_engine* e, const char* text, int64_t len,
                       int32_t add_special, uint32_t* out, int32_t cap) {
    if (!e || !text) {
        return fail(STOKE_ERR_INVALID_ARG,
                    "stoke_tokenize: engine and text must be non-NULL");
    }
    if (cap < 0) return fail(STOKE_ERR_INVALID_ARG, "stoke_tokenize: cap must be >= 0");
    if (cap > 0 && !out) {
        return fail(STOKE_ERR_INVALID_ARG,
                    "stoke_tokenize: out must be non-NULL when cap > 0 (pass "
                    "NULL with cap 0 to ask for the count)");
    }
    if (len < -1) {
        return fail(STOKE_ERR_INVALID_ARG,
                    "stoke_tokenize: len must be a byte count, or -1 for a "
                    "NUL-terminated string");
    }
    u64 n = (len == -1) ? (u64)strlen(text) : (u64)len;
    /* tok.h's bound: at most 3 ids per byte, plus BOS. Past this the count
     * could not be returned as an int32_t, and a truncated count would read
     * as "it fit". */
    if (n > ((u64)INT32_MAX - 1u) / 3u) {
        return fail(STOKE_ERR_TOO_LONG,
                    "stoke_tokenize: text is too long -- its id count could "
                    "exceed INT32_MAX");
    }
    return (int32_t)tok_encode(e->tok, text, n, out, (u32)cap,
                               add_special ? true : false);
}

int32_t stoke_detokenize(const stoke_engine* e, uint32_t id, char* buf,
                         int32_t cap) {
    if (!e) return fail(STOKE_ERR_INVALID_ARG, "stoke_detokenize: engine is NULL");
    if (cap < 0) return fail(STOKE_ERR_INVALID_ARG, "stoke_detokenize: cap must be >= 0");
    if (cap > 0 && !buf) {
        return fail(STOKE_ERR_INVALID_ARG,
                    "stoke_detokenize: buf must be non-NULL when cap > 0 (pass "
                    "NULL with cap 0 to ask for the count)");
    }
    if (id >= tok_vocab_size(e->tok)) {
        return fail(STOKE_ERR_INVALID_ARG,
                    "stoke_detokenize: id is outside the vocabulary");
    }
    return (int32_t)tok_decode(e->tok, id, buf, (u32)cap);
}

/* ---- chat ---------------------------------------------------------------
 *
 * ▶▶ THE WHOLE DESIGN OF THIS SECTION IS "NEVER REACH tok_apply_chatml's
 * fatal()". That function answers three questions by exiting the process: the
 * model has no ChatML specials, the cap is too small, and a length overflows.
 * Every one of those is correct for a CLI and is a REMOTE PROCESS KILL behind
 * an HTTP endpoint -- the second one is reachable by any client willing to send
 * a long enough prompt.
 *
 * ⚠ AND TRAPPING IT IS NOT THE ANSWER, WHICH IS WHY IT IS NOT USED HERE.
 * tok_apply_chatml xmalloc()s a scratch buffer per message and frees it at the
 * end of the loop body; a longjmp out of the encode would skip that free. The
 * M6 trap would have turned a process kill into a MEMORY LEAK PER FAILED
 * REQUEST, which is quieter and worse. So each condition is excluded BEFORE
 * the call instead: the specials are checked through tok_has_chatml, and the
 * cap is checked against a bound that provably covers the encoder's own
 * worst case.
 */

/* The encoder's stated worst case is 3 ids per byte of `{role}\n{content}`.
 * Around that, per message: the <|im_start|> and <|im_end|> ids, and the "\n"
 * separator which is itself encoded and so may cost up to 3. That is 5, and
 * this allows 8. The fixed tail is one id plus an encode of "assistant\n" (10
 * bytes, so up to 30) = 31, and this allows 64.
 *
 * ⚠ The slack is deliberate and was NOT free to get wrong: an earlier version
 * of this allowed +4 per message, which is one short of the 5 actually needed,
 * and the shortfall would have surfaced as a fatal() on one particular input
 * rather than as a refusal. */
int64_t stoke_chat_template_bound(const stoke_chat_message* msgs, int32_t n) {
    if (!msgs || n <= 0) {
        return fail(STOKE_ERR_INVALID_ARG,
                    "stoke_chat_template_bound: msgs must be non-NULL and n > 0");
    }
    /* 512, not 64: the Llama-3 header template prepends a FIXED system block
     * ("Cutting Knowledge Date: ... / Today Date: ...") that ChatML has no
     * equivalent of, plus BOS and a generation-prompt header. A bound that did
     * not cover it would refuse a legitimate request with TOO_LONG -- safe
     * direction, still wrong. This is an UPPER bound, so raising it only ever
     * makes callers allocate more. */
    u64 total = 512;
    for (int32_t i = 0; i < n; i++) {
        if (!msgs[i].role || !msgs[i].content) {
            return fail(STOKE_ERR_INVALID_ARG,
                        "stoke_chat_template_bound: a message has a NULL role "
                        "or content");
        }
        u64 per = (u64)msgs[i].role_len + 1u + (u64)msgs[i].content_len;
        if (per > (UINT64_MAX - 8u) / 3u) {
            return fail(STOKE_ERR_TOO_LONG, "stoke_chat_template_bound: overflow");
        }
        per = per * 3u + 8u;
        if (total > UINT64_MAX - per) {
            return fail(STOKE_ERR_TOO_LONG, "stoke_chat_template_bound: overflow");
        }
        total += per;
    }
    if (total > (u64)INT32_MAX) {
        return fail(STOKE_ERR_TOO_LONG,
                    "stoke_chat_template_bound: bound exceeds INT32_MAX");
    }
    return (int64_t)total;
}

int32_t stoke_apply_chat_template(const stoke_engine* e,
                                  const stoke_chat_message* msgs, int32_t n,
                                  uint32_t* out, int32_t cap) {
    if (!e || !msgs || n <= 0 || !out || cap <= 0) {
        return fail(STOKE_ERR_INVALID_ARG,
                    "stoke_apply_chat_template: engine, msgs and out must be "
                    "non-NULL with n > 0 and cap > 0");
    }
    if (!tok_has_chatml(e->tok) && !tok_has_llama3_header(e->tok)) {
        return fail(STOKE_ERR_NO_TEMPLATE,
                    "stoke_apply_chat_template: this model's vocab has no "
                    "ChatML ('<|im_start|>'/'<|im_end|>') or Llama-3 "
                    "('<|start_header_id|>') specials");
    }

    int64_t bound = stoke_chat_template_bound(msgs, n);
    if (bound < 0) return (int32_t)bound;
    if ((int64_t)cap < bound) {
        return fail(STOKE_ERR_TOO_LONG,
                    "stoke_apply_chat_template: cap is below "
                    "stoke_chat_template_bound() for these messages");
    }

    /* Converted field by field rather than cast. The two structs happen to have
     * identical layout wherever size_t is 64 bits, and would silently stop
     * having it where it is not -- a cast here would work on this box and
     * misread every length on another. */
    StokeMsg* m = (StokeMsg*)xmalloc((size_t)n * sizeof(StokeMsg));
    for (int32_t i = 0; i < n; i++) {
        m[i].role        = msgs[i].role;
        m[i].role_len    = (u64)msgs[i].role_len;
        m[i].content     = msgs[i].content;
        m[i].content_len = (u64)msgs[i].content_len;
    }

    /* No fatal() is reachable from here -- see the section note. That is what
     * makes this allocation safe to hold across the call. */
    /* CHATML FIRST, AND THE ORDER IS NOT ARBITRARY. The two formats are
     * distinguished by which specials the vocab HAS, and no model on this box
     * has both -- Qwen3 has <|im_start|>/<|im_end|> and no header ids;
     * Llama-3.2 has the header ids and neither im_ token (checked against both
     * files, not assumed). A model carrying both would be ambiguous, and this
     * resolves that case by precedence rather than by picking silently: ChatML
     * wins because it is the one every banked artifact in this project was
     * produced with. */
    u32 got = tok_has_chatml(e->tok)
        ? tok_apply_chatml(e->tok, m, (u32)n, out, (u32)cap)
        : tok_apply_llama3(e->tok, m, (u32)n, out, (u32)cap, /*date=*/NULL);
    free(m);
    return (int32_t)got;
}

int32_t stoke_has_chat_template(const stoke_engine* e) {
    return (e && (tok_has_chatml(e->tok) || tok_has_llama3_header(e->tok))) ? 1 : 0;
}
