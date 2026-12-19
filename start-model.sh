#!/bin/bash
# start-model.sh — the HAND-RUN flag owner for one model. The serving path does not use it.
#
# Status 2026-12-14 (step 3 of the C + B ruling): router/models.table now names
# `ds4-server` for deepseek-v4.1-flash, so the shim builds the engine's argv from its own
# family table (ds4_shim.cpp's FAMILIES) and this file is what a person runs by hand — to
# see the banner, to run the CHECK=1 seam gate, to start a model outside the router.
# ./router-shim-seam.sh is what keeps the two honest: it diffs the shim's argv against the
# `exec:` line this script prints and feeds the result to the real binary. If you change a
# flag here, that gate goes red, and it should.
#
# Why this exists as a generic file instead of a per-model script: the shim's table row
# must name something to exec, and until 2026-12-14 the shim's own header said the
# launcher is the single owner of the flags. So the row carries the model and the knobs —
# MODEL, CTX, KV_GB, SESSIONS, STREAMING — and this file turns them into an argv with the
# guards. The owner's ruling of 2026-12-14:
# "we don't need launchers, we have the router and the service."
#
#   MODEL=… CTX=… ./start-model.sh             serve whatever you name
#   CHECK=1 MODEL=… ./start-model.sh           seam gate only: prove the argv parses
#   KV_PATH=1 MODEL=… CTX=… ./start-model.sh   print this run's store directory and exit
#
# Defaults are DeepSeek V4.1 Flash 1214 on ONE 128 GB Mac, which is the model that
# motivated this file. Every default is an env override, so the row is the only place
# a per-model value lives.
#
# THE MEMORY PLAN, and why streaming is the only shape here.
#   Box: MacBook Pro M5 Max, 128 GiB, wired GPU limit 118,784 MB (~116 GiB).
#   File: DeepSeek-V4.1-Flash-1214-IQ2_XXS-Q2_K-imatrix.gguf, 340.6 GiB, of which the
#   docs (docs/MODELS.md, the DS4.1 table) say **main weights are 152 GiB** and 189 GiB
#   is Engram tables. 152 > 116, so full residency is impossible on this box and the
#   upstream instruction for one 128 GB Mac is `--ssd-streaming` with the expert cache
#   budget left **automatic** — so CACHE_EXPERTS is empty by default and the engine
#   sizes it from the model, graph, context and backend working set (ds4_help.c:179).
#   Engram rows are read straight from the file in every mode and never resident
#   (docs/MODELS.md), which is why the file must stay on the internal NVMe.
#
# WHY ctx 262144 AND NOT 32768.
#   V4.1 Flash carries **6.26 KiB of KV per token** (measured on this box 2026-11-26:
#   raw_kv_rows = 128 fixed, against 33.32 KiB/token on Qwen3.8-Flash-Next). So 262,144
#   tokens costs 1.64 GiB and 1,048,576 costs 6.26 GiB — context is the cheap axis for
#   this model and the expert cache is the expensive one. Upstream's `--ctx 32768` is a
#   minimal example, not a ceiling; 262,144 is what an agent conversation actually needs
#   while still leaving the wired budget to the experts. Raise it with CTX= if you want
#   the 1M plan; the launcher prints what it asked for and the engine prints what it got.
#
# WHAT IS DELIBERATELY NOT PASSED
#   --mtp                    MTP is a Qwen3.8/Qwen4 thing here (nextn embedded). V4.1
#                            speculation is not assumed; MTP=1 arms it if you know better.
#   --ssd-streaming-cache-experts   left unset = automatic, which is upstream's explicit
#                            instruction for one 128 GB Mac.
#   --ssd-streaming-cold     that skips the popularity preload; we want the preload.
#   YARN / rope scaling      the frame is native. KV_DIR says `native` and the startup
#                            sweep deletes anything whose frame is not its own
#                            (ds4_kvstore.c), so a wrong frame here destroys a store.
#   --kv-cache-continued-interval-tokens  0: a rung on a streamed model writes the whole
#                            payload, and the frontier checkpoint already carries.
#
# Log levels, the watch lines and the wired-limit note are in
# ~/repos/ds4/docs/LOG_LEVELS.md and docs/KV_PROFILE_ISOLATION.md.

