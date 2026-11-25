/* src/bench.c -- `stoke bench --ops`, the M3 per-op attribution instrument.
 *
 * See bench.h for WHY this exists and lands first. This file documents HOW,
 * and in particular the three methodology decisions that make the numbers
 * mean anything. Every one of them is a lesson M2 already paid for; they are
 * written down here because a microbench that gets them wrong does not fail
 * loudly, it just prints confident nonsense.
 *
 * ---------------------------------------------------------------------------
 * DECISION 1 -- THE MMAP IS WARMED BEFORE ANY TIMED REGION.
 *
 * The forward note ranks "page faults during timing" as culprit #5, and on
 * this box it is not a small effect: M2 measured the SAME prompt at 12.32
 * s/position on a quiet box and 20.22 s/position on a loaded one, purely
 * because the 4.3 GB of weights were or were not resident. A cold matvec
 * measures the SSD. A warm one measures the kernel. Only one of those is the
 * thing M3 is trying to optimize.
 *
 * So every tensor this file will touch is streamed once, into a volatile
 * sink, before the first timer starts. The sink matters: without it the read
 * is dead code and -O1 is entitled to delete the entire warm-up, which would
 * leave the harness looking correct while measuring exactly the thing it
 * claims to have excluded.
 *
 * ---------------------------------------------------------------------------
 * DECISION 2 -- EVERY OP IS REPORTED RELATIVE TO A REFERENCE STREAM MEASURED
 * IN THE SAME RUN, not only against a hardcoded ceiling.
 *
 * This is the important one, and it is a direct answer to the single most
 * expensive recurring failure of M2: *the rate is a property of box state*.
 * An absolute "14.2 GB/s" is uninterpretable on its own -- it could be a slow
 * kernel, or it could be a browser eating the memory bus. M2 lost days to
 * exactly that ambiguity, twice concluding something about the code from a
 * number that was really about the machine.
 *
 * The fix is to measure, in the same run and under the same conditions, a
 * read over a buffer far larger than L3. That number is this machine's
 * practical streaming bandwidth *right now*. Every op is then reported BOTH
 * as absolute GB/s and as a percentage of that reference.
 *
 *   - The absolute number moves when the box is busy.
 *   - The RATIO does not (both numerator and denominator degrade together).
 *
 * ▶▶ THE DENOMINATOR WAS WRONG FROM K1 UNTIL 2026-08-03, AND EVERY %ref THIS
 * PROJECT RECORDED BEFORE THAT DATE IS AGAINST A FIGURE ~2.15x TOO LOW.
 *
 * The original reference stream was `f32 acc = 0; for(..) acc += buf[i];`.
 * That is a SERIAL FLOATING-POINT REDUCTION: every add depends on the
 * previous one, and gcc may not reassociate it without -ffast-math, so it
 * cannot be vectorized at ANY optimization level. Its rate is f32-add
 * LATENCY, not memory bandwidth. Measured on this box (tests/tooling/
 * bwprobe.c, same 256 MB buffer): serial 6.7-7.4 GB/s at both -O1 and -O3,
 * while split8_f32 and xor_u64 -- the same reads with the dependency chain
 * broken -- reach 13.9-16.6.
 *
 * So the denominator is now max(split8_f32, xor_u64), both measured in this
 * same run. They trade places between runs, and taking the larger is the
 * correct reading of a quantity that means "at least this much bandwidth
 * exists". serial_f32 is still measured and printed, but ONLY as a labelled
 * diagnostic: it is a decent FP-latency canary, and it is the conversion key
 * that makes pre-2026-08-03 rows re-interpretable. It must never again be a
 * denominator.
 *
 * ▶ HOW THE ERROR SURVIVED, which is the part worth carrying forward. The
 * serial stream's INVARIANCE across -O levels (7.63/7.77/7.84) was cited as
 * an internal control: "it did not speed up like everything else, therefore
 * it must already be at DRAM, therefore it is a legitimate denominator."
 * The invariance was the SYMPTOM, not the control. "It didn't change" is
 * produced equally by *this is a stable reference* and by *this is measuring
 * something the change cannot affect*. AN INVARIANT CITED AS A CONTROL MUST
 * HAVE ITS INVARIANCE EXPLAINED BEFORE IT IS TRUSTED, NOT MERELY OBSERVED.
 * Same family as BENCH_MIN_REPS' max/med = 1.33 reading as healthy while the
 * median was 2.6x wrong: a statistic is most dangerous where it is blind,
 * because that is where it looks calmest.
 *
 * ▶ AND %ref STILL DOES NOT MEAN "FRACTION OF WHAT THIS OP COULD ACHIEVE".
 * A read-bandwidth ceiling is an upper bound on the machine, not a target a
 * real kernel can reach. Measured 2026-08-03, interleaved and pinned:
 * llama.cpp's own production AVX2+VNNI decode reaches ~68% of this
 * denominator at one thread (2.46 tok/s), against ~32% for stoke's scalar
 * -O3 (1.12 tok/s). So a real kernel tops out well under 100%, and %ref
 * answers only "how much of the machine's read bandwidth is this op
 * moving" -- never "how much is left on the table".
 *
 * ▶ AND THE REFERENT ITSELF MUST BE RE-MEASURED, NOT CITED. The same llama
 * command read 1.26 tok/s earlier the same day and 2.46 a few hours later,
 * with the flag difference explicitly ruled out (`-r 3` gives 2.46 now,
 * `-r 1` gives 2.39). A referent taken from another session is not a
 * referent, it is a number. Compare against llama measured in the SAME
 * session as the stoke figure, and interleave the two if the ratio matters.
 *
 * ▶▶ THE COMPARABILITY RULE (Fable K3 ruling, 2026-08-03, section 4 --
 * `docs/superpowers/memos/2026-08-03-k3-simd-headroom-RULING-FABLE.md`,
 * which resolved the reopening and is the binding authority here).
 *
 *   Two performance figures may be compared -- ratio, difference, or
 *   percentage -- only if measured in the same session under the same
 *   recorded conditions, interleaved whenever both sides are runnable. A
 *   cross-session comparison is not evidence; it is a hypothesis, and it
 *   must be re-measured before it may be written into a memo, a ROADMAP
 *   line, a comment, or a ledger claim.
 *
 *   Corollary A. Rep-to-rep stability certifies precision WITHIN a window
 *   and says nothing about that window's validity. 1.26 +/- 0.01 and
 *   2.46 +/- 0.04 were both internally excellent.
 *   Corollary B. Subtraction is comparison. A difference of
 *   differently-conditioned measurements is a measurement of the conditions.
 *   Corollary C. A field name is not a basis. `ref_gbs` means the serial
 *   stream in schema-1 rows and max(split8, xor) in schema-2 rows; a
 *   percentage must name its denominator's stream AND its window.
 *
 * The rule is mechanised in two places, and this file is deliberately NOT
 * one of them: `bench/append_history.py` brackets each run with a box sample
 * and grades the row gate/ambient, and `bench/referent_interleave.py` runs
 * the A,B,A,B against llama and emits a paired record. This bench stays free
 * of any dependency on the vendor tree -- it is the self-instrument of an
 * embeddable engine and must run where no llama.cpp exists, and an
 * instrument that executes its own comparison target conflates measuring
 * with refereeing. The attribution ladder may cite paired records only.
 *
 * WHY THE NUMBERS TWO PARAGRAPHS UP WERE EVER IN DOUBT, recorded because it
 * is the concrete shape of the abstract rule: a game had been resident since
 * 09:57 that day, averaging 5.08 cores, spanning every contested measurement
 * window of two sessions. Nobody had recorded the process table. The box
 * state was not exotic and not thermal -- it was another program, and the
 * only reason it took forensics to find is that nothing was writing it down.
 *
 * The hardcoded ~60 GB/s from the forward note is still printed, but as
 * context only -- it is a spec figure for the platform, not a measurement of
 * this box on this afternoon. It is also wrong for this box by ~4x, which is
 * its own argument for measuring rather than quoting.
 *
 * ---------------------------------------------------------------------------
 * DECISION 3 -- ADAPTIVE REPS, AND min/median/max IS REPORTED, NEVER A MEAN.
 *
 * Rep count is chosen per op from a pilot measurement so each op gets roughly
 * the same total timed duration regardless of whether it costs 2 us or 200
 * ms. A fixed rep count either drowns the fast ops in timer noise or makes
 * the slow ones take minutes.
 *
 * The spread is printed because a mean hides the thing you most need to see.
 * A scheduler preemption or an interrupt storm shows up as max >> median
 * while the median stays honest; a genuinely degraded box shows up as the
 * median itself moving. Those are different diagnoses and a single averaged
 * number cannot distinguish them. (M0's protocol already uses median-of-3
 * for the same reason; this is that rule applied per op.)
 *
 * ---------------------------------------------------------------------------
 * WHAT THE BYTE COUNTS MEAN. For the matvecs -- the ops that actually
 * dominate a token -- traffic is the weight matrix itself, streamed once per
 * call, and those are genuinely bandwidth-bound. For the small elementwise
 * ops (rmsnorm, rope, swiglu, softmax) the operands are L1/L2-resident and a
 * GB/s figure is close to meaningless; read the us column for those. Both are
 * printed rather than one being suppressed, because which one is meaningful
 * is a property of the op, and hiding a column invites the reader to assume
 * the other one is authoritative everywhere.
 */
