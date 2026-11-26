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
# (The abandoned stream in the G-04 case never completes, so it is not one.)
n_requests=25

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
completion_tokens_of() { sed -n 's/.*"completion_tokens":\([0-9][0-9]*\).*/\1/p' "$raw" | head -1; }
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

# ---- E-028.3, first half: this server's FIRST generation is a sampled one ----
#
# With no seed, a sampled request was seeded with its request id, and ids start
# at 1 with every server start -- so the first sampled answer to a prompt was
# the same after every restart: every Lorren launch (it sends no seed) opened
# with the same reply to the same question. The second half, after this server
# exits, asks a fresh server the same thing. Twelve tokens of digits at
# temperature 1.5 make two different seeds agree by chance with a probability
# far below one in a million.
sampled_body='{"messages":[{"role":"user","content":"Write twelve random digits."}],"max_tokens":12,"temperature":1.5}'
post /v1/chat/completions "$sampled_body"
first_sampled_a=$(content_of)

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

# ---- G-04 (2026-11-25 audit): a request whose client left is RELEASED -------
#
# The server cancels such a request (E-024 notices the closed socket) and
# forgets the connection, but the scheduler frees a request only when a poll
# reports its finish -- so its id, token record and output ring stayed in the
# engine for good, once per disconnect and once per Lorren STOP. It now polls
# the id until the finish and says so under -v (checked after the server
# exits). curl gives up two seconds into a 400-token stream: well inside the
# generation on any box this runs on. The requests after it keep the engine
# stepping, so the cancel lands and the poll can see it.
curl -sS -N --http1.1 --max-time 2 -o /dev/null -X POST "$url/v1/chat/completions" \
    -H 'Content-Type: application/json' \
    -d '{"messages":[{"role":"user","content":"Count from one to five hundred, one number per line."}],"max_tokens":400,"stream":true}' \
    2> /dev/null

# ---- E-025: a field the server cannot honour as typed is refused, not guessed -
post /v1/chat/completions '{"messages":[{"role":"user","content":"Say A"}],"max_tokens":1,"stream":"true"}'
[ "$code" = "400" ] || say_fail "E-025" "'stream' given as a string must be a 400, got '$code'"
post /v1/chat/completions '{"messages":[{"role":"user","content":"Say A"}],"max_tokens":1,"stream_options":5}'
[ "$code" = "400" ] || say_fail "E-025" "'stream_options' given as a number must be a 400, got '$code'"
post /v1/chat/completions '{"messages":[{"role":"user","content":"Say A"}],"max_tokens":1.5}'
[ "$code" = "400" ] || say_fail "E-025" "a fractional 'max_tokens' must be a 400, got '$code'"
post /v1/chat/completions '{"messages":[{"role":"user","content":"Say A"}],"max_tokens":null,"max_completion_tokens":1}'
[ "$code" = "200" ] || say_fail "E-025" "'max_tokens': null beside max_completion_tokens must be a 200, got '$code'"
same "E-025" "max_completion_tokens 1 must bound the answer as max_tokens does" \
    "1" "$(completion_tokens_of)"

# ---- E-025 (rest): a field this server does not implement is REFUSED ---------
#
# OpenAI's own API answers an unrecognised argument with a 400, so a client
# written against it never sends one by accident; this server used to accept
# and ignore them, which answered a different question with a 200 -- tools
# that were never offered to the model, a JSON mode that was never enforced.
# Each refusal must NAME the field, or the client cannot tell which one.
refused() { # <finding> <path> <field> <body>
    post "$2" "$4"
    if [ "$code" != "400" ]; then
        say_fail "$1" "'$3' must be refused with a 400, got '$code'"
    elif ! grep -q "'$3'" "$raw"; then
        say_fail "$1" "the refusal of '$3' must name it: $(cat "$raw")"
    fi
}
say_a='"messages":[{"role":"user","content":"Say A"}],"max_tokens":1'
refused "E-025" /v1/chat/completions tools \
    "{$say_a,\"tools\":[{\"type\":\"function\",\"function\":{\"name\":\"f\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}}]}"
refused "E-025" /v1/chat/completions response_format \
    "{$say_a,\"response_format\":{\"type\":\"json_object\"}}"
refused "E-025" /v1/chat/completions logit_bias "{$say_a,\"logit_bias\":{\"32\":-100}}"
refused "E-025" /v1/chat/completions logprobs "{$say_a,\"logprobs\":true}"
refused "E-025" /v1/chat/completions min_p "{$say_a,\"min_p\":0.05}"
refused "E-025" /v1/completions echo '{"prompt":"Say A","max_tokens":1,"echo":true}'
refused "E-025" /v1/completions n_predict '{"prompt":"Say A","max_tokens":1,"n_predict":4}'

# ...and the same fields at the value that asks for nothing are accepted, as are
# the ones that cannot change a single token (user, store, metadata, ...).
post /v1/chat/completions "{$say_a,\"tools\":[],\"tool_choice\":\"none\",\"response_format\":{\"type\":\"text\"},\"logit_bias\":{},\"logprobs\":false,\"top_logprobs\":0,\"parallel_tool_calls\":true,\"user\":\"audit\",\"store\":false,\"metadata\":{\"k\":\"v\"},\"service_tier\":\"auto\"}"
[ "$code" = "200" ] || say_fail "E-025" "neutral values of unimplemented fields must be accepted, got '$code': $(cat "$raw")"

finish_reason_of() { sed -n 's/.*"finish_reason":"\([a-z_]*\)".*/\1/p' "$raw" | head -1; }

