#!/bin/bash
# router-checkpoint-swap.sh — the focused repro behind gap G18: does a Responses
# conversation come back from its frontier after the router swaps its child away and
# back, when the client replays assistant turns the way pi does?
#
# Why a new script instead of reading the 30-minute run: that run's conversations were
# USER-ONLY (the loop never carried the assistant reply back), so they are not the shape
# a real session has. The owner's field report — "qwen4-35b-a3b reprocesses the prompt
# for each new turn, so checkpoints aren't working" — came from a real session, and the
# log for it (child 63340, 10:24-10:41) shows per-turn prefills of only the new content
# while the child lived, and a shutdown checkpoint written under
# `key=responses-visible-reasoning` at 39,764 tokens. The reload line on a fresh child
# reads `key=token-text`. So the question is exactly this: **which key does the next
# child search, and what is the deepest entry it will accept?**
#
# What it does, in the order that isolates one variable:
#   1  one conversation on the model under test, 3 turns, each replaying the whole
#      transcript INCLUDING the assistant reply (pi's shape), ~SEED tokens of seed text;
#      for a reasoning model the replay carries the reasoning item before the message
#      item, as pi does (the reasoning summary from the response, `reasoning:
#      {effort, summary:"auto"}` on the request) — without it the stored text holds
#      the sampled thinking and the prompt omits it, so the fork guard rejects the
#      frontier at the thinking start (measured 2026-12-19 17:47:18: loaded=8012
#      common=7817 text=7817);
#   2  swap the door to the other model and back — the child is SIGTERMs, writes its
#      shutdown checkpoint, and a new child starts on the next request;
#   3  turn 4 on the same conversation: read the prefill span and the hit line.
# Pass: the new child's `kv cache hit` reaches within a few hundred tokens of the depth
# the old child stored, and turn 4 prefills only its own new content.
# Fail: the hit is shallow (4,096 / 6,144 = the cold-path depth) and turn 4 re-prefills
# everything since. That is the defect, with the two keys named in the log lines.
#
#   ./router-checkpoint-swap.sh                      # qwen4 under test
#   TEST_MODEL=qwen3.8-flash-next ./router-checkpoint-swap.sh   # the control

set -uo pipefail
PORT="${PORT:-8080}"
DOOR="http://127.0.0.1:$PORT"
TEST="${TEST_MODEL:-qwen4-35b-a3b}"
OTHER="${OTHER_MODEL:-qwen3.8-flash-next}"
SEED_LINES="${SEED_LINES:-120}"
LOG="$HOME/ds4-router.log"
STAMP=$(date '+%Y-%m-%d-%H%M%S')
OUT="$HOME/.ds4/router/swaptest/$STAMP"; mkdir -p "$OUT"
: > "$OUT/log"
say() { printf '%s\n' "$*" | tee -a "$OUT/log"; }
fails=0
ok()  { printf '  PASS  %s\n' "$*" | tee -a "$OUT/log"; }
bad() { printf '  FAIL  %s\n' "$*" | tee -a "$OUT/log"; fails=$((fails + 1)); }

