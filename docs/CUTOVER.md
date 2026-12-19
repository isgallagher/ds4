# Cutover — prod, candidate, and the deterministic revert

> The rules that must hold on the running box, and which gate proves each one, are in
> [SERVING_SPEC.md](SERVING_SPEC.md). This file is the procedure; that file is the contract.

One job per profile, one binary pointer, one decision rule. The agent that would
otherwise be asked to decide is served by the server being swapped, so the decision
lives in `ds4srv` and a human reads the receipt afterwards.

## The layout

| Path | What it is |
|---|---|
| `~/.ds4/serve/<job>/prod` | Symlink. The binary the job runs. This is prod. |
| `~/.ds4/serve/<job>/previous` | Symlink. Whatever prod was before the last flip. The revert target. |
| `~/.ds4/serve/<job>/prod.json` | What prod is: digest, git sha, promotion time, note. |
| `~/.ds4/bin/ds4-server.<stamp>` | Every binary ever served or replaced. The manual restore path. |
| `~/.ds4/cutover/LAST.json` | The last cutover or revert: state, from, to, reason. |
| `~/ds4-<profile>.log` | The job's log. launchd appends both streams. |

`serve-qwen38-512k.sh` resolves the pointer, verifies the binary it is about to run,
snapshots it, and execs the launcher with `DS4_BIN` set. `start-qwen38-512k.sh` runs
`${DS4_BIN:-./ds4-server}`, so a hand start with no pointer still runs the repo's own
build. The launchd job never changes, which is the point: a cutover is one symlink
write plus one graceful restart, and a revert is the same two things.

## Day to day

```sh
cd ~/repos/ds4
./build.sh                                   # installs ./ds4-server, snapshots the old one
codesign -v ./ds4-server                     # must print nothing
JOB=512k ./ds4srv cutover --dry-run          # pre-flight only. Kills nothing, writes nothing
JOB=512k ./ds4srv cutover --note "what changed and why"
```

`cutover` runs in this order and stops at the first failure, before it touches the box:

1. `codesign -v` on the candidate.
2. The seam gate: `env -u DS4_LOCK_FILE DS4_BIN=<candidate> CHECK=1 ./start-<profile>.sh`.
   This is the real binary parsing the real argv, and it stays model-free because the
   lock the live server holds stops it before `model_open`.
3. Prod seed. With no pointer yet, the binary the running process was started from
   becomes prod, because that is the observed truth. Nothing is invented.
4. Stop whoever holds the box. `SIGTERM` only. A process that will not exit inside 150 s
   aborts the run: it is still draining its in-flight turn, and force-killing it loses
   the shutdown checkpoint.
5. Flip `prod` to the candidate, keeping the old target in `previous`.
6. Start the job, or kick it if it is already loaded.
7. Wait for the server's own `listening` line in the log, read from a byte marker taken
   after the stop. Default ceiling 300 s.
8. The pass checks below.

## Staging a candidate — two traps, both measured on 2026-12-12

**1. A candidate must be named exactly `ds4-server`.** Every live-box check in `ds4srv`
is `pgrep -x ds4-server` (`server_pid`, `box_pid`, `foreign_servers`, `running_bin`), and
launchd names the child after the FILE the `prod` pointer targets. A candidate copied to
`~/.ds4/candidate/ds4-server.r2-2026-12-12-1940` therefore **serves the port perfectly and
is invisible**: the cutover printed `ok listening after 9s`, then
`CUTOVER FAILED — no ds4-server process on the box`, reverted a healthy server, and the
auto-revert reported the same false failure. `cutover` now refuses that name before it
touches anything. Stage it as a directory instead:

```sh
STAMP=$(date +%Y-%m-%d-%H%M)
mkdir -p ~/.ds4/candidate/r2-$STAMP
cp ./ds4-server ~/.ds4/candidate/r2-$STAMP/ds4-server
JOB=512k ./ds4srv cutover --target ~/.ds4/candidate/r2-$STAMP/ds4-server --note "…"
```

**2. `./build.sh` writes `./ds4-server`, and when `prod` points at that path the build
overwrites prod's target in place.** The running process keeps its old inode, so the
pointer, the file, and the process all disagree, and `cutover`'s "candidate IS prod" check
is a **path** comparison — it then reports the new bytes as the fallback, which is not a
fallback. The order that keeps the revert real:

```sh
cp ./ds4-server ~/.ds4/candidate/$STAMP/ds4-server               # the new bytes, named right
cp ~/.ds4/bin/ds4-server.<previous-stamp> ./ds4-server           # the repo path back to the
                                                                 # bytes actually running
codesign -v ./ds4-server
JOB=512k ./ds4srv cutover --target ~/.ds4/candidate/$STAMP/ds4-server --note "…"
```