#include "common.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bench.h"
#include "gguf.h"
#include "kernels/kernels.h"
/* For pool_prefer_performance_here() only -- the pool itself stays inert here
 * on purpose, so that these rows remain comparable to the single-thread M3 ones. */
#include "pool.h"
/* For KERNELS_BATCH_TILE alone -- `bench --matvec-batch` sizes its per-sequence
 * arrays at the tile the batched path is defined over, and a caller that picks
 * its own number gets to be wrong about it (kernels.h makes the same argument
 * for kv_blocks_for_ctx). This TU calls no twin and is compiled without the ISA
 * flags; simd.h declares and includes nothing that needs them. */
#include "kernels/simd.h"

/* Practical streaming ceiling quoted by the forward note for this class of
 * box. Printed as CONTEXT ONLY -- Decision 2 explains why the same-run
 * reference, not this constant, is what the ratio column uses. */
#define BENCH_SPEC_CEILING_GBS 60.0

/* Reference buffer must be far larger than L3 (30 MB on this i5-13450HX) so
 * the read is genuinely a memory-bus measurement and not an L3 hit rate. */
#define BENCH_REF_BYTES (256u * 1024u * 1024u)

/* BENCH_TARGET_MS / BENCH_MIN_REPS / BENCH_MAX_REPS live in bench.h: they are
 * the contract of bench_reps_for(), not private tuning, and the sample-count
 * floor carries the reasoning for why it is 11 and not 3. */

/* Sink for reads whose results are otherwise unused. volatile so the
 * compiler must perform them -- see Decision 1. */
static volatile f32 g_sink;

/* Integer sink, same rationale: the u64 reference variant must not have its
 * whole loop deleted as dead code. Separate from g_sink because routing a
 * u64 through an f32 would silently lose bits and invite a future reader to
 * think the value mattered. */
static volatile u64 g_sink_u;

typedef BenchTiming Timing;

static int cmp_double(const void* a, const void* b) {
    double x = *(const double*)a;
    double y = *(const double*)b;
    return (x > y) - (x < y);
}

BenchTiming bench_spread(double* samples, u32 n) {
    if (n == 0) {
        fatal("bench_spread: n == 0 -- no samples to summarize");
    }
    qsort(samples, (size_t)n, sizeof(double), cmp_double);
    BenchTiming t;
    t.min_ms = samples[0];
    t.med_ms = samples[n / 2];
    t.max_ms = samples[n - 1];
    t.reps   = n;
    return t;
}

double bench_gbs(u64 bytes, double ms) {
    if (ms <= 0.0) {
        return 0.0;
    }
    return ((double)bytes / 1e9) / (ms / 1000.0);
}

double bench_ref_denominator(double split8_gbs, double xor_gbs) {
    return (split8_gbs > xor_gbs) ? split8_gbs : xor_gbs;
}

u32 bench_reps_for(double pilot_ms) {
    /* Negated comparison, not `pilot_ms <= 0.0`: this way a NaN pilot takes
     * the max-reps branch instead of falling through to a chain in which
     * every comparison against NaN is false. */
    if (!(pilot_ms > 0.0)) {
        return BENCH_MAX_REPS;
    }
    double want = BENCH_TARGET_MS / pilot_ms;
    if (want < (double)BENCH_MIN_REPS) {
        return BENCH_MIN_REPS;
    }
    if (want > (double)BENCH_MAX_REPS) {
        return BENCH_MAX_REPS;
    }
    return (u32)want;
}

/* Runs fn(ctx) enough times to fill BENCH_TARGET_MS (or exactly
 * `reps_override` times), returning the spread. One untimed warm-up call
 * happens first: it faults in this op's own working set and lets any
 * first-call branch prediction settle, so rep 1 is not systematically the
 * slowest sample.
 *
 * ▶ CONTRACT, AND IT IS A REAL CONSTRAINT ON WHAT YOU MAY BENCH HERE:
 * nothing is re-initialized between reps, so an IN-PLACE op measures its
 * own OUTPUT on every rep after the first. Two ops below are in-place --
 * `softmax` and `rope_neox`, both on the y pool -- and for those two it is
 * harmless: rope's cost comes from position-derived sin/cos and does not
 * depend on the data at all, and softmax's real input (an attention row)
 * and its degenerate one (a probability vector) both land on expf's fast
 * path. Checked 2026-08-03, and the figures stand.
 *
 * It is recorded because it is LATENT, not because it currently bites.
 * The 2026-08-02 K1 pool bug proved the same point from the other side:
 * swiglu's baseline figure was 2.9x too slow purely because its operands
 * were wrong, since expf has a magnitude-dependent slow path. Before
 * adding any in-place op whose cost can depend on its operand values,
 * either restore the input between reps outside the timed region or give
 * the op a scratch destination -- do not assume rep N sees rep 1's
 * distribution. */
static Timing time_op(void (*fn)(void*), void* ctx, u32 reps_override) {
    fn(ctx);

    double t0 = now_ms();
    fn(ctx);
    double pilot_ms = now_ms() - t0;

    u32 reps = (reps_override != 0) ? reps_override : bench_reps_for(pilot_ms);

    double* samples = (double*)xmalloc((size_t)reps * sizeof(double));
    for (u32 i = 0; i < reps; i++) {
        double a = now_ms();
        fn(ctx);
        samples[i] = now_ms() - a;
    }
    Timing t = bench_spread(samples, reps);
    free(samples);
    return t;
}

/* ---- the reference streams (Decision 2) ----
 *
 * Three variants over the SAME buffer. The first two are candidates for the
 * denominator and the third is a diagnostic; see Decision 2 for why that
 * split exists and what it cost to discover.
 *
 * These are transcribed from tests/tooling/bwprobe.c, which is the
 * standalone probe that established the correction. Keeping them
 * structurally identical is deliberate: if this file's figures and the
 * probe's ever disagree, the difference is the harness and not the box. */

typedef struct {
    const f32* buf;
    u64        n;
} RefCtx;

/* Eight independent accumulators: the same f32 arithmetic as the old serial
 * stream with the dependency chain broken, so eight chains interleave and
 * the loop is bound by loads rather than by add latency. Still not
 * auto-vectorized (gcc may not reassociate f32 without -ffast-math), which
 * is the point -- this is an honest read rate, not a vectorization trick. */
static void run_ref_split8(void* p) {
    RefCtx* c = (RefCtx*)p;
    f32 a0 = 0, a1 = 0, a2 = 0, a3 = 0, a4 = 0, a5 = 0, a6 = 0, a7 = 0;
    for (u64 i = 0; i + 8 <= c->n; i += 8) {
        a0 += c->buf[i];     a1 += c->buf[i + 1];
        a2 += c->buf[i + 2]; a3 += c->buf[i + 3];
        a4 += c->buf[i + 4]; a5 += c->buf[i + 5];
        a6 += c->buf[i + 6]; a7 += c->buf[i + 7];
    }
    g_sink = ((a0 + a1) + (a2 + a3)) + ((a4 + a5) + (a6 + a7));
}

/* XOR over the same bytes read as u64: 1-cycle latency and associative, so
 * nothing binds but the load ports. This is the closest thing here to a pure
 * read-bandwidth measurement. */
static void run_ref_xor(void* p) {
    RefCtx*   c = (RefCtx*)p;
    const u8* q = (const u8*)c->buf;
    u64       acc = 0;
    for (u64 i = 0; i < c->n / 2; i++) {
        u64 v;
        memcpy(&v, q + i * sizeof v, sizeof v);
        acc ^= v;
    }
    g_sink_u = acc;
}

/* THE OLD REFERENCE STREAM. Kept, measured, printed -- and NOT a
 * denominator. It reports f32-add latency (~7 GB/s here, unmoved by -O),
 * which is roughly 2.15x under this box's real read bandwidth. Two reasons
 * it stays: it is a cheap canary for FP-latency changes, and it is the
 * conversion key that lets pre-2026-08-03 %ref figures be re-interpreted
 * instead of merely discarded. */
static void run_ref_serial(void* p) {
    RefCtx* c = (RefCtx*)p;
    f32 acc = 0.0f;
    for (u64 i = 0; i < c->n; i++) {
        acc += c->buf[i];
    }
    g_sink = acc;
}

/* ---- op contexts ---- */

typedef struct {
    const GgufTensor* w;
    const f32*        x;
    f32*              y;
    u64               n_in;
    u64               n_out;
    void*             aq;   /* M3 activation-quant scratch, owned by caller */
} MatvecCtx;

static void run_matvec(void* p) {
    MatvecCtx* c = (MatvecCtx*)p;
    matvec(c->w, c->x, c->n_in, c->y, c->n_out, c->aq);
}

