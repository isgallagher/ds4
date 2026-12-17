#!/usr/bin/env bash
# build-router.sh — build the REQ-11 router+shim executable (ADR-004).
#
# What it produces: one executable, `ds4-router`, that is llama.cpp's router in
# router mode and our shim in child mode (the router spawns its own executable,
# so one binary is both — see ds4_shim.cpp).
#
# Governance, the same ritual build.sh runs for ds4 (ADR-001 applied to the second
# upstream): llama.cpp is pinned by LLAMA_CONTRACT_REF and is NEVER edited. The
# acceptance line is `git -C $LLAMA_SRC status --porcelain` empty before and after
# this script (ADR-004). Our code is one file: ds4_shim.cpp.
#
# Toolchain fact measured 2026-12-11 (gap G12): the nix clang on PATH fails their
# build (CF_ENUM in CoreFoundation, -Welaborated-enum-base) — the same class as
# ds4's residency-API failure. So we pass /usr/bin/clang and /usr/bin/clang++.
# Measured cost on this box: configure 7 s, server target 128 s at -j6, 184 units.
# The artifact is a stub executable plus ~25 MB of dylibs, not one static binary. The
# dylibs are a RUNTIME dependency and they live under BUILD_DIR, which the link step
# bakes into the binary as its rpath — see the note at the BUILD_DIR default.
#
# Nothing here loads a model or binds a port. Build only.

set -euo pipefail

LLAMA_CONTRACT_REF="7b923e60"   # tag v1.2.0, 2026-12-16 — the release the owner named
LLAMA_SRC="${LLAMA_SRC:-$HOME/repos/llama.cpp-upstream}"
# BUILD_DIR is not scratch. The link line at the bottom of this script passes
# -Wl,-rpath,"$BUILD_DIR/bin", so the finished ds4-router loads its three dylibs out of
# this directory every time it starts. The old default was /tmp/llama-ds4-build and macOS
# wipes /tmp on boot: measured 2026-12-16, the first boot after a reboot died in dyld
# (`Library not loaded: @rpath/libllama-server-impl.dylib`), launchd exit -6 with
# `last exit reason = OS_REASON_DYLD`, 277 successive crashes, and no copy of the dylibs
# anywhere else on the box. Neither `codesign -v` in serve-router.sh nor ./ds4srv doctor
# sees it — a stub whose dependencies are gone still verifies. Build where it survives.
BUILD_DIR="${BUILD_DIR:-$HOME/.ds4/build/llama-router}"
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="$REPO/ds4-router"
JOBS="${JOBS:-6}"
TABLE="${TABLE:-$HOME/.ds4/router/models.table}"   # rendered from the tracked template
STATE_DIR="${STATE_DIR:-$HOME/.ds4/router}"
PRESET="${PRESET:-$HOME/.ds4/router/models.ini}"   # rendered from router/models.ini.in

say() { printf '%s\n' "$*"; }
die() { printf 'REFUSING: %s\n' "$*" >&2; exit 1; }

[ -d "$LLAMA_SRC/.git" ] || die "no llama.cpp checkout at $LLAMA_SRC"
git -C "$LLAMA_SRC" cat-file -e "${LLAMA_CONTRACT_REF}^{commit}" 2>/dev/null \
  || die "pin $LLAMA_CONTRACT_REF is not in $LLAMA_SRC — fetch it, do not move the pin silently"
# The build reads the checkout's working tree (cmake -S $LLAMA_SRC), not the pin
# object, so the pin is a claim until HEAD matches it: a checkout left on the old pin
# builds another llama.cpp while this script prints the new pin. Refuse, do not warn.
PIN_SHA="$(git -C "$LLAMA_SRC" rev-parse --verify "${LLAMA_CONTRACT_REF}^{commit}")"
HEAD_SHA="$(git -C "$LLAMA_SRC" rev-parse --verify HEAD)"
[ "$HEAD_SHA" = "$PIN_SHA" ] || die "the llama.cpp checkout at $LLAMA_SRC is at $HEAD_SHA, not at pin $LLAMA_CONTRACT_REF ($PIN_SHA) — check it out there (git -C $LLAMA_SRC checkout $LLAMA_CONTRACT_REF), never edit their tree"

# ADR-004's acceptance line, checked before and after
DIRTY_BEFORE="$(git -C "$LLAMA_SRC" status --porcelain | wc -l | tr -d ' ')"
[ "$DIRTY_BEFORE" = "0" ] || die "the llama.cpp checkout at $LLAMA_SRC is dirty ($DIRTY_BEFORE paths). Our rule is zero edits to their tree — clean it or point LLAMA_SRC at a fresh checkout."

say "llama.cpp pin : $LLAMA_CONTRACT_REF ($(git -C "$LLAMA_SRC" rev-parse --short HEAD))"
say "checkout      : $LLAMA_SRC (clean)"
say "build dir     : $BUILD_DIR (-j$JOBS)"

