# ds4 — patch-based build runbook

`build.sh` + `patches/` make the local combined build reproducible: **fetch
upstream `main` → apply the upstream PR patches → apply our patches → build
`./ds4-server` → install + re-sign**, without touching the working tree or any
branch. The **patch files are the build contract**, not any branch: the build is
deterministic for a given (upstream commit + patch set).

This file is the runbook for changing that contract. Read it before editing
`build.sh`, `patches/`, or swapping the running server.

## The contract on pin f231d4e (2026-12-19) — 40 commits, taken by merge, nothing to resolve

The pin moved `893c405 → f231d4e`: **40 upstream commits** to the last V4.1 Metal SSD
commit before Mistral 5 — the V4.1 SSD expert-dispatch work (`a804790` runs the experts
as gate and up are ready; `a6de644` starts down projections on the resident router prefix;
`f231d4e` gates the regression test on the progressive dispatch), plus the V4.1
vision-pairing, steering and two-Mac TP commits. Upstream measured the two dispatch
commits on M5 Max IQ2 22.34 → 22.90 tok/s and MXFP4 16.93 → 17.50 on 128-token prose
prompt runs, plus 0.39 ms per IQ2 token. Upstream touched 45 files; four of them are
in the 18 paths the contract carries (`ds4.c`, `ds4_metal.m`, `Makefile`, `ds4_help.c`),
and `git merge-tree --write-tree` reported a clean tree — the merge (`60de9a8`) agreed,
auto-merging all four. **Coverage was proved on lines, not on files:** our added lines at
the old base against our added lines at the new base — **14,531 out, 14,531 in, 0
lost**. The patch is regenerated as **`patches/0021-contract-on-f231d4e.patch`, 18,462
lines, 18 files**, and the superseded file is kept at `patches/archive/893c405/`.

**Why the pin stops at f231d4e and not `main`.** Upstream `main` past it carries Mistral 5
(10 commits, 2026-12-18/19); `git merge-tree` of the contract with `main` reports conflicts
in `ds4_server.c` and `tests/test_server_vision_live_state.py` (two of the 18 paths).
Mistral 5 is a model this box does not serve; the V4.1 Metal SSD commits are before it.
The branch carries the pin, so the move made `contract/f231d4e`; `contract/893c405` is
kept as the previous pin.

**Verification, run on the new pin (2026-12-20 01:29-01:33).** 1 `./build.sh` → exit 0,
`applied (clean)`, "built from upstream f231d4e36f86… + 1 contract patch (18462 lines)",
binary `8e72711d8fd4181c`, `codesign -v` silent, previous kept at
`~/.ds4/bin/ds4-server.2026-12-20-0129` (`1b65946a6c0b35b4`). 2 **byte-identity 18/18**
in a throwaway worktree at `f231d4e` + the new patch, compared against the merged tree.
3 `./ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail` →
`PASS`; `test-qwen-tool-disk-key` → the documented red at `read_published:247`.
Standing strings: `kv cache discarded reason` **0**, `entry kept` **1**, `DS4_KV_DISK_DIR`
**1**. `CHECK=1 ./start-qwen38-512k.sh` and `CHECK=1 ./start-qwen4-35b-1m.sh` →
`SEAM OK`. `router-shim-seam` PASS=9 FAIL=0 skip=0; `router-residency-check` PASS=7
FAIL=0; `router-stub-run.sh SELFTEST=1` PASS; `./build-router.sh` `their tree : still
clean` (router digest unchanged `476e0866e5f809d1`); `tests/test_qwen4_prompt_checkpoint`
compiles. **Field proof owed:** the next V4.1 child spawned after the restart runs
`8e72711d8fd4181c` (the progressive-dispatch commits live).

**Field proof FAILED and was fixed the same day (gap G46).** The restart fired at 02:00:02
rolled the router onto `476e0866e5f809d1` and the V4.1 warm answered `FAIL HTTP 500 — model
name=deepseek-v4.1-flash failed to load`; every V4.1 child exited 1 with `ds4: DeepSeek
vision sidecar does not match the language checkpoint` 44 ms after spawn. **Cause:** the
pin brought upstream `f966b230` (pair the V4.1 sidecar with the language checkpoint by
revision, ds4.c:75993-76001) and `router/models.ini.in` still named the pre-1214 encoder
(`DeepSeek-V4.1-Flash-Vision.gguf`, sha `cc283f03…`, `general.source.revision df42c109…`
= the target `download_model.sh` now calls `ds41f-vision-original`) beside the 1214 weights
(`general.source.revision 8108c1f4…`). **Fix:** `./download_model.sh ds41f-vision` →
`DeepSeek-V4.1-Flash-1214-Vision.gguf` (970,555,552 B, sha `3e31d657…`, revision
`8108c1f4…` = the language file), the INI's `mmproj` pointed at it, `./build-router.sh`
re-rendered. **The seam that proves it, run both ways:** `./ds4 --inspect -m <1214 gguf>
--vision <old encoder>` → exit 1, the pairing die (the control); `--vision <1214 encoder>`
→ the model summary, no die. Gates after the fix: `router-shim-seam` PASS=9 FAIL=0 skip=0,
`build-router.sh` their tree still clean. **What the gate set missed, and why:** every
check run before the fire is model-free, so none of them opened the two GGUFs (step 5
above is the response). The store was untouched — no ABI, envelope, or frame change.

**Field proof PASSED (2026-12-20 10:20-10:30, child 53570).** The owner switched back
to V4.1 and the child spawned through the shim with the paired encoder: `[shim] child
mode: … name=deepseek-v4.1-flash port=53570 … vision=/Users/ian/repos/ds4/gguf/
DeepSeek-V4.1-Flash-1214-Vision.gguf engine=/Users/ian/repos/ds4/ds4-server
family=DeepSeek V4.1 Flash`; the sweep read `removed=0 would_remove=0 kept=647
segments=1338`; `listening on http://127.0.0.1:53570` at 10:20:04; the resume loaded the
301,490-token frontier (`kv cache hit text RESPPROTO tokens=301490 text=1026335 quant=2
key=responses-visible load=343.4 ms`, the drift classifier accepted `loaded=301490
common=93406 prompt=304246`), and the turns answered: `prompt done 18.408s prefill=148.74
t/s new=2738 cached=301490` → `finish=tool_calls 81.073s decode=21.37 t/s`; later turns
19.48 / 19.33 / 17.16 / 17.83 t/s at ctx 305k-325k, prefill 186-204 t/s. **The pin
move's decode gain, measured on the same session:** the pre-pin build (child 58434,
binary `1b65946a6c0b35b4`) read 16.24 / 15.79 / 14.31 / 14.45 / 13.45 / 9.73 t/s at ctx
8k-121k; the `f231d4e` build (child 53570, binary `8e72711d8fd4181c`) reads 21.37 /
19.48 / 19.33 / 17.16 / 17.83 t/s at ctx 301k-325k.

## The contract on pin 893c405 (2026-12-16) — 37 commits, taken by merge, nothing to resolve

The pin moved `9954874 → 893c405`: **37 upstream commits**, the V4.1 SSD-prefill and
ROCm improvements the owner asked for. Upstream touched 10 files between the pins;
**two of them are in the 18 paths the contract carries** (`ds4.c`, `ds4_metal.m`), and
`git merge-tree --write-tree` reported a clean tree — the merge (`31706d9`) agreed,
auto-merging both. **Coverage was proved on lines, not on files:** our added lines at
the old base against our added lines at the new base — **13,655 out, 13,655 in, 0
lost**. The patch is regenerated as **`patches/0021-contract-on-893c405.patch`, 17,422
lines, 18 files**, and the superseded file is kept at `patches/archive/9954874/`.

**Verification, run on the new pin (2026-12-16 23:46-23:59).** 1 `./build.sh` → exit 0,
`applied (clean)`, "built from upstream 893c405… + 1 contract patch (17422 lines)",
binary `8a30b23397c6b66c`, `codesign -v` silent, previous kept at
`~/.ds4/bin/ds4-server.2026-12-16-2346` (`2f9b0aa110d3a6ef`). 2 **byte-identity 18/18**
in a throwaway worktree at `893c405` + the new patch, compared against the tested tree.
3 `./ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail` →
`PASS`; `test-qwen-tool-disk-key` → the documented red at `read_published:238`.
Standing strings: `kv cache discarded reason` **0**, `entry kept` **1**,
`DS4_KV_DISK_DIR` **1**. `CHECK=1 ./start-qwen38-512k.sh` and
`CHECK=1 ./start-qwen4-35b-1m.sh` → `SEAM OK`. `router-shim-seam` PASS=5 FAIL=0 skip=2;
`router-residency-check` PASS=7 FAIL=0; `router-stub-run.sh SELFTEST=1` **16 PASS**;
`./build-router.sh` `their tree : still clean`. **The branch carries the pin, so the
move made `contract/893c405`; `contract/9954874` is kept as the previous pin.**

