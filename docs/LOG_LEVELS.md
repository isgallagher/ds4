# Log levels — the design

Owner direction 2026-12-01: *"Maybe we need a whole LOG_LEVEL or DEBUG_MODE or some normalized,
standardized env var that does log level properly. Default can be INFO level where it prints
connections, sessions, prompt processing speed, decode speed, etc. DEBUG would be very verbose.
ERROR would only show errors."*

## What exists today, read this session

- `ds4_log_type` (`ds4.h:36-44`) is a list of **categories**, not levels: `DEFAULT`, `PREFILL`,
  `GENERATION`, `KVCACHE`, `TOOL`, `WARNING`, `TIMING`, `OK`, `ERROR`.
- `ds4_vlog` (`ds4.c:2105`) uses the category for one thing: the ANSI color when the stream is a
  TTY. **Nothing filters. Every call prints.**
- `server_log` (`ds4_server.c:10121`) prepends `MMDD HH:MM:SS` and writes to stderr.
- Call sites in `ds4_server.c`: `DEFAULT` 42, `KVCACHE` 24, `WARNING` 18, `GENERATION` 14,
  `PREFILL` 6, `TOOL` 1, and **`TIMING` 0, `OK` 0, `ERROR` 0 — inside the server**. Corrected
  the same day: across the whole tree those three are used (`TIMING` 9, `OK` 5, `ERROR` 15,
  mostly `ds4_tp.c`), so the finding is narrower and still real — **the server itself never
  logs at ERROR**, and its failures print as `DEFAULT`.
- Ad-hoc gates, each with its own name and its own rule: `DS4_CACHE_MISS_DEBUG` (2 sites),
  `DS4_MTP_SPEC_DISABLE` (2), `DS4_SERVER_DECODE_COALESCE_US` (1), `DS4_SERVER_BATCH_LOG` (1).
  **Only the two logging gates were absorbed** (`DS4_CACHE_MISS_DEBUG` → TRACE, alias honored;
  `DS4_SERVER_BATCH_LOG` → DEBUG). `DS4_MTP_SPEC_DISABLE` and `DS4_SERVER_DECODE_COALESCE_US`
  change engine behavior, not verbosity, and folding a knob into a log level is exactly the
  kind of hidden coupling this page exists to remove.
- The KV store logs through `kv_logf` (`ds4_kvstore.c:141`), which gates on `kc->log` being a
  non-NULL sink. That is a destination switch, not a level.
- **Measured volume, 2026-12-01:** 795 lines in the running log, of which **532 (67%) are
  `decoding chunk` progress lines** and 62 are `prompt start`/`prompt done`. The noise is the
  per-chunk lines, not the cache lines.

## The design

**Two axes, kept separate.** The category says what a line is about and stays. A level says how
much the operator asked for and is new on every call site. Category never implies level: the
`KVCACHE` category holds both the one-line-per-turn summary the operator wants and the per-image
noise he does not.

**Five levels.** `ERROR` < `WARN` < `INFO` < `DEBUG` < `TRACE`. A line prints when its level is at
or below the configured threshold.

| Level | Prints | Today's equivalent |
|---|---|---|
| `ERROR` | a request failed, or the store refused a write it was asked to make | nothing — errors print as `DEFAULT` |
| `WARN` | something degraded and the turn continued: a cache miss that costs a rebuild, an eviction, a refused checkpoint | the 18 `WARNING` sites, plus some `KVCACHE` |
| `INFO` | one line per event a person reads afterwards: connection, slot handoff, `prompt done` with totals, turn finish with decode totals, checkpoint stored / hit / evicted / kept | most of what is worth keeping in today's log |
| `DEBUG` | the per-chunk progress lines, the per-image embedding-cache lines, live-continuation match detail, the image span-set diagnostic | the 532 noise lines |
| `TRACE` | token windows and decoded prompt content (`server_cache_miss_dump_window`) | `DS4_CACHE_MISS_DEBUG` |

