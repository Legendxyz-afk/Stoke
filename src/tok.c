/* src/tok.c -- byte-level BPE tokenizer. See src/tok.h for the public
 * contract: the qwen2 pre-tokenizer regex + GPT-2 byte<->unicode remap +
 * merge-rank BPE encode/decode algorithm, plus the special-token parse
 * path + ChatML template layered on top. Every constant/regex/algorithm
 * step here was probed from the real Qwen3 tokenizer + llama-tokenize.exe
 * (b10037).
 *
 * Pipeline, per bpe_encode_span() call (i.e. per gap between/around
 * special-token matches -- see below):
 *   1. UTF-8-decode the span into codepoints (src/tok.c utf8_decode_one)
 *      -- invalid/overlong/lone-surrogate bytes fall back to one
 *      pseudo-codepoint per raw byte, so this step never fails.
 *   2. Split those codepoints into fragments via the qwen2 pre-tokenizer
 *      regex (7 alternatives, hand-implemented as match_alt1..7 below
 *      since C has no \p{L}/\p{N} Unicode regex engine) -- classification
 *      uses the generated src/unicode_data.h table.
 *   3. Each fragment's RAW BYTES (not its classification codepoints --
 *      see the block comment above bpe_encode_fragment for why these are
 *      different things) are remapped byte-by-byte through the GPT-2
 *      byte<->unicode table (built at tok_from_gguf() time) into initial
 *      BPE symbols, then repeatedly merged by lowest merge rank until no
 *      adjacent pair has a rule. Final symbols are vocab ids.
 * tok_decode() reverses step 3's remap per character of the vocab string.
 *
 * Special-token partition, wrapping the above: both tok_encode() and
 * tok_encode_special() (and, via those, tok_apply_chatml()) scan the FULL
 * input left to right for exact matches against the model's special-token
 * table (built from tokenizer.ggml.token_type at tok_from_gguf() time --
 * CONTROL(3) and USER_DEFINED(4) entries only), emit the matched id
 * directly on a hit (never running it through byte-BPE), and hand every
 * gap between/around matches to bpe_encode_span() independently -- a
 * special is a hard boundary, so gaps never see each other's content. The
 * two public entry points differ only in which special TYPES participate
 * in matching (encode_partitioned()'s match_control flag).
 *
 * Two hash tables, both built once in tok_from_gguf():
 *   - a TEMPORARY vocab string->id map (open addressing, FNV-1a), used
 *     only to resolve merge-rule halves to ids at init time, then freed;
 *   - a PERMANENT (id_left,id_right)->{rank,merged_id} map (open
 *     addressing, integer hash), used by every encode call's merge loop.
 *     Resolving merges to id-pairs once at init means the runtime hot
 *     path never hashes a string -- see the block comment above
 *     merge_hash_init for the invariant this relies on.
 * The special-token table is a third, much smaller structure: a flat
 * array (~26 entries on the real model) scanned linearly per input
 * position in specials_find_longest() -- no hash table, since the set is
 * tiny and this is not the hot path BPE's merge loop is.
 */
#include "common.h"

#include "tok.h"

#include "unicode_data.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>   /* tok_apply_llama3's Today Date */

/* ===========================================================================
 * GPT-2 byte<->unicode map
 * ===========================================================================
 */

/* Max value bytes_to_unicode() can ever assign: 256 "nice" bytes map to
 * themselves (identity, max 255); the remaining 256-188=68 "not nice" bytes
 * map to 256+n for n in 0..67, so max cpt is 256+67=323. Sized generously
 * (512) rather than tightly at 324 -- the margin costs nothing and removes
 * any temptation to re-derive the exact count under time pressure. */
#define TOK_CPT_TABLE_SIZE 512

/* Builds both directions of the GPT-2 "byte-level" remap, generated at
 * init rather than hardcoded (auditable against the published algorithm
 * below rather than hand-transcribed):
 *     bs = ['!'..'~'] + ['\xa1'..'\xac'] + ['\xae'..'\xff']   (as byte values)
 *     cs = bs[:]; n = 0
 *     for b in range(256):
 *         if b not in bs: bs.append(b); cs.append(256+n); n += 1
 * byte b -> unicode codepoint cs[i] where bs[i]==b. The Python loop walks
 * b=0..255 IN ORDER and only appends a byte the first time it's seen not-
 * yet-nice, so `n` increments in strictly increasing byte-value order --
 * the two-pass version below (pass 1: mark identity for the three "nice"
 * ranges; pass 2: walk b=0..255 assigning 256+n to whatever wasn't marked)
 * reproduces that exact assignment order. */
static void build_byte_unicode_maps(u32 byte_to_cpt[256],
                                     i16 cpt_to_byte[TOK_CPT_TABLE_SIZE]) {
    bool nice[256];
    for (u32 i = 0; i < 256; i++) nice[i] = false;
    for (u32 b = (u32)'!'; b <= (u32)'~'; b++) nice[b] = true;   /* 0x21..0x7E */
    for (u32 b = 0xA1; b <= 0xAC; b++) nice[b] = true;           /* 0xA1..0xAC */
    for (u32 b = 0xAE; b <= 0xFF; b++) nice[b] = true;           /* 0xAE..0xFF */

    for (u32 b = 0; b < 256; b++) {
        if (nice[b]) byte_to_cpt[b] = b;
    }
    u32 n = 0;
    for (u32 b = 0; b < 256; b++) {
        if (!nice[b]) {
            byte_to_cpt[b] = 256 + n;
            n++;
        }
    }

    for (u32 i = 0; i < TOK_CPT_TABLE_SIZE; i++) cpt_to_byte[i] = -1;
    for (u32 b = 0; b < 256; b++) {
        u32 cpt = byte_to_cpt[b];
        cpt_to_byte[cpt] = (i16)b; /* cpt < TOK_CPT_TABLE_SIZE always: max
                                       323 < 512, see the #define above */
    }
}

/* UTF-8-encodes `cp` (< 0x110000) into `out` (>=4 bytes); returns the byte
 * length (1..4). Only ever called here with byte-remap codepoints (0..323,
 * always 1 or 2 bytes in practice), but implemented generally correct. */
static u32 utf8_encode_cpt(u32 cp, u8* out) {
    if (cp < 0x80) {
        out[0] = (u8)cp;
        return 1;
    } else if (cp < 0x800) {
        out[0] = (u8)(0xC0 | (cp >> 6));
        out[1] = (u8)(0x80 | (cp & 0x3F));
        return 2;
    } else if (cp < 0x10000) {
        out[0] = (u8)(0xE0 | (cp >> 12));
        out[1] = (u8)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (u8)(0x80 | (cp & 0x3F));
        return 3;
    } else {
        out[0] = (u8)(0xF0 | (cp >> 18));
        out[1] = (u8)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (u8)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (u8)(0x80 | (cp & 0x3F));
        return 4;
    }
}

/* ===========================================================================
 * UTF-8 decode -- STRUCTURAL validation only, U+FFFD substitution on
 * failure. This deliberately does NOT decode each undecodable byte as its
 * own codepoint 0x00..0xFF (the natural first guess at the oracle's
 * behavior) -- seven rounds of isolated oracle probes established that
 * llama-tokenize.exe b10037 actually:
 *   1. Accepts ANY structurally well-formed sequence (right lead-byte
 *      pattern + the exact right count of 0x80-0xBF continuation bytes)
 *      and computes its codepoint via the plain bit-packing formula --
 *      WITHOUT rejecting overlong encodings or the surrogate range
 *      (0xD800-0xDFFF). Smoking-gun proof: C0 81, E0 80 81, and a lone raw
 *      byte 0x01 all tokenize IDENTICALLY (id 189) -- the two "overlong"
 *      encodings of U+0001 are accepted and normalized down to the same
 *      single byte, not rejected.
 *   2. On a genuine STRUCTURAL failure (bad lead byte, missing/invalid
 *      continuation byte, or truncation), substitutes codepoint U+FFFD
 *      (NOT the failing byte's own value) and consumes exactly the ONE
 *      lead byte, retrying at the very next byte -- proof: a lone byte
 *      0x80 tokenizes the same (id 5691) as any other single invalid
 *      byte, and its piece decodes to literal bytes EF BF BD (U+FFFD's
 *      canonical UTF-8), not back to 0x80.
 * Point 1 means every decoded codepoint (valid-structural OR the U+FFFD
 * substitute) then needs to be re-encoded to its CANONICAL minimal UTF-8
 * form before byte-remapping for BPE -- see decode_utf8_all() below, which
 * is where that re-encoding happens. This also means encode is NOT
 * lossless for overlong/invalid input -- confirmed against the real
 * oracle, so tests/tok_golden.sh's decode(encode(x))==x roundtrip is
 * scoped to well-formed corpus lines only (see tests/test_tok.c and
 * tok_golden.sh for where this is called out).
 *
 * 0xF5-0xFF are still rejected outright (fall back, 1 byte): a full
 * structural 0xF5-0xF7 sequence (codepoint > 0x10FFFF) makes the oracle
 * itself crash (exit 127) -- there is no real behavior to match, so this
 * engine stays defensive rather than feeding an out-of-range codepoint
 * into its own classification table.
 */
