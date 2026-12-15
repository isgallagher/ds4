#!/bin/bash
# start-router.sh — bring the ds4 serving path back up, and prove it answers.
#
#   ./start-router.sh             start it, wait for the door, load the model, report
#   ./start-router.sh --no-warm   start it and stop at the door (the model loads on the
#                                 first real request instead of here)
#   ./start-router.sh --restart   it is already up: roll onto the installed binary
#   ./start-router.sh --dry-run   print exactly what would run; change nothing
#
# WHY THIS FILE EXISTS. The job is a launchd KeepAlive job
# (launchd/com.ds4.serve-router.plist) and the pair of commands that work is
# `launchctl bootout gui/<uid>/com.ds4.serve-router` and `launchctl bootstrap`. They
# were written in a plist comment and in ./ds4srv behind a JOB= variable. This is the
# other half of the pair, with no variable to remember.
#
# WHAT "up" MEANS HERE, and why a listening port is not enough. On 2026-12-12 a test
# restored prod, printed prod_restored:1, and the owner's agent was dead for a minute:
# the router validates the model NAME in the request against its own INI, and the name
# the agent sends is a variant (`…-reasoner`) that a base-name INI does not declare.
# A 400 is not retryable, so a green socket and a dead session are both true at once.
# So this script finishes with one completion under the client's own model id, read
# from the environment or from pi's settings — and a model load is also what recreates
# the KV store directory (ds4_kvstore.c:1551), which is the reason to warm from here
# rather than wait for the next request to do it.
#
# The same lifecycle also lives in ./ds4srv (JOB=router stop|start|restart|status|
# doctor|probes|cutover), which is the tool for the detail. ./router-redeploy.sh is the
# one that swaps a new engine binary under the router.
#
# Run it from a terminal, not from an agent session the router is serving: a --restart
# stops the engine child that is answering the turn that issues it.

set -uo pipefail
LABEL="com.ds4.serve-router"
DOMAIN="gui/$(id -u)"
TARGET="$DOMAIN/$LABEL"
PLIST="$HOME/Library/LaunchAgents/$LABEL.plist"
REPO="${REPO:-$HOME/repos/ds4}"
LOG="$HOME/ds4-router.log"
STATE="${DS4_ROUTER_STATE:-$HOME/.ds4/router}"
PORT="${PORT:-8080}"
KV_PARENT="${DS4_KV_PARENT:-$HOME/.ds4/kv}"
LISTEN_WAIT="${LISTEN_WAIT:-120}"      # the router binds in a second; this is slack
LOAD_WAIT="${LOAD_WAIT:-600}"          # a real model load: ~71 GiB mapped, minutes
DRY=0; WARM=1; RESTART=0

for a in "$@"; do
    case "$a" in
        --dry-run) DRY=1 ;;
        --no-warm) WARM=0 ;;
        --restart) RESTART=1 ;;
        *) printf 'start-router.sh: I do not know the argument "%s".\n' "$a" >&2
           printf '  try: ./start-router.sh [--no-warm] [--restart] [--dry-run]\n' >&2; exit 2 ;;
    esac
done

say() { printf '%s %s\n' "$(date '+%H:%M:%S')" "$*"; }
router_pid() { pgrep -f 'ds4-router.*--models-preset' | head -1; }
loaded() { launchctl print "$TARGET" >/dev/null 2>&1; }

# The name the client actually sends. PI_MODEL is what this session was launched with;
# pi's settings.json is what a fresh one will ask for. Neither is guessed from a model
# list, because the failure this guards is a name mismatch, not a load failure.
client_model() {
    [ -n "${PI_MODEL:-}" ] && { printf '%s' "$PI_MODEL"; return 0; }
    local f="$HOME/.pi/agent/settings.json"
    [ -f "$f" ] && jq -r '.defaultModel // empty' "$f" 2>/dev/null | { read -r m; [ -n "$m" ] && { printf '%s' "$m"; return 0; }; }
    printf 'qwen3.8-flash-next-reasoner'
}

