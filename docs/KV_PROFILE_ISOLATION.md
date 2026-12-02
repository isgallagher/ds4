# ds4 — one kv-cache directory per rope profile

> [!important] The rule
> **Give each rope scaling its own `--kv-disk-dir`.** Rope scaling, not context
> length, is the property a KV checkpoint cannot declare. Today the two profiles
> on this box (`262k` with YaRN off, `393k` with `DS4_QWEN4_YARN_FACTOR=1.5`)
> share `~/.ds4/kv-cache`, and that is safe only by accident.

Status: **recommendation, not yet applied** (owner decision pending, 2026-10-16).
Nothing in this file has been built or deployed. All evidence below was measured
or read on this box on 2026-10-16.

**Line numbers are from the deployed tree** = upstream `fc80bd6` + the patch set
in `build.sh`. That tree is not the working tree — see
`BUILD_PATCHES.md` § Do-not list. Re-create it for reading with:

```bash
R=$(pwd); git worktree add --detach /tmp/ds4-read fc80bd6
for p in <the build.sh patch list, in order>; do
    git -C /tmp/ds4-read apply "$R/$p" || git -C /tmp/ds4-read apply -3 "$R/$p"
    git -C /tmp/ds4-read add -A && git -C /tmp/ds4-read commit -q -m "apply $p"
done
```

The commit between steps is not cosmetic: the 3-way fallback needs an index that
matches HEAD, and without it `pr1169` and `pr1212` fail to apply.

---

## 1. What a checkpoint records — and what it cannot

The 48-byte header (`ds4_kvstore.c:394-417`, `ds4_kvstore_fill_header`) holds:

| bytes | field |
|-------|-------|
| 0-3 | magic + `KV_CACHE_VERSION` |
| 4-7 | quant bits, reason, ext flags, **model id** |
| 8, 12, 16 | tokens, hits, **ctx_size** |
| 20 | `KV_CACHE_PAYLOAD_ABI` |
| 24, 32 | created_at, last_used |
| 40 | payload_bytes |
| 48 (after header) | text_bytes |

The file **name** is the SHA-1 of the stored rendered text, and the lookup
compares that hash against hashes of the incoming prompt's prefixes
(`ds4_kvstore_find_text_prefix`, `ds4_kvstore.c:1396`; entry comment in
`ds4_kvstore.h`).

**There is no rope field, and no spare byte to put one in.** A word-boundary
search for `rope`, `yarn`, `rotary`, `mscale` across `ds4_server.c` and
`ds4_kvstore.c` returns zero hits: nothing in the server or the store path knows
the setting exists.

### 1a. What the frame digest covers now (patch `0020`, and the 2026-11-29 additions)

`kv_cache_frame_id` (`ds4_server.c`) hashes the rope frame bytes, the model id, the
routed-expert quantization, the context, the model file size and its GGUF header
into a 24-bit id stored in header bytes 21-23. The startup sweep deletes any file
whose id differs, so a shared directory is a warmth question, not a correctness one.

**Two settings were missing from that list until 2026-11-29, and both are in now:**

- **The compartment format.** A checkpoint is now a *manifest* (`KV_CACHE_VERSION`
  stays 2 for a whole-payload file; `DS4_KVSTORE_VERSION_MANIFEST` is 3), and the
  sweep accepts **only version 3**. Every version-2 file in the directory is deleted
  at the first start of a manifest build — the sacrifice the owner accepted on
  2026-11-29, so the profile stores are wiped once rather than twice.
- **The drift-patch flags.** `ds4_gpu_drift_flags()` (`ds4_metal.m`) packs the five
  env settings and the tensor-API capability into one word, and that word goes into
  the digest. It is the same word the shader library is compiled from and the same
  one the startup line prints, so a checkpoint can never be accepted under one rule
  and rejected under another. Booting with `DS4_METAL_MATH_SAFE=1` therefore wipes a
  store built without it — as it should: the rows are different numbers.

The startup line reports both: `kv cache sweep ... version=3 ... removed=N ...
segments=N orphan_segments=N`, and `ds4: drift-patch flags packed for the checkpoint
frame: 0xNN`.


## 2. Why the setting changes the payload

`qwen4_rope_configure` (`ds4.c:6976-7002`) reads `DS4_QWEN4_YARN_FACTOR` and,
when the factor is above 1.0, rescales the rotary inverse frequencies **for all
positions** and changes `mscale`. It is not a beyond-262k-only adjustment.

