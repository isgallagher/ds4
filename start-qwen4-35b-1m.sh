#!/bin/bash
# Qwen4-35B-A3B — 1,048,576 context, vision on, MTP on, streamed experts.
#
# This is the repo's own launcher for the second profile: ~/repos/ds4, contract on
# upstream 68112aa. The binary here carries the full local contract (one generated
# patch, patches/0021-contract-on-68112aa.patch), so the per-turn near-tail frontier,
# the log gate and --kv-cache-evict-order all exist and are used below.
#
# A copy of this file also sits in the clean clone at ~/repos/ds4-upstream, written
# before the port landed. That copy is for the UNPATCHED tree and must not gain our
# flags: --kv-cache-evict-order and --log-level do not exist in a bare-upstream
# binary. CHECK=1 is what keeps that class of mistake out of a start in either tree.
#
#   ./start-qwen4-35b-1m.sh                 # 1M, streamed experts, MTP, vision
#   CHECK=1 ./start-qwen4-35b-1m.sh         # seam gate only: does the binary accept
#                                           # every flag below? Safe with a server up.
#   DRY=1   ./start-qwen4-35b-1m.sh         # print the argv, start nothing
#   STREAMING=0 ...                         # full residency instead (marginal, see MEMORY)
#   CTX=262144 KV_GB=48 ./start-qwen4-35b-1m.sh
#   MTP_TIMING=1 ./start-qwen4-35b-1m.sh    # acceptance/timing counters per step
#
# WHY 1M IS THE POINT, AND WHY NO YaRN IS SET
#   The file's own header says qwen4exp.context_length = 1048576 (read 2026-12-10
#   with ~/.ds4/scratch/gguf-meta.py) and upstream's shape carries
#   .rope_orig_ctx = 1048576 (ds4.c:882). So ctx 1048576 does not exceed native and
#   the engine's own warning at ds4.c:60675 cannot fire. There is no rope-scaling
#   key in the GGUF at all, and this binary has no DS4_QWEN4_YARN_FACTOR — that env
#   var is ours, not upstream's. This is the difference from Qwen3.8-Flash-Next,
#   which needs YARN=4.0 to reach 1M and whose 1M plan (126.7 GiB) did not fit.
#
# MEMORY — measured, inferred, and unknown, in that order
#   MEASURED  weights excluding the n-gram table: 67.76 GiB (docs/QWEN4_35B.md, and
#             the file is 105.91 GiB = 113,716,312,192 bytes on disk)
#   MEASURED  n-gram table: 38.15 GiB, read from disk by default. --ngrams-in-ram
#             would add the whole 38.15 GiB to the wired set. Not set here.
#   MEASURED  this box: iogpu.wired_limit_mb = 118784 (116 GiB), 128 GiB of RAM
#   MEASURED  KV at 1M is 28.20 GiB = 28.21 KiB per token, from the engine's own
#             startup lines on this box at 2026-12-11 00:16: "memory: KV 28.20 GiB
#             (raw 22.02 + compressed 6.19) ... = 109.16 GiB planned" and "memory
#             detail: ctx=1048576 prefill_cap=8192 raw_kv_rows=1048576
#             compressed_kv_rows=262145 backend=metal". The earlier 20.0 KiB/token
#             estimate (about 10 full-attention layers x 2 (K and V) x 2 KV heads x
#             256 dims x 2 bytes, ds4.c:847-885) was 29 % low: it priced the raw rows
#             and missed the compressed tier, which carries ctx/4+1 rows of its own.
#   UNKNOWN   the workspace and scratch growth at 1M. Flash-Next measured 11.68 GiB
#             at 262k and 13.68 GiB at 393k, so it grows with ctx.
#   Read the engine's own two lines before believing any of this:
#     = <N> GiB planned          (the whole plan, including the expert cache)
#     ds4: memory detail: ctx= prefill_cap= raw_kv_rows= compressed_kv_rows= backend=
#   109.16 GiB planned against the 116 GiB wired limit is why --ssd-streaming is
#   ON by default: without it the 67.76 GiB of weights plus 28.20 GiB of KV plus
#   21.86 GiB of context buffers is 117.8 GiB before any staging. Upstream supports
#   streaming for BF16 Qwen4 and keeps the vision encoder in memory and the n-grams
#   on disk (docs/SSD_STREAMING.md:11-14). STREAMING=0 is the resident experiment,
#   and the measured plan says it does not fit. The streamed run that produced these
#   numbers: 5.41 GiB static weights + 50.70 GiB expert cache + 3.00 GiB staging.
#
# THE CONTINUED LADDER IS OFF, AND THE ARITHMETIC IS WHY
#   --kv-cache-continued-interval-tokens N (upstream default 10000) writes an
#   aligned checkpoint every N tokens of a growing prompt, so one cold 1M rebuild
#   costs sum(k*N x KV) tokens of disk. At the measured 28.21 KiB/token, N=10000
#   means about 54.6M checkpoint tokens, roughly 1.5 TiB — sixteen times the 96 GiB
#   budget below, from one prompt. N=32768 means 17.3M tokens, about 476 GiB.
#   CONTINUED=0 disables it (the same conclusion start-qwen38-1m.sh reached for
#   Flash-Next). What still writes is the cold first-prompt save up to KV_COLD_MAX,
#   which is one checkpoint of about 28 GiB at 1M.
#   WHICH TREE THIS IS MATTERS: in the clean clone (~/repos/ds4-upstream) there is no
#   per-turn near-tail frontier at all, because that mechanism is ours (0 near-tail
#   hits upstream), so every restart there is a full rebuild. In THIS repo the frontier
#   IS present and stores every turn -- measured 2026-12-11 from the ported tree:
#   "kv cache stored ... reason=near-tail segments=1/1".
#   THE SIZE QUESTION, CORRECTED THE SAME NIGHT: there is no 16 GiB cap on a frontier.
#   C10 (owner ruling 2026-11-28) deleted the near-tail pool's separate ceiling, and the
#   store now runs one admission rule for every checkpoint -- "the store fills to
#   --kv-disk-space-mb and the exit order then frees room" (ds4_kvstore.c:2826-2831).
#   The only size guard is a single checkpoint larger than the whole budget (:2499). So
#   a 1M frontier at the measured 28.21 KiB/token is 28.2 GiB and FITS this profile's
#   96 GiB budget -- what is unproven is watching it write at depth, and what the
#   budget really buys is capacity: 96 GiB is about three such frontiers, so a fourth
#   deep conversation evicts the oldest by last read. A stale comment at
#   ds4_kvstore.c:1942-1944 still describes the deleted min(budget/8, 16 GiB) rule; the
#   admission path is the authority, not that comment.
#
# LOG LEVEL — info is the default here, and it now carries the rates (changed 2026-12-13)
#   Measured on the live log 2026-12-11: the INFO lines were `prompt done 21.562s` and
#   `finish=stop 36.454s`. Those are DURATIONS. The rates were printed only by the two
#   per-chunk lines, and both were gated at DEBUG by our own M26.1 log gate:
#     decode  "... decoding chunk=%.2f t/s avg=%.2f t/s %.3fs"      (ds4_server.c:13493)
#     prefill "... chunk %d/%d (%.1f%%) chunk=%.2f t/s avg=%.2f t/s %.3fs" (:14110)
#   So INFO gave you seconds you had to divide, and DEBUG gave you tokens per second as
#   it is measured — at the cost of volume: LOG_LEVELS.md measured 532 of 795 lines as
#   decode-chunk progress, so DEBUG is roughly 3x the log. That trade is gone: the two
#   turn lines now carry the rate themselves, so INFO answers "how fast was that turn"
#   and DEBUG is only for per-chunk forensics.
#     prompt done 0.869s prefill=397.05 t/s new=345 cached=40523
#     chat ctx=… gen=833 … finish=tool_calls 43.832s decode=38.51 t/s
#   `prefill=` is (tokens the engine actually processed)/(the prefill window), and
#   `new=`/`cached=` are its numerator and the work it did not have to do. `decode=` is
#   completion/(the decode window from `decode_t0`), never the request window — the
#   request window also holds the prefill and would print ~19 t/s for a turn the engine
#   decoded at 38. Owner ask 2026-12-13, with the per-token `decode batch count=1
#   elapsed=25 ms status=ok` line named as noise: that line is now DEBUG and prints only
#   when it carries information (count != 1, or a failed batch). DS4_LOG_LEVEL=… still
#   works as the env alias, and LOG_LEVEL=debug still turns the per-chunk band on.
#   The old TODO on this page asked for exactly this and noted that the code comment at
#   ds4_server.c:13490 claimed INFO already printed the rate. It did not; it printed
#   seconds. Both the comment and the behaviour are true now.
#   FIXED 2026-12-11 as part of this landing: upstream 68112aa parsed --log-level and
#   then FELL THROUGH into the rest of the option chain, so the loop refused its own
#   flag with "unknown option: --log-level" and exited 2. One `continue` in
#   ds4_server.c closes it (see the comment at that site); DS4_LOG_LEVEL worked all
#   along because it is handled above the loop. Proven on the rebuilt binary.
#
# ONE SERVER PER MACHINE — and the binary enforces it
#
#   ds4.c:63365 refuses to start while another ds4 process holds the lock, naming
#   its pid. That is what protects the 512k server that serves the agent. To move
#   the agent onto this model, stop that job first and fire the start detached:
#   the private restart runbook, outside this repo, or
#   JOB=512k ./ds4srv stop && JOB=qwen4-1m ./ds4srv start.
#
# AFTER STARTUP, READ THESE
#   grep -E "planned|memory detail|vision|encoder|mtp|qwen4-35b|listening|batched" on the log
#   curl -s localhost:${PORT}/v1/models      # should advertise qwen4-35b-a3b, -chat, -reasoner
#   ps -o rss= -p $(pgrep -f ds4-server) | awk '{printf "RSS %.1f GiB\n", $1/1048576}'
#   Sampling is the client's job. The card's numbers, from docs/QWEN4_35B.md:57-60:
#   thinking 1.0/0.95/20/0/0, non-thinking 0.7/0.80/20/0/1.5 (temp/top_p/top_k/min_p/presence).
#   M5 Max reference speeds, Q4 model, experts resident, n-grams on disk: prefill
#   1,832 t/s at an 8,192-token prompt, generate 69.2 t/s, 79.3 t/s with --mtp.

