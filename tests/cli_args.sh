#!/bin/sh
# tests/cli_args.sh -- audit E-038: a numeric command-line argument is taken
# WHOLE or refused, with a message naming the flag and the text.
#
# Before the fix, strtoll/strtod with no end pointer read "12abc" as 12 and
# "0,7" (a decimal comma) as 0 -- `stoke run --temp 0,7` ran greedy without a
# word -- and `stoke serve --port 80800` listened on 15264. Every case below is
# refused while the arguments are parsed, before any model file is opened, so
# the path given is deliberately one that does not exist: a case that got past
# its argument would fail on the file instead, with a different message, and
# the message is what is checked.
#
# Usage: sh tests/cli_args.sh <builddir> [exe-suffix]
set -u

builddir="${1:?usage: cli_args.sh <builddir> [exe-suffix]}"
exe="${2:-}"
bin="$builddir/stoke$exe"
if [ ! -f "$bin" ]; then
    echo "cli_args: FAILED -- $bin is missing" >&2
    exit 1
fi

m="no-such-model-file.gguf"
err="$builddir/cli_args.err"
fail=0
n=0

# refused <expected text in stderr> <args...>: must exit non-zero, saying so.
refused() {
    want="$1"
    shift
    n=$((n + 1))
    "$bin" "$@" > /dev/null 2> "$err"
    rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "cli_args: FAILED -- 'stoke $*' was accepted" >&2
        fail=1
    elif ! grep -qF -- "$want" "$err"; then
        echo "cli_args: FAILED -- 'stoke $*' was refused, but not for '$want':" >&2
        sed 's/^/  /' "$err" >&2
        fail=1
    fi
}

refused "wants a whole number, got '12abc'" run "$m" -p hi -n 12abc
refused "wants a number, got '0,7'"         run "$m" -p hi --temp 0,7
refused "wants a whole number, got '5x'"    run "$m" -p hi --seed 5x
refused "wants a whole number, got '2q'"    batch "$m" -p hi --seqs 2q
refused "must be 0 or more"                 bench --serve "$m" -p hi --stagger -1
refused "out of range"                      bench --serve "$m" -p hi --threads -1
refused "--port must be 0..65535"           serve "$m" --port 80800
refused "requires an argument"              serve "$m" --port
refused "--seqs must be a non-negative integer" serve "$m" --seqs abc

rm -f "$err"
if [ "$fail" -ne 0 ]; then exit 1; fi
echo "cli_args: OK ($n malformed arguments refused by name)"
exit 0
