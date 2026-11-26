/* src/sched.c -- M5 continuous batching: the scheduler.
 *
 * Contract and design authority: sched.h, the forward note's section M5
 * (LOCKED), and the S0 architecture note. This file implements them and
 * decides nothing they already decided.
 *
 * ▶▶ THE INVARIANT THAT SHAPES EVERY FUNCTION HERE: a position must be BACKED
 * before the batch carrying it reaches host->step. kv_reserve is the only
 * survivable refusal in the KV layer -- every accessor below it fatals on an
 * unbackable position, because for every caller except this one that IS a bug.
 * So preemption is decided at BATCH-BUILD time, never during a forward: by the
 * time a forward writes K/V the step is already running and there is nothing
 * left to decide. Reservation memo: superpowers/memos/
 * 2026-08-19-m5-admission-reservation-DECISION-OPUS.md.
 */
#include "common.h"

#include "sched.h"

#include "blockpool.h" /* bp_capacity, for the admissibility check at submit */

#include <pthread.h>
#include <stdlib.h> /* getenv, strtol -- STOKE_SCHED_CHUNK */
#include <stdatomic.h>
#include <string.h>

/* ---- one request ------------------------------------------------------
 *
 * ▶ POSITION BOOKKEEPING, STATED ONCE BECAUSE EVERYTHING ELSE READS IT.
 *   n_done  = positions COMPUTED and backed, i.e. the position the next
 *             forward row will occupy.
 *   n_gen   = ids generated so far, recorded in `gen`.
 *   target  = positions that must exist before this request may decode.
 *
 * The identity `n_done == n_prompt + n_gen - 1` holds for any RUNNING request:
 * prefill computes 0..n_prompt-1 and its last row yields id 0, so n_done is
 * n_prompt with n_gen 1; each decode adds one of each.
 *
 * ▶ PREFIX ADOPTION AMENDS THE DERIVATION AND NOT THE IDENTITY. With dedup on,
 * n_done starts at the number of positions found RESIDENT rather than at 0, so
 * prefill computes [adopted, n_prompt) and the positions below `adopted` are
 * shared rather than computed. n_done still reaches n_prompt at the end of the
 * prefill, so everything downstream reads the same. Worth stating because
 * "n_done counts positions this request computed" was true until 2026-08-25 and
 * is now false; what it counts is positions BACKED AND VALID, which is what
 * every use of it actually needs.
 *
 * ▶ AND THE ONE FORMULA THAT MAKES REPLAY FREE. The token at position p is
 * prompt_ids[p] while p < n_prompt and gen[p - n_prompt] after -- so a
 * re-prefill after preemption feeds exactly the recorded ids without a second
 * code path, and "replay, never re-sample" becomes a property of tok_at rather
 * than a rule someone has to remember. */
typedef struct Req Req;
struct Req {
    SchedRequest spec;
    SchedState   state;
    SchedFinish  finish;
    Kv*          kv;
    u32          n_done;
    u32          n_gen;
    u32          target; /* positions to recompute before decoding again */
    u32*         gen;    /* [spec.max_tokens] recorded ids -- REPLAYED     */
    bool         cancel;
    u64          arrival; /* FCFS order, and the youngest-victim key       */

    /* Per-request output ring. Sized to max_tokens (rounded to a power of two)
     * so it CANNOT overflow: a consumer that never polls costs memory, not
     * correctness, and the "what if full" branch stops existing. Head/tail are
     * atomic because M6's server consumes from another thread; at M5 there is
     * one thread and this costs nothing to have already got right. */
    u32*                 ring;
    u32                  ring_mask;
    _Atomic unsigned int ring_head; /* producer: scheduler */
    _Atomic unsigned int ring_tail; /* consumer: sched_poll */

    Req* next; /* intrusive: waiting list, running list, or the all-list */
    Req* all_next;
};

#define SCHED_TOMBSTONE_CAP  1024u
#define SCHED_TOMBSTONE_HASH 2048u /* 2x cap, open-addressed i16 index */

typedef struct {
    u64         id;
    SchedFinish finish;
    bool        valid;
} Tombstone;

struct Sched {
    KvStore*  store;
    u32       max_ctx;
    SchedHost host;

    Req* waiting_head; /* FIFO; a preempted request is pushed to the FRONT */
    Req* waiting_tail;
    Req* running_head; /* arrival order, oldest first                      */
    Req* prefilling;   /* at most ONE (S1)                                 */

    /* Live + unpolled-finished requests, indexed by id in an open hash table
     * (replaces the linear s->all list -- audit E-001). */
    Req** buckets;
    u32   n_buckets;
    u32   n_reqs;

    /* Bounded tombstone ring + O(1) index so finished-and-drained requests
     * keep reporting their finish reason without leaking Req/gen/ring. */
    Tombstone tomb_ring[SCHED_TOMBSTONE_CAP];
    i16       tomb_hash[SCHED_TOMBSTONE_HASH];
    u32       tomb_head;
    u32       tomb_deleted;

    u64 next_arrival;
    u32  chunk;   /* SCHED_CHUNK_TOKENS, or STOKE_SCHED_CHUNK */
    u64  last_preempted;
    bool ever_preempted;
    bool dedup;   /* prefix adoption at admission -- see sched.h */

    /* The submit queue: the ONE place a foreign thread touches this object.
     * Plain mutex, per the forward note's instruction not to get clever --
     * arrivals are rare relative to steps and TSan must stay quiet. */
    pthread_mutex_t mu;
    Req*            submitted; /* singly linked, newest first */

    /* Scratch for one step's rows, grown on demand and never shrunk. The step
     * loop must not allocate: it runs thousands of times a second in the sim
     * and once per token in production. */
    Kv** row_kv;
    u32* row_tok;
    u32* row_pos;
    u64* row_req;
    u32* row_out;
    u32  row_cap;

    SchedStats st;
};

/* ---- small helpers ----------------------------------------------------- */

static u32 blocks_for_tokens(u32 tokens) { return kv_blocks_for_ctx(tokens); }

static u32 tok_at(const Req* r, u32 pos) {
    if (pos < r->spec.n_prompt) return r->spec.prompt_ids[pos];
    return r->gen[pos - r->spec.n_prompt];
}

static u32 pow2_at_least(u32 n) {
    u32 p = 1;
    while (p < n) p <<= 1;
    return p;
}

/* Grows the five row arrays to `n`. False if any could not grow: every array
 * that DID is kept (it is only larger), and row_cap -- the size all five are
 * known to have -- moves only once all five have it (E-031 item 1). */