typedef struct {
    const void* row;
    const f32*  x;
    u64         n;
} DotCtx;

static void run_dot_q8_0(void* p) {
    DotCtx* c = (DotCtx*)p;
    g_sink = vec_dot_q8_0_f32(c->row, c->x, c->n);
}

typedef struct {
    const void* row;
    f32*        out;
    u64         n;
} DequantCtx;

static void run_dequant_q8_0(void* p) {
    DequantCtx* c = (DequantCtx*)p;
    dequant_row_q8_0(c->row, c->n, c->out);
}

typedef struct {
    const f32* x;
    const f32* w;
    f32*       y;
    u64        n;
} RmsCtx;

static void run_rmsnorm(void* p) {
    RmsCtx* c = (RmsCtx*)p;
    rmsnorm(c->x, c->w, c->n, 1e-6f, c->y);
}

typedef struct {
    f32* v;
    u64  head_dim;
} RopeCtx;

static void run_rope(void* p) {
    RopeCtx* c = (RopeCtx*)p;
    rope_neox(c->v, c->head_dim, 1024, 1000000.0f, NULL);
}

typedef struct {
    f32* x;
    u64  n;
} SoftmaxCtx;

static void run_softmax(void* p) {
    SoftmaxCtx* c = (SoftmaxCtx*)p;
    softmax(c->x, c->n);
}

typedef struct {
    const f32* g;
    const f32* u;
    f32*       h;
    u64        n;
} SwigluCtx;

static void run_swiglu(void* p) {
    SwigluCtx* c = (SwigluCtx*)p;
    swiglu(c->g, c->u, c->n, c->h);
}

typedef struct {
    const f32* logits;
    u64        n;
} ArgmaxCtx;

static void run_argmax(void* p) {
    ArgmaxCtx* c = (ArgmaxCtx*)p;
    g_sink = (f32)argmax(c->logits, c->n);
}

/* ---- reporting ---- */

static double g_ref_gbs;   /* same-run reference stream, set before any row */

/* ---- machine-readable capture (--jsonl) ----
 *
 * ADDITIVE BY DESIGN: --jsonl changes not one character of the human table.
 * It captures each row as it is printed and emits a single JSON object as the
 * LAST line, so a consumer takes the final line and a human still reads the
 * same output they always did. The alternative -- guarding twenty printf
 * sites behind a mode flag -- would have churned every line of a freshly
 * verified reporting path to add a feature that needs none of them changed.
 *
 * This exists because `bench/history.jsonl` is a STANDING requirement (spec
 * "Perf regression tracking"; forward note "history.jsonl discipline"): every
 * green commit touching a hot path appends a row, and regressions are caught
 * by diffing history rather than by remembering. A format that a human must
 * retype into JSON would not survive that cadence. */
typedef struct {
    const char* op;
    char        shape[32];
    u64         bytes;
    Timing      t;
} CapturedRow;

#define BENCH_MAX_CAPTURED 32u

static int         g_jsonl;
static CapturedRow g_captured[BENCH_MAX_CAPTURED];
static u32         g_captured_n;

static void row(const char* op, const char* shape, u64 bytes, Timing t) {
    double g   = bench_gbs(bytes, t.med_ms);
    double pct = (g_ref_gbs > 0.0) ? (100.0 * g / g_ref_gbs) : 0.0;
    printf("  %-22s %-18s %10.1f %9.1f %9.1f %8.2f %7.1f%%  %6u\n",
           op, shape, t.med_ms * 1000.0, t.min_ms * 1000.0, t.max_ms * 1000.0,
           g, pct, t.reps);

    if (g_jsonl) {
        if (g_captured_n >= BENCH_MAX_CAPTURED) {
            /* Silently dropping rows would make history.jsonl quietly
             * incomplete, which is worse than not writing it at all. */
            fatal("bench: --jsonl capture overflow (%u rows, cap %u) -- raise "
                  "BENCH_MAX_CAPTURED",
                  g_captured_n + 1u, BENCH_MAX_CAPTURED);
        }
        CapturedRow* c = &g_captured[g_captured_n++];
        c->op    = op;
        c->bytes = bytes;
        c->t     = t;
        snprintf(c->shape, sizeof(c->shape), "%s", shape);
    }
}

/* One JSON object on one line: the raw MEASUREMENTS only. Provenance (commit,
 * binary hash, box state, cross-run medians) is deliberately NOT here -- this
 * process cannot know its own git commit, and a benchmark that guesses its
 * provenance writes confident falsehoods into a file whose entire purpose is
 * historical comparison. bench/append_history.py supplies that layer. */
u64 bench_json_escape(const char* in, char* out, u64 cap) {
    static const char HEX[] = "0123456789abcdef";
    u64               w     = 0;

    /* Writes `n` bytes only if they fit WITH the NUL; otherwise fatal. The
     * check is done before every write rather than once up front, because
     * the expansion factor depends on the input's contents. */
#define PUT(n)                                                                \
    do {                                                                      \
        if (w + (n) + 1u > cap) {                                             \
            fatal("bench: bench_json_escape -- need more than %llu bytes to " \
                  "escape a %llu-byte string; use BENCH_JSON_ESCAPE_MAX",     \
                  (unsigned long long)cap, (unsigned long long)strlen(in));   \
        }                                                                     \
    } while (0)

    for (const u8* p = (const u8*)in; *p; p++) {
        const char* esc = NULL;
        switch (*p) {
        case '"':  esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\b': esc = "\\b";  break;
        case '\f': esc = "\\f";  break;
        case '\n': esc = "\\n";  break;
        case '\r': esc = "\\r";  break;
        case '\t': esc = "\\t";  break;
        default:   break;
        }
        if (esc != NULL) {
            PUT(2);
            out[w++] = esc[0];
            out[w++] = esc[1];
        } else if (*p < 0x20) {
            /* Every other control character. Bytes >= 0x80 are passed
             * through untouched: they are UTF-8 continuation bytes of a path
             * the shell already gave us, and re-encoding them would corrupt
             * a non-ASCII filename rather than protect anything. */
            PUT(6);
            out[w++] = '\\';
            out[w++] = 'u';
            out[w++] = '0';
            out[w++] = '0';
            out[w++] = HEX[(*p >> 4) & 0xF];
            out[w++] = HEX[*p & 0xF];
        } else {
            PUT(1);
            out[w++] = (char)*p;
        }
    }
#undef PUT
    out[w] = '\0';
    return w;
}

typedef struct {
    double gbs;
    Timing t;
} RefResult;

static void emit_jsonl(const char* model_path, double ref_gbs,
                       RefResult split8, RefResult xor_u64, RefResult serial) {
    /* The model path is the only externally-supplied string in this object;
     * `op` is an internal literal and `shape` is snprintf'd from integers.
     * Both are escaped anyway -- the cost is nothing, and "safe because of
     * where it comes from" is exactly the reasoning that let the unescaped
     * path ship in the first place. */
    u64   cap = BENCH_JSON_ESCAPE_MAX(strlen(model_path));
    char* esc = (char*)xmalloc((size_t)cap);
    bench_json_escape(model_path, esc, cap);

    /* The build flags are a compile-time literal, but they are escaped like
     * any other string: they contain no JSON metacharacters today, and
     * "safe because of where it comes from" is precisely the reasoning that
     * let the unescaped model path ship. */
    u64   fcap = BENCH_JSON_ESCAPE_MAX(strlen(STOKE_BUILD_CFLAGS));
    char* fesc = (char*)xmalloc((size_t)fcap);
    bench_json_escape(STOKE_BUILD_CFLAGS, fesc, fcap);

    /* ref_gbs is the denominator (max of the two fast variants); each
     * variant is also recorded whole so a future reader can re-derive the
     * choice, and serial_f32 is recorded so pre-2026-08-03 rows remain
     * convertible. ref_med_ms/min/max/reps describe the DENOMINATOR's
     * timing, which is what they meant before the split. */
    printf("{\"kind\":\"ops\",\"model\":\"%s\",\"build_cflags\":\"%s\","
           "\"ref_gbs\":%.4f,\"ref_gbs_split8\":%.4f,\"ref_gbs_xor\":%.4f,"
           "\"ref_gbs_serial\":%.4f,"
           "\"ref_med_ms\":%.4f,\"ref_min_ms\":%.4f,\"ref_max_ms\":%.4f,"
           "\"ref_reps\":%u,\"ops\":[",
           esc, fesc, ref_gbs, split8.gbs, xor_u64.gbs, serial.gbs,
           (split8.gbs >= xor_u64.gbs ? split8.t : xor_u64.t).med_ms,
           (split8.gbs >= xor_u64.gbs ? split8.t : xor_u64.t).min_ms,
           (split8.gbs >= xor_u64.gbs ? split8.t : xor_u64.t).max_ms,
           (split8.gbs >= xor_u64.gbs ? split8.t : xor_u64.t).reps);
    free(esc);
    free(fesc);

    for (u32 i = 0; i < g_captured_n; i++) {
        const CapturedRow* c   = &g_captured[i];
        double             g   = bench_gbs(c->bytes, c->t.med_ms);
        double             pct = (ref_gbs > 0.0) ? (100.0 * g / ref_gbs) : 0.0;
        /* `op` is a pointer, so it gets a fixed generous bound rather than a
         * sizeof (which would size the pointer); `shape` is a real array.
         * bench_json_escape fatals rather than truncates if an op name ever
         * outgrows this -- the longest today is 16 characters. */
        char op[BENCH_JSON_ESCAPE_MAX(48u)];
        char sh[BENCH_JSON_ESCAPE_MAX(sizeof c->shape)];
        bench_json_escape(c->op, op, sizeof op);
        bench_json_escape(c->shape, sh, sizeof sh);
        printf("%s{\"op\":\"%s\",\"shape\":\"%s\",\"bytes\":%llu,"
               "\"med_us\":%.3f,\"min_us\":%.3f,\"max_us\":%.3f,"
               "\"gbs\":%.4f,\"pct_ref\":%.3f,\"reps\":%u}",
               i ? "," : "", op, sh, (unsigned long long)c->bytes,
               c->t.med_ms * 1000.0, c->t.min_ms * 1000.0,
               c->t.max_ms * 1000.0, g, pct, c->t.reps);
    }
    printf("]}\n");
}

