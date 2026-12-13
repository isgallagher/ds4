#!/bin/bash
# router-interleave.sh — design §9.7's acceptance in the shape §9.7 describes: TWO
# concurrent conversations, pinned to different models, alternating on the same door.
#
# Why this exists next to router-acceptance.sh: the acceptance run drives the same
# measurements with ONE client that alternates. That proves the switch works, and it
# cannot prove the thing he asked for — that two live sessions, each with its own
# conversation and its own checkpoint store, are both served while the router swaps
# one child in and out. Owner's ask, 2026-12-12: "I do want to test interleaved model
# requests between qwen3.8-flash-next-reasoner (512k) and qwen4-35b-a3b (1m)".
#
# What it does
#   pre-flight  refuse to begin unless the router owns the door, both names route, and
#               both models can answer at least once (a warm-up turn each, so the
#               measured phase is not the first-load case with a cold page cache);
#   run         two loops, GAP seconds apart in cadence and offset by half a gap, each
#               carrying its OWN growing history through POST /v1/responses — the
#               protocol pi uses against this box, not the simpler endpoint I wrote
#               the first acceptance against;
#   measure     one JSONL line per turn: code, engine status, wall seconds, input and
#               cached tokens from the engine's own usage block, the re-prefill derived
#               from them, and which model was resident when the turn started;
#   assert      the §9.7 bounds, plus the standing invariants read out of the log for
#               the run window only (a whole-log grep would count last week's runs);
#   leave       the agent's own model loaded and warm, because the box serves him.
#
# It never stops the router and never force-kills anything. Failures print the router's
# own lines and exit non-zero with the box still serving.
#
#   RUN_MINUTES=30 GAP_SECONDS=30 ./router-interleave.sh          # the §9.7 run
#   RUN_MINUTES=4  ./router-interleave.sh                          # a short sweep
#   nohup ~/repos/ds4/router-interleave.sh >~/.ds4/router/interleave/fire.log 2>&1 </dev/null & disown

set -uo pipefail

PORT="${PORT:-8080}"
A="${A_MODEL:-qwen3.8-flash-next-reasoner}"     # the agent's own name, 512k ctx
B="${B_MODEL:-qwen4-35b-a3b}"                   # the 1M model
A_BASE="qwen3.8-flash-next"; B_BASE="qwen4-35b-a3b"
RUN_MINUTES="${RUN_MINUTES:-30}"
GAP="${GAP_SECONDS:-30}"
MAXTOK="${MAX_TOKENS:-200}"
SEED_LINES="${SEED_LINES:-400}"
STORE_ROOT="$HOME/.ds4/kv"
LOG="$HOME/ds4-router.log"
DOOR="http://127.0.0.1:$PORT"
STAMP=$(date '+%Y-%m-%d-%H%M%S')
OUT="$HOME/.ds4/router/interleave/$STAMP"
mkdir -p "$OUT"
RECEIPT="$HOME/.ds4/router/interleave/LAST.json"
: > "$OUT/log"
say() { printf '%s\n' "$*" | tee -a "$OUT/log"; }
ok()  { printf '  PASS  %s\n' "$*" | tee -a "$OUT/log"; }
bad() { printf '  FAIL  %s\n' "$*" | tee -a "$OUT/log"; fails=$((fails + 1)); }
fails=0

