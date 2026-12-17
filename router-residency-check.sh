#!/usr/bin/env bash
# router-residency-check.sh — prove the INI's residency decision is legal BEFORE a router
# restart, because the rule that makes it a decision also makes it a brick.
#
# Why this exists. llama.cpp's `load-on-startup` is how a model is declared resident
# (common/arg.cpp:4878-4883, read per section at server-models.cpp:933-938). The router then
# REFUSES TO START if more sections claim it than --models-max allows
# (server-models.cpp:940-944: "number of models to load on startup (N) exceeds models_max
# (M)"). At --models-max 1 that is exactly one resident model, and a second `true` — left
# behind by an edit, or copied instead of moved — is a door that never comes up, which is a
# dead agent and no inference for this box. A config error that can only be discovered by
# restarting the serving path needs a gate that runs before the restart.
#
# What it checks, in order of cost:
#   1. STATIC  — exactly one section sets load-on-startup true, and that model is still
#      covered by the service idle timeout (its row, or models.table's `[*]` default row).
#      Residency means "starts resident"; it does not mean "holds the wired limit overnight".
#   2. LIVE, WEIGHTS-FREE — run the router on a spare port against a copy of the INI whose
#      model paths point at a file that does not exist. The residency count is computed when
#      the preset loads, long before anything is spawned, and a missing weights file makes
#      the shim refuse at its own gate (design §9.10) before any child maps memory. So the
#      router's verdict is obtained without touching a model — the same rule as every other
#      gate on this box: nothing runs beside the serving box that could map 79 GiB.
#   3. CONTROL — the same run with two sections true MUST print the throw. A check that
#      cannot go positive on the bad case is not a check.
#
#   ./router-residency-check.sh
#   INI=~/.ds4/router/models.ini TABLE=~/.ds4/router/models.table ./router-residency-check.sh
#
# Evidence stays under $EVID on both paths.

set -uo pipefail
cd "$(dirname "$0")"
REPO="$PWD"

ROUTER_BIN="${ROUTER_BIN:-$REPO/ds4-router}"
INI="${INI:-$HOME/.ds4/router/models.ini}"
TABLE="${TABLE:-$HOME/.ds4/router/models.table}"
PORT="${PORT:-18099}"
MODELS_MAX="${MODELS_MAX:-1}"
EVID="${EVID:-$(mktemp -d "${TMPDIR:-/tmp}/ds4-residency.XXXXXX")}"
MISSING=/nonexistent/ds4-residency-check.gguf

pass=0; fail=0
ok()  { printf '  PASS  %s\n' "$*"; pass=$((pass+1)); }
bad() { printf '  FAIL  %s\n' "$*"; fail=$((fail+1)); }

mkdir -p "$EVID"
for f in "$ROUTER_BIN" "$INI" "$TABLE"; do
  [ -r "$f" ] || { echo "REFUSING: cannot read $f — run ./build-router.sh first" >&2; exit 2; }
done
echo "residency check: $INI"
echo "  table    $TABLE"
echo "  evidence $EVID"
echo