set -euo pipefail
cd "$(dirname "$0")"

MODEL="${MODEL-$HOME/gguf/Qwen4-35B-A3B-BF16.gguf}"
CTX="${CTX:-1048576}"
PROFILE="${PROFILE:-$(awk -v c="$CTX" 'BEGIN { if (c+0 >= 1048576) print "1m"; else if (c+0 >= 524288) print "512k"; else if (c+0 >= 262144) print "256k"; else printf "%dk", c/1024 }')}"
PORT="${PORT:-8080}"
# Behind the REQ-11 router the shim passes HOST=127.0.0.1 so the router is the only door.
HOST="${HOST:-0.0.0.0}"
SESSIONS="${SESSIONS:-1}"
KV_GB="${KV_GB:-96}"
# The store directory is per model, context and rope frame (R1, design §9.4) — the same
# layout start-qwen38-512k.sh builds, and for the same reason: the startup sweep deletes
# every checkpoint whose provenance frame is not its own (ds4_kvstore.c:1851), so two
# models in one directory destroy each other's stores. This file is 1M-native, so the
# frame is `native` (no YaRN) — see the rope note in the header.
KV_SLUG=$(basename "$MODEL" .gguf)
KV_FRAME=native
KV_DIR_DEFAULT="$HOME/.ds4/kv/$KV_SLUG-$CTX-$KV_FRAME"
KV_DIR="${KV_DIR:-$KV_DIR_DEFAULT}"
# Where this launcher's store lived before R1, for the one-time rename further down.
KV_LEGACY="$HOME/.ds4/kv-cache-qwen4-35b-$PROFILE"
# The path is asked for here so ./ds4srv never keeps a second copy of the rule.
if [ "${KV_PATH:-0}" = 1 ]; then echo "$KV_DIR"; exit 0; fi
# Inside ~/.ds4/kv the layout is not negotiable: pointing this run at another model's
# directory means the sweep deletes that store on startup.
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
CONTINUED="${CONTINUED:-0}"
PREFILL_CHUNK="${PREFILL_CHUNK:-8192}"
TOOL_IDS="${TOOL_IDS:-32768}"
STREAMING="${STREAMING-1}"
CACHE_EXPERTS="${CACHE_EXPERTS-}"
MTP="${MTP-1}"
MTP_DRAFT="${MTP_DRAFT-}"
MTP_TIMING="${MTP_TIMING-}"
WARM="${WARM-}"
VISION_FILE="${VISION_FILE-}"
TRACE="${TRACE-}"
WIRED_MIN_MB="${WIRED_MIN_MB:-118784}"
# debug = the per-chunk t/s lines (see the LOG LEVEL block above). info = turn summaries
# only, and those are DURATIONS with no rate. Empty = do not pass the flag at all.
LOG_LEVEL="${LOG_LEVEL:-info}"
EVICT="${EVICT:-read}"

