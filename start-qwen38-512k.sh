#!/bin/bash
# Qwen3.8-Flash-Next launcher — the shared implementation for all three profiles.
#
#   YOU RUN ONE OF THESE THREE, NOT THIS FILE DIRECTLY:
#     ./start-qwen38-512k.sh        512K, ONE resident session   (this file)
#     ./start-qwen38-512k-2s.sh     512K, TWO resident sessions
#     ./start-qwen38-1m.sh          1M,  ONE resident session, wired-limit gated
#
#   The two other scripts set a few variables and exec this one. That is deliberate:
#   the guards below are the ones that keep this box from silently running an
#   unscaled rope frame or an unwired store, and three copies of them drift apart.
#   Profile defaults this file sets: CTX=524288 YARN=2.0 SESSIONS=1 KV_GB=240
#   MTP_DRAFT=2 MTP_PREFILL=off WARM=--warm-weights CONTINUED=131072. Vision is on.
#
#   Overrides you may pass as environment, any of them:
#     CTX= YARN= SESSIONS= PORT= KV_GB= KV_DIR= MODEL= MMPROJ= WARM= CONTINUED=
#     MTP_DRAFT= MTP_TIMING= MTP_FLAG= MTP_PREFILL= EVICT= WIRED_MIN_MB= PROFILE=
#   Examples:
#     MMPROJ= ./start-qwen38-512k.sh          text only, no vision tower
#     MTP_FLAG= ./start-qwen38-512k.sh        no speculation at all
#     WARM= ./start-qwen38-512k.sh            more headroom, slower first turn
#
# SPECULATION — what is on here, and what turning the knob further does
#   --mtp-draft N means "maximum autoregressive MTP draft tokens" and defaults to 1
#   (./ds4-server --help runtime; clamped to 16 at ds4.c:73830). With 1 the engine
#   stops after the first draft, and the server's batched verify stays off because
#   qwen4_batch_mtp requires draft > 1 (ds4_server.c:17415). So 2 is the setting that
#   turns the batched path on. Measured on this box: 43.78 t/s mean over 30 turns at
#   ctx 321-354k and 45.31 over 7 turns at 357-367k, against 38.6 at 250-257k on the
#   old single-draft path — roughly +13% to +17% while running deeper. (I first
#   published +22% from a 7-turn slice of one run; the full sample gives +13%.)
#   DO NOT BOTHER WITH --mtp-draft 3 ON THIS PATH. The batched loop never reads
#   mtp_draft_tokens again after the > 1 test: it commits 1 or 2 rows only
#   (ds4.c:83917, :83929) and stores exactly one pending draft per session (:84001).
#   Depth 3 exists on the NON-batched path only (ds4_server.c:15386 ->
#   ds4_session_qwen4_spec_cycle, ds4.c:77638), where qwen4_spec_depth() (:77604)
#   already picks 2 or 3 by itself and does not read the flag. Its own comment gives
#   the economics: the second draft accepts at ~0.6 on general prose, which does not
#   cover the wider cycle, and ~0.95+ on deterministic continuations for +10-20%.
#   There is no other speculator to stack on top of MTP. DSpark needs a separate
#   support GGUF that exists only for DeepSeek V4 Flash and V4.1, and "the two are
#   not stacked" (docs/SPECULATIVE_DECODING.md:37); split-KV self-speculation returns
#   false under __APPLE__ (ds4.c:18930). The "native BF16 n-grams" in the Qwen GGUF
#   are Engram embedding tables read from disk, not a drafter.
#   TWO SPECULATION PATHS, and only one of them prints per step:
#     --batched-session >= 1 -> qwen4_batch_mtp (ds4_server.c:15407). This is the
#       default. It prints NOTHING per step; its readout is the shutdown line
#       "Qwen3.8 mtp: N verify cycles, M first drafts accepted (%)" — first draft
#       only. Readings taken on this box: 87.0% over 13,962 cycles, 85.4% over
#       17,206, 82.1% over 50,803. Acceptance moves with the content.
#     SESSIONS=0 -> no --batched-session, batched_mode false, and DS4_MTP_TIMING=1
#       prints "ds4: mtp timing micro drafted= committed= ... total=..ms" per step.
#   Extra knobs with no rebuild: DS4_MTP_CONF_LOG, DS4_MTP_SPEC_LOG,
#   DS4_MTP_MIN_MARGIN (overrides --mtp-margin, default 3), DS4_MTP_STRICT,
#   DS4_MTP_BATCH_VERIFY, DS4_MTP_SPEC_DISABLE (kill switch). A batched verify
#   reorders floating-point reductions, so replies need not reproduce token for
#   token against the single-draft path.
#
#   MTP_PREFILL=on exports DS4_QWEN4_MTP_PREFILL=on. Default is off, measured
#   (see the MEASURED block below). It makes prompt prefill prepare the MTP
#   predictor's own K/V and indexer history. The engine default is
#   "auto", which resolves to the ssd-streaming flag (ds4.c:1123) and is therefore
#   OFF on this resident-weights box, where prefill instead "initializes those cache
#   rows to zero" (docs/SPECULATIVE_DECODING.md:139). The docs say preparing it "can
#   improve draft acceptance for long generations"; the resolver's own comment warns
#   it "costs prefill time", and on resident weights no disk-read saving offsets
#   that. Nothing prints when it acts, so the only readout is the shutdown
#   acceptance line — compare it against 82.1% over 50,803 cycles, the last run
#   before it was turned on.
#
#   MEASURED 2026-11-28, same box, same store, on AC, flag is the only delta:
#   cold rebuilds with the flag ON ran 461 t/s (156,961 tokens) and 497 t/s
#   (233,231 tokens); with it OFF, 303,981 tokens rebuilt at median 750 and peak
#   1310 t/s, and 255,633 tokens at 918 t/s. So it costs roughly 1.5-2x of prompt
#   throughput. No acceptance line for a flag-ON run has ever been captured, so
#   there is no evidence of payoff. That is why the default is off.
#
# WHY YaRN 2.0 AT 512K AND 4.0 AT 1M
#   The model card: "natively supports context lengths of up to 262,144 tokens ...
#   if the typical context length for your application is 524,288 tokens, it would be
#   better to set factor as 2.0." For 1M the card prescribes yarn factor 4.0 over
#   original_max_position_embeddings 262144. YaRN here is static (ds4.c:7086-7114,
#   beta_fast 32 / beta_slow 1, mscale 0.1*ln(f)+1), which is what every open-source
#   framework ships, and the card warns it costs some quality on short text. Native
#   context is 262,144, read out of the GGUF: qwen4exp.context_length = 262144.
#
# MEMORY — extrapolated from two measured points on THIS box, not from the card
#   Anchor A  ctx 262,144: KV 8.33, workspace 11.68, model 69.73 => plan 89.74,
#            RSS 84.9 measured.   Anchor B ctx 393,216: KV 12.50, workspace 13.68.
#   KV is linear in rows by construction (raw rows = ctx, compressed rows = ctx/4 + 1,
#   ds4.c:60277), so 8.33 GiB x ctx/262144 is exact. The 16 KiB/token workspace slope
#   is a two-point extrapolation — the server's own "context buffers" line is truth.
#   At 524,288: 16.66 + 15.68 + 69.73 = ~102 GiB planned. Wired limit here is
#   iogpu.wired_limit_mb=118784 (116 GiB); RAM 128 GiB.
#   THE PLAN IS PESSIMISTIC BY ABOUT 14 GiB ON THIS MODEL, and that is what makes two
#   slots possible: the 512k plan says ~119 GiB for 2 slots (over the 116 GiB limit),
#   yet a 2-slot run measured RSS 77.0 GiB on 2026-11-26. Read the plan as a warning,
#   not a verdict, and watch RSS: ps -o rss= -p $(pgrep -f ds4-server).
#
# KV DISK TIER — read this before you call a restart slow
#   1. Each model+context+rope-frame triple owns ONE directory under ~/.ds4/kv/, and
#      the layout is the isolation mechanism (R1, design §9.4). Since patch 0020 the
#      checkpoint header carries a 24-bit provenance frame id (rope table, mscale,
#      native ctx, model, quant, ctx, model-file shape) and the server sweeps the
#      directory at startup, deleting anything that is not its own — so two profiles
#      pointed at one directory do not merely go cold, they DELETE each other's
#      stores. Read the "kv cache sweep" line: "removed=0 kept=N" means the profile
#      is unchanged.
#   2. One budget, one exit order (owner ruling 2026-11-28, patch 0009). Every
#      checkpoint, the per-turn frontier included, is admitted against the whole
#      --kv-disk-space-mb and nothing else: the retired near-tail sub-share
#      (min(budget/8, 16 GiB x sessions)) and its 2 x sessions file cap are gone, so
#      there is no "evicted reason=near-tail-bound" line any more and no frontier is
#      refused because a pool was full. The store fills to KV_GB and then evicts the
#      checkpoint read back longest ago; EVICT=write switches the order to the one
#      written longest ago. A checkpoint costs 113.6 MiB + ~33.3 KiB per token, so at
#      KV_GB=240 the store holds roughly 7 million checkpoint-tokens before it starts
#      evicting, spread over whatever conversations are live.
#   3. The mid-prefill ladder is expensive at this size: at the usual 32,768 interval
#      a single cold rebuild writes ~4.46M checkpoint tokens = ~145 GiB. The default
#      here is 131,072 (four rungs, ~43 GiB). 0 disables it (ds4_kvstore.c:798).
#
# Only ONE ds4-server runs on this machine. Never start a profile alongside another.