static void header(void) {
    printf("  %-22s %-18s %10s %9s %9s %8s %8s  %6s\n",
           "op", "shape", "med us", "min us", "max us", "GB/s", "%ref",
           "reps");
    printf("  %-22s %-18s %10s %9s %9s %8s %8s  %6s\n",
           "----------------------", "------------------", "----------",
           "---------", "---------", "--------", "--------", "------");
}

/* Faults every page of a tensor into residency. Decision 1.
 *
 * ONE TOUCH PER PAGE, not per byte. The goal is page-cache residency, and a
 * single read anywhere in a 4 KiB page faults the whole page in -- so reading
 * every byte does 4096x the work for identical effect. That is not merely
 * wasteful: token_embd.weight alone is ~400 MB, and a byte-at-a-time volatile
 * loop over it (volatile forbids vectorization, by design) turns the warm-up
 * into its own multi-second cost, which is a strange thing for the step whose
 * entire job is to stop slow I/O from contaminating a measurement.
 *
 * The final byte is touched explicitly because nbytes is not generally a
 * multiple of the page size, and the last partial page is exactly the one a
 * stride loop skips.
 *
 * volatile is load-bearing: without it this whole function is dead code and
 * -O1 may delete it, leaving a harness that still prints "warmed" while
 * measuring cold faults. */
#define BENCH_PAGE_BYTES 4096u

static void warm_tensor(const GgufTensor* t) {
    const volatile u8* p = (const volatile u8*)t->data;
    u32 acc = 0;
    if (t->nbytes == 0) {
        return;
    }
    for (u64 i = 0; i < t->nbytes; i += BENCH_PAGE_BYTES) {
        acc += p[i];
    }
    acc += p[t->nbytes - 1];
    g_sink = (f32)acc;
}

static const GgufTensor* need(const GgufFile* f, const char* name) {
    return gguf_tensor_by_name(f, name);   /* fatal inside if absent */
}

/* One projection row of the table: matvec over a real weight tensor. */
static void bench_proj(const GgufFile* f, const char* tensor_name,
                       const char* label, const f32* x_pool, f32* y_pool,
                       u32 reps_override) {
    const GgufTensor* w = need(f, tensor_name);
    if (w->n_dims < 2) {
        fatal("bench: %s has n_dims=%u, expected >= 2", tensor_name,
              w->n_dims);
    }
    u64 n_in  = w->dims[0];
    u64 n_out = w->dims[1];

    /* The integer core quantizes the activation inside every matvec call, so
     * that cost is measured here rather than hidden -- it is genuinely part
     * of what a token pays. Allocated per projection because n_in varies and
     * this is setup code, not a timed region. */
    /* ▶▶ THIS BUFFER WAS SIZED FOR Q8_0 ONLY AND OVERFLOWED ON EVERY K-QUANT
     * PROJECTION, crashing `bench --ops` with STATUS_HEAP_CORRUPTION on the
     * Q4_K_M model. Found 2026-08-15; bisecting the archived binaries shows it
     * back to the m3 gate archive, so it has been broken for two milestones.
     *
     * A K-quant matvec quantizes the activation to Q8_K (256 elements -> 292
     * bytes), not Q8_0 (32 -> 34). At n_in=2560 that is 2,920 bytes written
     * into a 2,720-byte allocation -- a 200-byte overflow every call.
     *
     * It survived because `bench --ops` is not in the test matrix: `make test`
     * runs tests/test_*.c, and test_bench.c exercises this file's internals
     * rather than the end-to-end mode against a real model. A harness nobody
     * runs is a harness nobody notices is broken -- and this one is the
     * instrument the ruling's C-SLOW branch prescribes for attribution.
     *
     * Sized for the LARGER of the two formats rather than dispatched on the
     * weight type: the cost is a few hundred bytes of setup allocation, and it
     * cannot go stale the next time a quant format is added. */
    u64 aq_q8_0 = (n_in / KERNELS_Q8_0_BLOCK_ELEMS) * KERNELS_Q8_0_BLOCK_BYTES;
    u64 aq_q8_k = (n_in / KERNELS_Q8_K_BLOCK_ELEMS) * KERNELS_Q8_K_BLOCK_BYTES;
    u64 aq_bytes = aq_q8_0 > aq_q8_k ? aq_q8_0 : aq_q8_k;
    void* aq = xmalloc((size_t)aq_bytes);

    MatvecCtx c = { w, x_pool, y_pool, n_in, n_out, aq };
    Timing    t = time_op(run_matvec, &c, reps_override);

    char shape[32];
    snprintf(shape, sizeof(shape), "%llu x %llu",
             (unsigned long long)n_in, (unsigned long long)n_out);
    /* Weight bytes dominate; the f32 operands are counted for honesty but
     * are three orders of magnitude smaller. */
    row(label, shape, w->nbytes + (n_in + n_out) * sizeof(f32), t);
    free(aq);
}

