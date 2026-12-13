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
MODEL="$NAME" PORT="$PORTV" ALIASES="${STUB_ALIAS:-}" exec /usr/bin/python3 -c '
import json, os, time
from http.server import BaseHTTPRequestHandler, HTTPServer
name = os.environ["MODEL"]; port = int(os.environ["PORT"])
aliases = [a.strip() for a in os.environ.get("ALIASES", "").split(",") if a.strip()]
class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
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
EOF
: > "$WORK/alpha.gguf"; : > "$WORK/beta.gguf"

cat > "$WORK/models.table" <<EOF
stub-alpha  $WORK/stub/serve.sh  KV_DIR=$WORK/kv-alpha $A_ALIAS_ENV
stub-beta   $WORK/stub/serve.sh  KV_DIR=$WORK/kv-beta $B_ALIAS_ENV
EOF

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
# SELFTEST=1 — the NAME SURFACE test, model-free, self-asserting, and it cleans up.
#
# Why this exists: on 2026-12-12 the machinery passed every queue/switch question and
# still broke the owner's session, because the router validates the model NAME against
# the INI and ds4s variant suffixes (-reasoner, -chat) were not declared anywhere. A
# test that only asks "did the queue work" cannot see that class of failure. This mode
# asks the name questions and fails red when a name stops routing:
#   1. the INI `alias` key reaches the router's alias set (log line, not my inference);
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
    [ "$models" = "stub-alpha,stub-beta" ] \
        && ok "GET /v1/models -> $models (canonical only, aliases not advertised)" \
        || bad "GET /v1/models -> '$models', expected 'stub-alpha,stub-beta'"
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
