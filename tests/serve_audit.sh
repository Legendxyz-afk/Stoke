#!/bin/sh
# tests/serve_audit.sh -- the server findings of the 2026-11-12 audit, each one
# pinned by a named assertion.
#
# The audit (`AUDIT-2026-11-12.md`, outside the repo) found the server answering
# a different question from the one a client asked in several places. Each case
# here is the request that showed it and the property the fixed server has, so
# a regression names its finding instead of reporting as a transcript diff.
#
# ▶ EVERY COMPARISON IS BETWEEN TWO ANSWERS FROM THIS RUN, never against a
# recorded number. "These two spellings of one message must cost the same
# prompt tokens" holds on any model and any build; a stored count would hold on
# one.
#
# ⚠ AN EMPTY OPERAND IS A FAILURE, NOT A MATCH. If the extractor stops finding
# the field (a changed response shape), every "must agree" below would agree
# about nothing and pass. serve_golden.sh learned this first.
#
# ⚠⚠ THIS FILE CONTAINS NO BACKSLASH IN ANY REQUEST BODY, AND THAT IS THE FIX
# FOR THE FIRST VERSION OF IT. A JSON escape is a backslash followed by text,
# and the tool that wrote this file rewrote the escapes it recognised: the
# six bytes of "backslash u 0 0 4 1" landed on disk as the single letter A, so
# the case meant to show an undecoded escape compared "Say A" with "Say A" and
# passed against the broken server. The backslash is therefore MADE at run time
# by awk (byte 92), checked to be that byte, and spliced in by `u` below.
#
# Same model policy as every other serve gate: SKIPS loudly where the model is
# absent, gates the build where it is present. The server exits on its own after
# --max-requests; see serve_golden.sh on why it is never killed from here.
#
# Usage: sh tests/serve_audit.sh <builddir> [exe-suffix]
set -u

. "$(dirname "$0")/golden_lib.sh"

builddir="${1:?usage: serve_audit.sh <builddir> [exe-suffix]}"
exe="${2:-}"

model="models/Qwen3-4B-Instruct-2507-Q4_K_M.gguf"
bin="$builddir/stoke$exe"
port="${STOKE_SERVE_AUDIT_PORT:-$(golden_lib_port 18150 "$builddir")}"
url="http://127.0.0.1:$port"

golden_lib_require_model "$model" "serve_audit"
golden_lib_require_binary "$bin" "serve_audit"

# One backslash, made rather than written. See the note at the top.
bs=$(awk 'BEGIN { printf "%c", 92 }')
if [ "$(printf '%s' "$bs" | od -An -tu1 | tr -d ' ')" != "92" ]; then
    echo "serve_audit: FAILED [setup] -- could not make a backslash byte" >&2
    exit 1
fi
dq='"'
u() { printf '%su%s' "$bs" "$1"; } # u 0041 -> the six bytes of a JSON escape

# chat1 <role> <content>: a one-message chat body asking for one token.
# printf leaves %s arguments alone, so the escapes in them reach the wire as
# they were built.
chat1() {
    printf '{"messages":[{"role":"%s","content":"%s"}],"max_tokens":1}' "$1" "$2"
}

srvlog="$builddir/serve_audit.srv"
raw="$builddir/serve_audit.raw"
rm -f "$srvlog" "$raw"

guard=$(golden_lib_guard "$builddir")

# Counted, not estimated: the server exits after exactly this many, and the
# count is asserted at the end so a request that never arrived cannot pass.
n_requests=8

$guard "$bin" serve "$model" --port "$port" --ctx 1024 --seqs 2 --threads 8 \
    --max-requests "$n_requests" -v > "$srvlog" 2>&1 &
srv_pid=$!

fail=0
say_fail() { # <finding> <what>
    echo "serve_audit: FAILED [$1] -- $2" >&2
    fail=1
}

