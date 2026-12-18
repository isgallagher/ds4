#!/bin/bash
# router-redeploy.sh — put new engine bytes under the router, and bring the router back.
#
# Why this exists: `ds4srv cutover` was written when one launchd job held the box. Since
# 2026-12-12 23:24 the ROUTER holds the box and its children read ~/.ds4/serve/512k/prod
# through the launcher (docs/CUTOVER.md §Who resolves the pointer), so cutting the engine
# over means: hand the box back to the direct job, flip the pointer and verify there, then
# give the door to the router again. Doing that by hand in an interactive turn is how a
# session ends its own inference: the stop kills the server that is answering the question.
#
# The rule it follows is the owner's standing one for this box: every sequence that takes
# the box away must bring a serving box back — here the router, with the direct job as the
# fallback if the router refuses to come up.
#
#   ./router-redeploy.sh --target ~/.ds4/candidate/<stamp>/ds4-server --note "what changed"
#   nohup ~/repos/ds4/router-redeploy.sh --target … --note … >~/.ds4/router/redeploy/fire.log 2>&1 </dev/null & disown

set -uo pipefail
REPO="$HOME/repos/ds4"; SRV="$REPO/ds4srv"
PROD_JOB="512k"
PORT="${PORT:-8080}"; LOAD_WAIT="${LOAD_WAIT:-420}"
# The name the client actually sends, not the 512k profile's: the router serves three
# models and the agent can be on any of them (2026-12-15: this session ran
# deepseek-v4.1-flash while the default probed qwen3.8-flash-next-reasoner, the
# router's load for it was evicted mid-flight, and P1 got 400). Shared helper.
. "$REPO/router-client-model.sh" || {
    echo "router-redeploy.sh: cannot read $REPO/router-client-model.sh" >&2; exit 1; }
AGENT_MODEL="${AGENT_MODEL:-$(client_model)}"
TARGET=""; NOTE=""
while [ $# -gt 0 ]; do case "$1" in
    --target) TARGET=$2; shift 2;; --note) NOTE=$2; shift 2;;
    *) echo "unknown argument: $1" >&2; exit 1;; esac; done
STAMP=$(date '+%Y-%m-%d-%H%M%S'); DIR="$HOME/.ds4/router/redeploy"; mkdir -p "$DIR"
LOG="$DIR/$STAMP.log"; RECEIPT="$DIR/LAST.json"; : > "$LOG"
say() { printf '%s\n' "$*" | tee -a "$LOG"; }
VERDICT="incomplete"; ROUTER_UP=0; CUTOVER=""
finish() {
    printf '{"at":"%s","verdict":"%s","router_up":%s,"cutover":"%s","target":"%s","log":"%s"}\n' \
        "$(date '+%Y-%m-%dT%H:%M:%S%z')" "$VERDICT" "$ROUTER_UP" "$CUTOVER" "${TARGET:-}" "$LOG" > "$RECEIPT"
    say "receipt: $RECEIPT"
}
trap finish EXIT

say "engine redeploy — $STAMP"
# ---- pre-flight: refuse before anything moves ----
[ -n "$TARGET" ] || { VERDICT="refused"; say "no --target"; exit 1; }
[ "$(basename "$TARGET")" = ds4-server ] || { VERDICT="refused"
    say "the candidate is named $(basename "$TARGET"); every live-box check is pgrep -x ds4-server."
    say "  stage it as ~/.ds4/candidate/<stamp>/ds4-server and put the version in the DIRECTORY (docs/CUTOVER.md)."; exit 1; }
[ -x "$TARGET" ] || { VERDICT="refused"; say "no executable at $TARGET — run ./build.sh first"; exit 1; }
codesign -v "$TARGET" 2>>"$LOG" || { VERDICT="refused"; say "the candidate does not verify"; exit 1; }
# the two fields the router's idle timer and this project's probes depend on
for field in '"requests_in_flight"' '"model_busy"'; do
    [ "$(strings "$TARGET" | grep -cF -- "$field")" = 1 ] \
        || { VERDICT="refused"; say "$field is not in the candidate exactly once — wrong build?"; exit 1; }