static bool rows_ensure(Sched* s, u32 n) {
    if (n <= s->row_cap) return true;
    Kv** kv = (Kv**)realloc(s->row_kv, (size_t)n * sizeof(Kv*));
    if (!kv) return false;
    s->row_kv = kv;
    u32* tok = (u32*)realloc(s->row_tok, (size_t)n * sizeof(u32));
    if (!tok) return false;
    s->row_tok = tok;
    u32* pos = (u32*)realloc(s->row_pos, (size_t)n * sizeof(u32));
    if (!pos) return false;
    s->row_pos = pos;
    u64* req = (u64*)realloc(s->row_req, (size_t)n * sizeof(u64));
    if (!req) return false;
    s->row_req = req;
    u32* out = (u32*)realloc(s->row_out, (size_t)n * sizeof(u32));
    if (!out) return false;
    s->row_out = out;
    s->row_cap = n;
    return true;
}

static void emit(Req* r, u32 id) {
    unsigned int h = atomic_load_explicit(&r->ring_head, memory_order_relaxed);
    r->ring[h & r->ring_mask] = id;
    atomic_store_explicit(&r->ring_head, h + 1u, memory_order_release);
}

static u32 hash_id(u64 id) {
    id ^= id >> 33;
    id *= 0xff51afd7ed558ccdull;
    id ^= id >> 33;
    return (u32)id;
}

static void table_rehash(Sched* s, u32 new_cap) {
    Req** nb = (Req**)xcalloc(new_cap, sizeof(Req*));
    u32   mask = new_cap - 1u;
    for (u32 i = 0; i < s->n_buckets; i++) {
        Req* r = s->buckets[i];
        while (r) {
            Req* nxt = r->all_next;
            u32  idx = hash_id(r->spec.id) & mask;
            r->all_next = nb[idx];
            nb[idx] = r;
            r = nxt;
        }
    }
    free(s->buckets);
    s->buckets = nb;
    s->n_buckets = new_cap;
}

static void table_insert(Sched* s, Req* r) {
    if ((s->n_reqs + 1u) * 2u > s->n_buckets) {
        table_rehash(s, s->n_buckets ? s->n_buckets * 2u : 64u);
    }
    u32 idx = hash_id(r->spec.id) & (s->n_buckets - 1u);
    r->all_next = s->buckets[idx];
    s->buckets[idx] = r;
    s->n_reqs++;
}

static void table_remove(Sched* s, Req* r) {
    if (!s->n_buckets) return;
    u32   idx = hash_id(r->spec.id) & (s->n_buckets - 1u);
    Req** pp = &s->buckets[idx];
    while (*pp && *pp != r) pp = &(*pp)->all_next;
    if (*pp) {
        *pp = r->all_next;
        r->all_next = NULL;
        s->n_reqs--;
    }
}

static Req* find(Sched* s, u64 id) {
    if (!s->n_buckets) return NULL;
    u32 idx = hash_id(id) & (s->n_buckets - 1u);
    for (Req* r = s->buckets[idx]; r; r = r->all_next)
        if (r->spec.id == id) return r;
    return NULL;
}

static void tomb_rebuild(Sched* s) {
    for (u32 i = 0; i < SCHED_TOMBSTONE_HASH; i++) s->tomb_hash[i] = -1;
    s->tomb_deleted = 0;
    u32 mask = SCHED_TOMBSTONE_HASH - 1u;
    for (u32 i = 0; i < SCHED_TOMBSTONE_CAP; i++) {
        if (!s->tomb_ring[i].valid) continue;
        u32 slot = hash_id(s->tomb_ring[i].id) & mask;
        while (s->tomb_hash[slot] >= 0) slot = (slot + 1u) & mask;
        s->tomb_hash[slot] = (i16)i;
    }
}

static Tombstone* tomb_find(Sched* s, u64 id) {
    u32 mask = SCHED_TOMBSTONE_HASH - 1u;
    u32 slot = hash_id(id) & mask;
    for (u32 n = 0; n < SCHED_TOMBSTONE_HASH; n++) {
        i16 idx = s->tomb_hash[slot];
        if (idx == -1) return NULL;
        if (idx >= 0 && s->tomb_ring[idx].valid && s->tomb_ring[idx].id == id)
            return &s->tomb_ring[idx];
        slot = (slot + 1u) & mask;
    }
    return NULL;
}

static void tomb_remove(Sched* s, u64 id) {
    u32 mask = SCHED_TOMBSTONE_HASH - 1u;
    u32 slot = hash_id(id) & mask;
    for (u32 n = 0; n < SCHED_TOMBSTONE_HASH; n++) {
        i16 idx = s->tomb_hash[slot];
        if (idx == -1) return;
        if (idx >= 0 && s->tomb_ring[idx].valid && s->tomb_ring[idx].id == id) {
            s->tomb_ring[idx].valid = false;
            s->tomb_hash[slot] = -2;
            s->tomb_deleted++;
            if (s->tomb_deleted > SCHED_TOMBSTONE_CAP / 2u) tomb_rebuild(s);
            return;
        }
        slot = (slot + 1u) & mask;
    }
}

static void tomb_add(Sched* s, u64 id, SchedFinish finish) {
    tomb_remove(s, id);
    u32 slot_idx = s->tomb_head;
    if (s->tomb_ring[slot_idx].valid) {
        tomb_remove(s, s->tomb_ring[slot_idx].id);
    }
    s->tomb_ring[slot_idx].id = id;
    s->tomb_ring[slot_idx].finish = finish;
    s->tomb_ring[slot_idx].valid = true;
    s->tomb_head = (slot_idx + 1u) & (SCHED_TOMBSTONE_CAP - 1u);

    u32 mask = SCHED_TOMBSTONE_HASH - 1u;
    u32 h = hash_id(id) & mask;
    while (s->tomb_hash[h] >= 0) h = (h + 1u) & mask;
    if (s->tomb_hash[h] == -2 && s->tomb_deleted > 0) s->tomb_deleted--;
    s->tomb_hash[h] = (i16)slot_idx;
}

/* ---- list surgery ------------------------------------------------------
 * Explicit and unshared on purpose. A generic list would hide which of the
 * three memberships a request is in, and "in two lists at once" is the failure
 * this scheduler could have that no output would show. */