# which child port is serving the model under test right now
child_port() { curl -s -m 10 "$DOOR/v1/models" | jq -r --arg n "$TEST" '
    [.data[]? | select(.id==$n and .status.value=="loaded") |
     . as $m | ($m.status.args | index("--port")) | $m.status.args[.+1]][0] // empty'; }

transcript="[]"   # an empty string is not valid JSON for --argjson; the first turn builds the array
LAST_TURN=""
# $1 = the new user text; keeps the assistant reply in the transcript, like pi.
# Sets LAST_TURN and grows `transcript`. It must NOT be called inside $( ): command
# substitution runs in a subshell, and the accumulated transcript is the whole point of
# the conversation. Measured on the first run of this script: every turn arrived as
# 34-37 tokens because the growth was lost.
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
    seed+="swap note $n: checkpoint $n sits at depth $n and is quoted only in this repro. "
done
say "checkpoint-swap repro — $STAMP"
say "model under test $TEST    other model $OTHER    seed ~$(printf '%s' "$seed" | wc -w | tr -d ' ') words"
say ""

MARK=$(wc -c < "$LOG" | tr -d ' ')
say "=== 1. three turns on one child (the live tier is expected here) ==="
ask "Read this material, then answer. $seed Question 1: what does note 3 say?"; say "  turn 1: $LAST_TURN"
ask "Question 2: what does note $((SEED_LINES - 5)) say?"; say "  turn 2: $LAST_TURN"
ask "Question 3: what does note $((SEED_LINES / 2)) say?"; say "  turn 3: $LAST_TURN"
P1=$(child_port); say "  child port for $TEST: ${P1:-none}"
say ""

say "=== 2. swap the door away and back (the child is SIGTERMs and writes its shutdown checkpoint) ==="
curl -s -m 600 -o /dev/null "$DOOR/v1/chat/completions" -H 'Content-Type: application/json' \
    -d "{\"model\":\"$OTHER\",\"messages\":[{\"role\":\"user\",\"content\":\"one word\"}],\"max_tokens\":8}"
say "  $OTHER is resident now; $TEST's child was asked to exit"
curl -s -m 600 -o /dev/null "$DOOR/v1/chat/completions" -H 'Content-Type: application/json' \
    -d "{\"model\":\"$TEST\",\"messages\":[{\"role\":\"user\",\"content\":\"one word\"}],\"max_tokens\":8}"
P2=$(child_port)
say "  new child port for $TEST: ${P2:-none}  (was ${P1:-none})"
[ -n "$P2" ] && [ "$P2" != "$P1" ] && ok "a different child serves $TEST, so turn 4 reads the disk, not the live tier" \
    || bad "no new child for $TEST (${P1:-none} -> ${P2:-none}); the swap did not happen and the result is void"
say ""

say "=== 3. turn 4 on the same conversation, on the new child ==="
ask "Question 4: what does note 7 say?"; say "  turn 4: $LAST_TURN"
sleep 2
WINDOW=$(tail -c +$((MARK + 1)) "$LOG")
say ""
say "=== the engine's own lines for the two children ==="
printf '%s\n' "$WINDOW" | grep -E "kv cache (hit|stored)|persisting resident|prompt start|prompt done" \
    | { [ -n "$P1" ] && grep -E "\[$P1\]|\[$P2\]" ; } | sed -E 's/INFO ds4-server: //' | tee -a "$OUT/log" | cut -c1-190
say ""
stored=$(printf '%s\n' "$WINDOW" | grep -E "\[${P1:-none}\]" | grep "kv cache stored" | grep -oE "tokens=[0-9]+" | tail -1 | cut -d= -f2)
hit=$(printf '%s\n' "$WINDOW" | grep -E "\[${P2:-none}\]" | grep "kv cache hit" | grep -oE "tokens=[0-9]+" | tail -1 | cut -d= -f2)
hitkey=$(printf '%s\n' "$WINDOW" | grep -E "\[${P2:-none}\]" | grep "kv cache hit" | grep -oE "key=[a-z-]+" | tail -1)
say "  the old child stored to: ${stored:-0} tokens   the new child reloaded: ${hit:-0} tokens ($hitkey)"
if [ -n "${stored:-}" ] && [ -n "${hit:-}" ] && [ "$hit" -ge $(( stored - 1500 )) ]; then
    ok "the frontier came back from the disk: reload $hit of stored $stored (within 1,500 tokens)"
else
    bad "reload $hit of stored ${stored:-0}: the conversation re-prefills everything between the cold-path depth and the frontier"
fi
say ""
say "detail: $OUT/log"
[ "$fails" = 0 ] && say "SWAPTEST: PASS — a swapped child resumes from its frontier" && exit 0
say "SWAPTEST: $fails failure(s)"
exit 1
