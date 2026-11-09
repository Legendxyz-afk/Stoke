#!/bin/sh
# tests/serve_bind.sh -- the Host check follows the bind address; the Origin
# refusal does not.
#
# Security audit 2026-11-09. Bound to 127.0.0.1 (the default), the server
# refuses a request whose Host names anything but this machine's loopback --
# the DNS-rebinding defense, pinned in serve_golden.sh along with the refusal of
# any request carrying an Origin. Bound to any OTHER address the server was
# opened on purpose, to whatever names its clients use for that address, so the
# Host check must be off there, or `--host` would serve nobody. The Origin
# refusal stays on everywhere: no client this server is for sends one.
#
# 127.0.0.2 stands in for "another address" because it is loopback too:
# binding it needs no firewall rule and reaches no network. A client of it
# sends `Host: 127.0.0.2:<port>`, a name the 127.0.0.1 check refuses -- so the
# 200 below is the check being OFF, not the name passing it. (Linux and
# Windows answer on all of 127.0.0.0/8; macOS configures only 127.0.0.1 and
# would need `ifconfig lo0 alias 127.0.0.2` first.)
#
# Usage: sh tests/serve_bind.sh <builddir> [exe-suffix]
set -u

. "$(dirname "$0")/golden_lib.sh"

builddir="${1:?usage: serve_bind.sh <builddir> [exe-suffix]}"
exe="${2:-}"

model="models/Qwen3-4B-Instruct-2507-Q4_K_M.gguf"
bin="$builddir/stoke$exe"
addr="127.0.0.2"
port="${STOKE_SERVE_BIND_PORT:-$(golden_lib_port 18145 "$builddir")}"

golden_lib_require_model "$model" "serve_bind"
golden_lib_require_binary "$bin" "serve_bind"

srvlog="$builddir/serve_bind.srv"
rm -f "$srvlog"

guard=$(golden_lib_guard "$builddir")

# Two requests, and the server exits on its own after them: see serve_golden.sh
# on why it is never killed from here.
n_requests=2

$guard "$bin" serve "$model" --host "$addr" --port "$port" --ctx 1024 \
    --seqs 1 --threads 8 --max-requests "$n_requests" -v \
    > "$srvlog" 2>&1 &
srv_pid=$!

fail=0

# The first request doubles as the wait for the model load, as in serve_raw.sh.
# curl's own Host header is the address it dialed: 127.0.0.2:<port>.
code=$(curl -sS --retry 400 --retry-delay 1 --retry-connrefused \
    -o /dev/null -w '%{http_code}' "http://$addr:$port/health")
if [ "$code" != "200" ]; then
    echo "serve_bind: FAILED -- bound to $addr, GET /health naming $addr got" \
         "'$code', not 200: the Host check is on where the bind address" \
         "opened the server to other names" >&2
    fail=1
fi

code=$(curl -sS -o /dev/null -w '%{http_code}' \
    -H 'Origin: https://evil.example' "http://$addr:$port/health")
if [ "$code" != "403" ]; then
    echo "serve_bind: FAILED -- bound to $addr, GET /health from a web page" \
         "got '$code', not 403: the Origin refusal depends on the bind" \
         "address" >&2
    fail=1
fi

wait "$srv_pid"
srv_rc=$?

if [ "$srv_rc" -ne 0 ]; then
    echo "serve_bind: FAILED -- the server exited $srv_rc" >&2
    fail=1
fi
if ! grep -q "^stoke serve: $n_requests requests completed, exiting$" "$srvlog"; then
    echo "serve_bind: FAILED -- the server did not report $n_requests" \
         "completed requests" >&2
    fail=1
fi

if [ "$fail" -ne 0 ]; then
    sed 's/^/  /' "$srvlog" >&2
    exit 1
fi

rm -f "$srvlog"
echo "serve_bind: OK (the Host check is off when bound elsewhere; the Origin" \
     "refusal is not)"
exit 0
