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
#   proves  the INI parses; the router lists exactly the declared models (G15); a request
#           for an unloaded model is QUEUED and loads it; only one child is resident at a
#           time (make_room waits for UNLOADED); the shim answers the state channel; the
#           router proxies /v1/chat/completions to the right child; an undeclared name is
#           refused at the front door.
#   does not prove anything about real weights, KV checkpoints, residency, or how long a
#           real load takes. Those need the box, and they are router-proof.sh's job.
#
# It binds a port on loopback only, and it never touches ~/.ds4/serve or any launchd job.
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
MODEL="$NAME" PORT="$PORTV" exec /usr/bin/python3 -c '
import json, os, time
from http.server import BaseHTTPRequestHandler, HTTPServer
name = os.environ["MODEL"]; port = int(os.environ["PORT"])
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
        if asked and asked != name:
            b = json.dumps({"error":{"message":"stub %s got %s" % (name, asked),"type":"invalid_request_error"}}).encode()
            self.send_response(500); self.send_header("Content-Length",str(len(b))); self.end_headers(); self.wfile.write(b); return
        time.sleep(float(os.environ.get("STUB_DELAY","0")))
        txt = ("stub-answer from " + name).encode()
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
cat > "$WORK/models.ini" <<EOF
[*]
load-on-startup = false
stop-timeout = 20

[stub-alpha]
model = $WORK/alpha.gguf
ctx-size = 4096

[stub-beta]
model = $WORK/beta.gguf
ctx-size = 8192
EOF
: > "$WORK/alpha.gguf"; : > "$WORK/beta.gguf"

cat > "$WORK/models.table" <<EOF
stub-alpha  $WORK/stub/serve.sh  KV_DIR=$WORK/kv-alpha
stub-beta   $WORK/stub/serve.sh  KV_DIR=$WORK/kv-beta
EOF

printf '#!/bin/bash\nexport DS4_MODEL_NAME="%s"\nexec "%s" "%s"\n' \
  "stub-alpha" "$WORK/stub/serve.sh" "stub-alpha" > /dev/null # (documented no-op; the shim sets the env itself)

echo "stub workdir : $WORK"
echo "router       : $BIN"
echo "door         : 127.0.0.1:$PORT"
echo

# The router spawns ITS OWN executable as a child, so child mode reads the same table
# path the router was told to use — that is how the stub launcher gets picked.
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
  --host 127.0.0.1 --port "$PORT" \
  --models-preset "$WORK/models.ini" \
  --models-max 1 \
  --offline \
  2>&1 | tee "$WORK/router.log"
