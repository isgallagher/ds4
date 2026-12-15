#!/bin/bash
# router-stub-run.sh — prove the ROUTER MACHINERY with no model loaded anywhere.
#
# Every question about queueing, one-resident-model, the shim's state channel and the
# switch between models can be answered without opening a GGUF: replace each model's
# launcher with a stub that prints the engine's own listening line and serves a tiny
# OpenAI-ish completion. Then the risky part (wired memory, a 300 s load, the box that
# serves this agent) is not in the test, and a failure you see is a machinery failure.
#
# What this proves and what it deliberately does NOT:
#   proves  the INI parses; the router lists exactly the declared models (G15); the INI
#           `alias` key reaches the router's alias table; a request naming an alias resolves
#           to the one instance it belongs to and its body arrives verbatim; a request for
#           an unloaded model is QUEUED and loads it; only one child is resident at a time
#           (make_room waits for UNLOADED); the shim answers the state channel; the router
#           proxies /v1/chat/completions to the right child; an undeclared name is refused
#           at the front door.
#   does not prove anything about real weights, KV checkpoints, residency, or how long a
#           real load takes. Those need the box, and they are router-proof.sh's job.
#
# It binds a port on loopback only, and it never touches ~/.ds4/serve or any launchd job.
#
# TWO MODES:
#   SELFTEST=1 ./router-stub-run.sh   — starts the router, asserts the NAME SURFACE (the
#       ds4 variant suffixes -chat/-reasoner route to one instance and the request body
#       reaches the child verbatim), prints PASS/FAIL per assertion, tears the router
#       down, exits with the failure count. Run this first, always, and run it after any
#       change to router/models.ini.in.
#   SELFTEST=1 NO_ALIAS=1 ./router-stub-run.sh — the same run with the `alias` lines
#       stripped and the expectations inverted: every variant must be REFUSED. That is the
#       control that proves the assertions are not a mirror. Measured 2026-12-12: with the
#       lines stripped the canonical name answers 200 and both variants answer 400
#       "model 'stub-alpha-reasoner' not found" — the owner's exact failure, reproduced on
#       a stub at zero memory cost.
#   (no env)  — starts the router in the foreground on this door and leaves it there for
#       you to drive by hand (the queue/switch walk from 2026-12-12).
set -uo pipefail

REPO="$HOME/repos/ds4"
WORK="${WORK:-$HOME/.ds4/scratch/router-stub}"
PORT="${PORT:-8123}"
BIN="$REPO/ds4-router"

rm -rf "$WORK"; mkdir -p "$WORK/stub" "$WORK/cache" "$WORK/locks"

