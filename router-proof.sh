#!/bin/bash
# router-proof.sh — the real thing, on the box, against real weights and real
# checkpoints. The stub run (router-stub-run.sh) already proved the machinery; this
# proves the two things only a real engine can answer:
#
#   A. does a request for a DECLARED BUT UNLOADED model get queued, loaded, and served
#      — resuming from that model's own KV checkpoint store?
#   D. does the NAME the agent itself sends (qwen3.8-flash-next-reasoner, a ds4 variant
#      suffix) route to the instance already resident? This phase is the 2026-12-12
#      lesson: A/B/C all passed and the owner's session still died on a 400, because the
#      router validates the model name against the INI and the variant was not declared.
#   B. does the box SWITCH to a second model for a later request, with the first model
#      fully released before the second maps its weights?
#   C. does switching BACK find the first model's store intact (a `kv cache hit`, not a
#      rebuild)?
#
# A, B and C together are the requirement: "load the appropriate model and checkpoint
# files to fulfil the inference request then switch model as needed".
#
# ---------------------------------------------------------------------------
# THE ONE RULE THIS SCRIPT IS BUILT AROUND
# The box under test serves the agent that runs the test. So EVERY path ends with
# JOB=512k loaded, prod serving, probes green — including the failure paths. The restore
# is on an EXIT trap, not at the end of the happy path, so it runs on a failed start, a
# refused request, a timeout, a Ctrl-C, and a `set -e`-style abort. It never force-kills:
# SIGKILL loses the shutdown checkpoint the whole store exists to keep.
# Owner's ruling, 2026-12-12: "make sure you structure the testing such that the prod
# version comes back up so you are able to continue."
#
# Order of the phases is deliberate: A uses the model this box already runs (known
# memory plan, warm store), so if the run dies we learn that from phase A and not from
# a swap. B is the memory-risky one and it comes second, with the restore already proven.
#
# Run it detached — it stops the server that serves you:
#   mkdir -p ~/.ds4/router/proof
#   nohup ~/repos/ds4/router-proof.sh >~/.ds4/router/proof/fire.log 2>&1 </dev/null & disown

set -uo pipefail

REPO="$HOME/repos/ds4"
SRV="$REPO/ds4srv"
STATE="$HOME/.ds4/router"
PROOF_DIR="$STATE/proof"
STAMP=$(date '+%Y-%m-%d-%H%M%S')
LOG="$PROOF_DIR/$STAMP.log"
RECEIPT="$PROOF_DIR/LAST.json"
PORT="${PORT:-8080}"
LOAD_WAIT="${LOAD_WAIT:-420}"      # a real cold load: streamed weights + frontier reload
FROM_JOB="512k"                    # what serves the agent; the restore always returns here
A_MODEL="qwen3.8-flash-next"       # declared, warm store, known to fit
D_MODEL="qwen3.8-flash-next-reasoner"  # the NAME the agent actually sends (pi.nix id)
B_MODEL="qwen4-35b-a3b"            # the swap; 1048576 ctx, streamed experts

mkdir -p "$PROOF_DIR"
: > "$LOG"
say() { printf '%s\n' "$*" | tee -a "$LOG"; }

A_RES="not-run"; B_RES="not-run"; C_RES="not-run"; D_RES="not-run"
A_LOAD=""; SWITCH_SECS=""; RESTORED=0; VERDICT="incomplete"