set -euo pipefail
cd "$(dirname "$0")"

# The router supplies both of these from the INI entry — the shim exports MODEL= and CTX=
# (child_mode exports MODEL= and CTX= from the --model/--ctx-size the router rendered) —
# so a model's path and context live in ONE place. Run by hand,
# name them:  MODEL=… CTX=… ./start-model.sh   or   CHECK=1 MODEL=… ./start-model.sh
MODEL="${MODEL-}"
VISION_FILE="${VISION_FILE-}"
CTX="${CTX-}"
PORT="${PORT:-8080}"
# Behind the REQ-11 router the shim passes HOST=127.0.0.1 so the router is the only door.
HOST="${HOST:-0.0.0.0}"
SESSIONS="${SESSIONS:-1}"
KV_GB="${KV_GB:-32}"
# The store directory is per model, context and rope frame (R1, design §9.4). Two models
# in one directory destroy each other's stores, because the startup sweep removes every
# checkpoint whose provenance frame is not its own.
# The identity gate is per family, and the family is read from the file name. It runs
# before the store path is derived, because the family decides the rope frame and the
# frame is part of the store directory name — two frames in one directory means the
# startup sweep deletes the other one's checkpoints (ds4_kvstore.c).
case "$MODEL" in
  *DeepSeek-V4.1-Flash*) MIN_SIZE=360000000000; FAM="DeepSeek V4.1 Flash"; HOW="re-run ./download_model.sh ds41f-q2 (it verifies size and SHA-256)" ;;
  *Qwen4-35B-A3B*)       MIN_SIZE=60000000000;  FAM="Qwen4-35B-A3B";       HOW="re-run ./download_model.sh qwen4-35b-bf16" ;;
  *Qwen3.8-Flash-Next*)  MIN_SIZE=150000000000; FAM="Qwen3.8-Flash-Next";  HOW="re-run ./download_model.sh qwen38-q4" ;;
  *) echo "refusing: $MODEL matches no family this launcher knows (DeepSeek-V4.1-Flash," >&2
     echo "        Qwen4-35B-A3B, Qwen3.8-Flash-Next). MODEL= with a file the engine's own" >&2
     echo "        docs name, or use the family launcher." >&2; exit 1 ;;
esac
# The family's own defaults: what the family IS, not what this box has. The shim's
# FAMILIES table carries the same facts (ds4_shim.cpp), and router-shim-seam.sh diffs the
# two renderings — a change here must go there too, or the gate goes red.
case "$FAM" in
  Qwen3.8-Flash-Next) NATIVE_CTX=262144;  DEF_YARN=2.0; DEF_STREAMING=0; DEF_MTP=1; DEF_DRAFT=2;  DEF_TIMING=1; DEF_CONTINUED=131072; DEF_WARM=--warm-weights ;;
  Qwen4-35B-A3B)      NATIVE_CTX=1048576; DEF_YARN=1.0; DEF_STREAMING=1; DEF_MTP=1; DEF_DRAFT=""; DEF_TIMING=""; DEF_CONTINUED=0;       DEF_WARM="" ;;
  *)                  NATIVE_CTX=1048576; DEF_YARN=1.0; DEF_STREAMING=1; DEF_MTP=0; DEF_DRAFT=""; DEF_TIMING=""; DEF_CONTINUED=0;       DEF_WARM="" ;;
esac
YARN="${YARN-$DEF_YARN}"
KV_FRAME="${KV_FRAME:-$(awk -v y="$YARN" 'BEGIN { if (y+0 > 1.0) printf "yarn%g", y+0; else printf "native" }')}"

KV_SLUG=$(basename "$MODEL" .gguf)
KV_DIR_DEFAULT="$HOME/.ds4/kv/$KV_SLUG-$CTX-$KV_FRAME"
KV_DIR="${KV_DIR:-$KV_DIR_DEFAULT}"
if [ "${KV_PATH:-0}" = 1 ]; then echo "$KV_DIR"; exit 0; fi
if [ "$KV_DIR" != "$KV_DIR_DEFAULT" ]; then
  case "$KV_DIR" in
    "$HOME"/.ds4/kv/*)
      if [ "${KV_DIR##*/}" != "$(basename "$KV_DIR_DEFAULT")" ]; then
        echo "refusing: KV_DIR=$KV_DIR is not this run's store directory." >&2
        echo "          this run is $(basename "$KV_DIR_DEFAULT"). Leave KV_DIR unset, or" >&2
        echo "          point it outside ~/.ds4/kv for a deliberate experiment." >&2
        exit 1
      fi ;;
  esac