set -euo pipefail
cd "$(dirname "$0")"

PROFILE="${PROFILE:-512k}"
CTX="${CTX:-524288}"
YARN="${YARN:-2.0}"
PORT="${PORT:-8080}"
# Behind the REQ-11 router the shim passes HOST=127.0.0.1: the router must be the only
# door, or a client that learns the child's port skips the queue and the refusal.
# Standalone (the default) stays 0.0.0.0 so peers on the tailnet still reach it.
HOST="${HOST:-0.0.0.0}"
SESSIONS="${SESSIONS:-1}"
KV_GB="${KV_GB:-240}"
# Which checkpoint leaves when the store reaches KV_GB. read = the one read back
# longest ago (the standing rule, and the one that protects a conversation you keep
# returning to, because a load re-stamps its file). write = the one written longest
# ago, ignoring reads. Neither is a clock rule: the bytes are what trigger eviction.
case "${EVICT:-read}" in
  read|write) EVICT="${EVICT:-read}" ;;
  *) echo "refusing: EVICT=$EVICT — use read or write" >&2; exit 1 ;;
esac
MODEL="${MODEL:-$HOME/repos/ds4/gguf/Qwen3.8-Flash-Next-Q4.gguf}"
MMPROJ="${MMPROJ-$HOME/repos/ds4/gguf/mmproj-Qwen3.8-Flash-Next-Q8_0.gguf}"
MTP_DRAFT="${MTP_DRAFT:-2}"
# Off by default: the per-step lines exist only on the non-batched path (see header),
# so with SESSIONS >= 1 this env buys silence and adds clock reads to that path only.
MTP_TIMING="${MTP_TIMING:-0}"
MTP_PREFILL="${MTP_PREFILL:-off}"
# Built as an array so the words cannot split on a path or a value with a space.
if [ -n "${MTP_FLAG:-}" ]; then
  MTPARGS=($MTP_FLAG)                       # caller-supplied, deliberately word-split
