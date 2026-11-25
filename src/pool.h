/* src/pool.h -- K5: the worker pool, and the one property it must not break.
 *
 * WHAT IT IS. A fixed set of persistent worker threads plus a parallel-for
 * over ROW CHUNKS, claimed through a single atomic counter. That is the
 * forward note's locked design ("work-stealing 64-row chunks, atomic
 * next-chunk counter"), chosen over a static even split because this box is
 * 6 P-cores + 4 E-cores: an even split leaves the P-cores idling at the
 * barrier waiting for the E-cores, and a proportional split has to be
 * re-tuned for every machine. A counter is self-balancing and needs to know
 * nothing about the topology.
 *
 * ▶▶ THE PROPERTY THAT MAKES THIS SAFE, AND IT IS NOT "THE LOCKS ARE RIGHT".
 * The rows of a matvec are INDEPENDENT dot products -- nothing reduces
 * across them. Each y[r] is computed by exactly the same sequential kernel,
 * over exactly the same bytes, in exactly the same order, whichever thread
 * happens to run it. So the output is BIT-IDENTICAL for any thread count and
 * any interleaving, and that is asserted directly (tests/test_pool.c runs
 * the same matvec at 1 and N threads and compares bit patterns).
 *
 * This is the same argument the x4 SIMD twin rests on, one level up: the
 * parallelism is over a dimension that carries no arithmetic dependency, so
 * it costs no gate. If a future op needs a reduction ACROSS chunks, that op
 * does NOT get to use this pool without its own numeric argument -- a
 * summation order that depends on thread scheduling is not reproducible, and
 * this project gates on bit-exactness.
 *
 * THREADING SUBSTRATE: pthreads + C11 atomics, PROBED on both legs
 * (2026-08-04) rather than assumed. Windows MinGW has no <threads.h> at all
 * but winpthreads works, and WSL gcc obviously does, so one implementation
 * covers the matrix with no #ifdef split. TSan runs on this file in the WSL
 * leg on every commit from here to M7.
 */
#ifndef STOKE_POOL_H
#define STOKE_POOL_H

#include "common.h"

/* Rows per claimed chunk. 64 is the forward note's locked value: large
 * enough that the atomic is noise against the work, small enough that the
 * tail cannot leave a fast core idle for long. */
#define POOL_CHUNK_ROWS 64u

/* Starts the pool with `n_threads` TOTAL workers including the calling
 * thread, so n_threads=1 means "no helper threads" and the pool is inert.
 * n_threads=0 asks for the measured default.
 *
 * Idempotent only in the trivial sense: calling it while already started
 * with a different count stops and restarts. Not thread-safe against
 * itself -- it is a process-setup call, made once from main() before any
 * work, never from inside a parallel region.
 *
 * THE DEFAULT IS 8, AND IT IS OUR OWN MEASUREMENT -- NOT llama's.
 *
 * The K3-entry sweep (2026-08-03, GATE-grade) put llama at 12.645 tok/s on
 * 6 pinned P-cores against 10.802 on 6P+4E: for llama, ten threads were 15%%
 * WORSE than six, so this pool's first default was 6. Measuring stoke itself
 * (2026-08-04, Q4_K_M, two passes) inverted that: 4T 7.6/7.0, 6T 9.9/8.7,
 * 8T 10.6/9.1, 10T 10.6/9.3, 12T 9.5/9.5, 16T 9.1/9.0 -- a broad plateau
 * from 8 to 12 with 6 measurably below it.
 *
 * The two are consistent once you look at WHY. llama's K-quant kernels are
 * near the memory ceiling, so extra threads buy nothing and cost contention;
 * ours retain only about half the size ratio, i.e. they are still
 * COMPUTE-bound, and a compute-bound kernel keeps scaling onto the E-cores
 * that a bandwidth-bound one is only obstructed by. 8 sits inside the
 * plateau in both passes rather than at the edge where the falloff starts.
 *
 * DURABLE: an optimal thread count is a property of THE KERNEL's
 * bottleneck, not of the machine -- inheriting another engine's tuned
 * constant imports its bottleneck along with its number. Re-measure this
 * when the kernels get faster; if they ever reach the memory ceiling, the
 * optimum should move back down toward 6.
 *
 * Not gate-grade: alternating passes on an unquiesced box, no sidecar. The
 * pass-to-pass drift (~10%%) is the same size as the 6-vs-8 gap, which is
 * why the default is set to the middle of a plateau rather than to whichever
 * single number came out highest.
 *
 * RE-MEASURED 2026-09-11, AS THE PARAGRAPH ABOVE ASKED: at N=8 SERVING the
 * optimum has moved UP. 10 threads beat 8 by 5.8% on end-to-end wall (one
 * server lifetime per unit, interleaved, both pairs, arm spreads <0.6%, at
 * +13% CPU-seconds); 12 adds ~1.5% for another +15% CPU at n=1; pinning to
 * the P-cores is 8.6% SLOWER, so the E-cores carry real work. N=1 is
 * unchanged at 10 (0.993x). So the default now depends on the shape the
 * engine is opened for: this pool's own default stays 8 (the N=1 paths --
 * `run`, `batch --seqs 1`), and stoke_open resolves 0 to
 * STOKE_DEFAULT_THREADS_CONCURRENT when max_seqs > 1 (stoke.c) -- 10 on
 * 2026-09-11, 12 since 2026-09-15 (the multi-key attention kernels moved the
 * prefill phase's optimum up again: 12T -4.0% wall, all in prefill). Reports:
 * docs/superpowers/gate-reports/2026-09-11-pool-ab-8.md,
 * 2026-09-15-s2-phase-screen.txt. */