done
say "pre-flight: candidate $(shasum -a 256 "$TARGET" | cut -c1-16) verifies, /status fields present"

# ---- 1. hand the box to the direct job so cutover can do its own pass checks ----
say ""
say "=== 1. the router gives up the box ==="
JOB=router "$SRV" stop >>"$LOG" 2>&1 || { VERDICT="failed-router-stop"; say "could not stop the router"; exit 1; }
# ---- 2. the cutover: flip the pointer, start the direct job, run its pass checks ----
say "=== 2. cutover onto the candidate (JOB=$PROD_JOB) ==="
if JOB="$PROD_JOB" "$SRV" cutover --target "$TARGET" --note "${NOTE:-router-redeploy}" >>"$LOG" 2>&1; then
    CUTOVER="ok"; say "  cutover: ok"
else
    CUTOVER="failed"; say "  cutover reported failure. Its own auto-revert is the safety net; continuing to bring a box back."
fi
say "  direct job: $(JOB="$PROD_JOB" "$SRV" probes 2>/dev/null | tail -1)"
# ---- 3. give the door back to the router ----
say ""
say "=== 3. back to the router ==="
JOB="$PROD_JOB" "$SRV" stop >>"$LOG" 2>&1 || say "  (the direct job was not running)"
MARK=$( [ -f "$HOME/ds4-router.log" ] && wc -c < "$HOME/ds4-router.log" | tr -d ' ' || echo 0 )
if ! JOB=router "$SRV" start >>"$LOG" 2>&1; then
    VERDICT="failed-router-start"; say "the router job did not start. Leaving the direct job up as the box."
    JOB="$PROD_JOB" "$SRV" start >>"$LOG" 2>&1
    exit 1
fi
for i in $(seq 1 60); do
    sleep 3
    curl -s -m 5 "http://127.0.0.1:$PORT/v1/models" | grep -q '"object"' && break
done
curl -s -m 5 "http://127.0.0.1:$PORT/v1/models" | grep -q '"object"' \
    || { VERDICT="failed-router-listening"; say "no answer on $PORT after 180 s. Restoring the direct job.";
         JOB=router "$SRV" stop >>"$LOG" 2>&1; JOB="$PROD_JOB" "$SRV" start >>"$LOG" 2>&1; exit 1; }
ROUTER_UP=1
say "  the router answers on $PORT"
# ---- 4. prove the agent's own name still works, and the child is the new bytes ----
say ""
say "=== 4. prove the serving path ==="
CODE=$(curl -s -m "$LOAD_WAIT" -o "$DIR/turn.json" -w '%{http_code}' "http://127.0.0.1:$PORT/v1/chat/completions" \
    -H 'Content-Type: application/json' \
    -d "{\"model\":\"$AGENT_MODEL\",\"messages\":[{\"role\":\"user\",\"content\":\"Reply with exactly one word.\"}],\"max_tokens\":16,\"temperature\":0}")
TEXT=$(jq -r '[(.choices[0].message.content // ""),(.choices[0].message.reasoning_content // "")]|map(select(.!=""))|join(" | ")' "$DIR/turn.json" 2>/dev/null)
if [ "$CODE" = 200 ] && [ -n "$TEXT" ]; then
    say "  P1 $AGENT_MODEL -> 200 with text. The session survives."
else
    VERDICT="failed-agent-name"
    say "  P1 FAILED for $AGENT_MODEL (http ${CODE:-none})."
    # Only the 512k direct job serves that name; any other model is served by the router
    # alone, so switching to the direct job would leave the session with no door
    # (2026-12-15: the failure path restored qwen3.8 while the session ran deepseek-v4.1).
    case "$AGENT_MODEL" in
        qwen3.8-flash-next*|qwen/qwen3.8-flash-next*)
            say "  the direct job (JOB=$PROD_JOB) serves that name; restoring it as the box."
            JOB=router "$SRV" stop >>"$LOG" 2>&1
            JOB="$PROD_JOB" "$SRV" start >>"$LOG" 2>&1 ;;
        *)
            say "  the direct job (JOB=$PROD_JOB) serves only qwen3.8-flash-next; leaving the router up for $AGENT_MODEL." ;;
    esac
    exit 1