else
  MTPARGS=(--mtp --mtp-timing --mtp-draft "$MTP_DRAFT")
fi
WARM="${WARM---warm-weights}"
# THE LADDER: one checkpoint every N tokens INSIDE a long prompt, on the key a restore can reach.
# CONTINUED=0 turns it off. This is the same flag the retired kind used; what changed is the key
# (docs/KV_CHECKPOINT_FORMAT.md §21.2, owner ruling 2026-12-14: "just if we can implement the
# functionality in the new key", "it should be parameterized", "64k is probably a good default").
#   65,536 = 64 x 1024 = two 32,768-token ranges, so every rung lands on a range boundary and
#   shares its row files with the frontier. The old 512k default was 131,072 (128 x 1024); the
#   upstream code default is 10,000, which is far too small to be usable.
#   WHY IT IS CHEAP NOW: a rung finds a donor, so the store carries the ranges it already has
#   instead of writing them again. The old decode-keyed ladder never found one -- measured
#   segments=8/8, 8,532 MiB and 19,590.1 ms for one rung at 262,144 tokens on 2026-12-13.
#   WHY IT IS WORTH IT: a fork or an interrupt lands on the last rung instead of the last
#   finished turn, and a rung is no longer eaten by the retire rule (protected from retirement,
#   still evictable for room). Priced on this store: +4.40 GiB at 65,536, and the rebuild that
#   cost 677.8 s on 2026-12-13 lands at ~264 s.
#   Cost per conversation: one state segment (~115 MiB) per rung, so a 512k conversation holds
#   about 8 of them.
CONTINUED="${CONTINUED:-65536}"
# 0 = warn only. The 1M profile raises this to a hard gate.
WIRED_MIN_MB="${WIRED_MIN_MB:-0}"
# ---- the checkpoint store: one directory per model, context and rope frame ------
# The store is not shared, and since R1 that is a layout fact rather than a launcher
# convention. The path is:
#
#   ~/.ds4/kv/<model-file>-<ctx>-<frame>/      frame = yarn<factor>, or native at 1.0
#
# Why the model FILE name and not the model id: the name carries the quantization
# (…-Q4, …-BF16), and quantization is one of the bytes in the checkpoint's provenance
# frame. Two quants of one model are two frames, so they must be two stores.
# Why the rope frame is in the name: a factor change at the same ctx is the same
# destructive case in a different costume — the sweep would delete the other run's
# checkpoints on startup. Keying on all three means no two runs can share one
# directory, which is what the guard below can no longer do on its own.
KV_SLUG=$(basename "$MODEL" .gguf)
KV_FRAME=$(awk -v y="$YARN" 'BEGIN { if (y+0 > 1.0) printf "yarn%g", y+0; else printf "native" }')
KV_DIR_DEFAULT="$HOME/.ds4/kv/$KV_SLUG-$CTX-$KV_FRAME"
KV_DIR="${KV_DIR:-$KV_DIR_DEFAULT}"