static void waiting_push_back(Sched* s, Req* r) {
    r->next = NULL;
    if (s->waiting_tail) s->waiting_tail->next = r;
    else s->waiting_head = r;
    s->waiting_tail = r;
    r->state = SCHED_WAITING;
}

static void waiting_push_front(Sched* s, Req* r) {
    r->next = s->waiting_head;
    s->waiting_head = r;
    if (!s->waiting_tail) s->waiting_tail = r;
    r->state = SCHED_WAITING;
}

static Req* waiting_pop_front(Sched* s) {
    Req* r = s->waiting_head;
    if (!r) return NULL;
    s->waiting_head = r->next;
    if (!s->waiting_head) s->waiting_tail = NULL;
    r->next = NULL;
    return r;
}

/* RUNNING is kept in arrival order, oldest at the head -- so "youngest" is the
 * tail and "oldest" is the head, and both of S3/S4's questions are answered by
 * a pointer instead of a scan. Insert by arrival so a preempted older request
 * that readmits after a younger one still sits ahead of it (audit E-005). */
static void running_push(Sched* s, Req* r) {
    r->state = SCHED_RUNNING;
    Req** pp = &s->running_head;
    while (*pp && (*pp)->arrival < r->arrival) pp = &(*pp)->next;
    r->next = *pp;
    *pp = r;
}

static void running_remove(Sched* s, Req* r) {
    Req** pp = &s->running_head;
    while (*pp && *pp != r) pp = &(*pp)->next;
    if (*pp) *pp = r->next;
    r->next = NULL;
}

static u32 running_count(const Sched* s) {
    u32 n = 0;
    for (const Req* r = s->running_head; r; r = r->next) n++;
    return n;
}

/* ---- lifecycle --------------------------------------------------------- */

Sched* sched_open(KvStore* store, u32 max_ctx, const SchedHost* host,
                  bool dedup_prefix) {
    if (!store) fatal("sched: sched_open -- store must be non-NULL");
    if (max_ctx == 0) fatal("sched: sched_open -- max_ctx must be > 0");
    if (!host || !host->step || !host->now_ms) {
        fatal("sched: sched_open -- host must supply both step and now_ms; a "
              "scheduler with no way to step is a caller error");
    }
#ifdef STOKE_MUT_PREEMPT
    /* A MUTANT ANNOUNCES ITSELF. The whole point of this build is to be WRONG,
     * so the one thing it must never do is look like the shipping binary in a
     * log somebody reads later. */
    fprintf(stderr, "!! STOKE_MUT_PREEMPT BUILD -- preempt replay is "
                    "DELIBERATELY off by one. Never ship this binary.\n");
#endif
#ifdef STOKE_MUT_ADOPT_KV
    fprintf(stderr, "!! STOKE_MUT_ADOPT_KV BUILD -- the adopted prefix's K/V is "
                    "DELIBERATELY zeroed. Never ship this binary.\n");
#endif
    Sched* s = (Sched*)xcalloc(1, sizeof(Sched));
    /* STOKE_SCHED_CHUNK overrides the locked 128, for MEASURING the co-run
     * tradeoff rather than for shipping a different value. A chunk amortises
     * the weight stream across its rows (throughput) and makes the step it
     * rides in longer (ITL) -- gate item [2] wants it large and gate item [3]
     * wants it small, and the forward note's attribution ladder says to try 64
     * if the co-run blows the ITL budget. An env var and not a rebuild, so both
     * arms come from ONE binary in ONE sitting, exactly as every other A/B on
     * this box has to.
     *
     * S-ALIGN still binds: a value that is not a whole number of KV blocks is
     * REFUSED rather than rounded, because a chunk ending mid-block leaves that
     * block unregistrable by the prefix cache and rounding would silently
     * measure a different width than the one asked for. */
    s->chunk = SCHED_CHUNK_TOKENS;
    {
        const char* e = getenv("STOKE_SCHED_CHUNK");
        if (e && e[0]) {
            char*              end = NULL;
            unsigned long long v   = (e[0] >= '0' && e[0] <= '9')
                                         ? strtoull(e, &end, 10) : 0ull;
            if (!end || *end != '\0' || v == 0ull || v > (unsigned long long)UINT32_MAX ||
                (v % (unsigned long long)kv_block_tokens()) != 0ull) {
                fatal("sched: STOKE_SCHED_CHUNK=%s -- must be positive, <= UINT32_MAX, "
                      "and a multiple of the KV block size (%u); a chunk must end on "
                      "a block boundary (S-ALIGN)",
                      e, kv_block_tokens());
            }
            s->chunk = (u32)v;
            /* Announced, so an A/B arm can be verified from the server's own
             * log rather than from the argument that asked for it (the
             * 2026-09-11 harness rule: every arm banks its own evidence). */
            fprintf(stderr, "sched: STOKE_SCHED_CHUNK=%u (locked default %u)\n",
                    s->chunk, (unsigned)SCHED_CHUNK_TOKENS);
        }
    }
    s->store = store;
    s->max_ctx = max_ctx;
    s->host = *host;
    s->dedup = dedup_prefix;
    s->n_buckets = 64u;
    s->buckets = (Req**)xcalloc(s->n_buckets, sizeof(Req*));
    for (u32 i = 0; i < SCHED_TOMBSTONE_HASH; i++) s->tomb_hash[i] = -1;
    if (pthread_mutex_init(&s->mu, NULL) != 0) {
        free(s->buckets);
        free(s);
        fatal("sched_open: pthread_mutex_init failed");
    }
    return s;
}

static void req_free(Req* r) {
    if (!r) return;
    kv_close(r->kv);
    free(r->gen);
    free(r->ring);
    free(r);
}

void sched_close(Sched* s) {
    if (!s) return;
    for (u32 i = 0; i < s->n_buckets; i++) {
        Req* r = s->buckets[i];
        while (r) { Req* n = r->all_next; req_free(r); r = n; }
    }
    free(s->buckets);
    pthread_mutex_lock(&s->mu);
    Req* r = s->submitted;
    while (r) { Req* n = r->all_next; req_free(r); r = n; }
    pthread_mutex_unlock(&s->mu);
    pthread_mutex_destroy(&s->mu);
    free(s->row_kv); free(s->row_tok); free(s->row_pos);
    free(s->row_req); free(s->row_out);
    free(s);
}

