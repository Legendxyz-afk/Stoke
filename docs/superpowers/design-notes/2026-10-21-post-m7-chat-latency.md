# After m7: chat latency — what the Lorren demo adds to the prefix-cache design

**Status:** ADDENDUM, nothing built. It adds to the approved prefix-cache
design, `specs/2026-10-13-engine-prefix-cache-design.md` (Kabir, 2026-10-13;
phase-1 plan `plans/2026-10-13-engine-prefix-cache-phase1.md`), and changes
nothing in it: its four phases, gates and order (§14) stand. Written
2026-10-21 (Opus 5.5) from the 2026-10-20 demo analysis Kabir agreed with.
Binds nothing, changes no gate.

*Corrected the same day: the first version of this note (`640c938`)
re-derived the spec's phases (the cache, the history window, the disk tier)
as if they were new, and asked an order question the spec's §14 already
answers. This version cites them and keeps only what the demo adds.*

## 1. What the demo measured (2026-10-20)

From the app's own database:

| | Qwen3 Q4_K_M | Qwen3 Q8_0 |
|---|---|---|
| prefill | ~110 tok/s | ~28 tok/s (4× slower) |
| decode | 17 tok/s | 8.6 tok/s |

Kabir's "takes forever" was a Q8_0 first token at **45.6 s** on a 1,206-token
history, right after a model switch. The other wait, 3–4 s for the first reply
after every load, was the model paging in; the app fixed it (demo D3: a
one-token warm-up before the engine counts as serving).

## 2. Already in the approved spec — not re-designed here

- **The cache itself:** freed blocks keep their KV and are revived (phase 1),
  and a cache region sized against free RAM by a governor (phase 2).
- **The sliding history window:** phase 3 sends the whole chat and cuts it to
  half the context only when it no longer fits (§8.1). The demo analysis's
  "fixed-start window" is the same idea; the spec's version governs.
- **KV saved to disk** per `prompt_cache_key` (phase 4): opt-in, unticked by
  default (§8.3).

## 3. What the demo adds

**(a) A model switch empties the cache, and only the opt-in disk tier
survives it.** The app runs one engine and restarts it to switch models
(Lorren spec §8). Phases 1–2 live in that process's RAM, so switching away
and back re-reads the whole chat: that is the 45.6 s case. The spec never
mentions switches. Phase 4 covers the case in effect, since its first gate
item is "a long chat continued in a fresh engine from its file". But a user
who left the box unticked gets no help. Three ways to close it:
1. phase 4's gate gains an explicit switch-back case (chat on model a →
   switch to b → back to a: the first token near the restore time, not the
   re-read);
2. the multi-model policy (§4) keeps both engines resident when RAM allows,
   so a switch restarts nothing;
3. the consent dialog's disk checkbox says it also makes switching back
   fast, or the default is asked again (§5).

**(b) Read the chat on the first keystroke.** D9 (the demo fix wave) already
loads a chat's model at the draft's first key. Once phase 1's cache exists, the
same moment can send the chat-so-far as a PREFILL-ONLY request, so the cache is
warm by the time Send is pressed. The engine needs a prefill-only request that
registers its blocks and generates no token. A send that arrives during that
read either adopts the blocks still being written (today only full,
registered blocks are adopted) or, simpler, waits for the read to finish.
Start with the simple form and measure what the remainder costs. It belongs
with phase 3, since it uses phase 1's cache and D9's hook.

**(c) The Q8_0 prefill path.** Q8_0 prefills 4× slower than Q4_K_M, while its
weights are only ~1.75× the bytes (8.5 against ~4.85 bits per weight), and
prefill is compute-bound. So most of the gap is the kernel, not the bytes.
Profile which kernel Q8_0's batched prefill actually runs before writing one
(standing rule 16). This is engine work that is independent of the cache, so
it can go any time after `m7`.

**(d) Prefill progress and a switch's cost.** The engine reports tokens done out
of the total for a request in prefill. The pending reply then shows real
progress where D2's rotating words stand today, and the model picker can price
a switch from the measured rate ("re-reads ~1,200 tokens: ~45 s"). It belongs
with phase 3's display (§8.2).

## 4. Multi-model (app-side; a Lorren milestone-2 candidate)

Kabir, 2026-10-20: load EVERY model in use, one engine each, when the RAM check
passes (Task 8's `run_bytes` + 1,024 MiB spare); split the cores among the
engines that are generating; queue only when RAM says no. Chats on the same
model share one engine with more `--seqs` (2 today). One measurement comes
first: two engines splitting the cores on this box, each one's throughput and
the sum against one engine alone. This is also the cheapest fix for §3(a)
whenever RAM allows. With the cache, each resident engine's region counts
against the same free RAM that phase 2's governor manages, so the two policies
must share one budget.

## 5. Open for Kabir

1. **The disk tier's default.** The spec made it opt-in and unticked. The
   switch case is new evidence: without the disk tier, every switch back costs
   a full re-read. Keep it unticked with better words in the dialog (§3(a)
   option 3), or tick it by default?
2. **(b)'s order:** with phase 3 (recommended, since it needs phase 1 and D9's
   hook), or later?
