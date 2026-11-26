#!/bin/sh
# tests/info_unsupported.sh -- audit E-038 item 8: `stoke info` describes a
# file it cannot run.
#
# `stoke info` used the loader's own open, which refuses the first tensor of a
# type this build does not implement, and its listing fatal()ed on a FLOAT64
# metadata value halfway through. So the one command meant for looking at a
# file printed nothing useful about exactly the files a user most needs to
# look at -- on an Ollama blob the whole output was
# `fatal: gguf: tensor 'v.blk.0.attn_out.weight' uses unsupported ggml_type 1`.
#
# The fixture is built here, byte by byte, rather than committed: 256 bytes,
# two metadata keys (a FLOAT64 first, then a UINT32 to show the listing goes
# on past it) and two tensors (an F16 one, type 1, which this build does not
# implement, then an F32 one). Octal escapes need a backslash, and the tool
# that writes these files rewrites some backslash sequences, so it is MADE at
# run time and checked, as tests/serve_audit.sh does.
#
# Usage: sh tests/info_unsupported.sh <builddir> [exe-suffix]
set -u

builddir="${1:?usage: info_unsupported.sh <builddir> [exe-suffix]}"
exe="${2:-}"
bin="$builddir/stoke$exe"
if [ ! -f "$bin" ]; then
    echo "info_unsupported: FAILED -- $bin is missing" >&2
    exit 1
fi

bs=$(awk 'BEGIN { printf "%c", 92 }')
if [ "$(printf '%s' "$bs" | od -An -tu1 | tr -d ' ')" != "92" ]; then
    echo "info_unsupported: FAILED [setup] -- could not make a backslash byte" >&2
    exit 1
fi
b() { for x in "$@"; do printf "${bs}$x"; done; } # each argument: 3 octal digits
z() { head -c "$1" /dev/zero; }                    # that many zero bytes

fx="$builddir/info_unsupported.gguf"
out="$builddir/info_unsupported.out"
{
    printf 'GGUF'; b 003; z 3                     # magic, version 3
    b 002; z 7                                    # tensor_count 2
    b 002; z 7                                    # metadata_kv_count 2
    b 005; z 7; printf 'a.f64'; b 014; z 3        # key, type FLOAT64 (12)
    z 6; b 340 077                                # 0.5 = 0x3FE0000000000000
    b 007; z 7; printf 'a.after'; b 004; z 3      # key, type UINT32 (4)
    b 007; z 3                                    # 7
    b 005; z 7; printf 't.f16'; b 001; z 3        # name, n_dims 1
    b 040; z 7; b 001; z 3; z 8                   # dims [32], type 1 (F16), offset 0
    b 005; z 7; printf 't.f32'; b 001; z 3        # name, n_dims 1
    b 010; z 7; z 4; b 100; z 7                   # dims [8], type 0 (F32), offset 64
    z 14                                          # pad 146 -> 160 (alignment 32)
    z 96                                          # data: 64 bytes F16, 32 bytes F32
} > "$fx"
size=$(wc -c < "$fx" | tr -d ' ')
if [ "$size" != "256" ]; then
    echo "info_unsupported: FAILED [setup] -- the fixture is $size bytes, not 256" >&2
    exit 1
fi

fail=0
say_fail() { echo "info_unsupported: FAILED -- $1" >&2; fail=1; }

"$bin" info "$fx" > "$out" 2> "$out.err"
rc=$?
if [ "$rc" -ne 0 ]; then
    say_fail "stoke info exited $rc on a file it cannot run: $(cat "$out.err")"
fi
grep -qF "a.f64 (FLOAT64) = 0.5" "$out" ||
    say_fail "the FLOAT64 value is not listed as 0.5"
grep -qF "a.after (UINT32) = 7" "$out" ||
    say_fail "the listing does not go on past the FLOAT64 key"
grep -q "t\.f16 .*type 1.*not implemented" "$out" ||
    say_fail "the F16 tensor is not listed as a type this build does not implement"
grep -qF "t.f32 F32 n_dims=1 dims=[8] offset=64 nbytes=32" "$out" ||
    say_fail "the F32 tensor after it is not listed as before"

if [ "$fail" -ne 0 ]; then
    echo "info_unsupported: output follows" >&2
    cat "$out" "$out.err" >&2
    exit 1
fi
rm -f "$fx" "$out" "$out.err"
echo "info_unsupported: OK (stoke info lists a FLOAT64 key and a tensor type it cannot run)"
exit 0
