/* src/model.h -- Qwen3 and Llama forward pass: config load, per-position and
 * batched forward, tied-head logits, and greedy/sampled generate.
 *
 * Contract (M2 op-spec design note, docs/superpowers/design-notes/
 * 2026-07-19-m2-op-spec-and-parity-protocol.md, sections 3/4/6, and
 * .superpowers/sdd/m2-probe-notes.md P3.3/P3.4):
 *   - model_open() reads the architecture's config keys (fatal if
 *     absent/wrong type/inconsistent -- e.g. value_length != key_length,
 *     head_count not divisible by head_count_kv), validates general.
 *     architecture ("qwen3" or "llama"), validates EVERY per-layer tensor's
 *     shape (and, for weight matrices, ggml type -- F32, Q8_0, Q4_K, or
 *     Q6_K) against the config-derived expectation, and resolves the
 *     tied-LM-head rule (use `output.weight` if present, else tie to
 *     `token_embd.weight`). Never returns NULL; any mismatch is a fatal()
 *     naming the tensor/key.
 *   - All activations f32; weights stay quantized in the mmap and are
 *     dequantized only inside kernels.h's matvec/dequant_row_q8_0 calls
 *     (or this file's own single-row embedding lookup, same rule) --
 *     never a materialized dequantized weight matrix.
 *   - Core scratch buffers are allocated at model_open() and grown on demand
 *     for batched decode/prefill; per-token decode does not allocate once sized.
 *   - Per-position, per-layer op order is EXACTLY ref_forward.py's
 *     Qwen3Ref.forward_position (the trust-order authority per the M2
 *     note section 9): rmsnorm(attn_norm) -> Q/K/V matvec -> per-head
 *     rmsnorm(q_norm/k_norm, qwen3 only) THEN rope (NEOX pairing for qwen3,
 *     NORM for llama) -> kv append via kv_write ->
 *     causal GQA attention (q-head h reads kv-head h/group; scores /
 *     sqrt(head_dim); softmax; weighted V sum) -> attn_output matvec ->
 *     residual add -> rmsnorm(ffn_norm) -> SwiGLU -> ffn_down -> residual
 *     add. After the last layer: output_norm rmsnorm -> tied matvec vs
 *     token_embd -> argmax (kernels.h's first-lowest-index tie rule).
 *   - Determinism: fixed accumulation order throughout (inherited from
 *     kernels.h's own contract; this file adds no reductions of its own
 *     beyond calling those kernels in a fixed sequence).
 *   - Every abort routes through fatal() (common.h).
 */
#ifndef STOKE_MODEL_H
#define STOKE_MODEL_H

#include "common.h"

#include "gguf.h"
#include "kv.h"
#include "sample.h" /* SampleParams, for model_generate_sampled */

#include <stdbool.h>

typedef struct Model Model;

/* Opens `path`, validates the full qwen3 config + tensor shape table, and
 * allocates every scratch buffer the forward pass will ever need. Keeps
 * its own GgufFile open for as long as the Model is (tensor data is
 * borrowed from the mmap -- see gguf.h's GgufTensor.data comment), so
 * model_close() is the only way to release it. Never returns NULL. */
Model* model_open(const char* path);
/* Opens from an already-parsed GgufFile, taking ownership of `f` (closes it on
 * error or in model_close) so callers like stoke_open only map the file once
 * (audit E-023). */
Model* model_open_gguf(GgufFile* f, const char* path);

/* Closes the owned GgufFile and frees every allocation. `m` may be NULL
 * (no-op). */
void model_close(Model* m);

/* ---- config accessors (read-only view of what model_open() validated) ---- */
u32 model_n_layer(const Model* m);
u32 model_n_embd(const Model* m);
u32 model_n_ff(const Model* m);
u32 model_n_head(const Model* m);
u32 model_n_head_kv(const Model* m);
u32 model_head_dim(const Model* m);
u32 model_max_ctx(const Model* m);   /* qwen3.context_length, clamped to 4096 */
u32 model_n_vocab(const Model* m);   /* token_embd.weight's row count */
f32 model_freq_base(const Model* m);
f32 model_eps(const Model* m);

/* Fatal (naming t->name) unless t->n_dims == n_dims_expected and, for
 * each i in [0, n_dims_expected), t->dims[i] == want[i]. This is exactly
 * the check model_open() runs for every one of the ~398 tensors it loads
 * (M2 op-spec section 3's expectation table) -- exposed publicly so
 * tests/test_model.c can drive it directly against a REAL tensor (any
 * qwen3 GGUF has one) with a deliberately wrong `want`, proving the
 * shape-validation fatal path names the tensor correctly. (This worker's
 * file ownership excludes the tests/data directory tree, so a synthetic
 * qwen3-shaped fixture isn't available for this specific proof -- this
 * accessor is the alternative that needed no new fixture.) */