static u32 utf8_decode_one(const u8* buf, u64 len, u64 pos, u32* out_len) {
    u8 b0 = buf[pos];

    if (b0 < 0x80) {
        *out_len = 1;
        return b0;
    }
    if (b0 < 0xC0) {
        /* 0x80..0xBF: a continuation byte can't start a sequence. */
        *out_len = 1;
        return 0xFFFD;
    }
    if (b0 < 0xE0) {
        /* 2-byte structural pattern: 0xC0..0xDF (including 0xC0/0xC1,
           which can only ever produce an overlong value -- accepted per
           the block comment above). */
        if (pos + 1 >= len || (buf[pos + 1] & 0xC0) != 0x80) {
            *out_len = 1;
            return 0xFFFD;
        }
        u32 cp = ((u32)(b0 & 0x1F) << 6) | (u32)(buf[pos + 1] & 0x3F);
        *out_len = 2;
        return cp;
    }
    if (b0 < 0xF0) {
        /* 3-byte: 0xE0..0xEF, no overlong/surrogate rejection (ditto). */
        if (pos + 2 >= len || (buf[pos + 1] & 0xC0) != 0x80 ||
            (buf[pos + 2] & 0xC0) != 0x80) {
            *out_len = 1;
            return 0xFFFD;
        }
        u32 cp = ((u32)(b0 & 0x0F) << 12) | ((u32)(buf[pos + 1] & 0x3F) << 6) |
                 (u32)(buf[pos + 2] & 0x3F);
        *out_len = 3;
        return cp;
    }
    if (b0 < 0xF5) {
        /* 4-byte: 0xF0..0xF4. The >0x10FFFF guard below is defensive
           (unreachable for F0..F3; for F4 it can trip, see block comment --
           the oracle has no defined behavior there either). */
        if (pos + 3 >= len || (buf[pos + 1] & 0xC0) != 0x80 ||
            (buf[pos + 2] & 0xC0) != 0x80 || (buf[pos + 3] & 0xC0) != 0x80) {
            *out_len = 1;
            return 0xFFFD;
        }
        u32 cp = ((u32)(b0 & 0x07) << 18) | ((u32)(buf[pos + 1] & 0x3F) << 12) |
                 ((u32)(buf[pos + 2] & 0x3F) << 6) | (u32)(buf[pos + 3] & 0x3F);
        if (cp > 0x10FFFF) {
            *out_len = 1;
            return 0xFFFD;
        }
        *out_len = 4;
        return cp;
    }
    /* b0 >= 0xF5: no structural pattern this engine accepts. */
    *out_len = 1;
    return 0xFFFD;
}

/* Which pre-tokenizer regex this model's tokenizer.ggml.pre selects. The
 * two differ in EXACTLY ONE 5-character insertion -- `\p{N}` becomes
 * `\p{N}{1,3}` in alternative 3, and nothing else (llama-vocab.cpp:289 vs
 * :379, compared by character-level diff, since two ~100-char regexes are
 * exactly where a second difference hides). Same 7 alternatives, same
 * order, so this is a parameter on one matcher rather than a second
 * pre-tokenizer.
 *
 * ⚠ Only the two strings that have been graded against the oracle are
 * accepted. llama.cpp maps "llama3", "llama-v3" and "llama-bpe" to one
 * LLAMA3 pre-type (llama-vocab.cpp:2134-2146), so those aliases select a
 * regex this file now implements -- but no model on this box declares
 * them, so accepting them would be a claim, not a test. */
typedef enum {
    TOK_PRE_QWEN2 = 0,  /* \p{N}      -- one number character per fragment */
    TOK_PRE_LLAMA3 = 1, /* \p{N}{1,3} -- runs of up to three */
} TokPreType;

/* ===========================================================================
 * qwen2/llama3 pre-tokenizer regex, hand-implemented as 7
 * alternative matchers tried in order at each position -- first match
 * wins, matching standard ordered-alternation regex semantics. Every
 * codepoint is exactly one of {letter, number, whitespace, other}
 * (mutually exclusive by construction of the generated table), and every
 * one of those buckets is guaranteed to match SOME alternative (letter ->
 * alt2 at worst; number -> alt3; whitespace -> alt5/6/7, alt7 always
 * succeeds; other -> alt4 at worst, matching itself with 0 lead). So
 * match_fragment() below never fails to consume at least 1 codepoint --
 * there is no character class this regex leaves unhandled.
 * ===========================================================================
 */

typedef struct {
    u32 cp;
    u64 canon_off; /* offset into the CANONICAL re-encoded buffer (see
                       decode_utf8_all) -- NOT the original utf8 buffer;
                       these differ whenever cp came from an overlong or
                       U+FFFD-substituted sequence (block comment above
                       utf8_decode_one) */
    u32 canon_len; /* 1..4: bytes `cp` occupies in the canonical buffer */
    u8  flags;     /* UNICODE_FLAG_* */
} DecodedCp;

static bool cp_is_letter(const DecodedCp* c) {
    return (c->flags & UNICODE_FLAG_LETTER) != 0;
}
static bool cp_is_number(const DecodedCp* c) {
    return (c->flags & UNICODE_FLAG_NUMBER) != 0;
}
static bool cp_is_ws(const DecodedCp* c) {
    return (c->flags & UNICODE_FLAG_WHITESPACE) != 0;
}
static bool cp_is_other(const DecodedCp* c) {
    return !cp_is_letter(c) && !cp_is_number(c) && !cp_is_ws(c);
}
static bool cp_is_crlf(const DecodedCp* c) {
    return c->cp == 0x0D || c->cp == 0x0A;
}

/* alt1: (?:'[sS]|'[tT]|'[rR][eE]|'[vV][eE]|'[mM]|'[lL][lL]|'[dD]) */
static u64 match_alt1(const DecodedCp* cps, u64 n, u64 i) {
    if (cps[i].cp != (u32)'\'') return 0;
    if (i + 1 >= n) return 0;
    u32 c1 = cps[i + 1].cp;
    if (c1 == 's' || c1 == 'S' || c1 == 't' || c1 == 'T' || c1 == 'm' ||
        c1 == 'M' || c1 == 'd' || c1 == 'D') {
        return 2;
    }
    if (i + 2 < n) {
        u32 c2 = cps[i + 2].cp;
        if ((c1 == 'r' || c1 == 'R') && (c2 == 'e' || c2 == 'E')) return 3;
        if ((c1 == 'v' || c1 == 'V') && (c2 == 'e' || c2 == 'E')) return 3;
        if ((c1 == 'l' || c1 == 'L') && (c2 == 'l' || c2 == 'L')) return 3;
    }
    return 0;
}

/* alt2: [^\r\n\p{L}\p{N}]?\p{L}+ -- an optional lead char (anything except
 * CR/LF/letter/number) followed by one-or-more letters. The lead is only
 * taken if a letter actually follows it (standard backtracking: the
 * optional group can't help if \p{L}+ would then match zero letters). */
static u64 match_alt2(const DecodedCp* cps, u64 n, u64 i) {
    u64 j = i;
    if (!cp_is_crlf(&cps[i]) && !cp_is_letter(&cps[i]) && !cp_is_number(&cps[i])) {
        if (i + 1 < n && cp_is_letter(&cps[i + 1])) {
            j = i + 1;
        }
    }
    u64 k = j;
    while (k < n && cp_is_letter(&cps[k])) k++;
    u64 letters = k - j;
    if (letters == 0) return 0;
    return (j - i) + letters;
}

/* alt3, and the ONLY alternative that differs between the two pre-types:
 * qwen2's `\p{N}` (exactly one number character, so digits emit one id
 * each) against llama3's `\p{N}{1,3}` (a greedy run of up to three).
 * Greedy with nothing following it in the alternative means "take
 * min(3, run length)" -- there is no tail for the quantifier to have to
 * backtrack for, unlike alt5/alt6. */
static u64 match_alt3(const DecodedCp* cps, u64 n, u64 i, TokPreType pre) {
    u64 max_run = (pre == TOK_PRE_LLAMA3) ? 3 : 1;
    u64 k = i;
    while (k < n && (k - i) < max_run && cp_is_number(&cps[k])) k++;
    return k - i;
}

/* alt4: ' '?[^\s\p{L}\p{N}]+[\r\n]* -- an optional literal space (not any
 * \s -- specifically U+0020), one-or-more "other" chars (not whitespace,
 * letter, or number), then trailing CR/LF. */
static u64 match_alt4(const DecodedCp* cps, u64 n, u64 i) {
    u64 j = i;
    if (cps[i].cp == 0x20) {
        if (i + 1 < n && cp_is_other(&cps[i + 1])) {
            j = i + 1;
        }
    }
    u64 k = j;
    while (k < n && cp_is_other(&cps[k])) k++;
    u64 other_count = k - j;
    if (other_count == 0) return 0;
    u64 trail = 0;
    while (k + trail < n && cp_is_crlf(&cps[k + trail])) trail++;
    return (j - i) + other_count + trail;
}

/* alt5: \s*[\r\n]+ -- \s* is greedy but must backtrack to leave >=1 CR/LF
 * for the mandatory tail. Since \s* first tries the WHOLE maximal
 * whitespace run, and everything after the run's rightmost CR/LF is (by
 * definition of "rightmost") not CR/LF, the tail can only ever end up
 * matching exactly that one position. So: match length = (rightmost
 * CR/LF's index within the run) - i + 1; no match if the run has no CR/LF
 * at all. */
static u64 match_alt5(const DecodedCp* cps, u64 n, u64 i) {
    if (!cp_is_ws(&cps[i])) return 0;
    u64 j = i;
    i64 last_break = -1;
    while (j < n && cp_is_ws(&cps[j])) {
        if (cp_is_crlf(&cps[j])) last_break = (i64)j;
        j++;
    }
    if (last_break < 0) return 0;
    return (u64)last_break - i + 1;
}

/* alt6: \s+(?!\S) -- the maximal whitespace run, minus its last char,
 * UNLESS the run reaches end-of-input (nothing there to be \S, so the
 * lookahead trivially holds and the whole run matches). Fails (0) when the
 * run is exactly 1 char and more input follows (can't backtrack \s+ below
 * 1 occurrence). */
static u64 match_alt6(const DecodedCp* cps, u64 n, u64 i) {
    if (!cp_is_ws(&cps[i])) return 0;
    u64 j = i;
    while (j < n && cp_is_ws(&cps[j])) j++;
    u64 run = j - i;
    if (j == n) return run;
    return (run >= 2) ? (run - 1) : 0;
}

/* alt7: \s+ -- any remaining whitespace run, unconditional. */
static u64 match_alt7(const DecodedCp* cps, u64 n, u64 i) {
    if (!cp_is_ws(&cps[i])) return 0;
    u64 j = i;
    while (j < n && cp_is_ws(&cps[j])) j++;
    return j - i;
}

/* Returns how many codepoints starting at cps[i] the first matching
 * alternative consumes (always > 0 for i < n -- see the block comment
 * above this section). */