void bench_ops(const char* model_path, u32 reps_override, int jsonl) {
    g_jsonl      = jsonl;
    g_captured_n = 0;

    /* ▶▶ THIS THREAD IS PERFORMANCE WORK, AND SAYING SO IS NOT OPTIONAL HERE.
     * Everything below is timed on THIS thread -- the pool is deliberately
     * inert so these rows stay comparable to the M3 ones -- so `pool_start`,
     * which is where every other path picks up the 2026-08-17 EcoQoS opt-out,
     * is never called. That left the one instrument whose job is catching
     * regressions as the one thread Windows could park on an efficiency core,
     * and on 2026-08-28 it fabricated a 3x regression across all 15 ops:
     * attn_q 1020.9 -> 3069.9 us, and rmsnorm 1.6 -> 7.9 on an elementwise
     * scan no milestone since M3 has touched.
     *
     * It is invisible to every guard the ledger has, because a throttled run
     * is not an unstable one -- it is consistently slow, so the spread checks
     * pass -- and `ref_gbs` barely moves, the reference stream being
     * memory-bound. Opting out recovers 3.25x and lands the ops ON their M3
     * values, which is what says the code was never the problem.
     *
     * Before the model is opened, so the whole run including load is covered. */
    pool_prefer_performance_here();

    GgufFile* f = gguf_open(model_path);

    /* Shapes come from the file, never from a constant: the whole point is
     * that these are the REAL model's dimensions. */
    const GgufTensor* embd = need(f, "token_embd.weight");
    const GgufTensor* q    = need(f, "blk.0.attn_q.weight");
    const GgufTensor* ffn  = need(f, "blk.0.ffn_gate.weight");
    u64 n_embd  = q->dims[0];
    u64 n_vocab = embd->dims[1];
    u64 n_ff    = ffn->dims[1];

    printf("stoke bench --ops\n");
    printf("  model    : %s\n", model_path);
    printf("  n_embd   : %llu\n", (unsigned long long)n_embd);
    printf("  n_ff     : %llu\n", (unsigned long long)n_ff);
    printf("  n_vocab  : %llu\n", (unsigned long long)n_vocab);
    printf("\n");

    /* ---- reference stream, BEFORE anything else (Decision 2) ---- */
    u64  ref_n   = BENCH_REF_BYTES / sizeof(f32);
    f32* ref_buf = (f32*)xmalloc((size_t)ref_n * sizeof(f32));
    for (u64 i = 0; i < ref_n; i++) {
        ref_buf[i] = (f32)(i & 0xFF);
    }
    RefCtx rc       = { ref_buf, ref_n };
    u32    ref_reps = reps_override ? 3u : 0u;
    u64    ref_bytes = ref_n * sizeof(f32);

    Timing rt_split8 = time_op(run_ref_split8, &rc, ref_reps);
    Timing rt_xor    = time_op(run_ref_xor, &rc, ref_reps);
    Timing rt_serial = time_op(run_ref_serial, &rc, ref_reps);

    double split8_gbs = bench_gbs(ref_bytes, rt_split8.med_ms);
    double xor_gbs    = bench_gbs(ref_bytes, rt_xor.med_ms);
    double serial_gbs = bench_gbs(ref_bytes, rt_serial.med_ms);

    g_ref_gbs = bench_ref_denominator(split8_gbs, xor_gbs);

    printf("  REFERENCE STREAMS (this run, this box -- %u MB buffer)\n",
           BENCH_REF_BYTES / (1024u * 1024u));
    printf("    split8_f32  (8 indep. f32 chains) : %.2f GB/s"
           "  (med %.2f ms, min %.2f, max %.2f)\n",
           split8_gbs, rt_split8.med_ms, rt_split8.min_ms, rt_split8.max_ms);
    printf("    xor_u64     (load-port bound)     : %.2f GB/s"
           "  (med %.2f ms, min %.2f, max %.2f)\n",
           xor_gbs, rt_xor.med_ms, rt_xor.min_ms, rt_xor.max_ms);
    printf("    -> %%ref DENOMINATOR = max of those : %.2f GB/s\n", g_ref_gbs);
    printf("\n");
    printf("    serial_f32  (DIAGNOSTIC, NOT the denominator) : %.2f GB/s\n",
           serial_gbs);
    printf("      f32-add LATENCY, not bandwidth -- it cannot vectorize at any\n");
    printf("      -O level. It WAS the denominator until 2026-08-03, so every\n");
    printf("      %%ref recorded before that date is ~%.2fx too high a ratio.\n",
           (serial_gbs > 0.0) ? (g_ref_gbs / serial_gbs) : 0.0);
    printf("    forward-note spec ceiling : %.1f GB/s -- CONTEXT ONLY, and ~4x\n",
           BENCH_SPEC_CEILING_GBS);
    printf("      wrong for this box, which is why the denominator is measured.\n");
    printf("    read the %%ref column, not GB/s, when the box is not quiesced.\n");
    printf("    %%ref is share of READ BANDWIDTH, not of what the op could reach:\n");
    printf("      llama.cpp's own VNNI decode reaches ~68%% of it, 1 thread pinned;\n");
    printf("      stoke's scalar -O3 ~32%%. Re-measure that referent in THIS\n");
    printf("      session before citing it -- it read 1.26 and 2.46 tok/s hours\n");
    printf("      apart on 2026-08-03 under an identical command.\n");
    printf("\n");

    /* ---- warm every tensor we are about to time (Decision 1) ---- */
    warm_tensor(embd);
    for (u64 i = 0; i < gguf_tensor_count(f); i++) {
        const GgufTensor* t = gguf_tensor(f, i);
        if (strncmp(t->name, "blk.0.", 6) == 0) {
            warm_tensor(t);
        }
    }

    /* ---- scratch ---- */
    u64  x_len = (n_ff > n_embd ? n_ff : n_embd);
    u64  y_len = (n_vocab > n_ff ? n_vocab : n_ff);
    f32* x     = (f32*)xmalloc((size_t)x_len * sizeof(f32));
    f32* x2    = (f32*)xmalloc((size_t)x_len * sizeof(f32));
    f32* y     = (f32*)xmalloc((size_t)y_len * sizeof(f32));
    /* ▶ THE CASTS TO i64 ARE LOAD-BEARING, and their absence was a real bug
     * that shipped in K1 and survived until M3's integer core caught it.
     *
     * `i` is u64, so `(i % 97) - 48` is UNSIGNED arithmetic: whenever
     * i % 97 < 48 it wraps to ~1.8e19 instead of going negative, and the
     * pool filled with values around 1.8e17 rather than the intended
     * [-0.48, 0.48].
     *
     * M2's f32 matvec never noticed -- a benchmark times its kernel, it does
     * not check the numbers, and large-but-normal floats cost exactly what
     * small ones do. The integer core is what made it visible: quantizing an
     * activation block whose absmax is 1.8e17 gives a scale of 1.5e15, and
     * narrowing THAT to f16 saturates to inf, which the dot kernel refuses.
     *
     * Worth stating plainly: a harness that only measures time can carry a
     * value bug indefinitely, because nothing it reports depends on the
     * values being right. It took a kernel that cares about magnitude to
     * surface it. */
    for (u64 i = 0; i < x_len; i++) {
        x[i]  = 0.01f * (f32)((i64)(i % 97) - 48);
        x2[i] = 0.01f * (f32)((i64)(i % 89) - 44);
    }
    /* Cheap tripwire for exactly the class of mistake above: if a future
     * edit reintroduces unsigned wraparound, or any other way of filling
     * this pool with nonsense, fail here naming the value rather than deep
     * inside a kernel that can only report a symptom. */
    for (u64 i = 0; i < x_len; i++) {
        if (!(x[i] >= -1.0f && x[i] <= 1.0f) ||
            !(x2[i] >= -1.0f && x2[i] <= 1.0f)) {
            fatal("bench: activation pool value out of range at i=%llu "
                  "(x=%g, x2=%g) -- expected [-1,1]; check for unsigned "
                  "wraparound in the fill expression",
                  (unsigned long long)i, (double)x[i], (double)x2[i]);
        }
    }
    for (u64 i = 0; i < y_len; i++) {
        y[i] = 0.0f;
    }

    printf("  PROJECTIONS (bandwidth-bound -- read GB/s and %%ref)\n");
    header();
    bench_proj(f, "blk.0.attn_q.weight",      "matvec attn_q",   x, y, reps_override);
    bench_proj(f, "blk.0.attn_k.weight",      "matvec attn_k",   x, y, reps_override);
    bench_proj(f, "blk.0.attn_v.weight",      "matvec attn_v",   x, y, reps_override);
    bench_proj(f, "blk.0.attn_output.weight", "matvec attn_out", x, y, reps_override);
    bench_proj(f, "blk.0.ffn_gate.weight",    "matvec ffn_gate", x, y, reps_override);
    bench_proj(f, "blk.0.ffn_up.weight",      "matvec ffn_up",   x, y, reps_override);
    bench_proj(f, "blk.0.ffn_down.weight",    "matvec ffn_down", x, y, reps_override);
    /* The logits matvec is culprit #1 on the forward note's ranked list and
     * is by far the largest single op in a token -- it gets its own line and
     * should be read first. */
    bench_proj(f, "token_embd.weight",        "matvec LOGITS",   x, y, reps_override);
    printf("\n");

    printf("  PRIMITIVES\n");
    header();
    /* ▶▶ THE Q8_0 PRIMITIVES GET A SYNTHESISED ROW, NOT A BORROWED TENSOR.
     * They used to be handed `q->data` -- blk.0.attn_q.weight -- which is
     * Q8_0 only if the loaded model happens to be Q8_0. Point the bench at
     * Q4_K_M and the kernel correctly refuses its own input:
     *
     *   fatal: vec_dot_q8_0_f32 -- block 34 scale decodes to inf/nan
     *
     * and that fatal took the ENTIRE ELEMENTWISE SECTION down with it -- the
     * rmsnorm/rope/softmax/swiglu numbers, which are exactly the non-matvec
     * attribution this instrument exists to provide. Same root cause as the
     * activation-scratch overflow fixed above: a harness written in M3
     * against a Q8_0 model, never revisited when K-quants arrived.
     *
     * A primitive benchmark measures the KERNEL. Its cost must not depend on
     * which quant mix the loaded model happens to carry, so the row is built
     * here with a sane f16 scale and quants spanning the i8 range. */
    u64 q80_blocks = n_embd / KERNELS_Q8_0_BLOCK_ELEMS;
    u8* q80_row = (u8*)xmalloc((size_t)q80_blocks * KERNELS_Q8_0_BLOCK_BYTES);
    for (u64 b = 0; b < q80_blocks; b++) {
        u8* blk = q80_row + b * KERNELS_Q8_0_BLOCK_BYTES;
        u16 h = f32_to_f16(0.0078125f); /* 1/128 -- a sane block scale */
        memcpy(blk, &h, sizeof h);
        for (u32 k = 0; k < KERNELS_Q8_0_BLOCK_ELEMS; k++) {
            blk[2 + k] =
                (u8)(i8)((i32)((b * 31u + k * 17u) % 255u) - 127);
        }
    }
    {
        DotCtx c = { q80_row, x, n_embd };
        Timing t = time_op(run_dot_q8_0, &c, reps_override);
        char s[32];
        snprintf(s, sizeof(s), "n=%llu", (unsigned long long)n_embd);
        row("vec_dot_q8_0_f32", s,
            (n_embd / KERNELS_Q8_0_BLOCK_ELEMS) * KERNELS_Q8_0_BLOCK_BYTES
                + n_embd * sizeof(f32), t);
    }
    {
        DequantCtx c = { q80_row, y, n_embd };
        Timing     t = time_op(run_dequant_q8_0, &c, reps_override);
        char       s[32];
        snprintf(s, sizeof(s), "n=%llu", (unsigned long long)n_embd);
        row("dequant_row_q8_0", s,
            (n_embd / KERNELS_Q8_0_BLOCK_ELEMS) * KERNELS_Q8_0_BLOCK_BYTES
                + n_embd * sizeof(f32), t);
    }
    free(q80_row);
    printf("\n");

    printf("  ELEMENTWISE (cache-resident -- read us, NOT GB/s)\n");
    header();
    {
        RmsCtx c = { x, x2, y, n_embd };
        Timing t = time_op(run_rmsnorm, &c, reps_override);
        char   s[32];
        snprintf(s, sizeof(s), "n=%llu", (unsigned long long)n_embd);
        row("rmsnorm", s, n_embd * 3u * sizeof(f32), t);
    }
    {
        u64    head_dim = 128;
        RopeCtx c = { y, head_dim };
        Timing  t = time_op(run_rope, &c, reps_override);
        char    s[32];
        snprintf(s, sizeof(s), "head_dim=%llu",
                 (unsigned long long)head_dim);
        row("rope_neox", s, head_dim * 2u * sizeof(f32), t);
    }
    {
        /* Softmax over a mid-length attention row: the shape it actually
         * sees in a decode step at a realistic context. */
        u64        n = 1024;
        SoftmaxCtx c = { y, n };
        Timing     t = time_op(run_softmax, &c, reps_override);
        char       s[32];
        snprintf(s, sizeof(s), "n=%llu (ctx row)", (unsigned long long)n);
        row("softmax", s, n * 2u * sizeof(f32), t);
    }
    {
        SwigluCtx c = { x, x2, y, n_ff };
        Timing    t = time_op(run_swiglu, &c, reps_override);
        char      s[32];
        snprintf(s, sizeof(s), "n=%llu", (unsigned long long)n_ff);
        row("swiglu", s, n_ff * 3u * sizeof(f32), t);
    }
    {
        ArgmaxCtx c = { y, n_vocab };
        Timing    t = time_op(run_argmax, &c, reps_override);
        char      s[32];
        snprintf(s, sizeof(s), "n=%llu (vocab)",
                 (unsigned long long)n_vocab);
        row("argmax", s, n_vocab * sizeof(f32), t);
    }
    printf("\n");

    printf("  Reading this table (forward note's ranked culprits):\n");
    printf("    * %%ref near 100  -> bandwidth-bound; SIMD will not help,\n");
    printf("                        parallelism and layout will.\n");
    printf("    * %%ref far below -> UNEXPLAINED, not automatically headroom.\n");
    printf("                        A real kernel does not reach a read ceiling:\n");
    printf("                        llama's VNNI decode sits at ~68%% (1 thread,\n");
    printf("                        pinned), stoke's scalar -O3 at ~32%%. Rank an\n");
    printf("                        op against a llama referent measured in THIS\n");
    printf("                        session, never against 100%% and never against\n");
    printf("                        a figure quoted from another day.\n");
    printf("    * matvec LOGITS is culprit #1 -- largest single op per token.\n");
    printf("    * max >> med     -> interference during the run, not a slow\n");
    printf("                        kernel. Re-run on a quiesced box.\n");

    if (g_jsonl) {
        RefResult r_split8 = { split8_gbs, rt_split8 };
        RefResult r_xor    = { xor_gbs, rt_xor };
        RefResult r_serial = { serial_gbs, rt_serial };
        emit_jsonl(model_path, g_ref_gbs, r_split8, r_xor, r_serial);
    }

    free(x);
    free(x2);
    free(y);
    free(ref_buf);
    gguf_close(f);
}