mkdir -p "$BUILD_DIR"
cmake -B "$BUILD_DIR" -S "$LLAMA_SRC" \
  -DCMAKE_BUILD_TYPE=Release \
  -DGGML_METAL=ON \
  -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_EXAMPLES=OFF -DLLAMA_BUILD_APP=OFF \
  -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ >"$BUILD_DIR/configure.log" 2>&1
say "configure     : ok"

cmake --build "$BUILD_DIR" --target llama-server-impl -j"$JOBS" >"$BUILD_DIR/compile.log" 2>&1
say "their library : ok (llama-server-impl)"

mkdir -p "$STATE_DIR"

# Render the two config templates. The repo is public, so the tracked files carry
# @HOME@ rather than a real home directory: an absolute path there would publish the
# username and the box's layout. Neither llama.cpp's preset parser nor our shim
# expands ~ or $HOME (checked at this pin: no expansion in common/arg.cpp or
# common/preset.cpp), so the substitution has to happen before either reads them.
for tpl in models.ini models.table; do
  [ -f "$REPO/router/$tpl.in" ] || die "missing router/$tpl.in — the template is the tracked artifact"
  sed "s|@HOME@|$HOME|g" "$REPO/router/$tpl.in" > "$STATE_DIR/$tpl" \
    || die "could not render router/$tpl.in into $STATE_DIR"
  grep -q '@HOME@' "$STATE_DIR/$tpl" && die "a @HOME@ placeholder survived in $STATE_DIR/$tpl"
done
say "config rendered  : $STATE_DIR/models.ini + models.table (@HOME@ -> $HOME)"

# ---------------------------------------------------------------------------
# G10 — the shared store maximum, checked here because this is the only place that
# sees every budget at once. A store's inventory reads only its own directory
# (ADR-006), so two models can each stay inside their own KV_GB and together run the
# volume full — and a full volume is the failure that made the store refuse every
# write for a day in November. Refuse the SET at build time; never plan to delete
# after. The weights count too: they live on the same volume as the stores.
#
# G34 — two questions, not one. The capacity line answers a fresh box: can the set
# ever fit this volume? A working box has already spent the space, on the weights and
# on the stores themselves, so the second line asks whether the declared budgets can
# still be reached from what is free now. held = the bytes the stores already hold,
# credited against the sum; only the remainder has to fit in free space. Measured
# 2026-12-15: budgets 368 GiB, stores hold 241 GiB, free 199 GiB → 127 GiB of headroom
# fits, leaving 72 GiB against the 100 GiB floor (a warning, not a refusal: the stores
# evict at their own budgets and a live box does not stop building for a soft floor).
# The per-row form G34 first proposed ("refuse when a row's KV_GB exceeds free space")
# is wrong on a live store: qwen3.8's 240 GiB budget exceeds 199 GiB free while its
# store already holds 240 GiB of it. The aggregate check implies the per-row one
# (headroom_i ≤ sum − held, and held_i ≤ KV_GB_i), so it is not repeated.
# ---------------------------------------------------------------------------
KV_STORE_ROOT="${KV_STORE_ROOT:-$HOME/.ds4/kv}"
FLOOR_GB="${FLOOR_GB:-100}"          # free space the box always keeps for itself
kv_sum=$(awk '!/^\s*#/ && NF { for (i = 2; i <= NF; i++) if ($i ~ /^KV_GB=/) { split($i, a, "="); s += a[2] } } END { print s + 0 }' "$STATE_DIR/models.table")
weight_gib=0
while IFS= read -r gb; do weight_gib=$(( weight_gib + gb )); done < <(
  awk '/^\[/{ s = ($0 !~ /^\[\*\]/) } s && /^model *=/ { sub(/^model *= */, ""); print }' "$STATE_DIR/models.ini" \
    | while IFS= read -r p; do [ -f "$p" ] && stat -f%z "$p"; done \
    | awk '{ printf "%.0f\n", $1 / 1073741824 }')
vol_gib=$(df -g "$KV_STORE_ROOT" 2>/dev/null | awk 'NR==2 { print $2 }')
avail_gib=$(df -g "$KV_STORE_ROOT" 2>/dev/null | awk 'NR==2 { print $4 }')
held_gib=$(du -sk "$KV_STORE_ROOT" 2>/dev/null | awk 'NR==1 { printf "%.0f\n", $1 / 1048576 }')
held_gib=${held_gib:-0}
if [ -z "$vol_gib" ] || [ "$vol_gib" = "0" ]; then
  say "store maximum : SKIPPED — no capacity readable at $KV_STORE_ROOT (set KV_STORE_ROOT= to check the right volume)"
elif [ "$kv_sum" = "0" ]; then
  say "store maximum : no KV_GB declared in any row — nothing to sum"