Consequence: a stored checkpoint holds K vectors rotated under the boot-time
scaling. A session booted with a different factor computes the continuation in a
different rotary frame. Reusing that prefix is silently wrong — nothing errors,
the attention scores are simply computed against mismatched rotations.

## 3. Why `ctx_size` is not a guard

The lookup filter is one-directional (`ds4_kvstore.c:1408`):

```c
if ((uint32_t)ctx_size < e->ctx_size) continue;
```

- A 262k session **cannot** load a 393k checkpoint. That direction is blocked.
- A 393k session **can** load a 262k checkpoint. That direction is open, and it
  is the direction a move to the long-context profile walks through.

The proxy also fails at equal context. YaRN is an independent env knob, so
`--ctx 393216` with factor 1.5 and with factor 1.2 produce entries with
**identical headers** and different rotations. Nothing can distinguish them.

The two regimes are separated today only because the launchers happen to pair
`ctx 393216` with `YARN=1.5` and `ctx 262144` with no YaRN. A convention that
lives in a shell script is not a guard.

## 4. Recommended layout

| profile | flags | directory | launcher |
|---------|-------|-----------|----------|
| 512k + vision (daily driver) | ctx 524288, `DS4_QWEN4_YARN_FACTOR=2.0` | `~/.ds4/kv-cache-512k` | `start-qwen38-512k.sh` |
| 512k + vision, 2 resident sessions | same, `--batched-session 2` | same as above, **deliberately** — identical rope frame, so checkpoints carry over instead of being rebuilt | `start-qwen38-512k-2s.sh` |
| 1M + vision | ctx 1048576, `DS4_QWEN4_YARN_FACTOR=4.0` | `~/.ds4/kv-cache-1m` | `start-qwen38-1m.sh` |
| any other context | its own factor | derived: `~/.ds4/kv-cache-yarn<N>` | `CTX=<n> YARN=<f> ./start-qwen38-512k.sh` |

> [!note] Since patch 0020 the launcher derives the directory from the factor, and the
> server sweeps the store at startup and deletes any checkpoint whose version, payload
> ABI or provenance frame (rope table, mscale, native ctx, model, quant, ctx, model-file
> shape) is not its own. §1–§3 asked for a guard that was not a shell convention; that is
> what shipped, so the directory split is now about keeping each store **warm** rather
> than about correctness. The 262k, 393k and batched launchers this table used to name
> were retired on 2026-11-27; they are in the git log, and `CTX=262144 YARN=1.0` or
> `CTX=393216 YARN=1.5` reproduces them through the 512k launcher.

> [!warning] The directory names above are the recommendation, not the field state
> Both the 262k vision profile and the 393k YaRN profile are launched today against the **same** `~/.ds4/kv-cache`, which is exactly the mixing §1–§3 warn about. The batched-vision launcher shares it on purpose (same frame); the YaRN launcher warns on every start and refuses a YaRN factor at native context. The rename below is still the correct fix and is still not done.

> [!tip] Watch for a context/cold-path mismatch
> The live 2026-10-31 invocation carried `--kv-cache-cold-max-tokens 393216` against `--ctx 262144` — a leftover from the YaRN profile that asks the cold path for checkpoints wider than the context can hold. The batched launchers derive the value from `CTX` so it cannot drift.

- Rename the current store to `~/.ds4/kv-cache-262k` **while the server is
  stopped** — the live store holds those paths. Do not delete it: it holds
  recoverable frontiers.
- The store directory is created recursively when missing (`kv_mkdir_p`
  `ds4_kvstore.c:356`, called at 628), so the 393k profile needs no prep.
- Budgets are per store instance, so each profile gets its own `--kv-disk-space-mb`
  and nothing else. **The separate near-tail allowance and its prune were deleted on
  2026-11-28 (M21 part 1, design C10):** one eviction runs against the store's whole
  budget, in the order `--kv-cache-evict-order=read|write` selects. What an operator
  buys with disk budget is the store, not a share of it. The arithmetic that used to
  live here — `kv_cache_tail_budget = min(budget/8, 16 GiB × resident sessions)`, and a
  prune keeping `2 × resident sessions` entries — described a pool that no longer
  exists, and `evicted reason=near-tail-bound` can no longer occur. What the numbers
  still mean: a 393k checkpoint is ~12.3 GiB (§5), so a 120 GiB store holds about nine
  of them and a 240 GiB store about nineteen, with read-order eviction deciding which.
  `resident_sessions` survives only as the number the batched-mode startup line prints.
  Separate directories stop the 393k profile's ~12 GiB checkpoints from evicting the
  262k profile's small ones. Measured in the field on 2026-10-16: one session's
  25,527-token store evicted another session's 70,190-token checkpoint, which was the
  checkpoint that session had just rebuilt from.
