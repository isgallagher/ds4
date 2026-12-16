#!/bin/bash
# router-live.sh — hand the box to the REQ-11 router and prove it is a serving path
# before this session's next token depends on it. R2 + R4 landed; this is step three of
# the owner's order ("R2 then R4 then the cutover"), 2026-12-12.
#
# WHAT IT DOES
#   1. pre-flight — refuse to begin unless prod is green, the router artifacts verify,
#      the model set is rendered, and the NAME THIS AGENT SENDS is routable by that set;
#   2. hand the door to JOB=router (prod stops; nothing is force-killed);
#   3. prove four things on the real engine, in the order that keeps the session alive:
#        P1 the agent's own model id answers with text      — if this fails, we are dead;
#        P2 the child's /status says requests_in_flight=0 at rest — R4's idle signal is real;
#        P3 the variant suffixes still select thinking      — -reasoner vs -chat;
#        P4 a name the INI does not carry is refused 400    — the front door still works;
#   4. on ANY failure: restore prod, prove prod, write the receipt, exit non-zero.
#
# THE ONE RULE (the owner's, 2026-12-12): every sequence that takes the box away brings
# `prod` back up. The restore is on an EXIT trap, so it runs on the failure path, on a
# timeout, and on Ctrl-C. On success the router STAYS UP — that is the point of this
# script — and the last line prints the one command that puts the direct box back.
#
# Run it detached: it stops the server that serves you.
#   mkdir -p ~/.ds4/router/live
#   nohup ~/repos/ds4/router-live.sh >~/.ds4/router/live/fire.log 2>&1 </dev/null & disown

set -uo pipefail

REPO="$HOME/repos/ds4"
SRV="$REPO/ds4srv"
STATE="$HOME/.ds4/router"
LIVE_DIR="$STATE/live"
STAMP=$(date '+%Y-%m-%d-%H%M%S')
LOG="$LIVE_DIR/$STAMP.log"
RECEIPT="$LIVE_DIR/LAST.json"
PORT="${PORT:-8080}"
PROD_JOB="512k"
# The name this agent sends: PI_MODEL from this shell, else pi's settings.json. The
# comment here used to say "PI_MODEL, read from the env" while the code read
# AGENT_MODEL only and defaulted to the 512k profile's name (fixed 2026-12-15; shared
# helper router-client-model.sh).
. "$REPO/router-client-model.sh" || {
    printf 'router-live.sh: cannot read %s\n' "$REPO/router-client-model.sh" >&2; exit 1; }
AGENT_MODEL="${AGENT_MODEL:-$(client_model)}"
LOAD_WAIT="${LOAD_WAIT:-420}"

mkdir -p "$LIVE_DIR"; : > "$LOG"
say() { printf '%s\n' "$*" | tee -a "$LOG"; }
P1="not-run"; P2="not-run"; P3="not-run"; P4="not-run"
VERDICT="incomplete"; RESTORED=0; LEFT_ON_ROUTER=0
# Did we actually take the door? A pre-flight refusal must NOT run the hand-back: prod is
# still serving, so a loop that waits for the box to be "free" before starting prod waits
# 300 seconds for a process that is supposed to be there. Measured 2026-12-12: a refusal
# at the /status pre-flight printed "still up after 300s — not force-killing" about the
# healthy prod server it had never stopped.
HANDED=0

write_receipt() {
    printf '{\n  "at": "%s",\n  "verdict": "%s",\n  "router_up": %s,\n  "P1_agent_model": "%s",\n  "P2_status_idle": "%s",\n  "P3_thinking_suffix": "%s",\n  "P4_undeclared_refused": "%s",\n  "prod_restored": %s,\n  "log": "%s"\n}\n' \
        "$(date '+%Y-%m-%dT%H:%M:%S%z')" "$VERDICT" "$LEFT_ON_ROUTER" "$P1" "$P2" "$P3" "$P4" "$RESTORED" "$LOG" > "$RECEIPT"
}