SchedSubmitStatus sched_submit_ex(Sched* s, const SchedRequest* req) {
    if (!req || req->n_prompt == 0 || req->max_tokens == 0)
        return SCHED_SUBMIT_INVALID;
    if ((u64)req->n_prompt + req->max_tokens > (u64)s->max_ctx)
        return SCHED_SUBMIT_TOO_LONG;

    /* ▶ REFUSED AT THE DOOR IF IT COULD NEVER CLEAR THE WATERMARK ON AN EMPTY
     * POOL, and this is a LIVELOCK fix rather than tidiness. Admission needs
     * free >= blocks(prompt) + W with W's floor of 8, so a prompt bigger than
     * capacity - 8 is never admissible however long it waits -- and the step
     * loop would then return 0 rows forever while sched_pending stayed true,
     * which a driver reads as "busy" and spins on. A request that cannot run is
     * information the submitter can act on; a scheduler that never says so is
     * not. Same reasoning as kv_open_in_partial refusing an unreachable
     * ceiling: unreachable-and-loud beats unreachable-and-silent. */
    u32 cap = bp_capacity(kv_store_pool(s->store));
    if ((u64)blocks_for_tokens(req->n_prompt) + SCHED_W_FLOOR > (u64)cap)
        return SCHED_SUBMIT_TOO_LONG;
    if (blocks_for_tokens(req->n_prompt + req->max_tokens) > cap)
        return SCHED_SUBMIT_TOO_LONG;

    /* Duplicate LIVE ids are refused rather than tolerated: every lookup here
     * is by id, so two live requests sharing one would make cancel, poll and
     * progress all silently address whichever came first. A finished id (either
     * unpolled or tombstoned) is reclaimed and may be reused (audit E-002). */
    pthread_mutex_lock(&s->mu);
    Req* existing = find(s, req->id);
    if (existing && existing->state != SCHED_FINISHED) {
        pthread_mutex_unlock(&s->mu);
        return SCHED_SUBMIT_DUPLICATE_ID;
    }
    /* ⚠ A FINISHED predecessor is freed only once this submit cannot fail any
     * more (below the queue check and the allocations): freeing it first meant
     * a refused or out-of-memory resubmit destroyed its undrained output and
     * its finish for nothing (2026-11-25 audit, G-11). */
    for (Req* q = s->submitted; q; q = q->all_next) {
        if (q->spec.id == req->id) {
            pthread_mutex_unlock(&s->mu);
            return SCHED_SUBMIT_DUPLICATE_ID;
        }
    }
    Req* r = (Req*)calloc(1, sizeof(Req));
    if (!r) {
        pthread_mutex_unlock(&s->mu);
        return SCHED_SUBMIT_OOM;
    }
    r->spec = *req;
    r->state = SCHED_WAITING;
    r->gen = (u32*)calloc(req->max_tokens, sizeof(u32));
    r->ring_mask = pow2_at_least(req->max_tokens) - 1u;
    r->ring = (u32*)calloc((size_t)r->ring_mask + 1u, sizeof(u32));
    if (!r->gen || !r->ring) {
        free(r->gen);
        free(r->ring);
        free(r);
        pthread_mutex_unlock(&s->mu);
        return SCHED_SUBMIT_OOM;
    }
    if (existing) {
        table_remove(s, existing);
        req_free(existing);
    }
    tomb_remove(s, req->id);
    r->all_next = s->submitted;
    s->submitted = r;
    pthread_mutex_unlock(&s->mu);
    return SCHED_SUBMIT_OK;
}

bool sched_submit(Sched* s, const SchedRequest* req) {
    return sched_submit_ex(s, req) == SCHED_SUBMIT_OK;
}

bool sched_cancel(Sched* s, u64 id) {
    /* Under the lock for its WHOLE body: find() reads the id table, which the step
     * thread inserts into and a poll removes from, and `cancel` is read by
     * retire_cancelled there. */
    pthread_mutex_lock(&s->mu);
    Req* r = find(s, id);
    if (r && r->state != SCHED_FINISHED) {
        r->cancel = true;
        pthread_mutex_unlock(&s->mu);
        return true;
    }
    for (Req* q = s->submitted; q; q = q->all_next) {
        if (q->spec.id == id) { q->cancel = true; pthread_mutex_unlock(&s->mu); return true; }
    }
    pthread_mutex_unlock(&s->mu);
    return false;
}

/* ---- the step ---------------------------------------------------------- */

/* ⚠ THE CALLER HOLDS s->mu. It used to take the lock here, for the submit queue
 * alone, and hand the drained requests onto `s->all` outside it -- which is
 * exactly the race tests/test_sched_race.c demonstrates: this function prepends
 * to a list that sched_poll and sched_cancel walk from another thread. The lock
 * now spans the whole of the step's bookkeeping, so taking it again here would
 * deadlock. */
static void drain_submits(Sched* s) {
    Req* q = s->submitted;
    s->submitted = NULL;

    /* The submit stack is newest-first; reverse it so arrival order survives
     * into WAITING. FCFS that silently depends on how a lock-free-ish stack
     * happens to be ordered is FCFS by accident. */
    Req* rev = NULL;
    while (q) { Req* n = q->all_next; q->all_next = rev; rev = q; q = n; }
    while (rev) {
        Req* n = rev->all_next;
        rev->arrival = s->next_arrival++;
        table_insert(s, rev);
        waiting_push_back(s, rev);
        rev = n;
    }
}

/* Frees a request's blocks and takes it out of every schedulable list. The
 * request object itself survives until a poll has drained its ring AND
 * reported its finish (sched_poll then reclaims it into a tombstone) or its id
 * is resubmitted -- so a late sched_poll can still drain it and read its
 * finish reason (S8's "teardown frees every block" is about BLOCKS, not about
 * forgetting the request existed). A request nobody polls is never freed: a
 * caller that cancels and walks away must still poll it to its finish (the
 * server does, see its orphan table). */
static void retire(Sched* s, Req* r, SchedFinish why) {
    if (r->state == SCHED_RUNNING) running_remove(s, r);
    else if (r->state == SCHED_PREFILLING) s->prefilling = NULL;
    else if (r->state == SCHED_WAITING) {
        Req** pp = &s->waiting_head;
        Req*  prev = NULL;
        while (*pp && *pp != r) { prev = *pp; pp = &(*pp)->next; }
        if (*pp) {
            *pp = r->next;
            if (s->waiting_tail == r) s->waiting_tail = prev;
        }
        r->next = NULL;
    }
    kv_close(r->kv);
    r->kv = NULL;
    r->state = SCHED_FINISHED;
    r->finish = why;
    s->st.finished++;
}