# Which binary to run, in this order: an explicit DS4_BIN (the direct job exports it from
# ~/.ds4/serve/qwen4-1m/prod — see ds4srv cutover and docs/CUTOVER.md), then that prod
# pointer itself, then this repo's build. The middle step is what the router needed: its
# children are started by the shim through this launcher with no job wrapper to resolve the
# pointer, and measured 2026-12-12 a router child silently ran ./ds4-server while prod
# pointed at a different binary. Nothing refuses here, because this profile has no pointer
# yet and the repo build is the honest answer until it is cut over.
BIN="${DS4_BIN:-$HOME/.ds4/serve/qwen4-1m/prod}"
[ -x "$BIN" ] || BIN="./ds4-server"
[ -x "$BIN" ] || { echo "refusing: $BIN missing — run: make -j\$(sysctl -n hw.ncpu) CC=/usr/bin/clang" >&2; exit 1; }
if ! command -v codesign >/dev/null 2>&1 || ! codesign -v "$BIN" 2>/dev/null; then
  echo "refusing: $BIN does not verify (codesign -v is not silent)" >&2
  exit 1
fi
[ -f "$MODEL" ] || { echo "refusing: model not found: $MODEL" >&2; exit 1; }

# The model gate: this launcher is written for the 1M-native file. The Q4_K file
# works too (same geometry); anything else gets the wrong shape profile or the
# wrong rope frame and must not share this KV directory.
SIZE=$(stat -f%z "$MODEL")
case "$MODEL" in
  *Qwen4-35B-A3B*) : ;;
  *) echo "refusing: $MODEL is not a Qwen4-35B-A3B file. MODEL= to override the path," >&2
     echo "        but the ctx and KV assumptions below are this model's." >&2; exit 1 ;;
