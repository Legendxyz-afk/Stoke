/* src/tok.h -- byte-level BPE tokenizer: pre-tokenizer regex split ->
 * GPT-2 byte<->unicode remap -> merge-rank BPE, and the exact reverse for
 * decode, plus the special-token parse path and the ChatML chat template,
 * layered on the same pipeline.
 *
 * Two pre-tokenizers are implemented, selected by tokenizer.ggml.pre:
 * "qwen2" and "llama-bpe". They differ in exactly one alternative of the
 * split regex (`\p{N}` vs `\p{N}{1,3}`) and in the DEFAULT value of
 * tokenizer.ggml.add_bos_token when that key is absent -- see src/tok.c's
 * TokPreType. Any other value of tokenizer.ggml.pre is refused.
 *
 * Contract:
 *   - tok_from_gguf() never returns NULL; fatal() on any malformed or
 *     unexpected tokenizer metadata (wrong tokenizer.ggml.model/pre, a byte
 *     with no single-byte vocab entry, a merge half missing from the
 *     vocab, bos/eos ids out of range, a missing/wrong-length/out-of-range
 *     tokenizer.ggml.token_type, ...). `f` is not retained past the call --
 *     the returned Tok is fully self-contained, so the caller may
 *     gguf_close(f) immediately after this returns.
 *   - tok_encode() must be byte-exact against
 *     `llama-tokenize.exe -m <model> -f <file> --ids --no-escape
 *      --no-parse-special --no-bos` (b10037) run over the same bytes --
 *     tests/tok_golden.sh checks this on a 2000-line multilingual corpus.
 *     tok_encode_special() must be byte-exact against the same oracle
 *     WITHOUT `--no-parse-special` (parse-special ON, the oracle's
 *     default) -- tests/tok_special_golden.sh checks this, plus
 *     tok_encode()'s corrected OFF-mode behavior, on a dedicated
 *     specials+ChatML corpus.
 *   - Every failure path is fatal(): "tok: <what> -- <why> -- <hint>",
 *     nonzero exit, no silent truncation or fallback.
 */
#ifndef STOKE_TOK_H
#define STOKE_TOK_H

#include "common.h"

#include "gguf.h"

#include <stdbool.h>

typedef struct Tok Tok;

/* Reads tokenizer.ggml.* tables from `f` (model/pre assertions,
 * tokens/merges arrays, bos/eos ids, add_bos_token) and builds a fully
 * self-contained tokenizer. Never returns NULL. */
Tok* tok_from_gguf(const GgufFile* f);

/* Frees everything owned by `t`. `t` may be NULL (no-op). */
void tok_free(Tok* t);

/* Encodes raw UTF-8 bytes `utf8[0..len)`: partitions the input against the
 * USER_DEFINED-type entries of the model's special-token table (exact,
 * leftmost-longest match), then, independently per gap between/around
 * matches, this model's pre-tokenizer split + per-fragment GPT-2
 * byte->unicode remap + merge-rank BPE. Writes token ids to `ids` and
 * returns the count written.
 *
 * This matches the oracle's `--no-parse-special` mode: CONTROL-type
 * specials (e.g. `<|im_start|>`) are NOT matched and fall through to
 * byte-BPE like ordinary text, but USER_DEFINED-type specials (e.g.
 * `<think>`) ARE always matched regardless of this flag (a correction over
 * this function's original implementation, which matched neither,
 * invisibly: its test corpus happened to contain zero USER_DEFINED
 * strings). Use tok_encode_special() for the oracle's default
 * parse-special-ON mode, which also matches CONTROL.
 *
 * Cap sizing: BPE only ever MERGES symbols (never splits), and a matched
 * special consumes >=1 input byte to emit exactly 1 id -- never more ids
 * than BPEing those same bytes would have produced -- so the token count
 * from `utf8` alone can never exceed the CANONICAL byte count it decodes
 * to (see src/tok.c's block comment above utf8_decode_one) -- which is at
 * most 3*len (achieved only when every byte is independently invalid
 * UTF-8, each substituting U+FFFD's 3-byte canonical encoding; well-formed
 * input never expands). On top of that, add_special may prepend one more
 * BOS id (see below), so cap >= 3*len + 1 is always sufficient; cap >=
 * 3*len covers add_special=false, and cap >= len is enough for any
 * add_special=false input that's entirely well-formed UTF-8. Past `cap`
 * ids are COUNTED AND NOT WRITTEN, so the return is the full count and a
 * return above `cap` means "size a buffer this big and call again" --
 * the contract stoke.h states for stoke_tokenize. `ids` may be NULL when
 * `cap` is 0 (a pure size query). This used to fatal() on an exceeded cap,
 * which a library caller reached as exit(1) (audit 2026-11-12, E-018).
 *
 * add_special: when true, prepends BOS iff the model's
 * tokenizer.ggml.add_bos_token is true. ⚠ That key is OPTIONAL, and its
 * DEFAULT when absent depends on the pre-tokenizer: false for qwen2, TRUE
 * for llama-bpe (matching llama-vocab.cpp:1815 vs :2144-2146, where the
 * GGUF key overrides the pre-type's default only when present).
 * Qwen3-4B-Instruct sets it to false explicitly; Llama-3.2-3B-Instruct
 * omits it entirely and therefore DOES prepend id 128000. */
