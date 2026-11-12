#!/usr/bin/env python3
"""tests/data/make_tok_raw_fixture.py -- generates
tests/data/tiny_tok_raw_pieces.gguf, for the 2026-11-12 audit's E-018.

    python tests/data/make_tok_raw_fixture.py

tok_decode used to call fatal() -- exit(1), no trap -- on any vocab string
holding a codepoint outside the GPT-2 byte map. That is legal for an added
token: special strings are stored LITERALLY, not remapped, and the byte map
does not cover the space (0x20 maps to U+0120) or anything past U+0143. The two
models this engine ships with happen to contain no such token, so the fatal was
latent -- and it would fire the first time a model GENERATED one, mid-stream,
taking every other client of the server down with it.

This fixture is the base vocabulary of tiny_tok.gguf (built by the same code,
imported from make_tok_fixture.py so the two cannot drift) plus three tokens
that each reach that fatal:

    id 271  "<|a b|>"   CONTROL(3), contains a SPACE
    id 272  "<U+4E2D>"  USER_DEFINED(4), contains a CJK character
    id 273  U+4E2D U+6587  NORMAL(1), stored raw (outside the byte map)

llama.cpp's token_to_piece copies CONTROL and USER_DEFINED text as it is
stored, and that is what the fixed tok_decode does for all three: a special's
bytes are its own, and a normal token's unmappable codepoint is emitted as
that codepoint's UTF-8.

No backslash appears in this file on purpose: the tool that writes these
files has rewritten escape sequences on disk before (see serve_audit.sh).
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import make_tok_fixture as base  # noqa: E402  (path set up above)

CJK_ZHONG = chr(0x4E2D)
CJK_WEN = chr(0x6587)

EXTRA = [
    ("<|a" + " " + "b|>", 3),
    ("<" + CJK_ZHONG + ">", 4),
    (CJK_ZHONG + CJK_WEN, 1),
]


def make_raw_pieces():
    tokens, merges, id_of, bos_id, eos_id = base.build_base_vocab()
    for s, _ty in EXTRA:
        assert s not in id_of, f"extra token {s!r} collides with the base vocab"
        id_of[s] = len(tokens)
        tokens.append(s)
    assert len(tokens) == base.BASE_VOCAB_SIZE + len(EXTRA)

    token_type = [1] * base.BASE_VOCAB_SIZE + [ty for _s, ty in EXTRA]
    assert len(token_type) == len(tokens)

    w = base.Writer()
    base._write_base_tokenizer_kvs(w, tokens, merges, bos_id, eos_id,
                                   kv_count=8)
    w.kv_array_i32("tokenizer.ggml.token_type", token_type)
    w.raw(bytes(base.pad_to(w.tell(), 32)))
    return w.buf, id_of


def main():
    data, id_of = make_raw_pieces()
    path = os.path.join(HERE, "tiny_tok_raw_pieces.gguf")
    with open(path, "wb") as f:
        f.write(data)
    print(f"wrote {path} ({len(data)} bytes)")
    for s, _ty in EXTRA:
        print(f"  id {id_of[s]} = {s.encode('utf-8').hex()} ({len(s.encode('utf-8'))} bytes)")


if __name__ == "__main__":
    main()