`~/.ds4/bin/ds4-server.<stamp>` is the snapshot `build.sh` kept of the binary it replaced —
the layout table's manual restore path. After that order, `prod` is the candidate,
`previous` is the repo path holding the old bytes, and `./ds4srv revert` reverts for real.

## Who resolves the pointer — the direct job and a router child

There are two ways onto the same binary, and both must read the same pointer.

| Path | Who resolves `prod` | Evidence |
|---|---|---|
| the direct job | `serve-<profile>.sh` resolves it, verifies the bytes, snapshots them, and exports `DS4_BIN` | `serve-qwen38-512k.sh:33-46` |
| a router child | the **launcher** resolves it, because the shim runs `start-<profile>.sh` directly with no job wrapper to set `DS4_BIN` | `start-qwen38-512k.sh:412` — `BIN="${DS4_BIN:-$HOME/.ds4/serve/512k/prod}"`, then `[ -x "$BIN" ] || BIN="./ds4-server"` |

Until 2026-12-12 only the first row existed. A router child therefore fell through to
`./ds4-server` — the repo build — while `prod` pointed somewhere else, so the box served a
binary nobody cut over and no pointer write could change it. The symptom was specific and is
now named in the tool: `router-live.sh`'s P2 asks the child for `requests_in_flight`, and an
absent field means the child is not the prod binary (`c3a3862`, `bb5287a`). **If a child ever
behaves like an older build, read the pointer first:**

```sh
ps -eo pid,ppid,rss,command | grep '[d]s4-router\|[s]erve/512k/prod'   # argv[0] names the file
ls -l ~/.ds4/serve/512k/prod                                            # and where it points
cat ~/.ds4/serve/512k/prod.json                                         # digest + git_sha
```

Measured on the router that serves now: the child's `argv[0]` is
`~/.ds4/serve/512k/prod` (`ps` prints it with `$HOME` expanded), that symlink is `~/.ds4/candidate/r4c-2026-12-12-2232/ds4-server`,
and `prod.json` reads `6323360071e2f51a` / `git_sha 107910d` — pointer, file, and process agree.

The router job itself has no pointer (`~/.ds4/serve/router/` does not exist): `JOB=router` runs
`$REPO/ds4-router` directly (`ds4srv:83`). So a router rebuild is in place, and the running
process can be older than the file — `serve-router.sh:113` prints the digest at each start
(`serving router a69c3713945f2397`), and that is the line to compare against `shasum -a 256
ds4-router | cut -c1-16` when it matters which bytes are serving.

## A table row that names `ds4-server` — the shim owns the argv

`router/models.table`'s launcher column decides who builds the engine's command line:

| the row names | what the shim does | who owns the flags |
|---|---|---|
| a script (`start-qwen38-512k.sh`) | `/bin/sh <script>`, env as set by the row | the script |
| `ds4-server` (basename match) | builds the argv from its family table and `execv`s the engine | `ds4_shim.cpp` |

**Since 2026-12-18 (gap G43) every row names `ds4-server`:** the qwen3.8 and qwen4 rows
were the two that still named scripts. The scripts stay in the repo for the direct jobs
(the 512k fallback job runs `serve-qwen38-512k.sh`) and for a hand start.

The second row is the owner's ruling of 2026-12-14 ("we don't need launchers, we have the
router and the service"). What moved into the shim is only what a family needs and the INI
cannot say — the rope frame (part of the store directory name, so a wrong one deletes the
other frame's checkpoints at the startup sweep) and the architecture flags (streamed vs
resident, MTP, the rung ladder). Budgets, the weights floor and the idle timer stay on the
row. **A `ds4-server` row whose model matches no family in `FAMILIES` is a refusal, not a
guess** — only families proven on this box are listed.

The engine path resolves the pointer the same way the launchers do, in this order:
`DS4_BIN`, then `~/.ds4/serve/<PROFILE>/prod` when the row carries `PROFILE=` and the
pointer is executable, then `$HOME/repos/ds4/ds4-server` with a loud line saying the
cutover tool does not govern that binary. That order is not cosmetic — see the trap in the
section above.

The gate for this path is `./router-shim-seam.sh`, and it is the one that has to exist
because the shim is now a producer of argv for a consumer it does not control:

```sh
./router-shim-seam.sh                      # every row in the rendered table
./router-shim-seam.sh deepseek-v4.1-flash  # one name
```