esac
if [ "$SIZE" -lt 60000000000 ]; then
  echo "refusing: $MODEL is $SIZE bytes — the Q4_K file is 66.3 GB and BF16 is 113.7 GB." >&2
  echo "        A truncated download is the usual cause; re-run download_model.sh to resume." >&2
  exit 1
fi

# The wired-limit gate. At 1M a low limit fails as an allocation or residency
# refusal inside a long prefill, not as a clean error at launch, so refuse early
# and print the fix. The limit does not survive a reboot.
WIRED=$(sysctl -n iogpu.wired_limit_mb 2>/dev/null || echo 0)
if [ "$WIRED_MIN_MB" != 0 ] && [ "$WIRED" -lt "$WIRED_MIN_MB" ]; then
  echo "refusing: iogpu.wired_limit_mb is $WIRED, this profile needs $WIRED_MIN_MB." >&2
  echo "        fix: sudo sysctl iogpu.wired_limit_mb=$WIRED_MIN_MB   (resets on reboot)" >&2
  echo "        knowingly bypass: WIRED_MIN_MB=0 $0" >&2
  exit 1
fi

# Disk gate: the KV budget plus the model file's page cache deserves headroom.
FREE_GB=$(df -g "$HOME" | awk 'NR==2 {print $4}')
if [ "$FREE_GB" -lt "$KV_GB" ]; then
  echo "refusing: KV_GB=$KV_GB but only ${FREE_GB} GiB is free on $HOME." >&2
  echo "        lower KV_GB, or free storage. The 105.91 GiB model file is mapped," >&2
  echo "        and macOS wants its own share of the disk for memory pressure." >&2
  exit 1