# ---------------------------------------------------------------------------
restore_prod() {
    trap - EXIT
    say ""
    say "=== RESTORE: returning the box to JOB=$FROM_JOB (prod) ==="

    # 1. take the router out. Its children see EOF on the stdin channel and the shim
    #    SIGTERMs its own ds4 child — the path that writes the shutdown checkpoint.
    JOB=router "$SRV" stop >>"$LOG" 2>&1 || say "  note: router stop returned non-zero; continuing"

    # 2. wait for every router and child to leave. Never force-kill.
    local waited=0
    while [ -n "$(pgrep -x ds4-router)$(pgrep -x ds4-server)" ] && [ "$waited" -lt 300 ]; do
        sleep 3; waited=$((waited + 3))
    done
    if [ -n "$(pgrep -x ds4-router)$(pgrep -x ds4-server)" ]; then
        say "  WARNING: still up after ${waited}s: routers=$(pgrep -x ds4-router | tr '\n' ' ') servers=$(pgrep -x ds4-server | tr '\n' ' ')"
        say "  NOT force-killing — they are draining. Prod cannot bind $PORT until they leave."
    else
        say "  box free after ${waited}s"
    fi

    # 3. bring prod back and PROVE it. The byte marker is taken BEFORE the start: the
    #    wait greps forward from it, and an offset read after the job is already writing
    #    can land past the listening line and time out on a server that came up fine.
    local m out
    m=$( [ -f "$HOME/ds4-$FROM_JOB.log" ] && wc -c < "$HOME/ds4-$FROM_JOB.log" | tr -d ' ' || echo 0 )
    JOB="$FROM_JOB" "$SRV" start >>"$LOG" 2>&1
    out=$(JOB="$FROM_JOB" "$SRV" wait-and-probe "$m" 2>&1)
    printf '%s\n' "$out" >> "$LOG"
    if printf '%s\n' "$out" | grep -q 'probes: PASS'; then
        RESTORED=1
        say "  prod is serving: pid $(pgrep -x ds4-server | head -1), probes PASS"
        # the store question, answered on the way out: did the warm 240 GiB survive the
        # whole detour? A sweep with removed=0 and a later `kv cache hit` is the proof.
        say "  prod store line: $(grep -a 'kv cache sweep' "$HOME/ds4-$FROM_JOB.log" | tail -1 | grep -o 'dir=[^ ]*\|removed=[0-9]*\|kept=[0-9]*' | tr '\n' ' ')"
    else
        say "  *** PROD IS NOT VERIFIED *** last lines of $HOME/ds4-$FROM_JOB.log:"
        tail -10 "$HOME/ds4-$FROM_JOB.log" 2>/dev/null | tee -a "$LOG"
        say "  Next commands, in order:"
        say "    JOB=$FROM_JOB ./ds4srv status ; JOB=$FROM_JOB ./ds4srv logs 60"
        say "    JOB=$FROM_JOB ./ds4srv revert      # if the binary is the problem"
    fi

    write_receipt
    say "  verdict=$VERDICT A=$A_RES B=$B_RES C=$C_RES D_alias=$D_RES restored=$RESTORED"
    say "  receipt: $RECEIPT"
    [ "$RESTORED" = 1 ] || exit 1
    exit 0
}
trap restore_prod EXIT

write_receipt() {
    printf '{\n  "at": "%s",\n  "verdict": "%s",\n  "A_queue_load_serve": "%s",\n  "D_alias_variant": "%s",\n  "B_switch": "%s",\n  "C_switch_back_and_store": "%s",\n  "prod_restored": %s,\n  "switch_seconds": "%s",\n  "log": "%s"\n}\n' \
        "$(date '+%Y-%m-%dT%H:%M:%S%z')" "$VERDICT" "$A_RES" "$D_RES" "$B_RES" "$C_RES" "$RESTORED" "$SWITCH_SECS" "$LOG" > "$RECEIPT"
}