It asserts three things per engine row: the dry run resolves to an executable, the argv
equals the `exec:` line the launcher script printed on this box (`--port` normalised,
because the router assigns it per spawn), and the **real** `ds4-server` accepts every flag
— proven by the single-instance refusal behind a lock this script holds, never by a stub.
A candidate still alive 5 s after it starts is killed, because a lock refusal lands in
milliseconds and anything still running is mapping weights beside the serving box. Both
assertions go red on their own mutation: a bogus flag trips the legality check and both
diffs, and a wrong frame in the family table trips only the equality check — which is the
reason that check exists.

## The pass checks

`JOB=512k ./ds4srv probes` runs the same set against whatever is live, and changes
nothing. Run it before you trust a cutover, and after.

| Check | Fatal | Note |
|---|---|---|
| `/v1/models` answers and carries a model id | yes | |
| `context_length` equals the profile (`524288`, `1048576`) | yes | catches a preset or flag that disagrees with the engine |
| one completion of 8 tokens returns HTTP 200 with tokens and text | yes | text may sit in `reasoning_content` |
| resident memory below `iogpu.wired_limit_mb` | yes | |
| the server's own `listening` line appears in the log inside the ceiling, **and** the port holder exists | yes | both halves: a line alone matched a previous process's output on 2026-12-12 and reported `listening after 0s` for a server that had not started |
| the server process exits before it listens | yes | reported with the last five log lines |
| `kv cache sweep … removed=N kept=N` | no | reported. A cold store is not a failure |

The reasoning-model detail is load-bearing. Measured on this box 2026-12-12: a
`max_tokens: 8` probe returns `finish_reason: length` with `content: ""` and the text in
`reasoning_content`. An assertion on `content` alone reverts a healthy server. The probe
accepts either field and requires `usage.completion_tokens` above zero.

Note also that ds4 has no `/health` endpoint: it answers `unknown endpoint`, so a
status-code check on `/health` fails on a perfectly healthy server. `/v1/models` is the
liveness probe.

## On failure

`cutover` flips `prod` back to `previous`, kicks the job, waits, and re-runs the checks.

- `REVERTED` — prod serves again, and the candidate stays on disk unbroken.
- `REVERT FAILED TOO` — the loud case. The message prints both pointer paths and the one
  command that restores by hand.
- `--hold` skips the auto-revert when a failing candidate must be inspected. The receipt
  records `held`.

Read the receipt before anything else:

```sh
cat ~/.ds4/cutover/LAST.json
JOB=512k ./ds4srv status
JOB=512k ./ds4srv logs 60
```

## After a pass

- `prod.json` carries the new digest and the repo sha, so prod is a rebuildable state and
  not a lucky file on disk.
- Read the store next: `grep -E 'kv cache sweep|batched mode' ~/ds4-512k.log | tail -2`.
  `removed=0` means the provenance frame matched and the store stayed warm.
- Soak it, then `JOB=512k ./ds4srv promote` blesses the binary in place with no restart.

## Measured cost

From the last full start on the 512k profile: 69.73 GiB of weights warmed in 11.8 s,
`listening` one second later, the first served turn 17 s after that, and a 2,319-file
store swept in the same second as listening. **A cutover costs about 30 seconds with no
service, and a revert costs the same again.** `LOAD_TIMEOUT` and `PROBE_TIMEOUT` are
environment overrides for the two ceilings.

## What the first run taught, 2026-12-12

**The cutover itself took 27 seconds** (11:52:52 → 11:53:19): the old hand-started server exited
inside 12 s of `SIGTERM`, the job reached `listening` 12 s later, the sweep kept 3,050 files
(`removed=0`), and the checks passed. Two later restarts came back in 9 s and 6 s with
`last exit code = 0`, so each one wrote its shutdown checkpoint.

**A verb that ignores a flag it does not parse will act when you meant to ask.** `revert` took
no arguments, so `./ds4srv revert --help | head -2` ran a real revert: it flipped the prod
pointer, and then `head` closed the pipe and SIGPIPE killed the script before the restart. The
box was left with the pointer naming one binary and memory running another — a restart would
have silently served the old build. Every verb now refuses an argument it does not know, and
`status` prints `MISMATCH` with both paths and the two repair commands whenever the pointer and
the running binary disagree. **The general rule: a piped control script is a half-run control
script, so never pipe these verbs into `head` — read the whole output or redirect it.**

## What this is not

- **Not a build.** `build.sh` builds and installs. `ds4srv` decides which binary the
  server runs and when.
- **Not a second server.** One engine runs on this box at a time, so a candidate cannot
  be proven while prod serves. That is why the checks run after the flip, and why the
  revert has to be one command that a script can decide to run.
- **Not the patch contract.** `docs/BUILD_PATCHES.md` owns that, and §Swapping the live
  server points here.