/* =====================================================================
 * `stoke bench --matvec-batch` -- THE BATCHED K-QUANT KERNEL, MEASURED
 * DIRECTLY, AND THE ACTIVATION-REUSE ABLATION.
 *
 * ▶▶ WHY THIS EXISTS, AND IT IS A RECORDED INSTRUMENT GAP BEING CLOSED.
 * The PROJECTIONS table above times `matvec` -- ONE sequence. Every kernel
 * change M4.5 and M5 have made (`STOKE_MINS_SIMD`, the `vpmulld` ablation)
 * lands in `vec_dot_q4_k_q8_k_xn_avx2`, which is reachable ONLY through
 * `matvec_batch` at n_seq > 1. Nothing in this file measured it, so every
 * kernel ratio this project has published is an END-TO-END PREFILL ratio
 * diluted by an unmeasured factor -- ~1.16x behind the 1.121x reported for
 * `vpmulld`, on an estimate nobody could check. This makes the kernel's own
 * rate directly readable.
 *
 * ▶▶ AND THE ABLATION IT WAS BUILT FOR. Two negative results (removing ~40% of
 * emitted instructions bought ~7%; deleting half the p01 uops bought 12.1%)
 * killed the front-end and port-throughput theories for a 3.22x gap to
 * llama.cpp, leaving a MEMORY hypothesis: per super-block this kernel reads
 * 144 B of weights against n_seq x 292 B of activations, and re-reads that
 * whole activation tile FOR EVERY OUTPUT ROW. At n_in 2560 with n_seq 16 that
 * is 45.6 KiB per row -- the edge of L1 -- and at n_in 9728 it is 173 KiB.
 *
 *   arm A  n_seq distinct activation-scratch buffers -- the real case.
 *   arm B  all n_seq scratch POINTERS aliased to ONE buffer. Identical
 *          instruction stream, identical load count, identical arithmetic;
 *          the ONLY difference is which cache lines the loads touch.
 *
 * ▶ THE ALIAS IS DONE IN THE CALLER, WHICH IS WHY THERE IS NO MUTANT BINARY.
 * Editing the kernel to read `arows[0]` would make the whole per-sequence body
 * loop-invariant and GCC would hoist it, crediting the ablation with 15/16 of
 * the work removed -- an ablation that measures its own compiler. Sixteen
 * pointers that happen to be equal cannot be proven equal at compile time, so
 * every load still issues. One binary, one code path, two inputs.
 *
 * ⚠ ARM B COMPUTES THE WRONG ANSWER BY CONSTRUCTION (every sequence reads the
 * last-quantized activation). That is ASSERTED below, not assumed: an arm that
 * agreed with A would mean the aliasing never took effect, and a 1.00x would be
 * one input measured twice. The fixture's own distinctness is asserted too --
 * if the activations did not differ from each other, BOTH checks would pass
 * vacuously, which is this project's recorded way of banking a green nothing.
 *
 * ▶ ARMS ALTERNATE WITHIN EACH CYCLE AND THE ORDER FLIPS PER CYCLE, so a box
 * warming across the run cannot charge one arm the warmer half. Being ONE
 * PROCESS also makes this immune to the code-layout artifact that forced the
 * `vpmulld` arms into equal-length build directories.
 * ===================================================================== */

typedef struct {
    const GgufTensor* w;
    const f32* const* x;
    u64               n_in;
    f32* const*       y;
    u64               n_out;
    void* const*      aq;
    u32               n_seq;
} BatchCtx;

/* ▶ --pad-ab (2026-09-16): the three arms of a cell stop being (real, alias,
 * null) and become (padded, UNPADDED, padded-again): the same distinct
 * buffers in every arm, and each arm sets vec.c's partial-group padding
 * threshold before it runs -- the default policy, 0 (never pad), the default
 * policy again.
 * The arms are bit-identical by design, which the power check below
 * ASSERTS instead of the alias mode's "B must differ". This exists because
 * the env-switched form of the same A/B (one process per arm) read up to 8%
 * apart on cells where the arms run IDENTICAL code: the per-process spread
 * of a 1.4 s process is the size of the effect being priced, and only an
 * interleave inside one process removes it. */
static int g_pad_ab = 0;

static void run_matvec_batch(void* p) {
    BatchCtx* c = (BatchCtx*)p;
    matvec_batch(c->w, c->x, c->n_in, c->y, c->n_out, c->aq, c->n_seq);
}

static void run_arm(BatchCtx* c, u32 arm) {
    if (g_pad_ab) {
        kernels_set_pad_tail(arm == 1u ? 0u : KERNELS_PAD_TAIL_AUTO);
    }
    run_matvec_batch(c);
}

/* Deterministic, and DIFFERENT PER SEQUENCE -- see the fixture note above.
 * The range is roughly a post-rmsnorm activation's; the integer core is
 * data-independent in timing, so this only has to be non-degenerate. */
static void fill_activation(f32* x, u64 n, u32 seed) {
    u32 s = seed * 2654435761u + 1u;
    for (u64 i = 0; i < n; i++) {
        s = s * 1664525u + 1013904223u;
        x[i] = ((f32)(s >> 8) / (f32)(1u << 23)) * 8.0f - 4.0f;
    }
}