# one completion, timed, body kept. Returns 0 only on 200 + text.
probe_completion() { # $1=model $2=max-seconds
    local model="$1" allow="${2:-$LOAD_WAIT}" out code t0 secs txt
    out=$(mktemp); t0=$(date +%s)
    code=$(curl -s -m "$allow" -o "$out" -w '%{http_code}' \
        "http://127.0.0.1:$PORT/v1/chat/completions" -H 'Content-Type: application/json' \
        -d "{\"model\":\"$model\",\"messages\":[{\"role\":\"user\",\"content\":\"Reply with exactly one word.\"}],\"max_tokens\":8,\"temperature\":0}")
    local rc=$?
    secs=$(( $(date +%s) - t0 ))
    txt=$(jq -r '[(.choices[0].message.content // ""), (.choices[0].message.reasoning_content // "")] | map(select(. != "")) | join(" | ")' "$out" 2>/dev/null)
    say "  POST model=$model -> HTTP ${code:-none} in ${secs}s (curl rc $rc)${txt:+ text:\"${txt:0:70}\"}"
    [ -n "$code" ] && [ "$code" != 200 ] && say "    body: $(head -c 240 "$out")"
    cp "$out" "$PROOF_DIR/$STAMP-$model.json" 2>/dev/null
    rm -f "$out"
    LAST_SECS="$secs"
    [ "$code" = 200 ] && [ -n "$txt" ]
}
LAST_SECS=""

# ---------------------------------------------------------------------------
say "router proof — $STAMP"
say "the requirement: a request names a model, the service queues it, loads that model"
say "AND its checkpoints, serves it, and switches when another model is asked for."
say ""

# ---- pre-flight: refuse to begin unless prod is green and the artifacts verify ----
if [ -n "$(pgrep -x ds4-router)" ]; then
    VERDICT="refused-to-start"; say "a ds4-router is already running. Not stacking another."; exit 1
fi
if ! JOB="$FROM_JOB" "$SRV" probes >>"$LOG" 2>&1; then
    VERDICT="refused-to-start"; say "prod is not green before we start. Nothing touched."; exit 1
fi
say "pre-flight: prod green on pid $(pgrep -x ds4-server | head -1)"
[ -x "$REPO/ds4-router" ] || { VERDICT="refused-to-start"; say "no $REPO/ds4-router — run ./build-router.sh"; exit 1; }
codesign -v "$REPO/ds4-router" || { VERDICT="refused-to-start"; say "ds4-router does not verify"; exit 1; }
JOB=router "$SRV" doctor >>"$LOG" 2>&1 | grep -E "model set|ds4 table|binary verifies" | sed 's/^/  /' >>"$LOG"
for f in models.ini models.table; do
    [ -f "$STATE/$f" ] || { VERDICT="refused-to-start"; say "no $STATE/$f — run ./build-router.sh"; exit 1; }
done
# the names must be the ones the INI declares, or the test asks for something the
# router cannot know and the answer means nothing
for n in "$A_MODEL" "$B_MODEL"; do
    grep -q "^\[$n\]" "$STATE/models.ini" || { VERDICT="refused-to-start"; say "[$n] is not in $STATE/models.ini"; exit 1; }
    grep -q "^$n " "$STATE/models.table"  || { VERDICT="refused-to-start"; say "$n has no row in $STATE/models.table"; exit 1; }
done
# the agent's own name must be routable by this INI — section name or declared alias.
# Checking it here turns "the proof killed my session" into "the proof refused to start".
if ! grep -q "^\[$D_MODEL\]" "$STATE/models.ini" && ! grep -q "^alias.*$D_MODEL" "$STATE/models.ini"; then
    VERDICT="refused-to-start"
    say "$D_MODEL (the name the agent sends) is neither a section nor a declared alias in $STATE/models.ini."
    say "D would fail for a config reason. Run ./build-router.sh to render the template, or declare it."
    exit 1
fi
B_GGUF=$(awk -v m="$B_MODEL" 'BEGIN{s=0} $0=="["m"]"{s=1;next} /^\[/{s=0} s && /^model *=/{sub(/^model *= */,"");print}' "$STATE/models.ini" | head -1)
[ -n "$B_GGUF" ] && [ -f "$B_GGUF" ] || { VERDICT="refused-to-start"; say "the swap model's weights are missing ($B_GGUF). B would fail for the wrong reason."; exit 1; }
say "pre-flight: router binary verifies, both models declared, swap weights present ($(stat -f%z "$B_GGUF") bytes)"
say ""