- Space is not the constraint: 615 GiB available on a 1.8 TiB volume, store at
  59 GiB across 20 files (measured 2026-10-16 22:5x). Two 120 GiB budgets fit.

## 5. What the 393k profile costs, per checkpoint

Measured on this box (Q4, Metal, chunk 8192):

- **Prefill: 505-991 tok/s** (15,786 tokens in 27.667 s = 571 tok/s) → about
  2 ms of recovery per token.
- **A checkpoint is about 32 KiB per token** (4,687 MiB at 150,757 tokens;
  6,514 MiB at 196,608 tokens).
- **A store takes 7.4-9.2 µs per token** (1,112 ms at 150,757; 236 ms at 25,527).
- At **393,216 tokens that is about 12.3 GiB and about 3.6 s per checkpoint**,
  and a store's whole budget — not a pool share, since 2026-11-28 — is what decides how many such entries survive.

This is why `--prefill-chunk` is the wrong lever for checkpoint density: that
flag is also the prefill batch cap (`ds4_prefill_cap_for_prompt` `ds4.c:14303`,
applied per session at `ds4.c:74024`), so lowering it slows every rebuild by the
same factor it increases store frequency.

## 6. Verifying a profile after the switch

- **Rope:** the server prints its YaRN configuration to stderr **only when YaRN
  is active** (`ds4.c:7002`). Grep the profile's log after launch: the line's
  presence proves which scaling actually booted.
- **Binary and flags:** verify by artifact, not by `pgrep` pattern — match
  `lsof` device:inode and the sha256 of the running text against the installed
  file, and read the flags from argv. Procedure: `BUILD_PATCHES.md`
  § Swapping the live server onto a fresh build.
- **Expect one full rebuild** on the first request of a new profile. That is the
  cost of an empty store, not a regression.

## 7. The fix that removes the convention (not written)

**Salt the checkpoint key with the rope setting.** The filename is already the
SHA-1 of the stored text, and the lookup hashes prompt prefixes with the same
routine. Fold the rope factor into the hashed bytes and entries from different
scalings become structurally unable to match each other.

- No header format change, no version bump, no new flag to remember.
- Cost: every existing filename changes, so the store starts empty once. It is a
  cache; that is acceptable.
- Sites: the store-side hash write and `ds4_kvstore_find_text_prefix`
  (`ds4_kvstore.c:1396`).

This is strictly better than the directory rule because the code enforces it.
Until it exists, the directories are the only isolation available.

## 8. Related open findings (do not re-derive)

- **Vision requests write no checkpoint at all.** **CLOSED — this was true of the tree
  before patches `0016`/`0017`, and it is not true of the build.** The `!multimodal` gates
  are gone: a picture conversation now writes a frontier every turn and carries a vision
  identity trailer, and an image appended after an escape is spliced rather than forcing
  a rebuild (§18, and the field receipts F6 on 2026-12-01 16:40 and the D-19.1 receipt on
  2026-12-02 09:42 — `kv cache stored … reason=near-tail` on a two-image turn, then a hit
  at the frontier with the third image in the tail). The line numbers in the original
  finding were read off the pre-`0017` source and no longer point at anything.
- **The interval store is an equality test.**
  `ds4_kvstore_continued_store_target` (`ds4_kvstore.c:769-776`) returns 0 unless
  `live_tokens % step == 0`. It fires only when decode walks across the exact
  multiple (`ds4_server.c:14513`); prompt growth jumps over it. Measured: one
  store across 93k tokens of agentic prompt growth.
- **Disk recovery ignores the divergence point.** Every load call site passes
  only the rendered prompt text (`kv_cache_try_load_text`, `ds4_server.c:11756`),
  so recovery distance is set by what was stored, never by where the two
  histories diverged. A 40,610-token re-prefill on 2026-10-16 traced to exactly
  this.