static void retire_cancelled(Sched* s) {
    /* Walk only LIVE requests (prefilling, running, waiting) -- never retired
     * ones (audit E-001). */
    if (s->prefilling && s->prefilling->cancel) {
        retire(s, s->prefilling, SCHED_FINISH_CANCELLED);
    }
    Req* r = s->running_head;
    while (r) {
        Req* nxt = r->next;
        if (r->cancel) {
            /* Counted BEFORE retire() clears the state. S5 quantifies over
             * RUNNABLE decodes, and a request cancelled here stops being one
             * before any row is built -- so the sim needs to tell this apart
             * from a decode that was dropped. */
            s->st.cancelled_running++;
            retire(s, r, SCHED_FINISH_CANCELLED);
        }
        r = nxt;
    }
    r = s->waiting_head;
    while (r) {
        Req* nxt = r->next;
        if (r->cancel) retire(s, r, SCHED_FINISH_CANCELLED);
        r = nxt;
    }
}

/* PREEMPTION: victim is the YOUNGEST RUNNING, which with push-front readmission
 * gives starvation-freedom by induction -- the oldest request is never chosen,
 * so it always completes, and the argument then applies to the rest.
 *
 * Its blocks go back immediately and its recorded ids do not: `gen` is what a
 * re-prefill REPLAYS, which is why preempt-replay is lossless under greedy and
 * stays lossless under M6's seeded samplers. */
static void preempt(Sched* s, Req* victim) {
    if (victim->state == SCHED_RUNNING) running_remove(s, victim);
    else if (victim->state == SCHED_PREFILLING) s->prefilling = NULL;
    kv_close(victim->kv);
    victim->kv = NULL;
    victim->n_done = 0;
    /* Recompute prompt + everything generated except the last id, whose logits
     * the final replayed row reproduces. See Req's header. */
#ifdef STOKE_MUT_PREEMPT
    /* ▶▶ A DELIBERATE OFF-BY-ONE, BUILT ONLY VIA EXTRA_CFLAGS, AND IT EXISTS SO
     * GATE [6] CAN PROVE IT COULD FAIL. Replaying one row too few makes the
     * final replayed row reproduce the logits of the WRONG position, so the
     * stream continues fluently and is merely wrong -- the failure class kv.h
     * names as the dangerous one. A byte-compare that cannot distinguish this
     * from correct behaviour is testing nothing, and on this project a fixture
     * that could not tell has happened before ([[fixture-can-be-blind]]).
     *
     * It can never be in a shipping binary: nothing defines this macro, the
     * default build does not, and the banner below makes a mutant announce
     * itself on every run. */
    victim->target = victim->spec.n_prompt + victim->n_gen - 2u;
    if (victim->n_gen < 2u) victim->target = victim->spec.n_prompt;
#else
    victim->target = victim->spec.n_prompt +
                     (victim->n_gen ? victim->n_gen - 1u : 0u);
#endif
    if (victim->target == 0) victim->target = victim->spec.n_prompt;
    waiting_push_front(s, victim);
    s->last_preempted = victim->spec.id;
    s->ever_preempted = true;
    s->st.preemptions++;
}

/* ▶▶ THE VICTIM MUST BE AT LEAST AS YOUNG AS THE ROW BEING BACKED, AND THAT IS
 * A MEMORY-SAFETY CONSTRAINT, NOT A POLICY ONE.
 *
 * Rows are built oldest-first, so by the time request `r` needs blocks, every
 * request older than it ALREADY HAS A ROW IN THIS BATCH pointing at its Kv.
 * Preempting one of those closes a handle the batch still references -- a
 * use-after-free that the byte-compare could never see, because the batch has
 * not been handed to the host yet and the corrupted read happens inside the
 * forward. The plain "youngest RUNNING" rule permits exactly that as soon as
 * two preemptions in one row-build walk the tail past `r`.
 *
 * So: youngest RUNNING with arrival >= r's. That is still "preempt-youngest"
 * for every case the design describes -- the excluded ones are strictly older
 * than a request that is itself failing to allocate, i.e. cases where the
 * design's own starvation argument says not to preempt anyway.
 *
 * ▶ AND THEN THE PREFILL, WHICH IS NOT A DESIGN CHANGE. If no eligible RUNNING
 * victim exists, the in-flight PREFILL yields instead: its rows are built after
 * every decode row, so nothing references its handle yet. That is S5's rule
 * ("a chunk co-runs, it never displaces a decode") applied to blocks rather
 * than to step slots -- a chunk that would starve a runnable decode gives way,
 * which is the same principle and not a new one.
 *
 * ⚠ THE PREFILL IS NOT ALWAYS THE YOUNGEST REQUEST. A preempted request REPLAYS
 * through the prefill slot, so the prefill that yields here can be OLDER than
 * the decode asking for the block -- outside preempt()'s "the oldest request is
 * never chosen". It does not livelock: the replay goes back to the FRONT of
 * WAITING, and the younger decode it gave way to finishes or is itself
 * preempted (2026-11-25 audit, G-10). */
static bool preempt_for(Sched* s, const Req* r) {
    Req* victim = NULL;
    for (Req* q = s->running_head; q; q = q->next) {
        if (q != r && q->arrival >= r->arrival) victim = q; /* youngest other */
    }
    if (victim) { preempt(s, victim); return true; }
    if (s->prefilling && s->prefilling != r) {
        preempt(s, s->prefilling);
        s->st.prefill_yields++;
        return true;
    }
    /* Last resort: yield `r` itself if it is still RUNNING (when no younger
     * RUNNING request or in-flight prefill exists). */
    for (Req* q = s->running_head; q; q = q->next) {
        if (q == r) { preempt(s, q); return true; }
    }
    return false;
}