# The directory this launcher wrote before R1, so the one-time rename below can find
# it. Kept as the old factor-derived rule on purpose: it is what is actually on disk.
case "$(awk -v y="$YARN" 'BEGIN { printf "%.1f", y+0 }')" in
  1.0|0.*) KV_LEGACY="$HOME/.ds4/kv-cache" ;;
  2.0)     KV_LEGACY="$HOME/.ds4/kv-cache-512k" ;;
  4.0)     KV_LEGACY="$HOME/.ds4/kv-cache-1m" ;;
  *)       KV_LEGACY="$HOME/.ds4/kv-cache-yarn$(awk -v y="$YARN" 'BEGIN { printf "%g", y }')" ;;
esac

# The store path, asked for rather than duplicated. ./ds4srv status|jobs|doctor read it
# from here, so the directory has one owner; a second copy of the rule in the control
# script is how a status line ends up pointing at a store nobody writes to.
if [ "${KV_PATH:-0}" = 1 ]; then echo "$KV_DIR"; exit 0; fi

# ---- guards ---------------------------------------------------------------------
# Inside the per-model root the layout is not negotiable: a hand-set KV_DIR there that
# is not this run's own directory means the startup sweep deletes another model's store
# on start. Outside that root you are on your own, which is what a deliberate A/B needs.
if [ "$KV_DIR" != "$KV_DIR_DEFAULT" ]; then
  case "$KV_DIR" in
    "$HOME"/.ds4/kv/*)
      if [ "${KV_DIR##*/}" != "$(basename "$KV_DIR_DEFAULT")" ]; then
        echo "refusing: KV_DIR=$KV_DIR is not this run's store directory." >&2
        echo "          this run is $(basename "$KV_DIR_DEFAULT"); the sweep would delete" >&2
        echo "          whatever else lives in the directory you named. Either:" >&2
        echo "            leave KV_DIR unset, or" >&2
        echo "            KV_DIR=<a path outside ~/.ds4/kv> for a deliberate experiment" >&2
        exit 1
      fi ;;
  esac
fi
# Above native you must carry a real factor, or you silently degrade past 262k.
if awk -v c="$CTX" -v y="$YARN" 'BEGIN { exit !(c+0 > 262144 && y+0 <= 1.0) }'; then
  echo "refusing: ctx $CTX > native 262144 with YARN=$YARN — would silently degrade past 262k" >&2
  exit 1
fi
# A native run must not carry a factor, or its checkpoints are indistinguishable.
if awk -v c="$CTX" -v y="$YARN" 'BEGIN { exit !(c+0 <= 262144 && y+0 > 1.0) }'; then
  echo "refusing: ctx $CTX is native but YARN=$YARN > 1 — that writes a foreign rotary frame into $KV_DIR" >&2
  exit 1