else
  need_gib=$(( kv_sum + weight_gib + FLOOR_GB ))
  say "store maximum : budgets ${kv_sum} GiB + weights ${weight_gib} GiB + floor ${FLOOR_GB} GiB = ${need_gib} GiB against a ${vol_gib} GiB volume at $KV_STORE_ROOT"
  [ "$need_gib" -le "$vol_gib" ] || die "the declared set cannot fit this volume: ${kv_sum} GiB of KV budgets + ${weight_gib} GiB of weights + a ${FLOOR_GB} GiB floor = ${need_gib} GiB against ${vol_gib} GiB. Cut a KV_GB, drop a model, or point KV_STORE_ROOT at the volume that will hold it."
  grow_gib=$(( kv_sum - held_gib )); [ "$grow_gib" -lt 0 ] && grow_gib=0
  left_gib=$(( avail_gib - grow_gib ))
  say "store maximum : free ${avail_gib} GiB, stores hold ${held_gib} GiB → budgets need ${grow_gib} GiB more, leaving ${left_gib} GiB free"
  [ "$grow_gib" -le "$avail_gib" ] || die "the declared budgets cannot be reached on this volume: budgets ${kv_sum} GiB, the stores already hold ${held_gib} GiB, so ${grow_gib} GiB more is needed and only ${avail_gib} GiB is free at $KV_STORE_ROOT. Cut a KV_GB or point KV_STORE_ROOT at the volume that will hold it."
  if [ "$left_gib" -lt "$FLOOR_GB" ]; then
    say "store maximum : WARNING — filling the declared budgets leaves ${left_gib} GiB free, below the ${FLOOR_GB} GiB floor by $(( FLOOR_GB - left_gib )) GiB (warn only: the stores evict at their own budgets)"
  else
    say "store maximum : ok — the sum fits, so no child can be refused after it starts writing"
  fi
fi

/usr/bin/clang++ -std=c++17 -O2 \
  -DDS4_SHIM_DEFAULT_TABLE="\"$TABLE\"" \
  -DDS4_SHIM_STATE_DIR="\"$STATE_DIR\"" \
  -I "$LLAMA_SRC/tools/server" -I "$LLAMA_SRC/common" -I "$LLAMA_SRC/include" \
  -I "$LLAMA_SRC/ggml/include" -I "$LLAMA_SRC/tools/chat" -I "$LLAMA_SRC/tools/mtmd" \
  "$REPO/ds4_shim.cpp" -o "$OUT.staging" \
  -L "$BUILD_DIR/bin" -lllama-server-impl -lllama-common -lggml-base \
  -Wl,-rpath,"$BUILD_DIR/bin"
say "our shim      : built ($OUT.staging)"

# The binary being replaced is the one the router is EXECUTING RIGHT NOW (the router and
# the shim are one file — the router spawns its own executable). Linker output straight to
# $OUT truncates that inode in place, which on macOS is how a healthy server dies on a
# page fault mid-build. So: build beside it, prove the new file can exec, then rename.
# A rename swaps the directory entry and leaves the running process on its own inode.
DS4_ROUTER_TABLE=/nonexistent/table DS4_SHIM_DRY_RUN=1 "$OUT.staging" --alias probe --port 1 >"$OUT.staging.probe" 2>&1 || true
if ! grep -q "no model table at /nonexistent/table" "$OUT.staging.probe"; then
  echo "the freshly built shim did not answer the dry-run probe. Its output:"
  cat "$OUT.staging.probe"
  rm -f "$OUT.staging.probe"
  die "the new shim is not runnable — $OUT left untouched"
fi
rm -f "$OUT.staging.probe"
mv -f "$OUT.staging" "$OUT"
say "our shim      : ok ($OUT, renamed into place so the running router keeps its inode)"

codesign -v "$OUT" 2>&1 | head -3 || true
DIRTY_AFTER="$(git -C "$LLAMA_SRC" status --porcelain | wc -l | tr -d ' ')"
[ "$DIRTY_AFTER" = "0" ] || die "their tree is dirty after the build ($DIRTY_AFTER paths) — that breaks ADR-004"

say "their tree    : still clean (ADR-004 holds)"
say ""
say "run it (router mode, loopback only, INI as the only model source):"
say "  LLAMA_CACHE=\$HOME/.ds4/router/empty-cache \\"
say "  ./ds4-router --host 127.0.0.1 --port 8080 --models-preset \$HOME/.ds4/router/models.ini \\"
say "    --models-max 1 --offline"
say "  (autoload stays ON — that is what makes a request for a declared, unloaded model"
say "   queue and load instead of answering 400 'model is not loaded'. --no-models-autoload"
say "   was in this hint until 2026-12-12, when the stub run proved it was the refusal."
say "   Startup loading is the other knob: load-on-startup = false in the INI's [*].)"
say "  (the shim reads its ds4 table from $STATE_DIR/models.table by default;"
say "   override with DS4_ROUTER_TABLE)"