# ---- the stub launcher ---------------------------------------------------------
# Stands in for start-*.sh. Prints the line the shim waits for, then serves a minimal
# /v1/chat/completions in python so the router's proxy has something to forward to.
cat > "$WORK/stub/serve.sh" <<'STUB'
#!/bin/bash
# $1 = the model name this stub pretends to be
NAME="${DS4_MODEL_NAME:-unknown}"
PORTV="${PORT:-0}"
echo "stub $NAME: pretend-weights mapped, ctx=${CTX:-unset} dir=${KV_DIR:-unset} lock=${DS4_LOCK_FILE:-unset}"
# NOTE: the "listening" line is printed by the python BELOW, after bind(). The shim
# decides the model is ready by scanning for that prefix, and the real engine prints it
# only once the socket is live — a stub that prints it first marks the model ready
# before the port answers, and the router's proxy then hits a closed socket. That is a
# stub artifact, not a machinery finding, and it cost a confusing 500.
MODEL="$NAME" PORT="$PORTV" ALIASES="${STUB_ALIAS:-}" STATUS_FILE="${STUB_STATUS_FILE:-}" exec /usr/bin/python3 -c '
import json, os, time
from http.server import BaseHTTPRequestHandler, HTTPServer
name = os.environ["MODEL"]; port = int(os.environ["PORT"])
aliases = [a.strip() for a in os.environ.get("ALIASES", "").split(",") if a.strip()]
status_file = os.environ.get("STATUS_FILE", "")
class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        # R4: the engine answers GET /status with the connections it is serving, and the
        # idle timer in the shim reads it. The stub serves the same path from a file the
        # test can rewrite at any moment, so the idle arm and the busy arm are the SAME
        # stub with a different number — the only variable is the signal.
        # (No apostrophes in this block: it lives inside a single-quoted python -c string,
        # and one closed that string — the stub then died of IndentationError at spawn and
        # the router reported "failed to load" for a syntax problem in a comment.)
        if self.path.startswith("/status"):
            body = "{\"model\":\"%s\",\"requests_in_flight\":0,\"connections\":0,\"model_busy\":false,\"ctx_size\":0}" % name
            if status_file and os.path.exists(status_file):
                with open(status_file) as fh: body = fh.read().strip() or body
            b = body.encode()
            self.send_response(200); self.send_header("Content-Type","application/json")
            self.send_header("Content-Length",str(len(b))); self.end_headers(); self.wfile.write(b); return
        if self.path.startswith("/v1/models"):
            b = json.dumps({"object":"list","data":[{"id":name,"object":"model",
                "created":0,"owned_by":"ds4-stub","context_length":int(os.environ.get("CTX","0") or 0)}]}).encode()
            self.send_response(200); self.send_header("Content-Type","application/json")
            self.send_header("Content-Length",str(len(b))); self.end_headers(); self.wfile.write(b); return
        self.send_response(404); self.end_headers()
    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = json.loads(self.rfile.read(n) or b"{}")
        asked = body.get("model","")
        # The stub answers for its own name AND for the names declared as its aliases,
        # and it echoes BOTH in the content: `served=` is which instance answered, `asked=`
        # is the model string that arrived in the body. That pair is the assertion — it
        # proves the router resolved an alias to the right child AND passed the body through
        # verbatim, which is what preserves ds4s name-selected thinking mode. A name
        # belonging to the OTHER stub is still a 500, so a mis-route cannot pass silently.
        if asked and asked != name and asked not in aliases:
            b = json.dumps({"error":{"message":"stub %s got %s" % (name, asked),"type":"invalid_request_error"}}).encode()
            self.send_response(500); self.send_header("Content-Length",str(len(b))); self.end_headers(); self.wfile.write(b); return
        time.sleep(float(os.environ.get("STUB_DELAY","0")))
        txt = ("stub-answer from " + name + " asked=" + asked).encode()
        b = json.dumps({"id":"cmpl-stub","object":"chat.completion","created":int(time.time()),
            "model":name,"choices":[{"index":0,"finish_reason":"stop",
            "message":{"role":"assistant","content":txt.decode()}}],
            "usage":{"prompt_tokens":3,"completion_tokens":4,"total_tokens":7}}).encode()
        self.send_response(200); self.send_header("Content-Type","application/json")
        self.send_header("Content-Length",str(len(b))); self.end_headers(); self.wfile.write(b)
srv = HTTPServer(("127.0.0.1", port), H)   # bind() happens here
print("1212 00:00:00 INFO ds4-server: listening on http://127.0.0.1:%d (stub, no engine)" % port, flush=True)
srv.serve_forever()
'
STUB
chmod +x "$WORK/stub/serve.sh"

# ---- the stub config: same shape as the real one, different launchers ----------
# NO_ALIAS=1 strips the `alias` declarations, and SELFTEST then INVERTS its expectations:
# the variants must be refused. That is the control that makes the alias assertions real —
# a test that passes with the feature and without it is a mirror, not a test. Measured
# 2026-12-12: with the lines stripped, the canonical name answers 200 and both variants
# answer 400 "model 'stub-alpha-reasoner' not found", which is the owner's exact failure.
NO_ALIAS="${NO_ALIAS:-0}"
# IDLETEST=1 arms the alpha stub with a 1-minute idle window (the shortest the shim's
# 15-second probe can distinguish cleanly) and leaves beta unarmed, so the table itself is
# the control for "unset means never".
if [ "${IDLETEST:-0}" = 1 ]; then A_IDLE_ENV="IDLE_UNLOAD_MIN=1"; B_IDLE_ENV="IDLE_UNLOAD_MIN=0"; else A_IDLE_ENV=""; B_IDLE_ENV=""; fi
if [ "$NO_ALIAS" = 1 ]; then A_ALIAS_LINE=""; B_ALIAS_LINE=""; A_ALIAS_ENV=""; B_ALIAS_ENV=""; else
A_ALIAS_LINE="alias = stub-alpha-chat, stub-alpha-reasoner"; B_ALIAS_LINE="alias = stub-beta-reasoner"
A_ALIAS_ENV="STUB_ALIAS=stub-alpha-chat,stub-alpha-reasoner"; B_ALIAS_ENV="STUB_ALIAS=stub-beta-reasoner"
fi
cat > "$WORK/models.ini" <<EOF
[*]
load-on-startup = false
stop-timeout = 20