static void admit_if_possible(Sched* s) {
    if (s->prefilling || !s->waiting_head) return;

    Req* r = s->waiting_head;
    u32  need = blocks_for_tokens(r->target ? r->target : r->spec.n_prompt);
    u32  n_run = running_count(s);
    u32  w = SCHED_W_PER_RUNNING * n_run;
    if (w < SCHED_W_FLOOR) w = SCHED_W_FLOOR;
    u32  cap = bp_capacity(kv_store_pool(s->store));
    /* THE WATERMARK LIVES HERE, not in the pool. A pool-level reserve cannot be
     * honoured once sequences grow past their own, so this is a policy checked
     * against the live free count, with preemption as the backstop.
     *
     * Exception (audit E-003): if a preempted request's target has grown past
     * (cap - W), it can never clear W even on an empty pool. Once nothing else
     * is running (n_run == 0), admit it alone so it cannot livelock WAITING. */
    u32  req_free = (n_run == 0 && need + w > cap) ? need : (need + w);
    if (kv_store_free_blocks(s->store) < req_free) return;

    Kv* kv = kv_open_in_partial(s->store,
                                r->spec.n_prompt + r->spec.max_tokens);
    if (!kv) return;

    (void)waiting_pop_front(s);
    r->kv = kv;
    r->state = SCHED_PREFILLING;
    if (r->target == 0) r->target = r->spec.n_prompt;

    /* ▶▶ PREFIX ADOPTION, AND IT BELONGS EXACTLY HERE.
     *
     * kv_adopt_prefix is ADMISSION-TIME ONLY -- it splices shared blocks in from
     * ordinal 0 and returns 0 for a sequence that has already been written -- so
     * the moment between opening the Kv and building the first row is the only
     * one at which it can fire. Starting n_done at what it returns is the whole
     * of the change downstream: the prefill loop already takes
     * `chunk = target - n_done`, so adopted positions are skipped with nothing
     * else to adjust, and `start` is a whole number of blocks so S-ALIGN still
     * holds by construction.
     *
     * ▶ A PREEMPTED REQUEST RE-ADOPTS, and that falls out rather than needing a
     * second path: preempt() closes the victim's Kv and resets n_done to 0, so
     * readmission arrives here with a FRESH sequence -- which is the one state
     * kv_adopt_prefix accepts. It re-adopts only what is still resident (a
     * donor may have retired meanwhile), and recomputing is always correct.
     *
     * ▶ AND IT NEVER SKIPS THE WHOLE PROMPT: kv_adopt_prefix gives back the last
     * block of an exact multiple, so adopted <= n_prompt - 1 <= target - 1 and
     * there is always at least one row left to compute. A request cannot be
     * admitted into a state where it can never complete its prefill.
     *
     * ▶ THE WATERMARK ABOVE IS DELIBERATELY NOT ADJUSTED. It is checked before
     * the Kv exists, so what adoption will find is not yet knowable; admitting
     * on the un-adopted size is conservative in the only direction that matters.
     *
     * ▶ THE SCHEDULER DOES NOT TAKE ADOPTION'S WORD FOR IT -- model.c's
     * generate_batch does not either, and for the reason kv.h names: skipping
     * positions that were REPORTED resident but are not BACKED is the one
     * failure on this path that leaves the run alive and merely wrong. Attention
     * reads whatever the blocks hold, the stream stays fluent, and nothing
     * crashes. A measured mutation on the batch path confirmed a fixture-level
     * token comparison cannot see it. */
    s->st.admitted_prompt_positions += r->spec.n_prompt;
    if (s->dedup) {
        u32 adopted = kv_adopt_prefix(kv, r->spec.prompt_ids, r->spec.n_prompt);
        if (kv_len(kv) != adopted) {
            fatal("sched: admit -- request %llu adoption reported %u resident "
                  "positions but the sequence is backed to %u",
                  (unsigned long long)r->spec.id, adopted, kv_len(kv));
        }
        r->n_done = adopted;
        s->st.adopted_positions += adopted;
#ifdef STOKE_MUT_ADOPT_KV
        /* ▶▶ A DELIBERATELY WRONG ADOPTION, BUILT ONLY VIA EXTRA_CFLAGS, AND IT
         * ASKS THE ONE QUESTION EVERY DEDUP GATE RESTS ON: if the adopted blocks
         * held the WRONG K/V, would a byte-compare of the id streams notice?
         *
         * A SAME from this arm means the comparison is powerless over adopted-KV
         * correctness and the gate around it is testing nothing -- which is not
         * hypothetical here: the `skip16` mutant (16 backed-but-unwritten
         * positions) was MEASURED SAME on 2026-08-25, because K = 0 scores
         * exp(0) against a thousand real keys and greedy argmax does not resolve
         * it. Zeroing the WHOLE adopted prefix is the version with power.
         *
         * It writes through the shared blocks on purpose: adoption is by
         * refcount, so this damages the donor too, which is exactly the shape of
         * the failure a preemption-plus-re-adoption path could have.
         *
         * It can never be in a shipping binary: nothing defines this macro, the
         * default build does not, and sched_open's banner makes a mutant
         * announce itself on every run. */
        if (adopted > 0) {
            u32  n_l = kv_n_layer(kv), n_h = kv_n_head_kv(kv);
            u32  hd = kv_head_dim(kv);
            f32* z = (f32*)xcalloc(hd, sizeof(f32));
            for (u32 l = 0; l < n_l; l++)
                for (u32 h = 0; h < n_h; h++)
                    for (u32 p = 0; p < adopted; p++)
                        kv_write(kv, l, h, p, z, z);
            free(z);
        }
#endif
    }
    s->prefilling = r;
}

/* Backs one decode row's position, preempting until it fits. Returns false when
 * `r` ITSELF was the victim (its row must then be skipped, not built) or when
 * nothing could be freed at all. The caller distinguishes the two by r->kv. */
static bool back_decode_row(Sched* s, Req* r) {
    while (r->kv && !kv_reserve(r->kv, r->n_done + 1u)) {
        if (!preempt_for(s, r)) return false;
    }
    return r->kv != NULL;
}

/* Backs one prefill row. NO preemption here: every decode row of this step is
 * already built and holds a Kv pointer, so there is nothing left that is safe
 * to free. A prefill that cannot grow simply takes a shorter chunk, or none,
 * and tries again next step -- which costs latency and never correctness. */
static bool back_prefill_row(Sched* s, Req* r, u32 pos) {
    (void)s;
    return r->kv && kv_reserve(r->kv, pos + 1u);
}

/* ▶▶▶ THE LOCK IS HELD FOR THE BOOKKEEPING AND RELEASED ACROSS THE FORWARD
 * PASS, and that split is the whole design. `stoke.h` promises submit, poll and
 * cancel are safe from ANY thread while this runs; before M7 rung B1 they were
 * not, and tests/test_sched_race.c reports six data races against the M6 build
 * -- the `s->all` links, `r->state` written by admission, and `r->cancel`.
 *
 * Holding the mutex across s->host.step() would serialise a caller's poll
 * against a 100 ms forward pass, which is not thread safety but a stall. So the
 * step takes the lock, does every list and state mutation, RELEASES it, runs
 * the model, and takes it again to consume the results.
 *
 * ⚠ WHAT MAY HAPPEN IN THE GAP, and why it is safe: another thread can only
 * submit (which appends to the submit queue, drained next step), cancel (which
 * sets a flag honoured by retire_cancelled next step -- the documented "takes
 * effect at the next step boundary"), or poll (which reads). A poll, or a
 * resubmit of the same id, can FREE a request since E-001 -- but only a
 * FINISHED one, and only this thread retires, so no request that has a row in
 * flight can be freed in the gap. None of them touches s->row_*, so the rows
 * stay valid across it. `pf` is captured before the gap and only this thread
 * writes s->prefilling. */
