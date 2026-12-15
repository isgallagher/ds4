#!/bin/bash
# stop-router.sh — take the ds4 serving path down, and keep it down.
#
#   ./stop-router.sh              stop it, wait for the drain, report what is left
#   ./stop-router.sh --dry-run    print exactly what would run; change nothing
#
# WHY THIS FILE EXISTS. The router is a launchd job with KeepAlive set
# (launchd/com.ds4.serve-router.plist), so `kill <pid>` does not stop it: launchd
# starts another one within ThrottleInterval=10. Stopping means booting the job out of
# the gui domain. That is the whole trick, it was written in a plist comment, and it is
# now in a filename.
#
# WHAT IT NEVER DOES: force-kill. Stopping the router tells each engine child to write
# its shutdown checkpoint, and the job's ExitTimeOut is 180 s for exactly that reason.
# A process that will not exit on its own is a finding, so this script prints the pid,
# what it holds, and the command that would end it — and stops.
#
# The same lifecycle also lives in ./ds4srv (JOB=router stop|start|restart|status|
# doctor|probes), which is the tool for the detail. This script is the two-step path
# with no environment variable to remember, and it waits the full 180 s the router is
# allowed to take where ds4srv's stop stops counting at 90.
#
# Run it from a terminal, not from an agent session that the router is serving: the
# turn that issues this stops when the engine child does.

set -uo pipefail
LABEL="com.ds4.serve-router"
DOMAIN="gui/$(id -u)"
TARGET="$DOMAIN/$LABEL"
KV_PARENT="${DS4_KV_PARENT:-$HOME/.ds4/kv}"
WAIT="${WAIT_TIMEOUT:-180}"          # the job's ExitTimeOut, in seconds
DRY=0

case "${1:-}" in
    "") ;;
    --dry-run) DRY=1 ;;
    *) printf 'stop-router.sh: I do not know the argument "%s". Only --dry-run.\n' "$1" >&2; exit 2 ;;
esac

say() { printf '%s %s\n' "$(date '+%H:%M:%S')" "$*"; }

# The router is the process in router mode: the binary is two-mode, so the flag that
# means router is --models-preset. ds4srv:211 uses the same test, and for the same
# reason — a bare name match finds a child too.
router_pid() { pgrep -f 'ds4-router.*--models-preset' | head -1; }

# Every process under $1, to any depth. The engine child is reached through the shim,
# and it is exec'd through ~/.ds4/serve/<job>/prod, so its command name is `prod` and a
# name-based search misses it (ds4srv's engine_pids() learned that the hard way).
descendants() {
    local p="$1" kid
    for kid in $(pgrep -P "$p" 2>/dev/null); do
        printf '%s\n' "$kid"
        descendants "$kid"
    done
}

held() { # one line: what this pid is and how much it holds
    local p="$1"
    ps -o pid=,etime=,rss=,comm= -p "$p" 2>/dev/null |
        awk '{ rss=$3; $2=$2; printf "    pid %-8s up %s  %.1f GiB  %s\n", $1, $2, rss/1048576, $4 }'
}

if ! launchctl print "$TARGET" >/dev/null 2>&1; then
    say "$LABEL is not loaded — nothing to stop."
    stray=$(router_pid)
    [ -n "$stray" ] && say "  WARNING a router process IS running (pid $stray) without the job. It was"
    [ -n "$stray" ] && say "  started by hand. Kill that pid yourself if you want it gone."
    exit 0
fi

RP=$(router_pid)
KIDS=""
if [ -n "$RP" ]; then
    KIDS=$(descendants "$RP" | tr '\n' ' ')
fi

say "stopping $LABEL (router pid ${RP:-none}, engine descendants: ${KIDS:-none})"
if [ "$DRY" = "1" ]; then
    say "  would run: launchctl bootout $TARGET"
    say "  then wait up to ${WAIT}s for pid ${RP:-?} and its children ${KIDS:-<none>} to leave"
    say "  nothing was changed."
    exit 0
fi

# bootout removes the job AND sends SIGTERM, so a crash-restart cannot happen behind it.
if ! launchctl bootout "$TARGET" 2>&1; then
    say "launchctl bootout failed. The job's state is what matters now:"
    say "  launchctl print $TARGET"
    exit 1
fi

deadline=$(( $(date +%s) + WAIT ))
while [ "$(date +%s)" -lt "$deadline" ]; do
    still=""
    [ -n "$RP" ] && kill -0 "$RP" 2>/dev/null && still="$still $RP"
    for k in $KIDS; do kill -0 "$k" 2>/dev/null && still="$still $k"; done
    [ -z "$still" ] && break
    sleep 1
done

if [ -n "${still:-}" ]; then
    say "STILL RUNNING after ${WAIT}s:$still — not force-killing. That would lose a"
    say "shutdown checkpoint mid-write. What each one is, and the command that ends it:"
    for p in $still; do held "$p"; done
    say "  kill $still        # SIGTERM again; kill -9 only if you accept the lost write"
    say "  tail -40 $HOME/ds4-router.log"
    exit 1
fi

say "stopped, and it stays stopped: the job is out of $DOMAIN."
if [ -n "$(router_pid)" ]; then
    say "  WARNING another router appeared (pid $(router_pid)) — something else is"
    say "  supervising it. Find it before starting again: launchctl list | grep ds4"
fi
if [ -d "$KV_PARENT" ]; then
    say "  checkpoints: $(find "$KV_PARENT" -name '*.kv' 2>/dev/null | wc -l | tr -d ' ') .kv files"
    say "  still on disk under $KV_PARENT. Delete them now if that is the plan; the"
    say "  engine recreates the directory it opens at start (ds4_kvstore.c:1551)."
else
    say "  checkpoints: $KV_PARENT does not exist — the engine will recreate it on the"
    say "  first model load after the next start (ds4_kvstore.c:1551)."
fi
say "bring it back with ./start-router.sh"