[stub-alpha]
model = $WORK/alpha.gguf
ctx-size = 4096
# the ds4 shape: one instance, several names. -chat and -reasoner are the variants
# ds4 advertises and its parser reads the suffix from, so the router must resolve them.
$A_ALIAS_LINE

[stub-beta]
model = $WORK/beta.gguf
ctx-size = 8192
$B_ALIAS_LINE

# R6: declared, but its weights file is deliberately never created. The shim must refuse to
# spawn a child on a missing model rather than let the engine die on an mmap error.
[stub-gamma]
model = $WORK/gamma.gguf
ctx-size = 4096

# R6, the half gamma does not prove: a file that EXISTS but is SHORT. The shim refuses a
# zero-byte file on its own rule (a truncated download is exactly that), so gamma's refusal
# happens with WEIGHTS_MIN_GB reading 0 — measured 2026-12-15, 'want >= 0' on a missing file.
# delta is the case where the row's floor is the only thing that refuses, which is the case
# the knob needs a test for. Added with the fix that made the row reach the guard at all.
[stub-delta]
model = $WORK/delta.gguf
ctx-size = 4096

# G36: the free-space guard for a LAUNCHER row. Before 2026-12-15 the check lived in
# engine_guards and ran only for rows that name ds4-server; stub-epsilon names a
# script (like qwen3.8 and qwen4 do) and its row declares a budget this volume cannot
# reach, so the shim must refuse before the fork. The weights file exists, so the
# weights gate passes and only the free-space guard can refuse.
[stub-epsilon]
model = $WORK/epsilon.gguf
ctx-size = 4096
EOF
# The stub weight files are 4 bytes of text, not empty: the R6 guard refuses a zero-byte
# model file on purpose (a truncated download is exactly that), so a stub that models
# "weights present" has to put something in the file. The stub launcher never reads it.
printf 'stub' > "$WORK/alpha.gguf"; printf 'stub' > "$WORK/beta.gguf"
printf 'stub' > "$WORK/delta.gguf"   # exists, 4 bytes: only the row's floor can refuse it
printf 'stub' > "$WORK/epsilon.gguf" # exists, 4 bytes: only the row's KV_GB can refuse it
# gamma.gguf is deliberately NOT created — that is the R6 test

cat > "$WORK/models.table" <<EOF
stub-alpha  $WORK/stub/serve.sh  KV_DIR=$WORK/kv-alpha $A_ALIAS_ENV $A_IDLE_ENV STUB_STATUS_FILE=$WORK/status-alpha.json
stub-beta   $WORK/stub/serve.sh  KV_DIR=$WORK/kv-beta $B_ALIAS_ENV $B_IDLE_ENV
stub-gamma  $WORK/stub/serve.sh  KV_DIR=$WORK/kv-gamma WEIGHTS_MIN_GB=1
stub-delta  $WORK/stub/serve.sh  KV_DIR=$WORK/kv-delta WEIGHTS_MIN_GB=2
stub-epsilon $WORK/stub/serve.sh  KV_DIR=$WORK/kv-epsilon KV_GB=999999
EOF
# R4: the idle signal the shim polls. This file is the only variable between the two arms
# of IDLETEST: requests_in_flight=0 must unload the model, =1 must not. `connections` is
# in the payload too because the real engine reports both — the shim reads
# requests_in_flight, since a parked proxy socket keeps connections above 0 forever.
printf '%s' '{"model":"stub-alpha","requests_in_flight":0,"connections":0,"model_busy":false,"ctx_size":4096}' > "$WORK/status-alpha.json"

printf '#!/bin/bash\nexport DS4_MODEL_NAME="%s"\nexec "%s" "%s"\n' \
  "stub-alpha" "$WORK/stub/serve.sh" "stub-alpha" > /dev/null # (documented no-op; the shim sets the env itself)

echo "stub workdir : $WORK"
echo "router       : $BIN"
echo "door         : 127.0.0.1:$PORT"
echo