fi
# Never let two rope frames share one legacy directory. Since R1 the default is never
# one of these, so this guard now only catches a hand-set KV_DIR aimed at an old shared
# store — which is exactly the case the sweep punishes by deleting.
for other in "$HOME/.ds4/kv-cache" "$HOME/.ds4/kv-cache-512k" "$HOME/.ds4/kv-cache-1m"; do
  if [ "$KV_DIR" = "$other" ]; then
    case "$other" in
      *kv-cache-512k) want="2.0" ;;
      *kv-cache-1m)   want="4.0" ;;
      *)              want="1.0 (native)" ;;
    esac
    if [ "$want" != "$YARN" ] && ! awk -v y="$YARN" -v w="$want" 'BEGIN { exit !(y+0 == w+0) }'; then
      echo "refusing: KV_DIR=$KV_DIR belongs to the factor-$want frame; this run is factor $YARN" >&2
      echo "          leave KV_DIR at its default, or point it at a directory no other profile writes" >&2
      exit 1
    fi
  fi
done
[ -f "$MODEL" ] || { echo "refusing: model not found: $MODEL" >&2; exit 1; }
[ -z "$MMPROJ" ] || [ -f "$MMPROJ" ] || { echo "refusing: mmproj not found: $MMPROJ (use MMPROJ= for text only)" >&2; exit 1; }

# ---- environment the engine needs ----------------------------------------------
# The factor must reach the engine through the environment, or the engine keeps the
# native rotary frame and only WARNS ("context ... exceeds the native 262144 tokens",
# ds4.c:60279) and carries on. That export was missing when this script was first
# written on 2026-11-26: the warning fired and the profile ran 524288 with native
# rope. The backstop at the bottom of this file makes that impossible to repeat.
if awk -v y="$YARN" 'BEGIN { exit !(y+0 > 1.0) }'; then export DS4_QWEN4_YARN_FACTOR="$YARN"; fi
if [ "$MTP_TIMING" != "0" ]; then export DS4_MTP_TIMING=1; fi
if [ "$MTP_PREFILL" = "on" ] || [ "$MTP_PREFILL" = "1" ]; then
  export DS4_QWEN4_MTP_PREFILL=on
elif [ "$MTP_PREFILL" = "off" ] || [ "$MTP_PREFILL" = "0" ]; then
  export DS4_QWEN4_MTP_PREFILL=off
else
  echo "refusing: MTP_PREFILL=$MTP_PREFILL — use on, off, or auto" >&2
  exit 1
fi

# ---- memory and the wired limit -------------------------------------------------
WIRED=$(sysctl -n iogpu.wired_limit_mb 2>/dev/null || echo 0)
WIREDBG=$(awk -v w="$WIRED" 'BEGIN { printf "%.0f", w / 1024.0 }')
KVGIB=$(awk -v c="$CTX" -v n="$SESSIONS" 'BEGIN { printf "%.2f", 8.33 * c / 262144.0 * n }')
KVSLOT=$(awk -v c="$CTX" 'BEGIN { printf "%.2f", 8.33 * c / 262144.0 }')
WSGIB=$(awk -v c="$CTX" 'BEGIN { printf "%.2f", 11.68 + (16.0/1048576.0) * (c - 262144.0) }')
PLAN=$(awk -v kv="$KVGIB" -v ws="$WSGIB" 'BEGIN { printf "%.1f", 69.73 + kv + ws }')

if [ "${WIRED_MIN_MB:-0}" -gt 0 ] && [ "${WIRED:-0}" -lt "$WIRED_MIN_MB" ]; then
  NEEDGIB=$(awk -v m="$WIRED_MIN_MB" 'BEGIN { printf "%.0f", m / 1024.0 }')
  echo "refusing: profile $PROFILE needs the GPU wired limit at ${NEEDGIB} GiB or higher." >&2
  echo "          iogpu.wired_limit_mb is ${WIRED} MiB (${WIREDBG} GiB). This box has 128 GiB of RAM." >&2
  echo "          Raise it, then run this again. It does NOT survive a reboot:" >&2
  echo "            sudo sysctl iogpu.wired_limit_mb=${WIRED_MIN_MB}" >&2
  echo "          Check it took:  sysctl -n iogpu.wired_limit_mb" >&2
  exit 1
fi