fi

ARGS=(--ctx "$CTX" -m "$MODEL" --port "$PORT" --host "$HOST" --cors)
[ "$SESSIONS" -ge 1 ] 2>/dev/null && ARGS+=(--batched-session "$SESSIONS")
[ "$MTP" = 1 ] && ARGS+=(--mtp)
[ -n "$MTP_DRAFT" ] && ARGS+=(--mtp-draft "$MTP_DRAFT")
[ -n "$MTP_TIMING" ] && ARGS+=(--mtp-timing)
[ "$STREAMING" = 1 ] && ARGS+=(--ssd-streaming)
[ -n "$CACHE_EXPERTS" ] && ARGS+=(--ssd-streaming-cache-experts "$CACHE_EXPERTS")
[ -n "$WARM" ] && ARGS+=(--warm-weights)
[ -n "$VISION_FILE" ] && ARGS+=(--vision "$VISION_FILE")
[ -n "$TRACE" ] && ARGS+=(--trace "$TRACE")
ARGS+=(--prefill-chunk "$PREFILL_CHUNK" --tool-memory-max-ids "$TOOL_IDS")
[ -n "$LOG_LEVEL" ] && ARGS+=(--log-level "$LOG_LEVEL")
ARGS+=(--kv-disk-dir "$KV_DIR" --kv-disk-space-mb "$((KV_GB * 1024))")
ARGS+=(--kv-cache-min-tokens "$KV_MIN_TOKENS" --kv-cache-cold-max-tokens "$KV_COLD_MAX")
ARGS+=(--kv-cache-continued-interval-tokens "$CONTINUED" --kv-cache-reject-different-quant)
# This tree carries the patch stack, so our flags are legal here (verified: the live
# 512k argv parses against this binary with zero unknown-option refusals, and CHECK=1
# re-proves it on every run). evict-order is ours (patch 0009/0012 family).
ARGS+=(--kv-cache-evict-order="$EVICT")
# Deliberately absent, and each absence is a fact:
#   --ngrams-in-ram             +38.15 GiB of wired set at 1M (measured plan 109.16 GiB)
#   --mtp-model                 the MTP layer is embedded (nextn_predict_layers = 1)
#   --vision                    the encoder is embedded; this flag only overrides it
#   YARN env                    the file is 1M-native, no scaling to ask for

