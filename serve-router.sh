#!/bin/bash
# serve-router.sh — the program the launchd job runs for JOB=router (REQ-11).
#
# It is the router, not a model: one process that owns the port, holds the request
# queue, and starts one ds4-server child per model on demand. The model lives in a
# child that this process's child (the shim) runs through the repo's own launcher, so
# every guard the launchers carry still applies per model — see ds4_shim.cpp.
#
# Same shape as serve-qwen38-512k.sh: verify what it is about to run, keep a copy of
# it, then exec, so the job's process IS the router and `launchctl kickstart -k` is a
# graceful restart. It never stops anything; lifecycle is ./ds4srv's.
#
# THE THREE FLAGS THAT ARE NOT OPTIONAL
#
#   LLAMA_CACHE=<an empty directory you own>
#       The router's model list is not just the INI. load_models() merges three
#       sources and the FIRST is the Hugging Face download cache (server-models.cpp:757,
#       path from common/hf-cache.cpp). Measured on this box 2026-12-11: a one-section
#       INI produced SIX listed models, five of them undeclared cache entries, one of
#       them a Qwen3.8 quant. A request for any of those spawns a real llama.cpp child
#       that streams a ggml model into RAM on the box that serves the agent — the exact
#       memory failure this box has already had. Pointing LLAMA_CACHE at a dedicated
#       empty directory makes that source list nothing. (gap G15)
#
#   --offline
#       Same reason, other half: the router must not fetch a model nobody declared.
#
#   --models-max 1
#       One model resident at a time is the ruling, and the arithmetic behind it: about
#       100 GiB per model against a 116 GiB wired limit. This is also what makes the
#       switch safe — make_room() unloads the LRU and WAITS for status UNLOADED before
#       the next spawn (server-models-sched.cpp:276-313), so two models are never
#       resident together and a swap cannot overrun the wired limit.
#
#   autoload stays ON — do not add --no-models-autoload back
#       That flag is the difference between the product and a refusal. Measured on this
#       box 2026-12-12 against a stub router: with autoload OFF, a request for a declared
#       model that is not loaded is refused at the front door in 1 ms with
#       HTTP 400 "model is not loaded" (router_validate_model, server-models.cpp:2313).
#       With it ON, the same request queued (`queued at position 1`), loaded the model,
#       and served it — which is the requirement. Startup loading is a different knob and
#       is the one that threatened the wired limit: `load-on-startup = false` in the INI's
#       [*] keeps both models from loading at boot, and that is still set.
#
# What the router is NOT: it never opens a KV directory. Every checkpoint path is the
# child's, built by that child's launcher (design §9.1).
#
# THE NAME SURFACE — the constraint that broke the owner's session on 2026-12-12.
# The router validates the model name in the request against the INI (router_validate_model,
# server-models.cpp:2301-2310) and refuses anything it does not know with a 400 in
# milliseconds. ds4's variant suffixes are part of its API — `-reasoner` turns thinking on,
# `-chat` and `-no-think` turn it off (ds4_server.c:1230-1260, applied at :4653-4654) — and
# the agent's own model id is qwen3.8-flash-next-reasoner. So a router whose INI carries
# only base names is not a serving path for this box: it answers a 400 to the very client
# that keeps this machine useful. `alias` in each INI section declares the extra names
# (see router/models.ini.in); a 400 arriving in milliseconds is a NAME problem, not a load
# problem, and no retry budget covers it — 400 is not retryable in pi.
set -u
REPO="$HOME/repos/ds4"
cd "$REPO" || exit 1

# Which router binary this job serves. Same pointer mechanism as the model jobs, so a
# revert is one symlink write and the job definition never changes.
PROD="$HOME/.ds4/serve/router/prod"
if [ -n "${DS4_ROUTER_BIN:-}" ]; then
    BIN="$DS4_ROUTER_BIN"
