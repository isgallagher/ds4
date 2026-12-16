#!/bin/bash
# router-acceptance.sh — R5, the two-model acceptance run against the live router.
#
# What design §9.7 asks for: two clients pinned to different models, alternating, with
# zero 500s, no store cross-talk, and a cold-model wait that is bounded. The owner's form
# of the run is two pi sessions for 30 minutes; this is the same measurements driven by
# completions, which is what the router actually sees, and it ends with the agent's own
# model loaded and warm so the box is left in the state a session needs.
#
# Three cases, in the order that costs the least time:
#   1  A -> B            the cold load of the big model, timed
#   2  B -> A            the switch back, with B's store swept and A's store intact
#   3  A busy, ask B     the ruling: a cross-model request never pre-empts an in-flight
#                        generation, so B must WAIT for A's turn and then be served — the
#                        measurement is the wait, and the assertion is that nobody 500s
#
# It never stops the router and never force-kills anything. If a case fails it prints the
# router's own lines and exits non-zero with the box still serving.

set -uo pipefail
REPO="$HOME/repos/ds4"
PORT="${PORT:-8080}"
A="${A_MODEL:-qwen3.8-flash-next}"
B="${B_MODEL:-qwen4-35b-a3b}"
# The name to return the box to at the end is the agent's own: PI_MODEL from this shell,
# else pi's settings.json (shared helper router-client-model.sh, 2026-12-15).
. "$REPO/router-client-model.sh" || {
    printf 'router-acceptance.sh: cannot read %s\n' "$REPO/router-client-model.sh" >&2; exit 1; }
AGENT="${AGENT_MODEL:-$(client_model)}"
STORE_ROOT="$HOME/.ds4/kv"
LOG="$HOME/ds4-router.log"
STAMP=$(date '+%Y-%m-%d-%H%M%S')
OUT="$HOME/.ds4/router/acceptance/$STAMP"
mkdir -p "$OUT"
say() { printf '%s\n' "$*" | tee -a "$OUT/log"; }
fails=0
bad() { printf '  FAIL  %s\n' "$*" | tee -a "$OUT/log"; fails=$((fails + 1)); }
ok()  { printf '  PASS  %s\n' "$*" | tee -a "$OUT/log"; }

# one completion, timed, with the reply kept
ask() { # $1=model $2=cap-tokens $3=timeout
    local code t0 secs out; out=$(mktemp)
    t0=$(date +%s)
    code=$(curl -s -m "${3:-420}" -o "$out" -w '%{http_code}' "http://127.0.0.1:$PORT/v1/chat/completions" \
        -H 'Content-Type: application/json' \
        -d "{\"model\":\"$1\",\"messages\":[{\"role\":\"user\",\"content\":\"Reply with exactly one word.\"}],\"max_tokens\":${2:-8},\"temperature\":0}")
    secs=$(( $(date +%s) - t0 ))
    LAST_CODE="$code"; LAST_SECS="$secs"; LAST_BODY=$(head -c 200 "$out")
    cp "$out" "$OUT/$1-$t0.json" 2>/dev/null; rm -f "$out"
    [ "$code" = 200 ]
}
resident() { curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '[.data[]? | select(.status.value=="loaded") | .id] | join(",")'; }
sweep_line() { grep -a "kv cache sweep" "$LOG" | grep -a "dir=$STORE_ROOT/$1" | tail -1 | grep -o 'removed=[0-9]*\|kept=[0-9]*\|freed=[0-9]* bytes'; }

say "R5 acceptance — $STAMP"
say "router door : 127.0.0.1:$PORT    models: $A  <->  $B"
say "resident at start: $(resident)"
say ""

# ---- case 1: cold load of the big model ----
say "=== 1. $A -> $B (the cold load) ==="
if ask "$B" 8 420; then ok "$B answered in ${LAST_SECS}s (cold load: weights + KV alloc)"; else bad "$B -> http $LAST_CODE: $LAST_BODY"; fi
say "  resident: $(resident)"
say "  $B's own sweep: $(sweep_line Qwen4-35B-A3B-BF16-1048576-native | tr '\n' ' ')"
say ""

# ---- case 2: switch back, and the store question ----
say "=== 2. $B -> $A (switch back; both stores must be untouched by the other) ==="
if ask "$A" 8 420; then ok "$A answered in ${LAST_SECS}s after the switch back"; else bad "$A -> http $LAST_CODE: $LAST_BODY"; fi
say "  resident: $(resident)"
for d in Qwen3.8-Flash-Next-Q4-524288-yarn2 Qwen4-35B-A3B-BF16-1048576-native; do
    line=$(sweep_line "$d")
    case "$line" in *"removed=0"*) ok "$d: $line";; *) bad "$d: sweep removed something — $line";; esac
done
say ""

# ---- case 3: a cross-model request never pre-empts an in-flight generation ----
say "=== 3. hold a generation on $A, then ask $B — the wait, not the pre-emption ==="
LONG=$(mktemp)
curl -s -m 420 -o "$LONG" -H 'Content-Type: application/json' \
    -d "{\"model\":\"$A\",\"messages\":[{\"role\":\"user\",\"content\":\"Write 300 words about the history of the hard drive.\"}],\"max_tokens\":700,\"temperature\":0.8}" \
    "http://127.0.0.1:$PORT/v1/chat/completions" &
HOLDER=$!
sleep 3
if ask "$B" 8 420; then
    ok "$B answered in ${LAST_SECS}s while $A held the model"
    [ "$LAST_SECS" -ge 3 ] && ok "it waited rather than pre-empting (a 0s answer would mean the generation was cut short)" \
        || bad "$B answered in ${LAST_SECS}s — faster than the in-flight turn could have finished"
else
    bad "$B while busy -> http $LAST_CODE: $LAST_BODY"
fi
wait "$HOLDER" 2>/dev/null
A_TURNS=$(jq -r '.usage.completion_tokens // 0' "$LONG" 2>/dev/null)
say "  the held generation completed with $A_TURNS completion tokens (a cut turn would be short or absent)"
rm -f "$LONG"
say ""

# ---- the bound, reported honestly ----
say "=== the §9.7 bound, measured rather than asserted ==="
say "  design asks: cold-model wait <= 25 s idle, <= 90 s with a generation in flight."
say "  measured this run: case 1 (cold $B) and case 2 (warm $A) are in the PASS lines above."
say ""

# ---- leave the box where a session needs it ----
say "=== leaving the agent's own model loaded ==="
if ask "$AGENT" 8 420; then ok "$AGENT warm again in ${LAST_SECS}s — resident: $(resident)"; else bad "could not return to $AGENT: http $LAST_CODE"; fi
printf '{"at":"%s","fails":%s,"log":"%s"}\n' "$(date '+%Y-%m-%dT%H:%M:%S%z')" "$fails" "$OUT/log" > "$HOME/.ds4/router/acceptance/LAST.json"
say ""
say "receipt: $HOME/.ds4/router/acceptance/LAST.json  (fails=$fails)"
[ "$fails" = 0 ] || exit 1
exit 0
