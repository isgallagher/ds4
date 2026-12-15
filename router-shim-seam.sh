#!/usr/bin/env bash
# router-shim-seam.sh — the seam gate for the shim's own argv builder (step 3).
#
# What it answers, in one run and without loading a model:
#   1. For every row in the rendered ds4 table, what would the shim exec, with what argv?
#      (DS4_SHIM_DRY_RUN=1 — read-only, decided in main() before any fork.)
#   2. For a row that names the engine directly, does the REAL ds4-server accept that argv?
#      The rule this project already paid for: a stub proves the argument list, not that
#      the argument list is legal (2026-11-28, a launcher that shipped an `unknown option`
#      and cost the owner a failed start). So the captured argv goes to the real binary
#      behind a held lock, and the pass condition is the LOCK REFUSAL — the thing that has
#      to HAPPEN — not the absence of a parser error.
#   3. Does the shim's argv equal the argv the launcher script printed on this box? The
#      reference is the engine's own parent: the `exec:` line in the router log. Equality
#      there (modulo the port the router assigns per spawn) is what makes "the script left
#      the serving path" a refactor rather than a rewrite nobody tested.
#
# Safety. Nothing here maps weights. The candidate runs with DS4_LOCK_FILE pointed at a
# private file this script holds, so it stops at ds4.c's single-instance refusal. Two
# guards the launcher's CHECK=1 gate does not have, added because this gate feeds the
# 340.6 GiB DeepSeek argv: the holder must PROVE it took the lock (a sentinel written after
# flock returns) before any candidate starts, and a candidate still alive after
# CAND_KILL_AFTER seconds is killed — a lock refusal lands in milliseconds, so anything
# still running is loading, and loading beside this box is the outage it already had
# (2026-12-11).
#
#   ./router-shim-seam.sh                      every row in the rendered table
#   ./router-shim-seam.sh deepseek-v4.1-flash  one name
#   REF_LOG=~/ds4-router.log ./router-shim-seam.sh   where the launcher's exec: lines live
#
# Evidence is kept on both paths under $EVID (printed at the end). A green you cannot
# re-inspect is a claim, not a measurement (measured 2026-12-14: a gate that deleted the
# output file its own message told you to read).

set -uo pipefail
cd "$(dirname "$0")"
REPO="$PWD"

ROUTER_BIN="${ROUTER_BIN:-$REPO/ds4-router}"
TABLE="${TABLE:-$HOME/.ds4/router/models.table}"
INI="${INI:-$HOME/.ds4/router/models.ini}"
REF_LOG="${REF_LOG:-$HOME/ds4-router.log}"
CAND_KILL_AFTER="${CAND_KILL_AFTER:-5}"
EVID="${EVID:-$(mktemp -d "${TMPDIR:-/tmp}/ds4-shim-seam.XXXXXX")}"
mkdir -p "$EVID"   # an EVID you point at a path that does not exist yet is not a failure

pass=0; fail=0; skip=0
ok()   { printf '  PASS  %s\n' "$*"; pass=$((pass+1)); }
bad()  { printf '  FAIL  %s\n' "$*"; fail=$((fail+1)); }
note() { printf '  skip  %s\n' "$*"; skip=$((skip+1)); }

[ -x "$ROUTER_BIN" ] || { echo "REFUSING: no router/shim binary at $ROUTER_BIN — run ./build-router.sh" >&2; exit 2; }
[ -r "$TABLE" ] || { echo "REFUSING: no rendered table at $TABLE — run ./build-router.sh" >&2; exit 2; }
[ -r "$INI" ]   || { echo "REFUSING: no rendered INI at $INI — run ./build-router.sh" >&2; exit 2; }
echo "shim seam: $ROUTER_BIN"
echo "  table    $TABLE"
echo "  INI      $INI"
echo "  log      $REF_LOG"
echo "  evidence $EVID"
echo

