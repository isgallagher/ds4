# The serving path — specification

[README](../README.md) · design in the private project notes: §9 (REQ-11) · procedure: [CUTOVER.md](CUTOVER.md)

**What this file is for.** The design says what we decided and why. This file says **what
must be true of the running box, and which command proves each one** — so a change is
checked against a list instead of against someone's memory of the design. Every row was
read from the tree or measured on the box, and every row names its enforcer and its gate.
A row with no gate is marked as such: it is a wish, not an invariant.

**Line numbers are from the two pins named in `build-router.sh` and `CONTRACT_REF`
(`7b923e60` for llama.cpp, `f231d4e` for ds4). Re-derive before quoting one elsewhere.**

## 1. Vocabulary

| word | what it names on this box |
|---|---|
| the **router** | llama.cpp's router, run by our `ds4-router` binary in router mode. It owns port 8080, the model list, the wait queue, and the child lifecycle |
| the **shim** | the same binary in child mode, spawned by the router once per loaded model. It translates, supervises, and answers the router's state channel |
| the **engine** | `ds4-server`, the child of the shim, which does every token |
| the **row** | one model's line in `~/.ds4/router/models.table` (template `router/models.table.in`): the launcher or `ds4-server`, plus `KEY=VALUE` knobs |
| the **service row** | the row whose first token is `[*]`: defaults every model inherits, overridden per row |
| the **section** | one model's stanza in `~/.ds4/router/models.ini` (template `router/models.ini.in`), in llama.cpp's preset format |
| **resident** | loaded now, holding its weights. Declared at startup by `load-on-startup`; released later by the idle unload |
| **wake** | the load a request pays when the model it wants is not resident. Measured in design §9.5: 11.3 s for Flash-Next |

## 2. Who owns what

| owner | owns | never owns |
|---|---|---|
| the section (INI) | the name, the GGUF path, `ctx-size`, `alias`, `load-on-startup`, `stop-timeout`, `mmproj` — llama.cpp's vocabulary only | any ds4 knob: `common/preset.cpp:322-331` throws on an unknown key and the router loads with `ignore_unknown_keys = false` |
| the row (table) | the store budget, the weights floor, sessions, the idle timer, the fetch, anything ds4-shaped | the model's identity or path — those come from the section |
| the shim | the translation from one vocabulary to the other, the child's argv when the row names `ds4-server`, the idle timer, the state channel | inference, and the weights themselves |
| the engine | every token, the KV store, the frame | the port (the router assigns it) |

## 3. Invariants