# The default length. OpenAI's chat default is the rest of the context and its
# completions default is 16 tokens; this server's was 128 for both, so a client
# that left max_tokens out got answers cut at 128 on chat, and eight times
# OpenAI's on completions.
post /v1/completions '{"prompt":"The capital of France is"}'
ct=$(completion_tokens_of)
fr=$(finish_reason_of)
if [ "$code" != "200" ] || [ -z "$ct" ] || [ "$ct" -gt 16 ] ||
    { [ "$fr" = "length" ] && [ "$ct" != "16" ]; }; then
    say_fail "E-025" "a completion with no max_tokens must stop at OpenAI's 16 tokens (code '$code', $ct tokens, finish '$fr')"
fi

# A chat prompt that leaves fewer than 128 tokens of a 1,024-token context:
# with a fixed 128 default this was a context_length_exceeded 400 for a
# request that asked for no particular length at all.
long_a=$(awk 'BEGIN { s = "a"; for (i = 0; i < 990; i++) s = s " a"; printf "%s", s }')
post /v1/chat/completions "{\"messages\":[{\"role\":\"user\",\"content\":\"$long_a\"}]}"
pt=$(prompt_tokens_of)
ct=$(completion_tokens_of)
fr=$(finish_reason_of)
if [ "$code" != "200" ] || [ -z "$pt" ] || [ -z "$ct" ]; then
    say_fail "E-025" "a chat with no max_tokens must run to the end of the context, not be refused (code '$code': $(head -c 300 "$raw"))"
elif [ $((pt + ct)) -gt 1024 ] || { [ "$fr" = "length" ] && [ $((pt + ct)) -ne 1024 ]; }; then
    say_fail "E-025" "a chat with no max_tokens must end exactly at the context's end (prompt $pt + answer $ct, finish '$fr')"
fi

# ---- E-028.9: HTTP/1.1 needs exactly one Host header (RFC 9112 3.2) -----------
code=$(curl -sS --http1.1 -o "$raw" -w '%{http_code}' -H 'Host:' "$url/health" \
    2> "$builddir/serve_audit.err")
[ "$code" = "400" ] || say_fail "E-028" "an HTTP/1.1 request with no Host header must be a 400, got '$code'"

# ---- E-028.6: the default loopback answers on IPv6 too -----------------------
#
# The server listened on 127.0.0.1 alone, so a client that resolves localhost
# to ::1 first was refused there -- and on Windows a refused connection costs a
# client that does fall back about two seconds of retries first -- while the
# Host check accepted [::1], an address nothing listened on. A box with no
# IPv6 loopback is told so at startup and SKIPS this case. Either way the
# request count is kept: one that never arrived is replaced over IPv4, or the
# server would wait for it and this script for the server.
code=$(curl -sS -g --http1.1 -o "$raw" -w '%{http_code}' "http://[::1]:$port/health" \
    2> "$builddir/serve_audit.err")
if [ "$code" != "200" ]; then
    if grep -q "no IPv6 loopback here" "$srvlog"; then
        echo "serve_audit: SKIP [E-028] -- this box has no IPv6 loopback" >&2
    else
        say_fail "E-028" "GET /health on [::1] must be a 200 when no --host is given, got '$code' ($(cat "$builddir/serve_audit.err"))"
    fi
    curl -sS --http1.1 -o /dev/null "$url/health" 2> /dev/null
fi

# ---- the end of the session ---------------------------------------------------

wait "$srv_pid"
srv_rc=$?
if [ "$srv_rc" -ne 0 ]; then
    say_fail "setup" "the server exited $srv_rc"
fi
if ! grep -q "^stoke serve: $n_requests requests completed, exiting$" "$srvlog"; then
    say_fail "setup" "the server did not report $n_requests completed requests"
fi
released=$(grep -c "released after its client went away" "$srvlog")
if [ "$released" != "1" ]; then
    say_fail "G-04" "the abandoned stream must be released exactly once, the log says $released time(s)"
fi

# ---- E-028.3, second half: a fresh server's first sampled answer differs ------
#
# Its own port: rebinding the one just closed can be refused on Windows while
# the closed connections linger. Two requests, the health wait and the sample.
srvlog_b="$builddir/serve_audit_b.srv"
port_b=$(golden_lib_port 18152 "$builddir")
$guard "$bin" serve "$model" --port "$port_b" --ctx 1024 --seqs 2 --threads 8 \
    --max-requests 2 > "$srvlog_b" 2>&1 &
srv_b_pid=$!
url="http://127.0.0.1:$port_b"
code=$(curl -sS --retry 400 --retry-delay 1 --retry-connrefused \
    -o /dev/null -w '%{http_code}' "$url/health" 2> /dev/null)
[ "$code" = "200" ] || say_fail "setup" "the second server's GET /health answered '$code', not 200"
post /v1/chat/completions "$sampled_body"
first_sampled_b=$(content_of)
wait "$srv_b_pid" || say_fail "setup" "the second server exited $?"
if [ -z "$first_sampled_a" ] || [ -z "$first_sampled_b" ]; then
    say_fail "E-028" "a sampled answer is EMPTY (a='$first_sampled_a' b='$first_sampled_b') -- the extractor found nothing"
elif [ "$first_sampled_a" = "$first_sampled_b" ]; then
    say_fail "E-028" "two server starts gave the same first unseeded sampled answer, '$first_sampled_a': an unseeded request must not replay across restarts"
fi

if [ "$fail" -ne 0 ]; then
    echo "serve_audit: server log follows" >&2
    cat "$srvlog" >&2
    echo "serve_audit: second server's log follows" >&2
    cat "$srvlog_b" >&2
    exit 1
fi
rm -f "$srvlog" "$srvlog_b" "$raw" "$builddir/serve_audit.err"
echo "serve_audit: OK (the 2026-11-12 and 2026-11-25 audits' server findings stay fixed)"
exit 0