/* ▶▶ THE TABLE PRINTS THE QUANT TYPE BECAUSE OMITTING IT COST A FINDING.
 * The first run of this instrument compared `ffn_gate` with `ffn_down` as
 * "identical FLOP, identical weight bytes, identical body count" and reported a
 * 6.5x gap. They are not comparable at all: in a Q4_K_M model `ffn_down` is
 * **Q6_K** -- 210 bytes per super-block against 144, and a different kernel
 * (`vec_dot_q6_k_q8_k_xn_avx2`). Nothing in the table said so, because a
 * fixture drawn BY NAME from a real model can differ in a property the
 * comparison depends on. A local copy of main.c's mapping rather than a shared
 * one: three lines here beats exporting a printing helper across a module
 * boundary for one caller. */
static const char* batch_type_name(u32 t) {
    switch (t) {
    case GGUF_GGML_TYPE_F32:  return "F32";
    case GGUF_GGML_TYPE_Q8_0: return "Q8_0";
    case GGUF_GGML_TYPE_Q4_K: return "Q4_K";
    case GGUF_GGML_TYPE_Q6_K: return "Q6_K";
    default: break;
    }
    return "?";
}

static int rows_differ(const f32* a, const f32* b, u64 n) {
    for (u64 i = 0; i < n; i++) {
        if (a[i] != b[i]) return 1;
    }
    return 0;
}

/* One (tensor, n_seq) cell: THREE arms, interleaved, order rotated per cycle.
 *
 * ▶▶ ARM C IS A NULL ARM AND IT EXISTS BECAUSE THE FIRST RUN'S CONTROL FIRED.
 * At n_seq == 1 there is nothing to alias -- `vec.c` routes to the solo worker
 * and both arms read one buffer -- so A/B must read 1.00. It read 1.038 on
 * `ffn_down` (2026-08-27), and the pre-registration's withdrawal condition 3
 * says no cell is readable until that is EXPLAINED rather than waved away.
 *
 * C is a SECOND SET OF DISTINCT BUFFERS: the identical computation to A at
 * different addresses. A/C therefore measures the harness's own floor --
 * allocation placement, page colouring, and run-to-run noise -- with the
 * physics held constant. **A/B only means something to the extent it exceeds
 * A/C**, and that is a measured floor rather than a band I chose.
 *
 * It also gives the cell a check in BOTH directions, which is what makes the
 * pair trustworthy: C must AGREE with A byte for byte (address changes alone
 * cannot change an answer) while B must DIFFER. An instrument where both hold
 * cannot be silently comparing one input with itself. */
static void batch_cell(const GgufTensor* w, const char* label, u32 n_seq,
                       u32 cycles, f32** x, f32** yA, f32** yB, f32** yC,
                       void** aqA, void** aqB, void** aqC) {
    u64 n_in  = w->dims[0];
    u64 n_out = w->dims[1];

    BatchCtx cA = { w, (const f32* const*)x, n_in, (f32* const*)yA, n_out,
                    (void* const*)aqA, n_seq };
    BatchCtx cB = { w, (const f32* const*)x, n_in, (f32* const*)yB, n_out,
                    (void* const*)(g_pad_ab ? aqA : aqB), n_seq };
    BatchCtx cC = { w, (const f32* const*)x, n_in, (f32* const*)yC, n_out,
                    (void* const*)aqC, n_seq };

    /* ---- the power checks, BEFORE anything is timed ---- */
    run_arm(&cA, 0u);
    run_arm(&cB, 1u);
    run_arm(&cC, 2u);
    if (rows_differ(yA[0], yC[0], n_out)) {
        fatal("bench --matvec-batch: the NULL arm disagreed with arm A -- the "
              "same computation at different addresses returned different "
              "numbers, so nothing in this table can be trusted");
    }
    if (g_pad_ab) {
        /* The padded and unpadded arms must agree on EVERY sequence -- a
         * padded copy that leaked into a real slot would show here, on the
         * real weights, before a single timing is taken. */
        for (u32 s = 0; s < n_seq; s++) {
            if (rows_differ(yA[s], yB[s], n_out)) {
                fatal("bench --matvec-batch --pad-ab: the UNPADDED arm "
                      "disagreed with the padded one on sequence %u -- the "
                      "padding changed an answer", s);
            }
        }
    }
    if (n_seq > 1u && !g_pad_ab) {
        if (!rows_differ(yA[0], yA[n_seq - 1u], n_out)) {
            fatal("bench --matvec-batch: the fixture is DEGENERATE -- sequence "
                  "0 and sequence %u produced identical output, so an aliasing "
                  "ablation over it could not show anything",
                  n_seq - 1u);
        }
        if (!rows_differ(yA[0], yB[0], n_out)) {
            fatal("bench --matvec-batch: arm B REPRODUCED arm A -- the alias "
                  "never took effect, and a 1.00x here would be one input "
                  "measured twice");
        }
    }

    double* sa = (double*)xmalloc((size_t)cycles * sizeof(double));
    double* sb = (double*)xmalloc((size_t)cycles * sizeof(double));
    double* sc = (double*)xmalloc((size_t)cycles * sizeof(double));
    u32     b_wins = 0, c_wins = 0;
    for (u32 c = 0; c < cycles; c++) {
        double ms[3], t0;
        /* THE ORDER ROTATES THROUGH ALL THREE POSITIONS. A box warms across a
         * cycle, so any fixed order charges one arm the warmer slot every
         * time -- and with three arms alternating is not enough to balance it. */
        static const u8 rot[3][3] = { {0, 1, 2}, {1, 2, 0}, {2, 0, 1} };
        const u8*       ord = rot[c % 3u];
        for (u32 k = 0; k < 3u; k++) {
            BatchCtx* ctx = (ord[k] == 0u) ? &cA : (ord[k] == 1u) ? &cB : &cC;
            t0 = now_ms();
            run_arm(ctx, ord[k]);
            ms[ord[k]] = now_ms() - t0;
        }
        sa[c] = ms[0];
        sb[c] = ms[1];
        sc[c] = ms[2];
        if (ms[1] < ms[0]) b_wins++;
        if (ms[2] < ms[0]) c_wins++;
    }
    /* bench_spread SORTS IN PLACE, so the pairing counts above are taken first
     * -- a median hides whether a win is consistent or is one lucky cycle. */
    BenchTiming ta = bench_spread(sa, cycles);
    BenchTiming tb = bench_spread(sb, cycles);
    BenchTiming tc = bench_spread(sc, cycles);

    u64    nb   = n_in / KERNELS_Q8_K_BLOCK_ELEMS;
    double actA = (double)nb * (double)KERNELS_Q8_K_BLOCK_BYTES * (double)n_seq;
    double flop = 2.0 * (double)n_in * (double)n_out * (double)n_seq;
    double gfA  = (ta.med_ms > 0.0) ? flop / (ta.med_ms * 1e6) : 0.0;

    printf("  %-10s %-5s %5llu x %-6llu %3u  %8.1f  %9.3f %9.3f %9.3f  %6.3f "
           "%6.3f  %7.2f   %u/%u %u/%u\n",
           label, batch_type_name(w->type), (unsigned long long)n_in,
           (unsigned long long)n_out, n_seq, actA / 1024.0, ta.med_ms,
           tb.med_ms, tc.med_ms,
           (tb.med_ms > 0.0) ? ta.med_ms / tb.med_ms : 0.0,
           (tc.med_ms > 0.0) ? ta.med_ms / tc.med_ms : 0.0, gfA,
           b_wins, cycles, c_wins, cycles);
    free(sa);
    free(sb);
    free(sc);
}