banner() {
  echo "Qwen4-35B-A3B $PROFILE — ctx $CTX, sessions $SESSIONS, MTP $([ "$MTP" = 1 ] && echo on || echo off), vision embedded"
  echo "  model     $MODEL ($(awk -v s="$SIZE" 'BEGIN { printf "%.2f GiB", s/1073741824 }'))"
  echo "  binary    $BIN  $(shasum -a 256 "$BIN" | cut -c1-16)"
  echo "  kv store  $KV_DIR  budget ${KV_GB} GiB (min $KV_MIN_TOKENS, cold max $KV_COLD_MAX, ladder $CONTINUED)"
  echo "  experts   $([ "$STREAMING" = 1 ] && echo "streamed from SSD, automatic budget${CACHE_EXPERTS:+ ($CACHE_EXPERTS)}" || echo "fully resident — the gamble")"
  echo "  wired     ${WIRED} MB   free disk ${FREE_GB} GiB   http://127.0.0.1:${PORT}/v1/models"
  echo "  log       $([ -n "$LOG_LEVEL" ] && echo "--log-level $LOG_LEVEL" || echo "server default (no --log-level flag; see the LOG LEVEL block)")"
  echo
}

# SEAM GATE. The rule this implements: a stub proves the argument list, not that
# the argument list is legal, so this runs the real binary on the exact argv and
# asserts the refusal it gets is the single-instance lock and not a parser error.
# Argument parsing happens before ds4.c:63365 takes the lock, so the check stops there.
# **The gate holds the lock itself.** It used to depend on the server that serves the box
# holding the default lock file, and that precondition vanished when the router became
# the serving path — the shim gives each child its own DS4_LOCK_FILE, so nothing holds
# the default lock and this gate began mapping weights beside the running server
# (measured 2026-12-13: `Qwen BF16 n-grams: 38.15 GiB` from the gate, with a child at
# ~77 GiB resident on a 128 GiB box). A holder takes the lock first, so the candidate
# refuses at ds4.c:63452 by construction. A bad flag prints "unknown option" first and
# this fails.
if [ "${CHECK:-0}" = 1 ]; then
  banner
  OUT=$(mktemp)
  GATE_LOCK="${TMPDIR:-/tmp}/ds4-seam-$(basename "$0").lock"
  GATE_HELD="${TMPDIR:-/tmp}/ds4-seam-$(basename "$0").held"
  : > "$GATE_LOCK"; rm -f "$GATE_HELD"
  # The holder writes its sentinel only AFTER flock() returns, and the gate waits for that
  # file: without the handshake the candidate wins the race, takes the lock itself, and
  # maps the weights — measured on the first run of this version (2026-12-13).
  python3 -c 'import fcntl,sys,time
f = open(sys.argv[1], "a+"); fcntl.flock(f.fileno(), fcntl.LOCK_EX)
open(sys.argv[3], "w").write("held\n")
time.sleep(float(sys.argv[2]))' "$GATE_LOCK" 20 "$GATE_HELD" &
  HOLDER=$!
  trap 'kill "$HOLDER" 2>/dev/null' EXIT
  for _ in $(seq 1 100); do [ -s "$GATE_HELD" ] && break; sleep 0.1; done
  [ -s "$GATE_HELD" ] || { echo "SEAM INCONCLUSIVE — the lock holder never reported; refusing to run the candidate" >&2; kill "$HOLDER" 2>/dev/null || true; rm -f "$OUT"; exit 1; }
  DS4_LOCK_FILE="$GATE_LOCK" "$BIN" "${ARGS[@]}" >"$OUT" 2>&1 || true
  # `|| true` on both: this launcher runs under `set -euo pipefail`, and killing a holder
  # that already exited returns non-zero — which ended the script before the verdict.
  kill "$HOLDER" 2>/dev/null || true
  wait "$HOLDER" 2>/dev/null || true
  trap - EXIT
  if grep -qi "unknown option\|invalid.*value\|requires.*argument" "$OUT"; then
    echo "SEAM FAIL — the binary rejected the argv:" >&2
    grep -i "unknown option\|invalid.*value\|requires.*argument" "$OUT" | head -5 >&2
    rm -f "$OUT"; exit 1
  fi
  if grep -qi "already running" "$OUT"; then
    echo "SEAM OK — every flag accepted; the run stopped at the single-instance lock."
    rm -f "$OUT"; exit 0
  fi
  echo "SEAM INCONCLUSIVE — the binary got past the parser and did something else:" >&2
  head -5 "$OUT" >&2; rm -f "$OUT"; exit 1