# ---------------------------------------------------------------------------
restore_prod() {
    trap - EXIT
    say ""
    if [ "$HANDED" = 0 ]; then
        say "=== NOTHING WAS TAKEN AWAY — the refusal happened before the handover ==="
        say "  $(JOB="$PROD_JOB" "$SRV" probes 2>/dev/null | tail -1)"
        VERDICT="${VERDICT:-refused}-nothing-touched"
        write_receipt
        say "  verdict=$VERDICT (prod was never stopped, so there is nothing to restore)"
        exit 1
    fi
    say "=== RESTORE: back to JOB=$PROD_JOB (the direct box) ==="
    JOB=router "$SRV" stop >>"$LOG" 2>&1 || say "  note: router stop returned non-zero; continuing"
    local waited=0
    while [ -n "$(pgrep -x ds4-router)$(pgrep -x ds4-server)" ] && [ "$waited" -lt 300 ]; do
        sleep 3; waited=$((waited + 3))
    done
    [ -n "$(pgrep -x ds4-router)$(pgrep -x ds4-server)" ] \
        && say "  WARNING: still up after ${waited}s — not force-killing, they are draining" \
        || say "  box free after ${waited}s"
    local m out
    m=$( [ -f "$HOME/ds4-$PROD_JOB.log" ] && wc -c < "$HOME/ds4-$PROD_JOB.log" | tr -d ' ' || echo 0 )
    JOB="$PROD_JOB" "$SRV" start >>"$LOG" 2>&1
    out=$(JOB="$PROD_JOB" "$SRV" wait-and-probe "$m" 2>&1); printf '%s\n' "$out" >> "$LOG"
    if printf '%s\n' "$out" | grep -q 'probes: PASS'; then
        RESTORED=1
        say "  prod is serving: $(JOB="$PROD_JOB" "$SRV" probes 2>/dev/null | tail -1)"
    else
        say "  *** PROD IS NOT VERIFIED *** last lines of $HOME/ds4-$PROD_JOB.log:"
        tail -10 "$HOME/ds4-$PROD_JOB.log" 2>/dev/null | tee -a "$LOG"
        say "  Next: JOB=$PROD_JOB ./ds4srv logs 60 ; JOB=$PROD_JOB ./ds4srv revert"
    fi
    write_receipt
    say "  verdict=$VERDICT P1=$P1 P2=$P2 P3=$P3 P4=$P4 restored=$RESTORED"
    [ "$RESTORED" = 1 ] || exit 1
    exit 0
}
# The success path disarms the trap and leaves the router serving. Every other exit —
# failure, timeout, Ctrl-C, a script error — runs the restore.
finish_on_router() {
    trap - EXIT
    VERDICT="router-serving"
    LEFT_ON_ROUTER=1
    write_receipt
    say ""
    say "=== THE ROUTER IS THE SERVING PATH ==="
    say "  $(JOB=router "$SRV" probes 2>/dev/null | tail -1)"
    say "  revert with:  JOB=router ./ds4srv stop && JOB=$PROD_JOB ./ds4srv start"
    say "  receipt: $RECEIPT"
    exit 0
}
trap restore_prod EXIT

completion() { # $1=model $2=max-seconds -> sets CODE, TEXT; rc 0 on 200+text
    local out; out=$(mktemp)
    CODE=$(curl -s -m "$2" -o "$out" -w '%{http_code}' "http://127.0.0.1:$PORT/v1/chat/completions" \
        -H 'Content-Type: application/json' \
        -d "{\"model\":\"$1\",\"messages\":[{\"role\":\"user\",\"content\":\"Reply with exactly one word.\"}],\"max_tokens\":16,\"temperature\":0}" 2>/dev/null)
    TEXT=$(jq -r '[(.choices[0].message.content // ""), (.choices[0].message.reasoning_content // "")] | map(select(. != "")) | join(" | ")' "$out" 2>/dev/null)
    REASON=$(jq -r '.choices[0].message.reasoning_content // ""' "$out" 2>/dev/null)
    BODY=$(head -c 200 "$out"); rm -f "$out"
    [ "$CODE" = 200 ] && [ -n "$TEXT" ]
}