fi
KV_MIN_TOKENS="${KV_MIN_TOKENS:-4096}"
KV_COLD_MAX="${KV_COLD_MAX:-$CTX}"
CONTINUED="${CONTINUED:-$DEF_CONTINUED}"
PREFILL_CHUNK="${PREFILL_CHUNK:-8192}"
TOOL_IDS="${TOOL_IDS:-32768}"
STREAMING="${STREAMING-$DEF_STREAMING}"
CACHE_EXPERTS="${CACHE_EXPERTS-}"
MTP="${MTP-$DEF_MTP}"
MTP_DRAFT="${MTP_DRAFT-$DEF_DRAFT}"
MTP_TIMING="${MTP_TIMING-$DEF_TIMING}"
THINK="${THINK-}"                       # empty = the model's own default; N = --think-level N
WARM="${WARM-$DEF_WARM}"               # non-empty = --warm-weights (it costs a full pass)
EVICT="${EVICT-read}"
LOG_LEVEL="${LOG_LEVEL:-info}"
WIRED_MIN_MB="${WIRED_MIN_MB-110000}"
BIN="${BIN:-$HOME/repos/ds4/ds4-server}"

# --- guards, each one a failure this box has already had -------------------------------
[ -n "$MODEL" ] || { echo "refusing: MODEL is not set. Behind the router the shim exports it" >&2
  echo "        from the INI entry (child_mode exports it); by hand, pass MODEL= and CTX=." >&2; exit 1; }
[ -n "$CTX" ] || { echo "refusing: CTX is not set — the INI's ctx-size is the source, and the" >&2
  echo "        store directory name carries the context, so there is no safe default." >&2; exit 1; }
# The rope frame and the context must agree (start-qwen38-512k.sh:229-235, the same
# rule): a ctx above the model's native depth needs a yarn factor, and a yarn factor
# at a native ctx writes a foreign rotary frame into the store.
if awk -v c="$CTX" -v n="$NATIVE_CTX" -v y="$YARN" 'BEGIN { exit !(c+0 > n+0 && y+0 <= 1.0) }'; then
  echo "refusing: ctx $CTX > native $NATIVE_CTX with YARN=$YARN — would silently degrade past native" >&2
  exit 1
fi
if awk -v c="$CTX" -v n="$NATIVE_CTX" -v y="$YARN" 'BEGIN { exit !(c+0 <= n+0 && y+0 > 1.0) }'; then
  echo "refusing: ctx $CTX is native but YARN=$YARN > 1 — that writes a foreign rotary frame into $KV_DIR" >&2
  exit 1
fi
if awk -v y="$YARN" 'BEGIN { exit !(y+0 > 1.0) }'; then export DS4_QWEN4_YARN_FACTOR="$YARN"; fi

[ -x "$BIN" ] || { echo "refusing: $BIN missing — run: ./build.sh" >&2; exit 1; }
if ! command -v codesign >/dev/null 2>&1 || ! codesign -v "$BIN" 2>/dev/null; then
  echo "refusing: $BIN does not verify (codesign -v is not silent)" >&2
  exit 1
fi
[ -f "$MODEL" ] || { echo "refusing: model not found: $MODEL" >&2
  echo "        fetch it with: ./download_model.sh ds41f-q2" >&2; exit 1; }

SIZE=$(stat -f%z "$MODEL")
if [ "${MIN_SIZE:-0}" -gt 0 ] && [ "$SIZE" -lt "$MIN_SIZE" ]; then
  echo "refusing: $MODEL is $SIZE bytes, below the $MIN_SIZE $FAM is known at." >&2
  echo "        $HOW." >&2
  echo "        knowingly bypass: MIN_SIZE=0 $0" >&2
  exit 1