void pool_start(u32 n_threads);

/* The largest pool pool_start / pool_acquire accept; more is a fatal() naming
 * the count. The CLI's --threads flags and stoke_open check against it first. */
#define POOL_MAX_THREADS 1024u

/* Logical CPU count reported by the OS (0 if unknown). */
u32 pool_cpu_count(void);

/* Stops all workers and joins them. Safe to call when not started. */
void pool_stop(void);

/* Reference-counted lifecycle for library callers (stoke_open / stoke_close):
 * first acquire starts the pool, subsequent acquires keep the running pool
 * intact without tearing it down under another engine, and the last release
 * stops it (audit E-009). */
void pool_acquire(u32 n_threads);
void pool_release(void);

/* Opts the CALLING thread out of Windows EcoQoS -- "this is performance work,
 * do not park it on an efficiency core". A no-op off Windows and best-effort on
 * it (see pool.c). `pool_start` already does this for the dispatching thread
 * and every worker, so nothing that runs the engine needs to call it.
 *
 * ▶▶ IT IS EXPORTED FOR THE PATHS THAT DELIBERATELY DO NOT START THE POOL, and
 * that gap was not hypothetical. `bench --ops` is single-threaded ON PURPOSE
 * (the pool must be inert or its rows stop being comparable to the M3 ones), so
 * it never called `pool_start` and therefore never got the 2026-08-17 fix --
 * leaving the project's standing regression instrument the one thread Windows
 * was free to throttle. On 2026-08-28 it produced a ledger row reporting a 3x
 * regression across all 15 ops, including `rmsnorm` and `argmax`, which no
 * milestone since M3 has touched. Opting out recovers 3.25x and lands the ops
 * on their M3 values. A path that opts out of the POOL is not opting out of
 * being performance work. */
void pool_prefer_performance_here(void);

/* Total workers including the caller; 1 when the pool is not started. */
u32 pool_threads(void);

/* ▶ THE PLACEMENT TRACE -- STOKE_POOL_TRACE=<seconds>, read at pool_start.
 * When set, every thread counts the chunks it claims by the logical processor
 * it was running on, and the dispatching thread prints the table to stderr
 * every <seconds> along with the process's CPU times and the P/E core map the
 * OS reports. It exists because the pool's scheduler story (E-core parking,
 * the QoS opt-out, cross-process variance) had only ever been inferred from
 * throughput; see pool.c for the 2026-09-08 case that needed it. Off by
 * default and costs one branch per chunk when off.
 *
 * pool_trace_report prints the table now (returns the number of worker rows,
 * 0 when the trace is off); pool_trace_chunks returns one worker's running
 * chunk count, for a test to check the table against a dispatch it made. */
u32 pool_trace_report(FILE* out);
u64 pool_trace_chunks(u32 worker);

/* Runs `fn(ctx, row_begin, row_end)` over every row in [0, n_rows),
 * partitioned into chunks of POOL_CHUNK_ROWS claimed atomically. Returns
 * only when all chunks are done. The CALLING THREAD participates -- it is
 * not a dispatcher that waits.
 *
 * `fn` must touch only its own [row_begin, row_end) slice of any output and
 * must not itself call pool_for_rows. Runs `fn` inline on the caller when
 * the pool is not started or n_rows is small enough that dispatch would
 * cost more than the work. */
void pool_for_rows(u64 n_rows, void (*fn)(void*, u64, u64), void* ctx);

/* pool_for_rows with the chunk size chosen by the caller.
 *
 * WHY THE CHUNK HAD TO BECOME A PARAMETER. POOL_CHUNK_ROWS is 64 and the
 * dispatch floor is two chunks, so a parallel-for over anything SMALLER than
 * 128 units silently ran inline on the caller. Matvec never noticed -- its
 * smallest output is 1024 rows. Attention has one unit per head, 32 of them,
 * and asking the old entry point to parallelise it would have handed the whole
 * loop back to the calling thread and reported nothing. A parallel-for whose
 * refusal to parallelise is invisible is the failure mode to design out.
 *
 * Same contract as pool_for_rows otherwise: `fn` touches only its own slice
 * and must not call back into the pool. */
void pool_for_units(u64 n_units, u32 chunk_units,
                    void (*fn)(void*, u64, u64), void* ctx);

/* Which worker this is, 0 .. pool_threads()-1. The CALLER of pool_for_units is
 * worker 0 (it runs chunks too), helpers are 1..N-1.
 *
 * Exists so a parallel body can index PER-WORKER SCRATCH. Matvec needed none --
 * it writes only the output rows it was given -- but attention needs a scores
 * row and a KV dequantization buffer per concurrent head, and "one buffer per
 * sequence" stops being enough the moment two heads of one sequence run at the
 * same time. Sizing that by worker rather than by head is what keeps it O(few
 * threads) instead of O(n_head).
 *
 * Valid only inside a pool_for_units body, or on the thread that called
 * pool_start (which reads 0). Any other thread reads 0, which is why the
 * pool's one-owner rule -- pool_start and every dispatch from ONE thread --
 * is a precondition and not a preference. */
u32 pool_worker_index(void);

#endif /* STOKE_POOL_H */