# ---------------------------------------------------------------------------
say "router cutover — $STAMP"
say "the agent's own model id: $AGENT_MODEL"
say ""

# ---- 1. pre-flight ----
if [ -n "$(pgrep -x ds4-router)" ]; then
    VERDICT="refused-to-start"; say "a ds4-router is already running. Not stacking another."; exit 1
fi
if ! JOB="$PROD_JOB" "$SRV" probes >>"$LOG" 2>&1; then
    VERDICT="refused-to-start"; say "prod is not green before we start. Nothing touched."; exit 1
fi
say "pre-flight: prod green — $(JOB="$PROD_JOB" "$SRV" probes 2>/dev/null | tail -1)"
[ -x "$REPO/ds4-router" ] || { VERDICT="refused-to-start"; say "no $REPO/ds4-router — run ./build-router.sh"; exit 1; }
codesign -v "$REPO/ds4-router" || { VERDICT="refused-to-start"; say "ds4-router does not verify"; exit 1; }
for f in models.ini models.table; do
    [ -f "$STATE/$f" ] || { VERDICT="refused-to-start"; say "no $STATE/$f — run ./build-router.sh"; exit 1; }
done
# the name this session runs on must be routable, or the cutover kills the agent that
# did the cutover (measured 2026-12-12: a 400 in milliseconds, not retryable)
if ! grep -q "^\[$AGENT_MODEL\]" "$STATE/models.ini" && ! grep -q "^alias.*$AGENT_MODEL" "$STATE/models.ini"; then
    VERDICT="refused-to-start"; say "$AGENT_MODEL is neither a section nor a declared alias in $STATE/models.ini"; exit 1
fi
# the child must carry the /status endpoint R4 depends on
STATUS_BIN=$(JOB="$PROD_JOB" "$SRV" status 2>/dev/null | awk '/^  prod /{print $3}')
[ -n "$STATUS_BIN" ] && [ -x "$STATUS_BIN" ] || STATUS_BIN="$REPO/ds4-server"
[ "$(strings "$STATUS_BIN" 2>/dev/null | grep -c '"model_busy"')" = 1 ] \
    || { VERDICT="refused-to-start"; say "the prod binary ($(basename "$STATUS_BIN")) has no /status — R4's idle timer would never unload. Cut over the engine first."; exit 1; }
say "pre-flight: $AGENT_MODEL routes, the router verifies, the child speaks /status"
say ""

# ---- 2. hand the door to the router ----
say "=== 2. hand the box to JOB=router ==="
MARK=$( [ -f "$HOME/ds4-router.log" ] && wc -c < "$HOME/ds4-router.log" | tr -d ' ' || echo 0 )
JOB="$PROD_JOB" "$SRV" stop >>"$LOG" 2>&1 || { VERDICT="failed-stop"; say "could not stop prod"; exit 1; }
HANDED=1
JOB=router "$SRV" install >>"$LOG" 2>&1 || { VERDICT="failed-install"; say "could not install the router job"; exit 1; }
if ! JOB=router "$SRV" wait-and-probe "$MARK" >>"$LOG" 2>&1; then
    VERDICT="failed-router-start"; say "the router did not come up. Restoring prod."
    tail -20 "$HOME/ds4-router.log" 2>/dev/null | tee -a "$LOG"; exit 1
fi
say "  router up on $PORT"
say ""

# ---- P1. the name this session runs on ----
say "=== P1. POST model=$AGENT_MODEL — the name the agent itself sends ==="
if completion "$AGENT_MODEL" "$LOAD_WAIT"; then
    P1="pass"; say "  -> HTTP 200 in the load window, text present. The session survives."
else
    P1="fail"; say "  -> FAILED (http ${CODE:-none}). The router is not a serving path. Restoring prod."
    say "     body: $BODY"; exit 1