static u64 match_fragment(const DecodedCp* cps, u64 n, u64 i,
                           TokPreType pre) {
    u64 m;
    if ((m = match_alt1(cps, n, i)) > 0) return m;
    if ((m = match_alt2(cps, n, i)) > 0) return m;
    if ((m = match_alt3(cps, n, i, pre)) > 0) return m;
    if ((m = match_alt4(cps, n, i)) > 0) return m;
    if ((m = match_alt5(cps, n, i)) > 0) return m;
    if ((m = match_alt6(cps, n, i)) > 0) return m;
    if ((m = match_alt7(cps, n, i)) > 0) return m;
    fatal("tok: internal -- the pre-tokenizer matched nothing at "
          "codepoint index %llu (cp=U+%04X) -- every codepoint must be "
          "letter/number/whitespace/other and alt4/alt7 always match "
          "the last two; this should be unreachable",
          (unsigned long long)i, cps[i].cp);
    return 0; /* unreachable */
}

/* Decodes utf8[0..len) into `out` (caller-sized >= len entries -- codepoint
 * count can never exceed byte count) AND, in the same pass, writes each
 * codepoint's CANONICAL (minimal, non-overlong) UTF-8 re-encoding into
 * `canon` (caller-sized >= len*3 bytes -- see the block comment above
 * utf8_decode_one: the worst-case expansion is 1 original byte -> one
 * U+FFFD -> 3 canonical bytes, achieved when every input byte is
 * independently invalid). This canonical buffer, not the original `buf`,
 * is what fragments are sliced from for BPE (tok_encode) -- necessary
 * because an overlong or U+FFFD-substituted codepoint's canonical bytes
 * differ from its original raw bytes, and that's what the oracle actually
 * byte-remaps. Returns the codepoint count; *canon_len_out receives the
 * total bytes written to `canon`. */
static u64 decode_utf8_all(const u8* buf, u64 len, DecodedCp* out, u8* canon,
                            u64* canon_len_out) {
    u64 n = 0;
    u64 pos = 0;
    u64 cw = 0;
    while (pos < len) {
        u32 clen;
        u32 cp = utf8_decode_one(buf, len, pos, &clen);
        u8  enc[4];
        u32 enc_len = utf8_encode_cpt(cp, enc);
        memcpy(canon + cw, enc, enc_len);
        out[n].cp = cp;
        out[n].canon_off = cw;
        out[n].canon_len = enc_len;
        out[n].flags = unicode_cpt_flags(cp);
        n++;
        cw += enc_len;
        pos += clen;
    }
    *canon_len_out = cw;
    return n;
}

/* ===========================================================================
 * Hash tables
 * ===========================================================================
 */