# --- 1. static: who claims residency, and does the row agree -------------------------
claimants=$(awk '
  /^\[/ { sec = $0 }
  /^[ \t]*load-on-startup[ \t]*=/ {
    v = $0; sub(/^[^=]*=[ \t]*/, "", v); sub(/[ \t].*/, "", v)
    if (v == "true" || v == "1" || v == "yes") { sub(/^\[/, "", sec); sub(/\]$/, "", sec); print sec }
  }' "$INI")
n=$(printf '%s\n' "$claimants" | sed '/^$/d' | wc -l | tr -d ' ')

if [ "$n" = "0" ]; then
  # Owner's ruling 2026-12-16: "I want only the ds4-router to run on startup, but I don't
  # want any models to auto load." Booting empty is the product, so this line was a FAIL
  # until today and is an OK now. The other two arms are unchanged and still matter: one
  # resident model stays legal, and more claims than slots stays a door that never opens.
  ok "no section claims residency — the box boots with nothing in RAM and the first request pays the load (owner, 2026-12-16)"
elif [ "$n" -gt "$MODELS_MAX" ]; then
  bad "$n sections claim load-on-startup with --models-max $MODELS_MAX — the router will NOT start. Sections: $(echo $claimants)"
else
  ok "exactly one section claims residency: $(echo $claimants)"
fi

# The service idle timer, read once because both arms below need it.
svc=$(awk '!/^\s*#/ && $1=="[*]" {for (i=2;i<=NF;i++) if ($i ~ /^IDLE_UNLOAD_MIN=/) {split($i,a,"="); print a[2]}}' "$TABLE" | head -1)

resident=$(printf '%s\n' "$claimants" | sed '/^$/d' | head -1)
if [ -z "$resident" ]; then
  # Nothing is resident, so the timer's job changes and does not disappear: whatever the
  # first request loads has to leave again, or an empty boot becomes a full box that never
  # empties. This is the assertion that replaces the per-resident-row check below.
  if [ -z "$svc" ] || [ "$svc" = "0" ]; then
    bad "no model is resident and models.table's service row arms no idle unload (IDLE_UNLOAD_MIN=${svc:-unset}) — the first model a request loads holds its weights forever"
  else
    ok "nothing resident at boot; the service row still unloads whatever loads after ${svc} idle minutes"
  fi
fi
if [ -n "$resident" ]; then
  row=$(awk -v n="$resident" '!/^\s*#/ && $1==n {print; exit}' "$TABLE")
  # The idle timer is a SERVICE setting and the resident model is NOT exempt (owner,
  # 2026-12-15: "I do want it to auto unload after a timeout that is configurable from the
  # service level. i think i said 15 minutes previously." then "so each child gets unloaded
  # after it's been idle for 15 minutes"). So the assertion is the opposite of the one this
  # check carried on 2026-12-14, which demanded the resident row be exempt — my inference,
  # and it changed a value he had already ruled.
  # The service row is read above, before the residency branch.
  idle=$(printf '%s\n' "$row" | tr ' ' '\n' | sed -n 's/^IDLE_UNLOAD_MIN=//p')
  eff=${idle:-${svc:-}}
  if [ -z "$row" ]; then
    bad "the resident model has no row in $TABLE"
  elif [ -z "$eff" ] || [ "$eff" = "0" ]; then
    bad "the resident model would never unload (effective IDLE_UNLOAD_MIN=${eff:-unset}; service row=${svc:-unset}) — it holds its weights resident while the box is quiet"
  else
    ok "it unloads after ${eff} idle minutes (row=${idle:-inherited}, service row=[*] ${svc:-unset})"
  fi
fi

# --- 2. live, weights-free: does the router accept the set ----------------------------
# the copy keeps every key and only swaps the weight paths for a file that cannot exist
sed "s|^\(model[ \t]*=[ \t]*\).*|\1$MISSING|" "$INI" > "$EVID/weights-free.ini"
if ! grep -q "$MISSING" "$EVID/weights-free.ini"; then
  bad "could not build the weights-free copy — no model= line found, refusing to run the live half"
else
  ok "weights-free copy built ($(grep -c "^model" "$EVID/weights-free.ini") model lines redirected to $MISSING)"
fi

run_router() { # run_router <ini> <outfile> — start the router, hold it briefly, kill it
  local ini="$1" out="$2"
  LLAMA_CACHE="$HOME/.ds4/router/empty-cache" \
    "$ROUTER_BIN" --host 127.0.0.1 --port "$PORT" --models-preset "$ini" \
      --models-max "$MODELS_MAX" --offline >"$out" 2>&1 &
  local p=$!
  for _ in $(seq 1 40); do
    grep -q "exceeds models_max\|listening on http" "$out" 2>/dev/null && break
    sleep 0.25
  done
  sleep 1
  kill -TERM "$p" 2>/dev/null; sleep 1; kill -KILL "$p" 2>/dev/null
  wait "$p" 2>/dev/null
  # nothing may have mapped weights: the shim's own gate must be what stopped every child
  if grep -q "mapped tensor pages\|warming mapped\|residency requested" "$out"; then
    bad "the weights-free run mapped tensors — ABORT, this gate just broke its own rule"
    return 1
  fi
  return 0
}

if [ "$fail" = 0 ]; then
  echo
  echo "-- live half: the router's own verdict on the set, with no weights reachable"
  run_router "$EVID/weights-free.ini" "$EVID/run.txt" || true
  if grep -q "exceeds models_max" "$EVID/run.txt"; then
    bad "the router refused the set: $(grep -m1 'exceeds models_max' "$EVID/run.txt" | sed 's/.*exceeds/exceeds/')"
  else
    ok "the router accepted the set (no models_max refusal)"
  fi
  # their own line, verbatim: `load_startup: (startup) loading model <name>`
  startup_named="$(grep -a "load_startup:" "$EVID/run.txt" | sed -n 's/.*loading model //p' | sort -u)"
  if [ -z "$resident" ] && [ -z "$startup_named" ]; then
    ok "the router named no startup load at all — nothing is resident, which is the ruling"
  elif [ "$startup_named" = "$resident" ]; then
    ok "the router's own startup line names the resident model and nobody else: $startup_named"
  else
    bad "the startup load named [$(echo $startup_named)] instead of [$resident] — the key is not being read as intended"
    head -12 "$EVID/run.txt" | sed 's/^/        /'
  fi
  if grep -q "weights missing or short" "$EVID/run.txt"; then
    ok "every child was refused at the shim's weights gate — nothing was mapped"
  elif [ -z "$resident" ]; then
    # Nothing resident means nothing spawns at startup, so there is no child left to be
    # refused: the line this check looked for cannot exist. Corrected in place 2026-12-16
    # when the owner ruled "I don't want any models to auto load" — the assertion is
    # swapped for the one that still bites, that NO child started at all. A resident model
    # that failed to start would print a [shim] line, and a start that mapped weights would
    # trip run_router's own abort, so this arm is not a passing lane.
    if grep -q '\[shim\]' "$EVID/run.txt"; then
      bad "nothing is resident yet a child started: $(grep -m1 '\[shim\]' "$EVID/run.txt" | cut -c1-120)"
    else
      ok "no child started at all — with nothing resident the weights-free run is empty by construction ($(grep -c '\[shim\]' "$EVID/run.txt") shim lines)"
    fi
  else
    bad "the weights-free run produced no weights refusal — the redirect did not take effect"
  fi

  # --- 3. control: the same run with two claims must be refused -----------------------
  # the control flips the EXISTING key in every other section — it does not add a line,
  # because a preset takes the last value it sees and an inserted line above the existing
  # false was silently overwritten, which made the first version of this check report a
  # false FAIL (measured 2026-12-14). Note the resulting count is 3, not 2: `[*]` is itself
  # a section here and the model sections inherit it. The control asks only that the router
  # refuse a set with more claims than slots, and it does.
  python3 - "$EVID/weights-free.ini" "$EVID/two-claims.ini" "$resident" <<'PYCTRL'
import sys
src, dst, first = sys.argv[1], sys.argv[2], sys.argv[3]
sec = None; flipped = False
out = []
for line in open(src):
    if line.startswith('['):
        sec = line.strip()[1:-1]
    if sec and sec != first and line.lstrip().startswith('load-on-startup'):
        out.append('load-on-startup = true\n'); flipped = True; continue
    out.append(line)
if not flipped:
    sys.stderr.write('control: no second section carries the key — the control cannot be built\n'); sys.exit(3)
open(dst, 'w').writelines(out)
PYCTRL
  run_router "$EVID/two-claims.ini" "$EVID/control.txt" || true
  if grep -q "exceeds models_max" "$EVID/control.txt"; then
    ok "control: two claims are refused by the router itself — $(grep -m1 -o 'number of models to load on startup ([0-9]*) exceeds models_max ([0-9]*)' "$EVID/control.txt")"
  else
    bad "control did not refuse: the check cannot see the failure it exists to catch"
  fi
fi

echo
echo "residency check: PASS=$pass FAIL=$fail  (evidence: $EVID)"
[ "$fail" = 0 ] || exit 1
exit 0