# ---- 1. hand the box to the router ----
say "=== 1. hand the box to JOB=router (nothing loaded yet) ==="
# Every byte marker is read with the [ -f ] guard, never `wc -c < file || echo 0`. The
# redirect fails BEFORE the || runs when the log does not exist yet, and the shell's own
# "No such file or directory" lands in the log while MARK silently becomes 0 — which made
# wait-and-probe scan the whole file, including a previous run's listening line. Cost was
# nothing this time; a stale line in a file that is NOT freshly truncated would be a lie.
MARK_512=$( [ -f "$HOME/ds4-$FROM_JOB.log" ] && wc -c < "$HOME/ds4-$FROM_JOB.log" | tr -d ' ' || echo 0 )
JOB="$FROM_JOB" "$SRV" stop >>"$LOG" 2>&1 || { VERDICT="failed-stop"; say "could not stop prod"; exit 1; }
MARK=$( [ -f "$HOME/ds4-router.log" ] && wc -c < "$HOME/ds4-router.log" | tr -d ' ' || echo 0 )
JOB=router "$SRV" install >>"$LOG" 2>&1 || { VERDICT="failed-install"; say "could not install the router job"; exit 1; }
if ! JOB=router "$SRV" wait-and-probe "$MARK" >>"$LOG" 2>&1; then
    VERDICT="failed-router-start"; say "the router did not come up. Restoring prod."
    tail -20 "$HOME/ds4-router.log" 2>/dev/null | tee -a "$LOG"; exit 1
fi
say "  router up. /v1/models data length: $(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '.data | length')"
say "  (a router with nothing loaded lists 0 loaded models and is HEALTHY — that is the"
say "   steady state REQ-11 starts from: one resident model, loaded on request)"
say ""

# ---- A. the request for a declared, not-yet-loaded model ----
say "=== A. request $A_MODEL — declared, not loaded, warm store ==="
say "  this is the requirement itself. If it queues, this call blocks while the model"
say "  loads (weights + frontier reload), and then answers from the checkpoint store."
if probe_completion "$A_MODEL" "$LOAD_WAIT"; then
    A_RES="pass"; A_LOAD="$LAST_SECS"
    say "  -> A PASS: queued, loaded in ${A_LOAD}s, served."
    grep -a -E "kv cache sweep|listening on http|context buffers" "$HOME/ds4-router.log" | tail -3 | sed 's/^/     /' >> "$LOG"
else
    A_RES="fail"
    say "  -> A FAIL. The shim's child log is the router's log; look for [shim] lines."
    grep -a "\[shim\]" "$HOME/ds4-router.log" | tail -8 | sed 's/^/     /' | tee -a "$LOG"
fi
say ""

# ---- D. the NAME SURFACE, while A's model is still resident ----
# This phase exists because the 2026-12-12 run passed A, B and C and still killed the
# owner's session: his agent asks for `qwen3.8-flash-next-reasoner`, the router validates
# the name against the INI, and the variant was not declared, so every request for the
# agent's own model id answered 400 in milliseconds. A green queue test with a dead agent
# is exactly what "the proof is not done until prod serves AND the name the agent asks for
# answers" was written to catch. A variant must resolve to the SAME instance (one child,
# one store) and the suffix must still reach the engine, because ds4 reads the thinking
# mode off it (ds4_server.c:4653-4654).
say "=== D. request $D_MODEL — the name the agent itself sends ==="
say "  must be served by the instance already resident (no second load), and the child"
say "  must see the suffix in the body because that is what selects thinking mode."
MODEL_LIST=$(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '[.data[].id] | join(",")')
say "  router lists: ${MODEL_LIST:-<empty>} (canonical names only; aliases route, they are not advertised)"
SERVERS_BEFORE=$(pgrep -x ds4-server | wc -l | tr -d ' ')
if probe_completion "$D_MODEL" 60; then
    D_RES="pass"
    SERVERS_AFTER=$(pgrep -x ds4-server | wc -l | tr -d ' ')
    if [ "$SERVERS_BEFORE" = "$SERVERS_AFTER" ]; then
        say "  -> D PASS: the alias resolved to the instance already running (children: $SERVERS_AFTER, unchanged)."
    else
        D_RES="pass-but-spawned"
        say "  -> D WEAK: it answered, but the child count moved $SERVERS_BEFORE -> $SERVERS_AFTER."
        say "     An alias must not be a second model instance; check the INI's alias line."
    fi
    say "  the sweep line of the model that served it (its store must be the same one):"
    grep -a 'kv cache sweep' "$HOME/ds4-router.log" | tail -1 | grep -o 'dir=[^ ]*\|removed=[0-9]*\|kept=[0-9]*' | tr '\n' ' ' | sed 's/^/     /' | tee -a "$LOG"
    say ""