# The router spawns ITS OWN executable as a child, so child mode reads the same table
# path the router was told to use — that is how the stub launcher gets picked.
router_args=(--host 127.0.0.1 --port "$PORT" --models-preset "$WORK/models.ini" --models-max 1 --offline)
router_env=(LLAMA_CACHE="$WORK/cache" DS4_ROUTER_TABLE="$WORK/models.table")

# ---------------------------------------------------------------------------
# IDLETEST=1 — R4's gate, model-free: the shim unloads a quiet model and the router
# brings it back on the next request. ~3 minutes, because the shortest idle window the
# shim's 15-second probe can measure cleanly is one minute, and both arms need one.
#
#   arm A  the child reports connections=0  → the shim must SIGTERM it and exit 0, and
#          the router must then report the model `unloaded` (G7: exit 0 is not a crash),
#          and the NEXT request must load it again.
#   arm B  the child reports connections=1  → the same shim, the same window, and the
#          model must STILL be loaded. This is the control that proves the unload is
#          driven by the engine's signal and not by a timer expiring: without it, a shim
#          that ignored /status entirely would pass arm A.
#   arm C  IDLE_UNLOAD_MIN=0 on beta        → "unset or 0 means never" is the table's
#          documented rule, so it gets an assertion rather than a comment.
if [ "${IDLETEST:-0}" = 1 ]; then
    fails=0
    ok()  { printf '  PASS  %s\n' "$*"; }
    bad() { printf '  FAIL  %s\n' "$*"; fails=$((fails + 1)); }
    status_of() { curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r --arg m "$1" '[.data[] | select(.id==$m)][0].status.value'; }
    ask_alpha() {
        curl -s -m 60 -o "$WORK/idle.json" -w '%{http_code}' "http://127.0.0.1:$PORT/v1/chat/completions" \
            -H 'Content-Type: application/json' \
            -d '{"model":"stub-alpha","messages":[{"role":"user","content":"x"}],"max_tokens":4}'
    }

    if curl -s -m 2 "http://127.0.0.1:$PORT/v1/models" >/dev/null 2>&1; then
        echo "REFUSING: something already answers on 127.0.0.1:$PORT" >&2; exit 1
    fi
    rm -f "$WORK/router.log"
    env "${router_env[@]}" "$BIN" "${router_args[@]}" >"$WORK/router.log" 2>&1 &
    ROUTER_PID=$!
    for _ in $(seq 1 60); do curl -s -m 2 "http://127.0.0.1:$PORT/v1/models" >/dev/null 2>&1 && break; sleep 1; done

    echo "=== arm A: idle child must be unloaded, then loadable again ==="
    [ "$(ask_alpha)" = 200 ] || bad "arm A: could not load stub-alpha to start with"
    [ "$(status_of stub-alpha)" = loaded ] && ok "stub-alpha loaded and ready (window starts)" \
        || bad "arm A: expected status loaded, got '$(status_of stub-alpha)'"
    printf '%s' '{"model":"stub-alpha","requests_in_flight":0,"connections":0,"model_busy":false,"ctx_size":4096}' > "$WORK/status-alpha.json"
    unloaded=0
    for _ in $(seq 1 20); do
        sleep 6
        [ "$(status_of stub-alpha)" = unloaded ] && { unloaded=1; break; }
    done
    [ "$unloaded" = 1 ] && ok "after ~60s of connections=0 the router reports stub-alpha unloaded" \
        || bad "arm A: still '$(status_of stub-alpha)' after 120s — the idle unload never happened"
    grep -q 'idle unload' "$WORK/router.log" && ok "the shim said why: $(grep -a -m1 'idle unload' "$WORK/router.log" | sed 's/.*\[shim\] //; s/ (R4).*//')" \
        || bad "arm A: no 'idle unload' line in the shim's output"
    # The property is what the ROUTER recorded, not what the grandchild returned: the shim
    # reports its own exit, and that is the number that decides `unloaded` vs `failed`
    # (server-models.h:121 is_failed() = UNLOADED && exit_code != 0). The shim's own line
    # names the engine's exit status, which is 1 here because SIGTERM killed the stub — an
    # earlier version of this assertion grepped that line and failed a passing run.
    grep -q 'instance name=stub-alpha exited with status 0' "$WORK/router.log" \
        && ok "the router recorded exit 0 — G7's rule: a non-zero exit marks the model failed" \
        || bad "arm A: the router did not record a clean exit for stub-alpha"
    grep -q '"failed":true' "$WORK/router.log" \
        && bad "arm A: the router marked the model failed — every later waiter pays an error" \
        || ok "no failed flag anywhere in the router's output — the unload read as intended"
    [ "$(ask_alpha)" = 200 ] && [ "$(status_of stub-alpha)" = loaded ] \
        && ok "the next request re-loaded it and was served (the loop closes)" \
        || bad "arm A: the model did not come back on the next request"

    echo "=== arm B: the SAME window with requests_in_flight=1 must NOT unload ==="
    printf '%s' '{"model":"stub-alpha","requests_in_flight":1,"connections":2,"model_busy":true,"ctx_size":4096}' > "$WORK/status-alpha.json"
    sleep 90
    [ "$(status_of stub-alpha)" = loaded ] && ok "a busy child survived the window — the unload follows the engine's signal, not the clock" \
        || bad "arm B: a BUSY model was unloaded ('$(status_of stub-alpha)') — that loses a client's turn"
    printf '%s' '{"model":"stub-alpha","requests_in_flight":0,"connections":0,"model_busy":false,"ctx_size":4096}' > "$WORK/status-alpha.json"

    echo "=== arm C: IDLE_UNLOAD_MIN=0 means never ==="
    grep -q 'idle unload armed: name=stub-beta' "$WORK/router.log" \
        && bad "arm C: beta was armed despite IDLE_UNLOAD_MIN=0" \
        || ok "beta (IDLE_UNLOAD_MIN=0) never armed a timer — unset or 0 means never"
    grep -q 'idle unload armed: name=stub-alpha' "$WORK/router.log" \
        && ok "alpha (IDLE_UNLOAD_MIN=1) did arm — the table is what turns it on" \
        || bad "arm C: alpha never armed, so the table value is not reaching the shim"

    echo "=== 6. R6, the case gamma cannot prove: the file EXISTS but is short, and only the"
    echo "       row's WEIGHTS_MIN_GB can refuse it ==="
    ask "stub-delta"
    [ "$code" != 200 ] \
        && ok "model=stub-delta -> HTTP $code (not served): $(printf '%s' "$body" | head -c 90)" \
        || bad "model=stub-delta was SERVED on a 4-byte model file — the row's floor did not reach the guard"
    # The number is the assertion, and it is scoped to THIS name: the first version grepped
    # the whole log for `want >= 1073741824`, matched gamma's refusal (which carries the same
    # floor), and printed gamma's line as proof about delta — a green about the wrong model,
    # caught by reading its own output. delta therefore asks for 2 GiB and the check names
    # the model whose line it read. `want >= 0` would mean the guard ran with no floor at
    # all, which is how this knob stayed inert for two days (measured 2026-12-15).
    delta_line=$(grep -a "name=stub-delta" "$WORK/router.log" | grep -a 'weights missing or short' | head -1)
    printf '%s\n' "$delta_line" | grep -q 'want >= 2147483648' \
        && ok "and it refused against the ROW's floor: $(printf '%s' "$delta_line" | sed 's/.*\[shim\] //' | cut -c1-104)..." \
        || bad "delta's own refusal line does not cite 2147483648 (got: '${delta_line:-none}') — the row's WEIGHTS_MIN_GB never reached the guard. That is the 2026-12-12 defect, back."

    echo ""
    kill -TERM "$ROUTER_PID" 2>/dev/null
    for _ in $(seq 1 30); do kill -0 "$ROUTER_PID" 2>/dev/null || break; sleep 1; done
    pkill -f "$WORK/stub/serve.sh" 2>/dev/null
    [ "$fails" = 0 ] || exit "$fails"
    echo "IDLETEST: PASS — idle unload, the busy control, and the table's off switch"
    exit 0