| # | Rule | Enforced by | Gate | Status |
|---|---|---|---|---|
| S-1 | Two models are never resident together beyond `--models-max`. The swap is serialised: the router unloads and waits for `UNLOADED` before it spawns | llama.cpp, `make_room()` `server-models-sched.cpp:276-313` | `router-acceptance.sh` (the held-behind-a-generation arm) | true |
| S-2 | The child binds `127.0.0.1` on a port the router assigned, so the router is the only door | the router forces `--host`/`--port`; the shim exports `PORT=`/`HOST=` after the row, so the row cannot override them | `router-proof.sh` P2, `ds4srv JOB=router status` | true |
| S-3 | The section holds only llama.cpp keys. A ds4 knob in it is a door that does not start | `common/preset.cpp:322-331` | `./build-router.sh` renders, then a router start is the only real test; `./router-residency-check.sh` starts one on a spare port | true |
| S-4 | **Where the section declares it, the shim translates it; a flag the shim does not translate must not be a flag the section declares.** Today: `ctx-size` → `--ctx`, `mmproj` → `--vision` | `ds4_shim.cpp` `child_mode` | `./router-shim-seam.sh` (argv equality + the real binary's acceptance) | true |
| S-5 | **A row's `KEY=VALUE` is in the shim's environment before any guard or argv builder reads it.** The defaults row first, the model row second, the router's own values last | `apply_env(row.defaults); apply_env(row.env)` in `child_mode` | `SELFTEST=1 ./router-stub-run.sh` arm 6 — it fails with the message naming this defect if the order regresses | true since 2026-12-14, **was false 2026-12-12→14** |
| S-6 | `[*]` sets a service-level default; a model row overrides only what it names; the router's `PORT`/`HOST` outrank both | `lookup_row` collects `[*]` on every pass; `apply_env` order | the dry run's `effective` line, plus the two-way precedence control (`[*]=7` + a row that sets only `KV_GB`, and a row that sets `IDLE_UNLOAD_MIN=3`) | true |
| S-7 | Residency is declared in the section, and **it cannot be duplicated**: more `load-on-startup = true` sections than `--models-max` and the router refuses to start (`server-models.cpp:940-944`) | llama.cpp | `./router-residency-check.sh` — live half, plus the control that two claims are refused | true |
| S-8 | **Residency does not exempt a model from the idle unload.** The resident model releases its weights when it is quiet and the next request pays the wake | the `[*]` row's `IDLE_UNLOAD_MIN=15` | `./router-residency-check.sh` static half — it FAILs if the resident model's effective timeout is 0 or unset | true since 2026-12-15, **was violated by me on 2026-12-14** |
| S-9 | The idle timer is **per child**, on that child's own `requests_in_flight`. `0` or absent arms nothing. On unload the shim SIGTERMs its engine (so the shutdown checkpoint is written) and exits **0** (a non-zero exit marks the model failed: `is_failed()` `server-models.h:121-124` — `status == UNLOADED && exit_code != 0`) | `ds4_shim.cpp`'s poll loop | `PORT=8127 IDLETEST=1 ./router-stub-run.sh` — 9 assertions: idle unloads, busy survives, `0` arms nothing | true |
| S-10 | Absent **or short** weights are refused before any fork, and the refusal cites the byte counts it compared | the shim's weights gate, reading `WEIGHTS_MIN_GB` from the row | `SELFTEST` arms 5 (absent) and 6 (short, floor decides) | true since 2026-12-14 |
| S-11 | A row that names `ds4-server` produces the argv the launcher script produced, and the **real engine** accepts every flag | `ds4_shim.cpp` `FAMILIES` + `build_engine_argv` | `./router-shim-seam.sh` — argv equality against the launcher's own `exec:` line, then the single-instance refusal behind a lock the gate holds | true |
| S-12 | **No gate maps weights beside the serving box.** Every gate is model-free: a private lock a holder proves it took, a 5 s kill, or a section whose `model =` path cannot exist | the gates themselves | the gates refuse to run when their precondition is unproven (`the lock holder never proved itself`, `SEAM INCONCLUSIVE`) | true |
| S-13 | A running thing is identified by the property that makes it the thing, never by its name: the engine by executable path, the router by `--models-preset` | `ds4srv` `engine_pids()`, `router_pid()` | `./ds4srv jobs` and `JOB=router ./ds4srv status` naming the right pid | true since 2026-12-13 |
| S-14 | **llama.cpp is never edited.** `git -C ~/repos/llama.cpp-upstream status --porcelain` is empty before and after every router build (ADR-004) | `build-router.sh` refuses a dirty tree and re-checks after | `./build-router.sh` prints `their tree : still clean` | true |
| S-15 | The store directory is derived from model + context + rope frame, and a `KV_DIR` override that is not this run's directory is refused — two frames in one directory means the startup sweep deletes the other frame's checkpoints | `derive_kv_dir` + the guard in `engine_guards`; the same rule in the launchers | `./router-shim-seam.sh` (the frame is in the compared argv — a wrong frame reddens the equality check alone) | true |
| S-16 | A request naming a model that is not declared is refused at the door in milliseconds, and every name the client can send is declared | the router's `router_validate_model` (400), the engine's refusal (404, R2) | `SELFTEST` arms 1-4 (the name surface, the aliases, the undeclared name) | true |
| S-17 | **A row's declared KV budget must be reachable from the space free now plus what its store already holds; a row whose budget cannot be reached is refused before the fork, engine row or launcher row alike.** The store's held bytes count against the budget — a store at its budget with free space below the budget is normal (qwen3.8: 240 GiB budget, 240 GiB held, 199 GiB free) | `ds4_shim.cpp` `free_space_guard` | `SELFTEST` arm 7 (`stub-epsilon`, `KV_GB=999999`, a 4-byte file: the refusal names the budget and the weights gate passed); `build-router.sh` prints free and held beside the capacity line | true since 2026-12-15 |
| S-18 | **The router's three dylibs live under the directory its `LC_RPATH` names, and that directory has to survive a boot.** `ds4-router` is a stub: it links `@rpath/libllama-server-impl.dylib`, `libllama-common.1.dylib`, `libggml-base.1.dylib`, and `build-router.sh` bakes `BUILD_DIR/bin` into it as the rpath | `build-router.sh`'s `BUILD_DIR` default (`$HOME/.ds4/build/llama-router`), and the probe in `ds4srv doctor` | `./ds4srv JOB=router doctor` → `binary loads      rpath … survives a reboot`; the same probe goes red on a volatile rpath (`/tmp/*`, `/var/folders/*`) and on a binary dyld refuses | true since 2026-12-16, **was false 2026-12-12→16** |
| S-19 | **Exactly one ds4 job starts itself at login, and it is the router.** `com.ds4.serve-router` carries `RunAtLoad=true`; every other `com.ds4.serve-*` job carries `false` and stays loaded as a fallback. `./ds4srv stop` only boots a job out for the current boot — the installed plist is what a reboot reads | `launchd/com.ds4.serve-512k.plist` (`RunAtLoad=false`), and the sweep in `ds4srv doctor` over `$HOME/Library/LaunchAgents/com.ds4.serve-*.plist` | `./ds4srv JOB=router doctor` → `boot ownership      no other installed com.ds4.serve-* job is RunAtLoad`, or `boot conflict` naming the job and the fix | true since 2026-12-16, **was false** (both jobs were `RunAtLoad=true`) |
| S-20 | **The box boots with nothing resident** (owner, 2026-12-16: "I don't want any models to auto load"). Autoload stays ON, so the first request queues and loads instead of a 400; the service `[*]` idle timer still unloads whatever loaded | `router/models.ini.in` — `load-on-startup = false` in every section — and `models.table`'s `[*]` `IDLE_UNLOAD_MIN=15` | `./router-residency-check.sh` — 7 arms: no claimant, the service timer armed, the router's own startup line naming nobody, and no child spawned at all | true since 2026-12-16, **was false** (qwen3.8 claimed residency 2026-12-14→16) |

## 4. Conformance register — where the design and the box differ

Read the design §9 in the private project notes against the tree on 2026-12-15. Each row says which one is
wrong, because "the design says X" is only useful if someone checked.

| # | Design says | Box does | Verdict |
|---|---|---|---|
| C-1 | §9.6: "each child logs to `~/ds4-<model>.log`" | the shim opens no log file (`grep -c` 0 in `ds4_shim.cpp`); every child line goes to the router's stderr ring in `~/ds4-router.log`, prefixed `[port]`. `~/ds4-512k.log` is the **direct** job's log, not a router child's | **design is stale.** Gap G8 (no request id across the three log layers) is the real open item; a per-model file is a separate decision |
| C-2 | §9.3: "the router logs queue depth per model and refuses with **429 plus `Retry-After` past a configurable depth**" | depth is logged (`request for name=… queued at position N`, `server-models-sched.cpp:126`), but there is **no 429, no `Retry-After`, and no depth cap** anywhere in `tools/server` or `common` at this pin (grep: 0 hits). The only over-limit path is `throw std::runtime_error("model limit reached, try again later")` (`server-models.cpp:1247`), and a child failure surfaces as **HTTP 500** (measured in `SELFTEST` arms 5-7) | **design corrected 2026-12-15 (G35, session 49): §9.3 dropped the claim.** What a client actually sees is a queued request that waits, and a 500 if the child dies. A bounded refusal is not implementable in our shim — the queue is the router's and a queued request never reaches the child (S-14 bans editing their tree) |
| C-3 | §9.4: the shared store maximum is the **shim's** runtime job — "adds the per-model budgets, reads free space, and refuses a second load before its own child overruns the volume" | the sum is checked **at build time** in `build-router.sh`, and the only per-child free-space check was `engine_guards`, which ran **only for rows that name `ds4-server`** — the two launcher rows depended on their own scripts | **closed 2026-12-15 (G36 + G34, session 49, repo `c7b4573`):** `free_space_guard` runs before the fork for every row (S-17), and `build-router.sh` prints free space and held bytes beside the capacity line — budgets 368 GiB, stores hold 241 GiB, free 199 GiB → 127 GiB of headroom fits, 72 GiB left against the 100 GiB floor (warning, not a refusal) |
| C-4 | §9.2: "the row is where the model's own budget **and KV directory** are declared" | the directory is **derived** (S-15) and only the budget is declared | **design superseded by §9.13/S-15.** Derivation is the safer half: one place computes the name, so a row cannot point two models at one directory |
| C-5 | §9.9 rule 1: "an INI section for a model the child does not advertise is a **startup refusal, checked against the child's own `/v1/models`**" | nothing performs that check. The router validates names against its own declarations, and a child that cannot serve a name fails at request time | **partial, 2026-12-15 (session 49): `ds4srv doctor` now compares a loaded child's own `/v1/models` id with the router's declared name — model-free (no completion), and it prints MISMATCH with `bad=1` (a fake router+child control proved the red).** The refusal at spawn is still not built |
| C-6 | §9.7 acceptance: a 30-minute two-session alternating run; "store bytes never above the shared maximum"; "after `idle_unload_minutes`, RSS drops to the router's own footprint" | `router-acceptance.sh` last reported `fails: 0` on 2026-12-12; the store line is in tension with C-3; the idle-drop had **never** been observed live | **the idle drop is observed in the field log 2026-12-15 (`~/ds4-router.log`):** `idle 900s with no request in flight — unloading name=qwen3.8-flash-next` → `SIGTERM` → `shutdown requested, draining requests` → `persisting resident KV cache before shutdown slot=0 tokens=387487` → `exited status=0 (was_ready=1)` → a queued request reloads it (`11:19:19`, child 61663); the same sequence at `07:48:27` on deepseek-v4.1-flash (child 51552, the old binary skipped its store) and `08:51:44` on qwen3.8 (child 63578). The router's own RSS is 3.9 MB against a loaded child's 74.0 GiB (measured 23:0x), so the unload releases the weights and leaves the router. The store-maximum half is enforced at build time (C-3/G34); the 30-minute alternating run is `router-acceptance.sh`'s receipt |

## 5. Adding a model

1. `router/models.ini.in` — a section: `model`, `ctx-size`, `alias` (the variant names the
   engine accepts), `load-on-startup = false` unless you are moving residency, and `mmproj`
   if it has a vision encoder.
2. `router/models.table.in` — a row: `ds4-server` (every row names it since the 2026-12-18
   port, G43; a launcher script still works and is what the qwen rows were before it);
   plus `KV_GB`, `SESSIONS`, `WEIGHTS_MIN_GB`, and the per-box knobs (`PROFILE=`, `WARM=`,
   `CONTINUED=`). Nothing else: the idle timer comes from the service row.
3. Add the family to `FAMILIES` in `ds4_shim.cpp` — the rope frame's yarn factor, the
   native context, streaming, MTP (draft and timing), the ladder. A family nobody has run
   here is not added, it is refused.
4. `./build-router.sh` (renders both files, re-checks the store sum, keeps llama.cpp clean).
5. `./router-residency-check.sh` and `./router-shim-seam.sh` — both green before any restart.
6. `SELFTEST=1 ./router-stub-run.sh` if you touched the shim, and `IDLETEST=1` if you touched
   the timer.
7. `./start-router.sh --restart` **fired detached** — it SIGTERMs the model that answers the
   agent. Then read `GET /v1/models` for every declared name.

## 6. What each gate can and cannot see

| gate | sees | blind to |
|---|---|---|
| `./router-residency-check.sh` | a second residency claim, a missing or 0 idle timeout on the resident model, the router's own acceptance of the set | anything about a model's runtime behaviour |
| `./router-shim-seam.sh` | a flag the engine refuses, an argv that differs from the launcher's (including the store directory), a row whose launcher is gone | values the launcher computed at run time rather than from the row |
| `SELFTEST=1 ./router-stub-run.sh` | the name surface, aliases, an undeclared name, absent weights, **short weights decided by the row's floor**, and **the free-space guard on a launcher row (arm 7)** | whether the floor would have been read at all before S-5 — that is why arm 6 exists |
| `IDLETEST=1 ./router-stub-run.sh` | the timer unloads a quiet child, does not touch a busy one, and `0` arms nothing | a live 900 s window (C-6), and a shutdown checkpoint's contents |
| `CHECK=1 ./start-*.sh` | that a real binary accepts a launcher's argv | anything the shim does before the launcher runs |

**The rule these gates exist to enforce, from 2026-12-14/15:** a check must name the thing
that has to happen, cite the value that decides it, scope its grep to the model it is asking
about, keep its evidence on both paths, and **be proven to go red for the reason it names**.
Arm 5 of `SELFTEST` passed for two days over a dead guard because its negative case (a
missing file) is refused with or without the value under test.
