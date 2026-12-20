#!/bin/bash
# router-cancel-proof.sh — the field proof behind gap G40: a client interrupts a
# turn mid-generation, drops that turn from its next request, and the disk tier
# must resume from the previous frontier instead of rebuilding from the cold save.
#
# What it does, in order (about one to two minutes on qwen4):
#   1  one conversation on the model under test: turn 1 completes and stores its
#      near-tail frontier (a seed of ~7,800 tokens, above the 6,144 cold save);
#   2  turn 2 is a streaming request cut by the client after CUT_SECONDS: the
#      server sees the SSE write fail, marks the job cancelled, and logs
#      `generation cancelled mid-turn live=N visible-state=...`;
#   3  turn 3 replays turn 1 only (the interrupted turn is dropped, as the client
#      does) plus a new user message: the disk lookup must find the turn-1
#      frontier and prefill only the tail — not rebuild the conversation.
#
# Pass: the disk hit reaches within 1,500 tokens of the turn-1 frontier and the
# turn-3 prefill is under 4,000 tokens.
# Fail: the hit is the 6,144 cold save (or none) and the turn rebuilds everything.
#
#   ./router-cancel-proof.sh                      # qwen4 under test
#   TEST_MODEL=qwen3.8-flash-next ./router-cancel-proof.sh   # the control

set -uo pipefail
PORT="${PORT:-8080}"
DOOR="http://127.0.0.1:$PORT"
TEST="${TEST_MODEL:-qwen4-35b-a3b}"
SEED_LINES="${SEED_LINES:-300}"
CUT_SECONDS="${CUT_SECONDS:-3}"
LOG="$HOME/ds4-router.log"
STAMP=$(date '+%Y-%m-%d-%H%M%S')
OUT="$HOME/.ds4/router/cancelproof/$STAMP"; mkdir -p "$OUT"
: > "$OUT/log"
say() { printf '%s\n' "$*" | tee -a "$OUT/log"; }
fails=0
ok()  { printf '  PASS  %s\n' "$*" | tee -a "$OUT/log"; }
bad() { printf '  FAIL  %s\n' "$*" | tee -a "$OUT/log"; fails=$((fails + 1)); }