# post <path> <json-body>: the body lands in $raw, the status in $code.
post() {
    code=$(curl -sS --http1.1 -o "$raw" -w '%{http_code}' -X POST "$url$1" \
        -H 'Content-Type: application/json' -d "$2" 2> "$builddir/serve_audit.err")
}

prompt_tokens_of() { sed -n 's/.*"prompt_tokens":\([0-9][0-9]*\).*/\1/p' "$raw" | head -1; }
content_of()       { sed -n 's/.*"content":"\([^"]*\)".*/\1/p' "$raw" | head -1; }

# same <finding> <what> <a> <b>: both non-empty and equal.
same() {
    if [ -z "$3" ] || [ -z "$4" ]; then
        say_fail "$1" "$2 (an operand is EMPTY: a='$3' b='$4' -- the extractor found nothing)"
    elif [ "$3" != "$4" ]; then
        say_fail "$1" "$2 (a='$3' b='$4')"
    fi
}

# 1. The wait for the model load. Only this request retries a refused
#    connection; a retry later would paper over a server that died.
code=$(curl -sS --retry 400 --retry-delay 1 --retry-connrefused \
    -o /dev/null -w '%{http_code}' "$url/health" 2> /dev/null)
if [ "$code" != "200" ]; then
    say_fail "setup" "GET /health answered '$code', not 200"
fi

# ---- E-019: chat content is JSON-DECODED before it is templated -------------
#
# JSON cannot carry a raw newline or quote, so every client escapes them. The
# server used to template the raw slice, so a backslash-n reached the model as
# a backslash and an n. Each pair below spells ONE message two ways; decoded,
# they are the same bytes and must cost the same prompt tokens and get the same
# greedy token. Undecoded, the escaped spelling is longer.

post /v1/chat/completions "$(chat1 user 'Say A')"
pt_plain=$(prompt_tokens_of)
ans_plain=$(content_of)

post /v1/chat/completions "$(chat1 user "Say $(u 0041)")"
same "E-019" "an escaped A (u+0041) in a chat message must reach the model as the letter A" \
    "$pt_plain" "$(prompt_tokens_of)"
same "E-019" "the same message spelled with an escape must get the same greedy answer" \
    "$ans_plain" "$(content_of)"

post /v1/chat/completions "$(chat1 "$(u 0075)ser" 'Say A')"
same "E-019" "an escaped ROLE must be decoded too (u+0075 then 'ser' is user)" \
    "$pt_plain" "$(prompt_tokens_of)"

post /v1/chat/completions "$(chat1 user "line one${bs}nline two")"
pt_nl_short=$(prompt_tokens_of)
post /v1/chat/completions "$(chat1 user "line one$(u 000a)line two")"
same "E-019" "the short newline escape and u+000a are the same newline once decoded" \
    "$pt_nl_short" "$(prompt_tokens_of)"

post /v1/chat/completions "$(chat1 user "say ${bs}${dq}hi${bs}${dq}")"
pt_q_short=$(prompt_tokens_of)
post /v1/chat/completions "$(chat1 user "say $(u 0022)hi$(u 0022)")"
same "E-019" "the short quote escape and u+0022 are the same quote once decoded" \
    "$pt_q_short" "$(prompt_tokens_of)"

# ---- the end of the session ---------------------------------------------------

wait "$srv_pid"
srv_rc=$?
if [ "$srv_rc" -ne 0 ]; then
    say_fail "setup" "the server exited $srv_rc"
fi
if ! grep -q "^stoke serve: $n_requests requests completed, exiting$" "$srvlog"; then
    say_fail "setup" "the server did not report $n_requests completed requests"
fi

if [ "$fail" -ne 0 ]; then
    echo "serve_audit: server log follows" >&2
    cat "$srvlog" >&2
    exit 1
fi
rm -f "$srvlog" "$raw" "$builddir/serve_audit.err"
echo "serve_audit: OK (the 2026-11-12 audit's server findings stay fixed)"
exit 0