fi

# ---------------------------------------------------------------------------
# SELFTEST=1 — the NAME SURFACE test, model-free, self-asserting, and it cleans up.
#
# Why this exists: on 2026-12-12 the machinery passed every queue/switch question and
# still broke the owner's session, because the router validates the model NAME against
# the INI and ds4s variant suffixes (-reasoner, -chat) were not declared anywhere. A
# test that only asks "did the queue work" cannot see that class of failure. This mode
# asks the name questions and fails red when a name stops routing:
#   1. the INI `alias` key reaches the router's alias set (log line, not my inference) AND
#      the card advertises the aliases array to a discovering client (server-models.cpp
#      :2520 — measured 2026-12-12; an earlier claim that the list showed only canonical
#      names was read off .data[].id alone and was wrong);
#   2. a request naming an ALIAS is served by the ONE instance it belongs to;
#   3. the body arrives at the child VERBATIM, so ds4 still sees the suffix it acts on
#      (the stub echoes `asked=`, and its own name arrives as `served=` — the router
#      hands the child the canonical name in --alias and the variant in the body);
#   4. an undeclared name is still refused at the front door;
#   5. GET /v1/models lists the canonical names only — aliases route, they are not
#      advertised as separate models (server-models.cpp:2492 walks get_all_meta()).
if [ "${SELFTEST:-0}" = 1 ]; then
    fails=0
    ok()   { printf '  PASS  %s\n' "$*"; }
    bad()  { printf '  FAIL  %s\n' "$*"; fails=$((fails + 1)); }

    # the busy-port trap that made a stub run lie once: a second router on a bound port
    # exits, and the 200s you then read came from the OLD process
    if curl -s -m 2 "http://127.0.0.1:$PORT/v1/models" >/dev/null 2>&1; then
        echo "REFUSING: something already answers on 127.0.0.1:$PORT — a second router here" >&2
        echo "would exit on the bind and the test would read the old process. Set PORT=" >&2
        exit 1
    fi
    rm -f "$WORK/router.log"
    env "${router_env[@]}" "$BIN" "${router_args[@]}" >"$WORK/router.log" 2>&1 &
    ROUTER_PID=$!
    for _ in $(seq 1 60); do
        curl -s -m 2 "http://127.0.0.1:$PORT/v1/models" >/dev/null 2>&1 && break
        kill -0 "$ROUTER_PID" 2>/dev/null || { echo "REFUSING: router exited:"; tail -5 "$WORK/router.log"; exit 1; }
        sleep 1
    done
    # never believe a stub run whose stub never printed its line
    grep -q 'listening on http' "$WORK/router.log" || echo "  note: no stub has been asked yet, so no listening line is expected yet"

    echo "=== 1. the router's own view of the names ==="
    models=$(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" | jq -r '[.data[].id] | join(",")')
    [ "$models" = "stub-alpha,stub-beta,stub-delta,stub-epsilon,stub-gamma" ] \
        && ok "GET /v1/models lists one entry per declared instance: $models" \
        || bad "GET /v1/models -> '$models', expected the five names sorted"
    # The card question is DISCOVERABILITY, not entry count. Measured 2026-12-12 against a
    # live router on the real INI: each entry carries an `aliases` array (server-models.cpp
    # :2520 {"aliases", meta.aliases}), so a client that reads the card DOES see the
    # variants. Asserting on .data[].id alone is the pattern-set-narrower-than-the-claim
    # failure — it is what made an earlier run of this file claim the variants were hidden.
    card_aliases=$(curl -s -m 10 "http://127.0.0.1:$PORT/v1/models" \
        | jq -r '[.data[] | select(.id=="stub-alpha") | .aliases[]?] | join(",")')
    if [ "$NO_ALIAS" = 1 ] && [ -z "$card_aliases" ]; then
        ok "control mode: the card carries no aliases for stub-alpha"
    elif [ "$card_aliases" = "stub-alpha-chat,stub-alpha-reasoner" ]; then
        ok "the card ADVERTISES the variants to a discovering client: $card_aliases"
    else
        bad "card aliases for stub-alpha = '$card_aliases', expected 'stub-alpha-chat,stub-alpha-reasoner'"
    fi
    alias_lines=$(grep -ac 'aliases:' "$WORK/router.log")
    if [ "$NO_ALIAS" = 1 ] && [ "$alias_lines" = 0 ]; then
        ok "control mode: the router declares no aliases at all (log has no 'aliases:' line)"
    elif [ "$NO_ALIAS" != 1 ] && grep -q 'aliases: stub-alpha-chat, stub-alpha-reasoner' "$WORK/router.log"; then
        ok "the INI alias key reached the router: $(grep -a -m1 'aliases:' "$WORK/router.log" | sed 's/^ *//')"
    else
        bad "alias table state unexpected: $alias_lines 'aliases:' line(s), NO_ALIAS=$NO_ALIAS"
    fi

    ask() { # $1=model -> sets code, text
        local out; out=$(mktemp)
        code=$(curl -s -m 60 -o "$out" -w '%{http_code}' "http://127.0.0.1:$PORT/v1/chat/completions" \
              -H 'Content-Type: application/json' \
              -d "{\"model\":\"$1\",\"messages\":[{\"role\":\"user\",\"content\":\"x\"}],\"max_tokens\":4}")
        text=$(jq -r '.choices[0].message.content // .error.message // ""' "$out" 2>/dev/null)
        body=$(head -c 200 "$out"); rm -f "$out"
    }

    echo "=== 2. a request naming an alias, and what the child actually received ==="
    for want in "stub-alpha:stub-alpha" "stub-alpha-reasoner:stub-alpha" "stub-alpha-chat:stub-alpha"; do
        name=${want%%:*}; served=${want##*:}
        ask "$name"
        if [ "$NO_ALIAS" = 1 ] && [ "$name" != "$served" ]; then
            # the control: the variant is NOT declared, so the front door must refuse it
            if [ "$code" = 400 ] && printf '%s' "$body" | grep -q "$name"; then
                ok "control: model=$name -> HTTP 400, refused because nothing declares it"
            else
                bad "control: model=$name -> HTTP ${code:-none} body=${body} (expected 400 naming it)"
            fi
            continue
        fi
        if [ "$code" = 200 ] && [ "$text" = "stub-answer from $served asked=$name" ]; then
            ok "model=$name -> HTTP 200, $text"
        else
            bad "model=$name -> HTTP ${code:-none} text='$text' body=${body}"
        fi
    done

    echo "=== 3. the alias forces the switch too (one resident model) ==="
    ask "stub-beta-reasoner"
    if [ "$NO_ALIAS" = 1 ]; then
        [ "$code" = 400 ] && ok "control: model=stub-beta-reasoner -> HTTP 400, refused" \
                          || bad "control: model=stub-beta-reasoner -> HTTP ${code:-none} ${body} (expected 400)"
    elif [ "$code" = 200 ] && [ "$text" = "stub-answer from stub-beta asked=stub-beta-reasoner" ]; then
        ok "model=stub-beta-reasoner -> HTTP 200, $text"
    else
        bad "model=stub-beta-reasoner -> HTTP ${code:-none} text='$text' body=${body}"
    fi
    echo "=== 4. a name the INI does not carry is still refused ==="
    ask "no-such-model"
    [ "$code" = 400 ] && printf '%s' "$body" | grep -q "no-such-model" \
        && ok "model=no-such-model -> HTTP 400, refused at the front door: $body" \
        || bad "model=no-such-model -> HTTP ${code:-none} body=${body} (expected 400 naming it)"

    echo "=== 5. R6: declared, weights absent, fetch not armed -> refused, and it says why ==="
    ask "stub-gamma"
    [ "$code" != 200 ] \
        && ok "model=stub-gamma -> HTTP $code (not served): $(printf '%s' "$body" | head -c 90)" \
        || bad "model=stub-gamma was SERVED without weights — the guard did not fire"
    grep -q 'the fetch is not armed' "$WORK/router.log" \
        && ok "the shim named the reason: $(grep -a -m1 'fetch is not armed' "$WORK/router.log" | sed 's/.*\[shim\] //' | cut -c1-88)..." \
        || bad "no 'fetch is not armed' line — the refusal came from somewhere else, or not at all"
    grep -q 'weights missing or short' "$WORK/router.log" \
        && ok "and it named the file and the gate it failed" \
        || bad "no 'weights missing or short' line in the log"

    echo "=== 6. R6, the case gamma cannot prove: the file EXISTS but is short, and only the"
    echo "       row's WEIGHTS_MIN_GB can refuse it ==="
    ask "stub-delta"
    [ "$code" != 200 ] \
        && ok "model=stub-delta -> HTTP $code (not served): $(printf '%s' "$body" | head -c 90)" \
        || bad "model=stub-delta was SERVED on a 4-byte model file — the row's floor did not reach the guard"
    # The number is the assertion, and it is scoped to THIS name: the first version grepped
    # the whole log for `want >= 1073741824`, matched gamma's refusal (which carries the same
    # floor), and printed gamma's line as proof about delta — a green about the wrong model,
    # caught by reading its own output. delta therefore asks for 2 GiB and the check names
    # the model whose line it read. `want >= 0` would mean the guard ran with no floor at
    # all, which is how this knob stayed inert for two days (measured 2026-12-15).
    delta_line=$(grep -a "name=stub-delta" "$WORK/router.log" | grep -a 'weights missing or short' | head -1)
    printf '%s\n' "$delta_line" | grep -q 'want >= 2147483648' \
        && ok "and it refused against the ROW's floor: $(printf '%s' "$delta_line" | sed 's/.*\[shim\] //' | cut -c1-104)..." \
        || bad "delta's own refusal line does not cite 2147483648 (got: '${delta_line:-none}') — the row's WEIGHTS_MIN_GB never reached the guard. That is the 2026-12-12 defect, back."

    echo "=== 7. G36: the free-space guard fires for a LAUNCHER row (the rows that never had it) ==="
    ask "stub-epsilon"
    [ "$code" != 200 ] \
        && ok "model=stub-epsilon -> HTTP $code (not served): $(printf '%s' "$body" | head -c 90)" \
        || bad "model=stub-epsilon was SERVED with KV_GB=999999 — the free-space guard did not fire"
    eps_line=$(grep -a "name=stub-epsilon" "$WORK/router.log" | grep -a 'declares KV_GB=' | head -1)
    printf '%s\n' "$eps_line" | grep -q 'declares KV_GB=999999' \
        && ok "and it named the row's budget and the free space: $(printf '%s' "$eps_line" | sed 's/.*\[shim\] //' | cut -c1-110)..." \
        || bad "no free-space refusal naming stub-epsilon and KV_GB=999999 (got: '${eps_line:-none}') — the guard never read the row's KV_GB"
    grep -a "name=stub-epsilon" "$WORK/router.log" | grep -qa 'weights missing or short' \
        && bad "stub-epsilon was refused by the weights gate — the file exists, so the free-space guard is what had to refuse" \
        || ok "the weights gate passed (the file exists), so the refusal is the free-space guard"

    echo ""
    kill -TERM "$ROUTER_PID" 2>/dev/null
    for _ in $(seq 1 30); do kill -0 "$ROUTER_PID" 2>/dev/null || break; sleep 1; done
    kill -0 "$ROUTER_PID" 2>/dev/null && bad "router still up after SIGTERM (pid $ROUTER_PID)"
    pkill -f "$WORK/stub/serve.sh" 2>/dev/null
    [ "$fails" = 0 ] || exit "$fails"
    if [ "$NO_ALIAS" = 1 ]; then
        echo "SELFTEST (control): PASS — with no alias declared, every variant is refused at the door"
    else
        echo "SELFTEST: PASS — aliases route, the body passes verbatim, undeclared names refused"
    fi
    exit 0
fi

# autoload is ON, and that is the whole requirement.
#
#   --no-models-autoload was here, and it was WRONG. Measured 2026-12-12 against a stub
#   router on this box: with autoload off, a request for a declared model that is not
#   loaded is refused at the front door in 1 ms —
#       HTTP 400 {"code":400,"message":"model is not loaded"}
#   from router_validate_model (server-models.cpp:2313: `if (!models_autoload &&
#   !meta->is_running()) refuse`). With autoload on, the same request produced exactly
#   the behaviour REQ-11 asks for:
#       join: request for name=stub-beta queued at position 1
#       ensure_model: waiting until model name=stub-beta is fully loaded...
#       ensure_model: slot available, loading queued model name=stub-beta
#   Startup loading is a DIFFERENT knob and it is the one that threatened the wired
#   limit: `load-on-startup = false` in the INI's [*] section is what keeps both models
#   from loading at boot, and it is still set. `--offline` and the empty LLAMA_CACHE are
#   what keep undeclared models out of the list (G15), so nothing is lost by enabling
#   autoload.
LLAMA_CACHE="$WORK/cache" \
DS4_ROUTER_TABLE="$WORK/models.table" \
"$BIN" \
  "${router_args[@]}" \
  2>&1 | tee "$WORK/router.log"