# ---- argv -----------------------------------------------------------------------
VISION=()
[ -n "$MMPROJ" ] && VISION=(--vision "$MMPROJ")
# SESSIONS=0 omits --batched-session entirely, which sets batched_mode false
# (ds4_server.c:17356) and moves speculation onto the engine path that prints.
BATCH=()
[ "$SESSIONS" -gt 0 ] && BATCH=(--batched-session "$SESSIONS")
WARMARGS=()
[ -n "$WARM" ] && WARMARGS=("$WARM")

echo "ds4 $PROFILE: ctx=$CTX yarn=$YARN sessions=$SESSIONS kv=${KV_GB}GiB dir=$KV_DIR port=$PORT"
echo "         model=$(basename "$MODEL") mmproj=$([ -n "$MMPROJ" ] && basename "$MMPROJ" || echo "text only")"
echo "         mtp='${MTPARGS[*]}' mtp_prefill=$MTP_PREFILL warm='${WARM:-none}' continued=$CONTINUED"
if [ "$SESSIONS" -gt 0 ]; then
  echo "         speculation path: qwen4_batch_mtp (batched verify) — per-step lines NOT printed"
else
  echo "         speculation path: engine multi-draft — DS4_MTP_TIMING=1 prints per-step lines"
fi
awk -v kv="$KVGIB" -v kvs="$KVSLOT" -v n="$SESSIONS" -v ws="$WSGIB" -v p="$PLAN" -v w="$WIREDBG" -v g="$KV_GB" -v e="$EVICT" 'BEGIN {
  printf "         plan %.1f GiB = 69.73 model + %.2f KV (%.2f per slot x %s) + %.2f workspace\n", p, kv, kvs, n, ws
  printf "         wired limit %s GiB -> headroom %.1f GiB   (plans run ~14 GiB pessimistic here)\n", w, w - p
  printf "         checkpoint store %s GiB, one budget for every checkpoint, evict=%s; a frontier costs ~33 KiB/token\n", g, e }'
if awk -v p="$PLAN" -v w="$WIREDBG" 'BEGIN { exit !(w > 0 && p + 4 > w) }'; then
  echo "         ! The plan meets or exceeds the wired limit. Measured RSS on this model runs"
  echo "         ! ~14 GiB under plan, so this may still work — watch it: ps -o rss= -p \$(pgrep -f ds4-server)"
fi
if [ "${WIRED:-0}" -eq 0 ]; then
  echo "         WARNING: iogpu.wired_limit_mb is unset (macOS default ~96 GiB). Raise it (resets on reboot):"
  echo "           sudo sysctl iogpu.wired_limit_mb=118784"
fi
# ---- one-time rename of the pre-R1 store into the per-model directory ----------
# NOTE the order: this block runs BEFORE any mkdir, because "the new path does not
# exist yet" is the condition that identifies an un-moved store. Creating the
# directory first would make the move unreachable.
#
# And "does not exist" is not enough on its own: a read-only mode that mkdirs the target
# would leave an EMPTY directory behind, an empty directory reads as "already migrated",
# and the real store then never moves — a cold 240 GiB store caused by a gate that was
# only looking. So the condition is absent-OR-empty, and the read-only modes below do not
# create anything at all. Measured here 2026-12-12: CHECK=1 created exactly that empty
# directory, and the test is what caught it.
# The store is a cache, so getting this wrong is not destructive — but getting it wrong
# costs the warm 240 GiB you already have, so the order is guarded rather than trusted:
#   * the OLD path is held open by a running server, so a move while one is up is out
#     of the question — and the move must happen BEFORE the first start on the new
#     path, or that start opens an empty directory and everything rebuilds (G11);
#   * DRY / CHECK / KV_PATH are read-only modes and never touch data;
#   * a rename is one step only on the same volume — across volumes it is a 240 GiB
#     copy, so the device ids are compared and a cross-device move is refused, not
#     attempted, rather than filling the disk mid-restart.
if [ "${DRY:-0}" != 1 ] && [ "${CHECK:-0}" != 1 ] \
   && { [ ! -d "$KV_DIR" ] || [ -z "$(ls -A "$KV_DIR" 2>/dev/null)" ]; } \
   && [ -d "$KV_LEGACY" ] && [ "$KV_LEGACY" != "$KV_DIR" ]; then
  if pgrep -x ds4-server >/dev/null 2>&1; then
    echo "         REFUSING to move the store: a ds4-server is running (pid $(pgrep -x ds4-server | tr '\n' ' '))"
    echo "         and it holds $KV_LEGACY open. The store is NOT moved and this run will"
    echo "         start COLD on $KV_DIR. To keep it warm: stop the server, then start again."
  elif [ "$(stat -f %d "$KV_LEGACY")" != "$(stat -f %d "$HOME/.ds4")" ]; then
    echo "         REFUSING to move the store: $KV_LEGACY is on device $(stat -f %d "$KV_LEGACY")"
    echo "         and ~/.ds4 is on $(stat -f %d "$HOME/.ds4") — that would be a copy, not a rename."
    echo "         This run starts COLD on $KV_DIR. Move it yourself when you meant to."
  else
    rmdir "$KV_DIR" 2>/dev/null || true   # the empty directory is not data; a rename needs the name free
    mkdir -p "$(dirname "$KV_DIR")"
    if mv "$KV_LEGACY" "$KV_DIR"; then
      echo "         store: moved $KV_LEGACY"
      echo "                -> $KV_DIR (rename, same volume, $(ls "$KV_DIR" | wc -l | tr -d ' ') files carried over)"
    else
      echo "         WARNING: could not move $KV_LEGACY to $KV_DIR; starting on the new path anyway."
      echo "         The old store is untouched, so this is cold, not lost."
    fi
  fi