void model_check_tensor_shape(const GgufTensor* t, u32 n_dims_expected,
                               const u64* want);

/* Top-(id, logit) entry for the --probe-pos waiver-protocol hook. */
typedef struct {
    u32 id;
    f32 logit;
} ModelProbeEntry;

/* One generation's wall-clock split, filled by model_generate.
 *
 * THE BOUNDARY IS STATED HERE BECAUSE A FIELD NAME IS NOT A BASIS. The
 * logits+argmax that yields the FIRST id consumes prefill's final hidden
 * state, so it is counted in prefill_ms -- exactly as llama.cpp's pp phase
 * ends by producing that token. decode_ms therefore covers only the loop
 * whose every iteration is one forward + logits + argmax, and n_decode is
 * the number of ids that loop produced (returned count - 1, so 0 when
 * generation stopped at the first id).
 *
 * n_decode / decode_ms is thus the SAME unit as llama-bench's `tg` rate and
 * is the figure the referent interleave compares. Dividing the returned
 * count by the total would mix a prompt-length-dependent term into a rate
 * that is supposed to be prompt-independent. */
typedef struct {
    double prefill_ms;
    double decode_ms;
    u32    n_prefill;
    u32    n_decode;
} ModelTiming;

/* Runs all n_layer transformer blocks for ONE position `pos`, given input
 * token `token_id`. Reads the previous positions' K/V and writes this
 * position's own K/V via kv_view for every layer (fatal if pos >=
 * kv_max_ctx(kv) or token_id >= model_n_vocab(m)). Writes the final
 * (post-last-layer, PRE-output-norm) hidden state into `x_out`
 * (caller-owned, model_n_embd(m) floats).
 *
 * If `dump_dir` is non-NULL, creates the directory if needed and writes
 * L00.f32..L{n_layer-1}.f32 into it -- the post-block hidden state after
 * each layer, raw f32, byte-compatible with ref_forward.py's
 * --dump-layers output (same content, same naming). All scratch memory
 * used is internal to `m` (allocated once at model_open); this call
 * performs no allocation. */
void model_forward_position(Model* m, Kv* kv, u32 token_id, u32 pos,
                             const char* dump_dir, f32* x_out);

/* How many times the attention heads have been handed to the worker pool.
 *
 * A TEST HOOK, and it is here rather than in the test because the condition it
 * reports is invisible from outside: "the same output at 1 and at 6 threads"
 * is equally true of a build that never dispatched at all. Process-global and
 * monotonic; a test takes the difference across the calls it cares about. */
u64 model_att_dispatch_count(void);

/* Attention units per pool claim (mirrors STOKE_ATT_CHUNK).
 *
 * A TEST HOOK, and it guards a path nothing else reaches. E1 dispatches the
 * whole batch's attention over a FLATTENED (sequence, unit) space, so a claim
 * can straddle two sequences and the worker has to walk it as per-sequence
 * segments. That only happens when the claim size does not divide the units one
 * sequence contributes -- which the default (1) never does, so the straddling
 * code is unreachable in the shipping configuration and would sit untested
 * while remaining reachable for anyone who tunes the knob. Its failure mode is
 * a worker indexing past its sequence's arrays into the neighbour's: valid
 * memory, plausible floats, silently wrong output. */
void model_att_set_chunk(u32 units);

/* Prompt positions that went through E3's BATCHED prefill rather than the
 * position-by-position path. The anti-vacuity counter for the chunked-prefill
 * test: "both widths write the same KV" is also true when the chunker never
 * engaged. Process-global and monotonic. */
u64 model_prefill_batch_rows(void);

/* Positions per prefill chunk (M5 E3). 1 = position-by-position, the pre-M5
 * path. Mirrors STOKE_PREFILL_CHUNK, and like it, refuses a value that is
 * neither 1 nor a whole number of KV blocks -- a chunk must end block-aligned
 * or the prefix cache cannot register what it produced (S-ALIGN).
 *
 * A TEST HOOK for the same reason model_att_set_gqa is one: E3's claim is that
 * chunking changes no arithmetic, and a test has to run both widths. CALL IT
 * AFTER model_open, which re-reads the environment. */
void model_set_prefill_chunk(u32 chunk);