fi
say ""

# ---- P2. the child's own idle signal, read directly on the child's port ----
say "=== P2. the child's GET /status at rest — R4 depends on this reading 0 ==="
CHILD_PORT=$(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '
    [.data[]? | select(.status.value=="loaded") | . as $m | ($m.status.args | index("--port")) | $m.status.args[.+1]][0] // empty')
if [ -z "$CHILD_PORT" ]; then
    P2="fail"; say "  -> the card named no loaded child, so there is no port to ask. Restoring prod."; exit 1
fi
sleep 2
STATUS=$(curl -s -m 10 "http://127.0.0.1:$CHILD_PORT/status")
say "  child port $CHILD_PORT answers: $STATUS"
FLIGHT=$(printf '%s' "$STATUS" | jq -r '.requests_in_flight')
CONNS=$(printf '%s' "$STATUS" | jq -r '.connections')
if [ "$FLIGHT" = "0" ]; then
    P2="pass"
    say "  -> requests_in_flight=0 at rest (connections=$CONNS). The idle timer reads work, not sockets."
    say "  model_busy=$(printf '%s' "$STATUS" | jq -r '.model_busy'), ctx_size=$(printf '%s' "$STATUS" | jq -r '.ctx_size')"
elif [ "$FLIGHT" = "null" ] || [ -z "$FLIGHT" ]; then
    # This is the shape of the 2026-12-12 failure: the field is absent because the CHILD is
    # an older binary than the one prod points at. A router child is started by the shim
    # through the profile launcher, so unless that launcher resolves the prod pointer the
    # box serves a build nobody cut over. Read the field, and the run tells you the truth.
    P2="fail"
    say "  -> the child has no requests_in_flight field: it is NOT the prod binary."
    say "     the launcher must resolve ~/.ds4/serve/<profile>/prod (fixed 2026-12-12); check"
    say "     that the pointer exists: ls -l ~/.ds4/serve/512k/prod"
    exit 1
else
    P2="fail"
    say "  -> a finished request left requests_in_flight=$FLIGHT; the model would never unload. Restoring prod."
    exit 1
fi
say ""

# ---- P3. the suffix still selects thinking, through the router ----
say "=== P3. -reasoner vs -chat through the router ==="
base=${AGENT_MODEL%-*}
completion "$AGENT_MODEL" 120 >/dev/null; R_REASON_LEN=${#REASON}
completion "${base}-chat" 120 >/dev/null; C_REASON_LEN=${#REASON}
say "  $AGENT_MODEL reasoning_content length=$R_REASON_LEN ; ${base}-chat reasoning_content length=$C_REASON_LEN"
if [ "$R_REASON_LEN" -gt 0 ] && [ "$C_REASON_LEN" = 0 ]; then
    P3="pass"; say "  -> the body still reaches the engine unchanged, so the suffix still means what it says."
else
    P3="fail"; say "  -> the suffix did not change the generation. Restoring prod."; exit 1
fi
say ""

# ---- P4. the front door still refuses what the INI never declared ----
say "=== P4. a name the INI does not carry ==="
CODE=$(curl -s -m 20 -o /tmp/rl-p4.json -w '%{http_code}' "http://127.0.0.1:$PORT/v1/chat/completions" \
    -H 'Content-Type: application/json' -d '{"model":"no-such-model","messages":[{"role":"user","content":"x"}],"max_tokens":4}')
say "  http=$CODE body=$(head -c 140 /tmp/rl-p4.json)"
if [ "$CODE" = "400" ] && grep -q "no-such-model" /tmp/rl-p4.json; then
    P4="pass"; say "  -> refused at the front door, as designed (llama.cpp's shape; see design §9.3)."
else
    P4="fail"; say "  -> expected 400 naming the model. Restoring prod."; exit 1
fi
say ""
say "all four proofs green. Leaving the router as the serving path."
finish_on_router
