#!/bin/sh
# tests/tooling/guest_clock_settle.sh -- M7 gate [3], design note
# docs/superpowers/design-notes/2026-10-12-m7-soak-4x6h-rule.md section 11.
#
# The WSL guest's clock runs 8.3% FAST whenever this distro's
# systemd-timesyncd runs. timesyncd steps the guest to NTP (ntp.ubuntu.com);
# this host's clock sits ~2.5 s from NTP; and WSL's own time sync -- outside
# the distro, over /dev/ptp_hyperv -- slews the guest back to the host at its
# maximum rate for as long as the two disagree, which is forever. The kernel
# shows it: adjtimex reads tick 10833 instead of 10000 and freq +33.333 ppm,
# 1 + 1/12. With timesyncd stopped, WSL's sync converges in about a minute and
# then holds tick 10000 and a few ppm (2026-10-15).
#
# This stops timesyncd for the run -- not disabled: the distro starts it again
# at its next boot -- then waits until the kernel holds tick 10000 and
# |freq| <= 100 ppm in three readings 15 s apart. Root.
#
# Before that it stops the two apt timers for this boot and waits out an apt
# run already under way (section 14, 2026-10-21): unattended-upgrades once
# upgraded systemd-timesyncd at the distro's boot, and the package's postinst
# started it again four minutes after this script had stopped it.
#
#   sh tests/tooling/guest_clock_settle.sh [max_seconds]      (default 300)
#
# (STOKE_SETTLE_APT_UNITS replaces the apt services waited on: for the
# red/green test only.)
#
# Each reading is printed ("  +N s: tick T, freq F ppm"); the verdict is the
# one "guest clock:" line, last: SETTLED, exit 0; REFUSED, exit 2 -- including
# a reading that cannot be taken, since a check that cannot evaluate must not
# read as a pass.

MAX=${1:-300}
case "$MAX" in
    ''|*[!0-9]*) echo "guest clock: REFUSED -- '$MAX' is not a whole number of seconds"; exit 2 ;;
esac
if [ "$(id -u)" -ne 0 ]; then
    echo "guest clock: REFUSED -- not root: systemd-timesyncd cannot be stopped"
    exit 2
fi

PY=$(mktemp)
cat > "$PY" <<'PY'
import ctypes, ctypes.util
class timex(ctypes.Structure):
    _fields_ = [("modes", ctypes.c_uint), ("offset", ctypes.c_long), ("freq", ctypes.c_long),
                ("maxerror", ctypes.c_long), ("esterror", ctypes.c_long), ("status", ctypes.c_int),
                ("constant", ctypes.c_long), ("precision", ctypes.c_long), ("tolerance", ctypes.c_long),
                ("time_sec", ctypes.c_long), ("time_usec", ctypes.c_long), ("tick", ctypes.c_long),
                ("ppsfreq", ctypes.c_long), ("jitter", ctypes.c_long), ("shift", ctypes.c_int),
                ("stabil", ctypes.c_long), ("jitcnt", ctypes.c_long), ("calcnt", ctypes.c_long),
                ("errcnt", ctypes.c_long), ("stbcnt", ctypes.c_long), ("tai", ctypes.c_int),
                ("pad", ctypes.c_int * 11)]
libc = ctypes.CDLL(ctypes.util.find_library("c"), use_errno=True)
t = timex()
if libc.adjtimex(ctypes.byref(t)) >= 0:
    print(t.tick, int(round(t.freq / 65536)))
PY

# Section 14: apt first. apt-daily-upgrade.timer is Persistent, so a missed run
# fires minutes after the distro boots, and a package upgrade can start
# timesyncd again; so stop both timers for this boot (not disabled: they return
# at the next boot) and wait out a run already under way BEFORE timesyncd is
# stopped.
APT_UNITS=${STOKE_SETTLE_APT_UNITS:-"apt-daily.service apt-daily-upgrade.service"}
apt_busy() {
    for s in $APT_UNITS; do
        # A oneshot service reads "activating" while it runs, which
        # `systemctl is-active` does not count as running: ask for the state.
        case "$(systemctl show -p ActiveState --value "$s" 2>/dev/null)" in
            activating|active|reloading|deactivating) return 0 ;;
        esac
    done
    return 1
}
systemctl stop apt-daily.timer apt-daily-upgrade.timer 2>/dev/null
for tm in apt-daily.timer apt-daily-upgrade.timer; do
    if systemctl is-active --quiet "$tm" 2>/dev/null; then
        echo "guest clock: REFUSED -- $tm is still active after a stop"
        rm -f "$PY"; exit 2
    fi
done
apt_waited=0
while apt_busy; do
    if [ "$apt_waited" -ge "$MAX" ]; then
        echo "guest clock: REFUSED -- an apt run ($APT_UNITS) was still going after $MAX s"
        rm -f "$PY"; exit 2
    fi
    echo "  apt run in progress; waiting (+$apt_waited s)"
    sleep 15
    apt_waited=$((apt_waited + 15))
done
if [ "$apt_waited" -gt 0 ]; then
    apt_how="apt timers stopped, waited $apt_waited s for an apt run"
else
    apt_how="apt timers stopped"
fi

if systemctl is-active --quiet systemd-timesyncd 2>/dev/null; then
    if ! systemctl stop systemd-timesyncd; then
        echo "guest clock: REFUSED -- systemd-timesyncd is running and could not be stopped"
        rm -f "$PY"; exit 2
    fi
    how="$apt_how; stopped systemd-timesyncd"
else
    how="$apt_how; systemd-timesyncd was not running"
fi

good=0; waited=0
while :; do
    set -- $(python3 "$PY" 2>/dev/null)
    tick=${1:-?}; freq=${2:-?}
    echo "  +$waited s: tick $tick, freq $freq ppm"
    if [ "$tick" = 10000 ] && [ "$freq" -ge -100 ] 2>/dev/null && [ "$freq" -le 100 ]; then
        good=$((good + 1))
    else
        good=0
    fi
    [ "$good" -ge 3 ] && break
    if [ "$waited" -ge "$MAX" ]; then
        echo "guest clock: REFUSED -- the kernel did not hold tick 10000 within $MAX s (last: tick $tick, freq $freq ppm; $how)"
        rm -f "$PY"; exit 2
    fi
    sleep 15
    waited=$((waited + 15))
done
rm -f "$PY"
echo "guest clock: SETTLED -- tick $tick, freq $freq ppm in 3 readings 15 s apart, after $waited s ($how)"