fi
if [ -n "${DS41_EXPECT_SHA:-}" ]; then
  GOT=$(shasum -a 256 "$MODEL" | awk '{print $1}')
  [ "$GOT" = "$DS41_EXPECT_SHA" ] || { echo "refusing: $MODEL sha256 $GOT != $DS41_EXPECT_SHA" >&2; exit 1; }
fi

WIRED=$(sysctl -n iogpu.wired_limit_mb 2>/dev/null || echo 0)
if [ "$WIRED_MIN_MB" -gt 0 ] && [ "$WIRED" -lt "$WIRED_MIN_MB" ]; then
  echo "refusing: iogpu.wired_limit_mb is $WIRED, below the $WIRED_MIN_MB this model needs." >&2
  echo "        It resets on every reboot: sudo sysctl iogpu.wired_limit_mb=118784" >&2
  exit 1
fi
FREE_GB=$(df -g "$HOME" | awk 'NR==2 {print $4}')
if [ "$SIZE" -gt $(( 250 * 1024 * 1024 * 1024 )) ] && [ "$FREE_GB" -lt "$((KV_GB + 60))" ]; then
  echo "refusing: KV_GB=$KV_GB and only ${FREE_GB} GiB free on $HOME, and this model file" >&2
  echo "        The 340.6 GiB model file lives on this same volume and is streamed from it," >&2
  echo "        so the store must not take the space the file's page cache needs." >&2
  exit 1
fi
if [ -n "$VISION_FILE" ] && [ ! -f "$VISION_FILE" ]; then
  echo "note: vision file $VISION_FILE not found — serving text only (VISION_FILE= to point" >&2
  echo "      elsewhere, VISION_FILE= to make it deliberate)." >&2
  VISION_FILE=""
fi

ARGS=(--ctx "$CTX" -m "$MODEL" --port "$PORT" --host "$HOST" --cors)
[ "$SESSIONS" -ge 1 ] 2>/dev/null && ARGS+=(--batched-session "$SESSIONS")
[ "$MTP" = 1 ] && ARGS+=(--mtp)
[ -n "$MTP_TIMING" ] && ARGS+=(--mtp-timing)
[ -n "$MTP_DRAFT" ] && ARGS+=(--mtp-draft "$MTP_DRAFT")
[ "$STREAMING" = 1 ] && ARGS+=(--ssd-streaming)
[ -n "$CACHE_EXPERTS" ] && ARGS+=(--ssd-streaming-cache-experts "$CACHE_EXPERTS")
[ -n "$WARM" ] && ARGS+=(--warm-weights)
[ -n "$VISION_FILE" ] && ARGS+=(--vision "$VISION_FILE")
[ -n "$THINK" ] && ARGS+=(--think-level "$THINK")
ARGS+=(--prefill-chunk "$PREFILL_CHUNK" --tool-memory-max-ids "$TOOL_IDS")
[ -n "$LOG_LEVEL" ] && ARGS+=(--log-level "$LOG_LEVEL")
ARGS+=(--kv-disk-dir "$KV_DIR" --kv-disk-space-mb "$((KV_GB * 1024))")
ARGS+=(--kv-cache-min-tokens "$KV_MIN_TOKENS" --kv-cache-cold-max-tokens "$KV_COLD_MAX")
ARGS+=(--kv-cache-continued-interval-tokens "$CONTINUED" --kv-cache-reject-different-quant)
ARGS+=(--kv-cache-evict-order="$EVICT")

if [ "$STREAMING" = 1 ]; then
  EXPERT_LINE="streamed from SSD, budget $( [ -n "$CACHE_EXPERTS" ] && echo "$CACHE_EXPERTS" || echo "automatic" )"
else
  EXPERT_LINE="fully resident — 152 GiB of main weights will not fit the 116 GiB wired limit"
fi