u32 sched_step(Sched* s) {
    bool oom = false;
    u32  rows = sched_step_try(s, &oom);
    if (oom) {
        fatal("sched: out of memory growing a step's buffers (see "
              "sched_step_try)");
    }
    return rows;
}

u32 sched_step_try(Sched* s, bool* oom) {
    *oom = false;
    pthread_mutex_lock(&s->mu);
    drain_submits(s);
    retire_cancelled(s);
    admit_if_possible(s);

    u32 n_running = running_count(s);
    u32 chunk = 0;
    Req* pf = s->prefilling;
    if (pf) {
        chunk = pf->target - pf->n_done;
        if (chunk > s->chunk) chunk = s->chunk;
    }
    /* ⚠ BEFORE A SINGLE ROW IS BACKED: a refusal here leaves exactly the state
     * admission left, which the next step plans from as it would anyway. */
    if (!rows_ensure(s, n_running + chunk)) {
        pthread_mutex_unlock(&s->mu);
        *oom = true;
        return 0;
    }

    /* ---- decode rows: EVERY runnable decode, every step (S5). A chunk
     * co-runs; it never displaces one. Built first so [0, n_decode) is the
     * decode span by construction. */
    u32 n = 0;
    Req* prev = NULL;
    Req* r = s->running_head;
    while (r) {
        bool backed = back_decode_row(s, r);
        if (!backed && r->kv != NULL) {
            /* Nothing was eligible to preempt and `r` still holds its handle,
             * so `r` is the only block-holder that could have yielded. Its own
             * ceiling fits the pool by construction (kv_open_in_partial refuses
             * a larger one), so a sole holder can always grow: unreachable. */
            fatal("sched: could not back position %u for request %llu with "
                  "nothing eligible to preempt -- see preempt_for",
                  r->n_done, (unsigned long long)r->spec.id);
        }
        if (backed) {
            s->row_kv[n] = r->kv;
            s->row_pos[n] = r->n_done;
            s->row_tok[n] = tok_at(r, r->n_done);
            s->row_req[n] = r->spec.id;
            n++;
            prev = r;
            r = r->next; /* read AFTER backing, in case victims were unlinked */
        } else {
            r = prev ? prev->next : s->running_head;
        }
    }
    u32 n_decode = n;

    /* ---- the prefill chunk. Re-read s->prefilling: a preemption above cannot
     * touch it (victims are RUNNING), but reading it once here rather than
     * trusting the earlier copy is what keeps that true if the victim rule ever
     * widens. */
    pf = s->prefilling;
    bool completes = false;
    if (pf && chunk > 0) {
        for (u32 i = 0; i < chunk; i++) {
            u32 pos = pf->n_done + i;
            if (!back_prefill_row(s, pf, pos)) { chunk = i; break; }
            s->row_kv[n] = pf->kv;
            s->row_pos[n] = pos;
            s->row_tok[n] = tok_at(pf, pos);
            s->row_req[n] = pf->spec.id;
            n++;
        }
        completes = (pf->n_done + chunk == pf->target) && (pf->n_gen == 0);
    }

    /* ---- the high-water mark, taken HERE and nowhere else. Every row of this
     * step is now backed and every preemption that backing forced has happened;
     * nothing has retired yet. That is the instant of maximum demand, and it is
     * the one a driver polling at step boundaries cannot see. See SchedStats. */
    {
        u32 cap  = bp_capacity(kv_store_pool(s->store));
        u32 used = cap - kv_store_free_blocks(s->store);
        if (used > s->st.peak_blocks_used) s->st.peak_blocks_used = used;
    }

    if (n == 0) {
        pthread_mutex_unlock(&s->mu);
        return 0;
    }

    SchedStep in;
    in.kv = s->row_kv;
    in.token_ids = s->row_tok;
    in.positions = s->row_pos;
    in.req_ids = s->row_req;
    in.n_rows = n;
    in.n_decode = n_decode;
    in.prefill_completes = completes;
    pthread_mutex_unlock(&s->mu);

    bool ran = s->host.step(s->host.ctx, &in, s->row_out);

    pthread_mutex_lock(&s->mu);

    /* ▶ THE HOST RAN NOTHING (it could not grow what the batch needs, and
     * said so before computing anything). So nothing advances: no n_done, no
     * token, no retirement. Every row stays backed -- bp_seq_ensure on a
     * position that is already backed is a no-op -- and the next step builds
     * the same rows again from the same state. */
    if (!ran) {
        pthread_mutex_unlock(&s->mu);
        *oom = true;
        return 0;
    }

    /* ---- sample the decodes. Walk the SAME order the rows were built in. */
    u32 k = 0;
    r = s->running_head;
    while (r && k < n_decode) {
        Req* nxt = r->next;
        u32  id = s->row_out[k];
        r->n_done++;
        if (r->n_gen < r->spec.max_tokens) r->gen[r->n_gen++] = id;
        emit(r, id);
        if (r->spec.eos_id >= 0 && (i64)id == r->spec.eos_id) {
            retire(s, r, SCHED_FINISH_EOS);
        } else if (r->n_gen >= r->spec.max_tokens) {
            retire(s, r, SCHED_FINISH_MAX_TOKENS);
        }
        k++;
        r = nxt;
    }
    s->st.decode_rows += n_decode;

    /* ---- advance the prefill. */
    if (pf && chunk > 0) {
        pf->n_done += chunk;
        s->st.prefill_chunks++;
        /* S7 (S-ALIGN): a chunk must end on a block boundary, or the block it
         * stopped inside cannot be registered by the prefix cache until
         * something else fills it. Ending the prompt is the one allowed
         * exception. Chunk 256 over block 16 satisfies this by construction --
         * this is what notices if either constant moves without the other. */
        if (pf->n_done % kv_block_tokens() != 0u && pf->n_done != pf->target)
            s->st.chunk_misaligned++;
        if (pf->n_done >= pf->target) {
            s->prefilling = NULL;
            if (completes) {
                /* First prefill: its last row yields the first id. */
                u32 id = s->row_out[n_decode];
                pf->gen[pf->n_gen++] = id;
                emit(pf, id);
                if (pf->spec.eos_id >= 0 && (i64)id == pf->spec.eos_id) {
                    pf->state = SCHED_RUNNING; /* retire() expects a list state */
                    running_push(s, pf);
                    retire(s, pf, SCHED_FINISH_EOS);
                } else if (pf->n_gen >= pf->spec.max_tokens) {
                    pf->state = SCHED_RUNNING;
                    running_push(s, pf);
                    retire(s, pf, SCHED_FINISH_MAX_TOKENS);
                } else {
                    running_push(s, pf);
                }
            } else {
                /* A REPLAY completing: the ids already exist and are NOT
                 * re-sampled. That is the whole of the replay rule. */
                running_push(s, pf);
            }
        }
    }

    s->st.steps++;
    s->st.free_blocks = kv_store_free_blocks(s->store);
    pthread_mutex_unlock(&s->mu);
    return n;
}