**TRACE exists because DEBUG must be safe to leave on.** The token-window dump is the only place
prompt content leaves the process as text, and a log file gets pasted into transcripts. Anyone who
turns on DEBUG to see chunk progress must not also start writing prompt bytes.

**One control, read once.** `--log-level error|warn|info|debug|trace`, with `DS4_LOG_LEVEL` as the
environment form and the flag winning. The value is resolved at startup into one variable that
`ds4_vlog` reads. No new `getenv` call in a request path. `--debug` already means something else
(`ds4_help.c:253`, distributed-mode logs), so the new flag does not reuse it.

**Every line carries its level as a word** after the timestamp, so `grep ERROR` works on a file and
the launchers need no change.

**The cleanup that comes free:** `TIMING`, `OK` and the unused `ERROR` category stop being dead
enum members once a level is a separate argument, and real error paths move to `ERROR`.

## What it costs

One gate in `ds4_vlog` (`ds4.c:2105`), one resolved threshold set at startup, and a level argument
on the ~105 `server_log` call sites in `ds4_server.c`. It is mechanical and it is the whole of the
work: no file format change, no store effect, no restart beyond the one that ships it.

The cheaper shape — a category-to-level table with no call-site change — **does not work**, and the
measurement above is why: the 532 chunk lines share the `GENERATION` and `PREFILL` categories with
the summary lines the operator wants. Category alone cannot separate them.

## What shipped, and what is still an ask

**Built 2026-12-01 into patch `0020`** (binary `765175e2427715fe`, `build.sh` 27/27 applied
clean, `codesign -v` silent, byte-identity of a pristine chain against the tested tree on all
nine files, `ds4_test --server` ok, `test-kvstore-near-tail` PASS, seam check on the live argv
with `argv[0]` dropped: rc 0 and zero `unknown option`). The gate is a pure function
(`ds4_log_enabled`) and **T-13** covers the 13-row table; the mutation "always print" — the
shape the code was in — goes red on 6 rows.

**The default is a behavior change and it is deliberate.** At INFO the per-chunk progress lines
are gone; `prompt done %.3fs` and the `finish=` line still carry the prefill and decode totals
the owner asked INFO to show. If he wants the chunk lines back at INFO, that is one argument on
two call sites (`ds4_server.c` decode and prefill progress).

**Built 2026-12-14 — volume control on a refusal that repeats (binary `0ea3ed3d2967c549`).** The ladder's rung-key refusal re-fires on every progress callback, so one conversation printed 6,039 identical INFO lines in a day and the line stopped being a signal. The rule now lives in `rung_key_refuse_should_log` (`ds4_server.c`): **the first refusal per site prints, the repeats are counted, and one prints per 1,000** so a reader can tell a still-broken condition from a frozen counter. `delta=` (the render length minus the request length) is a field on the line, because that subtraction is the whole diagnosis. The level did not drop: a refusal that silences a checkpoint is operator signal, and DEBUG would have hidden the ratio that named the defect (6,216 refusals against 7 checkpoints written). Both reset edges are asserted by `test_rung_key_refusal_is_reported_once_per_conversation` — a rung that lands clears the state, and `request_live_state_clear` clears it so the next conversation gets its own first line. A counter that outlives the thing it describes does not fail, it silences.

**Still an ask:** nothing in this page needs the model. What needs the box is the field check
that the levels filter in practice — the private project notes M26, ask **F2**.

## Where this lands in the sequence

The identity diagnostic (see `KV_CHECKPOINT_FORMAT.md` §17) prints at DEBUG. The level system
therefore goes first, or the diagnostic buries the log at 4x its current size.

## 🔗 Related

- `KV_CHECKPOINT_FORMAT.md` §12 invariants I-13 and I-14, §17 the identity coordinate space
- `BUILD_PATCHES.md` — patch `0020` owns both changes