u32 tok_encode(const Tok* t, const char* utf8, u64 len, u32* ids, u32 cap,
               bool add_special);

/* Same as tok_encode, but ALSO matches CONTROL-type special tokens (e.g.
 * `<|im_start|>`, `<|endoftext|>`) in the input text -- the oracle's
 * default mode (parse-special ON, i.e. `--no-parse-special` OMITTED).
 * Same cap-sizing bound as tok_encode (cap >= 3*len + 1 with add_special,
 * cap >= 3*len without): a matched CONTROL special is likewise 1 emitted
 * id for several consumed bytes, never more ids than pure byte-BPE of the
 * same bytes would emit. */
u32 tok_encode_special(const Tok* t, const char* utf8, u64 len, u32* ids,
                        u32 cap, bool add_special);

/* One chat message. Explicit lengths (not NUL-terminated) to match
 * tok_encode's (ptr,len) discipline: content is untrusted server input at
 * M6. */
typedef struct {
    const char* role;
    u64         role_len; /* "system" | "user" | "assistant" | "tool" */
    const char* content;
    u64         content_len; /* arbitrary UTF-8, may contain anything */
} StokeMsg;

/* Renders the ChatML prompt for `msgs[0..n)` and encodes it; returns id
 * count. Always appends the generation prompt `<|im_start|>assistant\n`
 * (this is an inference engine; a non-generating variant is deferred until
 * a caller needs one). Llama-3 header format is M7. No BOS is ever added
 * (unlike tok_encode/tok_encode_special, this function has no add_special
 * parameter at all).
 *
 * ⚠ That "no BOS" is safe for the models this engine loads today, but the
 * reason is the ChatML gate, not the BOS rule: llama-bpe models default
 * add_bos_token to TRUE, so a ChatML prompt built here would be missing
 * their BOS -- except Llama-3.2-3B-Instruct's vocab contains neither
 * `<|im_start|>` nor `<|im_end|>` (checked against the file, not assumed),
 * so tok_has_chatml() is false for it and src/stoke.c:728 refuses the chat
 * path before ever reaching here. When the Llama-3 header template lands
 * at M7, THAT template must prepend BOS itself; do not inherit this
 * comment's "no BOS" as though it were a property of chat prompts.
 *
 * Injection safety: this does NOT render the whole conversation to one
 * string and parse-special-encode it -- that would let
 * a user whose message CONTENT contains the literal text `<|im_end|>`
 * forge a turn boundary. Instead, each message's `{role}\n{content}` is
 * encoded through tok_encode's match set (USER_DEFINED matched, CONTROL
 * NOT matched), and only the template's own `<|im_start|>`/`<|im_end|>`
 * ids -- looked up in the model's special-token table, never hardcoded --
 * are spliced in around it. For benign content (none of the 6 USER_DEFINED
 * strings present) this is byte-identical to render-then-parse-special-
 * encode, since specials are hard boundaries there too; it diverges only
 * on adversarial content, which is the point. Fatal if the vocab has no
 * `<|im_start|>` or `<|im_end|>` CONTROL/USER_DEFINED special token.
 *
 * Cap sizing: safe if cap >= 8 + 3*(role_len+content_len) summed over
 * every message, + 31 for the fixed generation-prompt tail (same
 * 3x-canonical-bytes-worst-case reasoning as tok_encode, plus a fixed +2
 * per message for its <|im_start|>/<|im_end|> ids and +1 tail id). Fatal
 * if `cap` is exceeded anyway, in the same style as tok_encode. */
u32 tok_apply_chatml(const Tok* t, const StokeMsg* msgs, u32 n, u32* ids,
                      u32 cap);

/* Decodes ONE token id to raw UTF-8 bytes into `buf` (a token piece may be
 * a partial UTF-8 sequence -- BPE tokens don't have to land on codepoint
 * boundaries) and returns the byte count. Past `cap` bytes are COUNTED AND
 * NOT WRITTEN, the same rule as tok_encode; `buf` may be NULL when `cap` is
 * 0. Fatal only if `id` is out of vocab range, which is an internal
 * invariant: the public stoke_detokenize checks the range first.
 *
 * A CONTROL or USER_DEFINED token's text is copied as stored (it is kept
 * literally, not GPT-2-remapped); a NORMAL token's codepoint that the byte map
 * does not cover is emitted as its own stored bytes. Both used to fatal()
 * (audit 2026-11-12, E-018).
 *
 * Policy: tok_decode is the mechanical inverse of the vocab table -- id
 * in, that id's exact stored bytes out -- for EVERY id, special or not;
 * it always yields literal text (e.g. id 151644 ->
 * the 12 bytes "<|im_start|>"). It does not know or care whether an id is
 * a CONTROL/USER_DEFINED special. Deciding whether a control token should
 * be shown to an API client as-is, suppressed, or treated as a stop token
 * is a policy choice belonging to the server layer (M6), not here -- so
 * there is deliberately no `special`/`skip_special` flag on this function;
 * add one only when a caller actually needs the distinction. */
