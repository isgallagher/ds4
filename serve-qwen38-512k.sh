#!/bin/bash
# serve-qwen38-512k.sh — the program launchd runs for the 512k serving profile.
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
# Why a wrapper instead of pointing launchd straight at start-qwen38-512k.sh:
# ~/.ds4/bin/ds4-server.<stamp> is the rollback target, and a restart is the last
# moment the running build is known-good-by-observation. ./build.sh already
# snapshots the binary it replaces; this adds the copy taken at serve time, so a
# build that was installed but never served is still recoverable.
#
# Lifecycle is launchd's, not this script's: it never stops anything. Start, stop,
# restart and status all go through ./ds4srv.
#
#   ./ds4srv status | start | stop | restart | logs | install | doctor
#
# Procedure: the private restart runbook, outside this repo.
# Job definition: launchd/com.ds4.serve-512k.plist.
set -u
REPO="$HOME/repos/ds4"
LAUNCHER=./start-qwen38-512k.sh
# Which binary this job serves. The prod pointer is what `./ds4srv cutover` flips,
# so the job definition never changes and a revert is one symlink write. With no
# pointer (a fresh box, or a hand start) the job serves this repo's own build.
PROD="$HOME/.ds4/serve/512k/prod"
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

mkdir -p "$HOME/.ds4/bin"
cp "$BIN" "$HOME/.ds4/bin/ds4-server.pre-serve-$(date '+%Y-%m-%d-%H%M')"
echo "$(date '+%F %T') serving $(shasum -a 256 "$BIN" | cut -c1-16), snapshot kept in ~/.ds4/bin"

exec "$LAUNCHER"