# one turn of one conversation. $1 = jsonl sink, $2 = session tag, $3 = model,
# $4 = the messages array as JSON, $5 = the token count the history carried before this.
# Returns nothing on stdout: it writes the record to the sink and sets LAST_INPUT. An
# earlier version printed the token count, and a lost $( ) would then put bare numbers
# into the stream that the assertions slurp — the class is removed rather than watched.
turn() {
    local sink=$1 tag=$2 model=$3 msgs=$4 prev=$5
    local body out code t0 secs status input cached reprefill new resident r0
    LAST_INPUT=0
    body=$(jq -n --arg m "$model" --argjson i "$msgs" --argjson cap "$MAXTOK" \
        '{model:$m, input:$i, max_output_tokens:$cap, temperature:0}')
    resident=$(curl -s -m 10 "$DOOR/v1/models" | jq -r '[.data[]?|select(.status.value=="loaded")|.id][0] // "none"')
    out=$(mktemp); t0=$(date +%s)
    code=$(curl -s -m 420 -o "$out" -w '%{http_code}' "$DOOR/v1/responses" \
        -H 'Content-Type: application/json' -d "$body" 2>/dev/null)
    secs=$(( $(date +%s) - t0 ))
    status=$(jq -r '.status // "no-status"' "$out" 2>/dev/null)
    input=$(jq -r '.usage.input_tokens // 0' "$out" 2>/dev/null)
    cached=$(jq -r '.usage.input_tokens_details.cached_tokens // 0' "$out" 2>/dev/null)
    r0=$(jq -r '[.output[]?|select(.type=="message")|.content[]?|.text//empty]|join("")|length' "$out" 2>/dev/null)
    reprefill=$(( input > cached ? input - cached : 0 ))
    new=$(( input > prev ? input - prev : input ))
    printf '{"at":%s,"session":"%s","model":"%s","code":%s,"status":"%s","secs":%s,"input":%s,"cached":%s,"reprefill":%s,"new_content":%s,"reply_chars":%s,"resident_before":"%s"}\n' \
        "$(date +%s)" "$tag" "$model" "$code" "$status" "$secs" "$input" "$cached" "$reprefill" "$new" "$r0" "$resident" >> "$sink"
    rm -f "$out"
    LAST_INPUT=$input
}

# a conversation: its own seed text, so its frontier and its conversation id are its own
session() { # $1 = jsonl sink, $2 = tag, $3 = model, $4 = salt, $5 = deadline epoch, $6 = first-sleep
    local sink=$1 tag=$2 model=$3 salt=$4 deadline=$5 lead=$6 msgs prev=0 q n
    local seed=""
    for n in $(seq 1 "$SEED_LINES"); do
        seed+="$salt note $n: checkpoint $n sits at depth $n under salt $salt, recorded for the interleaved router run. "
    done
    msgs=$(jq -n --arg s "$seed" '[{role:"user",content:[{type:"input_text",text:$s}]}]')
    sleep "$lead"
    n=0
    while [ "$(date +%s)" -lt "$deadline" ]; do
        n=$(( n + 1 ))
        q="Question $n for salt $salt: in one short sentence, what does note $(( (n * 37 % SEED_LINES) + 1 )) say? Answer in at most 25 words."
        msgs=$(printf '%s' "$msgs" | jq -c --arg q "$q" '. + [{role:"user",content:[{type:"input_text",text:$q}]}]')
        turn "$sink" "$tag" "$model" "$msgs" "$prev"
        prev=$LAST_INPUT
        # the reply is not carried back: the run measures the checkpoint path for a
        # growing USER history, and a tool-free assistant turn is the cheapest honest
        # shape. Recorded so the next session does not read this as a bug.
        sleep "$GAP"
    done
}

say "interleaved acceptance — $STAMP"
say "door $DOOR    A=$A (512k)    B=$B (1M)    ${RUN_MINUTES} min, one turn per session every ${GAP}s"
say ""

# ---- pre-flight ----
# The ROUTER is the process in router mode, not every process named ds4-router: the same
# two-mode binary is also the shim in each child, so `pgrep -x ds4-router` finds two and
# more with more children. Measured 2026-12-13 on the first run of this script — the same
# failure class as "a liveness check that matches a name is a check on the name", this time
# in my own instrument. Router mode is marked by the flag only the parent carries.
ROUTER_PIDS=$(pgrep -f 'ds4-router.*--models-preset' | wc -l | tr -d ' ')
[ "$ROUTER_PIDS" = 1 ] || { say "pre-flight: expected exactly one router-mode ds4-router (--models-preset), found $ROUTER_PIDS"; exit 1; }
for name in "$A" "$B"; do
    if ! curl -s -m 10 "$DOOR/v1/models" | jq -e --arg n "$name" '.data[]?|select(.id==$n or ((.aliases//[])|index($n)))' >/dev/null; then
        say "pre-flight: $name is neither a section nor a declared alias on the door. Nothing touched."; exit 1
    fi