child_port() { curl -s -m 10 "$DOOR/v1/models" | jq -r --arg n "$TEST" '
    [.data[]? | select(.id==$n and .status.value=="loaded") |
     . as $m | ($m.status.args | index("--port")) | $m.status.args[.+1]][0] // empty'; }

transcript="[]"
LAST_TURN=""
# $1 = the new user text; keeps the assistant reply (reasoning item + message
# item) in the transcript, as pi replays a reasoning model.  Sets LAST_TURN.
ask() {
    local q=$1 body out text reasoning rid mid
    body=$(jq -n --arg m "$TEST" --arg q "$q" --argjson t "$transcript" \
        '{model:$m, input:($t + [{role:"user",content:[{type:"input_text",text:$q}]}]),
          max_output_tokens:120, temperature:0,
          reasoning:{effort:"xhigh", summary:"auto"}}')
    out=$(mktemp)
    curl -s -m 600 -o "$out" -w '%{http_code}\n' "$DOOR/v1/responses" \
        -H 'Content-Type: application/json' -d "$body" > "$OUT/code" 2>/dev/null
    text=$(jq -r '[.output[]?|select(.type=="message")|.content[]?|.text//empty]|join("")' "$out" 2>/dev/null)
    reasoning=$(jq -r '[.output[]?|select(.type=="reasoning")|.summary[]?|.text//empty]|join("")' "$out" 2>/dev/null)
    rid=$(jq -r '[.output[]?|select(.type=="reasoning")|.id][0] // empty' "$out" 2>/dev/null)
    mid=$(jq -r '[.output[]?|select(.type=="message")|.id][0] // empty' "$out" 2>/dev/null)
    transcript=$(printf '%s' "$body" | jq -c --arg a "$text" --arg r "$reasoning" --arg rid "$rid" --arg mid "$mid" '
        .input
        + (if ($r|length) > 0 then [{type:"reasoning", id:$rid, status:"completed", summary:[{type:"summary_text", text:$r}]}] else [] end)
        + [{type:"message", id:$mid, role:"assistant", status:"completed", content:[{type:"output_text", text:$a}]}]')
    LAST_TURN=$(jq -r '"\(.status) in=\(.usage.input_tokens) cached=\(.usage.input_tokens_details.cached_tokens) out=\(.usage.output_tokens)"' "$out" 2>/dev/null)
    rm -f "$out"
}

seed=""
for n in $(seq 1 "$SEED_LINES"); do
    seed+="cancel note $n: checkpoint $n sits at depth $n and is quoted only in this repro. "
done
say "cancel proof — $STAMP    model $TEST    seed ~$(printf '%s' "$seed" | wc -w | tr -d ' ') words"
say ""

MARK=$(wc -c < "$LOG" | tr -d ' ')
say "=== 1. turn 1 completes and stores its frontier ==="
ask "Read this material, then answer. $seed Question 1: what does note 3 say?"; say "  turn 1: $LAST_TURN"
P1=$(child_port); say "  child port for $TEST: ${P1:-none}"
say ""

say "=== 2. turn 2 is interrupted mid-generation (streaming request cut after ${CUT_SECONDS}s) ==="
body=$(jq -n --arg m "$TEST" --arg q "Question 2: write a long, careful summary of the material, one paragraph per note group." --argjson t "$transcript" \
    '{model:$m, input:($t + [{role:"user",content:[{type:"input_text",text:$q}]}]),
      max_output_tokens:800, temperature:0, stream:true,
      reasoning:{effort:"xhigh", summary:"auto"}}')
curl -s -m "$CUT_SECONDS" -o /dev/null "$DOOR/v1/responses" \
    -H 'Content-Type: application/json' -d "$body" 2>/dev/null
say "  client cut the stream after ${CUT_SECONDS}s (turn 2 dropped from the next request)"
sleep 2
WINDOW=$(tail -c +$((MARK + 1)) "$LOG")
cancel=$(printf '%s\n' "$WINDOW" | grep -E "generation cancelled mid-turn" | tail -1 | sed -E 's/^.*generation cancelled mid-turn //')
say "  engine cancel line: ${cancel:-none}"
[ -n "$cancel" ] && ok "the interrupted turn reached the cancel path" \
    || bad "no cancel line — the turn finished or the cut did not interrupt it"
say ""

say "=== 3. turn 3 replays turn 1 only (turn 2 dropped) + a new user message ==="
ask "Question 3: what does note 7 say?"; say "  turn 3: $LAST_TURN"
sleep 2
WINDOW=$(tail -c +$((MARK + 1)) "$LOG")
say ""
say "=== the engine's own lines for the two turns ==="
printf '%s\n' "$WINDOW" | grep -E "kv cache (hit|stored)|prompt start|prompt done|generation cancelled|tokenization drift|forks from client" \
    | { [ -n "$P1" ] && grep -E "\[$P1\]" ; } | sed -E 's/INFO ds4-server: //' | tee -a "$OUT/log" | cut -c1-190
say ""
stored=$(printf '%s\n' "$WINDOW" | grep -E "\[${P1:-none}\]" | grep "kv cache stored" | grep "reason=near-tail" | grep -oE "tokens=[0-9]+" | tail -1 | cut -d= -f2)
hit=$(printf '%s\n' "$WINDOW" | grep -E "\[${P1:-none}\]" | grep "kv cache hit" | grep -oE "tokens=[0-9]+" | tail -1 | cut -d= -f2)
span=$(printf '%s\n' "$WINDOW" | grep -E "\[${P1:-none}\]" | grep "prompt done" | tail -1 | grep -oE "new=[0-9]+" | cut -d= -f2)
say "  turn 1 frontier: ${stored:-0} tokens   turn 3 reloaded: ${hit:-0} tokens   turn 3 prefill: ${span:-0} tokens"
if [ -n "${hit:-}" ] && [ "${hit:-0}" -ge $(( ${stored:-0} - 1500 )) ] && [ "${hit:-0}" -gt 6144 ]; then
    ok "the disk tier resumed from the previous frontier: reload $hit of ${stored:-0} stored"
else
    bad "reload ${hit:-0} of ${stored:-0}: the turn fell back to the cold save and rebuilt"
fi
if [ -n "${span:-}" ] && [ "${span:-0}" -lt 4000 ]; then
    ok "turn 3 prefilled only the tail: ${span:-0} tokens"
else
    bad "turn 3 prefilled ${span:-0} tokens: the conversation rebuilt"
fi
say ""
say "detail: $OUT/log"
[ "$fails" = 0 ] && say "CANCELPROOF: PASS — an interrupted turn resumes from the previous frontier" && exit 0
say "CANCELPROOF: $fails failure(s)"
exit 1