fi
LOADED_ID=$(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '[.data[]?|select(.status.value=="loaded")][0].id // empty')
CHILD=$(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '[.data[]?|select(.status.value=="loaded")|
    . as $m|($m.status.args|index("--port"))|$m.status.args[.+1]][0] // empty')
STATUS=$(curl -s -m 10 "http://127.0.0.1:${CHILD:-0}/status")
# P2 reads the child's own in-flight counter right after the P1 completion returned.
# The child can still count that request in flight for a moment: measured
# 2026-12-18 15:37:31, requests_in_flight=1 on a redeploy whose cutover read ok,
# whose pointer flipped and whose child ran the candidate's bytes.  A first-sample
# fail reported a healthy redeploy as failed-status-field.  Poll for the idle
# reading instead.
P2_OK=0
for i in $(seq 1 20); do
    STATUS=$(curl -s -m 10 "http://127.0.0.1:${CHILD:-0}/status")
    printf '%s' "$STATUS" | grep -q '"requests_in_flight":0' && { P2_OK=1; break; }
    sleep 1
done
say "  P2 child /status ($LOADED_ID, port ${CHILD:-?}): $STATUS"
if [ "$P2_OK" = 1 ]; then say "  P2 ok"; else VERDICT="failed-status-field"; fi
# The loaded child is found by the port the router assigned it, not by the 512k profile's
# pointer: the agent's model may be a launcher row (qwen3.8 via ~/.ds4/serve/512k/prod),
# qwen4's fallback, or the engine row deepseek-v4.1-flash which runs ~/repos/ds4/ds4-server
# directly (no PROFILE= pointer). A pointer child is proven by its resolved path; a
# repo-build child by the digest of the bytes it runs.
CHILD_PID=$( [ -n "$CHILD" ] && lsof -nP -iTCP:"$CHILD" -sTCP:LISTEN -t 2>/dev/null | head -1 )
CHILD_EXE=$( [ -n "$CHILD_PID" ] && ps -p "$CHILD_PID" -o comm= 2>/dev/null | sed 's/^ *//' )
RUNNING=$( [ -n "$CHILD_EXE" ] && readlink -f "$CHILD_EXE" 2>/dev/null || echo unknown )
TARGET_REAL=$(readlink -f "$TARGET" 2>/dev/null || echo "$TARGET")
RUN_SHA=$( [ -n "$CHILD_EXE" ] && shasum -a 256 "$CHILD_EXE" 2>/dev/null | cut -c1-16 )
TGT_SHA=$(shasum -a 256 "$TARGET" 2>/dev/null | cut -c1-16)
say "  P3 the loaded child ($LOADED_ID, pid ${CHILD_PID:-?}) runs: $RUNNING (target $TARGET_REAL)"
if [ "$RUNNING" = "$TARGET_REAL" ]; then
    say "  P3 ok — the child runs the candidate through its prod pointer"
elif [ -n "$RUN_SHA" ] && [ "$RUN_SHA" = "$TGT_SHA" ]; then
    say "  P3 ok — the child runs the candidate's bytes ($RUN_SHA) from a repo build (no pointer governs it)"
else
    VERDICT="failed-child-bytes"
fi
say "  P4 router digest: $(tail -c +$((MARK + 1)) "$HOME/ds4-router.log" | grep -m1 'serving router' || echo n/a)"
[ "$VERDICT" = "incomplete" ] && VERDICT="redeploy-ok"
say ""
say "=== $VERDICT ==="
say "  revert the engine:  JOB=router ./ds4srv stop && JOB=$PROD_JOB ./ds4srv revert && JOB=$PROD_JOB ./ds4srv start && JOB=router ./ds4srv start"
say "  router receipt:     $HOME/.ds4/router/live/LAST.json"
[ "$VERDICT" = "redeploy-ok" ] && exit 0
exit 1