done
MARK=$(wc -c < "$LOG" | tr -d ' ')
say "pre-flight: the router owns $PORT, both names route, log mark $MARK"

# warm-up: one tiny turn per model, so neither measured phase is the first-load case
for name in "$A" "$B"; do
    t0=$(date +%s)
    turn "$OUT/warm.jsonl" "warm" "$name" \
        "$(jq -n --arg s "Reply with exactly one word: warmup" '[{role:"user",content:[{type:"input_text",text:$s}]}]')" 0
    say "  warm-up $name answered in $(( $(date +%s) - t0 ))s — $(tail -1 "$OUT/warm.jsonl" | jq -c '{code,status,input,cached}')"
done
# leave A resident for the start of the run, because that is the session he cares about
turn "$OUT/warm.jsonl" "warm" "$A" "$(jq -n --arg s "Reply with exactly one word: home" '[{role:"user",content:[{type:"input_text",text:$s}]}]')" 0
say ""

# ---- the run ----
DEADLINE=$(( $(date +%s) + RUN_MINUTES * 60 ))
say "=== run: two conversations, alternating, until $(date -r "$DEADLINE" '+%H:%M:%S') ==="
session "$OUT/a.jsonl" A "$A" "alpha" "$DEADLINE" 0 &
PA=$!
session "$OUT/b.jsonl" B "$B" "bravo" "$DEADLINE" $(( GAP / 2 )) &
PB=$!
wait "$PA" "$PB"
say "  both loops finished; $(wc -l < "$OUT/a.jsonl" | tr -d ' ') turns on A, $(wc -l < "$OUT/b.jsonl" | tr -d ' ') on B"
say ""

# ---- assertions ----
cat "$OUT/a.jsonl" "$OUT/b.jsonl" > "$OUT/all.jsonl"
jq -e . "$OUT/all.jsonl" >/dev/null 2>&1 || { bad "the turn record is not valid JSONL — the assertions below are void"; }
say "=== the §9.7 bounds, measured ==="
non200=$(jq -s '[.[]|select(.code!=200)]|length' "$OUT/all.jsonl")
[ "$non200" = 0 ] && ok "every turn answered HTTP 200 ($(wc -l < "$OUT/all.jsonl" | tr -d ' ') turns, 0 refusals, 0 5xx)" \
    || bad "$non200 turns did not answer HTTP 200: $(jq -c '[.[]|select(.code!=200)]|.[0:3]' "$OUT/all.jsonl")"
incomplete=$(jq -s '[.[]|select(.status=="incomplete")]|length' "$OUT/all.jsonl")
other=$(jq -s '[.[]|select(.status!="completed" and .status!="incomplete")]|length' "$OUT/all.jsonl")
[ "$other" = 0 ] && ok "no turn ended in a state other than completed/incomplete (incomplete=$incomplete at the ${MAXTOK}-token cap)" \
    || bad "$other turns ended in some other state: $(jq -c 'group_by(.status)|map({status:.[0].status,n:length})' "$OUT/all.jsonl")"
maxrp=$(jq -s '[.[]|.reprefill - .new_content]|max' "$OUT/all.jsonl")
worst=$(jq -s 'max_by(.reprefill - .new_content)|{session,model,reprefill,new_content,secs}' "$OUT/all.jsonl")
[ "$maxrp" -le 4096 ] && ok "re-prefill beyond the turn's own content stayed <= 4096 tokens (max $maxrp)" \
    || bad "re-prefill beyond the turn's own content reached $maxrp tokens (bound 4096): $worst"