elif [ -L "$PROD" ]; then
    BIN=$(readlink "$PROD")
    case "$BIN" in /*) ;; *) BIN="$(dirname "$PROD")/$BIN" ;; esac
    if [ ! -x "$BIN" ]; then
        echo "$(date '+%F %T') refusing to serve: the prod pointer $PROD dangles at $BIN" >&2
        echo "$(date '+%F %T')   fix: ln -sfn <binary> $PROD   or   ./ds4srv JOB=router promote" >&2
        exit 1
    fi
else
    BIN="$REPO/ds4-router"
fi
export DS4_ROUTER_BIN="$BIN"

[ -x "$BIN" ] || { echo "$(date '+%F %T') refusing to serve: $BIN does not exist (run ./build-router.sh)" >&2; exit 1; }
codesign -v "$BIN" || { echo "$(date '+%F %T') refusing to serve: $BIN does not verify" >&2; exit 1; }

# A signature proves the file is intact. It does not prove its dependencies exist, and a
# stub that cannot load still starts, still prints its banner from this script, and then
# dies in dyld — where KeepAlive brings it back on the throttle timer. Measured 2026-12-16,
# the first boot after a reboot: 277 crash entries, `last exit reason = OS_REASON_DYLD`,
# `Library not loaded: @rpath/libllama-server-impl.dylib`, because the rpath named
# /tmp/llama-ds4-build/bin and macOS wipes /tmp on boot. Ask the binary instead: the dry-run
# probe reads no table, binds no port, loads no model, and answers only if dyld reached
# main(). The same probe is in ./ds4srv doctor and ./build-router.sh.
if ! DS4_ROUTER_TABLE=/nonexistent/table DS4_SHIM_DRY_RUN=1 "$BIN" --alias probe --port 1 2>&1 |
       grep -q 'no model table at /nonexistent/table'; then
    echo "$(date '+%F %T') refusing to serve: $BIN does not load — dyld refused it" >&2
    otool -L "$BIN" 2>/dev/null | awk '/@rpath/{print "    needs " $1}' >&2
    otool -l "$BIN" 2>/dev/null | awk '/LC_RPATH/{f=1} f&&/path/{print "    rpath " $2 " — does that directory exist? /tmp is wiped on boot"; f=0}' >&2
    echo "$(date '+%F %T')   fix: cd $REPO && ./build-router.sh   (BUILD_DIR is a runtime dependency, not scratch)" >&2
    exit 1
fi

# The two rendered config files. They are built artifacts of tracked templates
# (router/models.ini.in, router/models.table.in) — the repo carries @HOME@ because it
# is public, and neither llama.cpp's preset parser nor the shim expands ~ or $HOME, so
# the render has to happen before either reads them. Refuse rather than start a router
# with no model set: it would listen, answer an empty list, and refuse every request.
STATE_DIR="${DS4_ROUTER_STATE:-$HOME/.ds4/router}"
for f in models.ini models.table; do
    [ -f "$STATE_DIR/$f" ] || {
        echo "$(date '+%F %T') refusing to serve: $STATE_DIR/$f is not rendered." >&2
        echo "$(date '+%F %T')   fix: ./build-router.sh   (it renders from router/$f.in)" >&2
        exit 1
    }
done
if grep -q '@HOME@' "$STATE_DIR/models.ini" || grep -q '@HOME@' "$STATE_DIR/models.table"; then
    echo "$(date '+%F %T') refusing to serve: an @HOME@ placeholder survived in $STATE_DIR" >&2
    exit 1
fi

# The empty cache that makes the HF download cache list nothing (G15). Created here so
# a rebuild of the box from the repo cannot come up with the old failure.
LLAMA_CACHE="${LLAMA_CACHE:-$STATE_DIR/empty-cache}"
mkdir -p "$LLAMA_CACHE" || { echo "$(date '+%F %T') cannot create $LLAMA_CACHE" >&2; exit 1; }
export LLAMA_CACHE

HOST="${HOST:-0.0.0.0}"
PORT="${PORT:-8080}"
MODELS_MAX="${MODELS_MAX:-1}"

mkdir -p "$HOME/.ds4/bin"
cp "$BIN" "$HOME/.ds4/bin/ds4-router.pre-serve-$(date '+%Y-%m-%d-%H%M')" 2>/dev/null || true
echo "$(date '+%F %T') serving router $(shasum -a 256 "$BIN" | cut -c1-16)"
echo "  preset    $STATE_DIR/models.ini  ($(grep -cE '^\[[^*]' "$STATE_DIR/models.ini") declared models)"
echo "  ds4 table $STATE_DIR/models.table"
echo "  door      $HOST:$PORT   models-max=$MODELS_MAX   LLAMA_CACHE=$LLAMA_CACHE (empty)"
echo "  children  one ds4-server per model, loopback on an ephemeral port, their own"
echo "            instance locks in $STATE_DIR/*.lock and their own KV stores under ~/.ds4/kv/"
echo

exec "$BIN" \
  --host "$HOST" --port "$PORT" \
  --models-preset "$STATE_DIR/models.ini" \
  --models-max "$MODELS_MAX" \
  --offline \
  "$@"
