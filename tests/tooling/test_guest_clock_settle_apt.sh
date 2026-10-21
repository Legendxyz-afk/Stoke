#!/bin/bash
# tests/tooling/test_guest_clock_settle_apt.sh -- red/green for guest_clock_settle.sh's apt step and
# the launcher's timesyncd re-check (design note
# docs/superpowers/design-notes/2026-10-12-m7-soak-4x6h-rule.md section 14). In WSL, as root, ~4 min.
#
#   bash tests/tooling/test_guest_clock_settle_apt.sh [old_settle_script]
#
# A stand-in oneshot service (stoke-fake-apt: `systemd-run ... sleep N`) plays the apt run, because a
# real apt-daily.service started by hand exits within a second when the package lists were updated
# that day. Given [old_settle_script] (the script before section 14, e.g.
# `git show 126cc0f:tests/tooling/guest_clock_settle.sh > /tmp/settle_old.sh`), it also runs the RED
# arm: the old script must SETTLE while the apt run is still going. The launcher arm runs only if the
# (git-ignored) build/wslmatrix/launch_soak6h.sh is there. It leaves systemd-timesyncd and both apt
# timers STOPPED, as a soak run would; the distro starts all three again at its next boot.
#
# Each arm prints one verdict line; the last line is the test's verdict:
# "test_guest_clock_settle_apt: PASS (n arms)" (exit 0) or "... FAIL (n of m arms)" (exit 1).
set -u
REPO=$(cd "$(dirname "$0")/../.." && pwd)
NEW="$REPO/tests/tooling/guest_clock_settle.sh"
LAUNCH="$REPO/build/wslmatrix/launch_soak6h.sh"
OLD=${1:-}
if [ "$(id -u)" -ne 0 ]; then echo "test_guest_clock_settle_apt: FAIL (not root)"; exit 1; fi
[ -r "$NEW" ] || { echo "test_guest_clock_settle_apt: FAIL (cannot read $NEW)"; exit 1; }
if [ -n "$OLD" ] && [ ! -r "$OLD" ]; then echo "test_guest_clock_settle_apt: FAIL (cannot read $OLD)"; exit 1; fi

ts() { date -u +%H:%M:%S; }
st() { printf '  %-28s is-active=%-12s ActiveState=%s\n' "$1" "$(systemctl is-active "$1" 2>/dev/null)" "$(systemctl show -p ActiveState --value "$1" 2>/dev/null)"; }
busy() { for s in "$@"; do case "$(systemctl show -p ActiveState --value "$s" 2>/dev/null)" in activating|active|reloading|deactivating) return 0 ;; esac; done; return 1; }
fake() { systemctl stop stoke-fake-apt.service 2>/dev/null; systemctl reset-failed stoke-fake-apt.service 2>/dev/null
         systemd-run --quiet --unit=stoke-fake-apt --service-type=oneshot --no-block /bin/sleep "$1"; sleep 1; }
arms=0; failed=0
verdict() { arms=$((arms + 1)); if [ "$2" = ok ]; then echo "$1: PASS"; else echo "$1: FAIL${3:+ -- $3}"; failed=$((failed + 1)); fi; }

echo "== $(ts) start state (new script sha256 $(sha256sum "$NEW" | cut -c1-16))"
for u in systemd-timesyncd apt-daily.timer apt-daily-upgrade.timer apt-daily.service apt-daily-upgrade.service; do st "$u"; done
# a real apt run (the Persistent timer at boot) would confound the arms: wait it out first
w=0; while busy apt-daily.service apt-daily-upgrade.service; do
    [ "$w" -ge 600 ] && { echo "test_guest_clock_settle_apt: FAIL (a real apt run was still going after 600 s)"; exit 1; }
    echo "  (a real apt run is in progress, +$w s)"; sleep 15; w=$((w + 15)); done

echo "== $(ts) CLAIM: a running oneshot reads 'activating', which is-active does not count"
fake 150
ia=$(systemctl is-active stoke-fake-apt.service); ia_rc=$?
as=$(systemctl show -p ActiveState --value stoke-fake-apt.service)
echo "  is-active prints '$ia' (rc $ia_rc); ActiveState '$as'"
if [ "$as" = activating ] && [ "$ia_rc" -ne 0 ]; then verdict CLAIM ok; else verdict CLAIM no "is-active rc $ia_rc, ActiveState $as"; fi