/* Steps `n_seq` sequences by one position each, one Kv handle per sequence.
 *
 * Each sequence gets its OWN SeqScratch, so nothing they compute can reach
 * each other -- that is what makes batch-composition independence possible
 * at all, and it is checked by test_model.c's interleaved-identity test.
 *
 * The bar (ROADMAP section M4): every sequence's x_out must be BIT-IDENTICAL
 * to what model_forward_position would have written for it alone, whatever N
 * is and wherever it sits in the batch.
 *
 * ▶ SEQS-INNER / WEIGHTS-OUTER. Per layer, each weight is applied once to
 * all N activations through matvec_batch, so the weight bytes are read once
 * for the whole batch instead of once per sequence -- which is the entire
 * reason batching wins until the KV crossover (design note section 1.4).
 * The work that has no weight to amortize (QK-norm, rope, the KV append,
 * attention) stays per-sequence and reads only that sequence's own cache.
 *
 * model_forward_position is this same body at n_seq=1; there is no second
 * implementation to drift from it. */
void model_forward_batch(Model* m, Kv* const* kv, const u32* token_ids,
                         const u32* positions, u32 n_seq, f32* const* x_out);

/* output_norm rmsnorm(x) -> tied matvec (output.weight if present, else
 * token_embd.weight) -> logits_out[model_n_vocab(m)]. Caller-owned
 * logits_out buffer; no allocation. */
void model_compute_logits(Model* m, const f32* x, f32* logits_out);

/* The same projection for `n` rows at once, writing logits_out[i][n_vocab].
 *
 * ▶ WHY IT EXISTS. `token_embd.weight` is 319 MB -- 12.8% of the 4B model --
 * and the single-row form streams all of it per row. Called once per sequence,
 * a decode step at N=16 paid 5.1 GB for logits against ~2.2 GB for the whole
 * rest of the forward, i.e. the output projection was TWICE the model. This is
 * the last weight in the engine that was not batched.
 *
 * Bit-identical to calling the single-row form per row: matvec_batch computes
 * each row with the identical single-row kernel (M4 gate item [2]), and n == 1
 * is routed to that form explicitly. */
void model_compute_logits_batch(Model* m, const f32* const* x, u32 n,
                                f32* const* logits_out);

/* Grows every buffer model_forward_batch and model_compute_logits_batch need
 * for a batch of up to `n` rows -- the per-row scratch sets and the views over
 * them -- WITHOUT fatal(): false if an allocation was refused, with the model
 * still exactly as usable as before (whatever grew is kept, the counts move
 * only with what is complete). After a true, both calls at width <= n
 * allocate nothing. The engine's step calls it before computing a batch, so
 * a step that cannot get its memory runs nothing and says so instead of
 * ending the process (audit 2026-11-12, E-031 item 1). */
bool model_reserve_batch(Model* m, u32 n);

/* Greedy-decodes up to n_gen ids following prompt_ids[0..n_prompt) (the
 * SAME per-position loop as ref_forward.py's generate(): prefill one
 * position at a time, dump_dir applies only to the LAST prompt position,
 * then repeatedly compute-logits+argmax+forward the next position).
 * `kv` must have kv_max_ctx(kv) >= n_prompt+n_gen (fatal otherwise, named
 * by size). Writes generated ids into out_ids (caller-owned, capacity >=
 * n_gen) and returns the count actually written -- < n_gen only if
 * eos_id was generated (eos_id < 0 disables early stop; eos, if
 * generated, IS included in the returned ids, matching the M2 run CLI
 * contract).
 *
 * probe_pos < 0 disables the probe. Otherwise, when generating the id at
 * generated-position-index probe_pos (0 = the first generated id), fills
 * probe_out[0..5) with the top-5 (id, logit) at that position, strictly
 * descending by logit, ties broken by lower id -- recorded at the exact
 * moment that position's logits are computed, independent of (and not
 * disturbing) the argmax that actually picks the next id. If generation
 * stops (eos) before reaching probe_pos, probe_out is left untouched;
 * callers must check probe_pos < (i32)returned_count themselves. */
u32 model_generate(Model* m, Kv* kv, const u32* prompt_ids, u32 n_prompt,
                    u32 n_gen, i64 eos_id, u32* out_ids, const char* dump_dir,
                    i32 probe_pos, ModelProbeEntry probe_out[5],
                    ModelTiming* timing);

/* The same generation with an OPTIONAL chooser. `sp` NULL is greedy and is
 * byte-for-byte what model_generate does -- it forwards NULL here, so there is
 * one loop rather than two that must be kept in step.
 *
 * ▶ The history it keeps for the repeat penalty is indexed by ABSOLUTE position
 * and the seed is used as a pure function of (seed, position), exactly as the
 * engine does it. So `stoke run --temp T --seed S` reproduces what the server
 * returns for the same prompt and parameters, which is the point of teaching
 * the CLI to sample at all: a divergence gets bisected here, not through a
 * socket. */
