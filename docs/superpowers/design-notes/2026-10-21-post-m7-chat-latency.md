# After m7: chat latency — the prefix cache, and what it needs around it

**Status:** PLAN, nothing built. Written 2026-10-21 (Opus 5.5) from the
analysis Kabir agreed with on 2026-10-20, during M7 gate [3] run 2. Engine
work waits for tag `m7` (`src/` frozen at `b1ee6b3`); app work waits for the
Lorren milestone-1 verdict. This note binds nothing and changes no gate.
It extends `PHASE-1.5-PLAN.md` §3.2 (cross-request prefix reuse) with the
desktop app's case.

## 1. The problem, measured

Every Lorren turn re-reads the whole kept chat before the first token.

- **2026-09-25** (Lorren spec §8, Qwen3-4B): first token after **13.3 s /
  36.5 s / 72.9 s** with **1,107 / 2,196 / 3,318** tokens of chat (83 → 60 →
  45 tok/s: the read slows as the chat grows).
- **2026-10-20 demo**, from the app's own database: prefill **~110 tok/s on
  Qwen3 Q4_K_M, ~28 tok/s on Q8_0** (4×); decode 17 vs 8.6 tok/s. Kabir's
  "takes forever" was a Q8_0 first token at **45.6 s** on a 1,206-token
  history right after a model switch.
- **The cause in the engine:** M4's dedup is per lifetime. A block whose
  refcount drops to 0 loses its hash and ids (`block_deref`,
  `src/blockpool.c` ~184–197), and `bp_dedup_find` skips free blocks (~363).
  Nothing survives the request that wrote it.

(The other 10-20 wait, 3–4 s for the first reply after every model load, was
the model paging in on the first forward pass. The app fixed it, demo D3:
a one-token warm-up before the engine counts as serving. It is not part of
this plan.)

## 2. Why a prefix cache alone does not fix Lorren

1. **The app's window slides.** Each turn sends the newest ~1,500 tokens of
   the chat as whole messages (`desktop/src-tauri/src/budget.rs`,
   `HISTORY_BUDGET`). Once a chat is longer than that, the oldest kept
   message falls out every turn, so the prompt's START moves. A
   hash-chained cache (each block's hash covers its whole prefix — the
   M4 design inputs, §3) hits only on a run from token 0, so consecutive
   turns share the system prompt and the template header, and nothing after.
2. **A model switch restarts the engine** (one model at a time, spec §8),
   so an in-memory cache is gone at exactly the moment the wait is longest:
   the 45.6 s case above.

⇒ The cache needs four things around it. Each is weak alone.

## 3. The pieces

**(a) Engine — blocks outlive requests** (`PHASE-1.5-PLAN.md` §3.2). A freed
block keeps its hash and ids and stays on the free list, which is the
eviction order (M4 design inputs §3: free list == LRU, O(1), no separate
pass); it is reused only when an allocation needs it. A hash map replaces
`bp_dedup_find`'s linear scan. Two inherited rules: the last-token rule (a
hit covers at most `prompt_len − 1` tokens, since one must be computed to get
logits), and chunk alignment (chunk 128 / block 16; a chunk must end
block-aligned or the cache cannot register it). The cache costs no extra
memory: it lives in the pool already sized for `seqs × ctx`.

**(b) App — a fixed-start window.** The window's start stays put and the kept
history GROWS until it nears the limit, then old turns are dropped in ONE
step (back to ~1,500). Consecutive turns then share their whole prefix, and
only the step turn pays a full read. With `--ctx 4096` and the 1,024-token
reply cap, the kept history can reach ~2,900 tokens (4,096 − 1,024 − the
margin − the system prompt) before the step. The transcript already marks
where the history is cut, and the CONTEXT panel says why; both must show
the step too.

**(c) App + engine — read the chat on the first keystroke.** D9 (demo fix
wave) already loads a chat's model on the first key. The next step is to
also send the chat-so-far as a PREFILL-ONLY request at that moment, so the
cache is warm by the time Send is pressed; a send during that read continues
it instead of starting over. Engine needs: a prefill-only request that
registers its blocks (no token generated), and either adoption of blocks
an in-flight request is still writing (today dedup adopts only full,
registered blocks) or, simpler, the send waits for the read to finish.
Start with the simple form and measure what the remainder costs.

**(d) Engine — KV saved to disk per chat × model**, so that a model switch,
an engine restart or an app restart does not throw the cache away. Size
on Qwen3-4B at `--kv q8`: 2 (K+V) × 36 layers × 8 KV heads × 128 × 34/32
bytes = **76.5 KiB per token, ~112 MiB per 1,500 tokens**. A restore reads
~112 MiB (an estimate of ~0.1–0.3 s on this PC's SSD, to be measured)
against a 14 s (Q4_K_M) to 54 s (Q8_0) re-read at the 10-20 rates. A
fixed-size LRU on disk. The key carries the model file's hash, the token
ids' hash, and a KV-format version, so a file from another build or KV
layout is never trusted.

**(e) Engine — the Q8_0 prefill path.** At the 10-20 rates Q8_0 prefills 4×
slower than Q4_K_M, while its weights are only ~1.75× the bytes (8.5 vs
~4.85 bits/weight), and prefill is compute-bound. So most of the gap is
the kernel. Profile which kernel Q8_0's batched prefill actually runs before
writing one (standing rule 16).

**(f) Engine + app — prefill progress.** The engine reports tokens done out of
the total for a request in prefill. The pending reply then shows real
progress where D2's rotating words stand today, and the model picker can
estimate a switch's cost ("re-reads ~1,200 tokens: ~45 s") from the
measured rate.

## 4. Multi-model (app-side; a Lorren milestone-2 candidate)

Kabir, 2026-10-20: load EVERY model in use, one engine each, when the RAM check
passes (Task 8's `run_bytes` + 1,024 MiB spare); split the cores among the
engines that are generating; queue only when RAM says no. Chats on the same
model share one engine with more `--seqs` (2 today). One measurement comes
first: two engines splitting the cores on this box, each one's throughput and
the sum against one engine alone. With several engines resident, switching
chats restarts nothing, so (d) matters less for switches but still for app
restarts.

## 5. How it will be graded

- `PHASE-1.5-PLAN.md` §6.3: a scenario with a shared prefix and a per-client
  tail, and the harness's reconstruction check must hold.
- For chats: replay a real multi-turn chat (turn k+1's prompt = turn k's
  prompt + its reply + the new message) and plot time to first token
  against history length, cache on vs off, fixed-start vs sliding. Expected:
  the first token costs only the new tokens, except on the step turn.
- **Correctness is bit-exact.** The engine is deterministic per build
  (`PHASE-1.5-PLAN.md` §1), so a cached prefix must give the SAME tokens as
  a recomputed one on the same build. Any difference is BUG-class.
- A null arm (cache on, zero hits) prices the bookkeeping.

## 6. Order, and open questions for Kabir

1. **Order.** Recommendation: (a) + (b) first, right after tag `m7`, since
   together they remove the re-read on every turn but the step one. Then (d),
   (c), (f) and (e). This agrees with `PHASE-1.5-PLAN.md` §3.2, which already
   puts prefix reuse ahead of `SMMLA`; where it sits against the ARM stage
   1.5.0 is Kabir's call.
2. **The disk cache:** its size budget, and its place (beside the chats in
   `%APPDATA%\Lorren`?). It is the chat content in another form, so it needs
   the same protection as the chats database and is deleted with the chat.
3. **The fixed-start window** shows the model more history on average
   (1,500–2,900 tokens instead of ~1,500), and the cut moves in jumps. Is
   that acceptable?