# one key from one INI section: ini_get <section> <key>
ini_get() {
  awk -v want="[$1]" -v key="$2" '
    /^\[/ { on = ($0 == want) }
    on && $0 ~ "^[ \t]*" key "[ \t]*=" { sub("^[ \t]*" key "[ \t]*=[ \t]*", ""); print; exit }
  ' "$INI"
}

names=()
if [ "$#" -gt 0 ]; then
  names=("$@")
else
  # `[*]` is the service default row, not a model: it has no INI section and must
  # never be probed as one
  while IFS= read -r n; do [ -n "$n" ] && names+=("$n"); done < <(awk '!/^\s*#/ && NF>=2 && $1 != "[*]" {print $1}' "$TABLE")
fi

# both argv word lists are compared with the router-assigned port normalised away
# --port is normalised because the router assigns it per spawn, and argv[0] because a
# reference produced by `BIN=/bin/echo` names the echo, not the engine — the engine path is
# asserted on its own line above ([ -x "$bin" ]), so comparing it here would only compare
# which stub the reference came from.
norm_words() { awk 'NR==1 { print "<argv0>"; prev = $0; next } { if (prev == "--port") print "<port>"; else print $0; prev = $0 }'; }

# the lock holder: flock a private file, then write a sentinel AFTER flock returns so the
# gate knows the refusal it gets is real and not a race the candidate won.
GATE_LOCK="$EVID/seam.lock"; GATE_HELD="$EVID/seam.held"; : > "$GATE_LOCK"
python3 -c 'import fcntl,sys,time
f = open(sys.argv[1], "a+"); fcntl.flock(f.fileno(), fcntl.LOCK_EX)
open(sys.argv[3], "w").write("held\n")
time.sleep(float(sys.argv[2]))' "$GATE_LOCK" 180 "$GATE_HELD" &
HOLDER=$!
cleanup() { kill "$HOLDER" 2>/dev/null; }
trap cleanup EXIT
for _ in $(seq 1 50); do [ -f "$GATE_HELD" ] && break; sleep 0.2; done
if [ ! -f "$GATE_HELD" ]; then
  echo "  FAIL  the lock holder never proved itself — refusing to run any candidate"
  exit 2
fi

for name in "${names[@]}"; do
  section="$name"
  model="$(ini_get "$section" model)"
  ctx="$(ini_get "$section" ctx-size)"
  mmproj="$(ini_get "$section" mmproj)"
  row="$(awk -v n="$name" '!/^\s*#/ && $1==n {print; exit}' "$TABLE")"
  echo "== $name"
  if [ -z "$row" ]; then bad "no row in $TABLE"; continue; fi
  if [ -z "$model" ] || [ -z "$ctx" ]; then bad "no model/ctx-size in the INI section [$section]"; continue; fi

  out="$EVID/$name.dry.txt"
  port=$(( 18000 + (RANDOM % 900) ))
  args=(--alias "$name" --port "$port" --host 127.0.0.1 --model "$model" --ctx-size "$ctx")
  [ -n "$mmproj" ] && args+=(--mmproj "$mmproj")
  DS4_SHIM_DRY_RUN=1 DS4_ROUTER_TABLE="$TABLE" "$ROUTER_BIN" "${args[@]}" >"$out" 2>&1
  sed 's/^/  | /' "$out"

  mode="$(sed -n 's/^  mode  *//p' "$out")"
  if [ "$mode" = "engine (no script)" ]; then
    argv_line="$(sed -n 's/^  argv  *//p' "$out")"
    [ -n "$argv_line" ] || { bad "engine row printed no argv line"; continue; }
    # eval into the positional params: the dry run single-quoted every word, so this split
    # is faithful to what the shim will exec
    eval "set -- $argv_line"
    bin="$1"; shift
    engine_args=("$@")
    [ -x "$bin" ] || { bad "argv[0] is not executable: $bin"; continue; }
    ok "engine row resolves to an executable: $bin"

    # The reference must be the SAME context. A line from an older ctx is not a comparison,
    # it is a diff of two different questions — measured 2026-12-15 when the V4.1 section moved
    # from 262144 to 786432 and the old line made the equality check "fail" correctly about
    # nothing. Two sources, in order: the router log, then the launcher itself run with
    # BIN=/bin/echo (the script prints `exec:` then execs, so this yields its real argv for
    # the same env without a process ever reading a weight).
    ref="$(grep -a "exec: .*$(basename "$model") " "$REF_LOG" 2>/dev/null | grep -a -- "--ctx $ctx " | tail -1)"
    ref_src="router log"
    if [ -z "$ref" ] && [ -x "$HOME/repos/ds4/start-model.sh" ]; then
      rowenv="$(printf '%s\n' "$row" | awk '{for (i=3;i<=NF;i++) printf "%s ", $i}')"
      svcenv="$(awk '!/^\s*#/ && $1=="[*]" {for (i=2;i<=NF;i++) printf "%s ", $i}' "$TABLE")"
      ref="$(cd "$HOME/repos/ds4" && env $svcenv $rowenv MODEL="$model" CTX="$ctx" \
              ${mmproj:+VISION_FILE="$mmproj"} PORT=19099 HOST=127.0.0.1 BIN=/bin/echo \
              ./start-model.sh 2>/dev/null | grep -a '^exec: ' | tail -1)"
      ref_src="start-model.sh with BIN=/bin/echo"
    fi
    if [ -z "$ref" ]; then
      note "no launcher exec: reference for $(basename "$model") at ctx $ctx — argv equality not checked"
    else
      # the reference line is "... exec: <bin> <argv...>". No path on this box contains a
      # space, so a plain split is faithful; --port is normalised because the router picks
      # it per spawn.
      printf '%s\n' "$ref" | sed 's/.*exec: //' | tr ' ' '\n' | sed '/^$/d' | norm_words > "$EVID/$name.ref.words"
      printf '%s\n' "$argv_line" | tr ' ' '\n' | sed '/^$/d' | norm_words > "$EVID/$name.new.words"
      if diff -u "$EVID/$name.ref.words" "$EVID/$name.new.words" > "$EVID/$name.argv.diff" 2>&1; then
        ok "argv is identical to the launcher's own exec: line at ctx $ctx ($ref_src; $(wc -l < "$EVID/$name.new.words" | tr -d ' ') words, --port normalised)"
      else
        bad "argv differs from the launcher's exec: line at ctx $ctx ($ref_src) — see $EVID/$name.argv.diff"
        sed 's/^/        /' "$EVID/$name.argv.diff" | head -16
      fi
    fi

    # the real consumer: the binary itself, stopped at the lock this script holds
    cand="$EVID/$name.cand.txt"
    DS4_LOCK_FILE="$GATE_LOCK" "$bin" "${engine_args[@]}" >"$cand" 2>&1 &
    CPID=$!
    refused=0
    for _ in $(seq 1 "$((CAND_KILL_AFTER * 5))"); do
      if grep -q "already running; refusing to start\|another ds4 process is already running" "$cand" 2>/dev/null; then refused=1; break; fi
      kill -0 "$CPID" 2>/dev/null || break
      sleep 0.2
    done
    if [ "$refused" = 0 ] && kill -0 "$CPID" 2>/dev/null; then
      kill -9 "$CPID" 2>/dev/null
      bad "candidate still alive after ${CAND_KILL_AFTER}s — killed it. Output kept: $cand"
    fi
    if grep -q "unknown option" "$cand"; then
      bad "the binary REFUSES this argv:"; grep "unknown option" "$cand" | sed 's/^/        /'
    elif [ "$refused" = 1 ]; then
      ok "the real binary accepted every flag and stopped at the single-instance lock"
    elif grep -q "mapped tensor pages\|warming mapped" "$cand"; then
      bad "the candidate got past the lock and is mapping weights — kill it and do not trust this gate"
    else
      bad "the candidate did not stop at the lock. First lines of $cand:"
      head -6 "$cand" | sed 's/^/        /'
    fi
  else
    launcher="$(printf '%s\n' "$row" | awk '{print $2}')"
    if [ -x "$launcher" ]; then ok "launcher row is executable: $launcher"; else bad "launcher not executable: $launcher"; fi
    note "launcher row: its own seam gate lives inside the script (CHECK=1)"
  fi
  echo
done

echo "shim seam: PASS=$pass FAIL=$fail skip=$skip  (evidence: $EVID)"
cleanup
[ "$fail" = 0 ] || exit 1
exit 0
