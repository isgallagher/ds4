#!/bin/bash
# serve-qwen4-1m.sh — the program the launchd job runs for the Qwen4-35B-A3B 1M profile.
#
# It does exactly two things before it becomes the server:
#   1. refuse to start a binary that does not verify, and
#   2. keep a copy of the binary it is about to run.
# Then it execs the repo's own launcher, so there are no ad-hoc flags and the job's
# process IS the server (exec replaces the image). That is what makes
# `launchctl kickstart -k` a graceful restart: launchd sends SIGTERM to the server
# itself, the server writes its shutdown checkpoint and exits, and launchd starts
# the next one.
#
# Same shape as serve-qwen38-512k.sh, and deliberately a copy rather than a shared
# script with a variable in it: this file is what a launchd plist names, and the day
# the 512k wrapper grows a profile-specific guard nobody should have to re-read both
# profiles to know which one the job runs.
#
# WHY THIS PROFILE IS NOT LOADED ALONGSIDE THE 512K JOB
#   Two servers cannot run at once. The engine refuses a second process while another
#   holds the lock (ds4.c:63365) and only one binds 8080. Design REQ-6 states it as
#   policy; ./ds4srv enforces it when you ask it to start a job while the other one
#   owns the box. Moving the agent onto this model is therefore a deliberate two-step:
#   JOB=512k ./ds4srv stop, then JOB=qwen4-1m ./ds4srv install.
#   Procedure: the private restart runbook, outside this repo.
#
# THE MEMORY PLAN IS THE OTHER THING TO READ BEFORE YOU START THIS ONE
#   Qwen4-35B-A3B at ctx 1048576 measures 109.16 GiB planned against a 116 GiB wired
#   limit (5.41 GiB static weights + 50.70 GiB expert cache + 3.00 GiB staging + 28.20
#   GiB KV), with the experts streamed from SSD. start-qwen4-35b-1m.sh carries the
#   numbers and the gates; the Flash-Next 1M profile does not fit at all without YaRN.
#
# Job definition: launchd/com.ds4.serve-qwen4-1m.plist.
# Lifecycle: ./ds4srv JOB=qwen4-1m status | start | stop | restart | logs | install | doctor
set -u
REPO="$HOME/repos/ds4"
LAUNCHER=./start-qwen4-35b-1m.sh
# Which binary this job serves — see serve-qwen38-512k.sh and docs/CUTOVER.md.
# The prod pointer is what ./ds4srv cutover flips; with no pointer the job serves
# this repo's own build.
PROD="$HOME/.ds4/serve/qwen4-1m/prod"
if [ -n "${DS4_BIN:-}" ]; then
    BIN="$DS4_BIN"
elif [ -L "$PROD" ]; then
    BIN=$(readlink "$PROD")
    case "$BIN" in /*) ;; *) BIN="$(dirname "$PROD")/$BIN" ;; esac
    if [ ! -x "$BIN" ]; then
        echo "$(date '+%F %T') refusing to serve: the prod pointer $PROD dangles at $BIN" >&2
        echo "$(date '+%F %T')   fix: ln -sfn <binary> $PROD   or   ./ds4srv revert" >&2
        exit 1
    fi
else
    BIN="$REPO/ds4-server"
fi
export DS4_BIN="$BIN"

cd "$REPO" || exit 1

if [ ! -x "$BIN" ]; then
    echo "$(date '+%F %T') refusing to serve: $BIN does not exist (run ./build.sh)"
    exit 1
fi
if ! codesign -v "$BIN"; then
    echo "$(date '+%F %T') refusing to serve: $BIN does not verify"
    exit 1
fi

# The seam gate, before the snapshot and before the exec. A launcher whose flags the
# binary refuses costs the operator a job that crash-loops under KeepAlive, and the
# log of a crash loop is harder to read than one line here. CHECK=1 runs the parser
# only — it stops at the single-instance lock and loads nothing.
if ! CHECK=1 "$LAUNCHER"; then
    echo "$(date '+%F %T') refusing to serve: $LAUNCHER does not pass its seam gate against $(shasum -a 256 "$BIN" | cut -c1-16)"
    exit 1
fi

mkdir -p "$HOME/.ds4/bin"
cp "$BIN" "$HOME/.ds4/bin/ds4-server.pre-serve-$(date '+%Y-%m-%d-%H%M')"
echo "$(date '+%F %T') serving $(shasum -a 256 "$BIN" | cut -c1-16), snapshot kept in ~/.ds4/bin"

exec "$LAUNCHER"