/* `probe_all`, when non-NULL, must point at 5*n_gen entries and receives the
 * top-5 at EVERY generated position -- entry k*5+i is rank i at generated index
 * k, the same object probe_pos=k would have produced. Only the first
 * 5*returned_count entries are written.
 *
 * ▶ WHY IT EXISTS. M7's ruled parity criterion (M3 RULING §2.3/§8.8) freezes a
 * per-band tolerance from a PROBE GRID, and a band's p95 taken over three
 * samples is not a p95. Getting a dense grid through probe_pos costs one full
 * re-prefill per probe -- at a 1200-token prefix that is the entire cost of the
 * run, paid again for each of 64 positions. The logits are ALREADY computed at
 * every generated position (the loop needs them to pick the next id), so
 * recording all of them is one record_top5 per position against a whole forward
 * pass.
 *
 * ⚠ IT CANNOT MOVE THE TOKEN STREAM, and that is a property, not a hope:
 * record_top5 reads s_logits and writes only into the caller's array, exactly
 * as the probe_pos path already does; pick_next reads s_logits afterwards and
 * is not passed this array at all. The unit test asserts the ids are identical
 * with and without it, and that entry k matches probe_pos=k. */
u32 model_generate_sampled(Model* m, Kv* kv, const u32* prompt_ids, u32 n_prompt,
                    u32 n_gen, i64 eos_id, u32* out_ids, const char* dump_dir,
                    i32 probe_pos, ModelProbeEntry probe_out[5],
                    ModelTiming* timing, const SampleParams* sp,
                    ModelProbeEntry* probe_all);

/* One sequence's slot in a static batch. */
typedef struct {
    const u32* prompt_ids;  /* borrowed; >= n_prompt entries, n_prompt > 0 */
    u32        n_prompt;
    u32        n_gen;       /* this sequence's own cap, > 0 */
    u32*       out_ids;     /* caller-owned, capacity >= n_gen */
    u32        n_out;       /* OUT: ids actually written */
    u32        n_adopted;   /* OUT: prompt positions taken from the prefix
                             * cache instead of being recomputed. Reported
                             * rather than inferred, because "dedup was
                             * enabled" and "dedup fired" are different
                             * claims and only the second is worth anything.
                             * 0 whenever dedup_prefix is false. */
} ModelBatchSeq;

/* Runs `n_seq` sequences to completion against one Kv handle each (which may
 * share a KvStore), greedily, and writes each one's ids into its own out_ids.
 *
 * THE BAR (ROADMAP section M4, ruling section 8.4 gate item 2): every
 * sequence's token stream must be EXACTLY what model_generate would have
 * produced for it alone, at any n_seq and wherever it sits in the batch.
 *
 * ▶ PREFILL IS PER-SEQUENCE, DECODE IS LOCKSTEP. That is what "static batch"
 * means at M4: the batch is fixed at entry, every member steps once per
 * decode step, and nothing is admitted mid-flight. Interleaving prefill
 * positions with other sequences' decode steps is chunked prefill, which is
 * M5's deliverable and needs the scheduler M4 does not have.
 *
 * ▶ A SEQUENCE THAT FINISHES LEAVES THE BATCH, and the survivors compact into
 * the lower slots. Composition independence is what makes that safe: the slot
 * a sequence occupies changes nothing about its arithmetic.
 *
 * ▶ `dedup_prefix` turns on prefix adoption (kv.h's kv_adopt_prefix): before
 * a sequence is prefilled, whole leading blocks of its prompt whose token ids
 * are already resident in the SHARED store are adopted by refcount and not
 * recomputed. It is opt-in rather than default for one reason: it removes
 * prefill work, so a scaling curve measured with it on would be reporting the
 * corpus's prompt overlap as though it were batching throughput.
 *
 * `eos_id` < 0 disables early stop; an emitted eos IS included in out_ids,
 * matching model_generate. `timing`, if given, reports the batch aggregate:
 * n_prefill summed over sequences, n_decode summed over the ids each sequence
 * produced after its first -- the same unit model_generate reports, so an
 * aggregate rate divides by the same denominator at every N. n_prefill counts
 * positions ACTUALLY FORWARDED, so adopted positions are excluded. */
void model_generate_batch(Model* m, Kv* const* kv, ModelBatchSeq* seqs,
                          u32 n_seq, i64 eos_id, bool dedup_prefix,
                          ModelTiming* timing);

#endif /* STOKE_MODEL_H */