bool sched_pending(const Sched* s) {
    pthread_mutex_lock(&((Sched*)s)->mu);
    bool any = (s->waiting_head || s->prefilling || s->running_head ||
                s->submitted != NULL);
    pthread_mutex_unlock(&((Sched*)s)->mu);
    return any;
}

u32 sched_poll(Sched* s, u64 id, u32* out, u32 cap, SchedFinish* finish) {
    pthread_mutex_lock(&s->mu);
    if (finish) *finish = SCHED_FINISH_NONE;
    Req* r = find(s, id);
    if (!r) {
        Tombstone* tb = tomb_find(s, id);
        if (tb && finish) *finish = tb->finish;
        pthread_mutex_unlock(&s->mu);
        return 0;
    }
    unsigned int h = atomic_load_explicit(&r->ring_head, memory_order_acquire);
    unsigned int t = atomic_load_explicit(&r->ring_tail, memory_order_relaxed);
    u32 got = 0;
    while (t != h && got < cap) out[got++] = r->ring[t++ & r->ring_mask];
    atomic_store_explicit(&r->ring_tail, t, memory_order_release);
    /* Reported only once the ring is DRAINED, so a consumer that stops at the
     * first non-NONE cannot lose a trailing id. Once reported, reclaim the Req
     * into a bounded tombstone so memory and hash size stay bounded. */
    if (finish && r->state == SCHED_FINISHED && t == h) {
        *finish = r->finish;
        tomb_add(s, r->spec.id, r->finish);
        table_remove(s, r);
        req_free(r);
    }
    pthread_mutex_unlock(&s->mu);
    return got;
}

void sched_stats(const Sched* s, SchedStats* out) {
    /* Under the lock like every other reader: it walks the waiting and running
     * lists, which the step thread relinks. A stats call that tore a list would
     * report a plausible number rather than crash, which is the worse failure. */
    pthread_mutex_lock(&((Sched*)s)->mu);
    *out = s->st;
    out->n_waiting = 0;
    for (const Req* r = s->waiting_head; r; r = r->next) out->n_waiting++;
    out->n_running = running_count(s);
    out->n_prefilling = s->prefilling ? 1u : 0u;
    out->free_blocks = kv_store_free_blocks(s->store);
    pthread_mutex_unlock(&((Sched*)s)->mu);
}

u64 sched_oldest_waiting(const Sched* s, bool* ok) {
    pthread_mutex_lock(&((Sched*)s)->mu);
    if (!s->waiting_head) {
        pthread_mutex_unlock(&((Sched*)s)->mu);
        if (ok) *ok = false;
        return 0;
    }
    u64 id = s->waiting_head->spec.id;
    pthread_mutex_unlock(&((Sched*)s)->mu);
    if (ok) *ok = true;
    return id;
}

u64 sched_youngest_running(const Sched* s, bool* ok) {
    pthread_mutex_lock(&((Sched*)s)->mu);
    const Req* y = NULL;
    for (const Req* r = s->running_head; r; r = r->next) y = r;
    if (!y) {
        pthread_mutex_unlock(&((Sched*)s)->mu);
        if (ok) *ok = false;
        return 0;
    }
    u64 id = y->spec.id;
    pthread_mutex_unlock(&((Sched*)s)->mu);
    if (ok) *ok = true;
    return id;
}

u64 sched_last_preempted(const Sched* s, bool* ok) {
    pthread_mutex_lock(&((Sched*)s)->mu);
    bool had = s->ever_preempted;
    u64  id  = s->last_preempted;
    pthread_mutex_unlock(&((Sched*)s)->mu);
    if (ok) *ok = had;
    return id;
}

u32 sched_progress(const Sched* s, u64 id) {
    pthread_mutex_lock(&((Sched*)s)->mu);
    Req* r = find((Sched*)s, id);
    u32  n = r ? r->n_done : 0u;
    pthread_mutex_unlock(&((Sched*)s)->mu);
    return n;
}

bool sched_known(const Sched* s, u64 id) {
    /* Any state at all, retired and tombstoned included -- see sched.h for why
     * that differs from sched_is_live by exactly one word. */
    pthread_mutex_lock(&((Sched*)s)->mu);
    if (find((Sched*)s, id) || tomb_find((Sched*)s, id)) {
        pthread_mutex_unlock(&((Sched*)s)->mu);
        return true;
    }
    bool queued = false;
    for (Req* q = s->submitted; q; q = q->all_next) {
        if (q->spec.id == id) { queued = true; break; }
    }
    pthread_mutex_unlock(&((Sched*)s)->mu);
    return queued;
}

bool sched_is_live(const Sched* s, u64 id) {
    pthread_mutex_lock(&((Sched*)s)->mu);
    Req* r = find((Sched*)s, id);
    if (r) {
        bool live = r->state != SCHED_FINISHED;
        pthread_mutex_unlock(&((Sched*)s)->mu);
        return live;
    }
    /* Not on the lists yet. It may still be sitting in the submit queue, which
     * find() deliberately does not walk -- and a request cancelled from there
     * is retired without ever reaching the lists, so this half is what keeps a
     * caller's per-request state from outliving it. */
    bool queued = false;
    for (Req* q = s->submitted; q; q = q->all_next) {
        if (q->spec.id == id) { queued = !q->cancel; break; }
    }
    pthread_mutex_unlock(&((Sched*)s)->mu);
    return queued;
}