else
    D_RES="fail"
    say "  -> D FAIL: the agent's own model name does not route. The router is NOT usable"
    say "     as the serving path — prod must stay on JOB=$FROM_JOB until it does."
    grep -a -E "not found|\[shim\]" "$HOME/ds4-router.log" | tail -5 | sed 's/^/     /' | tee -a "$LOG"
fi
say ""

# ---- B. the switch ----
say "=== B. request $B_MODEL — the swap. The first model must be released FIRST ==="
say "  safety, from source: make_room() unloads the LRU and WAITS for status UNLOADED"
say "  before the next spawn (server-models-sched.cpp:276-313), so two models are never"
say "  resident together. This is the phase that tests that with real GiB."
MARK_B=$( [ -f "$HOME/ds4-router.log" ] && wc -c < "$HOME/ds4-router.log" | tr -d ' ' || echo 0 )
if probe_completion "$B_MODEL" "$LOAD_WAIT"; then
    B_RES="pass"; SWITCH_SECS="$LAST_SECS"
    say "  -> B PASS: switched to $B_MODEL in ${SWITCH_SECS}s."
else
    B_RES="fail"; say "  -> B FAIL: the swap did not answer."
fi
say "  the switch, as the router narrated it:"
tail -c +"$((MARK_B + 1))" "$HOME/ds4-router.log" 2>/dev/null \
    | grep -aE "queued at position|evicting idle LRU|exited with status|slot available|spawning server instance with name" \
    | tail -8 | sed 's/^/     /' | tee -a "$LOG"
say "  resident now: $(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '[.data[]? | select(.status.value=="loaded") | .id] | join(",")') (loaded, not declared)"
say ""

# ---- C. switch back, and the store question ----
say "=== C. request $A_MODEL again — switch back, and did its checkpoints survive? ==="
MARK_C=$( [ -f "$HOME/ds4-router.log" ] && wc -c < "$HOME/ds4-router.log" | tr -d ' ' || echo 0 )
if probe_completion "$A_MODEL" "$LOAD_WAIT"; then
    C_RES="served"
    say "  -> served after the switch back in ${LAST_SECS}s."
else
    C_RES="fail"; say "  -> the switch back did not answer."
fi
# the store evidence: the sweep must not have deleted the other model's files, and a
# reload (not a rebuild) is what "the right checkpoint files" means.
say "  child store lines, from the router's log:"
tail -c +"$((MARK_C + 1))" "$HOME/ds4-router.log" 2>/dev/null \
    | grep -aE "kv cache sweep|kv cache hit|kv cache stored|context buffers" | tail -4 \
    | sed 's/^/     /' | tee -a "$LOG"
say "  stores on disk now:"
ls -d "$HOME"/.ds4/kv/*/ 2>/dev/null | sed 's/^/     /' | tee -a "$LOG"
VERDICT="done"
say ""
say "=== proof complete; the trap restores prod now ==="
exit 0