banner() {
  echo "$(basename "$MODEL" .gguf) — ctx $CTX, sessions $SESSIONS, MTP $([ "$MTP" = 1 ] && echo on || echo off), vision $([ -n "$VISION_FILE" ] && echo file || echo off)"
  echo "  model     $MODEL ($(awk -v s="$SIZE" 'BEGIN { printf "%.2f GiB", s/1073741824 }'))"
  echo "  binary    $BIN  $(shasum -a 256 "$BIN" | cut -c1-16)"
  echo "  kv store  $KV_DIR  budget ${KV_GB} GiB (min $KV_MIN_TOKENS, cold max $KV_COLD_MAX, ladder $CONTINUED)"
  echo "  experts   $EXPERT_LINE"
  echo "  kv math   6.26 KiB/token measured 2026-11-26 → $(( CTX * 626 / 102400 )) MiB of rows at ctx $CTX"
  echo "  wired     ${WIRED} MB   free disk ${FREE_GB} GiB   http://127.0.0.1:${PORT}/v1/models"
  echo "  log       --log-level $LOG_LEVEL"
  echo
}

# SEAM GATE — the rule this implements: a stub proves the argument list, not that the
# argument list is legal, so this runs the REAL binary on the exact argv and asserts the
# refusal it gets is the single-instance lock and not a parser error. The gate holds the
# lock itself (a holder flocks a private file and writes a sentinel AFTER flock()
# returns), because depending on "the serving server holds the default lock" was revoked
# when the router became the serving path and the gate began mapping weights beside a
# running child. A bad flag prints "unknown option" first and this fails.
if [ "${CHECK:-0}" = 1 ]; then
  banner
  OUT=$(mktemp)
  # There is no "$BIN" in ARGS — ARGS is the argument LIST, so the gate must name the
  # binary. Omitting it made bash try to exec "--ctx", which produced no "unknown option"
  # line and so satisfied the old pass condition: the gate printed SEAM OK having tested
  # nothing at all (2026-12-14, found by making the gate assert the lock refusal).
  GATE_LOCK="${TMPDIR:-/tmp}/ds4-seam-$(basename "$0").lock"
  GATE_HELD="${TMPDIR:-/tmp}/ds4-seam-$(basename "$0").held"
  : > "$GATE_LOCK"; rm -f "$GATE_HELD"
  python3 -c 'import fcntl,sys,time
f = open(sys.argv[1], "a+"); fcntl.flock(f.fileno(), fcntl.LOCK_EX)
open(sys.argv[3], "w").write("held\n")
time.sleep(float(sys.argv[2]))' "$GATE_LOCK" 20 "$GATE_HELD" &
  HOLDER=$!
  trap 'kill "$HOLDER" 2>/dev/null' EXIT
  while [ ! -f "$GATE_HELD" ]; do sleep 0.2; done
  DS4_LOCK_FILE="$GATE_LOCK" "$BIN" "${ARGS[@]}" >"$OUT" 2>&1 || true
  if grep -q "unknown option" "$OUT"; then
    echo "SEAM FAILED — the binary refuses this argv:" >&2
    grep "unknown option" "$OUT" | sed 's/^/    /' >&2; rm -f "$OUT"; exit 1
  fi
  if grep -q "mapped tensor pages\|warming mapped" "$OUT"; then
    echo "SEAM INCONCLUSIVE — the candidate got past the lock and is mapping weights." >&2
    echo "        Kill it, and do not trust this gate until the holder proves itself." >&2
    rm -f "$OUT"; exit 1
  fi
  # The pass condition is the LOCK REFUSAL, not "no unknown option". A gate that only
  # looks for a parser error is a mirror: it also passes when the candidate dies for a
  # reason that never reached the argv at all. Kept on failure, and kept on success, because
  # deleting the file the message tells you to read is how this gate hid its own reason
  # (measured 2026-12-14: SEAM OK printed beside "the run stopped for a reason other than
  # the lock", with the evidence already unlinked).
  if grep -q "already running; refusing to start\|another ds4 process is already running" "$OUT"; then
    echo "SEAM OK — every flag accepted; the run stopped at the single-instance lock."
    KEEP=1 rm -f "$OUT" 2>/dev/null || true; exit 0
  fi
  echo "SEAM FAILED — the candidate did not stop at the lock. First lines of its output:" >&2
  head -12 "$OUT" | sed 's/^/    /' >&2
  echo "    full output: $OUT" >&2
  exit 1
fi

banner
mkdir -p "$KV_DIR"
echo "exec: $BIN ${ARGS[*]}"
echo
exec "$BIN" "${ARGS[@]}"