fi
# A read-only mode never creates the store directory: an empty directory left behind by
# a gate is indistinguishable from a migrated store, and would block the move above.
if [ "${DRY:-0}" != 1 ] && [ "${CHECK:-0}" != 1 ]; then mkdir -p "$KV_DIR"; fi
if ls "$KV_DIR"/*.kv >/dev/null 2>&1; then
  echo "         NOTE: $KV_DIR already holds checkpoints. Since patch 0020 the server sweeps them"
  echo "         at startup and deletes any file whose version, payload ABI or provenance frame"
  echo "         (rope table, model, quant, ctx, model-file shape) is not its own, so a foreign-"
  echo "         frame file can no longer be loaded. Read the 'kv cache sweep' line."
  echo "         To delete nothing this run: --kv-cache-reject-different-quant=off (report only)."
fi
echo
echo 'VERIFY AFTER START:'
echo '  1. the memory line reads KV per slot and the plan clears the wired limit'
echo '  2. no "context ... exceeds the native 262144 tokens" warning (that means YaRN did not take)'
echo '  3. sweep line: "removed=0 kept=N" on a restart of the same profile. Anything removed means'
echo '     the directory or the profile changed — read the reason= on each per-file line.'
echo '  4. first turn after a restart: a "kv cache hit text" line then a SHORT prefill (measured'
echo '     ctx=353953..355882:1929 prompt done 4.631s, and tokens=159959 load=538.1 ms).'
echo '  5. rate: quote 50-57 t/s only for the FIRST MINUTE after an idle gap or a restart. The'
echo '     same server sustains 30-36 t/s through a long turn. Both are true — 2026-11-27 killed'
echo '     the game-tenant, power-cap, thermal and depth explanations with measurements; what is'
echo '     left is the GPU clock, which swings 715-1453 MHz on this workload and cannot be locked'
echo '     on macOS. Use tools/decode-probe.py for any before/after comparison.'
echo '  6. speculation on the batched path prints NOTHING per step. Its readout is the shutdown'
echo '     line "Qwen3.8 mtp: N verify cycles, M first drafts accepted (%)" — first draft only.'
echo '     For per-step drafted=/committed= ms lines you need SESSIONS=0 MTP_TIMING=1.'
echo
echo "log it (server writes stderr, so tee alone captures nothing): ./start-qwen38-${PROFILE}.sh >> ~/ds4-${PROFILE}.log 2>&1"
echo 'watch memory:   ps -o rss= -p $(pgrep -f ds4-server) | awk '"'"'{printf "RSS %.1f GB\n", $1/1048576}'"'"''
echo 'watch routing:  grep -E "KV disk cache|kv cache sweep|context buffers|kv cache (hit|stored|evicted|refused)|exceeds the native"'
echo 'watch mtp:      grep -E "Qwen3.8 mtp|mtp timing|mtp conf|mtp spec miss" ~/ds4-'"$PROFILE"'.log | tail -20'
echo 'measure decode: ./tools/decode-probe.py --reps 3 --max-tokens 512 --gap 20'
echo
echo 'sampling is the client'"'"'s job (the server takes temperature from each request).'
echo 'model card, thinking mode: temperature 1.0 top_p 0.95 top_k 20 min_p 0 presence_penalty 0 repetition_penalty 1'
echo 'model card, instruct mode: temperature 0.7 top_p 0.80 top_k 20 min_p 0 presence_penalty 1.5 repetition_penalty 1'

# Backstop: never start a YaRN-sized context without the factor in the environment.
if awk -v c="$CTX" 'BEGIN { exit !(c+0 > 262144) }' && [ -z "${DS4_QWEN4_YARN_FACTOR:-}" ]; then
  echo "refusing: DS4_QWEN4_YARN_FACTOR is unset — ctx $CTX would run past the native 262144" >&2
  echo "          with no rotary scaling, which is a silent quality loss, not an error" >&2
  exit 1
fi

# THE ARGV, in one place, and three ways to use it.
#   DRY=1    print it and start nothing
#   CHECK=1  hand it to the real binary and assert the parser accepted every flag
#   default  exec it
# One site builds the words, so the seam gate cannot drift from what the server runs.
# CHECK=1 is the gate this box needed on 2026-11-28, when a launcher passed
# --kv-cache-evict-order=read as two words and the server refused its own flag at
# startup: every gate short of the real binary passed, because a stub echo proves the
# argument list and not that the argument list is legal. Argument parsing happens
# before the single-instance lock (ds4.c:63365), so the gate runs the real argv against
# the real binary and stops at the lock — it loads nothing and binds nothing **because
# it holds the lock itself** (see the CHECK block below). Since 2026-12-12 the serving
# child holds its own per-alias lock, not the default one, so "the server that serves
# this agent" no longer protects this gate; the holder does.
# Which binary to run, in this order: an explicit DS4_BIN (the direct job exports it from
# ~/.ds4/serve/512k/prod — see ds4srv cutover and docs/CUTOVER.md), then that prod pointer
# itself, then this repo's build. The middle step is what the router needed: its children
# are started by the shim through this launcher with no job wrapper to resolve the pointer,
# and measured 2026-12-12 a router child silently ran ./ds4-server — the repo build — while
# prod pointed at a different binary. The pointer is the governance for the profile, so a
# child behind the router has to read the same pointer the direct job reads.
BIN="${DS4_BIN:-$HOME/.ds4/serve/512k/prod}"
[ -x "$BIN" ] || BIN="./ds4-server"
CMD=("$BIN"
  --ctx "$CTX"
  ${BATCH[@]+"${BATCH[@]}"}
  --port "$PORT" --host "$HOST" --cors
  -m "$MODEL"
  ${VISION[@]+"${VISION[@]}"}
  ${MTPARGS[@]+"${MTPARGS[@]}"}
  ${WARMARGS[@]+"${WARMARGS[@]}"}
  --prefill-chunk 8192
  --tool-memory-max-ids 32768
  --kv-disk-dir "$KV_DIR"
  --kv-disk-space-mb "$((KV_GB * 1024))"
  --kv-cache-min-tokens 4096
  --kv-cache-cold-max-tokens "$CTX"
  --kv-cache-continued-interval-tokens "$CONTINUED"
  --kv-cache-evict-order="$EVICT"
  --kv-cache-reject-different-quant)

if [ "${CHECK:-0}" = 1 ]; then
  OUT=$(mktemp)
  # THE GATE HOLDS ITS OWN LOCK. It used to rely on whoever served the box holding the
  # default lock file, and that precondition disappeared when the router became the
  # serving path: the shim gives every child its own DS4_LOCK_FILE, so nothing holds the
  # default lock and this gate mapped 69.73 GiB of tensor pages beside the running server
  # (measured 2026-12-13 — it printed `warming mapped tensor pages: 69.73 GiB` and then
  # `SEAM INCONCLUSIVE`). On a 128 GiB box with a child already at ~77 GiB that is the
  # memory-pressure failure class of 2026-12-11, invited by the gate itself.
  # Now a holder takes the lock first, so the candidate stops at ds4.c:63452 by
  # construction, whatever else is or is not running.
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
  DS4_LOCK_FILE="$GATE_LOCK" "${CMD[@]}" >"$OUT" 2>&1 || true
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
  printf '%q ' "${CMD[@]}"
  echo
  exit 0
fi

exec "${CMD[@]}"