void bench_matvec_batch(const char* model_path, u32 cycles, u32 max_seqs,
                        const char* only, const char* seqs_list, int pad_ab) {
    pool_prefer_performance_here();
    g_pad_ab = pad_ab;
    if (cycles == 0u) cycles = 8u;
    if (max_seqs == 0u || max_seqs > KERNELS_BATCH_TILE) {
        max_seqs = KERNELS_BATCH_TILE;
    }
    /* ▶ --seqs-list: EXACT widths, in the order given (2026-09-16). The
     * doubling sweep below only ever visits 1, 2, 4, 8, 16, and the partial
     * group vec.c pads -- n_seq % 4 in {2, 3} past the first group -- lives at
     * 6, 7, 10, 11, 14, 15. An instrument that cannot reach the cells a change
     * lives in would price it at 1.00x and call that a null result. Parsed
     * strictly: every entry 1..KERNELS_BATCH_TILE, refused otherwise. */
    u32 list[KERNELS_BATCH_TILE];
    u32 n_list = 0;
    if (seqs_list != NULL) {
        const char* q = seqs_list;
        while (*q != 0) {
            char* end = NULL;
            long  v   = strtol(q, &end, 10);
            if (end == q || v <= 0 || v > (long)KERNELS_BATCH_TILE ||
                n_list >= KERNELS_BATCH_TILE) {
                fatal("stoke bench --matvec-batch: --seqs-list '%s' -- want "
                      "up to %u comma-separated widths in 1..%u",
                      seqs_list, KERNELS_BATCH_TILE, KERNELS_BATCH_TILE);
            }
            list[n_list++] = (u32)v;
            q = end;
            if (*q == ',') q++;
            else if (*q != 0) {
                fatal("stoke bench --matvec-batch: --seqs-list '%s' -- "
                      "unexpected '%c'", seqs_list, *q);
            }
        }
        if (n_list == 0u) {
            fatal("stoke bench --matvec-batch: --seqs-list is empty");
        }
    }

    GgufFile* f = gguf_open(model_path);
    /* ▶ THE LIST IS AN n_in AXIS, not a sample of interesting tensors.
     * `attn_q` and `ffn_gate` share n_in 2560 with very different n_out, which
     * separates "contraction length" from "row count"; `attn_out` sits at 4096
     * and `ffn_down` at 9728. The activation tile a row re-reads is a function
     * of n_in ALONE, so a hypothesis about it has to move along this axis. */
#define N_BATCH_TENSORS 4u
    const char* names[N_BATCH_TENSORS]  = {
        "blk.0.attn_q.weight", "blk.0.ffn_gate.weight",
        "blk.0.attn_output.weight", "blk.0.ffn_down.weight" };
    const char* labels[N_BATCH_TENSORS] = { "attn_q", "ffn_gate", "attn_out",
                                            "ffn_down" };
    /* ▶ --tensor RESTRICTS THE RUN TO ONE TENSOR, AND IT REMOVES TWO CONFOUNDS
     * AT ONCE, not just measurement order. The scratch buffers are sized to
     * `n_in_max` OVER THE TENSORS BEING RUN -- so in a four-tensor run the 16
     * activation regions are spaced 11 KB apart (ffn_down's size) even while
     * measuring a tensor that touches 2.9 KB of each. One tensor per process
     * packs them to their own size AND leaves nothing else in L3. */
    int sel[N_BATCH_TENSORS];
    u32 n_sel = 0;
    for (u32 i = 0; i < N_BATCH_TENSORS; i++) {
        sel[i] = (only == NULL) || (strcmp(only, labels[i]) == 0);
        if (sel[i]) n_sel++;
    }
    if (n_sel == 0u) {
        fatal("stoke bench --matvec-batch: --tensor '%s' matches none of "
              "attn_q, ffn_gate, attn_out, ffn_down", only);
    }

    u64 n_in_max = 0, n_out_max = 0;
    for (u32 i = 0; i < N_BATCH_TENSORS; i++) {
        if (!sel[i]) continue;
        const GgufTensor* w = need(f, names[i]);
        if (w->dims[0] > n_in_max)  n_in_max  = w->dims[0];
        if (w->dims[1] > n_out_max) n_out_max = w->dims[1];
    }
    u64 aq_bytes =
        (n_in_max / KERNELS_Q8_K_BLOCK_ELEMS) * KERNELS_Q8_K_BLOCK_BYTES;

    f32*  x[KERNELS_BATCH_TILE];
    f32*  yA[KERNELS_BATCH_TILE];
    f32*  yB[KERNELS_BATCH_TILE];
    f32*  yC[KERNELS_BATCH_TILE];
    void* aqA[KERNELS_BATCH_TILE];
    void* aqB[KERNELS_BATCH_TILE];
    void* aqC[KERNELS_BATCH_TILE];
    /* aq_shared is allocated INSIDE the same loop, at the same point in the
     * allocation sequence as every other scratch buffer. Hoisting it out put it
     * at a different offset and page colour from aqA[0], which is a plausible
     * source of exactly the ~4% the first run's N=1 control reported. */
    void* aq_shared = NULL;
    for (u32 s = 0; s < KERNELS_BATCH_TILE; s++) {
        x[s]   = (f32*)xmalloc((size_t)n_in_max * sizeof(f32));
        yA[s]  = (f32*)xmalloc((size_t)n_out_max * sizeof(f32));
        yB[s]  = (f32*)xmalloc((size_t)n_out_max * sizeof(f32));
        yC[s]  = (f32*)xmalloc((size_t)n_out_max * sizeof(f32));
        aqA[s] = xmalloc((size_t)aq_bytes);
        aqC[s] = xmalloc((size_t)aq_bytes);   /* the NULL arm: distinct again */
        if (s == 0u) aq_shared = xmalloc((size_t)aq_bytes);
        aqB[s] = aq_shared; /* <-- the entire ablation */
        fill_activation(x[s], n_in_max, s + 1u);
    }

    printf("stoke bench --matvec-batch\n");
    printf("  model   : %s\n", model_path);
    printf("  cycles  : %u per arm per cell, arms interleaved, order flipped "
           "each cycle\n",
           cycles);
    printf("  threads : 1 -- this file never starts the pool, so the ratio is "
           "the kernel's own\n");
    printf("\n");
    if (g_pad_ab) {
        printf("  ** --pad-ab: A = partial groups PADDED (the default policy), "
               "B = never padded, C = padded again (null).\n");
        printf("     Same buffers in every arm; A and B must agree byte for "
               "byte. A/B is padded-over-unpadded time: BELOW 1 means padding is faster.\n\n");
    }
    printf("  A = %u distinct activation buffers (the real case).\n", max_seqs);
    printf("  B = the same call with every activation pointer ALIASED to one "
           "buffer:\n");
    printf("      same loads, same arithmetic, ONE cache-resident working "
           "set.\n");
    printf("      *** B COMPUTES THE WRONG ANSWER BY CONSTRUCTION *** and each "
           "cell\n");
    printf("      refuses to run if it does not.\n");
    printf("  C = the NULL arm: a SECOND set of distinct buffers. Same "
           "computation as A\n");
    printf("      at different addresses -- it must AGREE with A byte for "
           "byte, and each\n");
    printf("      cell refuses to run if it does not. **A/C IS THE HARNESS'S "
           "OWN FLOOR**\n");
    printf("      (allocation placement, page colour, run-to-run noise), so "
           "A/B only\n");
    printf("      means something to the extent it EXCEEDS A/C.\n");
    printf("\n");
    printf("  A/B > 1 means the activation RE-READS cost time. A/B ~ A/C means "
           "they do not,\n");
    printf("  and the 3.22x kernel gap to llama.cpp is not this.\n");
    printf("\n");
    printf("  %-10s %-5s %-14s %3s  %8s  %9s %9s %9s  %6s %6s  %7s   %s\n",
           "tensor", "type", "n_in x n_out", "N", "act KiB", "A med ms",
           "B med ms", "C med ms", "A/B", "A/C", "A GF/s", "B won  C won");
    printf("  %-10s %-5s %-14s %3s  %8s  %9s %9s %9s  %6s %6s  %7s   %s\n",
           "----------", "-----", "--------------", "---", "--------",
           "---------", "---------", "---------", "------", "------",
           "-------", "-----  -----");

    for (u32 i = 0; i < N_BATCH_TENSORS; i++) {
        if (!sel[i]) continue;
        const GgufTensor* w = need(f, names[i]);
        warm_tensor(w);
        /* ▶ THE TYPE AND THE WEIGHT BYTES, ANNOUNCED BEFORE THE CELLS. Two
         * tensors are only comparable if these match, and reading it off the
         * table beats assuming it from the name -- which is the mistake this
         * instrument's first run actually made. */
        printf("  -- %s: %s, %llu x %llu, %llu super-blocks/row, %.1f MB\n",
               labels[i], batch_type_name(w->type),
               (unsigned long long)w->dims[0], (unsigned long long)w->dims[1],
               (unsigned long long)(w->dims[0] / KERNELS_Q8_K_BLOCK_ELEMS),
               (double)w->nbytes / 1e6);
        if (n_list > 0u) {
            for (u32 k = 0; k < n_list; k++) {
                batch_cell(w, labels[i], list[k], cycles, x, yA, yB, yC, aqA,
                           aqB, aqC);
            }
        } else {
            for (u32 n_seq = 1u; n_seq <= max_seqs; n_seq <<= 1) {
                batch_cell(w, labels[i], n_seq, cycles, x, yA, yB, yC, aqA,
                           aqB, aqC);
            }
        }
        printf("\n");
    }
    printf("  act KiB is the activation tile RE-READ FOR EVERY OUTPUT ROW in "
           "arm A:\n");
    printf("    n_seq * (n_in/%u) * %u bytes. Arm B's is that divided by "
           "n_seq.\n",
           KERNELS_Q8_K_BLOCK_ELEMS, KERNELS_Q8_K_BLOCK_BYTES);
    printf("  N=1 IS A DIFFERENT KERNEL -- vec.c routes n_seq==1 to the solo "
           "worker --\n");
    printf("    so its A/B is a CONTROL: there is nothing to alias and it must "
           "read ~1.00.\n");

    for (u32 s = 0; s < KERNELS_BATCH_TILE; s++) {
        free(x[s]);
        free(yA[s]);
        free(yB[s]);
        free(yC[s]);
        free(aqA[s]);
        free(aqC[s]);
    }
    free(aq_shared);
    gguf_close(f);
}
