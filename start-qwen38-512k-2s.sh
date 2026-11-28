#!/bin/bash
# Qwen3.8-Flash-Next — 512K profile, TWO resident sessions, vision on, MTP on.
#
# This is a thin entry point. It sets the two-slot defaults and hands off to
# start-qwen38-512k.sh, which holds every guard, the memory arithmetic, and the
# engine environment. Nothing here duplicates that, so the profiles cannot drift.
#
#   Default: CTX=524288 YARN=2.0 SESSIONS=2 KV_GB=240 MTP_DRAFT=2 MTP_PREFILL=off
#   The one-slot version:  ./start-qwen38-512k.sh
#   The 1M version:        ./start-qwen38-1m.sh
#
# THE WIRED-LIMIT GATE — why this profile refuses instead of warning
#   It requires iogpu.wired_limit_mb >= 118784 (116 GiB) and refuses to start below
#   it, printing the command. Two reasons: the two-slot plan is 118.7 GiB, so this
#   profile has no slack to give away; and the limit does not survive a reboot, so
#   the day it silently returns to the ~96 GiB macOS default you would find out from
#   an allocation or Metal residency refusal in the middle of a long prefill. The
#   check is cheap and runs on every start. Raise the limit with:
#     sudo sysctl iogpu.wired_limit_mb=118784
#   Give it margin over the plan with 122880 (120 GiB) if two full conversations
#   start refusing. Do not push toward 128 GiB: the wired set is memory neither the
#   compressor nor the file cache can reclaim, and macOS needs its own share.
#
# WHY TWO SLOTS FIT EVEN THOUGH THE PLAN SAYS THEY DO NOT
#   Two slots at 524,288 plan 2 x 16.66 GiB of KV + 15.68 GiB workspace + 69.73 GiB
#   model = ~119 GiB, against a 116 GiB wired limit (iogpu.wired_limit_mb=118784).
#   The plan is pessimistic by roughly 14 GiB on this model: a 2-slot 512k run
#   measured RSS 77.0 GiB on 2026-11-26, and the 11 Nov 2-slot capture at
#   ctx 393,216 ran 18 h 51 min at RSS 81.6 GiB. So it fits while both conversations
#   are not full. Watch it:  ps -o rss= -p $(pgrep -f ds4-server)
#
# WHAT THE SECOND SLOT BUYS
#   Both conversations keep their own per-turn frontier instead of one evicting the
#   other. Since patch 0009 (owner ruling 2026-11-28) there is one budget for every
#   checkpoint — the whole --kv-disk-space-mb — so two slots share the same 240 GiB
#   rather than a smaller pool each, and the exit order is the checkpoint read back
#   longest ago. A frontier costs ~33 KiB per token, so the store holds roughly seven
#   million checkpoint-tokens before it evicts anything. Watch it: kv-cache-evict-order
#   on the startup line prints the order this server is using.
#
# WHAT THE SECOND SLOT COSTS — this is the reason it is not the default
#   Prompt work always wins over decode on this server. A peer's prefill halts your
#   generation for its whole length, measured as a ~10x decode loss (40.4 -> 4.2 t/s)
#   while the peer prefills, and the worst sustained case in the 11 Nov capture was
#   7,654 tokens in 2,195 s = 3.5 t/s. A long prefill at 512k is minutes of silence.
#   Two conversations above ~350k tokens each also exceed the pool together and go
#   back to evicting each other once the store runs out, which at 240 GiB is about
#   seven million checkpoint-tokens between them. If you want two conversations to
#   feel like one, this is the right script; if you want one conversation to be as
#   fast as possible, use start-qwen38-512k.sh.

set -euo pipefail
cd "$(dirname "$0")"

export PROFILE="${PROFILE:-512k-2s}"
export SESSIONS="${SESSIONS:-2}"
# Hard gate, same value the 1M profile uses. The two-slot plan is 118.7 GiB against
# a 116 GiB limit, so this profile runs on the plan being ~14 GiB pessimistic — and
# a reboot resets iogpu.wired_limit_mb to the macOS default of about 96 GiB, at which
# point two slots fail partway through a long prefill rather than at launch. The check
# runs on every start. To raise it:
#   sudo sysctl iogpu.wired_limit_mb=118784      # the value this box already carries
#   sudo sysctl iogpu.wired_limit_mb=122880      # 120 GiB, if you want margin over the plan
#   sysctl -n iogpu.wired_limit_mb               # check it took
# Override the gate deliberately with WIRED_MIN_MB=0 (warn only).
export WIRED_MIN_MB="${WIRED_MIN_MB:-118784}"

exec ./start-qwen38-512k.sh "$@"