if [ -n "$OLD" ]; then
    echo "== $(ts) RED: the OLD script while an apt run is under way (timesyncd started by hand)"
    systemctl start systemd-timesyncd
    out=$(sh "$OLD" 300); rc=$?
    echo "$out" | sed 's/^/  | /'
    as=$(systemctl show -p ActiveState --value stoke-fake-apt.service)
    echo "  old rc=$rc; the apt run when it returned: $as"
    if [ "$rc" -eq 0 ] && [ "$as" = activating ] && ! echo "$out" | grep -q "apt run"; then verdict "RED (old script settles during an apt run)" ok
    else verdict "RED (old script settles during an apt run)" no "rc $rc, apt run $as"; fi
fi

echo "== $(ts) GREEN: the NEW script while an apt run is under way (timesyncd started by hand)"
fake 50
systemctl start systemd-timesyncd
out=$(STOKE_SETTLE_APT_UNITS=stoke-fake-apt.service sh "$NEW" 300); rc=$?
echo "$out" | sed 's/^/  | /'
nwait=$(echo "$out" | grep -c "apt run in progress")
as=$(systemctl show -p ActiveState --value stoke-fake-apt.service)
echo "  new rc=$rc; wait lines $nwait; the apt run when it returned: $as"
st apt-daily.timer; st apt-daily-upgrade.timer; st systemd-timesyncd
if [ "$rc" -eq 0 ] && [ "$nwait" -ge 2 ] && [ "$as" != activating ] && echo "$out" | tail -1 | grep -q "waited [0-9]* s for an apt run" \
   && [ "$(systemctl is-active apt-daily-upgrade.timer)" != active ] && [ "$(systemctl is-active apt-daily.timer)" != active ] \
   && [ "$(systemctl is-active systemd-timesyncd)" != active ]; then verdict "GREEN (waits the apt run out, then stops timesyncd)" ok
else verdict "GREEN (waits the apt run out, then stops timesyncd)" no "rc $rc, $nwait wait lines, apt run $as"; fi

echo "== $(ts) REFUSE: an apt run longer than the budget (max 30 s)"
fake 120
out=$(STOKE_SETTLE_APT_UNITS=stoke-fake-apt.service sh "$NEW" 30); rc=$?
echo "$out" | sed 's/^/  | /'
systemctl stop stoke-fake-apt.service 2>/dev/null
if [ "$rc" -eq 2 ] && echo "$out" | tail -1 | grep -q "REFUSED -- an apt run"; then verdict REFUSE ok; else verdict REFUSE no "rc $rc"; fi

echo "== $(ts) DEFAULT: the NEW script on the real apt units"
out=$(sh "$NEW" 300); rc=$?
echo "$out" | sed 's/^/  | /'
if [ "$rc" -eq 0 ] && echo "$out" | tail -1 | grep -q "SETTLED .*apt timers stopped"; then verdict DEFAULT ok; else verdict DEFAULT no "rc $rc"; fi

if [ -r "$LAUNCH" ]; then
    echo "== $(ts) LAUNCHER: its timesyncd re-check, run alone"
    snip=$(sed -n '/^# BEGIN timesyncd-recheck/,/^# END timesyncd-recheck/p' "$LAUNCH")
    if [ -z "$snip" ]; then verdict LAUNCHER no "no BEGIN/END timesyncd-recheck markers in $LAUNCH"; else
        systemctl start systemd-timesyncd
        o1=$(k=3 seed=20261024 bash -c "$snip"); r1=$?
        systemctl stop systemd-timesyncd
        o2=$(k=3 seed=20261024 bash -c "$snip"); r2=$?
        echo "  timesyncd active : rc=$r1 '$o1'"
        echo "  timesyncd stopped: rc=$r2 '$o2'"
        if [ "$r1" -eq 2 ] && echo "$o1" | grep -q "NOT started" && [ "$r2" -eq 0 ] && [ -z "$o2" ]; then verdict LAUNCHER ok; else verdict LAUNCHER no "rc $r1 / $r2"; fi
    fi
fi

echo "== $(ts) end state"
systemctl stop systemd-timesyncd 2>/dev/null
systemctl reset-failed stoke-fake-apt.service 2>/dev/null
for u in systemd-timesyncd apt-daily.timer apt-daily-upgrade.timer apt-daily.service apt-daily-upgrade.service; do st "$u"; done
if [ "$failed" -eq 0 ]; then echo "test_guest_clock_settle_apt: PASS ($arms arms)"; exit 0; fi
echo "test_guest_clock_settle_apt: FAIL ($failed of $arms arms)"; exit 1