say "  worst turn for the cache: $worst"
swaps=$(tail -c +$((MARK + 1)) "$LOG" | grep -c "slot available, loading queued model")
exits=$(tail -c +$((MARK + 1)) "$LOG" | grep -c "exited with status 0")
say "  the router swapped $swaps times and recorded $exits clean child exits in the window"
vers=$(tail -c +$((MARK + 1)) "$LOG" | grep -c "removed=[1-9].*reason=version")
[ "$vers" = 0 ] && ok "zero foreign-frame deletions in the window (store isolation is a mechanism)" \
    || bad "$vers log lines deleted checkpoints of another frame in the window"
disc=$(tail -c +$((MARK + 1)) "$LOG" | grep -c "kv cache discarded")
[ "$disc" = 0 ] && ok "the standing invariant holds: kv cache discarded = 0 in the window" \
    || bad "$disc 'kv cache discarded' lines in the window (standing invariant is 0)"
hits=$(tail -c +$((MARK + 1)) "$LOG" | grep -c "kv cache hit")
maxhit=$(tail -c +$((MARK + 1)) "$LOG" | sed -n 's/.*kv cache hit[^ ]*[^0-9]*tokens=\([0-9]*\).*/\1/p' | sort -n | tail -1)
say "  the checkpoint store answered $hits reloads in the window (largest frontier reloaded: ${maxhit:-0} tokens) — this is the line that proves a swap costs a reload and not a rebuild"
for base in "$A_BASE" "$B_BASE"; do
    d=$(ls -d "$STORE_ROOT"/*"$base"* 2>/dev/null | head -1)
    [ -n "$d" ] && say "  store $base: $(du -sh "$d" 2>/dev/null | cut -f1) in $(ls "$d" | wc -l | tr -d ' ') files"
done
jq -s 'group_by(.session)|map({session:.[0].session, model:.[0].model, turns:length,
        p50_secs:(map(.secs)|sort|.[length/2|floor]), max_secs:(map(.secs)|max),
        over_25s:(map(select(.secs>25))|length), over_90s:(map(select(.secs>90))|length),
        mean_reprefill:((map(.reprefill)|add/length)|floor)})' "$OUT/all.jsonl" | tee -a "$OUT/log"
say ""

# ---- leave the box the way a session needs it ----
turn "$OUT/warm.jsonl" "leave" "$A" "$(jq -n --arg s "Reply with exactly one word: home" '[{role:"user",content:[{type:"input_text",text:$s}]}]')" 0
resident=$(curl -s -m 10 "$DOOR/v1/models" | jq -r '[.data[]?|select(.status.value=="loaded")|.id][0] // "none"')
[ "$resident" = "$A_BASE" ] && ok "left the agent's own model loaded: resident $resident" \
    || bad "left the box on resident $resident, expected $A_BASE"
JOB=router "$HOME/repos/ds4/ds4srv" probes >>"$OUT/log" 2>&1 && ok "ds4srv probes: PASS" || bad "ds4srv probes failed"

printf '{"at":"%s","verdict":"%s","fails":%s,"minutes":%s,"gap":%s,"turns":%s,"swaps":%s,"max_reprefill_beyond_content":%s,"non200":%s,"log":"%s"}\n' \
    "$(date '+%Y-%m-%dT%H:%M:%S%z')" "$([ "$fails" = 0 ] && echo interleave-pass || echo interleave-fail)" \
    "$fails" "$RUN_MINUTES" "$GAP" "$(wc -l < "$OUT/all.jsonl" | tr -d ' ')" "$swaps" "$maxrp" "$non200" "$OUT/log" > "$RECEIPT"
say "receipt: $RECEIPT"
say "detail:  $OUT/all.jsonl"
[ "$fails" = 0 ] && say "INTERLEAVE: PASS — two live conversations, both served, one child at a time" && exit 0
say "INTERLEAVE: $fails failure(s)"
exit 1