fi

if [ "${DRY:-0}" = 1 ]; then
  banner
  printf '%q ' "$BIN" "${ARGS[@]}"
  echo
  exit 0
fi

banner
if [ "${FORCE:-0}" != 1 ] && pgrep -x ds4-server >/dev/null 2>&1; then
  echo "refusing: ds4-server is already running ($(pgrep -x ds4-server | tr '\n' ' '))." >&2
  echo "        The engine refuses too (ds4.c:63365). If that server is the one serving" >&2
  echo "        your agent, stop it deliberately — see the private restart runbook." >&2
  echo "        knowingly bypass: FORCE=1 $0" >&2
  exit 1
fi

# ---- one-time rename of the pre-R1 store into the per-model directory ----------
# Runs BEFORE any mkdir, because an un-moved store is identified by the new path being
# absent or EMPTY — and a read-only mode that mkdirs the target leaves an empty directory
# that reads as "already migrated", so the real store never moves and the box goes cold.
# Measured on this box 2026-12-12: CHECK=1 did exactly that. The read-only modes below
# therefore create nothing, and a rename rmdir's the empty target first (mv of a
# directory onto an existing directory nests it instead of renaming).
#
# A live server holds the old path open, and a cross-volume move is a copy of ~2 GiB or
# more rather than a rename, so both are refused rather than attempted. Worst case here
# is a cold store, never a lost one: the old directory stays exactly where it is.
if [ "${DRY:-0}" != 1 ] && [ "${CHECK:-0}" != 1 ] \
   && { [ ! -d "$KV_DIR" ] || [ -z "$(ls -A "$KV_DIR" 2>/dev/null)" ]; } \
   && [ -d "$KV_LEGACY" ] && [ "$KV_LEGACY" != "$KV_DIR" ]; then
  if pgrep -x ds4-server >/dev/null 2>&1; then
    echo "  ! REFUSING to move the store: a ds4-server is running and holds $KV_LEGACY"
    echo "  ! open. This run starts COLD on $KV_DIR. Stop the server first to keep it warm."
  elif [ "$(stat -f %d "$KV_LEGACY")" != "$(stat -f %d "$HOME/.ds4")" ]; then
    echo "  ! REFUSING to move the store: cross-device ($KV_LEGACY is on $(stat -f %d "$KV_LEGACY"),"
    echo "  ! ~/.ds4 on $(stat -f %d "$HOME/.ds4")). That would be a copy. Starting cold."
  else
    rmdir "$KV_DIR" 2>/dev/null || true   # a rename needs the name free; only ever empty here
    mkdir -p "$(dirname "$KV_DIR")"
    if mv "$KV_LEGACY" "$KV_DIR"; then
      echo "  store   moved $KV_LEGACY"
      echo "          -> $KV_DIR (rename, same volume, $(ls "$KV_DIR" | wc -l | tr -d ' ') files carried over)"
    else
      echo "  ! WARNING: could not move $KV_LEGACY; starting on the new path. Cold, not lost."
    fi
  fi
fi
# Read-only modes create nothing at all — see the note above.
if [ "${DRY:-0}" != 1 ] && [ "${CHECK:-0}" != 1 ]; then mkdir -p "$KV_DIR"; fi
echo "log it (the server writes stderr, so tee alone captures nothing):"
echo "  $0 >> ~/ds4-qwen4-$PROFILE.log 2>&1"
exec "$BIN" "${ARGS[@]}"