static u64 fnv1a(const char* s, u64 len) {
    u64 h = 14695981039346656037ULL;
    for (u64 i = 0; i < len; i++) {
        h ^= (u8)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* splitmix64 finalizer -- a standard, well-mixed integer hash. */
static u64 hash_u64(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

/* Smallest power of 2 that is >= want (minimum 16). Accumulates in u64:
 * `cap` doubling past 2^31 would wrap a u32 accumulator to 0, at which
 * point `cap < want` is true forever -- a silent infinite loop, the one
 * failure mode this codebase's doctrine ("loud failures, no silent
 * fallback") forbids. Only reachable via a hostile vocab/merge table
 * whose declared count is itself implausible (xcalloc would likely
 * OOM-fatal first for a real allocation of that size, but the loop must
 * not spin forever getting there), so fatal() rather than silently
 * wrapping if the required capacity would not fit the u32 table this
 * returns into. */
static u32 next_pow2_at_least(u32 want) {
    u64 cap = 16;
    while (cap < (u64)want) cap <<= 1;
    if (cap > UINT32_MAX) {
        fatal("tok: internal -- required hash-table capacity %llu exceeds "
              "what a u32-indexed table can hold (max %u)",
              (unsigned long long)cap, UINT32_MAX);
    }
    return (u32)cap;
}

/* ---- string(bytes,len) -> vocab id map ----
 * Keys point into Tok->vocab_str[], which the map does not own -- callers
 * must free the map (strmap_free) before freeing anything the keys point
 * into stops being safe.
 *
 * Built by tok_from_gguf() to resolve merge-rule halves. It is then FREED
 * for qwen2 (nothing else needs it) and RETAINED IN Tok for llama-bpe,
 * whose ignore_merges rule asks "is this whole fragment itself a vocab
 * entry?" on the hot path -- see bpe_encode_fragment. Retaining it costs
 * next_pow2(2*vocab_size) slots (~6 MB on Llama-3.2's 128k vocab), which
 * is why it is conditional rather than unconditional. Read-only after
 * construction, so sharing one Tok across the pool's threads stays safe. */

typedef struct {
    const char* key;
    u32         key_len;
    u32         id;
    bool        used;
} StrSlot;

typedef struct {
    StrSlot* slots;
    u32      cap;
    u32      mask;
} StrMap;

static void strmap_init(StrMap* m, u32 want_entries) {
    u32 cap = next_pow2_at_least(want_entries < (UINT32_MAX / 2)
                                      ? want_entries * 2
                                      : UINT32_MAX);
    m->slots = (StrSlot*)xcalloc(cap, sizeof(StrSlot));
    m->cap = cap;
    m->mask = cap - 1;
}

/* Duplicate keys keep the FIRST id inserted (silently) -- a well-formed
 * BPE vocab shouldn't have duplicate token strings, but tolerating one
 * rather than fataling keeps this map's only job (string->id resolution
 * for merge-rule halves) robust to that theoretical edge case. */
static void strmap_insert(StrMap* m, const char* key, u32 key_len, u32 id) {
    u64 h = fnv1a(key, key_len);
    u32 i = (u32)h & m->mask;
    for (;;) {
        if (!m->slots[i].used) {
            m->slots[i].used = true;
            m->slots[i].key = key;
            m->slots[i].key_len = key_len;
            m->slots[i].id = id;
            return;
        }
        if (m->slots[i].key_len == key_len &&
            memcmp(m->slots[i].key, key, key_len) == 0) {
            return; /* duplicate key: keep first */
        }
        i = (i + 1) & m->mask;
    }
}

static bool strmap_find(const StrMap* m, const char* key, u32 key_len,
                         u32* out_id) {
    u64 h = fnv1a(key, key_len);
    u32 i = (u32)h & m->mask;
    for (u32 probes = 0; probes <= m->mask; probes++) {
        if (!m->slots[i].used) return false;
        if (m->slots[i].key_len == key_len &&
            memcmp(m->slots[i].key, key, key_len) == 0) {
            *out_id = m->slots[i].id;
            return true;
        }
        i = (i + 1) & m->mask;
    }
    return false;
}

static void strmap_free(StrMap* m) { free(m->slots); }

/* ---- permanent (id_left,id_right) -> {rank,merged_id} map (runtime) ----
 * Invariant this relies on (standard BPE construction property): every
 * symbol that can ever exist mid-merge is either one of the 256 base-byte
 * vocab tokens or the result of some earlier merge rule -- so a merge
 * rule's two halves, and their concatenation, are ALWAYS present in the
 * vocab by the time tok_from_gguf() processes tokenizer.ggml.merges. This
 * lets init time resolve (left_string,right_string)->merged_id once via
 * the vocab string map, so the runtime merge loop never touches a string,
 * only these 3 integers. */

typedef struct {
    u64  key; /* (id_left << 32) | id_right */
    u32  rank;
    u32  merged_id;
    bool used;
} MergeSlot;

typedef struct {
    MergeSlot* slots;
    u32        cap;
    u32        mask;
} MergeMap;

static void mergemap_init(MergeMap* m, u32 want_entries) {
    u32 cap = next_pow2_at_least(want_entries < (UINT32_MAX / 2)
                                      ? want_entries * 2
                                      : UINT32_MAX);
    m->slots = (MergeSlot*)xcalloc(cap, sizeof(MergeSlot));
    m->cap = cap;
    m->mask = cap - 1;
}

static void mergemap_insert(MergeMap* m, u32 id_left, u32 id_right, u32 rank,
                             u32 merged_id) {
    u64 key = ((u64)id_left << 32) | (u64)id_right;
    u64 h = hash_u64(key);
    u32 i = (u32)h & m->mask;
    for (;;) {
        if (!m->slots[i].used) {
            m->slots[i].used = true;
            m->slots[i].key = key;
            m->slots[i].rank = rank;
            m->slots[i].merged_id = merged_id;
            return;
        }
        if (m->slots[i].key == key) {
            fatal("tok: tokenizer.ggml.merges -- duplicate rule for pair "
                  "(%u,%u) at ranks %u and %u",
                  id_left, id_right, m->slots[i].rank, rank);
        }
        i = (i + 1) & m->mask;
    }
}

static bool mergemap_find(const MergeMap* m, u32 id_left, u32 id_right,
                           u32* out_rank, u32* out_merged) {
    u64 key = ((u64)id_left << 32) | (u64)id_right;
    u64 h = hash_u64(key);
    u32 i = (u32)h & m->mask;
    for (u32 probes = 0; probes <= m->mask; probes++) {
        if (!m->slots[i].used) return false;
        if (m->slots[i].key == key) {
            *out_rank = m->slots[i].rank;
            *out_merged = m->slots[i].merged_id;
            return true;
        }
        i = (i + 1) & m->mask;
    }
    return false;
}

/* ===========================================================================
 * Special-token table -- built from tokenizer.ggml.token_type, llama.cpp's
 * llama_token_type enum. Only CONTROL and USER_DEFINED entries are ever
 * placed in Tok->specials; NORMAL (ordinary byte-BPE vocab, including the
 * 256 base bytes), UNUSED (e.g. `[PAD151669]`), UNDEFINED, UNKNOWN, and
 * BYTE never participate in special-token matching (probed decisive
 * against the real model).
 * ===========================================================================
 */

typedef enum {
    TOK_TYPE_UNDEFINED    = 0,
    TOK_TYPE_NORMAL        = 1,
    TOK_TYPE_UNKNOWN       = 2,
    TOK_TYPE_CONTROL       = 3,
    TOK_TYPE_USER_DEFINED  = 4,
    TOK_TYPE_UNUSED        = 5,
    TOK_TYPE_BYTE          = 6,
} TokLlamaTokenType;

/* `str`/`len` point into the owning Tok's vocab_str[id]/vocab_len[id] --
 * NOT separately owned or NUL-terminated-by-convention here (vocab_str
 * entries happen to be NUL-terminated, but specials_find_longest below
 * only ever uses len-bounded memcmp, never strlen/strcmp). Stored as their
 * LITERAL vocab bytes (unlike ordinary byte-BPE tokens, special-token
 * strings are NOT GPT-2-remapped), so matching is a direct memcmp against
 * raw input bytes. */
typedef struct {
    const char* str;
    u32         len;
    u32         id;
    bool        is_control; /* true: CONTROL(3); false: USER_DEFINED(4) */
} SpecialEntry;

/* ===========================================================================
 * Tok
 * ===========================================================================
 */

struct Tok {
    u32    vocab_size;
    char** vocab_str; /* [vocab_size], owned, NUL-terminated */
    u32*   vocab_len; /* [vocab_size] */

    u32 byte_to_cpt[256];
    i16 cpt_to_byte[TOK_CPT_TABLE_SIZE];
    u32 byte_to_id[256]; /* vocab id of each raw byte's single-byte token */

    MergeMap merges;

    TokPreType pre_type;

    /* llama-bpe's ignore_merges: emit a whole-fragment vocab entry
       directly rather than merging into it. `vocab_map` is populated ONLY
       when this is true (slots==NULL otherwise), and `max_token_len` is
       the longest vocab string in bytes -- a fragment longer than that
       cannot be a vocab entry, which lets the hot path reject most
       fragments without hashing anything. */
    bool ignore_merges;
    StrMap vocab_map;
    u32    max_token_len;

    u32  bos_id;
    u32  eos_id;
    bool add_bos_token;

    SpecialEntry* specials;   /* [n_specials], owned array (entries' str
                                  point into vocab_str, not separately
                                  owned) -- CONTROL/USER_DEFINED only */
    u32           n_specials;
    u64           special_first_byte[4]; /* 256-bit dispatch mask for specials */
    /* [vocab_size]: 1 where tok_decode copies the vocab string AS STORED
     * (CONTROL and USER_DEFINED -- a special's text is kept literally, not
     * GPT-2-remapped, which is also what llama.cpp's token_to_piece copies).
     * Audit 2026-11-12, E-018: the remap path refused any such string holding
     * a byte outside the map (a space, a non-Latin-1 character) by exiting
     * the process, the first time the model generated it. */
    u8*           raw_piece;
    u32 im_start_id; /* vocab id of literal "<|im_start|>", or UINT32_MAX
                         if this model's special table has none -- cached
                         at init so tok_apply_chatml never re-scans the
                         table per call; the fatal for
                         "model lacks it" fires at tok_apply_chatml() CALL
                         time, not here, so tok_from_gguf() still succeeds
                         for any valid gpt2/qwen2 model regardless of
                         whether it has ChatML-style specials at all. */
    u32 im_end_id;   /* same, for literal "<|im_end|>" */
    /* Llama-3 header format (M7). Same caching rule and the same
     * call-time-fatal rule as the ChatML pair above: a model with none
     * of these still loads, and only tok_apply_llama3 refuses. */
    u32 bot_id;       /* "<|begin_of_text|>" -- the template's FIRST
                          statement is {{- bos_token }}, so this format
                          emits BOS ITSELF; see tok_apply_llama3. */
    u32 hdr_start_id; /* "<|start_header_id|>" */
    u32 hdr_end_id;   /* "<|end_header_id|>" */
    u32 eot_id;       /* "<|eot_id|>" */
};

Tok* tok_from_gguf(const GgufFile* f) {
    const char* model = gguf_meta_str(f, "tokenizer.ggml.model");
    if (strcmp(model, "gpt2") != 0) {
        fatal("tok: tokenizer.ggml.model is '%s' -- expected 'gpt2' -- "
              "only the gpt2/qwen2 byte-BPE tokenizer is implemented",
              model);
    }
    const char* pre = gguf_meta_str(f, "tokenizer.ggml.pre");
    TokPreType  pre_type;
    if (strcmp(pre, "qwen2") == 0) {
        pre_type = TOK_PRE_QWEN2;
    } else if (strcmp(pre, "llama-bpe") == 0) {
        pre_type = TOK_PRE_LLAMA3;
    } else {
        fatal("tok: tokenizer.ggml.pre is '%s' -- expected 'qwen2' or "
              "'llama-bpe' -- only those two pre-tokenizer regexes are "
              "implemented",
              pre);
    }

    u64 vocab_size64 = gguf_meta_arr_len(f, "tokenizer.ggml.tokens");
    if (vocab_size64 == 0 || vocab_size64 > UINT32_MAX) {
        fatal("tok: tokenizer.ggml.tokens has implausible length %llu",
              (unsigned long long)vocab_size64);
    }
    u32 vocab_size = (u32)vocab_size64;

    Tok* t = (Tok*)xcalloc(1, sizeof(Tok));
    t->pre_type = pre_type;
    t->vocab_size = vocab_size;
    t->vocab_str = (char**)xcalloc(vocab_size, sizeof(char*));
    t->vocab_len = (u32*)xcalloc(vocab_size, sizeof(u32));

    StrMap smap;
    strmap_init(&smap, vocab_size);

    for (u32 id = 0; id < vocab_size; id++) {
        const char* s = gguf_meta_arr_str(f, "tokenizer.ggml.tokens", id);
        size_t      slen = strlen(s);
        char*       owned = (char*)xmalloc(slen + 1);
        memcpy(owned, s, slen + 1);
        t->vocab_str[id] = owned;
        t->vocab_len[id] = (u32)slen;
        if ((u32)slen > t->max_token_len) t->max_token_len = (u32)slen;
        strmap_insert(&smap, owned, (u32)slen, id);
    }

    build_byte_unicode_maps(t->byte_to_cpt, t->cpt_to_byte);

    /* byte -> vocab id (also asserts the "all 256 bytes are in the vocab
     * as single tokens" invariant, which the merge loop's base case and
     * tok_encode both depend on). */
    for (u32 b = 0; b < 256; b++) {
        u8  enc[4];
        u32 enc_len = utf8_encode_cpt(t->byte_to_cpt[b], enc);
        u32 id;
        if (!strmap_find(&smap, (const char*)enc, enc_len, &id)) {
            fatal("tok: byte 0x%02x's GPT-2 remap codepoint U+%04X has no "
                  "matching single-byte vocab entry -- every raw byte must "
                  "be representable in this tokenizer's vocab",
                  b, t->byte_to_cpt[b]);
        }
        t->byte_to_id[b] = id;
    }

    u64 merge_count64 = gguf_meta_arr_len(f, "tokenizer.ggml.merges");
    if (merge_count64 > UINT32_MAX) {
        fatal("tok: tokenizer.ggml.merges has implausible length %llu",
              (unsigned long long)merge_count64);
    }
    u32 merge_count = (u32)merge_count64;
    mergemap_init(&t->merges, merge_count > 0 ? merge_count : 1);

    for (u32 rank = 0; rank < merge_count; rank++) {
        const char* line = gguf_meta_arr_str(f, "tokenizer.ggml.merges", rank);
        size_t      llen = strlen(line);
        const char* sp = (const char*)memchr(line, ' ', llen);
        if (!sp) {
            fatal("tok: tokenizer.ggml.merges[%u] = '%s' has no space "
                  "separator between its two halves",
                  rank, line);
        }
        size_t alen = (size_t)(sp - line);
        size_t blen = llen - alen - 1;
        const char* a = line;
        const char* b = sp + 1;

        u32 id_a, id_b, id_ab;
        if (!strmap_find(&smap, a, (u32)alen, &id_a)) {
            fatal("tok: tokenizer.ggml.merges[%u] left half '%.*s' not "
                  "found in vocab",
                  rank, (int)alen, a);
        }
        if (!strmap_find(&smap, b, (u32)blen, &id_b)) {
            fatal("tok: tokenizer.ggml.merges[%u] right half '%.*s' not "
                  "found in vocab",
                  rank, (int)blen, b);
        }
        char* ab = (char*)xmalloc(alen + blen);
        memcpy(ab, a, alen);
        memcpy(ab + alen, b, blen);
        if (!strmap_find(&smap, ab, (u32)(alen + blen), &id_ab)) {
            fatal("tok: tokenizer.ggml.merges[%u] merged form '%.*s' not "
                  "found in vocab",
                  rank, (int)(alen + blen), ab);
        }
        free(ab);

        mergemap_insert(&t->merges, id_a, id_b, rank, id_ab);
    }

    /* llama-bpe sets ignore_merges (llama-vocab.cpp:2145): a fragment that
     * is itself a vocab entry is emitted as that one id instead of being
     * run through the merge loop. That needs the vocab string map to
     * OUTLIVE construction, so it is handed to Tok here and freed by
     * tok_free(); qwen2 keeps the original behaviour of dropping it, and
     * pays nothing. Keys point into t->vocab_str[], which tok_free()
     * releases after the map. */
    t->ignore_merges = (pre_type == TOK_PRE_LLAMA3);
    if (t->ignore_merges) {
        t->vocab_map = smap;
    } else {
        strmap_free(&smap);
    }

    /* ⚠ bos_token_id is OPTIONAL in GGUF and this loader used to REQUIRE
     * it, which is stricter than its own use: bos_id is read at exactly
     * one site (encode_entry's `add_special && add_bos_token` branch), and
     * add_bos_token itself is read below with the OPTIONAL accessor. So a
     * file that would never have its bos_id read was refused for not
     * carrying it -- found 2026-09-05 on unsloth's
     * Qwen3-4B-Instruct-2507-Q4_K_M, whose tensor table is byte-identical
     * to bartowski's and which omits this key with add_bos_token=0.
     *
     * Read it optionally; validate it where it is actually CONSUMED. A
     * present-but-out-of-range id is still a hard error whether or not
     * add_bos_token is set, because a wrong id in the file is a defect in
     * the file either way and staying silent about it would trade one
     * over-strictness for an under-strictness. */
    bool has_bos = gguf_meta_has(f, "tokenizer.ggml.bos_token_id");
    i64  bos64   = 0;
    if (has_bos) {
        bos64 = gguf_meta_i64(f, "tokenizer.ggml.bos_token_id");
        if (bos64 < 0 || (u64)bos64 >= vocab_size) {
            fatal("tok: tokenizer.ggml.bos_token_id %lld out of vocab range "
                  "[0,%u)",
                  (long long)bos64, vocab_size);
        }
    }
    i64 eos64 = gguf_meta_i64(f, "tokenizer.ggml.eos_token_id");
    if (eos64 < 0 || (u64)eos64 >= vocab_size) {
        fatal("tok: tokenizer.ggml.eos_token_id %lld out of vocab range "
              "[0,%u)",
              (long long)eos64, vocab_size);
    }
    t->eos_id = (u32)eos64;
    /* ⚠ The DEFAULT here is decided by the pre-tokenizer, not by GGUF.
     * llama.cpp's base default is false (llama-vocab.cpp:1815) and the
     * LLAMA3 pre-type raises it to true (:2144-2146); the GGUF key
     * overrides whichever it is, but only WHEN PRESENT (:2557,
     * required=false). Llama-3.2-3B-Instruct carries no add_bos_token key
     * at all, so reading it with a hardcoded 0 default silently drops
     * token 128000 from position 0 of every prompt -- a guaranteed
     * divergence from the reference implementation that produces no
     * error and would present as an architecture bug. */
    i64 add_bos_default = (pre_type == TOK_PRE_LLAMA3) ? 1 : 0;
    t->add_bos_token =
        gguf_meta_i64_or(f, "tokenizer.ggml.add_bos_token",
                          add_bos_default) != 0;

    /* The one combination that cannot be served: asked to prepend a token
     * whose id was never supplied. Refusing here rather than defaulting to
     * 0 is the point -- id 0 is a real token in every vocab, so a default
     * would corrupt every prompt silently. */
    if (t->add_bos_token && !has_bos) {
        fatal("tok: tokenizer.ggml.add_bos_token is set but "
              "tokenizer.ggml.bos_token_id is absent -- cannot prepend a "
              "begin-of-sequence token whose id this model does not "
              "declare");
    }
    t->bos_id = (u32)bos64;

    /* ---- special-token table ----
     * Deliberately built LAST (after tokens/merges/byte_to_id are already
     * fully validated above): this key's own validation must never mask
     * or reorder an earlier fatal (e.g. tiny_tok_missing_byte.gguf's
     * "byte 0x41 has no vocab entry" -- that fixture carries no
     * token_type array at all, and must still fatal on the MISSING-BYTE
     * check, not a token_type-required check it never gets to). */
    if (!gguf_meta_has(f, "tokenizer.ggml.token_type")) {
        fatal("tok: tokenizer.ggml.token_type is required but absent from "
              "this model -- the special-token table (CONTROL/USER_DEFINED "
              "entries, e.g. <|im_start|>) cannot be built without it");
    }
    u64 tt_len = gguf_meta_arr_len(f, "tokenizer.ggml.token_type");
    if (tt_len != (u64)vocab_size) {
        fatal("tok: tokenizer.ggml.token_type has length %llu, expected "
              "%u (== tokenizer.ggml.tokens length)",
              (unsigned long long)tt_len, vocab_size);
    }

    t->specials = (SpecialEntry*)xcalloc(vocab_size > 0 ? vocab_size : 1,
                                          sizeof(SpecialEntry));
    t->raw_piece = (u8*)xcalloc(vocab_size > 0 ? vocab_size : 1, 1);
    t->n_specials = 0;
    for (u32 id = 0; id < vocab_size; id++) {
        i64 ty = gguf_meta_arr_i64(f, "tokenizer.ggml.token_type", id);
        if (ty < 0 || ty > 6) {
            fatal("tok: tokenizer.ggml.token_type[%u] = %lld out of range "
                  "0..6 (llama_token_type: 0 UNDEFINED, 1 NORMAL, "
                  "2 UNKNOWN, 3 CONTROL, 4 USER_DEFINED, 5 UNUSED, 6 BYTE)",
                  id, (long long)ty);
        }
        if (ty != TOK_TYPE_CONTROL && ty != TOK_TYPE_USER_DEFINED) continue;
        t->raw_piece[id] = 1;
        SpecialEntry* e = &t->specials[t->n_specials++];
        e->str = t->vocab_str[id];
        e->len = t->vocab_len[id];
        e->id = id;
        e->is_control = (ty == TOK_TYPE_CONTROL);
        if (e->len > 0) {
            u8 b0 = (u8)e->str[0];
            t->special_first_byte[b0 >> 6] |= 1ull << (b0 & 63);
        }
    }
    /* Shrink to the actual count -- vocab_size was a worst-case upper
     * bound (every id CONTROL/USER_DEFINED), but the real ratio is tiny
     * (26 of 151936 on the reference model). xrealloc never fails on a
     * shrink in practice, and even if the allocator relocates, n_specials
     * elements are preserved (realloc's contract). */
    t->specials = (SpecialEntry*)xrealloc(
        t->specials, (t->n_specials > 0 ? t->n_specials : 1) * sizeof(SpecialEntry));

    t->im_start_id = UINT32_MAX;
    t->im_end_id = UINT32_MAX;
    t->bot_id = UINT32_MAX;
    t->hdr_start_id = UINT32_MAX;
    t->hdr_end_id = UINT32_MAX;
    t->eot_id = UINT32_MAX;
    for (u32 i = 0; i < t->n_specials; i++) {
        const SpecialEntry* e = &t->specials[i];
        if (e->len == 12 && memcmp(e->str, "<|im_start|>", 12) == 0) {
            t->im_start_id = e->id;
        }
        if (e->len == 10 && memcmp(e->str, "<|im_end|>", 10) == 0) {
            t->im_end_id = e->id;
        }
        if (e->len == 17 && memcmp(e->str, "<|begin_of_text|>", 17) == 0) {
            t->bot_id = e->id;
        }
        if (e->len == 19 && memcmp(e->str, "<|start_header_id|>", 19) == 0) {
            t->hdr_start_id = e->id;
        }
        if (e->len == 17 && memcmp(e->str, "<|end_header_id|>", 17) == 0) {
            t->hdr_end_id = e->id;
        }
        if (e->len == 10 && memcmp(e->str, "<|eot_id|>", 10) == 0) {
            t->eot_id = e->id;
        }
    }

    return t;
}

void tok_free(Tok* t) {
    if (!t) return;
    /* Before vocab_str: the map's keys point INTO those strings. free()
       never dereferences them, so the order is defensive rather than
       load-bearing -- but a later change that walked the map here would
       depend on it. NULL slots (the qwen2 path freed it at init) is a
       no-op for free(). */
    strmap_free(&t->vocab_map);
    for (u32 i = 0; i < t->vocab_size; i++) free(t->vocab_str[i]);
    free(t->vocab_str);
    free(t->vocab_len);
    free(t->merges.slots);
    free(t->specials); /* entries' str point into vocab_str, freed above --
                           only the array itself is separately owned */
    free(t->raw_piece);
    free(t);
}

/* ===========================================================================
 * BPE merge loop
 * ===========================================================================
 * IMPORTANT: this operates on the fragment's CANONICAL bytes (from
 * decode_utf8_all's `canon` buffer), not the fragment's ORIGINAL raw bytes
 * and not the "classification" codepoints match_fragment() used to find
 * the fragment boundary -- three related but distinct things:
 *   - classification codepoint: what match_alt1..7 look at (letter/
 *     number/whitespace/other) to decide fragment boundaries.
 *   - canonical bytes: that same codepoint's minimal UTF-8 re-encoding --
 *     identical to the original input bytes for well-formed UTF-8, but
 *     DIFFERENT for an overlong sequence (shrinks) or a structural-decode
 *     failure (becomes U+FFFD's 3 bytes EF BF BD) -- see the block comment
 *     above utf8_decode_one for the oracle probing that established this.
 *   - BPE symbols: each canonical byte, individually remapped through
 *     byte_to_id[] as the STARTING symbol -- e.g. a 2-canonical-byte
 *     codepoint like U+00E9 (UTF-8 C3 A9, one letter, one fragment) starts
 *     BPE as TWO symbols, which may or may not merge back together
 *     depending on the trained merge table.
 * Byte-level BPE is intentionally agnostic to whether those canonical
 * bytes came from valid, overlong, or altogether-invalid input -- every
 * byte 0..255 has a byte_to_id[] entry, so this can never fail on content.
 */

/* Emits one id under the caller-owns-with-a-cap rule: WRITTEN only while it
 * fits, COUNTED always. Audit 2026-11-12, E-018: every encode path used to call
 * fatal() -- exit(1), with no trap armed outside stoke_open -- the moment `cap`
 * ran out, while stoke.h promises stoke_tokenize "returns the count it WOULD
 * have written; a return greater than cap means size a buffer this big and
 * call again". Saturates rather than wrapping: a count that wrapped to a small
 * number would read as "it fit". */
static void put_id(u32* ids, u32* n_out, u32 cap, u32 id) {
    if (*n_out < cap) ids[*n_out] = id;
    if (*n_out != UINT32_MAX) (*n_out)++;
}

/* llama-bpe's ignore_merges (llama-vocab.cpp:618): if the WHOLE fragment,
 * in GPT-2 byte->unicode remapped space, is itself a vocab entry, that id
 * is emitted and the merge loop never runs. The remapped space is the
 * point -- the vocab stores 'Ġ' for a space, so the raw bytes would never
 * match. `scratch` is caller-owned and must hold 2*nbytes (every remapped
 * codepoint is 1 or 2 UTF-8 bytes: printable ASCII stays itself, and every
 * other byte maps into U+00A1..U+0142); it is a parameter rather than
 * state on Tok because one Tok is shared across the pool's threads.
 *
 * Returns true if it emitted. The length guard is exact, not a heuristic:
 * remapping never shrinks, so a fragment longer than the longest vocab
 * string cannot possibly be one. */
static bool ignore_merges_whole_fragment(const Tok* t, const u8* bytes,
                                          u64 nbytes, u8* scratch, u32* ids,
                                          u32* n_out, u32 cap) {
    if (nbytes > (u64)t->max_token_len) return false;
    u64 w = 0;
    for (u64 i = 0; i < nbytes; i++) {
        w += utf8_encode_cpt(t->byte_to_cpt[bytes[i]], scratch + w);
        if (w > (u64)t->max_token_len) return false;
    }
    u32 id;
    if (!strmap_find(&t->vocab_map, (const char*)scratch, (u32)w, &id)) {
        return false;
    }
    put_id(ids, n_out, cap, id);
    return true;
}

typedef struct {
    u32  sym;
    u32  prev;
    u32  next;
    u32  ver;
    bool alive;
} BpeNode;

typedef struct {
    u32 rank;
    u32 merged_id;
    u32 left;
    u32 right;
    u32 left_ver;
    u32 right_ver;
} BpeHeapEntry;

static inline bool bpe_heap_less(const BpeHeapEntry* a, const BpeHeapEntry* b) {
    /* Leftmost position wins on equal rank -- matches the linear scan's
     * strict `rank < best_rank` tie-break because node indices stay ordered. */
    return a->rank < b->rank || (a->rank == b->rank && a->left < b->left);
}

static void bpe_heap_push(BpeHeapEntry** heap, u64* len, u64* cap,
                          BpeHeapEntry e) {
    if (*len == *cap) {
        u64 ncap = (*cap == 0) ? 16u : (*cap * 2u);
        *heap = (BpeHeapEntry*)xrealloc(*heap, (size_t)ncap * sizeof(BpeHeapEntry));
        *cap = ncap;
    }
    u64 i = (*len)++;
    BpeHeapEntry* h = *heap;
    while (i > 0) {
        u64 p = (i - 1u) >> 1;
        if (!bpe_heap_less(&e, &h[p])) break;
        h[i] = h[p];
        i = p;
    }
    h[i] = e;
}

static BpeHeapEntry bpe_heap_pop(BpeHeapEntry* h, u64* len) {
    BpeHeapEntry top = h[0];
    u64 n = --(*len);
    if (n > 0) {
        BpeHeapEntry x = h[n];
        u64 i = 0;
        for (;;) {
            u64 l = (i << 1) + 1u;
            if (l >= n) break;
            u64 r = l + 1u;
            u64 c = (r < n && bpe_heap_less(&h[r], &h[l])) ? r : l;
            if (!bpe_heap_less(&h[c], &x)) break;
            h[i] = h[c];
            i = c;
        }
        h[i] = x;
    }
    return top;
}

static void bpe_encode_fragment(const Tok* t, const u8* bytes, u64 nbytes,
                                 u32* ids, u32* n_out, u32 cap,
                                 u8* remap_scratch) {
    if (nbytes == 0) return;

    if (t->ignore_merges &&
        ignore_merges_whole_fragment(t, bytes, nbytes, remap_scratch, ids,
                                      n_out, cap)) {
        return;
    }

    if (nbytes == 1) {
        put_id(ids, n_out, cap, t->byte_to_id[bytes[0]]);
        return;
    }

    BpeNode* nodes = (BpeNode*)xmalloc((size_t)nbytes * sizeof(BpeNode));
    for (u64 i = 0; i < nbytes; i++) {
        nodes[i].sym   = t->byte_to_id[bytes[i]];
        nodes[i].prev  = (i == 0) ? UINT32_MAX : (u32)(i - 1u);
        nodes[i].next  = (i + 1u == nbytes) ? UINT32_MAX : (u32)(i + 1u);
        nodes[i].ver   = 0u;
        nodes[i].alive = true;
    }

    u64           h_len = 0;
    u64           h_cap = nbytes;
    BpeHeapEntry* heap  = (BpeHeapEntry*)xmalloc((size_t)h_cap * sizeof(BpeHeapEntry));

    for (u64 i = 0; i + 1 < nbytes; i++) {
        u32 rank, merged_id;
        if (mergemap_find(&t->merges, nodes[i].sym, nodes[i + 1].sym, &rank,
                          &merged_id)) {
            BpeHeapEntry e = {rank, merged_id, (u32)i, (u32)(i + 1u), 0u, 0u};
            bpe_heap_push(&heap, &h_len, &h_cap, e);
        }
    }

    while (h_len > 0) {
        BpeHeapEntry top = bpe_heap_pop(heap, &h_len);
        u32 left  = top.left;
        u32 right = top.right;
        if (!nodes[left].alive || !nodes[right].alive) continue;
        if (nodes[left].next != right) continue;
        if (nodes[left].ver != top.left_ver ||
            nodes[right].ver != top.right_ver) {
            continue;
        }

        nodes[left].sym = top.merged_id;
        nodes[left].ver++;
        u32 rnext = nodes[right].next;
        nodes[left].next = rnext;
        if (rnext != UINT32_MAX) nodes[rnext].prev = left;
        nodes[right].alive = false;

        u32 lprev = nodes[left].prev;
        if (lprev != UINT32_MAX) {
            u32 rank, merged_id;
            if (mergemap_find(&t->merges, nodes[lprev].sym, nodes[left].sym,
                              &rank, &merged_id)) {
                BpeHeapEntry e = {rank, merged_id, lprev, left,
                                  nodes[lprev].ver, nodes[left].ver};
                bpe_heap_push(&heap, &h_len, &h_cap, e);
            }
        }
        if (rnext != UINT32_MAX) {
            u32 rank, merged_id;
            if (mergemap_find(&t->merges, nodes[left].sym, nodes[rnext].sym,
                              &rank, &merged_id)) {
                BpeHeapEntry e = {rank, merged_id, left, rnext,
                                  nodes[left].ver, nodes[rnext].ver};
                bpe_heap_push(&heap, &h_len, &h_cap, e);
            }
        }
    }

    for (u32 i = 0; i != UINT32_MAX; i = nodes[i].next) {
        put_id(ids, n_out, cap, nodes[i].sym);
    }
    free(heap);
    free(nodes);
}

/* ===========================================================================
 * Special-token matching
 * ===========================================================================
 */

/* Scans utf8[pos..len) for the longest exact match against the ACTIVE
 * special-token match set: USER_DEFINED entries always participate;
 * CONTROL entries participate only when `match_control` is true.
 * Matching is a direct memcmp against each candidate's literal vocab bytes
 * (special strings are stored raw, not GPT-2-remapped) -- no per-position
 * hashing, since the table is tiny (~26 entries on the real model, scanned
 * linearly; this is not the hot BPE merge loop).
 *
 * On a match, returns true with *out_id / *out_len set to the LONGEST
 * matching entry (this function is only ever called at a fixed, already-
 * leftmost `pos` by encode_partitioned below, so "leftmost" is the
 * caller's job and "longest" is this function's -- together, leftmost-
 * longest matching). Returns false if nothing matches at `pos`. Note: this
 * vocab has no special string that is a prefix of another, so the
 * longest-vs-first tie-break can never be corpus-discriminated --
 * implemented anyway for correctness on vocabs that might have one;
 * untested by the gate for that reason. */
static bool specials_find_longest(const Tok* t, const char* utf8, u64 len,
                                   u64 pos, bool match_control, u32* out_id,
                                   u32* out_len) {
    u8 b0 = (u8)utf8[pos];
    if ((t->special_first_byte[b0 >> 6] & (1ull << (b0 & 63))) == 0) {
        return false;
    }
    bool matched = false;
    u32  best_len = 0;
    u32  best_id = 0;
    for (u32 i = 0; i < t->n_specials; i++) {
        const SpecialEntry* e = &t->specials[i];
        if (e->is_control && !match_control) continue;
        if (e->len == 0 || pos + (u64)e->len > len) continue;
        if (memcmp(utf8 + pos, e->str, e->len) != 0) continue;
        if (!matched || e->len > best_len) {
            matched = true;
            best_len = e->len;
            best_id = e->id;
        }
    }
    if (matched) {
        *out_id = best_id;
        *out_len = best_len;
    }
    return matched;
}

/* The byte-BPE pipeline applied to ONE contiguous span with NO
 * special-token matching: UTF-8 decode -> qwen2 pre-tokenizer fragment
 * split -> per-fragment GPT-2 remap + merge-rank BPE. This was the
 * original tok_encode() body, before special-token partitioning was
 * layered on top -- factored out UNCHANGED (not copy-pasted) so
 * encode_partitioned() below can call it once per gap between/around
 * special-token matches, and both tok_encode() and tok_encode_special()
 * reach this identical code. Appends to `ids`/`*n_out` through put_id: past
 * `cap` it counts and does not write. No-op if len==0. */
static void bpe_encode_span(const Tok* t, const u8* utf8, u64 len, u32* ids,
                             u32* n_out, u32 cap) {
    if (len == 0) return;

    /* canon: worst case 3 canonical bytes per original byte (see the block
     * comment above utf8_decode_one and decode_utf8_all's own comment). */
    DecodedCp* cps = (DecodedCp*)xcalloc(len, sizeof(DecodedCp));
    u8*        canon = (u8*)xcalloc(len, 3);
    u64        canon_len = 0;
    u64        n_cp = decode_utf8_all(utf8, len, cps, canon, &canon_len);

    /* ignore_merges scratch, allocated per CALL (never on Tok: one Tok is
       shared by every pool thread). No fragment exceeds the span, and the
       GPT-2 remap expands each byte to at most 2, so 2x the canonical
       length is a hard bound. Nothing is allocated for qwen2. */
    u8* remap_scratch =
        t->ignore_merges ? (u8*)xcalloc(canon_len * 2 + 4, 1) : NULL;

    u64 ci = 0;
    while (ci < n_cp) {
        u64 m = match_fragment(cps, n_cp, ci, t->pre_type);
        u64 frag_end_ci = ci + m;
        u64 byte_start = cps[ci].canon_off;
        u64 byte_end =
            (frag_end_ci < n_cp) ? cps[frag_end_ci].canon_off : canon_len;

        bpe_encode_fragment(t, canon + byte_start, byte_end - byte_start,
                             ids, n_out, cap, remap_scratch);

        ci = frag_end_ci;
    }

    free(remap_scratch);
    free(cps);
    free(canon);
}

/* The shared partition algorithm behind tok_encode/tok_encode_special/
 * tok_apply_chatml. Scans utf8[0..len) left to right; every exact match
 * against the active special set (per `match_control`, see
 * specials_find_longest) is a hard boundary -- the pending gap before it
 * is byte-BPE'd via bpe_encode_span (never copy-pasted), the special's
 * own id is emitted directly (never run through BPE), and the scan
 * resumes immediately after the matched bytes. No whitespace stripping
 * around a match, no merging across the boundary. Appends to
 * `ids`/`*n_out` through put_id, special ids included: past `cap` it counts
 * and does not write. */
static void encode_partitioned(const Tok* t, const char* utf8, u64 len,
                                u32* ids, u32* n_out, u32 cap,
                                bool match_control) {
    u64 gap_start = 0;
    u64 pos = 0;
    while (pos < len) {
        u32 spec_id, spec_len;
        if (specials_find_longest(t, utf8, len, pos, match_control, &spec_id,
                                   &spec_len)) {
            if (pos > gap_start) {
                bpe_encode_span(t, (const u8*)utf8 + gap_start,
                                 pos - gap_start, ids, n_out, cap);
            }
            put_id(ids, n_out, cap, spec_id);
            pos += spec_len;
            gap_start = pos;
        } else {
            pos++;
        }
    }
    if (len > gap_start) {
        bpe_encode_span(t, (const u8*)utf8 + gap_start, len - gap_start, ids,
                         n_out, cap);
    }
}

/* ===========================================================================
 * Public encode / decode
 * ===========================================================================
 */

/* Shared body behind tok_encode/tok_encode_special: the two public entry
 * points differ ONLY in which special TYPES participate in matching
 * (`match_control`) -- every other line used to be a byte-for-byte copy
 * between the two. The BOS write is the first one either makes, so a cap of 0
 * reaches put_id's count-without-writing here before any content. */
static u32 encode_entry(const Tok* t, const char* utf8, u64 len, u32* ids,
                         u32 cap, bool add_special, bool match_control) {
    u32 n_out = 0;

    if (add_special && t->add_bos_token) put_id(ids, &n_out, cap, t->bos_id);

    if (len == 0) return n_out;

    encode_partitioned(t, utf8, len, ids, &n_out, cap, match_control);
    return n_out;
}

u32 tok_encode(const Tok* t, const char* utf8, u64 len, u32* ids, u32 cap,
               bool add_special) {
    return encode_entry(t, utf8, len, ids, cap, add_special,
                         /*match_control=*/false);
}

u32 tok_encode_special(const Tok* t, const char* utf8, u64 len, u32* ids,
                        u32 cap, bool add_special) {
    return encode_entry(t, utf8, len, ids, cap, add_special,
                         /*match_control=*/true);
}

/* ===========================================================================
 * ChatML template
 * ===========================================================================
 */

/* Fatal on u64 addition overflow: accumulate in u64, bounds-check before
 * allocating, fatal() on overflow -- every attacker-influenced size in
 * this codebase is checked, not just documented as the caller's
 * responsibility. `fn` names the actual caller for the fatal message
 * rather than hardcoding one: this helper has only ever had one caller so
 * far, but a fatal that hardcodes its first caller's name is exactly the
 * "wrong function in the message" bug this file is trying to avoid. */
static u64 checked_add_u64(u64 a, u64 b, const char* what, const char* fn) {
    if (a > UINT64_MAX - b) {
        fatal("tok: %s -- %s overflows u64 (%llu + %llu)", fn, what,
              (unsigned long long)a, (unsigned long long)b);
    }
    return a + b;
}

u32 tok_apply_chatml(const Tok* t, const StokeMsg* msgs, u32 n, u32* ids,
                      u32 cap) {
    /* Cached at init (Tok->im_start_id/im_end_id), but the fatal for
     * "this model doesn't have it" fires HERE, at call time -- not in
     * tok_from_gguf() -- so loading a model with no ChatML-style specials
     * still succeeds for tok_encode/tok_decode callers who never touch
     * this function. */
    if (t->im_start_id == UINT32_MAX) {
        fatal("tok: tok_apply_chatml -- this model's vocab has no "
              "'<|im_start|>' CONTROL/USER_DEFINED special token -- it "
              "cannot use the ChatML template");
    }
    if (t->im_end_id == UINT32_MAX) {
        fatal("tok: tok_apply_chatml -- this model's vocab has no "
              "'<|im_end|>' CONTROL/USER_DEFINED special token -- it "
              "cannot use the ChatML template");
    }

    u32 n_out = 0;
    for (u32 i = 0; i < n; i++) {
        if (n_out >= cap) {
            fatal("tok: tok_apply_chatml -- cap %u exceeded emitting "
                  "<|im_start|> for message %u",
                  cap, i);
        }
        ids[n_out++] = t->im_start_id;

        /* "{role}\n{content}" MUST be encoded as ONE string, not two
         * separate calls: the qwen2 pre-tokenizer's \s*[\r\n]+ alternative
         * (match_alt5) can span the newline into content's own leading
         * whitespace, so separate calls would tokenize differently for
         * content beginning with whitespace/newline. */
        u64   role_len = msgs[i].role_len;
        u64   content_len = msgs[i].content_len;
        u64   t1 = checked_add_u64(role_len, 1, "role_len+1", "tok_apply_chatml");
        u64   total = checked_add_u64(t1, content_len, "role_len+1+content_len",
                                       "tok_apply_chatml");
        char* buf = (char*)xmalloc((size_t)total);
        memcpy(buf, msgs[i].role, (size_t)role_len);
        buf[role_len] = '\n';
        memcpy(buf + role_len + 1, msgs[i].content, (size_t)content_len);
        /* tok_encode's match set (USER_DEFINED matched, CONTROL not) --
         * the injection-safety property: a CONTROL string like <|im_end|>
         * inside `content` is byte-BPE'd as ordinary text here, never
         * matched as a turn boundary. */
        encode_partitioned(t, buf, total, ids, &n_out, cap,
                            /*match_control=*/false);
        free(buf);

        if (n_out >= cap) {
            fatal("tok: tok_apply_chatml -- cap %u exceeded emitting "
                  "<|im_end|> for message %u",
                  cap, i);
        }
        ids[n_out++] = t->im_end_id;

        encode_partitioned(t, "\n", 1, ids, &n_out, cap,
                            /*match_control=*/false);
    }

    if (n_out >= cap) {
        fatal("tok: tok_apply_chatml -- cap %u exceeded emitting the "
              "generation-prompt <|im_start|>",
              cap);
    }
    ids[n_out++] = t->im_start_id;
    encode_partitioned(t, "assistant\n", 10, ids, &n_out, cap,
                        /*match_control=*/false);

    /* The encodes above COUNT past `cap` rather than stop (put_id), so the
     * last one can overrun with no special after it to notice. The cap
     * contract here is still "sized to the bound, or fatal": stoke.c refuses a
     * cap below stoke_chat_template_bound before calling, so this is an
     * internal invariant and not a caller-reachable exit. */
    if (n_out > cap) {
        fatal("tok: tok_apply_chatml -- cap %u exceeded (needed %u ids)", cap,
              n_out);
    }
    return n_out;
}

/* Unicode-aware whitespace trim, matching Jinja's `| trim` (Python
 * str.strip()). It uses the SAME UNICODE_FLAG_WHITESPACE table the
 * pre-tokenizer's \s alternative uses, rather than a private ASCII list, so
 * "what counts as space" cannot drift between the template and the regex that
 * tokenizes its output.
 *
 * Note: Python's str.isspace() is White_Space PLUS the controls 0x1C-0x1F,
 * which src/unicode_data.h DOES carry (generated from Python str.isspace()).
 * That makes \s and trim_ws() slightly wider than llama.cpp's 25-codepoint
 * table (by 0x1C-0x1F); test_tok.c pins the ASCII and U+00A0 cases. */
static void trim_ws(const char* s, u64 len, const char** out, u64* out_len) {
    u64 b = 0;
    while (b < len) {
        u32 clen;
        u32 cp = utf8_decode_one((const u8*)s, len, b, &clen);
        if (!(unicode_cpt_flags(cp) & UNICODE_FLAG_WHITESPACE)) break;
        b += clen;
    }
    /* Trailing: scan FORWARD from b, remembering the last non-space end. A
     * backward scan would have to find UTF-8 lead bytes by hand, which works
     * until it meets a continuation byte. */
    u64 last_end = b;
    u64 pos = b;
    while (pos < len) {
        u32 clen;
        u32 cp = utf8_decode_one((const u8*)s, len, pos, &clen);
        pos += clen;
        if (!(unicode_cpt_flags(cp) & UNICODE_FLAG_WHITESPACE)) last_end = pos;
    }
    *out = s + b;
    *out_len = last_end - b;
}

int tok_has_llama3_header(const Tok* t) {
    return t->bot_id != UINT32_MAX && t->hdr_start_id != UINT32_MAX
           && t->hdr_end_id != UINT32_MAX && t->eot_id != UINT32_MAX;
}

/* One `<|start_header_id|>role<|end_header_id|>\n\nbody<|eot_id|>` turn.
 *
 * THE SPLIT POINTS ARE NOT ARBITRARY. llama.cpp renders the whole template to
 * ONE string and tokenizes it with specials matched, so every special is a hard
 * boundary and the text BETWEEN two specials is tokenized as a unit. This emits
 * exactly those units: `role` alone (between the two header ids), then
 * "\n\n"+body (between <|end_header_id|> and <|eot_id|>). Splitting anywhere
 * else -- encoding "\n\n" separately from body, say -- tokenizes differently
 * for a body starting with whitespace, which is the trap tok_apply_chatml's
 * one-string comment already records. */
static void llama3_turn(const Tok* t, const char* role, u64 role_len,
                        const char* body, u64 body_len,
                        u32* ids, u32* n_out, u32 cap, bool close_turn) {
    if (*n_out >= cap) {
        fatal("tok: tok_apply_llama3 -- cap %u exceeded at <|start_header_id|>", cap);
    }
    ids[(*n_out)++] = t->hdr_start_id;
    encode_partitioned(t, role, role_len, ids, n_out, cap,
                        /*match_control=*/false);
    if (*n_out >= cap) {
        fatal("tok: tok_apply_llama3 -- cap %u exceeded at <|end_header_id|>", cap);
    }
    ids[(*n_out)++] = t->hdr_end_id;

    u64   total = checked_add_u64(2, body_len, "2+body_len", "tok_apply_llama3");
    char* buf = (char*)xmalloc((size_t)total);
    buf[0] = '\n';
    buf[1] = '\n';
    if (body_len) memcpy(buf + 2, body, (size_t)body_len);
    /* match_control=false IS the injection-safety property, unchanged from
     * tok_apply_chatml: a literal "<|eot_id|>" inside untrusted content is
     * byte-BPE'd as text here, never matched as a turn boundary. */
    encode_partitioned(t, buf, total, ids, n_out, cap,
                        /*match_control=*/false);
    free(buf);

    if (close_turn) {
        if (*n_out >= cap) {
            fatal("tok: tok_apply_llama3 -- cap %u exceeded at <|eot_id|>", cap);
        }
        ids[(*n_out)++] = t->eot_id;
    }
}

u32 tok_apply_llama3(const Tok* t, const StokeMsg* msgs, u32 n, u32* ids,
                      u32 cap, const char* date) {
    if (!tok_has_llama3_header(t)) {
        fatal("tok: tok_apply_llama3 -- this model's vocab lacks one of "
              "'<|begin_of_text|>' / '<|start_header_id|>' / "
              "'<|end_header_id|>' / '<|eot_id|>' -- it cannot use the "
              "Llama-3 header template");
    }

    u32 n_out = 0;
    /* BOS IS THE TEMPLATE'S JOB HERE, and that is the OPPOSITE of
     * tok_apply_chatml. The Jinja template's first statement is
     * `{{- bos_token }}`, llama-bpe models default add_bos_token to TRUE, and
     * this function returns a finished id stream that nothing re-tokenizes --
     * so if it did not emit BOS, nothing would. */
    if (n_out >= cap) fatal("tok: tok_apply_llama3 -- cap %u exceeded at BOS", cap);
    ids[n_out++] = t->bot_id;

    /* The system message is EXTRACTED from msgs[0] when it is one, and the
     * system block is emitted UNCONDITIONALLY either way -- including its fixed
     * knowledge-cutoff preamble. That is the template, not a choice: a
     * conversation with no system turn still gets the block, with nothing after
     * the preamble. */
    const char* sys_body = "";
    u64         sys_len = 0;
    u32         first = 0;
    if (n > 0 && msgs[0].role_len == 6 && memcmp(msgs[0].role, "system", 6) == 0) {
        trim_ws(msgs[0].content, msgs[0].content_len, &sys_body, &sys_len);
        first = 1;
    }

    /* THE DATE IS TODAY'S, AND THAT MAKES THIS FUNCTION NON-DETERMINISTIC
     * ACROSS DAYS -- deliberately, because the referent is. llama.cpp defines
     * strftime_now (common/jinja/value.cpp) over the current local time, and
     * llama-template-analysis rendered "Today Date: 07 Sep 2026" on the day
     * this was written. The template's own "26 Jul 2024" fallback is for a
     * renderer with NO clock and is never what llama.cpp emits.
     *
     * `date` is a PARAMETER so a test can pin it. That is the only way a golden
     * over this output can exist at all: one built on the real clock passes
     * today and fails tomorrow for a reason nobody can fix. */
    char datebuf[32];
    if (!date) {
        time_t     now = time(NULL);
        struct tm  tmv;
        struct tm* lt = NULL;
#if defined(_WIN32)
        if (localtime_s(&tmv, &now) == 0) lt = &tmv;
#else
        lt = localtime_r(&now, &tmv);
#endif
        /* "%d %b %Y" written out rather than strftime'd: %b is LOCALE-DEPENDENT,
         * and a French-locale box would emit "07 sept. 2026" where the referent
         * emits "07 Sep 2026". */
        static const char* kMon[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        if (lt && lt->tm_mon >= 0 && lt->tm_mon < 12) {
            snprintf(datebuf, sizeof datebuf, "%02d %s %d", lt->tm_mday,
                     kMon[lt->tm_mon], 1900 + lt->tm_year);
        } else {
            snprintf(datebuf, sizeof datebuf, "26 Jul 2024");
        }
        date = datebuf;
    }

    {
        const char* pre1 = "Cutting Knowledge Date: December 2023\nToday Date: ";
        u64         p1 = strlen(pre1);
        u64         dl = strlen(date);
        u64         a = checked_add_u64(p1, dl, "preamble+date", "tok_apply_llama3");
        u64         b = checked_add_u64(a, 2, "preamble+2", "tok_apply_llama3");
        u64         total = checked_add_u64(b, sys_len, "preamble+system",
                                             "tok_apply_llama3");
        char*       body = (char*)xmalloc((size_t)total);
        memcpy(body, pre1, (size_t)p1);
        memcpy(body + p1, date, (size_t)dl);
        body[p1 + dl] = '\n';
        body[p1 + dl + 1] = '\n';
        if (sys_len) memcpy(body + p1 + dl + 2, sys_body, (size_t)sys_len);
        llama3_turn(t, "system", 6, body, total, ids, &n_out, cap, true);
        free(body);
    }

    for (u32 i = first; i < n; i++) {
        const char* c;
        u64         cl;
        trim_ws(msgs[i].content, msgs[i].content_len, &c, &cl);
        llama3_turn(t, msgs[i].role, msgs[i].role_len, c, cl,
                     ids, &n_out, cap, true);
    }

    /* The generation prompt: an assistant header with NO <|eot_id|>, which is
     * what leaves the model generating rather than closing a turn. */
    llama3_turn(t, "assistant", 9, "", 0, ids, &n_out, cap, false);
    /* Same invariant as tok_apply_chatml's last check: the encodes count past
     * `cap`, and stoke.c never calls this with a cap below the bound. */
    if (n_out > cap) {
        fatal("tok: tok_apply_llama3 -- cap %u exceeded (needed %u ids)", cap,
              n_out);
    }
    return n_out;
}

u32 tok_apply_chat(const Tok* t, const StokeMsg* msgs, u32 n, u32* ids,
                    u32 cap) {
    /* One dispatcher so the precedence lives in ONE place. Repeating the
     * ternary at each call site is how two of them end up disagreeing. */
    if (tok_has_chatml(t)) return tok_apply_chatml(t, msgs, n, ids, cap);
    if (tok_has_llama3_header(t)) {
        return tok_apply_llama3(t, msgs, n, ids, cap, /*date=*/NULL);
    }
    fatal("tok: tok_apply_chat -- this model's vocab has neither the ChatML "
          "specials ('<|im_start|>'/'<|im_end|>') nor the Llama-3 header "
          "specials -- it has no chat template this engine can render");
    return 0; /* unreachable; fatal() does not return */
}

u32 tok_decode(const Tok* t, u32 id, char* buf, u32 cap) {
    /* Out of range is still an INTERNAL invariant here: every id the engine
     * produces is a vocab index, and the public stoke_detokenize checks the
     * range first and answers a caller's bad id with STOKE_ERR_INVALID_ARG. */
    if (id >= t->vocab_size) {
        fatal("tok: tok_decode -- id %u out of range (vocab size %u)", id,
              t->vocab_size);
    }
    const char* s = t->vocab_str[id];
    u32         slen = t->vocab_len[id];

    /* ▶ Audit 2026-11-12, E-018: every branch below COUNTS past `cap` and
     * never writes there -- the caller-owns-with-a-cap rule stoke.h states for
     * stoke_detokenize. This used to fatal() (exit(1), no trap armed) on a
     * too-small cap, and on any vocab string holding a codepoint outside the
     * GPT-2 byte map -- the latter fired the first time a model GENERATED such
     * a token, mid-stream, ending the server under every other client. */
    u32 w = 0;

    /* A CONTROL or USER_DEFINED token's text is stored literally, not
     * remapped, so it is copied as stored. That is what llama.cpp's
     * token_to_piece does, and it is what the remap path below already
     * produced for every special whose bytes sit in the map's identity range
     * (all of ChatML and Llama-3's) -- the copy differs only where the remap
     * path used to exit: a space, or anything outside Latin-1. */
    if (t->raw_piece[id]) {
        for (u32 i = 0; i < slen; i++) {
            if (w < cap) buf[w] = s[i];
            w++;
        }
        return w;
    }

    u64 pos = 0;
    while (pos < slen) {
        u32 clen;
        u32 cp = utf8_decode_one((const u8*)s, slen, pos, &clen);
        if (cp < TOK_CPT_TABLE_SIZE && t->cpt_to_byte[cp] >= 0) {
            if (w < cap) buf[w] = (char)(u8)t->cpt_to_byte[cp];
            w++;
        } else {
            /* A NORMAL token holding a codepoint the byte map does not cover
             * was stored un-remapped by whatever converted it, so its bytes
             * ARE the text: emitted as stored. (llama.cpp substitutes an
             * "[UNK_BYTE_0x..]" marker here; the stored bytes are the better
             * answer for a token whose text is plain UTF-8.) */
            for (u32 k = 0; k < clen; k++) {
                if (w < cap) buf[w] = s[pos + k];
                w++;
            }
        }
        pos += clen;
    }
    return w;
}

u32 tok_bos(const Tok* t) { return t->bos_id; }
u32 tok_eos(const Tok* t) { return t->eos_id; }
u32 tok_vocab_size(const Tok* t) { return t->vocab_size; }

int tok_has_chatml(const Tok* t) {
    return t && t->im_start_id != UINT32_MAX && t->im_end_id != UINT32_MAX;
}