u32 tok_decode(const Tok* t, u32 id, char* buf, u32 cap);

/* Whether this vocab has the '<|im_start|>' and '<|im_end|>' specials that
 * tok_apply_chatml requires.
 *
 * ▶ ADDED AT M6 RUNG A3, AND THE REASON IS THE WHOLE POINT: tok_apply_chatml
 * answers this question by calling fatal(). That is correct for a CLI, where
 * the answer is the same for every invocation and exiting is the right thing.
 * It is unusable behind a network endpoint, where the same fact must become a
 * REFUSAL of one request rather than the death of the process serving every
 * other. A server has to be able to ask BEFORE it calls. */
int tok_has_chatml(const Tok* t);

/* Renders the LLAMA-3 HEADER template for `msgs[0..n)` and encodes it.
 * §8.8's fourth targeted delta; the ChatML doc above says "Llama-3 header
 * format is M7" and this is it.
 *
 * SHAPE, transcribed from the model's own tokenizer.chat_template and
 * CONFIRMED against llama.cpp's renderer (llama-template-analysis):
 *   <|begin_of_text|>
 *   <|start_header_id|>system<|end_header_id|>


 *     Cutting Knowledge Date: December 2023
Today Date: {date}

{system}
 *   <|eot_id|>
 *   ... <|start_header_id|>{role}<|end_header_id|>

{content|trim}<|eot_id|>
 *   <|start_header_id|>assistant<|end_header_id|>

      (generation prompt)
 *
 * THREE THINGS THAT ARE NOT 'CHATML WITH DIFFERENT TAGS':
 *  1. IT EMITS BOS ITSELF. The template's first statement is {{- bos_token }},
 *     llama-bpe defaults add_bos_token TRUE, and nothing re-tokenizes this
 *     function's output -- so if it did not emit BOS, nothing would. That is
 *     the exact opposite of tok_apply_chatml's 'no BOS is ever added'.
 *  2. THE SYSTEM BLOCK IS UNCONDITIONAL, preamble included, even when the
 *     caller passes no system message.
 *  3. Each content is `| trim`'d, per the template.
 *
 * `date` NULL means TODAY, which is what llama.cpp emits (it defines
 * strftime_now over the current local time). That makes the output
 * NON-DETERMINISTIC ACROSS DAYS on purpose. Pass a fixed string to pin it --
 * a golden over this output is impossible otherwise, since one built on the
 * real clock passes today and fails tomorrow.
 *
 * Injection-safe on the same terms as tok_apply_chatml: content is encoded
 * with CONTROL specials NOT matched, so a literal <|eot_id|> in a user
 * message is text, never a turn boundary. Fatal if `cap` is exceeded, or if
 * the vocab lacks any of the four specials (call time, not load time). */
u32 tok_apply_llama3(const Tok* t, const StokeMsg* msgs, u32 n, u32* ids,
                      u32 cap, const char* date);

/* Whether this vocab has all four Llama-3 header specials. Same role for
 * tok_apply_llama3 that tok_has_chatml has for tok_apply_chatml: a server
 * must be able to ask BEFORE it calls, because the answer is a REFUSAL of one
 * request rather than the death of the process. */
int tok_has_llama3_header(const Tok* t);

/* Renders whichever chat template this model HAS -- ChatML if the vocab
 * carries <|im_start|>/<|im_end|>, else the Llama-3 header format. Fatal if
 * it has neither, so callers that cannot survive a fatal must ask first
 * (tok_has_chatml / tok_has_llama3_header); src/stoke.c does exactly that.
 *
 * The precedence lives HERE and nowhere else: a ternary repeated at each
 * call site is how two of them end up disagreeing. */
u32 tok_apply_chat(const Tok* t, const StokeMsg* msgs, u32 n, u32* ids,
                    u32 cap);

/* tokenizer.ggml.bos_token_id -- ⚠ that key is OPTIONAL in GGUF, and this
   returns 0 for a model that omits it. 0 is a real token in every vocab, so
   do NOT prepend this id without checking the model actually declares one:
   tok_from_gguf() refuses the only case where that matters
   (add_bos_token set with no bos_token_id), and the encode path reads
   bos_id solely under add_bos_token. */
u32 tok_bos(const Tok* t);
u32 tok_eos(const Tok* t); /* tokenizer.ggml.eos_token_id */

/* The length of tokenizer.ggml.tokens: every valid id is below it. The public
 * stoke_detokenize checks a caller's id against this, so tok_decode's own
 * out-of-range fatal stays an internal invariant. */
u32 tok_vocab_size(const Tok* t);

#endif /* STOKE_TOK_H */