report_store() {
    if [ -d "$KV_PARENT" ]; then
        for d in "$KV_PARENT"/*/; do
            [ -d "$d" ] || continue
            printf '  store  %s — %s .kv files, %s\n' "${d%/}" \
                "$(find "$d" -name '*.kv' 2>/dev/null | wc -l | tr -d ' ')" \
                "$(du -sh "$d" 2>/dev/null | cut -f1)"
        done
    else
        printf '  store  %s does not exist yet — the engine child creates it when it opens\n' "$KV_PARENT"
        printf '         its cache (ds4_kvstore.c:1551), so it appears with the load, not\n'
        printf '         with the router.\n'
    fi
}

RP=$(router_pid)
if loaded && [ -n "$RP" ] && [ "$RESTART" = "0" ]; then
    say "$LABEL is already running (pid $RP). Nothing to start."
    say "  door     http://127.0.0.1:$PORT   models: $(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '.data | length' 2>/dev/null)"
    say "  resident $(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '[.data[]? | select(.status.value=="loaded") | .id] | join(",")' 2>/dev/null)"
    report_store
    say "to roll onto the installed binary: ./start-router.sh --restart"
    exit 0
fi

if [ "$RESTART" = "1" ] && loaded && [ -n "$RP" ]; then
    say "restarting $LABEL (kickstart -k: SIGTERM to pid $RP, the children write their"
    say "shutdown checkpoints, launchd starts the next one)"
    [ "$DRY" = "1" ] && { say "  would run: launchctl kickstart -k $TARGET"; exit 0; }
    launchctl kickstart -k "$TARGET" || { say "kickstart failed; read: launchctl print $TARGET"; exit 1; }
else
    if ! loaded; then
        [ -f "$PLIST" ] || {
            say "the job is not loaded and $PLIST is not installed."
            say "  fix: cd $REPO && ./ds4srv JOB=router install"
            say "  (it renders launchd/com.ds4.serve-router.plist from the @HOME@ template)"
            exit 1
        }
        [ -x "$REPO/ds4-router" ] || say "  note: $REPO/ds4-router is missing; serve-router.sh refuses unless the prod pointer or that binary resolves (run ./build-router.sh)"
        say "bootstrapping $LABEL into $DOMAIN"
        if [ "$DRY" = "1" ]; then
            say "  would run: launchctl bootstrap $DOMAIN $PLIST"
            say "  then wait for the router's own listening line in $LOG and one completion."
            exit 0
        fi
        berr=$(launchctl bootstrap "$DOMAIN" "$PLIST" 2>&1) || {
            if loaded; then say "launchd says it is already loaded ($berr) — continuing to the checks"
            else say "bootstrap failed: $berr"; exit 1; fi
        }
    else
        say "$LABEL is loaded but not running — waiting for launchd to start it"
        [ "$DRY" = "1" ] && { say "  would only wait and check. exit 0"; exit 0; }
    fi
fi

# Wait for the line the ROUTER prints, and for a live process. ds4srv:688-714 carries
# the reason: a grep alone once reported "listening after 0s" for a process that had
# already died, because the line was in the log from an earlier run. Both, or nothing.
MARK=$( [ -f "$LOG" ] && wc -c < "$LOG" | tr -d ' ' || echo 0 )
say "waiting up to ${LISTEN_WAIT}s for the router to listen (log marker $MARK)"
t0=$(date +%s); up=""
while [ $(( $(date +%s) - t0 )) -lt "$LISTEN_WAIT" ]; do
    RP=$(router_pid)
    if [ -n "$RP" ] && tail -c +"$((MARK + 1))" "$LOG" 2>/dev/null |
           grep -q 'server_on_li: listening on http'; then up=1; break; fi
    sleep 1
done
if [ -z "$up" ]; then
    say "NOT LISTENING after ${LISTEN_WAIT}s. The launcher refuses before it execs when"
    say "the config is not rendered or the binary does not verify — its reasons are in $LOG:"
    tail -15 "$LOG" 2>/dev/null | sed 's/^/    /'
    exit 1
fi
say "  ok  router pid $RP, listening after $(( $(date +%s) - t0 ))s"

models=$(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '[.data[]?.id] | join(",")' 2>/dev/null)
[ -n "$models" ] || { say "  FAIL  /v1/models answered no model list. Is this the router on $PORT?"; exit 1; }
say "  ok  /v1/models — $models   (INI declares $(grep -cE '^\[[^*]' "$STATE/models.ini" 2>/dev/null))"

if [ "$WARM" = "0" ]; then
    say "--no-warm: stopping here. The first request loads the model and creates the store."
    report_store
    exit 0
fi

M=$(client_model)
say "warming the engine with the client's own model name: $M"
say "  a cold load maps the whole model into RAM and takes minutes; it is the same load"
say "  the first real request would pay anyway."
out=$(mktemp)
t0=$(date +%s)
code=$(curl -s -m "$LOAD_WAIT" -o "$out" -w '%{http_code}' \
    "http://127.0.0.1:$PORT/v1/chat/completions" -H 'Content-Type: application/json' \
    -d "{\"model\":\"$M\",\"messages\":[{\"role\":\"user\",\"content\":\"Reply with exactly one word.\"}],\"max_tokens\":8,\"temperature\":0}")
rc=$?
secs=$(( $(date +%s) - t0 ))
txt=$(jq -r '[(.choices[0].message.content // ""), (.choices[0].message.reasoning_content // "")] | map(select(. != "")) | join(" | ")' "$out" 2>/dev/null)
if [ "$code" = "200" ] && [ -n "$txt" ]; then
    say "  ok  $M answered in ${secs}s: ${txt:0:60}"
else
    say "  FAIL  HTTP ${code:-none} in ${secs}s (curl rc $rc)"
    head -c 300 "$out" 2>/dev/null | sed 's/^/    /'; echo
    say "  a 400 naming the model is the NAME surface, not a load problem: declare it as"
    say "  an alias in $STATE/models.ini (template: $REPO/router/models.ini.in) and"
    say "  re-run ./build-router.sh. Read-only proof: ./router-proof.sh"
    rm -f "$out"
    exit 1
fi
rm -f "$out"

say "  resident now: $(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '[.data[]? | select(.status.value=="loaded") | .id] | join(",")' 2>/dev/null)"
report_store
say "serving. watch: tail -f $LOG     detail: ./ds4srv JOB=router status"