**The llama.cpp contract moved to v1.2.0 in the same pass** (`LLAMA_CONTRACT_REF`
`cbd157412 → 7b923e60`, the tag's commit, 167 commits). `build-router.sh` now refuses
a checkout whose HEAD is not the pin — the build reads the working tree (`cmake -S
$LLAMA_SRC`), so the pin was only a claim until this gate. Built router digest
`2ea6457b2258f07b`, the dylibs in `~/.ds4/build/llama-router/bin` at `1.3.0`, tree clean.
The router's `server-models.cpp` is unchanged between the two pins; the shim's macros
and state names are unchanged.

**Live smoke, run after the detached restart (2026-12-17 00:42:49; receipt
`~/.ds4/router/restart-fire-2026-12-16-2330.log`).** Router pid 47350, digest
`2ea6457b2258f07b`; the warm completion loaded `deepseek-v4.1-flash` in 6 s;
`JOB=router ./ds4srv doctor` prints `binary verifies 2ea6457b2258f07b` and
`binary loads`. The V4.1 child 47436 (00:42:57) runs the new engine: its sweep reads
`version=4 payload_abi=3 frame=e077f3 removed=0 kept=21`. **The resume forked:**
`kv cache hit text tokens=267669 load=244.2 ms` → `responses disk checkpoint forks from
client re-render loaded=267669 common=172243 prompt=267870; file kept, searching below
the fork` → the session rebuilt 267,870 tokens in 794.8 s at 337 t/s. G18 recurrence,
cause not established.

**Verification record, 2026-12-17 (session 52) — the resume fork is classified on text:
a tokenization drift reuses the stored token history (`db07bae`, regen `f5626fb`; binary
`d9749d78e19c98e9`).** The restart's resume at 00:43:03 forked (`loaded=267669
common=172243 prompt=267870`) and the guard rejected the payload on token ids; the turn
rebuilt 267,870 tokens in 794.8 s. **Evidence:** the divergence at 172,243 is 271 tokens
into turn 31's generated thinking span (`prompt=171972 out=1406`, 23:39:05 MST — the
session file's usage maps exactly to the log's `chat ctx=171972..172022:50`); the payload
was written 00:42:04 (267,669 tokens, `responses-visible` key, key text 919,113 bytes
matched the request as a byte prefix) and evicted 07:40:57, so the stored ids are gone and
the shape is unclassified for this instance. Two shapes exist in the record: a
tokenization drift — same text, different ids, the KV holds the sampled non-canonical
tokenization (2026-10-09 capture: three tokens for `steam/logs` against two) — and a
client replay that dropped a word the engine sampled (2026-12-13 capture: ` if`).
**The fix:** `ds4_kvstore_token_text_prefix_agrees` renders the stored token history and
compares it byte-wise with `prompt_text`; same text → accept the payload and continue
from its ids (`responses disk checkpoint tokenization drift`), text differs → keep the
reject and search below the fork. The guard now runs for every visible-keyed Responses
load, not only when the live slot also forked: a fresh slot has no live compare to warn
it. **Gates:** `./build.sh` applied clean, 17,495 lines, 18 files, binary
`d9749d78e19c98e9`, `codesign -v` silent, previous kept at
`~/.ds4/bin/ds4-server.2026-12-17-1049` (`cd4b451c64bd96dd`); byte-identity 18/18;
`./ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail` → `PASS`
with the new `drift_text_case` (mutation dropping the mismatch check turns it red at
`abdcef`); `test-qwen-tool-disk-key` → the documented red at `read_published:238`;
strings 0/1/1; `CHECK=1` SEAM OK both launchers; `router-shim-seam` PASS=5 FAIL=0;
`router-residency-check` PASS=7 FAIL=0; `build-router.sh` tree clean. **Field proof owed:**
the next resume fork on a drift accepts instead of rebuilding; a content fork keeps the
rebuild. The binary is installed; the detached restart puts it live.
**Verification record, 2026-12-18 (session 53) — the ds41 compartment layout and the checkpoint-tree removal rule (docs/KV_CHECKPOINT_FORMAT.md §23; design §14).** DeepSeek V4.1 Flash wrote its whole payload at every frontier because `ds4_session_payload_state_bytes` and `ds4_session_payload_row_bytes` returned 0 for every family but Qwen3.8. The ds41 payload now splits on its growing part: the state segment holds the 13-u32 header (tag `0x413431`), the token list, the logits row, the 40 bounded windows and the unfinished-pair fields (`previous_kv`/`previous_score` when pos is odd); a row range `[start,end)` holds the compressed and index entries of its tokens — 6,400 bytes a token (7,680 a 2-token pair for owners 0..2, 2,560 a token for owner 3). A range start sits on the 2-token pair; an odd end is legal only at the checkpoint's own frontier. No boundary row for ds41 (entries are indexed by absolute position). `ds4_session_save_state_payload`, `save_rows_payload`, `load_state_payload`, `load_rows_payload` gain the ds41 branch; `ds4_session_payload_row_align` exposes the family's block (4 Qwen3.8, 2 ds41) so the store's carry rule and segment-size check are one code path; `kv_cache_store_live_prefix_text` sends Qwen4 and ds41 to the compartment writer; the manifest index reader checks the common even start and the engine's row loader checks its own family's rule; the bf16 index-key view converts per row range (the state load zeroes the flag) because a compartment load arrives in any order. **The tree rule (design §14):** `kv_tree_child_counts` builds the children from the inventory (`parent_sha`, layout bit 0, `parent_tokens` and the ids digests verified as the donor claim was); the retire rule's store-path donor mark skips a verified lineage donor, its boot-half derive skips a manifest with children, and the eviction victim scan picks among leaves only (the counts ride every memmove of the entry array). **Gates:** `./build.sh` exit 0, `applied (clean)`, 18,097 lines, 18 files, binary `2416579e9d89f1f5`, `codesign -v` silent, previous kept at `~/.ds4/bin/ds4-server.2026-12-18-1259` (`d9749d78e19c98e9`); byte-identity **18/18** in a throwaway worktree at `893c405` + the regenerated patch; `./ds4_test --server` → `server: OK`, `ds4 tests: ok` (rebuilt with `CC=/usr/bin/clang`); `test-kvstore-near-tail` → `PASS` with the new `tree_case` (three mutations red: the evict tree filter at the root-survives assert, the derive skip at the superseded assert, the store-path `!lineage` skip at the same assert); `test-qwen-tool-disk-key` → the documented red at `read_published:242` (shifted from 238); strings discarded 0 / entry kept 1 / `DS4_KV_DISK_DIR` 1; `CHECK=1` SEAM OK both launchers; `router-shim-seam` PASS=5 FAIL=0 skip=2; `router-residency-check` PASS=7 FAIL=0; `./build-router.sh` `their tree : still clean` (router digest unchanged `2ea6457b2258f07b`); `tests/test_qwen4_prompt_checkpoint` compiles. **The payload ABI stays 3 and the envelope stays v4** (docs §23.4): the existing V4.1 files are version-2 whole payloads and stay readable, so no sweep and no store invalidation; the old build reads a ds41 manifest as a miss (its compartment loader refuses a non-Qwen3.8 session). **Field proof owed:** on the V4.1 child a `reason=near-tail` store reads `segments=a/b` with a small `a` (one range per turn when the donor's frontier is even) and `size_total` is the whole checkpoint; a restart loads it (`kv cache hit text … load=`). No model-free fixture builds a ds41 graph.
**Verification record, 2026-12-18 (session 53, later 2) — the qwen launcher port: every router row now names `ds4-server` (gap G43; docs/SERVING_SPEC.md §5, docs/CUTOVER.md).** The two qwen rows ran launcher scripts (`start-qwen38-512k.sh`, `start-qwen4-35b-1m.sh`) while only deepseek-v4.1-flash used the shim's family table, per the owner's 2026-12-14 order (get V4.1 working first, then port the other two). `ds4_shim.cpp`'s `FAMILIES` gains Qwen3.8-Flash-Next (resident, MTP draft 2 + timing, YaRN 2.0 → frame `yarn2`, native ctx 262144, ladder 131072) and Qwen4-35B-A3B (streamed, MTP, native 1M, ladder 0); the family struct gains `yarn`, `native_ctx`, `mtp_draft`, `mtp_timing`; `family_frame` derives the frame from the effective yarn (`yarn%g` above 1.0, `native` otherwise); `build_engine_argv` emits `--mtp-timing` / `--mtp-draft N` and sets `DS4_QWEN4_YARN_FACTOR` for the child; the yarn-vs-native guard refuses a ctx above the native depth without a yarn factor and a yarn factor at a native ctx. `start-model.sh` gains the family defaults (YARN and the frame, STREAMING, MTP, MTP_DRAFT, MTP_TIMING, CONTINUED, WARM, NATIVE_CTX) and the same guard, so `router-shim-seam.sh`'s reference (start-model.sh with `BIN=/bin/echo`) covers both rows. `router/models.table.in`: the two rows name `ds4-server` — qwen3.8 adds `CONTINUED=131072 WARM=--warm-weights PROFILE=512k` (the shim resolves `~/.ds4/serve/512k/prod` as the launcher did); qwen4 has no pointer (G19) and resolves the repo build. `router/models.ini.in`: the qwen3.8 section gains the `mmproj` key (the file the 512k launcher supplied by its own default) — the shim translates it to `--vision`. **Gates:** `./build-router.sh` their tree clean, router digest `476e0866e5f809d1`; `./router-shim-seam.sh` **PASS=9 FAIL=0 skip=0** — all three rows are engine rows, each argv equals start-model.sh's `exec:` line at its ctx (qwen3.8 37 words at 524288, qwen4 32 at 1048576, V4.1 33 at 1048576), the real binary accepted every flag and stopped at the lock; `./router-residency-check.sh` PASS=7 FAIL=0; `SELFTEST=1 ./router-stub-run.sh` PASS. **Deliberate differences from the old qwen launchers:** the qwen3.8 child now gets `--log-level debug` from the service row (the launcher ignored LOG_LEVEL — measured 143 children at `log level INFO` in the router log), and the argv order is start-model.sh's (the parser is order-insensitive). No patch regeneration: these files sit outside the 18 contract paths. **Field proof owed:** a qwen3.8 or qwen4 request through the router spawns its child through the new shim (`child mode: … family=Qwen3.8-Flash-Next engine=/Users/ian/.ds4/serve/512k/prod`; qwen4: `family=Qwen4-35B-A3B engine=/Users/ian/repos/ds4/ds4-server`), and the child listens and answers.
**Verification record, 2026-12-18 (session 53, later 6; build 2026-12-19 00:59) — the qwen4 visible suffix is the renderer's spelling (G39) and the text-prefix rebuild tokenizes segment-wise (G38).** The owner's qwen4-35b-a3b test (child 53568, spawned 22:40:53 through the new shim — the G43 qwen4 field proof) showed the rebuilds again: `22:46:38 live kv cache miss RESPPROTO live=15561 prompt=15576 common=8220 reason=token-mismatch` → `kv cache hit text tokens=6144` → `ctx=6144..15573:9429 prompt done 13.278s new=9429 cached=6144`, and `22:50:09 … live=16884 prompt=16922 common=11445` → `new=10774 cached=6144` (15.191 s). The `CACHEMISS_DEBUG` windows (130 lines, pos 8188-11477, base64 only) classify: at 11445 the live holds `271` (a 2-byte newline token) where the prompt holds `198,198` (two 1-byte newlines) — the G38 shape; at 8220 the live holds `248046` twice where the prompt holds it once (a doubled 10-byte ASCII token, the content-shift class). **G39:** `build_qwen_assistant_suffix` now writes the Qwen4-35B protocol renderer's own assistant-block text — the trimmed reasoning, the close marker directly, the trimmed answer, the qwen4 call spelling (`qwen4_assistant_call`) and the end marker followed by the newline — instead of the Qwen3.8 spelling (newline + close marker + blank line); the recorded visible key is then a byte prefix of the client's next prompt. **G38:** `render_qwen4_protocol` records its segment boundaries (`ds4_prompt_segment`: byte offset + control flag) on the request (`prompt_segs`) and on the live tool tail (`live_tail_segs`); `ds4_tokenize_segmented` tokenizes a suffix slice at those boundaries (control segments through `ds4_tokenize_rendered_chat`, content segments through `ds4_tokenize_text`); `build_live_prompt_suffix` and `ds4_kvstore_build_prompt_from_exact_prefix_and_text_suffix` (now taking the text, the segments and the suffix offset) use it when segments are present; every other family and the multimodal path keep the whole-text tokenizer. **Gates:** `./build.sh` applied clean, 18,428 lines, 18 files, binary `7f0c2e2d89d6aace`, `codesign -v` silent, previous kept at `~/.ds4/bin/ds4-server.2026-12-19-0059` (`2416579e9d89f1f5`); byte-identity 18/18; `./ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail` PASS; `test-qwen-tool-disk-key` at its documented red `read_published:247`; strings 0/1/1; `CHECK=1` SEAM OK both launchers; `./router-shim-seam.sh` PASS=9 FAIL=0 skip=0. **Field proof owed:** the next qwen4 rebuild shows no fork at a newline boundary and the visible tier or disk lookup finds the frontier (`kv cache hit text` at the frontier depth, not 6,144).

**Verification record, 2026-12-19 (session 53 built; gates completed in session 54) — the fork-heal's ceiling is the text-agreement depth, not the token-id common prefix (gap G44; repo `6554794`, regen `9641174`, binary `bccbc273ef92f7a0`).** Measured 2026-12-19 08:42-10:22 (V4.1 child 50256, port 50256): the resume loaded the 795,664-token visible checkpoint (`kv cache hit text RESPPROTO tokens=795664 text=2687941 quant=2 key=responses-visible load=829.0 ms`) and the id compare forked at `loaded=795664 common=127801 prompt=785111` — the session's persistent tokenization drift. The drift classifier rejected the payload (the client's replay omitted the prior reasoning), and the fork-heal's ceiling was `loaded_common` = 127,801, so the walk passed over every mid-prefill rung the prefill had just written (66,155 / 131,691 / 197,227 / 263,323 / 328,299 / 393,835 / ... / 655,979). It found only the 8,811-token `responses-prompt` cold file (`kv cache hit text tokens=8811 load=265.8 ms`) and the turn re-prefilled `ctx=8811..785111:776300` in 2,090 s. The next three resumes loaded the rungs below the ceiling (66,155 at 09:21:58, 74,347 at 09:23:01, 82,539 at 09:24:15) and re-prefilled from there (`ctx=82539..786889:704350 prompt done 3473.095s prefill=202.80 t/s new=704350 cached=82539`). The rung guard refused at 10:15:15 (`reason=rung-key-not-a-render-prefix depth=721515 rendered=2476710 request_text=2698321 delta=-221611`). **The fix:** `ds4_kvstore_token_text_prefix_tokens` returns the number of stored tokens whose rendered text matches `prompt_text` as a byte prefix (`bytes_out` = the matched byte length); the fork-heal's ceiling for the walk is that token depth, not `loaded_common`. A tokenization drift agrees on text past the point the ids diverge, so a checkpoint at or below the text depth renders the transcript the prompt replays and the drift classifier accepts it. `ds4_kvstore_token_text_prefix_agrees` now wraps it (full stored length and >0 bytes). The fork log line gains `text=%d` beside `common=%d`. **Gates:** `./build.sh` exit 0, `applied (clean)`, 18,457 lines, 18 files, binary `bccbc273ef92f7a0`, `codesign -v` silent, previous kept at `~/.ds4/bin/ds4-server.2026-12-19-1105` (`7f0c2e2d89d6aace`); byte-identity **18/18** in a throwaway worktree at `893c405` + the regenerated patch; `./ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail` → `PASS`; `test-qwen-tool-disk-key` → the documented red at `read_published:247`; strings 0/1/1 (`text=%d` ×2); `CHECK=1` SEAM OK both launchers; `./router-shim-seam.sh` PASS=9 FAIL=0 skip=0; `./router-residency-check.sh` PASS=7 FAIL=0; `tests/test_qwen4_prompt_checkpoint` compiles. **Field proof owed:** the next drifted resume finds a rung above 127,801 and prefills only the tail (the fork line carries `text=` beside `common=`).

**Verification record, 2026-12-19 (session 54) — the boundary-row reader checks the payload's rows, not the session's old checkpoint (gap G45; repo `e35adde`, regen `3208ac9`, binary `bf7ce220a3a8c777`).** Found by the qwen4 swap field proof at 16:08:27 (fresh child 50723): the lookup found the 8,012-token frontier manifest, and the load refused it (`kv cache load failed RESPPROTO …: boundary predictor row is not below the checkpoint`); the walk refused 7959 and 7879 the same way and loaded the 6,144 cold file (`chat ctx=6144..7971:1827`). **Cause:** `qwen4_payload_read_boundary_row` compared the boundary depth (6144) with `s->checkpoint.len` — the old slot's 32 tokens — because the state segment is read before the new token list is installed. **Fix:** the reader takes the payload header's rows (`rows_total`); the caller passes `rows`; the write path keeps `s->checkpoint.len` (the rows being saved). **Gates:** `./build.sh` applied clean (18,462 lines, 18 files), binary `bf7ce220a3a8c777`, `codesign -v` silent, previous kept at `~/.ds4/bin/ds4-server.2026-12-19-1740` (`bccbc273ef92f7a0`); byte-identity **18/18** in a throwaway worktree at `893c405` + the regenerated patch; `./ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail` → `PASS`; `test-qwen-tool-disk-key` → the documented red at `read_published:247`; strings 0/1/1; `CHECK=1` SEAM OK both launchers; `./router-shim-seam.sh` PASS=9 FAIL=0 skip=0; `./router-residency-check.sh` PASS=7 FAIL=0; `tests/test_qwen4_prompt_checkpoint` compiles. No model-free fixture builds a Qwen3.8 graph. **Field proof PASSED (the swap test re-run, 18:50-18:51, child 59487):** `kv cache hit text RESPPROTO tokens=7930 text=24886 key=responses-visible load=22.5 ms` → `chat ctx=7930..8235:305` — the reload reached the frontier and prefilled only the 305-token tail. The same run's fork-heal exercised the G44 ceiling (`loaded=8214 common=7930 text=7930 prompt=8236` → the 7930 rung). **The swap script now replays the reasoning item as pi does (`c899364`):** the request sends `reasoning:{effort:xhigh, summary:auto}` and the transcript carries the reasoning item before the message item; without it the stored text held the sampled thinking and the prompt omitted it (17:47:18: `loaded=8012 common=7817 text=7817`).

**Verification record, 2026-12-19 (session 54, later 3) — G40 field-proven: an interrupted qwen4 turn dropped by the client resumes from the previous frontier (script `router-cancel-proof.sh`, repo `ba80024`; binary `bf7ce220a3a8c777`).** Measured 23:06-23:07 (qwen4 child 56717, detail `~/.ds4/router/cancelproof/2026-12-19-230622/log`): turn 1 stored its frontier at 7,931 tokens (`reason=near-tail`, reasoning key kind); turn 2 was a streaming request cut after 3 s and the cancel line read `generation cancelled mid-turn live=8011 visible-state=remembered-partial`; turn 3 replayed turn 1 only (turn 2 dropped) plus a new user message: `responses live checkpoint forks from client re-render RESPPROTO live=8011 prompt=7952 common=7931` → `kv cache hit text RESPPROTO tokens=7931 text=25503 key=responses-visible load=45.9 ms` → `chat ctx=7931..7951:20` — the reload reached the previous frontier and prefilled only the 20-token tail (the measured 15:05:48 case rebuilt 90,682 tokens in 179.6 s from the 6,144 cold save). The G39/G45 fixes carry the close; the cancel path keeps its 0013 remembered-partial rule. The script runs in about 40 s.

## The contract on pin 9954874 (2026-12-14) — one commit, taken by merge, nothing to resolve

The pin moved `68112aa → 9954874`: **one upstream commit**, "Download DeepSeek V4.1
Flash 1214 for Q2 and MXFP4", touching `docs/MODELS.md`, `download_model.sh` and
`tests/test_model_download.py`. **None of those three is in the 18 paths the contract
carries, and `git log 68112aa..HEAD -- <those three>` is empty — we never edited them —
so `git merge-tree --write-tree` reported a clean tree and the merge (`64f2ab4`) agreed.**
The patch is regenerated as **`patches/0021-contract-on-9954874.patch`, 16,599 lines,
18 files** (the same size as the previous pin's, because the base moved no line the
patch carries), and the superseded file is kept at `patches/archive/68112aa/`.

**Why the same day.** The commit is what names the December weights, and the owner had
already downloaded them: `gguf/DeepSeek-V4.1-Flash-1214-IQ2_XXS-Q2_K-imatrix.gguf`,
365,713,686,528 bytes (340.6 GiB), plus `gguf/DeepSeek-V4.1-Flash-Vision.gguf`,
970,555,552 bytes. Both moved from `~/repos/ds4-upstream/gguf/` into this repo's `gguf/`
— **a rename on one volume, not a copy**, so it cost no space and no minutes. `/gguf` is
gitignored (`.gitignore:12`), so weights can never dirty the tree or be committed.

**§Verification, run on the new pin (2026-12-14 21:53).** 1 `./build.sh` → exit 0,
`applied (clean)`, "built from upstream 9954874… + 1 contract patch (16599 lines)",
binary `c6e3f890b5ab7c55`, `codesign -v` silent. 2 **byte-identity 18/18** in a
throwaway worktree at `9954874` + the new patch, compared against the tested tree.
3 `./ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail` →
`PASS`; `test-qwen-tool-disk-key` → the documented red at `read_published:232`,
unchanged. Standing strings: `kv cache discarded reason` **0**, `entry kept` **1**.
`CHECK=1 ./start-qwen38-512k.sh` → `SEAM OK`. **The branch carries the pin, so the move
made `contract/9954874`; `contract/68112aa` is kept as the previous pin.**

**What is NOT done by this move:** the model is on disk and named the way the engine
expects, but nothing loads it yet. Serving it through the router needs a `models.ini`
section, a `models.table` row, and a launcher — and with `--models-max 1` it competes
for the one resident slot against the model this agent runs on. **No load was attempted:
opening a 340.6 GiB GGUF beside a server holding ~90 GiB on a 128 GiB box is the outage
this project has already had.**

**Verification record, 2026-12-16 (session 50) — the per-turn frontier reaches every family the store can write.** `ds4_server.c`: `kv_cache_maybe_store_prompt_tail` loses the `!ds4_engine_is_qwen4(s->engine)` clause pr1200 carried (when Qwen4exp was the only family ds4 served); since `91e46fd` the writer dispatches by family, so the frontier write follows the same dispatch. Measured before the change on child 49172: a 525k-token V4.1 conversation held only its `reason=cold` 8,811-token file (20:37:44) and one `reason=evict` write at 539,958 tokens (`size=3310.03 MiB save=876.8 ms`, 22:47:13), with zero `reason=near-tail` lines — the clause skipped the write before the coverage check, so nothing printed (I-11). 1 `./build.sh` → exit 0, `applied (clean)`, 16,766 lines, 18 files, binary `97430bfc7544ab00`, `codesign -v` silent, previous kept at `~/.ds4/bin/ds4-server.2026-12-16-0105`. 2 byte-identity **18/18** in a throwaway worktree at `9954874` + the regenerated patch (the file set diffed before and after: the same 18). 3 `./ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail` → `PASS`; `test-qwen-tool-disk-key` → the documented red at `read_published:232`. Standing strings: `kv cache discarded reason` 0, `entry kept` 1, `DS4_KV_DISK_DIR` 1. `CHECK=1` SEAM OK on both launchers; `router-shim-seam` PASS=5 FAIL=0; `router-residency-check` PASS=7 FAIL=0; `./build-router.sh` their tree still clean. **4 = the field proof, PASSED after the detached restart 2026-12-16 02:22:51** (new router pid 41684, V4.1 child pid 41822 on port 60184): `02:51:30 kv cache stored tokens=403106 reason=near-tail size=2473.87 MiB save=599.3 ms`, `02:52:43 tokens=404100 size=2479.95 MiB save=594.6 ms`, `02:54:41 tokens=407349 size=2499.81 MiB save=617.7 ms` — the per-turn frontier is written on V4.1 again, at ~2.47 GiB per turn and ~600 ms at 403k tokens. No unit test reaches this gate (it needs a live session); the field line is the gate. The resume from the shutdown checkpoint forked at token 252,530 (`loaded=402726 common=252530 prompt=402811`) and rebuilt 394,000 tokens in 1668.1 s — recorded in the private project notes (G18) as a V4.1 recurrence; cause not established.

**Verification record, 2026-12-16 (session 50) — the 1 KiB v4 envelope, the lineage pointer, and the row-carriage delta tail (docs/KV_CHECKPOINT_FORMAT.md §3, §6, §22; design §13 + §12.7).** One landing: `DS4_KVSTORE_FIXED_HEADER` 48 → 1024 (`ds4_kvstore.h`), `DS4_KVSTORE_VERSION_MANIFEST` 3 → 4, `KV_CACHE_PAYLOAD_ABI` 2 → 3, `DS4_SESSION_PAYLOAD_VERSION` 2 → 3; the lineage fields at header bytes 48-147 (`ids_digest`, `parent_sha`, `parent_tokens`, `parent_ids_digest`, `layout_flags` bit 0) and 876 bytes named reserved and required zero on read; the donor search by the lineage pointer with the byte-prefix search as the fallback; row-carriage (an aligned donor's frontier range is inherited too) with the boundary section in the state segment (count u32, then per entry depth u32 + the predictor row) — the boundary rows accumulate one per inherited short range; the coverage identity restated as `state_seg + Σ ranges == payload + boundary_framing` (framing = 4 + 4·count); G27's two report fixes (`new_bytes=` now counts the ranges this call wrote; `decode=` is frozen where the sampling loop ends). **Tests:** `lineage_case` in `tests/test_kvstore_near_tail.c` (donor by lineage where neither key text is a prefix; the digests equal; a touch keeps the fields; a claim naming nothing is refused and every range is rewritten), `compartment_case` re-cut for row-carriage (`save_rows_calls` 4 → 5 → 6, coverage + framing, the shallow frontier range stays), `retire_rule_case` re-cut with unaligned heads (1022 / 2046) so a retired head still has an exclusive range to lose. **Gates:** `./build.sh` exit 0, `applied (clean)`, 17,422 lines, 18 files, binary `2f9b0aa110d3a6ef`, `codesign -v` silent, previous kept at `~/.ds4/bin/ds4-server.2026-12-16-1411`; byte-identity **18/18** in a throwaway worktree at `9954874` + the regenerated patch; `./ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail` → `PASS`; `test-qwen-tool-disk-key` → the documented red at `read_published:238` (line shifted by these edits); `tests/test_qwen4_prompt_checkpoint` compiles; strings discarded 0 / entry kept 1 / `DS4_KV_DISK_DIR` 1; `CHECK=1` SEAM OK on both launchers; `router-shim-seam` PASS=5 FAIL=0; `router-residency-check` PASS=7 FAIL=0; `./build-router.sh` their tree still clean. **4 = the field proof, owed after the detached restart:** on the qwen3.8 child a `reason=near-tail` store at a per-turn frontier whose donor is the previous turn (`segments=a/b` with `a` small — one new range per turn when the donor's frontier is aligned), the sweep removing the v3/v2 files at boot (`removed=… reason=version`), and the load of a v4 manifest after a restart (`kv cache hit text … load=`). The store is a cache and the owner ruled a format bump's cold-store cost void (2026-12-14).


The pin moved `b3f5018 → 68112aa` (48 upstream commits, 55 files, +7,664/−883) and the
patch set changed shape with it: **`patches/0021-contract-on-68112aa.patch`, 15,303
lines, 18 files.** The 27 files it replaces are in `patches/archive/b3f5018/` and are
not applied on this pin. `build.sh` replays the one patch and nothing else.

**How it was made, and why not by replay.** Replaying 27 patches onto a moved base
answers whether patch *text* fits. Merging answers whether our change *coexists* with
upstream's, and that is the question a pin move has to answer. The method: apply all 27
onto `b3f5018`, commit that as one state (`/tmp/ds4-oldbase` at `3da4b59` does exactly
this), then `git merge 68112aa` with the real base. **One conflicted file, two hunks**,
both in `ds4_server.c`, both annotated in the source. Coverage was then proved on lines,
not on files: our added lines at the old base (`git diff b3f5018..3da4b59`) against our
added lines at the new base — **11,690 out, 11,690 in, 0 lost.**

**Two port fixes ride with it**, both found by running the whole suite and not by the
three-target gate: (1) eight test targets link `ds4_image.o` without the Metal object,
and our WebP path needs CoreFoundation/CoreGraphics/ImageIO, so those frameworks are in
`LDLIBS` on Darwin; (2) the disk-key fixture could not link three `ds4.c` symbols
upstream added, now stubbed in that file's existing style. **One upstream bug is fixed
here too:** `--log-level` parsed its value and then fell through the rest of the option
chain into `unknown option` + `exit(2)` (`ds4_server.c:17478` before the fix), so the
server refused its own flag. One `continue`. `DS4_LOG_LEVEL` worked all along because it
is handled above the loop.

**Verification record, 2026-12-11.** `./build.sh` → exit 0, `applied (clean):
patches/0021-contract-on-68112aa.patch`, 0 errors, 3 warnings (the two documented
`-Wpointer-sign` at the A3 base64 sites plus one `-Wsign-compare` at `ds4_server.c:15438`
from our own fork-bound code), `codesign -v` silent, binary `560bc1bf16939b5a`, previous
binary kept at `~/.ds4/bin/ds4-server.2026-12-11-0128`. `make test` → the only assertion
failure is the documented red `test_qwen_tool_disk_key` (**now at line 232, not 214** —
the port moved it), and `test-kvstore-near-tail` → `PASS` with zero link errors.
`CHECK=1 ./start-qwen38-512k.sh` and `CHECK=1 ./start-qwen4-35b-1m.sh` → **SEAM OK**
against the new binary, so both launchers' argv parse on the build this repo ships.

**Verification record, 2026-12-12 (R2 — the model-name refusal, repo `90dc375` + `10a77ac`).**
1 `./build.sh` → exit 0, `applied (clean): patches/0021-contract-on-68112aa.patch`, 3 warnings
(the two documented `-Wpointer-sign` and the one `-Wsign-compare`, now at `ds4_server.c:15522`
— shifted by these additions), `codesign -v` silent, binary `be021d3e881e063c`, previous
binary kept at `~/.ds4/bin/ds4-server.2026-12-12-1936`. **2 Byte-identity ran inside the
patch regeneration itself** (T-7 form: pin → stage → the change → diff with no file list):
18 files before and after, and `diff -q <staged tree>/ds4_server.c ./ds4_server.c` →
**IDENTICAL**. **3 `./ds4_test --server` → `server: OK`, `ds4 tests: ok`** (19 new
assertions in `test_server_model_name_servable`), and the mutation control: flip one of
them to `!` and the suite reads `ds4_server.c:21114: assertion failed` → `1 failure(s)`,
so the new test bites. `test-kvstore-near-tail` → `PASS`; `test-qwen-tool-disk-key` → the
documented red at `read_published:232`, unchanged. Standing invariant on the new binary:
`kv cache discarded reason` **0**, `kv cache entry kept reason=%s file=%s` **1**. **4 = the
live cutover and acceptance, PASSED 2026-12-12 19:41** — `CUTOVER OK`, prod
`be021d3e881e063c`, fallback `560bc1bf16939b5a` at the repo path, store warm
(`sweep removed=0 kept=3190`, then `kv cache hit tokens=266122 load=878.3 ms`). Against the
serving box: `no-such-model`, `deepseek-v4-pro` and `qwen3.8-flash-next-bogus` → **404**
with `param:"model"`, `code:"model_not_found"`; `/v1/messages` with a bad name → **404**
`{"type":"error","error":{"type":"not_found_error",…}}`; `qwen3.8-flash-next`,
`-reasoner`, `-chat`, `-no-think` and `qwen/qwen3.8-flash-next-reasoner` → **200**, with
`reasoning_content` present for the first two and absent for `-chat`/`-no-think`; no
`model` field and an empty `model` → **200** (the default fill). Each refusal logs
`model refused requested='…' served='…' reason=not-servable status=404`.

**The cutover trap this landing found is written into `docs/CUTOVER.md` §Staging a
candidate**: a candidate named `ds4-server.r2-<stamp>` served the port and was invisible to
`pgrep -x ds4-server`, so the run reported a false failure and reverted a healthy server.
`cutover` now refuses any candidate not named exactly `ds4-server`, and `wait_listening`
requires the port holder to exist before it accepts a `listening` line.

**Verification record, 2026-12-12 (R4 / R5 / R6 — the router becomes the serving path).**
The three pieces sit on opposite sides of the patch boundary, so they are recorded separately.

**Engine side — inside `patches/0021-contract-on-68112aa.patch`** (`32c4320` adds
`GET /status`, `651cc17` changes what it counts, `b3ed742` excludes the probing
connection, `107910d` regenerates: 18 files, 15,574 lines, byte-identity checked inside
the regeneration). `./build.sh` → binary `6323360071e2f51a`, cut over at 22:32:25 with the
note recorded in `~/.ds4/serve/512k/prod.json` (`git_sha: 107910d`). On the running binary:
`strings … | grep -c '"requests_in_flight"'` → **1** (the loose `grep -c requests_in_flight`
also matches the symbol and its `.cold` blocks — use the quoted form). What it answers, read
off the live child port 64193 at 23:25: `{"model":"qwen3.8-flash-next",
"requests_in_flight":0,"connections":0,"model_busy":false,"ctx_size":524288}`.

**Why `requests_in_flight` exists at all: `connections` was a lie behind a proxy.** The live
P2 check measured the model at rest with `connections=2`, stable — llama.cpp's proxy parks
its socket to the child, so a timer on that gauge would never have fired. The engine now
counts jobs on `s->head` plus slots assigned/busy, and it subtracts the connection that is
asking: a gauge that counts its own reader is never zero.

**Shim side — outside the patch, built by `build-router.sh`** (`69d0ade` the unload timer and
the store maximum, `c3a3862` the weights guard and the launcher's pointer resolution). The
shim is the same file as the router (`ds4-router`, two modes: llama.cpp's router in the
parent, `ds4_shim.cpp` in each child). `strings ./ds4-router | grep -c 'idle unload armed'`
→ **1**, `'refusing to load'` → **2**, `'FETCH_TARGET'` → **3**.

**The gates, re-run 2026-12-12 23:12–23:20 against the shipped `a69c3713945f2397` bytes**
(model-free, safe beside the box):

| Gate | Command | Result |
|---|---|---|
| name surface | `PORT=8123 SELFTEST=1 ./router-stub-run.sh` | **11 PASS** — aliases route, body verbatim to the child, undeclared name refused 400 at the door, gamma refused with the reason |
| inverted control | `PORT=8124 SELFTEST=1 NO_ALIAS=1 ./router-stub-run.sh` | **11 PASS** — with no `alias` declared every variant is refused, so the first run is not a mirror |
| R4 idle unload | `PORT=8127 IDLETEST=1 ./router-stub-run.sh` | **9 PASS, 3 arms** — idle unloads (router records exit 0, no failed flag, next request re-loads); `requests_in_flight=1` survives the same window; `IDLE_UNLOAD_MIN=0` arms nothing |
| R5 acceptance | `./router-acceptance.sh` | **`fails: 0`** (`~/.ds4/router/acceptance/LAST.json`, 22:50:59) — cold qwen4 **9 s**, switch back **15 s**, a cross-model request held behind a 700-token generation **57 s** and the held turn completed in full; both stores swept `removed=0` (`kept=3051` / `kept=4`) |
| G10 store maximum | `./build-router.sh`, negative control `FLOOR_GB=9000` | prints `budgets 336 GiB + weights 271 GiB + floor 100 GiB = 707 GiB against a 1858 GiB volume` and **refuses** when the sum does not fit |

**The stub gate went red first, and the guard was right.** `c3a3862` refuses a **zero-byte**
weights file, and the stub fixtures were empty placeholders, so alpha and beta failed to
load. The fixture changed, not the guard: `printf 'stub' > "$WORK/alpha.gguf"`
(`router-stub-run.sh:158`). A new guard is allowed to break a fixture whose artifact is a
placeholder — that is the guard working.

**R6 ships with the fetch deliberately NOT armed.** A missing or short weights file is
refused by name, with the path, the byte count, and the gate; `FETCH=1` plus
`FETCH_TARGET=<target>` in the shim's table would call `download_model.sh` through the
router's `downloading` state. Weight floors are set from `ls -l` on the real files (Qwen3.8
165.1 GiB → floor 60, Qwen4 105.9 GiB → floor 100); a floor above the real size would refuse
a good model and stop the box cold.

**The box is on the router, and the restart carries the store.** `JOB=router ./ds4srv
restart` fired detached at 23:24:17 → `serving router a69c3713945f2397`, and the four live
checks pass: P1 the agent's own id `qwen3.8-flash-next-reasoner` → 200 with reasoning, P2 the
child's `/status` → `requests_in_flight=0`, P3 `-reasoner` reasons and `-chat` does not, P4
`no-such-model` → 400. The agent's conversation continued off the checkpoint: `kv cache hit
text RESPPROTO tokens=76552 text=261898 load=217.5 ms`. Revert in one command:
`JOB=router ./ds4srv stop && JOB=512k ./ds4srv start`.

### Two gate facts this landing found, and both are load-bearing

**1. `./ds4_test` with no arguments is NOT the gate — `./ds4_test --server` is (§ step 3
below).** The bare command runs every group, including upstream's model-golden groups,
and on this box with `Qwen3.8-Flash-Next-Q4.gguf` it reports **`ds4 tests: 20 failure(s)`**
in `long-context`, `logprob-vectors`, `local-golden-vectors`, `metal-short-prefill` and
`metal-ssd-streaming-cache-pressure`. That is **not a defect in this contract**: three
binaries built from three different trees — this one, the old base (`b3f5018` + all 27),
and **bare upstream `68112aa` with no patch at all** — print the same 20 failures, and the
landing's list is **byte-identical to bare upstream's** (39 lines, `diff` clean; the old
base differs only in line numbers, shifted 29 by our own additions to `ds4_test.c`).
Read it as REQ-7: knowingly red, upstream's own, on this model file. The `server:` group
that our work actually touches prints `server: OK` in all three.

**2. `./ds4_test` loads the model, so it does not run beside a serving box.** Every
group that reads the golden vectors opens the GGUF and requests residency (its own line:
`residency requested in 365 ms … mapped 71400.44 MiB`). Two of them at once, next to a
server already holding ~89 GiB on a 128 GiB machine, is how this session's own requests
began answering `500 {"message":"Qwen3.8 prefill failed at token 148746"}` at 01:39 on
2026-12-11 — the agent's serving process survived, the in-flight turns did not. **The
model-free gates are `test-kvstore-near-tail`, `test-qwen-tool-disk-key` and the launchers'
`CHECK=1` mode, and they are the ones that run while the box serves.** Anything that opens
the model runs alone or after the box is stopped. (`DS4_LOCK_FILE` keeps them off the
server's instance lock — `ds4.c:63442` — and buys nothing against memory.)

## The contract today (2026-10-22) — HISTORY ON PIN b3f5018

> [!warning] Superseded on 2026-12-11 by §The contract on pin 68112aa above.
> The 27 rows below are the record of what the single patch contains, one concern per
> row with the measurement that justified it (REQ-2). The files are in
> `patches/archive/b3f5018/`. Nothing in this table is applied by `build.sh` on this pin.

Two groups, applied in this order. Group A is other people's upstream PRs that
we build on while they wait for merge; group B is our own fixes.

| # | File | What | Upstream state |
|---|---|---|---|
| A1 | `patches/upstream/pr1175.patch` | validate parent history before the live tool-ID shortcut | PR #1175 @ `4e8706d`, open |
| A2 | `patches/upstream/pr1169.patch` | preserve sampled tool-call spans/IDs across checkpoint restore; align committed EOS, tails, visible keys | PR #1169 @ `395a3ed`, open |
| A3 | `patches/upstream/pr1206-integrated.patch` | preserve the Qwen Responses live frontier when the client replays an emitted final-answer reasoning summary (and when it does not) | PR #1206 @ `a08bce5`, open — **stored integrated**, see §Why A3 is not the raw PR |
| A4 | `patches/upstream/pr1200.patch` | save eligible completed text-only Qwen Responses prompts as a `near-tail` checkpoint before generation. **Its eviction priority and its admission rule are overridden by B8 (2026-11-25): the `0.0` score for `near-tail`, the ×2 anchor score, the 6 h hit decay and the whole-store refusal are gone. Read this row for the tier, not for the policy.** | PR #1200 @ `d18057e`, open |
| A5 | `patches/upstream/pr1221.patch` | let the memory-text tier survive images (fixes #1214) | PR #1221 @ `2b720e8`, open |
| A6 | `patches/upstream/pr1212.patch` | fix the Qwen Chat tool-turn disk checkpoint key for reasoning-echo histories (fixes #1211) — the turn persisted a reasoning-free alias, so the next return could not match it | PR #1212 @ `a05decc`, open. **Regenerated 2026-10-31 against upstream `c97964b`** — context only: upstream added lines at the same `.gitignore` spot and extended the `clean:` block, so the old file left markers; the new one applies clean after A1–A4 |
| A7 | `patches/upstream/pr1216.patch` | pick the **longest** text-prefix disk checkpoint in one pass, and stop re-hashing the prompt per candidate | PR #1216 @ `402c80b`, open |
| A8 | `patches/upstream/pr1197.patch` | accept WebP images on macOS through ImageIO (a pasted WebP used to answer a generic 400) | PR #1197 @ `cea545e`, open |
| B1 | `patches/0001-responses-accept-nonterminal-status.patch` | accept non-terminal item status + drop unknown item types on Responses replay (the "400 API" fix) | ours, no PR |
| B2 | `patches/0002-responses-heal-forked-checkpoint.patch` | fork-heal in the miss path | ours — **PR antirez/ds4#1194 CLOSED 2026-12-11, upstream did not take it.** The concern ships inside the generated contract patch, and its mechanism is now **keep + bounded search** (C11(c): `ds4_kvstore_lookup_bound` / `find_text_prefix_bound` / `try_load_text_bound`), not the discard-on-request the PR proposed — that shape was ruled out on 2026-11-28 |
| B3 | `patches/0003-responses-cache-miss-probe.patch` | `DS4_CACHE_MISS_DEBUG=1` first-diff window on a miss (diagnostic only) | ours, diagnostic |
| B4 | `patches/0004-responses-vision-block-continuation.patch` | copy the full vision block into the live KV continuation suffix | ours, no PR |
| B5 | `patches/0006-vision-embedding-cache-fingerprint-key.patch` | key the vision embedding cache on the pixel fingerprint (SHA-256 of decoded width/height/RGB, the KV tier's identity) instead of exact client bytes, so a client re-encoding the same pixels turn to turn still hits | ours, no PR |
| B6 | `patches/0007-responses-fork-guard-visible-keys.patch` | narrow the B2 fork guard to **visible-keyed** checkpoints, load side and store side: a `token-text` payload is byte-verified against the incoming prompt by the loader, so the token-id compare produced false positives — it discarded long spliced checkpoints and kept short fresh ones. Measured need: 2026-10-29, two clients on one resident session, 294,912-token payload discarded → 436.664 s re-prefill vs 4.459 s for the same switch class | ours, no PR (supersedes nothing; B2 stays the visible-key safety net) |
| B7 | `patches/0008-kv-discard-reason-per-decision-site.patch` | `kv_cache_discard_disk_entry(s, slot, path, reason)` — the three discard sites get distinct reasons (`forked-payload`, `cold-prefix-sync-failed`, `prompt-sync-failed`, `cancelled-during-*`) instead of one `prefill-failed`. Diagnostic only: same unlink, same invalidation. **Later narrowed twice on 2026-11-28:** `forked-payload` became a *keep* reason under B11, and the two sync-failure reasons followed it under B13 — the discard helper is now deleted from the server, so the only deleters left are the store's capacity eviction and the startup sweep | ours, no PR |
| B8 | `patches/0009-kv-tail-pool-standing-in-the-store.patch` | **SUPERSEDED 2026-11-28 by M21 part 1: the supplementary pool is deleted.** What `0009` owns today is the store's single eviction against `--kv-disk-space-mb` and the `--kv-cache-evict-order=read|write` switch (`kv_evict_rank`); `resident_sessions` survives only as the number the batched-mode startup line prints, and `evicted reason=near-tail-bound` can no longer occur. Everything below is the file's history — why it is named a pool at all — not the behaviour of the build. **Two things about the supplementary (`near-tail`) pool: how big it is, and what the store is allowed to do to it.** **(1) Size (as before):** per resident session — cap 16 GiB → 16 GiB × sessions, entry limit 2 → 2 × sessions, from `ds4_kvstore.resident_sessions` set to `slot_count`. `0` reads as `1`, so single-session behaviour is unchanged and A4's test passes untouched. **(2) Standing (added 2026-11-25, owner ruling "always delete the oldest" after his own diagnosis "it was working until the kv cache store filled up, then it started fucking up when it started evicting"):** A4's `pr1200` scores every `near-tail` checkpoint at `0.0` (`/* Supplementary snapshots must leave before any ordinary checkpoint. */`), so the frontier left **before** every ordinary file, while `cold`/`evict`/`shutdown` anchors scored **double** and stayed. Measured in the live store the same day: 240 GiB with **380 MiB** free, **28 files / 168.8 GiB never read once and idle > 12 h**, only 5 files ever read, and two `shutdown` anchors from the 24 Nov 13:43 restart (17.5 GiB, 0 hits) still protected. The owner's own log proved the cost: `29c2419a…` (41,234 tokens) served three turns at 12:11:32, 12:12:42 and 12:14:32 and was gone 90 minutes later, while the 216k conversation resumed from `196608` every turn and paid **19,284 → 19,684 → 20,031 tokens (31–54 s)** because its frontier write was refused. **Now:** `ds4_kvstore_entry_eviction_score` returns the **last-read second** plus one millisecond per read — exit order is oldest-read first, reads break the tie, and reason class decides nothing; the `0.0` for `near-tail`, the anchor ×2, the 6 h hit decay (`DS4_KVSTORE_HIT_HALF_LIFE_SECONDS`) and the superseded-continued-prefix factor are **removed** (their two static predicates and four constants go with them). At an exact tie the **bigger** file leaves, so one unlink buys the most room and the choice stops depending on `readdir` order. `kv_cache_tail_admit_making_room()` runs that same order once and re-checks when the whole store has no byte free, so a frontier is refused only when nothing unreadable can go; the pool's own `min(budget/8, 16 GiB × sessions)` share and `kv_cache_tail_prune` still bound it, so **the store does not grow past the operator's `--kv-disk-space-mb`**. Verified against the store's own headers on 2026-11-25: oldest-**read**-first puts the 8 next victims at 0 hits and frees **47.3 GiB in one pass**, while oldest-**written**-first (llama.cpp's order, `tools/server/server-slot-sched.cpp:277-283`) would have deleted the 0.31 GiB shared prefix with 14 reads first — that is why "oldest" means last read here. Tests: `tests/test_kvstore_near_tail.c` gains the full-store case (fill until the store is exactly full → the plain admit refuses → the store succeeds → the never-read anchor is gone and the frontier is present) and the ordering case (a tail read now scores above an anchor read a day ago); `ds4_server.c` replaces `test_kv_cache_eviction_score_decays_stale_hits` with `…_orders_by_last_read`, `…_prefers_anchor_reason` with `…_ignores_reason_class` (assertions inverted — the older anchor now leaves), `…_prefers_superseded_continued_prefix` with `…_gives_no_priority_to_superseded_prefix`, `…_keeps_smaller_context_prefix` with `…_breaks_a_tie_by_freeing_the_bigger_file`, and `…_decayed_hits_tie_break_by_age` with `…_older_read_leaves_despite_more_hits`. Mutation-checked: restoring the `0.0` turns the store suite red; deleting the new eviction call turns the full-store assertion red. **Renamed from `0009-kv-tail-pool-sizes-with-resident-sessions.patch`** because the patch now owns the pool's standing, not only its size; `build.sh` and this row moved with it. **Touches 4 files** (`ds4_kvstore.h/.c`, `ds4_server.c`, the test) — the deviation from "local patches touch `ds4_server.c` only" is because the policy lives in the store. **It edits `pr1200`'s code, and does not edit `pr1200`:** upstream stays upstream (§6 of the private design doc, REQ-8), so the override lives here | ours, no PR |
| B9 | `patches/0010-kvstore-test-stub-payload-bytes.patch` | stub `ds4_session_payload_bytes` in A6's model-free test so it links once A4 is in the tree (A4 made the store call it; the symbol lives in `ds4.c`, which that target does not link). A4 ships the same stub in its own test | ours, no PR |
| B10 | `patches/0011-responses-cancel-remember-visible.patch` | a cancelled Responses turn now **remembers** the visible surface at the current frontier (via the turn-end builder) instead of clearing every live handle, and both cancel branches log. Fixes the escape-and-continue full re-prefill (2026-10-31 19:48: 201,688 tokens / 229 s for a conversation 31 tokens from its frontier) and the two-sessions-old "missing disconnect line" mystery (the branches were silent). No KV rewind — rewind is GLM-only; remembering at the frontier keeps the visible tier's strict `live_tokens == live_pos`. Mismatching clients miss safely, as before the fix. Tests: probe case 8 + `test_responses_cancel_release_live`. **Scope corrected 2026-11-01 by B12: the escape path returns at an earlier branch and never reaches these two, so B10 does not serve the escape case — it serves a cancel that arrives after the decode loop finished. The "missing disconnect line" finding stands (five branches are still silent)** | ours, no PR |
| B11 | `patches/0012-kv-fork-next-shorter-candidate.patch` | **a fork is a miss, never an unlink** (owner ruling 2026-11-28, design C11(c)). A forked visible-keyed disk payload no longer ends the disk tier and no longer destroys anything: the turn keeps the file, adds its path to the request's own reject list, and searches again with a ceiling at the depth where the two histories still agree — so the next candidate is the deepest checkpoint this request can resume whole, and every deeper one is passed over unread. The store side is `ds4_kvstore_lookup_bound` with the `*_bound` lookups (`ds4_kvstore_find_text_prefix_bound`, `ds4_kvstore_try_load_text_bound`; the old names wrap them with no bound): the rejection travels with the request, never with the file. Why a ceiling and not a truncated read — a checkpoint's recurrent state belongs to its own frontier (36 of the model's 49 layers hold one fixed state for the whole prefix), so a file deeper than the divergence cannot be resumed with fewer rows. Measured cost of the old rule, 2026-11-28 17:46:07-17:46:11: four candidates of 411,004 / 410,953 / 404,293 / 388,282 tokens all forked at token 197,991 of a 414,708-token prompt, all four were unlinked, the 4-attempt cap was spent with nothing usable left, and the turn rebuilt 402,269 tokens in 887.697 s (453 t/s, 14.8 min) from the 14,336-token file the next turn found. Under this rule the first rejection costs one payload load, the three deeper files are skipped unread, and all four survive to serve the rendering they were written under. Lines: `… forks from client re-render RESPPROTO loaded=… common=…; file kept, searching below the fork` and `kv cache entry kept reason=forked-payload`. Gates: `ds4 tests: ok`, `test-kvstore-near-tail` PASS with the new `fork_walk_case` (reject list, ceiling, and a bounded load that leaves all three files on disk), two mutations two reds (reject list ignored → red at the first exclude assertion; ceiling ignored → red at the ceiling assertion). Earlier record, superseded on the rule and kept for the incident: the 0007 discard stayed protective and the retry relied on the unlink to stop re-offering a file (2026-10-31 shape: 229 s → ~154 s). **Added 2026-11-29, `ds4_server.c` only:** the fork site now prints what differs, not only where — `server_cache_miss_dump_window` (env-gated on `DS4_CACHE_MISS_DEBUG=1`, defined beside `server_b64_encode`) dumps a ±32-token window around `loaded_common` as ids plus base64 text under `CACHEMISS_DEBUG where=disk-fork`. The rule could keep the file and heal below the fork, and still could not name the cause: one conversation forked the same file at token 340,406 twice on 2026-11-28 and the walk reported the depth alone, so the instrumentation gap was the reason no fix could be written. No unit test reaches this site (it needs a real payload load into a real session), so the gate is the string probe — `CACHEMISS_DEBUG where=%s pos=%d stored=%d` ×1 and `disk-fork` ×1 — plus the self-check in its own header line (`stored_len` must equal the fork line's `loaded=`) | ours, no PR |
| B12 | `patches/0013-responses-cancel-remember-partial-visible.patch` | **the branch the escape actually takes.** `generate_job_inner` has seven `request_live_state_clear()` sites under `job_cancelled`; an interrupted decode returns at the first one after the loop ("cancelled during generation after N tokens"), which B10 left as a silent clear — so B10's log line could never appear for an escape, and the 23:14 / 23:18 recoveries were the disk and memory-token tiers. That branch cannot reuse B10's helper either: the completed-turn builder closes the surface with the model's end-of-turn marker, and a cancelled turn never commits that token, so the handle would claim one token more than the live KV holds — **wrong reuse, not the safe miss**. This patch remembers a **partial** surface (prompt text + reasoning-so-far, or + content-so-far, no marker appended) so the next request re-tokenizes the boundary and end-of-turn tokens onto the live KV; single-surface partials only, everything else keeps the clear. The parser is asked with the closed-thinking requirement off, because the cancelled turn is unclosed by definition. Test: `test_responses_cancel_release_live_partial`, mutation-checked | ours, no PR |
| B13 | `patches/0014-kv-keep-payload-on-cancelled-prefill.patch` | **a cancelled prefill deleted a good checkpoint.** The prefill failure path unlinked the disk payload it had just loaded; B8 gave the cancel its own reason label, but the unlink stayed. Measured 2026-11-01 10:16: a 65,536-token hit from `66b52486…kv`, the prefill cancelled, then the same file unlinked → the next request resumed at 30,985 and re-prefilled **112,866** tokens (~5 min). Every interrupt made the store permanently worse, which is what an owner experiences as "it got slower after I pressed escape". Now the cancel path keeps the payload and runs the same session and schedule bookkeeping (the mid-sync session is still invalidated), logging `kv cache entry kept reason=cancelled-*`. The `forked-payload` case was later changed to a keep by B11 (2026-11-28): that payload is wrong for *this* rendering and right for the one that wrote it, so the request that cannot use it now says so and moves on. **Extended the same evening to the whole rule (owner ruling: "it should ONLY delete checkpoints if we're making room for the kv cache directory based on the storage limit as defined. Not just because"):** the two remaining request-driven deletions, `cold-prefix-sync-failed` and `prompt-sync-failed`, now keep too, because a failed sync is an engine outcome and the loader has already proven the header, the text hash and the token count before that point is reachable. `kv_cache_discard_disk_entry` is deleted, which leaves the server with no unlink path for a checkpoint, and the binary probe in §Verification after any build change is the standing gate. The failure still reaches the client as a prefill failure, and the session bookkeeping still runs: a mid-sync session is not a usable frontier. **Live proof owed:** a prefill failure leaves the named file on the disk and prints `kv cache entry kept reason=prompt-sync-failed` | ours, no PR |
| B14 | `patches/0015-vision-embedding-cache-sized-from-flag.patch` | **the vision embedding cache could not hold the conversation, so it re-encoded every image on every turn.** B5 made the key the pixel fingerprint and dropped the client bytes from the accounting, which left `SERVER_IMAGE_CACHE_BYTES` (128 MiB, compile-time) holding **13 images of 1000 tokens** at the 2560-wide fp32 row width (10,240,000 B each). A session that reaches 15 screenshots cannot fit its own working set, and because every request replays every image in history order the LRU victim is always the next image that same request asks for, so one over-capacity step is a **permanent full-set re-encode**, not a one-image degradation. Measured 2026-11-14 (one agent session, 3 h log): 14 hits + 1 encode per turn while the cache climbed to 13,092 of the 13,107 available token-rows, then **0 hits and 15 encodes per turn** (79 s and 83 s of encoder time for requests whose model work was 1.5 s prefill + 22 s decode, with the KV hitting every time: `cached=228077 prompt=228332`). Now: entry cap `32 -> SERVER_MAX_IMAGES` (256, so the entry limit can never bind before the byte limit), and the budget is `--vision-cache-mb N` (default **1024** = ~100 images; `0` disables). Startup logs `vision embedding cache %zu MiB, %d entries`. Tests: `test_server_image_embedding_cache_thrash` (over-budget => every round re-encodes every image, forever; fits-budget => encodes stop after round 1) and `test_vision_cache_mb_option` (default parsed as the literal 1024, and the default must hold the 15x1000-token set that failed). Both mutation-checked: lowering the default to 128 fails 2 assertions; a `put` that ignores its budget fails the thrash bound. **Deviation from "local patches touch `ds4_server.c` only": one line in `ds4_help.c`, so the flag appears in `--help`** | ours, no PR |
| B15 | `patches/0016-kv-vision-identity-in-checkpoint-trailer.patch` | **a vision conversation had no disk frontier, so an escape re-prefilled the whole prompt.** Nine `!multimodal` guards closed the disk tier to vision because the payload carries image-conditioned KV rows that the token text cannot name — the guard was right; the disk tier was just the only place residency lives. Measured 2026-11-14 15:06 (owner's escape, vision profile): `live kv cache miss … live=242039 prompt=240227 common=240217` then `chat ctx=0..240227` — **99.996 % of the prompt already computed, thrown away**; 51.2 % of the rebuild in 92.7 s, so ~181 s for a 10-token suffix. The 3 h log has exactly 2 `kv cache stored` lines, both from the text conversation. Now the trailer names the images its own range covers — ordered `token_start`, row count, pixel fingerprint, read from the session that produced the rows (`ds4_session_active_image_*`), not from whatever request is in scope — and the loader verifies that list **before** the payload is read into a session. The existing trailer `load` hook fires after the payload is resident and its return value is discarded, so it cannot reject anything: `verify` is new. A mismatch is a miss, never an unlink; a frontier inside an image span is not stored at all. **No header format bump** — the section is appended after the tool map and framed from EOF, so an existing checkpoint keeps its bytes, its tool map keeps its position, "no identity" means "covers no image", and the store is never wiped. Stage 1 opens the ladder (`continued`) store, the store-before-evict and the load; near-tail, prompt-tail and cold stay closed. Test `test_vision_identity_trailer`, mutation-checked four ways: a `verify` that always passes (10 assertions red), a `prepare` that accepts a straddling frontier (2), a `verify` that ignores `token_start` (1), a promised-but-missing identity treated as a miss instead of a reject (5). **Deviation from "local patches touch `ds4_server.c` only", by design:** `ds4_kvstore.h/.c` gain the pre-payload `verify` hook, `verify_wanted`, `extra_ext_flags` and one header bit; `ds4.c`/`ds4.h` gain three read-only accessors over the session's active image set plus one setter used after a verified restore. Rationale: the identity must come from the thing that produced the rows, and the tier must be able to refuse a payload before it becomes state. **Collapsed 2026-11-15 (owner: "why do we need to maintain so many?"):** this was three patches — B15 as shipped, B16 (`0017`, the `covered == count` narrowing a field run forced when a partial-coverage load gave the client a 500 and destroyed a good checkpoint: `kv cache hit text tokens=32768` → `chat ctx=32768..292451:259683` for a 307,893-token prompt, 15,442 tokens of image rows lost), and B17 (`0018`, the revert, because the token-text key made the whole mechanism unreachable while it wrote 20+ GiB per turn, held the store at 233/240 GiB and cut prefill from 884 t/s to 527 t/s). Net effect of the three is exactly this row: the identity format, the pre-payload `verify` hook, the engine accessors and the `canonicalize_tool_checkpoint` span pass, with the tier closed. One patch carries it; the three-patch chain and its full measurements live in `the private project trail` and the design changelog. Reopening is one patch with the marker-normalized key **and** the tail splice **and** the end-to-end token-count assertion — that is `0017` | ours, no PR |
| **B16 (withdrawn 2026-11-15)** | ~~`patches/0017-kv-vision-load-requires-full-image-coverage.patch`~~ — file deleted, collapsed into B15 | **WITHDRAWN: its three lines are inside B15's single patch now. Kept as the record of why the load gate existed. Original row:** **B15 let a vision request load a checkpoint that covered only some of its images, and the rebuilt tail was short by every image it skipped.** The disk tier rebuilds the tail by tokenizing the text after the cached prefix; image markers in that tail tokenize to a few tokens, not the thousand placeholder rows the prompt holds. Measured 2026-11-14 19:28:13 (owner's escape, 18 images, prompt 307,893): `kv cache hit text tokens=32768 text=113917 key=token-text load=286.2 ms` → `chat ctx=32768..292451:259683` → the engine refused the sync (`image span does not cover image placeholder tokens`) → **the client got a 500** → `kv cache discarded reason=prompt-sync-failed`, so the failure also destroyed a good checkpoint. Now the verify hook requires `covered == count`: a vision checkpoint serves only a request whose every image sits inside its frontier, which is exactly the case where the rebuilt tail holds no image markers. A request that appends an image becomes a miss — the slow turn B15 replaced, not a broken one; the win for that shape needs the live tier's marker-splice helper in this path (stage 2). **The hook also closes a hole that predates B15:** `canonicalize_tool_checkpoint` called the disk load without any image identity, so a multimodal tool turn could already load a text checkpoint into that same corruption; it now passes the request's spans and gets a clean miss. Test: the uncovered-image case in `test_vision_identity_trailer`, mutation-checked (deleting the coverage rule turns the suite red) | ours, no PR |
| **B17 (withdrawn 2026-11-15)** | ~~`patches/0018-kv-reclose-vision-disk-tier-until-key-and-tail-are-vision-aware.patch`~~ — file deleted, collapsed into B15 | **WITHDRAWN: the four closes it made are B15's shape now. Kept as the record of why the tier was closed, and of the reopening rule `0017` pays. Original row:** **B15's mechanism could not be found by the requests it was written for, so it was pure cost.** The disk key is a decode of the stored token ids (`ds4_kvstore_render_tokens_text` → per-token `ds4_token_text`); an image placeholder token decodes to its own text, not to the client's marker with its request-local nonce, so **no checkpoint that spans an image can ever byte-match a later request**. The ladder therefore wrote files the lookup could only reach down to the first image — and B16 then rejected those on coverage. Measured 2026-11-14 19:55–19:56 (owner's escape, 18 images): the turn stored a 9.5 GiB frontier at 19:55, the resume 4 s later selected only the 32,768-token file, logged `identity miss`, and rebuilt **all 307,893 tokens**; that turn had written 20+ GiB, the store stood at **233 of 240 GiB** evicting the text profile's usable checkpoints, and the prefill rate fell from **884 t/s to 527 t/s**. Net effect of B15+B16 on this workload: no win and real harm, so the four sites B15 opened are closed again. **Kept deliberately:** the trailer identity format, the pre-payload `verify` hook, the engine image-identity accessors, and `canonicalize_tool_checkpoint` passing the request's spans — that one closes a hole predating B15. Reopening needs a marker-normalized key (the `visible_prompt_key` \036 masking is the existing precedent) **and** the tail splice in one patch, with an end-to-end test asserting the rebuilt prompt's token count equals the request's — the assertion whose absence let B15 ship | ours, no PR |
| B18 | `patches/0017-kv-vision-marker-normalized-key-and-tail-splice.patch` | **the fix the owner asked for: a vision conversation now gets a disk frontier, and an escape stops costing the whole prompt.** B15's rule ("a checkpoint may serve only a request whose images all sit inside its frontier") was correct for the mechanism it guarded and it made the win unreachable, because two things were missing together, not one. **(1) The key:** a multimodal request now stores and looks itself up by its prompt text with every image marker masked to `\036` (`visible_prompt_key`, the normalization the live tiers already used since `81a7658`), because a marker carries a request-local nonce — one turn's raw text is never a byte prefix of the next, and a token decode is not the marker either. Normalization preserves byte offsets, so the loader's suffix offset stays valid in raw space. **(2) The tail:** `ds4_kvstore_build_prompt_with_vision_suffix` rebuilds the prompt from the payload's exact tokens plus the request's suffix text with each image after the frontier spliced from the request's own prompt rows — the disk analogue of `build_live_prompt_suffix` — and the spliced images' positions are written back into the request's spans, so the sync sees where the rebuild actually put them. A marker run that is not the mask, or a block that would read past the request's prompt, is a **refused load** (never an unlink): the file stays right for the request that wrote it. `verify` now accepts a request that appends images, provided each appended image starts at or after the frontier the loader continues from. **Sites opened:** the completed-prompt frontier store (`kv_cache_maybe_store_prompt_tail`) and the disk load. **Closed on purpose:** the `continued` ladder, the cold store and the token-text `evict`/`shutdown` branches — the ladder was the 20 GiB/turn storm and its key can never match a marker. **Budget decision:** the vision frontier is a `near-tail` checkpoint, so the existing supplementary pool is the guard — capped at `min(budget/8, 16 GiB × sessions)`, it prunes only near-tail files (to `2 × sessions`), so a vision conversation can no longer evict the text profile's anchors. **Admission, corrected 2026-11-24:** the gate is the *whole-store* test (`required <= budget_bytes − total`), not the pool's own share, and `kv_cache_tail_prune` runs only after a successful store — so a store at budget **refuses** a vision write before its own prune can make room. **Prerequisite in the field:** the store must have free space, and this box stood at 239 of 240 GiB, so it must be cleared (or the budget raised) or every vision write is refused. **The assertion 0016 lacked**, now in `tests/test_kvstore_near_tail.c` (mock engine, one token per byte, so the lengths are arithmetic): a spliced load rebuilds `payload + text + rows + 2` tokens and holds the request's real rows at the reported position, the same load without the splice comes out short by the rows (that is the 2026-11-14 19:28:13 defect measured as a number), a fake marker run is refused, and a block running past the prompt is refused — each of the three mutations turns the suite red. `test_vision_identity_trailer` gains the appended-image pair (accepted at/after the frontier, rejected before it). **Deviation:** `ds4_kvstore.h/.c` gain the tail types, the `vision_tail` hook field and the builder; `ds4_server.c` does the normalization and the position write-back. `canonicalize_tool_checkpoint` deliberately passes no tail — its key is a canonical re-render, so a multimodal tool turn stays the plain miss it was | ours, no PR |
| **B19** | `patches/0018-server-prefill-preempts-decode.patch` | **prompt processing pre-empts generation (owner ruling, 2026-11-24): a step is either a prefill chunk or a decode batch, never both, and a queued prefill wins the executor over every pending decode token.** The old policy was the opposite — "long prefills yield to active decoders in bounded intervals, normally 128 tokens" — and the field receipt says it lost both ways. Same box, `--batched-session 2`, 2026-11-24 11:37–11:41: a 215,073-token rebuild ran in 128-token chunks at 90–210 t/s while a peer decoded, and the peer still fell from ~25 t/s to `chunk=13.57 t/s`, with its own 1,116-token prefill costing **108.161 s** (`avg=10.32 t/s`) mostly waiting for a turn. When the peer's decode ended, `generation_active` went false, the chunk became 2048, and the same rebuild ran at `chunk=968.62 t/s`. So the small chunk bought prompt throughput down by ~5× and did not protect decode. **Mechanism, two halves:** execution was already exclusive (`inference_mu` plus `model_busy`), so this was never simultaneity — it was priority and chunk size. (1) `server_prefill_enter` waited on `decode_pending > 0`, a *queued* token rather than an in-flight batch, so a steady stream of decode requests starved prompt work; (2) `decode_worker_main` gated only on `model_busy`, so a queued prefill could not stop the next decode batch from starting. Now both sit on one state read two ways: `server_decode_step_allowed_locked` (free executor **and** no prefill queued) and `server_prefill_step_allowed_locked` (free executor **and** my round-robin turn). A queued token stays withdrawable while it waits — `server_cancel_pending_decode_locked` touches no backend state — so removing the prefill's wait on it cannot strand it, and the two predicates share `model_busy` and the prefill queue, so they cannot deadlock. Decode does **not** get a slot between two chunks of the same prefill — see the field receipt in the pass conditions below. **Chunk:** `--mixed-prefill-quantum` now defaults to `0` = "do not shrink"; a positive value is a **chunk-size knob only**, because under strict priority it does not make a waiting decode step arrive sooner. The GLM-5.3 1024 floor and the round-robin between two prefills are untouched. Tests: new `test_prefill_preempts_decode` (mutation-checked both ways: drop the prefill-queue clause from the decode gate → 1 assertion red; restore the queued-decode wait in the prefill gate → 3 red) and `test_mixed_prefill_quantum_option` rewritten for the new default (0 keeps the wide chunk while a peer generates, the engine cap applies in both states, an explicit cap binds only while generating). `ds4_test --server` → `ds4 tests: ok`. **Deviation from "local patches touch `ds4_server.c` only": one line in `ds4_help.c`, so `--help` stops advertising the old 128 default.** **Pass conditions for the live smoke — result 2026-11-24 (the owner restarted onto the build himself):** startup prints `mixed_prefill_quantum=2048` — **PASSED**, the old binary prints `128`; no `chunk 128/…` line survives anywhere in the run — **PASSED**, every chunk is 2048 while a peer decodes; the peer's `decoding` lines pause instead of interleaving — **PASSED**. **And the bound I predicted does not exist:** a 23,395-token prefill (34.414 s, avg 679.81 t/s) froze the peer's decode **39 s** (`chunk=1.27 t/s`; its cumulative average fell 32.93 → 27.73 t/s), and a 191,211-token rebuild (279.792 s, avg 683.40 t/s, peak chunk 1076 t/s) froze it **283 s** (`chunk=0.18 t/s`). The release-to-requeue window is shorter than the decode worker's wake-up, so strict priority holds for the whole prompt. Prompt throughput is up ~3–7× on this shape (683 t/s against 90–210 t/s in the 128 era); the peer's cost is a full stall instead of the old ~13.6 t/s trickle. **Bounding that hold is a separate mechanism (a deliberate yield every N chunks), not a flag value. DECIDED 2026-11-24 — the owner chose "prompt work always wins", so the yield is declined, the stall is the design, and no later session should "fix" it; that ruling also answers the parked HANDOFF 35 "bounded halting" item.** One unverified lead: decode resumed ~5 s after `prompt done`, with a `reason=near-tail` store (7,353 MiB, `save=1773.9 ms`) plus one `near-tail-bound` eviction inside that gap; I did not read that path, so whether the store holds the executor is unknown | ours, no PR |
| **B20** | `patches/0019-kv-checkpoint-key-and-prompt-write-rule.patch` | **a checkpoint is keyed by the rendering the client replays, and the frontier write measures the prompt instead of the reused count, with every refusal printed.** Two failures, both measured on the owner's own restarts on 2026-11-25. **(1) The key:** the stop and slot-switch writes (`kv_cache_store_current` from `evict` `ds4_server.c:14803` and `shutdown` `:17492`) take their key from `kv_cache_visible_checkpoint` (`:11973`), which returned only `responses_live.visible_text` — the **answer rendering**. `build_responses_visible_assistant_suffix` (`:13791`) puts reasoning into that rendering only on a turn that carries tool calls, so a tool-free answer stored an answer-only key, while the client replays the **reasoning** rendering the server already keeps (`:10856`) and the live tier already tests (`:12470`). The disk tier has one key per file and took the one the client never sends. Measured on the files: the 19:44:09 stop wrote `81c9ac87` (139,499 tokens, 479,704 B) for the conversation that resumed at 139,537 tokens, and the two texts agree only to **byte 477,174**, so **94,974 tokens ran again**; the 17:36 stop (`7f7e7c89`, 297,493 tokens) agreed to byte 982,717 of 984,781 and cost **295,465 tokens in 623.850 s**. **Now:** `slot_reuse` carries `visible_surface` (0 = answer, 1 = reasoning), the probe sets it where it binds, the execution path copies it into `responses_live.answer_only_disk_key` under `tool_mu`, and the selector prefers the reasoning rendering until a request proves the client replays without it — the policy this file already applies to `thinking_live.token_text_disk_key`. The store log prints `key=responses-visible-reasoning`, so the operator sees which text was used. **(2) The write that never fired:** `kv_cache_maybe_store_prompt_tail` (`:11934`) gated on `prompt->len − max(cached, cold_saved) ≥ chunk`, and `cached` is `reuse.reuse_tokens`, which the visible tier sets to the **live KV position** (`:12478`) — longer than the replay whenever hidden reasoning is dropped — so the gate never opened. Measured: **no `near-tail` file of that conversation between 18:06:17 and 19:47:31**, while its prompt grew 44,563 → 139,499 tokens, with no line printed. **Now:** the slot carries `neartail_last_store_tokens`, the gate measures against it (or this request's cold prefix), and a refused store prints `prompt checkpoint not written reason=store-refused prompt=… covered=… chunk=…`. **Test:** `test_visible_checkpoint_keys_disk_by_replayed_rendering` (both renderings present → reasoning; a request proven on the answer rendering → answer; no summary emitted → answer). Mutation-checked: forcing the answer rendering turns two assertions red at `ds4_server.c:22770` and `:22772`. **Coverage rule added 2026-11-28 (`ds4_server.c` only, same patch): coverage is a property of the conversation, never of the slot.** `slot->neartail_last_store_tokens` was written on every successful frontier store and reset nowhere, so a frontier left by an earlier owner of the slot suppressed every later write whose prompt was shorter than it. Measured the same evening: slot 0 remembered the 419,537-token frontier written at 18:10:57, a 255,963-token conversation then ran **two hours and 191 turns with no frontier write at all**, and because the skip happens before the store, REQ-9's refusal line never ran. When the router evicted that session at 20:57:21 the conversation had nothing on disk but a 14,336-token cold file, and it rebuilt **241,540 tokens in 429.626 s** — and fell to the same 14,336 file again at 20:59:18 after the restart. Now `kv_cache_prompt_tail_coverage()` voids a held frontier deeper than the current prompt (a checkpoint is a prefix of the conversation that wrote it, so a deeper one cannot be coverage for this one), the caller clears the counter and prints `prompt frontier coverage cleared slot=… held=… prompt=… reason=held-frontier-is-not-this-conversation`, and a held frontier at or below the prompt still holds — that is the half that keeps a per-turn write storm away. **Test:** `test_prompt_tail_coverage_is_the_conversations_own` (deeper → void and reported, below → holds, equal → covered, cold prefix alone → counts, deeper-of-two wins). Mutation-checked two ways: removing the void rule and never reporting the clear each turn the suite red. The `continued` ladder counter has been reset on a request that reuses nothing since B11; the frontier counter never was, and that asymmetry was the whole defect. **Not in this patch, both on purpose:** **Not in this patch, both on purpose:** cheap always-current checkpoints (the full-snapshot cost is 113.6 MiB + 33.33 KiB per token, so 4.61 GiB per write at 141,538 tokens — the compartment format in the private design doc §5.1), and the reachability of the `continued` ladder for this client (its token decode stops matching the request text at byte 287,796 of 458,664, because it carries reasoning and tool text the client never replays). **Touches `ds4_server.c` only** | ours, no PR |
| **B21** | `patches/0020-kv-checkpoint-provenance-frame-and-startup-sweep.patch` | **a checkpoint now says which server wrote it, and the store is swept at startup against that answer: any file whose format version, payload ABI, or provenance frame is not this server's is deleted before the first request.** One patch, two halves, because the owner ruled them together: "*Fucking combine them both into 0020. i don't want to maintain tiny individual patches that do discrete things. combine them where they make sense. 20 patches to maintain on an inference engine is already an insane number*" and "*0020 needs to delete the checkpoint files if the KV_CACHE_VERSION != the server's current version **OR** if the yarn/quant/etc stuff do not match exactly.*" **Half one, the frame.** The fixed header named no rotary frame, so a YaRN-2.0 file and a native file were byte-identical to any reader; the field proof is the 512k launcher bug (`089cdbb`) that ran 524,288 on the native frame and wrote 10 files / 83 GiB into a YaRN-labelled directory, and the only thing that ever stopped a wrong-frame load was the one-directional context filter at `ds4_kvstore.c:1482`. **Header bytes 21-23 were free** (`fill_header` memset them, `read_header` never read them) and now carry a 24-bit **frame id**: the store's own SHA-1, truncated, over the 137 bytes the engine actually computed (`ds4_qwen4_rope_frame_bytes()` — the 32 derived inverse frequencies, the mscale, the native context, the YaRN flag), plus `model_id`, the routed-expert `quant_bits`, the context, the model file's `st_size` and its first 24 GGUF header bytes. **The derived table, never the setting** — any factor, mscale recipe or partial-rotary change lands in the digest with no new flag — and **never a path or an mtime**, because moving a model file must not invalidate a store. `KV_CACHE_VERSION` goes **1 → 2** in the same breath, so a pre-frame server refuses these files instead of guessing. **Half two, the sweep.** `kv_cache_refresh` reads every header and pushes only on success, with no `else`, so a file whose header fails is dropped **silently** — and because every budget and eviction sum walks the indexed entries, it **occupies real disk while counting as zero against the store budget**: invisible, uncounted, never freed. `kv_cache_sweep_version()` (`ds4_kvstore.c:620`) therefore runs from `ds4_kvstore_open` (`:651`, which sets `kc->frame_id` from the options at `:701`) **before** the first eviction pass (reached once, `kv_cache_open` at `ds4_server.c:11564`, called at `:17464`, with the frame set at `:17462`), and **startup only is correctness, not caution**: a file mid-write has no valid header until its write completes, so sweeping inside the periodic refresh would unlink a live write out from under its own writer. **Strict as ruled** — newer *and* older are both removed, no version flag, no escape hatch; the downgrade ratchet was raised and accepted, and the sweep line is the only record. Rails kept because they are correctness: only names matching the store's own 40-hex `.kv` pattern are eligible, `lstat` requires a regular file so a symlink is never unlinked in place of its target, and a failed `unlink` prints. **The flag:** `--kv-cache-reject-different-quant` is repurposed, not deleted — **ten** scripts pass it (`run.sh`, `start.sh` and the eight `start-*.sh` profiles), so removing it would stop every one of them starting. Its old job was a load-time quant comparison, and that comparison is **gone from this patch** (`kv_cache_existing_compatible`, the near-tail compatibility test, the eviction context field, and the `find_text_prefix` skip): a foreign quantization no longer survives boot. The bare form now means *enforce*, which is also the default, and `=off` means **report-only** — every would-be deletion prints, nothing unlinks. **Consequences, stated before the swap:** the version bump means **the first start on any existing store deletes every checkpoint in it** (the wipe operators were doing by hand, now done by the server); and because the context is inside the digest, **changing `--ctx` empties the store at the next start** too. **Log:** one line per removal (`reason=unreadable\|bad-magic\|version\|payload-abi\|frame`, or `would remove` in report-only) plus a summary with the mode, the build's version and ABI, `frame=%06x`, per-class counts and `freed=N bytes (G GiB)`; the `KV disk cache` startup line gained `frame=%06x sweep=enforce\|report-only` in place of `cross-quant=…`, so a profile/directory mismatch is visible at boot instead of in degraded answers weeks later. **Touches 7 files** (`ds4.c`, `ds4.h`, `ds4_kvstore.c/.h`, `ds4_server.c`, `ds4_help.c`, `tests/test_kvstore_near_tail.c`) — the runbook's "local patches touch `ds4_server.c` only" rule is broken again by design and stated here, precedent `0009` (4 files). **Verification:** `./build.sh` exit 0, **27/27 `applied (clean)`**, `codesign -v` silent, binary `6475fa17…` (identity is the commit, not the digest); byte-identity **`IDENTICAL` ×7** against the tree that ran the tests; `ds4_test --server` → `ds4 tests: ok`; `test-kvstore-near-tail` **PASS** with the new sweep fixture (report-only unlinks nothing and prints `would_remove=5`; enforce removes the four envelope failures and the foreign frame, keeps the matching file and the non-`40hex.kv` name, and the summary's `freed=` equals the bytes actually gone; a store opened by another frame deletes the file the first frame kept; a checkpoint written by this server carries this server's frame and version) — **three mutations, three reds**: drop the frame assignment in `open`, make the sweep always enforce, drop the stamp on the store path; artifact probes on the installed binary: `kv cache sweep` ×4, `frame=%06x` ×2, `would_remove=%d` present, `cross-quant` **gone**; the flag contract proven on the binary — the bare form and `=off` parse, `=bogus` prints `invalid value for --kv-cache-reject-different-quant: bogus` and exits 2. **Step 4 owed: the owner's restart** (C5 — the server that would be restarted is the one serving this agent), and the first line to read afterwards is the `kv cache sweep …` summary | ours, no PR |

- **Tracker for group A:** upstream issue #1201. Its merge order is
  `1175 → 1169 → 1206 → 1200`, with "#1206 must merge after #1169" (it relies on
  #1169's EOS commitment). A6 and A7 join that workstream from outside the
  tracker; A8 is independent (image decode) and applies last. `build.sh` applies
  `1175 → 1169 → 1206 → 1200 → 1212 → 1216 → 1221 → 1197`.
- **Rejected from the 2026-10-16 survey, with the reason** (so the next survey
  does not re-open them without new evidence):
  - **#1170** — checkpoint selection + eviction, 25 KB. Overlaps A7 on the lookup
    we needed, conflicts with B2 at the disk guard (2 regions measured), and
    interacts with #1200. Revisit only if A7 proves insufficient.
    **Re-surveyed 2026-10-29 against the tree with B6–B8: 4 conflict regions**
    (`ds4_kvstore.c` store-admission + the text-prefix lookup, `ds4_server.c`
    `kv_cache_store_current` signature + the evict call site). Its lookup helper
    is a weaker copy of A7's, so that region resolves by deleting theirs. **Scope
    check first, though:** `protect_text` is *this request's* prompt, so #1170
    fixes the self-evict case its own message names ("the outgoing store evicted
    the snapshot the same request loads right after") and does **not** protect a
    *peer's* checkpoint from a store on another slot — which is the 2026-10-29
    19:13:55 loss. B8 plus the 240 GiB budget address that by sizing; #1170 stays
    out until a cross-session protection is added to it.

## Known conflicts inside our own contract

These are not our bugs. They are upstream PRs we carry that changed the same rule
from opposite directions, and upstream never ran them together because #1201's
tracker order does not contain them both.

- **A2 (#1169) × A6 (#1212) — `test-qwen-tool-disk-key` fails 8 of 9 rows.**
  Measured 2026-10-31 on `c97964b` and on `ee7e840` alike, with only A2 and A6
  applied, so no B patch is involved. The stored payload is exactly **10 bytes
  longer** than the fixture expects, every extra byte at the tail, and the visible-key
  flag condition holds in all 9 rows. A2's stated purpose is changing precisely that
  committed-suffix rule for Qwen tool-visible keys, so A6's fixture predates it.
  **Do not "fix" this by editing the fixture.** The expectation belongs to #1212's
  author, and a green test I wrote would hide a real disagreement between two
  upstream authors. Re-check when either PR merges upstream, or when #1212's author
  rebases onto #1169.
- **A4 (#1200) × A6 (#1212) — link error, fixed by B9.** A4 added a
  `ds4_session_payload_bytes` call on the store's near-tail admission path (that path is gone — the pool was deleted on 2026-11-28 — but the stub B9 added stays, because A6's test still links the store without `ds4.c`); A6's
  standalone test links the store without `ds4.c`. B9 is the same stub A4 ships in
  its own test.
  - **#1168** — speculative-drafting backoff, 70 KB, 2 conflict regions. We run
    `--mtp`; judge it on our own `--mtp-timing` data first.
  - **#1205** — the GLM-5.3-only variant of our option C. Not applicable to Qwen.
  - **#1153** — `--image-prefix-snapshot` for issue #1007. Conflicts with B2; B4
    already fixes the truncated-vision-block cause.
- **Archive:** `patches/archive/0005-…superseded-by-pr-1206.patch` is our FIX-1
  (carry final-answer reasoning in the visible suffix). #1206 fixes the same bug
  with a two-key design that also covers clients that omit the reasoning, and it
  edits the same functions, the same test and the same registration line, so
  both cannot apply. Our version is kept for the record and is **not** applied.
- **Still open upstream, not in the build:** #1170 (keep the disk KV checkpoint
  the next request loads — same target as our follow-up (b), conflicts with B2),
  #1153 (`--image-prefix-snapshot`, issue #1007), #1205 (snapshot rewind,
  GLM-5.3 only).

## Where everything lives

| Artifact | Path | Notes |
|---|---|---|
| Build script | `~/repos/ds4/build.sh` | resolve → patch → build → install → re-sign |
| **Contract commit** | `CONTRACT_REF` in `build.sh` (today **`f231d4e`**, moved 2026-12-19 from `893c405` — 40 commits, V4.1 Metal SSD expert dispatch before Mistral 5, taken by merge `60de9a8`, auto-merging `ds4.c`, `ds4_metal.m`, `Makefile`, `ds4_help.c`, 0 lines lost; before that `893c405` on 2026-12-16, `9954874` on 2026-12-14, `68112aa` on 2026-12-11, `b3f5018`) | the upstream commit the whole patch set is verified on; it is the **default**, so a plain `./build.sh` never builds an unverified tree |
| Upstream PR patches | `patches/upstream/` | stored verbatim diffs, pinned by the SHAs above |
| Our patches | `patches/` | `0001`…`0004`, `0006`…`0020` (0005 is archived), numbered; next free is `0021` — and the standing rule (owner, 2026-11-26) is to **extend the patch whose concern it belongs to rather than mint a new number for every discrete change** |
| Archived patch | `patches/archive/` | kept for the record, never applied |
| Upstream repo | `origin` = `git@github.com:antirez/ds4` (SSH — unusable on this box, see §Fetch) | upstream branch is **`main`**, not `master` |
| llama.cpp contract | `LLAMA_CONTRACT_REF` in `build-router.sh` (today **`7b923e60`**, tag `v1.2.0`, moved 2026-12-16 from `cbd157412`; the checkout `~/repos/llama.cpp-upstream` must be on it — the script refuses a mismatch) | the pin the router/shim is built against; llama.cpp is never edited (ADR-004) |
| Fix branch | `fix/responses-replay-status-tolerance` (**local only** — removed from the fork 2026-11-11: its commit metadata carried machine-default emails and the fork is public) | carries `build.sh` + `patches/` + docs; the local branch is the record/fallback; never push it again. **This class recurred 2026-12-11 on the PR branch below — the lesson is that the scan has to cover commit *metadata*, not only file content** |
| **Live contract branch** | `contract/f231d4e` (fork `isgallagher/ds4`) | the current pin; the running server builds from this branch. **The branch name carries the pin, so a pin move makes a branch** — `contract/893c405`, `contract/9954874` and `contract/68112aa` and `contract/b3f5018` are the previous pins, all kept for the record |
| ~~PR branch (clean artifact)~~ | `pr/responses-fork-heal` — **RETIRED 2026-12-11**: PR #1194 closed, branch deleted from the fork | Its head commit carried `committer <user>@<machine-hostname>` (a git default, from before `user.email` was set in this repo). Sequence used, in order: rebuild the commit object with **only** the `committer` line replaced (tree, parents, author, message bytes verified identical), force-push so the PR's commit list went clean, then close and delete. **Residual, measured:** the old commit is still served by direct SHA (HTTP 200 on both repos) because GitHub keeps a closed PR's object snapshot, but the PR page renders no old SHA and no hostname, so it is reachable only by someone who already has the 40 characters. **The rule that follows: check `git log --format='%ae %ce'` for the machine hostname before any branch goes to the fork, and set `user.email` in a fresh clone on day one.** |
| Running server | `pgrep -f "ds4-server --ctx"` | one server at a time on this box |
| Debug launcher | `~/.ds4/fc-debug/start-probe-trace.sh` | probe env + `--trace`, capture home `~/.ds4/fc-debug/` |

## The safety behaviors (what build.sh does on purpose)

1. **A patch that won't apply → hard stop, before compiling.** `apply()` tries a
   plain `git apply`, then a 3-way (`-3`) apply, and stops with the patch name
   and the error if both fail. Never let a half-applied tree build. On the
   contract commit this means the patch set itself moved (a rebase of the patch
   is due, §Rebasing); anywhere else it means you are off-contract (§C).
2. **Conflict markers are a build error.** A 3-way merge can "succeed" while
   leaving `<<<<<<<` markers in the file. After every patch `apply()` greps the
   whole tree for markers and stops if any survive, so you get "CONFLICT MARKERS
   LEFT BY <patch>" instead of a confusing syntax error three minutes later.
3. **Each patch is committed in the worktree before the next is applied.** The
   3-way fallback needs an index matching HEAD, and the per-step commit makes
   "which patch broke this tree" answerable.
4. **Order matters and is fixed.** Group A in tracker order, then group B in
   number order. Keep the numbering: the next free local patch number is
   `0019` (0005 is archived), and its `apply` line goes after the existing ones.
5. **The working tree is never a build input.** The build happens in a throwaway
   `git worktree` at the fetched upstream commit; only `./ds4-server` comes back
   out, and `codesign --force -s -` runs on it (see §Swapping the live server).
6. **`CONTRACT_REF` is the default upstream, and it is a pin, not a branch.** A
   plain `./build.sh` resolves it from the local object store and touches no
   network. `REF=<sha> ./build.sh` builds another commit and prints a notice when
   it is not the contract commit; `REF=main ./build.sh` fetches current upstream
   and is the way to *start* a re-verification (safety behavior 1 will stop it).
   Reproducing an old build is the same trick: `REF=fc80bd6 ./build.sh` rebuilds
   the 2026-10-16 tree. This is what separates "upstream moved" from "my patch
   changed" — on 2026-11-01 `main` reached `b4e3faf`, `pr1175` stopped applying at
   `ds4_server.c:9937`, and the pinned build kept working.

## Why A3 is not the raw PR

The raw #1206 diff conflicts with #1175 and leaves one call site short an
argument. `patches/upstream/pr1206-integrated.patch` is #1206 with the three
resolutions folded in, so the build never sees a conflict:

- `live_tool_state_clear_locked()` — both PRs add a field to clear
  (`parent_key`/`parent_images` from #1175, `visible_reasoning_text`/`_len` from
  #1206). Resolution: union, both.
- `tests/test_server_vision_live_state.py` — each PR adds a section function at
  the same point, and both edit the `--section` argparse. Resolution: keep both
  functions, one `--section` choices list with all four values, keep
  `--reasoning-replay`, union the dispatch chain.
- `publish_qwen_tool_frontier()` (from #1175) calls `responses_live_remember()`,
  whose signature #1206 grows by `visible_reasoning_text`. Resolution: pass
  `NULL` — that helper publishes a tool-call frontier, not a final-answer one.

This matches the resolution another user published on #1206/#1200 on 2026-10-16.
If #1175 or #1206 changes upstream, regenerate A3 (§One fix changes).

## The four change scenarios

### A. One fix changes → regenerate its patch

A patch is a diff. Cut it from the commits that define the fix, prove it is the
same change you already tested, then run §Verification.

```sh
cd ~/repos/ds4
# a local patch, from its commits against the upstream base it was cut from:
git diff <base> <tree> -- ds4_server.c > /tmp/000X.patch
diff /tmp/000X.patch patches/000X-….patch          # sanity: expect identical
# an upstream PR patch, from its ref (fetched per §Re-fetching a PR ref):
git diff "$(git merge-base fc80bd6 refs/pr/1221)..refs/pr/1221" > /tmp/pr1221.patch
```

Rules of thumb:
- Keep each patch **one concern**. Local patches touch `ds4_server.c` only.
- A3 is the exception by design: it is a PR plus its integration resolutions.
- The committed patch files and the running branch are cross-checks on each
  other; §Verification step 2 is that check.

### B. An upstream PR lands in `main` → drop its patch

1. Remove the matching `apply patches/upstream/prNNNN.patch` line from `build.sh`
   (move the file to `patches/archive/` for the record).
2. Re-run `./build.sh`. If you forget, safety behavior 1 catches it — a patch
   already upstream fails to apply, so a green build is the confirmation.
3. If a *dependent* patch was resolved against it (A3 against #1175), re-check
   the resolutions: the conflict may disappear or move.
4. Update the table above.

### C. Upstream `main` moved and a patch no longer applies

This is what `REF=main ./build.sh` hits, and it is why the default is a pin: the
build stops and names the failing patch while the contract commit still builds
fine. Measured 2026-11-01: `main` = `b4e3faf`, 4 commits past the contract, 47
changed lines in `ds4_server.c`, and `pr1175` conflicts in exactly 1 hunk.

Two moves:
- **Keep building:** `./build.sh`. The default *is* the last verified commit, so
  nothing is owed to keep working. The cost is that upstream features stay out.
- **Move the contract (rebase the patches):**
  1. `git worktree add /tmp/ds4-rebase <new-main-sha>` (detached).
  2. Apply the earlier patches in order, then `git apply --check` the failing
     one. The error and hunk context show what upstream changed around the fix.
  3. Edit the patch (or regenerate it against the new base) so it applies.
  4. `git worktree remove --force /tmp/ds4-rebase`; run the full verification
     (§Verification after any build change) **on the new commit**, not on the old one.
  5. Change `CONTRACT_REF` in `build.sh` in the same commit as the rebased
     patches, so the pin and the verification can never disagree.

  The fix's *logic* does not change during a rebase — only its context lines. If
  a hunk needs a logic change, stop: that is a new interaction, not a rebase.

### D. A cluster PR gets a new head → re-fetch and re-integrate

1. Re-fetch the ref (§Re-fetching a PR ref), regenerate that patch file, run
   `./build.sh`.
2. If it now conflicts with a sibling PR, fold the resolution into the
   `-integrated` file rather than adding a build-time merge.
3. Re-run §Verification — A3's resolutions are the fragile part of this build.

## Re-fetching a PR ref

```sh
GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null \
  git -c credential.helper= fetch --depth=50 https://github.com/antirez/ds4.git \
  "+refs/pull/1221/head:refs/pr/1221"
git diff "$(git merge-base fc80bd6 refs/pr/1221)..refs/pr/1221" > patches/upstream/pr1221.patch
```

Local refs exist for `1153 1169 1170 1175 1200 1205 1206 1212 1216 1221`.

## Verification after any build change

> **Touch the source before you re-run a gate.** `make` compares mtimes at one-second
> granularity, so a `cp` restore inside the same second leaves the object file newer than the
> source it came from and the rebuild is skipped. Measured 2026-12-01: after restoring a
> mutated `ds4_server.c` and running `make` then `./ds4_test --server`, the run reported 2
> failures that were not in the source. `touch ds4_server.c ds4_kvstore.c ds4.c` first. A
> stale red is worse than no gate, because it teaches you to distrust a green.

Run in this order; a change is "done" when all four pass:

> **Standing invariant, checked at step 1 with the binary.** A request never deletes a
> checkpoint. Owner ruling 2026-11-28: a file leaves the store only because the store ran
> out of room under `--kv-disk-space-mb`, or because the startup sweep found a header this
> build can never load. So `strings ./ds4-server | grep -c "kv cache discarded reason"`
> **must read 0**, and `kv cache entry kept reason=%s file=%s` must read 1. **Match on the
> `reason` form, not on `kv cache discarded` alone:** the store legitimately prints
> `kv cache discarded corrupt text-prefix payload` (`ds4_kvstore.c:1754`), which is a
> corrupt-file report on the read path and not a request-driven unlink, and the loose pattern
> reads 1 on a clean build. Measured 2026-11-29 on the `d3a26e0` binary: loose = 1, precise = 0.
> A non-zero first count means
> some path went back to unlinking on a request outcome; the mutation "unlink the payload
> again after a failed sync" was measured to turn it from 0 to 1, so the check bites.

1. `./build.sh` → exit 0, and the last line names the upstream sha and the patch
   counts. Every apply line reads `applied (clean)` except the ones that
   legitimately need `-3`.
2. **Byte-identity invariant.** Rebuild the patch sequence in a throwaway
   worktree and compare against the tree you actually tested:
   ```sh
   WT=$(mktemp -d /tmp/ds4-eqv-XXXXXX)
   git worktree add --detach "$WT" <upstream-sha-used>
   for p in <the nine patches, in build.sh order>; do
       git -C "$WT" apply "$PWD/$p" 2>/dev/null || git -C "$WT" apply -3 "$PWD/$p" || { echo "STOP $p"; break; }
       git -C "$WT" add -A; git -C "$WT" -c user.email=v@v -c user.name=v commit -qm v
   done
   diff -q "$WT/ds4_server.c" <tested-tree>/ds4_server.c && echo IDENTICAL
   git worktree remove --force "$WT"
   ```
   This catches a stale patch file: the built tree must equal the tree the tests
   ran on, or the test result describes a different build.
3. `make -C <a clean worktree or the repo> CC=/usr/bin/clang ds4_test && ./ds4_test --server`
   → `ds4 tests: ok`. Expected noise: `thinking not closed, ignoring incomplete
   Qwen tool calls in reasoning` (a synthetic 1-token case) and two
   `-Wpointer-sign` warnings at the B3 probe's base64 call sites.

   **Also run both model-free targets our patches add** — `ds4_test --server` does
   not cover them, and that gap hid a broken link for the whole life of A6:
   ```sh
   make CC=/usr/bin/clang test-kvstore-near-tail     # A4's store regression
   make CC=/usr/bin/clang test-qwen-tool-disk-key    # A6's key regression
   ```
   `test-kvstore-near-tail` → `PASS`. **`test-qwen-tool-disk-key` is knowingly red, and its
   reason changed on 2026-12-02 (M26.11):** it used to fail 8 of 9 rows, and it now
   **builds and runs** after the fixture was given the `allow_vision` argument (0016) and
   the stubs the compartment payload API and the log-level gate need. It fails at
   `read_published` (`tests/test_qwen_tool_disk_key.c:232` on this pin; the same
   assertion sat at `:214` on `b3f5018`, and the port shifted it) because the fixture
   still asserts the v2 whole-payload layout
   (`e.payload_bytes == sizeof(payload)`, and the manifest path read as the payload),
   which the compartment format replaced. Re-authoring those expectations is open work;
   the test is left red rather than made green by weakening an assertion — see §Known
   conflicts. Anything else, including a link error or a
   different count, is a new fact and needs looking at.
4. Live smoke on the port: a `/v1/responses` tool round trip completes with no
   400 (B1), and the log shows normal `responses live continuation` hits. The
   fork-heal (B2) only shows up under a forked-history repro, and the reuse
   tiers from group A show up in `~/.ds4/fc-debug/` trace captures.

5. **On a pin move: the model-open gate, run on the files the router actually names.**
   Every gate above is model-free on purpose (a test that opens a model maps ~70-100 GiB
   beside the serving child — the 2026-12-11 outage), and that design has a blind spot:
   **a new upstream validation that reads the GGUFs on disk is invisible to all of them.**
   Measured 2026-12-20: the `893c405 → f231d4e` move passed steps 1-3 and the router gates,
   and every V4.1 child then died at startup (gap G46). The probe costs about a second and
   allocates nothing — `--inspect` returns before the graph, the residency, and the expert
   cache (`ds4.c:76350`) — so it runs beside a serving box:
   ```sh
   ./ds4 --inspect -m <the INI's model = path> --ctx 8192 \
         --vision <the INI's mmproj = path>        # per row that declares one
   ```
   Pass: the model summary prints. Fail: the engine's own refusal — e.g. `DeepSeek vision
   sidecar does not match the language checkpoint` (ds4.c:75993-76001, upstream `f966b230`),
   which is a revision mismatch between the language GGUF and the encoder and is fixed by
   fetching the paired encoder (`./download_model.sh ds41f-vision`), never by dropping the
   sidecar. **A pin move is not verified until this runs for every row the router declares.**

### Verification record

Re-verified 2026-10-31 against upstream **`c97964b`** (13 commits past `ee7e840`, the
base of the binary running now) after A6 was regenerated and B9 added. Every patch
applies: A1 and A2 with `-3` as documented, A6 and all nine group-B patches **clean**.
`ds4-server` builds with zero errors and the same two `-Wpointer-sign` warnings;
`ds4_test --server` → `ds4 tests: ok`; `test-kvstore-near-tail` → `PASS`;
`test-qwen-tool-disk-key` links and reports the documented `FAIL (8 failures)`
(§Known conflicts).

**Step 4 passed 2026-10-31 15:36–16:02** on `start-qwen38-batched-vision.sh`
(ctx 262144, `--batched-session 2`, mmproj, 240 GiB budget, disk tier emptied
first): `resident_sessions=2`, no MTP-disabled line, RSS 92.4 GiB against the
116 GiB wired limit, cold turns 269.506 s / 125.595 s, **every subsequent turn
0.245–4.224 s**, 11 checkpoint stores including both conversations' frontiers,
`kv cache discarded` **0**, `discarding and healing` once and then silent, and the
`common=6897` harness-prefix miss appearing once rather than every turn.
Full table and caveats: `docs/RESPONSES_CACHE_MISS.md` §9. The disk-**hit** path is
still untested in the field — the store started empty.

A reverse-apply check (`git apply -R --check` on clean `c97964b`) reads `absent` for
every one of the 17 patches: **none of what we carry has been merged upstream**, so
none can be dropped. That check is the cheap way to answer "do we still need these" —
recorded here so the next survey runs it instead of reading PR pages.

What upstream added since `fc80bd6`, that touches us: Qwen PLE prefetch (#1154) and
Q4_K raw-load register reuse (`docs/QWEN38_Q4_REGISTER_REUSE.md`, +2.376% text and
+2.274% C-source prefill on M5 Max 128 GiB at 8192-token chunks, decode unchanged);
`a8ce74a` renders blank reasoning as absent, which stops one stray body token from
breaking every later prefix match; `2768d0e` fixes a progressive-JPEG out-of-bounds
that upstream states is reachable from request images when `--vision` is enabled.
Consequence: **numbers captured on the `fc80bd6` binary are not a baseline** for a
current one.

**B10 + B11 added 2026-11-01** (escape-interrupt full re-prefill, owner-confirmed
incident 2026-10-31 19:48 — full diagnosis in `docs/RESPONSES_CACHE_MISS.md` §10).
Both apply **clean** on `c97964b` after the 17-patch sequence; `ds4-server` builds
with zero errors and the same two `-Wpointer-sign` warnings; `ds4_test --server` →
`server: OK`, `ds4 tests: ok` (new: probe case 8, `test_responses_cancel_release_live`);
fresh-tree byte-identity vs the tested tree holds. **Step 4 is owed**: escape
mid-thinking in one batched client, send the next message, expect
`generation cancelled mid-turn … visible-state=remembered` then a short prefill with
no `forked-payload` discard; and a compaction turn to exercise the B11 candidate
retry. **Superseded for B10 by B12 (2026-11-01 late): the escape smoke cannot validate
B10, because an interrupted decode returns at an earlier branch. B10's unit tests and its
silent-branch finding stand; its escape claim does not.**

**B11 changed again 2026-11-28** (owner ruling: a request never destroys a checkpoint, so a
fork is a miss — design C11(c)). The two smoke expectations above that read "no
`forked-payload` discard" are now read as: the fork line prints
`… file kept, searching below the fork` together with
`kv cache entry kept reason=forked-payload`, and the named file is still on the disk
afterwards. A `kv cache discarded reason=forked-payload` line is a regression of B11.

**B11 gained its divergence probe 2026-11-29** (same patch, `ds4_server.c` only). The fork rule
made a fork survivable, and it still could not say *what* diverges: the same conversation forked
the same 382,563-token file at token 340,406 twice (23:27:49 and 23:33:21) and the walk printed
the depth and nothing else, so no fix could be written from it. `server_cache_miss_dump_window`
(now defined beside `server_b64_encode`, called from the fork site under the same
`DS4_CACHE_MISS_DEBUG=1` gate) prints a ±32-token window around the divergence as raw ids plus
base64 text, tagged `where=disk-fork` so it separates from the live-tier window the 0003 probe
prints. **Step 4, owed on the owner's restart:** the next `file kept, searching below the fork`
line is followed by `CACHEMISS_DEBUG where=disk-fork first_diff=… stored_len=… prompt_len=…` and
one `pos=` line per token in the window. The header line is the self-check: `stored_len` equals
the `loaded=` of the fork line, and if it does not, the probe is reading the wrong history and
the capture is void.

**Result 2026-11-29.** The owner ran the escape-and-retry test. The **live-tier** window fired and named the cause for the first time: at token 326,350 the live history holds the cancelled assistant turn and the replay holds his next user turn, so one side has a block the other does not. The `where=disk-fork` window did not fire and was not needed — the checkpoint the search found was a valid shorter prefix, so there was no fork to walk below; the turn paid 2,113 tokens in 2.6 s against a 1,045 ms load. **The instrument earned its keep, and it also cost a turn:** the reply that decoded the base64 window into prose emitted the role delimiter verbatim and died mid-sentence, unlogged. Reading the probe's output is safe; decoding it into a report is not. Cite ids and classes.

**B12 added 2026-11-01 late** (the branch the escape takes — inventory in
`docs/RESPONSES_CACHE_MISS.md` §11). Source-mapped with no restart and no log: a
read-only worktree at `c97964b` with the then-19-patch sequence applied, one pass to
enumerate every live-state clear site with its guard and whether it emits a
`server_log` line. B12 applies **clean** after the 19; `ds4-server` and `ds4_test` build
with zero errors and the same four `-Wpointer-sign` warnings (two sites, each seen in
both targets); `ds4_test --server` → `server: OK`, `ds4 tests: ok`; fresh-tree
byte-identity vs the tested tree holds; reverse-apply reads present on the built tree.
The new test is **mutation-checked**: moving one byte of the surface-length assertion
turns the suite red, which is the proof that the test executes.
**Step 4 owed for B12:** escape mid-thinking in one batched client, send the next
message, expect `generation cancelled mid-turn … visible-state=remembered-partial` then
a near-tail prefill, no `forked-payload`, and no eviction of the frontier slot. Expect
`visible-state=cleared` when the partial carried both reasoning and content, or reached
a tool call — that is the designed safe miss, not a regression.

**B13 added 2026-11-01** (owner's escape at 10:16; evidence in
`docs/RESPONSES_CACHE_MISS.md` §12). Applies **clean** after the 20-patch sequence on
`c97964b`; `ds4-server` and `ds4_test` build with zero errors and the same four
`-Wpointer-sign` warnings; `ds4_test --server` → `server: OK`, `ds4 tests: ok`; fresh-tree
byte-identity vs the tested tree holds; reverse-apply reads present. No new unit test: the
change is a branch on an existing predicate, and the observable is the log line
`kv cache entry kept reason=cancelled-*` in place of `kv cache discarded`. **Step 4 owed for
B13:** interrupt a turn while a long prefill runs, and confirm the payload survives
(`entry kept`, not `discarded`) and the following request still hits that token count.

**B14 added 2026-11-14** (owner's "the images keep being reprocessed every time"; evidence
in the 3 h log of the `start-qwen38-longctx-vision.sh` session, 06:15-09:04). Applies
**clean** after the 21-patch sequence on `b3f5018`. §Verification 1-3: `./build.sh` exit 0,
**22 of 22 `applied (clean)`** (this run needed no `-3`), last line
`b3f5018 + 8 upstream PR patches + 14 local patches`, `codesign -v` clean; fresh-tree
byte-identity holds for `ds4_server.c` **and** `ds4_help.c` vs the tested tree;
`ds4_test --server` → `server: OK`, `ds4 tests: ok` (only the documented
`thinking not closed` line); `test-kvstore-near-tail` → `PASS`;
`test-qwen-tool-disk-key` → the documented `FAIL (8 failures)`.
**Two new tests, both mutation-checked:** lowering `SERVER_IMAGE_CACHE_DEFAULT_MB` back to
128 fails 2 assertions in `test_vision_cache_mb_option`; a `put` that ignores its budget
fails `cache.bytes <= tight` in `test_server_image_embedding_cache_thrash`.
**Test defect found and fixed while adding B14:** `test_server_image_embedding_cache`
built its keys in one byte, so with the cap raised to `SERVER_MAX_IMAGES` (256) key 257
aliased onto key 1 and the eviction assertion would have passed for the wrong reason — the
loop and the lookup now use two key bytes. **Step 4 owed for B14:** start the vision
profile, confirm `vision embedding cache 1024 MiB, 256 entries` at startup, then run the
15-image agent session and confirm the per-turn pattern returns to
`hits = images-1, encodes = 1` instead of `hits = 0, encodes = 15`.

**B15 collapsed and B18 added 2026-11-15.** The collapse is `git diff` of the three
patch commits squashed into one file: a fresh worktree at `b3f5018` + the 23-patch
list applies with **0 failures** and the five touched files are sha256-identical to
the tested tree, so the collapse changes no code. Then §Verification 1–3 on the
24-patch chain: `./build.sh` exit 0, **24 of 24 `applied (clean)`**, last line
`b3f5018 + 8 upstream PR patches + 16 local patches`, `codesign -v` clean, binary
`e2fa07b5…`; fresh-worktree byte-identity holds for `ds4.c`, `ds4.h`,
`ds4_kvstore.c`, `ds4_kvstore.h`, `ds4_server.c` **and** `tests/test_kvstore_near_tail.c`
vs the tested tree; `ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail`
→ `PASS` (with the new vision-tail section); `test-qwen-tool-disk-key` → the documented
`FAIL (8 failures)`, unchanged count. **Step 4 PASSED for the same-images shape 2026-11-14
22:00** (owner's run, store cleared first, server started 21:47): `21:55:23 kv cache stored
tokens=307893 trimmed=0 reason=near-tail key=responses-prompt size=10136.63 MiB
save=4702.0 ms` → `22:00:43 generation cancelled mid-turn live=318864` → `22:00:56 live kv
cache miss … prompt=307893 common=307893 vision=match reason=token-mismatch` → `22:00:58 kv
cache hit text RESPPROTO tokens=307893 text=956539 key=responses-visible load=1731.0 ms` →
**`chat ctx=307893..307893:0 prompt done 0.000s`**, first 50 tokens 1.41 s later — **zero
tokens prefilled where the same escape cost 307,893 tokens / 583.140 s on 2026-11-14 19:56**,
with 0 `identity miss`, 0 `vision tail refused`, 0 `vision frontier rejected`, 0 `kv cache
discarded`, 0 prefill failures and 0 500s in the 1,126-line run. The store went 239 G/43
files → 96 G/18 files, and the only `continued` ladder stores in the window belong to a text
conversation on the same server, which is the intended split. **Step 4 still owed for B18:
the appended-screenshot resume** — the retry's prompt was byte-exact to the frontier (the
client dropped the escaped partial), so the splice did not run in the field and stands
unit-proven only. Operator note: the owner's own re-run of `./build.sh` produced a different
digest (`dfdea3a3…`) from the same commit, because the link is not reproducible — the commit
and the source byte-identity are the contract, never the digest.

**Eight-day re-check 2026-11-22 (same build, `dfdea3a3…` from `05de09a`, server up since 02:33).**
Clean on every safety property: since the fix there is **no** `identity miss`, `vision tail
refused`, `vision frontier rejected`, `kv cache discarded`, prefill failure or 500 anywhere in
the 12.7 MB vision log — the only ones present are the four misses and the one discard from
19:22–19:56 on 2026-11-14, before it. **New finding, not a defect in 0017:** the store is back
at 238 G/34 files and `supplementary admission has no room` has been logged **43 times** (most
recently 2026-11-22 22:47), with **no near-tail store since 2026-11-18 16:55** — so the vision
frontier is currently not being written at all. Cause and the three options are documented in
`docs/RESPONSES_CACHE_MISS.md` §13: `kv_cache_tail_admit()` needs whole-store free space,
while the main pool runs the store to its 240 GiB budget. **Mechanism corrected 2026-11-24**
(my 2026-11-22 wording said the pool "never evicts", which is wrong): the pool has its own
share (`kv_cache_tail_budget` = `min(budget/8, 16 GiB × resident_sessions)`) and it does
evict near-tail files (`kv_cache_tail_prune`, `evicted reason=near-tail-bound`, 25 lines in
that log, latest 23 Nov 21:43) — but the prune runs only *after* a successful store
(`ds4_kvstore.c:1376`), so a store already at budget refuses before any prune can help.
Re-measured 24 Nov: the store is nearly empty (1 file, 314 MB), near-tail writes resumed
(7 on 23 Nov, 1 on 24 Nov) and refusals resumed with them (10 across 23–24 Nov) — the
starvation returns within hours of heavy vision use, not after eight days. The cheapest
immediate answer is `--kv-disk-space-mb` (240 GiB today, 622 GiB free on the volume). **The
appended-screenshot resume is still owed** — the splice has never run in the field.
the bug cost.

**Re-verified 2026-11-24 after B19 was added** (`0018`, scheduler only, no format
or store change). Step 1: `./build.sh` → exit 0, `b3f5018` + 8 upstream + 17
local, every apply `applied (clean)`. Step 2: byte-identity — a throwaway
worktree carrying all 25 patches matches the tested tree in **both** files the
patch touches (`ds4_server.c`, `ds4_help.c`): `IDENTICAL`. Step 3: `ds4_test
--server` → `ds4 tests: ok`; `test-kvstore-near-tail` → `PASS`. **New fact, not
caused by B19:** `test-qwen-tool-disk-key` no longer *compiles* —
`tests/test_qwen_tool_disk_key.c:210` and `:231` call `kv_cache_store_current`
with 3 arguments and the signature took a 4th with `0016`. The record above
("it links and reports the documented `FAIL (8 failures)`") is therefore stale as
of `05de09a` (2026-11-14/15): the target was not run when 0016/0017 landed. Two
call sites, one fix; it needs its own patch and its own four-step. **Step 4 for
B19 ran the same day and PASSED on all three stated conditions** (owner restarted
onto the build at 13:44): `mixed_prefill_quantum=2048` at startup, no `chunk 128/…`
line in the run, and the peer's decode pausing rather than interleaving. **It also
falsified the bound this patch's own text claimed:** a held generation waits for the
whole prompt (39 s for a 23,395-token prefill, 283 s for a 191,211-token rebuild), not
one chunk. The comments in `0018`, `docs/SERVER.md` and the B19 row now carry the
measurement. **Ruling the same day: "prompt work always wins" — the bounded yield is
declined, so the stall stands (design constraint C7 in the private design doc).**

**Re-verified 2026-11-25 for B8 rewritten** (the patch that owns the supplementary
pool's standing, renamed from `…-sizes-with-resident-sessions`; store code only, no
format change, so the 240 GiB store stays warm). Step 1: `./build.sh` → exit 0,
`b3f5018` + 8 upstream + 17 local, **all 25 applies `applied (clean)`** — including
`0010`–`0018`, which sit after B8 and none of which touch `kv_cache_tail_admit` or
`ds4_kvstore_entry_eviction_score` (0 matches each, which is why extending B8 instead
of adding a patch was safe). Step 2: byte-identity — a throwaway worktree at
`b3f5018` + the 8 upstream + `0001`–`0008` + the committed `0009` matches the tested
tree in **all four** files it touches (`ds4_kvstore.c`, `ds4_kvstore.h`,
`ds4_server.c`, `tests/test_kvstore_near_tail.c`): `IDENTICAL` ×4. Step 3, run on both
the B8-only tree and the **full 25-patch chain**: `ds4_test --server` → `server: OK`,
`ds4 tests: ok`; `test-kvstore-near-tail` → `PASS`. The only warnings are the two
documented `-Wpointer-sign` lines at the B3 probe. `test-qwen-tool-disk-key` still
fails to compile at `tests/test_qwen_tool_disk_key.c:210` and `:231` with `too few
arguments to function call, expected 4, have 3` — **the same pre-existing break from
`0016` recorded above, unchanged by this patch.** Step 4 is **the swap and is owed**:
the running server is pid 46573 from 24 Nov 13:44 and it serves this agent, so the
restart is the owner's, fired detached per
`the private restart runbook`. Pass conditions after the swap: (a)
with the store at its cap, `kv cache stored … reason=near-tail` appears instead of
`supplementary admission has no room`; (b) `kv cache evicted reason=disk-cache-full …
hits=0` names files last read long ago and not the newest frontier; (c) a switching
conversation's prefill falls from ~20,000 tokens to the new turn's tokens.

**B20 added 2026-11-26** (`0019`, `ds4_server.c` only; no format change, so the 240 GiB store stays warm). **Step 1:** `./build.sh` → exit 0, `b3f5018` + 8 upstream + **18 local**, **all 26 applies `applied (clean)`**, `codesign -v ./ds4-server` silent, and the installed binary carries both new strings (`strings ./ds4-server | grep -c` → 1 for `responses-visible-reasoning`, 1 for `prompt checkpoint not written`). **Step 2:** byte-identity — a throwaway worktree at `b3f5018` + the 8 upstream + `0001`–`0018` + the committed `0019` applies clean with no 3-way merge and matches the tested tree: `IDENTICAL ds4_server.c`. **Step 3:** `ds4_test --server` → `server: OK`, `ds4 tests: ok`; `test-kvstore-near-tail` → `PASS`; only the two documented `-Wpointer-sign` warnings; `test-qwen-tool-disk-key` unchanged at its pre-existing `0016` compile break. The new `test_visible_checkpoint_keys_disk_by_replayed_rendering` is mutation-checked: forcing the answer rendering turns `ds4_server.c:22770` and `:22772` red (`ds4 tests: 2 failure(s)`), and restoring it turns them green. **Also recorded here, because the entry above still says owed: B8 step 4 PASSED on 2026-11-25 17:37–17:51** — the owner swapped the box himself; `17:50:25 kv cache stored tokens=301609 … reason=near-tail … save=2215.4 ms` proves condition (a); every `disk-cache-full` eviction in that run carried `hits=0` and the 366,616-token never-read anchor `63eb70c9` left first, proving (b); `17:51:28 … cached=303303 prompt=318674` → `chat ctx=303303..318674:15371` proves (c). **Step 4 for B20 is the swap and is owed.** Pass conditions: (a) after a stop, the store holds a `shutdown` checkpoint whose store line reads `key=responses-visible-reasoning`; (b) the first request after that stop hits that file and prefills only the new turn, where this same conversation paid 94,974 tokens on 2026-11-25; (c) a refused frontier write prints `prompt checkpoint not written reason=store-refused` instead of staying silent; (d) no `identity miss`, `kv cache discarded`, or 500 appears in the run. The restart is the owner's, fired detached per `the private restart runbook`, because the server being swapped serves this agent.

**B20 step 4 PASSED 2026-11-26 12:27** (owner stopped the server at 12:27:18 and restarted at 12:27:24, pid 37482, listening 12:27:28; the store had been wiped at 12:06:49, so nothing predated this build). **(a) passed** — `12:27:18 persisting resident KV cache before shutdown slot=1 tokens=136433` then `kv cache stored tokens=136433 trimmed=0 reason=shutdown key=responses-visible-reasoning size=4555.03 MiB save=629.4 ms`: the first live appearance of that key label. The other slot wrote `key=token-text` (106,034 tokens, 3,565.41 MiB, 331.7 ms) in the same stop, so the selector still distinguishes the tiers rather than relabelling everything. **(b) passed** — the header of that same file (`eafb5e44…`) reads `hits=1` with `last_used 12:27:48` against `created 12:27:19`, so the first request after the restart loaded it, and that request's own frontier (`2e0889ca`, keyed by its prompt text) holds 141,899 tokens: the resume covered **136,433 of 141,899**, so the turn cost **5,466 tokens** where the same shape cost **94,974** on 2026-11-25. **(d) passed** — no `identity miss`, `kv cache discarded`, prefill failure or 500 anywhere in the run. **(c) NOT exercised, still open** — no frontier write was refused, so `prompt checkpoint not written reason=store-refused` never had a cause to fire for; it stays owed until a pool at its share forces a refusal. **Method note, because it is the only way this was checkable:** the store's own headers are the evidence channel here — `server_log` writes stderr and a `| tee` capture holds only stdout, so the hit counters (`tokens @8`, `hits @12`, `created @24`, `last_used @32`) prove the read path where the log file proves nothing.

## Swapping the live server onto a fresh build

**Use `./ds4srv cutover`. It is the deterministic path, and `docs/CUTOVER.md` is the
procedure.** Restarts on this box are pre-authorized by the owner (standing ruling,
2026-12-02: restart the server and dump the checkpoint store rather than hold a fix),
and a cold store is not a cost worth asking about — the store is a cache. What is still
mechanical, not permission: the server being swapped may be the one serving the agent
that issued the command, so the fire goes detached, and the decision to revert lives in
the script rather than in a turn that can be killed.

```sh
cd ~/repos/ds4 && ./build.sh          # installs + re-signs ./ds4-server
codesign -v ./ds4-server              # must be silent
pgrep -f "ds4-server --ctx"           # the running one, untouched by the install
```

`build.sh` runs `codesign --force -s - ./ds4-server` after the copy. That is not
cosmetic: a copy-modified binary is SIGKILLed at startup by macOS code signing
("Invalid Page" inside dyld). If the kill returns *after* a re-sign, treat it as
a machine-level issue (AMFI events, disk health) — an owner call.

### Getting the previous binary back online (rollback)

**The binary `build.sh` replaces is unrecoverable afterwards.** It is not in git, and
macOS gives no way to read another process's image: measured 2026-11-29, `lldb -p
<server pid>` fails with "attached to process, but could not pause execution", and
`ds4-server` has no `--pid` flag (it prints help on `--help` before it reaches an
unknown option, so an unknown-flag probe exits 0 and proves nothing). On 2026-11-29
that cost the box its last known-good server: the running build was overwritten at
15:32 and the process that held it died at 16:54, so nothing could be restored.

`build.sh` now snapshots what it replaces, before the copy:

```sh
~/.ds4/bin/ds4-server.<YYYY-MM-DD-HHMM>      # one per install
~/.ds4/bin/ds4-server.previous               # a link to the newest snapshot
shasum -a 256 ~/.ds4/bin/ds4-server.previous # printed by build.sh at install time
```

Rollback is one detached command, and it re-signs (a copy is not signed):

```sh
~/.ds4/ds4-rollback.sh                    # restore ds4-server.previous
nohup ~/.ds4/ds4-rollback.sh >~/.ds4/rollback.log 2>&1 </dev/null & disown
```

It stops the server with `TERM` and refuses to force-kill, exactly like the restart
script, and it launches through the repo's own launcher — no ad-hoc flags. **A
rollback inside one checkpoint format is free:** the checkpoints on disk stay warm.
**A rollback across a `KV_CACHE_VERSION` bump costs a rebuild**, not a corrupt read —
the older build cannot load the newer files and the version check makes that a miss.

### The pinned known-good build (2026-12-01)

The box runs well on 2026-12-01, so that state is pinned by owner request. Two artifacts, one
label:

```sh
git -C ~/repos/ds4 describe --tags --contains known-good-2026-12-01    # a607fe3
ls -l ~/.ds4/bin/ds4-server.known-good-2026-12-01                      # -> the running digest
shasum -a 256 ~/.ds4/bin/ds4-server.known-good-2026-12-01 | cut -c1-16  # 72712287af7476e6
```

- **The tag is `known-good-2026-12-01`, annotated, on `a607fe3`, pushed to `fork`.** It is the
  commit that builds the running binary: `git log a607fe3..HEAD -- build.sh patches Makefile '*.c'
  '*.h' '*.m' '*.sh'` is **empty**, so the four commits after it are documentation, and a rebuild
  from the pinned `CONTRACT_REF` with that tree reproduces `72712287af7476e6`.
- **The binary copy is `~/.ds4/bin/ds4-server.pre-serve-2026-11-30-1721`**, the snapshot `build.sh`
  took on its own, reached through the label above. Same 3,355,296 bytes and same digest as the
  installed file.
- **A revert is a copy, not a rebuild:** copy the labelled file over `~/repos/ds4/ds4-server`,
  `codesign -s - -f`, then the detached restart. The store survives: the previous build
  (`ef9f0dde6073434c`) and this one share envelope version 3 and the same frame id, so no sweep
  delete is involved. **A revert to any build older than the compartment format does empty the
  store** at the startup sweep, and that costs every conversation a full rebuild.

Debug run (probe + trace, capture home `~/.ds4/fc-debug/`):
`~/.ds4/fc-debug/start-probe-trace.sh`. Its header carries the `nohup` form that
redirects stdout into a log file; without it the miss lines and the
`CACHEMISS_DEBUG` windows go only to the terminal and are lost on scrollback.

## Fetch: why the env gymnastics are load-bearing

On **this machine** `git fetch origin` cannot work: `origin` is SSH, SSH to
github.com times out (port 443 blocked), and a **global**
`url.git@github.com:.insteadOf https://github.com/` rewrites even explicit
HTTPS fetches back to SSH. `build.sh` therefore fetches anonymously over HTTPS
(repo is public) with the global config bypassed:
`GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null git -c credential.helper= fetch https://github.com/antirez/ds4.git main`.
On a machine without those quirks the same command still works (public repo, no
credential needed) — don't "clean it up" per-machine without re-reading this
section. Pushing to the fork has the same SSH problem: push over HTTPS with the
credential the CLI auth helper holds. The working one-liner is **not** written here,
because it carries a token inside the URL — a tokenized URL belongs in the private
runbook, never in a tracked file, not even as a template. Read it from there.

## Do-not list

- Don't push a branch to the public fork without scanning its commit **metadata** as well as its diff:
  `git log --format='%ae %ce' <base>..<branch>` must contain no machine hostname and no non-noreply
  address (this is what retired `pr/responses-fork-heal` on 2026-12-11, and `fix/responses-replay-status-tolerance`
  on 2026-11-11).
- Don't add `patches/` or `build.sh` to a PR artifact branch (the PR artifact stays a single code commit).
- Don't hand a new serving binary to the owner for a restart without checking
  `~/.ds4/bin/ds4-server.previous` exists. If it does not, `build.sh` has not run
  since the last install and there is no rollback — snapshot the installed binary by
  hand before the restart.
- Don't commit `patches/` changes without the §Verification four-step.
- Don't apply the raw #1206 diff. Use `pr1206-integrated.patch`; the raw one
  conflicts with #1175 and breaks one call site's arity.
- Don't re-derive a fix by copying files between the PR branch and the fix
  branch — that is how the 400 fix was silently dropped once (2026-10-07,
  recorded in `the private project trail`). Regenerate patches from commits;
  verify with `diff -q`.
- Don't share one `--kv-disk-dir` between profiles with different rope scaling
  (`DS4_QWEN4_YARN_FACTOR`). The checkpoint header has no rope field and the
  `ctx_size` filter is one-directional, so a 393k session can silently load
  262k-era KV computed in a different rotary frame. Rationale and layout:
  `docs/KV_PROFILE_ISOLATION.md`.
- Don't assume the fix branch's `ds4_server.c` is what builds. It is based on
  `0aaea5a` and is a carrier for `build.sh`/`patches/`/docs; the binary is
  upstream-tip + patches. The §Verification step 2 comparison is against the
  tested tree, not against the branch file.

## History rewrite 2026-12-11 — old commit hash → new

The fork-only history of both contract branches was rewritten on 2026-12-11.
Personal information left the archive. Home paths, the private notes repo's name
and its file paths, two private agent-session transcript names, one tokenized
push URL, and machine-default commit addresses are gone from every blob, every
commit message, and every author and committer field.

Upstream is untouched. `68112aa` is still an ancestor of this branch, and every
upstream commit keeps its hash and its `gpgsig` header.

**Mechanism.** `git filter-branch` over `68112aa..contract/68112aa` (10 commits)
and `b3f5018..contract/b3f5018` (73 commits). One literal map runs over file
content and over commit messages, and the identity is normalized to the fork's
own noreply address. The map replaces: the home directory path → `@HOME@`, the
per-user profile directory → `/etc/profiles/per-user/@USER@`, the private notes
repo's name → `private-notes`, an agent-session transcript name →
`<private-session-transcript>`, a private notes path or a private runbook name →
a plain phrase that names the artifact class, a tokenized push URL →
`<push url carrying a token slot>`.

**`git-filter-repo` was tried first and rejected.** It re-serializes every commit
it parses and drops the `gpgsig` header. That rewrote 1,201 upstream commits,
moved the pin from `68112aa` to a hash that does not exist upstream, and broke
the merge base. Rule for any future rewrite here: **rewrite a range, never the
graph.**

**Proof, measured on the rewritten objects before the push.**

- Each new tree equals the old tree with the map applied and nothing else. Path
  sets match, and every changed blob equals `scrub(old blob)`.
- Zero hits for the mapped literals across the closure: file content, commit
  messages, author fields, committer fields.
- 83 fork-only commits, all `Ian Gallagher
  <25665920+isgallagher@users.noreply.github.com>`.
- The build path holds here: `patches/0021-contract-on-68112aa.patch` applies
  clean to `68112aa`, and the applied tree equals the code commit's tree
  (`IDENTICAL`).
- The public endpoint serves zero hits at the new tips, read from
  `raw.githubusercontent.com`, not from a local tree.

**Old heads.** `contract/68112aa` was `3420f77`, `contract/b3f5018` was
`af21f05`, the tag object was `db4ff30`. GitHub still served all three by direct
SHA when this section was written, and no ref reaches them. Its own garbage
collection removes them; earlier removal is a GitHub Support request.

**Citations.** Prose in `docs/`, comments in `ds4_kvstore.c` and
`ds4_kvstore.h`, the archived patch text, and eight commit messages still carry
the old hashes, and the tag message names `a607fe3`. They record what was true
when they were written. This table closes them:

| old | new | the commit |
| --- | --- | --- |
| `05de09a` | `fdb3c7b` | collapse the vision patch chain into one (0016) and land the real fix (0017) 2026-11-14 |
| `089cdbb` | `dcab1b9` | Fix: the 512k and 1M launchers never exported DS4_QWEN4_YARN_FACTOR 2026-11-26 |
| `3420f77` | `ac90c7d` | config: template the home paths — @HOME@ in the repo, $HOME rendered at install/build 2026-12-11 |
| `430c450` | `1fcc9f3` | patches 0020: a row segment's frontier end may stay unaligned, plus the rollback path 2026-11-29 |
| `45ea92a` | `9096673` | ds4srv: one control for the launchd job, and a job whose process is the server 2026-11-30 |
| `51aa199` | `4de6a69` | contract on 68112aa: the merged code — 27 patches plus the two port fixes 2026-12-11 |
| `825e9df` | `e1a12a8` | docs: retire the near-tail pool as behaviour, close the vision finding, fix I-3 2026-12-02 |
| `9f1b602` | `031aede` | patches 0020: split the Qwen4 payload into a state part and row ranges 2026-11-29 |
| `a607fe3` | `522c075` | 0020: frontier write per turn instead of prefill-chunk cadence (M25 step 4) 2026-11-30 |
| `b30c55a` | `d8b5627` | shim: build fixes proven on the box — tell_router takes std::string, build-router makes the build dir 2026-12-11 |
| `c81ba84` | `518b302` | docs: take the private-store pointers and the tokenized URL out of tracked files 2026-12-11 |
| `d3a26e0` | `d1f06a5` | patches 0014: a request never deletes a checkpoint 2026-11-28 |

A hash outside this table is either upstream (unchanged) or outside this
repository. The full 83-pair map lives in the private project notes.

## History rewrite 2026-12-20 — old commit hash → new

Three fork-only tip commits on `contract/f231d4e` carried the owner's private
mail domain in their author and committer fields. Rewritten to the fork's own
noreply identity, `Ian Gallagher <25665920+isgallagher@users.noreply.github.com>`,
author and committer both; trees, messages and dates unchanged. The rewrite
touched only the three commits at the tip — the merge `60de9a8` and every
earlier fork-only commit keep their hashes.

| old | new | the commit |
| --- | --- | --- |
| `16fd526` | `f4d1cb2` | contract: move the pin to f231d4e — regenerate 0021, 18 files, 18,462 lines |
| `cc0a9e8` | `0f4eca1` | router: pair the V4.1 vision encoder with the 1214 weights (gap G46) |
| `2cf9579` | `e199729` | docs: G46 field-proven — the V4.1 child loads with the 1214 vision encoder (child 53570) |

The fork-only history keeps one committer address `ian@Ians-MacBook-Pro.local`
on the 2026-12-11 rewrite-record commit `6b29e58`; the owner ruled a local
hostname fine on 2026-12-20. The old tip SHAs are referenced by no branch.
The force push that replaces them is owed when the fork push unblocks.
