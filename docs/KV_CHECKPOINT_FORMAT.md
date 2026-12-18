# The KV checkpoint file — specification

**Status: normative.** This page defines every file the server keeps in a `--kv-disk-dir`
directory, what each byte means, what makes a checkpoint correct, and what makes one
readable. Code that disagrees with this page is wrong, including code that passes its
tests today. §13 lists every defect this page found, with its status: **as of 2026-11-30
D-1, D-2, D-3, D-5 and D-4 are closed with field receipts (D-4 on 2026-12-02: the store line by M26.5, the eviction line and the refusal reason by T-18)
is the only one still open.**

**Written 2026-11-30**, after two compartment builds shipped and failed in the field on the
same night. The format was built in three steps from the writer outward, and the writer and
the reader were never made to agree on paper first. This page is that paper.

**Evidence base.** Every `file:line` is read from `/tmp/ds4-spec` = upstream `b3f5018` +
8 upstream + 19 local patches applied clean from `~/repos/ds4` at `45ea92a` (`none` markers,
`PRISTINE TREE = LANDED TREE`). That is the source that compiled the installed binary
`9715ed6d88853c61`. Claims marked **measured** come from `~/ds4-512k.log` or from the store
directory on this box, with the line quoted. Claims marked **inference** are mine and unproven.

---

## 1. Vocabulary

| Term | Meaning |
|---|---|
| **checkpoint** | One resumable state of one conversation at one depth. Two file kinds today, one file (v2) or several (v3). |
| **envelope** | The store's own 48-byte header, in front of every file the store *indexes*. |
| **key text** | The rendered prompt text a checkpoint is keyed by. A checkpoint is findable only by a request whose text starts with it. |
| **frontier** | The token depth a checkpoint resumes at. `tokens` in the header. |
| **state** | The part of the payload that changes on every write: the fixed-size tensors. |
| **row range** | The part of the payload that does not change once those tokens are computed: the attention rows of one token range. |
| **coverage** | Every payload byte is held by exactly one file of the checkpoint. |
| **miss** | A file exists but this request cannot use it. Never an error, never a delete. |
| **corrupt** | A file's own bytes fail their own layout proof. A miss for this build; the startup sweep may delete it. |

## 2. The directory

- One directory per rope profile in practice, one per server always (C2). The header now
  carries a provenance frame id (§11), so a shared directory costs warmth, not correctness.
- Every file is named `<40 hex>.kv`. `ds4_kvstore_sha_hex_name` (ds4_kvstore.c:341) is the
  only test of "this file is mine"; **a file whose name is not 40 hex is never touched** by
  the sweep or the eviction, whatever it is.
- All writes go to a temporary in the same directory (`kv_tmp_name`, ds4_kvstore.c:1630) and
  are published by `rename`. A half-written file therefore never carries a final name.
- The name of a file means one of three things, and only the envelope says which:
  the SHA-1 of the key text (a v2 checkpoint or a v3 manifest), the SHA-1 of the file's own
  bytes (a v3 row segment), or the SHA-1 of `"<manifest sha>" ++ "state"` (a v3 state segment).

## 3. The envelope — 1,024 bytes (v4), every indexed file

`ds4_kvstore_fill_header` (ds4_kvstore.c) writes it; `kv_read_header_impl` reads it.
Integers are little-endian. **v4 (2026-12-16): the envelope is 1,024 bytes** — offsets 0-47
unchanged from v3, the lineage fields at 48-147, and 876 bytes named reserved and
required zero on read (so a later field is a row here plus a version bump, never a
leftover byte). The reader asserts `header_bytes` equals `DS4_KVSTORE_FIXED_HEADER`
(1,024), every reserved byte is zero, and `layout_flags`/`ids_digest_kind` carry only
the named bits — a layout mismatch is a miss at the first byte, never a wrong parse.

| Off | Size | Field | Notes |
|---|---|---|---|
| 0 | 3 | magic `KVC` | a file without it is not an envelope (see §10: segments have no magic) |
| 3 | 1 | **version** | `2` = whole payload, `4` = manifest (`DS4_KVSTORE_VERSION_MANIFEST`). Anything else is refused at read (`3` was the 48-byte manifest; the sweep removes it). |
| 4 | 1 | routed-expert `quant_bits` | supported set: 2,4,5,6,8 |
| 5 | 1 | reason | `cold`1 `continued`2 `evict`3 `shutdown`4 `agent-system`5 `agent-session`6 `near-tail`7. **Descriptive only: it decides nothing about eviction since C10.** |
| 6 | 1 | `ext_flags` | bit 0 tool map, 1 responses-visible, 2 thinking-visible, 3 session title, 4 vision identity, 5 conversation id. Bit 1 or 2 selects the key kind the log prints **and, since the single-kind ruling, whether the checkpoint is written at all, whether a restore may land on it, and whether the boot sweep keeps it — §21.** |
| 7 | 1 | `model_id` | |
| 8 | 4 | **tokens** | the frontier, in tokens |
| 12 | 4 | hits | re-stamped on every load (`ds4_kvstore_touch_file`) |
| 16 | 4 | ctx_size | inside the frame digest, so `--ctx` is part of a checkpoint's identity |
| 20 | 1 | `KV_CACHE_PAYLOAD_ABI` | the payload *shape* version (3 since the boundary row, §22) |
| 21 | 3 | **frame id** | 24-bit provenance digest (§11) |
| 24 | 8 | created_at | |
| 32 | 8 | last_used | the eviction clock (§9) |
| 40 | 8 | `payload_bytes` | **v2: the payload body length. v4: the segment-index length.** One field, two meanings, chosen by the version byte. |
| 48 | 2 | `header_bytes` | 1,024 (`DS4_KVSTORE_HEADER_BYTES`); the reader asserts equality |
| 50 | 2 | `layout_flags` | bit 0 = lineage present (`DS4_KVSTORE_LAYOUT_LINEAGE`); rest required zero |
| 52 | 4 | `parent_tokens` | the depth this checkpoint inherited rows from (the donor's depth, the carry cursor; 0 = no donor) |
| 56 | 4 | `ids_digest_kind` | 0 = no digests, 1 = SHA-1 over the token-id list in native 4-byte little-endian form |
| 60 | 4 | reserved | zero |
| 64 | 41 | `parent_sha` | the parent manifest's sha, 40 hex + NUL (3 pad); empty when no lineage |
| 108 | 20 | `parent_ids_digest` | SHA-1 over this checkpoint's first `parent_tokens` ids — must equal the parent's `ids_digest` |
| 128 | 20 | `ids_digest` | SHA-1 over this checkpoint's own full id list |
| 148 | 876 | reserved | **named reserved, required zero on read** |

After the envelope: a 4-byte `text_bytes`, the key text, then the body (§4 or §5), then the
trailer. The trailer is a sequence of sections located by `ext_flags` bits
(`kv_trailer_write`) and it is **read from the file's current position** after the payload
(`hooks->load`). The position rule is therefore part of the format, and it was a defect
(§13, D-3 — fixed 2026-11-30).

**The three writers of a published header** (store, `ds4_kvstore_touch_file`,
`kv_cache_rewrite_trailer`) all copy the lineage fields back from the entry they just read:
`fill_header` memsets, so a re-stamp that forgets them erases the lineage on the first
load — the §19 failure class. One assertion per re-stamp path in
`tests/test_kvstore_near_tail.c` (`lineage_case`: write, touch, re-read, fields unchanged).

## 4. Version 2 — the whole-payload checkpoint

One file, one checkpoint. Written by `qwen4_session_save_payload` (ds4.c:65717), read by
`qwen4_session_load_payload` (ds4.c:65767). **DeepSeek V4.1 Flash (ds41) writes the same
envelope with its own body** — `ds41_save_payload` (ds4.c:65811), read by `ds41_load_payload`
(ds4.c:65838): payload header (13 u32, tag `0x413431`), token list (4·rows), logits
(4·`N_VOCAB`), then the state spans `ds41_state_spans` (window 40 layers × min(pos,128) × 512
× 4, compressed 4 owners, index 4 owners, previous pairs when pos is odd). Measured
2026-12-15: the server called the compartment writer for every store and the engine answered
`state=0`, so V4.1 held no checkpoint at all; the server now dispatches on
`ds4_engine_is_qwen4` — Qwen4 → compartments, every other family → this whole-payload writer.

**The per-turn frontier follows the same dispatch (2026-12-15, second landing).**
`kv_cache_maybe_store_prompt_tail` (ds4_server.c) carried
`!ds4_engine_is_qwen4(s->engine)` from pr1200, when Qwen4exp was the only family ds4
served. After the dispatch above that clause skipped every V4.1 frontier write
silently — an I-11 violation, since the skip sat before the coverage check and
printed nothing. Measured on child 49172: the 525k-token conversation held only
`reason=cold tokens=8811 size=64.35 MiB` (20:37:44) and `reason=evict tokens=539958
size=3310.03 MiB save=876.8 ms` (22:47:13), with zero `reason=near-tail` lines.
The gate is gone, so every family the store can write gets its per-turn frontier.
**Cost, stated plainly:** a whole-payload frontier is the whole conversation — about
6.6 KiB per token, so ~3.3 GiB at 525k (the evict write's `size=3310.03 MiB`) and
~6.6 GiB at 1M, against the V4.1 row's `KV_GB=32` budget (~5 frontiers at 1M).
Measured on the new build (2026-12-16): `tokens=403106 size=2473.87 MiB
save=599.3 ms`, `tokens=404100 size=2479.95 MiB save=594.6 ms`,
`tokens=407349 size=2499.81 MiB save=617.7 ms` — ~2.47 GiB and ~0.6 s per
turn at 403k. Qwen4 pays ~1.9 GiB a turn for a new range set because it has a
compartment layout;
ds41 has none (`ds4_session_payload_state_bytes` returns 0, ds4.c:67022), so its
frontier is rewritten whole. The trade is deliberate: the alternative is a 37-minute
rebuild after a crash — the 508,440-token rebuild on 2026-12-15 ran 2262.3 s at
224.7 t/s (`prompt done`, 21:44:15 → 22:21:57).

Body order for Qwen4, exactly once:

| # | Bytes | Content | Size |
|---|---|---|---|
| 1 | 52 | payload header, 13 u32 | magic `DSV4`, payload version, ctx_size, prefill_cap, ctx_cap, ctx_cap, `N_EMBD*N_HC`, **rows**, `N_LAYER`, `N_HEAD_DIM`, `N_INDEXER_HEAD_DIM`, `N_VOCAB`, tag `0x51573803` |
| 2 | 4·rows | the token list | every id must be `< N_VOCAB` on read (ds4.c:65794) |
| 3 | 4·`N_VOCAB` | the logits row | |
| 4 | 4 | `mtp_rows` | `rows-1` when the pending row is present, else 0 |
| 5 | 4 | `tail` | 1 when the predictor holds the pending row for the last token |
| 6 | `4·N_EMBD·N_HC` | `mtp_tail_R` | only when `tail` |
| 7 | per layer | **one pass over `il` in `0..N_LAYER`, in layer order** | a **linear** layer writes `layer_lin_state` then `layer_lin_hist` (fixed size); any other layer writes `layer_k_cache`, `layer_v_cache`, `layer_ik_cache`, `layer_block_key` for `[0, n)` where `n = mtp_rows` for the predictor layer and `n = rows` for every other one |
| 8 | fixed | `ple_hist` | `(N_PLE_CONV-1)·N_PLE_NGRAM·N_EMBD·N_HC·4` |
| 9 | 32 | `ple_prev[8]` | `DS4_MAX_PLE_NGRAM = 8` (ds4.c:521), one u32 each, each `< N_VOCAB` on read (ds4.c:65861) |
| 10 | 4 | `mrope_delta` | |
| 11 | 16·rows | `pos3` | **one block at the end of the file, not per layer** |

**The two facts that the compartment format turns on:**
- The pass at line 7 is branched per layer already (`ds4_qwen4_layer_is_linear`), so "the
  fixed-size part" and "the row-sized part" are not a new idea in the engine — they are the
  branch the writer already makes.
- Line 7 interleaves the two kinds **by layer**, so a v2 file is not "state then rows".
  Any claim that per-range files concatenate to a v2 file is false. This was written into
  the design as an acceptance criterion and it was wrong (§13, D-1's history).

## 5. Version 4 — the compartment checkpoint (v3 was the 48-byte manifest; v4 the 1 KiB one)

Three kinds of file, one checkpoint. The envelope is version 3 only on the **manifest**; the
two segment kinds carry **no envelope at all**.

### 5.1 The manifest

Name: the SHA-1 of the key text, as in v2 — because lookup hashes the request text and
compares a stored byte prefix, and anything else would need a second index.
Contents: `envelope | text_bytes | key text | segment index | trailer`. **No payload.**
`payload_bytes` holds the index length.

The index (`kv_manifest_build_index` ds4_kvstore.c:1777, `kv_manifest_read_index` :470):

| Off | Size | Field |
|---|---|---|
| 0 | 4 | magic `0x4d564b34` (`4KVM`) |
| 4 | 4 | `segment_tokens` (32,768 today) |
| 8 | 4 | state present |
| 12 | 4 | `row_count` |
| 16 | 8 | `state_bytes` |
| 24 | 8 | `rows_bytes` = sum of every row range's bytes |
| 32 | 41 | state segment name (hex, NUL-terminated) |
| 73 + 57·i | 41 | range *i* name |
| | 4 | `row_start` |
| | 4 | `row_end` |
| | 8 | bytes of that range's file |

An index is rejected (a **miss**, the file stays) unless: `row_count` in `1..4096`
(`DS4_KVSTORE_MAX_ROW_SEGMENTS`), the byte length equals the declared count exactly, the
ranges run from 0 to `tokens` with no gap and no overlap, every `row_start` is on the
4-token block, `Σ bytes == rows_bytes`, and `state_bytes != 0` (ds4_kvstore.c:515-530).

### 5.2 The state segment

Name: SHA-1 of `"<manifest sha>" ++ "state"`. Written by `ds4_session_save_state_payload`
(ds4.c:66519). Contents: rows 1-6, 8, 9, 10 of the v2 table — that is **the payload header,
the token list, the logits row, the two predictor fields, the pending row, every linear
layer's state and conv history, the PLE conv history, the n-gram context, the mRoPE delta**.
No attention rows. No `pos3`.

**v4 adds the boundary section (§22)**: a u32 count, then per entry a u32
`boundary_rows` and the predictor layer's boundary row for token `boundary_rows-1`
(2,560 bytes, plus the one 256-byte block key when `boundary_rows % 4 == 0`). The
engine part's size is `ds4_session_payload_state_bytes` (ds4.c:66501); the segment is
that plus the section (4 + 4·count + Σ row bytes). and it is **measured** at
119,597,152 bytes for a 131,072-token checkpoint (`3a881aa4….kv`, store directory, 23:31).

### 5.3 The row segment

Name: the SHA-1 of the file's own bytes. Written by `ds4_session_save_rows_payload`
(ds4.c:66581). **No header of any kind.** Contents, in order: for every non-linear layer in
layer order, `k[start,end)`, `v[start,end)`, `ik[start,end)`, `block_key[start/4, …)`; then
`pos3[start,end)`.

Per-token bytes on this model, and they close exactly:

| Part | Bytes per token |
|---|---|
| `k` + `v` | 2 × (`N_HEAD_KV·N_HEAD_DIM·2`) = 2 × 1,024 |
| `ik` | `N_INDEXER_HEAD_DIM·4` = 512 |
| `block_key` | 256 per **4** tokens = 64 |
| 13 attention layers | 13 × 2,624 = 34,112 |
| `pos3` | 16 |
| **one token** | **34,128** |

**measured:** 32,768 × 34,128 = 1,118,306,304 = the size of every full range file in the
store directory (016ada20…, 58a6bb38…, 6c627efb…). The 131,072-token checkpoint's last range
is 1,118,303,488 — short by **2,816**, which is one predictor row (2,560 of k+v+ik, plus one
256-byte block key), because the predictor block holds no row for the last token.

### 5.4 Range rules

- `DS4_KVSTORE_SEGMENT_TOKENS = 32768` (ds4_kvstore.h:24). A constant, not a flag: a knob the
  launcher passes and the server refuses is the 2026-11-28 seam failure.
- A range's **start must be on the 4-token compressed block**, because a pooled block key is
  written per four rows and `floor(end/4) - floor(start/4)` must equal `floor((end-start)/4)`.
- A range's **end may stay unaligned only at the checkpoint's own frontier**
  (`qwen4_payload_row_range_ok`, ds4.c:65637; repo `430c450`). A conversation stops at any
  row count; the whole payload has always held `floor(rows/4)` block keys.
- A range is complete once its tokens are computed, and its bytes never change — **except**
  the frontier range, which is why it is re-written by the next checkpoint of the same
  conversation. Content-addressed naming is what makes that cheap when the bytes agree.

## 6. The coverage identity

One equation defines a correct compartment checkpoint (v4, with the boundary section §22):

```
state_seg_bytes  +  Σ (bytes of each row range's file)  ==  ds4_session_payload_bytes(session)
                                                             +  boundary_framing
```

`state_seg_bytes` is the engine state plus the boundary section; each inherited range that
ended at a writer's own frontier is short by exactly its boundary row, which the section
carries, so the rows and the section cancel and the one part left over is the section's
framing: `boundary_framing = 4 + 4·count` (the count u32 and one depth u32 per entry). A
checkpoint with no inherited short range writes `count = 0` (framing 4).

It is enforced at publish time, against the **sizes on disk**, not against a formula
(ds4_kvstore.c:2050-2067). A write that fails it publishes nothing: every range this call
created is unlinked, and a range that was already on disk stays because somebody else names
it (ds4_kvstore.c:2116-2130).

Two independent computations of the right-hand side exist in the code:

1. **the formula** — `ds4_session_payload_bytes` (ds4.c:65373) → `qwen4_payload_tensor_bytes`
   (ds4.c:65557), which walks the layers and sizes the predictor layer by `mtp_rows`;
2. **the writer** — `qwen4_payload_write_body` (ds4.c:65646), which is the same walk in the
   same order, and is what the file sizes come from.

The two are meant to be the same walk. **The 2,816-byte failure this section was written
about was not a disagreement between them — it was the store's carry rule inheriting a
frontier range (§13 D-1, closed 2026-11-30 with the field receipt `segments=1/5`).** The
format rule that follows stands, and it cost two builds to learn: **one function owns the
byte table, and every other number in the store is derived from it.** A second computation of
the same size is the defect, whatever its current difference happens to be — and so is a
second *policy* about which bytes get reused, which is what actually broke.

## 7. Reading a checkpoint — the order of proofs

`ds4_kvstore_try_load_text_bound` (ds4_kvstore.c:2683). Every step that fails is a **miss**:
the request runs on, and no file is unlinked (C11, M23).

1. hash the request's key text; look for that name.
2. envelope: magic, version ∈ {2,3}, supported quant, model id, ctx, `PAYLOAD_ABI`, frame id.
3. `text_bytes` and the size proof: `48 + 4 + text_bytes + payload_bytes ≤ st_size`.
4. the stored key text must be a **byte prefix** of the request text
   (`ds4_kvstore_byte_prefix_match`, :1133). This is why no checkpoint deeper than the point
   where two conversations split can serve both of them.
5. the trailer's `verify` hook (image identity, and the visible-transcript check).
6. seek to the payload start: `48 + 4 + text_bytes`, plus `index_bytes` when version 3
   (ds4_kvstore.c:2770-2772).
7. v3 (`kv_manifest_load_payload`, :2622): open the **state** file, load it, and check its
   header's `rows` against the manifest's `tokens`; then open each row file **in index order**
   and load its range. Each load validates the file against its declared byte count before it
   reads, so a truncated or a wrong-range file is refused rather than read into the next
   tensor. A missing file logs `kv cache segment miss file=%s` and is a miss.
   v2: `ds4_session_load_payload` reads §4 straight through.
8. the session's token count must equal `hdr.tokens`, or the load is dropped.
9. the effective prompt is rebuilt from the stored token history plus the tokenized text
   suffix after the byte prefix (multimodal requests take the spliced-tail path instead).

**The list judges one candidate, and a step-5 rejection ends the search.** Steps 1-4 run
inside `ds4_kvstore_find_text_prefix_bound` (ds4_kvstore.c:2543), which returns the single
deepest entry whose key text hashes to a prefix of the request. Step 5's rejection returns 0
and frees the path (ds4_kvstore.c:2750-2759), so the caller cannot exclude that file and
search again. The walk that exists for exactly this (`ds4_server.c:15051`, four attempts
through `ds4_kvstore_lookup_bound`) runs only when a load *succeeded* and the fork guard
rejected, and the guard is skipped for files carrying `DS4_KVSTORE_EXT_VISION_IDENTITY`
(ds4_server.c:15096). **A trailer-identity rejection is therefore a stop, not a miss: the
next-shorter checkpoint is never opened.** Recorded as D-6, with the receipt.

**A resumed session is a state snapshot at a position, not a bag of rows.** 36 of the 49
layers keep one recurrent state for the whole prefix; only 13 keep per-token rows. So a
checkpoint resumes at *its own* frontier and nowhere between frontiers, and a truncated load
is legal only if the state it carries belongs to the row count it loads.

## 8. Writing a checkpoint

- One production call site: `kv_cache_store_live_prefix_text` (ds4_server.c) →
  `ds4_kvstore_store_live_prefix_segments` (ds4_kvstore.c:1804) for Qwen4, and
  `ds4_kvstore_store_live_prefix_text` (the whole-payload writer, §4) for every other
  family (2026-12-15). Whole-payload writes also remain for `ds4_agent.c` and the tests.
- Reasons and when they fire: `cold` (a request that reused nothing), `continued` (the ladder,
  every `--kv-cache-continued-interval-tokens`), `near-tail` (the prompt grew past the last
  frontier write by a prefill chunk — REQ-9, and coverage is the conversation's own, never the
  slot's), `evict` (a departing slot), `shutdown` (a clean stop). **A skipped write prints a
  reason line** (REQ-9).
- **The donor rule** (`kv_cache_find_donor`, ds4_kvstore.c:1668): the carry comes from the
  deepest *manifest* whose key text is a byte prefix of the new text, with model, ctx and
  frame agreeing, **and strictly shallower** (`e->tokens >= rows` is not a donor). Ranges are
  carried up to `base = floor(donor.tokens/4)·4`; the donor's own unaligned tail rows are
  written again. If the carried list does not end at `base`, the carry is dropped and every
  range is written (:1961-1968).
- **That rule is wrong as written, and §13 D-1 names why: a range that ends at its donor's
  frontier must never be carried.** It was written as the donor's frontier range, whose last
  token needed no predictor row, and a deeper checkpoint needs that row. The fix is one
  comparison — carry only ranges with `row_end < donor.tokens` — and the frontier range is
  then always rewritten.
- Admission is checked twice: once before staging (against an estimate, so a 14 GiB temporary
  is never staged for a write that cannot fit), and once against the final size. Both are
  bounded by `--kv-disk-space-mb`. **A store that cannot make room refuses and prints** — the
  operator's cap is a hard bound, not a suggestion.
- The coverage identity (§6) then decides publication. Then the manifest is written and
  renamed last, so a manifest on disk always names files that exist.

## 9. Space and eviction

- `kv_cache_bill` (ds4_kvstore.c:566) gives each manifest `48 + 4 + text + index` plus the
  bytes of **every segment no other manifest names**. A segment with several owners is counted
  once, in `shared`. `kc->bytes_held` is the sum, and that is what `--kv-disk-space-mb` bounds.
- An entry's `file_size` is **the bytes its unlink frees**, which is what `evicted size=`
  reports. For a v2 file that is its whole size.
- The exit order is the **last read** (`kv_evict_rank`, :818; `used_at + hits·0.001`), with
  `--kv-cache-evict-order=write` selecting last written. Nothing consults a clock to decide
  *whether* to evict (C10).
- A manifest's unlink is followed by `kv_manifest_drop_orphans` (:625): every segment it named
  that no surviving manifest names is unlinked. A segment whose unlink fails stays counted and
  prints `kv cache segment kept`.
- **A request never deletes a checkpoint.** Two reasons only: making room, or the startup sweep.

## 10. The startup sweep

`kv_cache_sweep_version` (ds4_kvstore.c:1378), at boot, before serving.

- Pass 1 judges **envelopes**: bad magic, unreadable, version not 2 or 3, `PAYLOAD_ABI` mismatch,
  frame mismatch, or **the retired key kind** (`reason=retired-key-kind`, §21) → deleted.
  **Both envelopes are restorable again (2026-12-15):** version 3 is a manifest (the Qwen4
  compartment layout) and version 2 is one whole payload. The compartment split exists only
  for Qwen4 (`ds4_session_payload_state_bytes` returns 0 for every other family), so the
  server falls back to the whole-payload writer for the others — measured on DeepSeek V4.1
  Flash at 1M: every write was skipped as `no compartment layout (state=0)` and the model
  held no checkpoint at all. The ABI and frame checks still remove a file from the
  pre-compartment store, which is what the 2026-11-29 wipe's version test did in practice.
- Pass 2: every hex-named file with **no envelope** is a segment; it survives only if a
  surviving manifest names it, else `reason=segment-orphan`. This is also crash recovery for a
  segment whose manifest died before publishing.
- **measured:** `kv cache sweep … kept=2 segments=10 orphan_segments=0 … (bad-magic=10 …)` —
  the 10 segment files read as bad-magic in pass 1 and are kept by pass 2. A report that counts
  segments as bad-magic is normal; `removed=` is the number that matters.
- The sweep is the **only** delete-at-boot path and it never runs while serving: a file
  mid-write would read as a bad header.

## 11. Provenance: version, ABI, frame

| Change | Field | Cost |
|---|---|---|
| the payload's byte order or tensor set | `KV_CACHE_PAYLOAD_ABI` (byte 20) | the sweep deletes the store at the next start |
| the envelope or index layout, or which reader runs | `version` (byte 3) | same |
| the rope frame, the model file, the context, the drift-patch shader settings | `frame_id` (bytes 21-23) | same |

- The frame digest is the SHA-1, truncated to 24 bits, over the derived rotary frame (the 32
  inverse frequencies + mscale + native ctx + YaRN flag), `model_id`, routed `quant_bits`,
  `ctx`, the model file's `st_size` and its first 24 GGUF header bytes, **and**
  `ds4_gpu_drift_flags()` — the five env settings and the tensor-API capability that the
  shader is compiled with. One source of those six values, because two copies of that
  arithmetic could disagree and a checkpoint accepted under one rule and read under the other
  is wrong attention with no symptom. **measured:** the boot line prints `drift-patch flags
  packed … 0x23`, and `frame=e9477d` on this build.
- Never hashed: a path, an mtime. Moving a model file must not invalidate a store.
- `--ctx` **is** inside the digest, so changing `--ctx` empties the store at the next start.
- A frame mismatch is a **delete at boot**, not a soft miss. Foreign files do not survive a
  start on this build. There is no `--kv-cache-sweep=none`: the sweep always runs.

## 12. Invariants

Each one is a claim the store makes about its own files, and each has the test that proves it.
An invariant with no running test is listed in §13 as a defect, not as done.

| ID | Invariant | Proof |
|---|---|---|
| I-1 | A published checkpoint covers the payload exactly once: §6's identity holds against the bytes on disk. | the publish-time check (ds4_kvstore.c:2061) **and** the oracle, §15 T-1 — today it fails in the field, D-1 |
| I-2 | A manifest on disk names only files that exist. | the manifest is renamed last; the sweep's pass 2 removes the rest |
| I-3 | A segment leaves the disk only when no **loadable** manifest names it — a manifest whose state is on disk. Two retired heads sharing a range do not keep it alive, because neither can ever read it (amended 2026-12-02 with §20). | `kv_manifest_drop_orphans` + the sweep; fixture `test_kvstore_near_tail` shared-segment case |
| I-4 | The store never exceeds `--kv-disk-space-mb`, counted as bytes actually held with each file once. | `kv_cache_bill` + the two admission checks; fixture |
| I-5 | A request never unlinks a checkpoint. | `strings ./ds4-server \| grep -c "kv cache discarded reason"` → **0** (the loose form reads 1 legitimately: `ds4_kvstore.c:2837`'s corrupt-file report) |
| I-6 | A file this build cannot load is a miss, never a partial load. | every read validates its declared size before reading; the sweep deletes only at boot |
| I-7 | A range's bytes depend on its token range **and on whether that range ended at a frontier**: only the range that ends at the checkpoint's own frontier lacks the predictor row for its last token. | **not true of the carry today** — D-1; the fix is `row_end < donor.tokens`, and T-3 asserts it |
| I-8 | The reader and the writer agree on every byte count, and one function owns that table. | **not true today** — D-1, and the fix's acceptance |
| I-9 | After a load, the manifest's file position is where its trailer begins. | **not true today** — D-3 |
| I-10 | `evicted …` and `stored …` report bytes the reader can tie to a file. | **true since 2026-12-02** — the store line prints `new_bytes=` and `size_total=` (M26.5), the eviction line prints `freed=… (manifest=…, segments=…)` computed after the release (T-18), and the refusal prints the recorded reason instead of a stale errno |
| I-11 | Every write that is skipped prints a reason. | REQ-9, and the M22 fix made coverage the conversation's own |
| I-12 | No file outside the `<40 hex>.kv` pattern is ever deleted. | `ds4_kvstore_sha_hex_name` gates the sweep and the eviction |
| I-13 | **A checkpoint's loadability is decided at a depth, never as a whole-file predicate.** The resume point is the first token position where the request's token sequence and the checkpoint's differ; every image whose span starts at or after that depth is the splice's job. A rejection therefore carries a depth, and the walk continues below it. | **true since M26.3 (D-17.2, 2026-12-01)** — the verify hook returns `rejected_depth` with the path, and the walk excludes the refused file and caps the next search at the depth. T-11 and the F5 field receipts name the depths. **The depth-0 case is still the blind spot: a trailer this build cannot parse answers 0, which ends the walk (D-19.1 was exactly that, and F9 shows a malformed trailer must not be confused with nothing-below-resumable).** |
| I-14 | **Image identity is written and read in one coordinate space.** The field that decides loadability must mean the same thing on both sides of the equality, or it must not be compared at all. | **true since M26.3 (D-17.1, 2026-12-01)** — the derived field left the equality instead of being reconciled: `token_start` is no longer compared, rows and fingerprint are, and the rebase that moved positions in the server's own space no longer decides loadability. T-10 guards it. The stale wording below is kept as the record of what was wrong — the writer stores the session's spans (`kv_vision_section_write`, ds4_server.c:11824, from `ds4_session_active_image_identity`) and the verifier compares them against the request's (`ds4_server.c:11888-11893`), while the live tier *overwrites* the request's positions from the session and checks only rows and fingerprint (`ds4_session_rebase_vision_state`, ds4.c:79053-79065). Two spaces, one equality |
| I-15 | **The conversation id is an index, not the rule.** The resume path never consults it; a wrong or missing id costs a missed retirement, never a wrong load. | §18, and T-14's fail-closed cases |
| I-16 | **Retirement is idempotent and row-safe.** Retiring a manifest never unlinks a range another manifest names, and retiring the same manifest twice frees bytes the first time only. | §18, T-14 |
| I-17 | **The bill is the disk.** A claim stands for bytes this store owns on disk; a claim whose file is gone is a bug, not a margin. | §20 — `bytes_held`, the room check and the eviction order all read that number, so an untrue bill is an untrue eviction policy. T-14 asserts `bytes_held + manifests x KV_CONV_ID_TOTAL == directory bytes` |
| I-18 | **The lineage claim is verified against the parent's own `ids_digest` before a carry uses it** (docs §22): the child's `parent_ids_digest` is the SHA-1 of its first `parent_tokens` token ids and must equal the parent's `ids_digest`, so the claim is checkable against the token list the state segment carries, never against another header. | `lineage_case` in `tests/test_kvstore_near_tail.c` — a donor found by lineage with non-prefix key texts, a touch keeping the fields, and a claim naming nothing refused (the control) |
| I-19 | **A published header re-stamped by touch or trailer rewrite keeps its lineage fields.** `fill_header` memsets, so a re-stamp that forgets them erases the pointer on the first load. | `lineage_case` — write, `ds4_kvstore_touch_file`, re-read, the fields unchanged |

## 13. Defects open today

**Status 2026-11-30, after the install of `72712287af7476e6` and the owner's restart at 17:21:39.**
Each closure names the receipt, so a later session does not re-open a closed defect:

| | Defect | Status | The receipt |
|---|---|---|---|
| D-1 | coverage identity short by 2,816 B on every carried write | **closed** | the fixture goes red when the frontier range is carried again (mutation-checked), and the field now writes `segments=1/4` then `1/5` — a carry with the identity holding, zero `segments cover` refusals |
| D-2 | the state reader refused every v3 state file | **closed** | the cause was the state reader's 8-byte rewind (it rewound to before the predictor prefix, so every body read landed 8 bytes early); the oracle passes both cases, and the field loaded 4.73 GiB of state + rows in 668.6 ms |
| D-3 | a compartment load sought past the manifest's own trailer | **closed** | the trailer-position seek no longer depends on a verify hook being present; the oracle's `trailer roundtrip` assertion passes, and a field load of a manifest with `ext_flags` 0x3 completed |
| D-4 | `stored … size=` means a different thing in each version | **closed 2026-12-02** | the store line prints `new_bytes=` and `size_total=` (M26.5); the eviction line printed a billed total as `size=` before anything was released, and now prints `freed=` as the manifest's own bytes plus the segments no other checkpoint named, computed after the release (T-18) |
| D-5 | the carry had never fired | **closed** | six carried writes observed: `segments=1/4` three times and `segments=1/5` three times, across a server restart, zero refusals |
| D-6 | a trailer-identity rejection ends the candidate walk instead of falling to the next-shorter checkpoint | **open** | 2026-11-30 22:19:54: a request text-matched its own conversation's 317,780-token frontier, the image identity refused it, and the turn rebuilt 321,745 tokens. The prose below carries the mechanism, and why a retry alone fixes nothing. |

The two claims below are kept as written when this page was new, because the diagnosis is the
part a later session needs. Where one is now wrong, the correction is printed beside it.

**D-1 — the coverage identity failed by exactly 2,816 bytes on every compartment write. FIXED IN THE PATCH, not yet installed.**
**measured** 2026-11-30, 11:10-11:31: **27 of 27** stores refused, every one with the same
difference — `segments cover 14712099196 of 14712102012 payload bytes` — across 1.08 GB to
14.7 GB payloads and all four reasons (`cold`, `continued`, `near-tail`, `evict`, `shutdown`).
The store burns the whole write before it refuses: `save=22014.0 ms` on one. Net effect:
**no checkpoint is written at all, and each attempt costs 1.2-23 s of I/O.**
2,816 = one predictor-layer row (2,560 of k+v+ik, plus one 256-byte block key).
The difference is constant in depth, so it lives in a fixed-size region, not in the row
arithmetic.

**The cause is now pinned, from the files on disk (2026-11-30).**
- The two checkpoints that were written successfully both hold 131,072 tokens and **satisfy the
  identity exactly**: parsing `9d9cc588….kv` and `3dc4dc09….kv` gives `state 119,597,152 +
  ranges 4,473,222,400 = 4,592,819,552`, with ranges `[0,32768) [32768,65536) [65536,98304)
  [98304,131072)` at 1,118,306,304 ×3 + 1,118,303,488, each file on disk at its declared size.
  **The last range is short by 2,816 because it is the frontier range**, and for that
  checkpoint that is legal.
- Those two stores reported `segments=4/4`: **they had no donor**, so nothing was inherited.
  Every one of the 27 failures follows a store that had one.
- **The defect: a donor's frontier range is inherited as if it were an interior range.**
  `kv_cache_find_donor` accepts any strictly shallower manifest, `base` is
  `floor(donor.tokens/4)·4`, and the carry takes every donor range with `row_end <= base`
  (ds4_kvstore.c:1934-1940). When the donor's frontier is 4-aligned — the cold file at 14,336
  tokens is, and a ladder step at 131,072 is — its **frontier range ends exactly at `base` and
  is carried**. That file holds no predictor row for its last token, because when it was
  written that token *was* the conversation's last token. In the deeper checkpoint the same
  range is interior and an interior range must hold the predictor row, so the checkpoint is
  short by exactly one predictor row = **2,816 bytes, constant, at any depth** — which is what
  the log shows on every write that has a donor.
- **The rule that fixes it: a range is inheritable only if it ends strictly below its donor's
  frontier.** The frontier range is always rewritten. This costs one range per carry (at most
  1.08 GiB) and it is the only range whose bytes genuinely depend on the frontier.

**Why reading the two functions again could not find this:** the writer and the formula agree
perfectly for every checkpoint written from scratch. The hole arrives through the store's carry
rule, which is in `ds4_kvstore.c` and is about *which file gets reused*, not about byte layout.
§6's rule still stands — one function owns the byte table — and this is its second half: **a
file's bytes are not independent of the position they were written at, when that position was
the frontier.**

**D-2 — the state reader refuses every v3 state file. CLOSED — the reader rewound 8 bytes early.**
**Correction, printed here rather than deleted: the paragraph below says the reader's own walk was
unproven. It was the walk. `qwen4_session_load_state_payload` captured the stream position before
the predictor-prefix read and rewound to it, so every body read landed 8 bytes early and the
n-gram check read `ple_hist` floats as token ids.** The fix is the deletion of the capture and the
rewind, so the body reads continue sequentially like the whole-payload reader. Field and oracle
receipts are in the table above.
**measured** since the compartment build booted at 23:24 on 2026-11-29: 11 load attempts, 11
refused, all `KV checkpoint n-gram history is outside the vocabulary` (one more at 11:11:04
today, costing a 418,395-token rebuild). The check is ds4.c:66013: it reads 8 u32 after
`ple_hist` and rejects any id ≥ `N_VOCAB`.
**The files on disk are correct.** The last 64 bytes of the state segment that refused
(`3a881aa4….kv`, 119,597,152 B) read `ple_prev = 66583 1716 285 198 4876 9933 1528 279`,
`mrope = 0` — all below `N_VOCAB = 248,320` — and the two predictor fields at their computed
offset read `mtp_rows = 131,071, tail = 1`, exactly as the writer writes them. The same holds
for the 14,336-token state file. **So this is not a bad file, and the layout in these files
agrees with the reader.** What is left is unproven: the reader's own walk, or a state file that
no longer exists. **T-1 answers it. It is not answerable from the store directory, and I am not
going to guess at it.**

**D-3 — after a compartment load, the manifest's file position was past its trailer. FIXED IN THE SAME PATCH.**
Read, not yet observed, because no v3 load has ever completed. The writer puts the trailer
immediately after the index: `header | text_bytes | text | index | trailer` and nothing else
(ds4_kvstore.c:2097-2101). The caller seeks correctly to `48 + 4 + text + index`
(:2770-2772). Then `kv_manifest_load_payload` seeks again to
`48 + 4 + text + index + covered` (ds4_kvstore.c:2668-2670), where `covered` is the size of the
**segments** — gigabytes, none of them inside the manifest. `fseeko` past EOF succeeds, so the
following `hooks->load` (:2813) reads the tool map, the session title and the vision identity
at a garbage offset. The comment there says the seek "leaves the file positioned where the
trailer was written"; that is the mistake, and it is exactly the error a spec prevents:
**the payload of a manifest is not in the manifest.**

**D-4 — `stored … size=` meant something different in each version. CLOSED 2026-12-02, in two halves.**
M26.5 fixed the store line: v3 prints `new_bytes=` (what this write added) and `size_total=` (the payload the coverage identity just measured), and v2 keeps `size=` because there it is the file. The eviction line was the other half and the worse one: it printed the manifest's *billed* total as `size=` before releasing anything, so it counted ranges that stayed on disk because a survivor named them, and said nothing about the gigabytes that actually left. It now prints after the release and it adds up — `freed= (manifest=, segments=)` — with `kv_manifest_drop_orphans` returning the bytes it unlinked. Same commit closed D-19.2's message half: the refusal prints the reason the inventory recorded (`segment <sha>.kv is unclaimed: no manifest that reads names it`) instead of a stale errno. **T-18** (`inventory_reason_case`) captures the store's log through its own callback and requires both, through both writer entry points.
v2 prints the whole file size. v3 prints `state + index + envelope + text + trailer`
(ds4_kvstore.c:2146-2149) — not the manifest's size, not the checkpoint's size.
**measured:** `tokens=14336 … size=113.67 MiB` for a checkpoint whose rows alone are ~0.46 GiB.
Fix the word or the number; a log line that means two things is how a session reads its own
evidence wrong.

**D-5 — the carry has never fired in the field. CLOSED 2026-11-30 — it fires, and it is cheap.**
**The receipt, from live traffic:** one conversation's frontiers report `segments=4/4` (its first
frontier, no donor, 10.96 s) then `segments=1/4` three times (1.63 / 2.34 / 2.44 s), and after the
server restart at 17:21:39 three more at `segments=1/5` (1.64 / 1.84 / 1.96 s). Three of four — and
then four of five — ranges were inherited, not rewritten, with zero `segments cover` refusals and
zero discards. The paragraph below is the original finding, kept for its diagnosis of why the
first three samples could not carry.
**measured:** all three compartment stores this build has published report `segments=N/N` —
`tokens=131072 … segments=4/4` at 23:31:37 and again at 23:46:09, 15.4 s and 15.1 s, all four
ranges written both times. The donor rule requires a **strictly shallower** manifest of the
same conversation (`e->tokens >= rows` is rejected, ds4_kvstore.c:1675), and two `continued`
writes at the same ladder step are the same depth. So the dedupe that pays for this whole
format has no receipt. Whether it is a defect or simply unfired in three samples is not known;
§15 T-3 answers it, and the answer decides whether the format earns its keep.

**D-6 — an image-identity rejection stops the search instead of falling to the next-shorter checkpoint.**
**measured** 2026-11-30 22:19:54: a RESPPROTO request (prompt=321,745) matched this conversation's own
317,780-token frontier by text (`ds4_kvstore.c:2750` names `81c993ba…`), the trailer identity refused
it, and the turn began rebuilding 321,745 tokens. The prefill printed 772 t/s, so the rebuild costs
about 420 s; the next request was served at 22:20:33, so it stopped 39 s in, at 18,432 tokens. A
resume at that frontier would have cost 3,965 tokens.

**The walk is the defect, not the file.** `ds4_kvstore_find_text_prefix_bound` (ds4_kvstore.c:2543)
returns one candidate: the deepest entry whose key text hashes to a prefix of the request. The verify
hook's rejection logs and returns 0 and frees the path (ds4_kvstore.c:2750-2759), so the caller cannot
exclude that file and search again. The four-attempt walk (ds4_server.c:15051) runs only when a load
succeeded and the fork guard rejected, and that guard is skipped for files carrying
`DS4_KVSTORE_EXT_VISION_IDENTITY` (ds4_server.c:15096).

**A retry alone would still have rebuilt.** The conversation's three frontiers (316,157 / 317,780 /
321,722) carry **byte-identical identity sections**: each trailer holds the same 432 bytes, SHA-1
`fa9fc2a67c240d04`, ten records from img0 `token_start=104518 rows=620` to img9 `193024/980`. A
checkpoint with no identity bit is refused for a request that carries images
(`ok = want && want->image_count == 0`, ds4_server.c:11981). So every candidate rejects, and a picture
conversation has no fallback depth at any depth.

**Which side of the equality moved is not proven, and two server-side paths produce the signature.**
`ds4_session_rebase_vision_state` (ds4.c:79053-79065) overwrites the request's image positions with the
session's recorded ones and checks only rows and fingerprint, so the positions a checkpoint stores are
the server's layout; the comment at ds4_server.c:12479-12482 says those positions "may retain reasoning
omitted from a client's visible replay". The live continuation also rebuilds the prompt from stored
tokens plus a re-tokenized suffix, so ids differ at a boundary by design (ds4_server.c:15085-15090).
Either path puts the request's third image 124 tokens earlier than the checkpoint's while the masked
text still matches byte for byte: the token divergence at 129,790 sits 124 tokens before img2's
`token_start=129,914`.

**What the log cannot reach, and what to add.** The miss line prints `vision=mismatch` with no image
index and no field (ds4_server.c:14907). The diagnostic must print both span sets — the request's and
the session's, with position, rows, and fingerprint prefix — because the open question is which of two
coordinate spaces the field belongs to, not who changed what. **I-13 and I-14 are the fixes:** a
rejection carries a depth, and identity is written and read in one space.

## 14. What a change costs

| You change | The store | The running box |
|---|---|---|
| anything in §3-§5 byte layout, `PAYLOAD_ABI`, or the frame inputs | deleted at the next start | both conversations rebuild from token 0, ~750 t/s |
| `DS4_KVSTORE_SEGMENT_TOKENS` | new segments are not shareable with old ones; the frame does not change, so old files survive until evicted | nothing immediately |
| `--ctx` | frame changes → the store is deleted at the next start | rebuild |
| a drift-patch env default | frame changes → same | same |

A rollback **inside** one version is free: the store stays warm. A rollback **across** a
version bump costs a rebuild and never a corrupt read.

## 15. The test plan this format needs

The format shipped twice with an acceptance test that had never run. The rule this page
carries forward: **a step whose acceptance test has not run is not a shipped step.**

- **T-1 the oracle, `tests/test_qwen4_prompt_checkpoint.c`.** One real session on the model:
  write the state segment and the row ranges, assert the coverage identity, then load them back
  into a fresh session and assert that the session writes the v2 whole payload **byte for byte**
  again. It needs exclusive Metal access, so it needs the server stopped. **It is the only test
  that reaches D-2, and it is the gate on shipping a compartment build to the box again.**
  **RUN 2026-11-30, both cases PASS:** `Qwen checkpoint PASS prefix=131072 frontier=131104
  append=8192 next=198` and the same at `prefix=16384 frontier=16416`, rc 0 each. It found two
  real defects the moment it ran (D-2's rewind, D-3's trailer position) and three unbuildable
  fixtures behind them — the section of the test that covers compartments had never executed.
- **T-2 the per-layer byte table.** A print of the formula's per-layer size against the
  writer's per-layer bytes for one session. **No longer the probe that names D-1** — the cause
  is the carry rule (§13 D-1), not the byte table — but it stays in the plan as the check that
  keeps I-8 honest after the fix. **Not run; it is the one item of this plan still owed.**
- **T-3 the carry, and it was the red test for D-1.** Two checkpoints of one conversation, the
  second strictly deeper, with the donor's frontier 4-aligned. Assert three things: the donor's
  **frontier range is not carried**, the deeper checkpoint's coverage identity holds, and the
  ranges strictly below the donor's frontier are carried and exist once on disk. **This runs in
  `tests/test_kvstore_near_tail.c`, which mocks the engine — so it needs no GPU and no server
  stop.** Write it first, watch it fail by 2,816, then fix the rule and watch it pass.
  **RUN and green, mutation-checked:** carrying the frontier range (`<` → `<=`) turns the fixture
  red at the second store, which is the exact field signature D-1 printed.
- **T-4 the trailer.** Store a v3 checkpoint with a tool map and a title, load it, and assert
  the trailer sections come back. Was red by D-3. Also a mock-store test: no GPU. **RUN and green
  — it is the assertion the oracle died on (`trailer roundtrip`) before the seek was ungated, and
  it passes on both cases now.**
- **T-5 the missing segment.** Delete one range, load, assert `kv cache segment miss`, a miss
  that keeps every file, and the next candidate found. **RUN and green in the store fixture**
  (step 2's acceptance). **Unfired in the field: zero `segment miss` lines in every window since
  the install**, which is the wanted outcome, not an untested path.
- **The change set this step owed, in order — all six done 2026-11-30:** (1) T-3 red ✓, (2) carry
  only ranges with `row_end < donor.tokens` (ds4_kvstore.c:1934-1940) ✓, (3) the seek that lands
  past the trailer (ds4_kvstore.c:2668-2670) ✓ — landed as *run the seek for any hook set*, so a
  load-only hook set no longer reads the index magic as the trailer, (4) T-4 red then green ✓,
  (5) the oracle T-1 on a stopped server ✓, (6) then and only then the install ✓ (`ef9f0dde…`,
  then `72712287…` with step 4's write rule).
  Steps 1-4 need no GPU: the store's fixture mocks the engine, which is the cheapest gate this
  project has and the one that was skipped twice.
- **T-6 the mock must model the rule the defect lives in.** The fixture ran green on a build that
  refused 27 of 27 writes, because its mock emitted `rate × count` for every range — so a range's
  size depended only on its length, which is the exact assumption the engine breaks. A faithful
  mock now emits one predictor row less for the range that ends at the frontier (`mock_pred_row`,
  deliberately not a multiple of the per-token rate, so nothing can assume "a token is missing").
  **The check to ask of any mock: which rule of the real thing does it not reproduce? If that rule
  is the one under test, the green means nothing.**
- **T-8 the byte table is read before a decoder is written, not re-derived.** On 2026-11-30 I
  decoded a live manifest from a remembered recipe, put the state name after the row records
  instead of at index offset 32, and printed ranges in the hundreds of millions. The file was
  correct; §5.1 states the layout exactly, including `32 | 41 | state segment name` and
  `73 + 57·i | range i name`, and I had not opened it. **This page exists so the byte table is
  read, not reconstructed from a note. The check before writing any parser of these files: quote
  the §3-§5 row that gives each field's offset.**
- **T-9 a captured argv includes `argv[0]`, and feeding it back tests the program name as a flag.**
  The seam check captured the live process's command line with `ps -o command=` and passed it to
  the installed binary; the check reported rc 2 with one `unknown option`, and the unknown option
  was `./ds4-server`. **Drop token 0 before replaying a captured argv, or the gate fails on its
  own capture and the failure looks like a real seam break.**
- **T-7 a regenerated patch is diffed from the previous stage to the combined tree, with no file
  list.** The first regeneration of `0020` after this fix was limited to eight paths and silently
  dropped `ds4_metal.m` and the oracle test — 27/27 applied clean and the link died on
  `_ds4_gpu_drift_flags`. The byte-identity loop did not catch it either, because it iterated the
  same eight paths. Both gates must take their file list **from the diff**, not from a remembered
  list. This is the second time this exact class bit the project.
- **T-10 a position-only difference loads (D-17.1).** Mock store, no GPU and no server stop: write
  a checkpoint whose identity names N images, then load it with **the same fingerprints and row
  counts at different `token_start` values**. Assert the load succeeds. **The mutation that must go
  red is leaving the position comparison in place** (`ds4_server.c:11889`). This is the test that
  turns last night's 321,745-token rebuild into a 3,965-token resume.
- **T-11 a rejection carries a depth and the walk continues (D-17.2).** Mock store: two manifests of
  one conversation, the deeper one carrying an image whose fingerprint differs. Assert three things:
  the deeper file is kept, the shallower one loads, and the line names the depth where the two span
  sets stopped agreeing. **The mutation "return a bool again" must go red on the second assertion.**
- **T-12 a checkpoint with no identity serves a picture request (D-17.3).** Mock store, two cases:
  every image of the request starts at or after the checkpoint's frontier ⇒ load; one image sits
  below it ⇒ miss, and nothing unlinks (I-5). Its field twin is the splice receipt, recorded in
  the private project notes (F6, PASS 2026-12-01 16:40). **RUN 2026-12-01 in
  `test_vision_identity_trailer` and green:** the no-identity hook loads when every image starts
  at or after `hdr.tokens` (the boundary image *at* the frontier loads — "at or after"), refuses
  with the first below-frontier image's position as the depth, and still loads a text request;
  the `<=` mutation (image *at* the frontier refused) goes red on the boundary case. The
  nothing-unlinks half is the loader's contract the verify hook runs under — it decides before
  the payload is read and never touches the path — exercised by the compartment case's
  "a miss never unlinks" assertion.
- **T-13 the level gate prints what the level says.** A table over the five levels: an `ERROR` line
  appears at every threshold, a chunk-progress line only at DEBUG and above, a prompt-content token
  window only at TRACE. **The mutation that must go red is the shape the code is in today: a sink
  that never filters (`ds4.c:2105`).** `docs/LOG_LEVELS.md` owns the mapping.
- **T-14 the field receipt set.** Six asks that need the box and cannot run in a mock: the level
  comparison at each threshold, the span diagnostic firing on a mid-turn escape, a position-only
  divergence loading, the no-identity fallback serving a picture conversation, the splice receipt,
  and the turn-cost re-measure. They are **written for a session that is not served by the box it
  restarts** — `the private project notes` M26 carries the commands, the expected log lines, and where
  each result gets recorded.
- Standing gates after any build change: `kv cache discarded reason` → 0, `kv cache entry kept
  reason` → 1, `disk-fork` → 1, `segments cover` → 1, `kv cache segment miss` → 1, the seam check
  (the launcher's captured argv **minus `argv[0]`** plus `--help` against the installed binary,
  zero `unknown option` — see T-9), byte-identity of a fresh worktree against the tree that ran
  the tests, and `codesign -v` silent. **All paid on `72712287af7476e6` and green.**

## 16. What the format buys, and what abandoning it costs

Priced from the measurements this page cites, so the decision is not made on prose.

- **What it buys, now proven rather than predicted:** a 3,000-token turn writes the state plus the
  new tokens — about 213 MiB — instead of the whole 12.68 GiB checkpoint. The per-turn frontier
  write is affordable, and with it the frontier tracks the conversation's true depth, so a
  handoff pays its own new content instead of the lag behind the frontier. **The ~1.5 s payload
  load did not shrink and was not expected to — measured 668.6 ms at 145,254 tokens, i.e. the
  bandwidth estimate was conservative at this depth.**
- **What it has bought, measured 2026-11-30 after the install and the owner's restart:** the same
  conversation, two restarts 27 minutes apart. At 16:54 it resumed from the only checkpoint that
  build had left it — 14,336 tokens — and rebuilt **99,746 tokens in 119.9 s**. At 17:21 it loaded
  its current frontier, a v3 manifest at **145,254 tokens / 4.73 GiB in 668.6 ms**, and the turn
  re-prefilled **18 tokens in 0.488 s**. End to end the handoff cost **1.16 s**, against the ~2.5 s
  this page predicted and the 4.16 s it replaced. The per-turn write's own price is on the ledger
  too: **1.64-2.0 s of wall time inside the response's critical path, plus one 114 MiB state
  segment per frontier** — measured, and the reason step 4 was gated on a re-measure instead of
  shipped on faith. Window average after the fix: **416 tokens / 1.30 s per turn** (27 turns, the
  one residue rebuild excluded), against the 1,822 / 4.16 baseline.
- **What it bought before that: nothing.** Two builds installed, one of which wrote no checkpoint
  at all and refused every read, and a 9 GiB store no build could use. That half is the reason
  this page is normative.
- **What abandoning it costs:** the v2 whole-payload format works and is still in the binary —
  the reader accepts both, and the only thing that makes the current build reject v2 is the
  sweep's version test. Rolling back to the last build that reused checkpoints restores
  per-checkpoint writes at the old cost: ~9 GiB and ~2.3 s per frontier write, which is why the
  frontier runs on a cadence and the handoff keeps paying 4.16 s.
- **The decision this page asked for is answered: the format was fixed against §6 and §15, and it
  works in the field.** What is not on the list is a third build of the same split without the
  gate that finally caught the first two: **the oracle runs before an install, and the mock models
  the rule under test.**

---

## 17. The identity coordinate space — the decisions

Owner delegation 2026-12-01: *"I need your expertise on this. Read the code, come up with an
architecture/design/etc. and provide me a recommendation."* D-6 is the field report; I-13 and I-14
are the rules; this section is the design that follows from them. Prefill runs 772 t/s on this box,
so a price in tokens divides by 772 for seconds.

**D-17.1 — position leaves the per-image equality; content stays in.** The verify walk compares
`token_start`, row count, and fingerprint (`ds4_server.c:11888-11893`). **Drop `token_start` from
that comparison.** It is a derived value, and the derivation is already proven before the hook runs:
the finder required the checkpoint's key text to be a byte prefix of the request's masked text
(`ds4_kvstore.c:2739-2745`), and the walk keeps requiring equal row counts, so the sum of text plus
image rows before any named image is the same on both sides. Where the position differs while both
those proofs hold, the difference is the server's own bookkeeping — `ds4_session_rebase_vision_state`
(`ds4.c:79053-79065`) overwrites the request's positions with the session's and checks only rows and
fingerprint. Rejecting on it costs a rebuild and protects nothing.
**What stays:** the named-image count check (`ds4_server.c:11886`) and the rule that every image the
file does not name must start at or after the file's frontier (`:11897-11899`). The masked text does
not carry row counts, so a dropped image is caught by the count, not by the prefix.
**Price:** if last night's divergence was a position shift, the turn goes from 321,745 tokens (7 min)
to 3,965 (5 s).

**D-17.2 — a rejection carries a depth, and the walk continues below it.** The verify hook returns a
bool and the load returns 0 with the path freed (`ds4_kvstore.c:2750-2759`), so the four-attempt walk
(`ds4_server.c:15051`) never sees it. Change the hook contract to return a verdict with a depth: the
first position where the request's spans and the file's records stop agreeing, or the file's frontier
when the count is what fails. Feed that into the `frontier_max_tokens` ceiling the fork guard already
uses (`ds4_server.c:15137-15141`). **No new file format, no new field.**

**D-17.3 — a checkpoint with no identity bit serves a picture request when every image sits at or
after its frontier.** Today it never does: `ok = want && want->image_count == 0`
(`ds4_server.c:11981`). That is tighter than the design, which says absent identity means no images
covered (`the private design doc` §5). Zero images covered is loadable **if nothing to cover sits
below the frontier**, which is the same test the identity branch already applies.
**Price:** last night, 321,745 → 307,409 tokens with the 14,336-token cold file, and → 190,673 if a
131,072 head qualifies — 2.8 minutes saved.
**Its dependency:** the request then re-prefills a tail that holds every image, which is the splice
path. The splice's field receipt is in (F6, PASS 2026-12-01 16:40, the private project notes),
so **D-17.3 is built (M26.4, 2026-12-01)**: the no-identity branch applies the identity branch's
frontier test with the depth-carrying refusal, and T-12 guards it.

**D-17.4 — no format change.** The depth is computed at verify time from bytes already on disk.
Bumping `KV_VISION_VERSION` (`ds4_server.c:11737`, required equal at `:11864` and `:11879`) would
make every existing picture checkpoint unreadable while the startup sweep leaves the files in place,
because the sweep judges the envelope version and the frame, not the trailer. That is 238 GiB of
unreadable files and one 7-minute rebuild per picture conversation. **If a future change needs a
trailer field, it lands with the sweep rule that deletes what it breaks, in the same patch.**

**D-17.5 — the diagnostic prints positions, row counts, and a differs flag. Never a fingerprint, not
even a prefix.** The fingerprint is a hash of pixels from the owner's screen, and this log is pasted
into transcripts. Positions plus row counts plus a boolean still separate the two mechanisms: a
rebase shift shows equal rows and equal fingerprints at different positions, a re-encode shows the
opposite. Nothing is lost for the question being asked.

**D-17.6 — space, not speed, is the next problem.** A head costs one 114 MiB state segment, so about
2,100 of them fill the 240 GiB budget, and the store held 238 GiB on 2026-12-01. The lever is the
state segment of a head that a deeper manifest of the same conversation has superseded: its row
ranges are shared and stay (I-3), and its state is the only part that dies with it. That rule needs
to know which heads belong to one conversation, which is the trailer id in
`the private design doc:128`. **Recommendation: derive it from the first 4,096 tokens of the rendered
prompt, and call it what it is — two conversations that share 4,096 tokens share it.** The measured
pair on 2026-11-29 shared 129,790 tokens, so a derived id groups them, and grouping them is correct
for a space rule: they already share every row range up to the split.

**Order of work:** the log levels (`LOG_LEVELS.md`) → the D-17.5 diagnostic at DEBUG → D-17.1 and
D-17.2 → D-17.3 with the splice receipt → the `stored … size=` rename → the derived id and the state
retire rule.

---

## 18. The conversation id and the state-retire rule (M26.7)

**The problem (D-17.6).** Space, not speed. A head costs one 114 MiB state segment; ~2,100 of
them fill the 240 GiB budget, and the store held 238 GiB on 2026-12-01. The lever is the state
segment of a head that a deeper manifest of the same conversation has superseded: its row ranges
are shared and stay (I-3); only its state dies with it. The rule needs to know which heads belong
to one conversation. That is the id below, carried in a trailer section behind a new ext bit —
**never a header field**, so no `KV_CACHE_VERSION` bump and the store is never swept for it.

**The id.** SHA-1 over the first `min(4096, tokens)` prompt token ids, each in its native
4-byte little-endian form, computed once when the checkpoint is stored and written into the
trailer. It is a **fast grouping index, not the rule**: C11's longest-prefix search stays the
resume rule, so a forked conversation still lands on its own longest prefix. Two conversations that
share their first 4,096 tokens share the id (the measured 2026-11-29 pair shared 129,790 tokens).
That is correct for a space rule, and it is safe, because the retire rule below retires a head only
when a deeper same-id manifest *extends* it — which a forked branch does not do.

**The trailer section.** Footer-located and magic-framed, the vision-identity section's shape
(§7) with a fixed 52-byte body, written after the tool map and the vision section. It sits behind
`DS4_KVSTORE_EXT_CONVERSATION_ID (1u << 5)`, the first ext bit above `VISION_IDENTITY
(1u << 4)`. The reader is fail-closed like §7: the header bit set without a readable footer is a
miss for everyone; a well-framed footer is the only thing that establishes the id.

| offset | size | field |
|---|---|---|
| 0 | 4 | section magic `KVCI` |
| 4 | 4 | version u32 (1) |
| 8 | 4 | digest bytes u32 (20) |
| 12 | 4 | reserved u32 (0) |
| 16 | 20 | digest (SHA-1 of the first 4,096 token ids) |
| 36 | 4 | footer magic `KVCS` |
| 40 | 4 | version u32 (1) |
| 44 | 4 | total section bytes u32 (52) |
| 48 | 4 | section magic `KVCI` (echoed) |

Absence of a well-framed footer means no id: a pre-id file, or a write where the digest was not
computed. Such a manifest does not group and the retire rule never touches it, so old files and the
known-good revert stay safe reading new files (the `ext_flags` read at `ds4_kvstore.c:668` keeps
unknown bits and validates none).

**The retire rule.** A manifest `M` is *superseded* when a deeper manifest `M'` in the same id
group **extends** it: `tokens(M') > tokens(M)` and `M`'s key text is a byte prefix of `M'`'s key
text. Retiring frees `M`'s state segment (`e->state_sha`, the only part rewritten every write);
`M`'s manifest and every row range it names stay, reference-counted as today. The test is a
byte-prefix test, **not a depth test**: a forked branch's frontier is not extended by the other
branch's deeper manifest, so it keeps its state and its conversation still lands on its own longest
prefix. Within one conversation the frontiers form a prefix chain, so the rule reduces to "keep the
frontier, retire the older heads" — the ~114 MiB the older heads' states cost.

**Where it runs.** Two sites, both the same primitive (unlink a superseded manifest's state
segment when it is not referenced, then rebill):
1. **Eviction** — the operational lever. When the store cannot fit a write or crosses budget,
   retire the superseded states before evicting a whole manifest, because a state segment is the
   cheapest 114 MiB to free and keeps the frontier's rows on disk.
2. **Startup sweep** — durability. After the version/frame judgment, re-derive the retirement from
   the on-disk id so a restart leaves no superseded state behind even if a crash skipped the
   in-operation retirement.

The store path does **not** run the rule; it writes the id trailer and the donor it inherits from
stays on disk until eviction or the sweep retires it. One retirement primitive, two callers.

**Invariants.**
- **I-15 — the id is an index, not the rule.** The resume path never consults the id; C11's
  longest-prefix search is unchanged. A wrong or missing id costs a missed retirement (space), never
  a wrong load.
- **I-16 — retirement is idempotent and row-safe.** Retiring a manifest never unlinks a row range
  another manifest names, and retiring the same manifest twice frees bytes the first time only.

**Amendment (2026-12-02, §20).** The rule as built freed the state and kept every range the head named, which left 80.88 GiB of unreachable bytes on a store at budget. §20 is the second half: a retired head loses the ranges only it names, the reconcile stops billing claims whose files are gone, and a reclaim pass spends the backlog the first half never touches.

**Test (T-14, mock store, no GPU and no server stop).** Write one conversation's three frontiers
(1024 / 2048 / 3072 tokens, a prefix chain) plus one forked frontier at 2560 tokens in the same id
group. Assert the two shallower same-branch frontiers are retired (state segment gone, row ranges
still present and still named by a survivor), the forked frontier is **not** retired, and the
deepest same-branch frontier keeps its state. Mutate the predicate to pure-depth: the forked
frontier must then be retired, and the test must go red.

**Status 2026-12-01, amended 2026-12-02 by §20.** Built and landed (Part A the id trailer, Part B the retire rule), on the box as `b61732b6` (installed 2026-12-01 20:11:19, pid 52554). T-14 is in `tests/test_kvstore_near_tail.c` and forces the boot re-derive so the byte-prefix predicate -- not the store's donor mark -- is the decision under test; the pure-depth mutation goes red. Two defects were found and fixed while landing Part B: the byte-prefix compare had its operands swapped (it tested deeper-is-prefix-of-shallower, so the derive marked nothing), and the loader resurrected a retired head's state bytes after a rebuild (the manifest header still names the unlinked state) -- `kv_cache_reconcile_states` now checks each state claim against the disk before the bill. The boot sweep is budget-driven: with the store under budget it retires nothing, which is correct; the rule fires on the next store that crosses the budget.

---

## 19. Two envelope defects behind one full rebuild (2026-12-02)

A picture conversation re-prefilled its whole prompt the moment a second session arrived on the box.
The rebuild and the reason nothing shallower served it are two defects, and both sit in the envelope,
not in the identity rule.

**D-19.1 — the identity section was located from the wrong end of the file.** §18 Part A appends the
conversation-id section *after* the vision section, so the vision section's last byte sits
`KV_CONV_ID_TOTAL` (52) in front of the end of the file. `kv_vision_section_verify` reads the footer at
`file_size - (KV_VISION_FOOTER + 52)` — that lookup moved with the id — and then locates the section
header at `file_size - total`, where `total` is the vision section's own size. That second expression
did not move. The `KVIS` magic check failed, the verify returned a rejection with depth 0, and a depth-0
verdict stops the candidate walk (§7, I-13), so no shallower checkpoint was tried at all.

Field receipt, 2026-12-01 22:29:19: request `prompt=390956` with ten images; candidate
`5c099843c400…` (388,054 tokens, state present, 12 ranges, ext bit 5 set) printed
`kv cache identity miss … resume_below=0`, then `chat ctx=0..390956:390956`, prompt done 532.9 s.
Read off the file: footer `KVVS`, version 1, `total=432`; `file_size - 432` = offset 1430523 holds
`41 7b 99 0b`; `file_size - 52 - 432` = offset 1430471 holds `KVIS`, version 1, count 10.

Fix: the section start is `file_size - (has_conv_id ? KV_CONV_ID_TOTAL : 0) - total`, the same
expression the footer lookup uses. A file without the id bit is unaffected. **T-15**
(`test_vision_identity_trailer`) writes the vision section, appends the id section, and requires the
verify to load with `has_conv_id = true`; the mutation that turns it red is dropping the 52 from the
section start. The gate that shipped Part A passed because every case in it wrote the vision section as
the file's last bytes and passed `false` — the combination the field produces was never exercised.

**D-19.2 — a trailer rewrite downgraded a manifest to the version-2 envelope.**
`kv_cache_rewrite_trailer` re-stamps the header through `ds4_kvstore_fill_header`, which writes
`h[3] = KV_CACHE_VERSION` (2), and restored the frame byte but not the version byte.
`ds4_kvstore_touch_file` carries that line and states the reason; the trailer path is the second writer
of the same header and was missed. A manifest at version 2 still passes `ds4_kvstore_read_entry_file`
— the reader accepts both envelopes — but parses the `4KVM` index only for version 3, so the entry is
inventoried with no state name and no ranges while its size proof stays true. Every segment it names is
then unnamed in the inventory, `kv_cache_refresh_checked` reports each one `kv cache segment unclaimed`,
the inventory is declared unreadable, and **every** store write is refused for the life of the process —
the sweep that would remove the file runs at startup only.

Field receipt: `87e57d6970d3…` (131,072 tokens, version byte 2 on disk, re-stamped 2026-12-01 22:32:06)
is the only manifest of 369 whose version byte is not 3, and it is the file whose state `47ff91ba…`
(119,597,152 B, present on disk and named inside that manifest) the warnings name. From 22:38:12 on
1201 to 09:03 on 1202 the box printed 190 `segment unclaimed` warnings and 190 refusals; on 1202 the
store wrote **0** checkpoints and refused 97. The refusal line prints `strerror(errno)` — "Inappropriate
ioctl for device" — which is a stale errno from an unrelated call, not the reason; the reason is the
`segment unclaimed` line printed directly above it. **Closed the same day by T-18:** the refusal now prints the reason the inventory recorded (`segment <sha>.kv is unclaimed: no manifest that reads names it`), set at the failure point and cleared at the start of every attempt, at both writer sites. The word `unclaimed` appears in both lines now, so an operator who greps one finds the other.

Fix: `h[3] = (uint8_t)hdr.version;` in the rewrite, as the touch path already does. **T-16**
(`trailer_rewrite_case`) publishes a manifest, rewrites its trailer, and requires the version byte, the
index, and a clean `kv_cache_refresh_checked` afterwards; the mutation that turns it red is deleting the
restore.

**What recovery costs.** A restart heals the store: the startup sweep removes the version-2 manifest
(`reason=version`) and then removes the segments it named, which are unclaimed once it is gone — 114 MiB
of state plus the manifest. Nothing else is touched: 143 manifests legitimately name a state that
retirement unlinked, `kv_cache_reconcile_states` keeps those bytes out of the bill, and the audit of the
directory on 2026-12-02 08:20 found 998 files, 369 manifests, 629 segments, and no unclaimed segment
other than the one the poisoned manifest hid.

**The shape to watch for.** Both defects are silent at the gate and loud in the field for the same
reason: an envelope byte that every writer copies from `fill_header` and every reader interprets
differently. Any new writer of a published header takes the version byte with it, and any new section
appended to the trailer moves *both* end-relative lookups of every section before it.

---

## 20. The retire rule's second half, and the bill that carried bytes the disk did not hold (2026-12-02)

§18 freed a superseded head's **state** and kept every row range it named,
reference-counted. That was right about the shared ranges and wrong about the rest: a
head with no state can never load, so a range that **no other manifest names** behind it
is not a fallback, it is unreachable bytes.

**Measured on the live store, 2026-12-02 09:50** (351 manifests, 629 segments, read with
the reader's own index rules): **169 manifests had no state and still named 80.88 GiB of
ranges nothing else named** — 34 % of a store pinned at its 240 GiB budget, which in the
same window evicted 368 whole checkpoints on 1201 and 49 on 1202. Retirement itself had
freed 18.90 GiB of states. The waste was larger than the win.

**The rule, as amended.**
- **At retirement** (`kv_manifest_retire_state`): unlink the state, then unlink every
  range the retiring head names that no other manifest names. A range another manifest
  names stays (I-16 unchanged). A range whose unlink fails for a reason other than
  `ENOENT` keeps both its file and its claim.
- **`ENOENT` drops the claim.** The index can name a range the carry rewrite replaced —
  the donor's frontier range is rewritten under a new name and the old file goes — and
  until now a retired head billed bytes the disk did not hold.
- **Across every rebuild** (`kv_cache_reconcile_states`): the manifest header on disk
  still lists what was unlinked and the loader trusts it, so the reconcile drops range
  claims for a manifest that has **no** state. A manifest that still has its state is
  left alone on purpose: there a missing range is a hard load miss, and shortening the
  coverage list would turn a miss into a resume with a hole in the rows. That is the
  same trust that produced the state-side fix, and the same answer.
- **The backlog** (`kv_cache_free_unreachable`, run at the top of every evict pass after
  the boot re-derive): heads the rule retired *before* this change have no state, so
  retirement returns early for them and their exclusive ranges would never be freed.
  The pass unlinks the ranges named only by a stateless manifest, which is why the
  80.88 GiB comes back on the first write that needs room rather than never.

**New invariant.** **I-17 — the bill is the disk.** A claim stands for bytes this store
owns on disk; a claim whose file is gone is a bug, not a margin. The store's whole
budget logic (`bytes_held`, the room check, the eviction order) reads that number, so an
untrue bill is an untrue eviction policy.

**Test (T-14, extended).** Four checkpoints (1024 / 2048 / 3072 / a 2560 fork), the
budget set to owe exactly the two shallower states, and the boot re-derive forced. The
case snapshots which ranges the inventory names once and which more than once **before**
the evict, then asserts after it: the exclusive ranges are gone from disk, every shared
range is present, the retired entries keep only the shared ones, and
`bytes_held + 4 × KV_CONV_ID_TOTAL == directory bytes` — the equality is exact, and the
only thing the bill does not carry is a manifest's 52-byte id trailer (`kv_cache_bill`
sizes a manifest at header + text + index). Then the case simulates the upgraded store:
it unlinks the deepest head's state behind the inventory's back, rebuilds, and requires
the reclaim pass to free that head's exclusive ranges and leave every shared one.
**Three mutations, three reds:** no range unlink at retirement → the exclusive-range
assertion; no range reconcile → the bill equality; reclaim pass disabled → the
freed-bytes assertion.

**What the box owes this change.** A restart and one frontier write that needs room. The
observable is `kv cache ranges reclaimed ranges=N freed=X MiB` and a `du` of the store
that falls by roughly the exclusive bytes of the heads it retires.

---

## 21. One kind of checkpoint — the key is the text the client replays (2026-12-14)

Owner ruling 2026-12-14, answering "did you just tell me we have two types of snapshots? … my
design called for incremental checkpoints. did we add the incremental checkpoints code without
removing the old type of snapshots?" — and then, on scope: **"i meant retire the old-type
checkpoints … decommission/remove the old kind from the system."** One kind is written, one kind
is restored, and the other kind is deleted at boot. This section is the table the spec never
carried; its absence is why both the owner and the session were surprised by an 8.5 GiB ladder
sitting in the store.

### The kinds, the key surface, and who can find them

| kind | byte 6 | key text is | written by | findable by |
|---|---|---|---|---|
| **client-replay** — the only kind | bit 1 or bit 2 set | the rendering the client will send back on its next request: the request's own prompt text (`responses-prompt`), the remembered visible transcript (`responses-visible`), that transcript with the reasoning summary (`responses-visible-reasoning`), or the thinking tier's transcript (`thinking-visible`) | the per-turn frontier `kv_cache_maybe_store_prompt_tail` (ds4_server.c:12364); `kv_cache_store_current` (ds4_server.c:12518) at evict/shutdown when a visible transcript is remembered | the disk search, always |
| **token-text** — retired | neither bit | the server's own decode of the tokens it holds (`ds4_kvstore_render_tokens_text`) | was: the aligned `continued` ladder, the `cold` first-prompt save, and the evict/shutdown fallback when no visible transcript was remembered | only a request whose rendering is byte-identical to that decode |

The search is a byte-prefix match between the request's key text and each stored key text
(`ds4_kvstore_find_text_prefix_bound`, ds4_kvstore.c:3091). Until now it **never asked which kind
it was hitting**, which is the property that made two kinds affordable — and the property that hid
what they cost.

### What the retired kind cost, measured on the box

- **Written dear.** `2026-12-13 21:53:25 kv cache stored tokens=262144 reason=continued key=token-text
  segments=8/8 save=19590.1 ms` — 19.6 s and 8,532 MiB of rows for one rung of a ladder the fork
  search could not use.
- **Deleted first.** `22:00:54 kv cache state retired tokens=262144 … ranges=8/0` — eight ranges
  freed, none kept (§18's retire rule, and note the field is freed/**kept**, not freed/total).
- **Unreachable when it was needed.** The head that forked at 18:29 has 197 same-key ancestors and
  **0 loadable**; the only loadable head in its lineage is a `token-text` file at a depth the walk
  was not allowed to use. That turn rebuilt 317,988 tokens in 677.8 s.
- **The whole census, 2026-12-14 (`~/.ds4/scratch/store-kind-cost.py`, read-only):** 2,731
  manifests in the 512k store — 2,665 client-replay (2,592 `near-tail`, 37 `shutdown`, 36 `evict`)
  and **66 token-text** (22 `continued`, 19 `shutdown`, 18 `cold`, 7 `evict`). Those 66 hold **84
  row ranges and 66 state segments nothing else names: 13.54 GiB** of a 240 GiB store, while the
  102 ranges they share with a frontier (106.23 GiB) stay claimed either way.

### Where the rule is enforced

| half | what it does | site |
|---|---|---|
| write | a caller that supplies no key text is asking for the retired kind: refused, with a line that names the kind and this section. Both writers are gated, so the ladder, the `cold` save and the evict/shutdown fallback all stop at once. | `ds4_kvstore.c:2324` (`…_store_live_prefix_segments`, the one the server calls), `:2707` (`…_store_live_prefix_text`) |
| read | a checkpoint of the retired kind is not a candidate, even when its text is the longest byte prefix of the prompt. The file is passed over, never destroyed (C11). | `ds4_kvstore.c:3128` |
| removal | the startup sweep judges the key kind the way it judges a header this build can never load: the manifest goes, and pass 2 reaps the segments nothing surviving names (§10, `reason=retired-key-kind`). | `ds4_kvstore.c:1441` |

The launcher says it too: `CONTINUED=0` in `start-qwen38-512k.sh`, and the qwen4 profile already
ran 0 with the cost arithmetic written out (`sum(k*N × KV)` — 1.5 TiB of writes from one cold 1M
rebuild at the upstream default interval).

### What this gives up, and what replaces it

Mid-prefill recovery. The ladder and the `cold` save were the only checkpoints written **inside** a
turn, so an interrupt at 350k of a 400k prefill now resumes from the last stored frontier instead of
from an aligned rung. That is accepted: the rung that would have served the resend is the kind the
search no longer offers, so keeping it would buy a checkpoint nobody can ask for. The replacement is
**rungs on the client-replay key**, priced in the project's design doc (a 32,768-token ladder on the
same surface lands the 18:29 fork at 190 s instead of 678 s for +9.98 GiB) — not a revival of this kind.

### Migration

The first boot of a store that holds the retired kind removes it through §10 and prints the count in
the sweep summary (`retired-key-kind=66` on this box's 512k store). No flag, no report-only escape —
the same shape as every other format migration here, where the wipe is the migration. The 106 GiB of
ranges the retired heads shared with a frontier is untouched, because a surviving manifest names them.

### Tests

`tests/test_kvstore_near_tail.c`, four reds from four mutations:

- the write refusal on the segmented writer, beside the successful call that proves the store would
  otherwise have taken it (`kv_file_count` unchanged) — mutation: drop the guard → red;
- the refusal line on the text writer, captured from the store's log callback — mutation: drop that
  guard → red;
- the search pass-over in `fork_walk_case`: the deepest manifest's two key bits cleared, and the
  search returns the shallower client-replay head — mutation: drop the filter → red;
- the sweep removal in `compartment_case`: the retired manifest and the segments only it named go,
  every segment the survivor names stays, and the summary carries `retired-key-kind=1` — mutation:
  drop the clause → red.

`ds4_server.c`'s checkpoint stubs now stamp the visible bit, because a stub without it models the
retired kind and the search would pass it over. `test-qwen-tool-disk-key` stays at its documented
red (`read_published`, :232) and prints no refusal line, so this change did not move it.

### §21.2 The ladder comes back — on the key a restore can reach (2026-12-14, same ruling)

The ruling continued: **"Don't waste time converting checkpoint files. Just if we can implement the
functionality in the new key"** and **"It should be parameterized what the ladder size is. I think
64k is probably a good default, but the old default was 128k?"** So the mid-prefill checkpoint
survives as a mechanism and only the key changes. The old 512k launcher default was **131,072**
(128 × 1024); the upstream code default is **10,000** (`ds4_kvstore.c:42`), which is too small to be
usable; the profile default is now **65,536** (64 × 1024 = two ranges, so every rung lands on a
range boundary). The knob is unchanged: `CONTINUED=<tokens>` → `--kv-cache-continued-interval-tokens`.

**Writing a rung on this key needs one thing the engine does not have: a token-to-byte-offset map.**
The store resumes tokenizing at the key's byte length, so a key naming more bytes than the rows
cover is not a miss — it is a short payload accepted as a long one. The rule in
`kv_cache_store_rung` (`ds4_server.c`) is therefore: render the rung's tokens, and take the
request's text **only where it is byte-identical to that render**; otherwise write nothing and print
`reason=rung-key-not-a-render-prefix`. Vision requests never get a rung (the marker nonce makes a
mid-prefill render a non-prefix of the next request); the frontier still covers them.

**The target rule changed, and this is why the ladder was near-dead.** The old rule required
`live_tokens % step == 0`, and a prefill reports its position only at chunk boundaries. A run that
resumed from a checkpoint at 219,836 tokens with an 8,192-token chunk produces positions all
congruent to 23,228 modulo 65,536 — so it never wrote a rung, for any prompt, ever. Measured on the
live log: **7 ladder writes across a day of deep prefills.** The rule is now "the deepest boundary
already passed, if it is deeper than the last one written" (`ds4_kvstore_continued_store_target`),
which is the same rung one chunk later and always arrives.

**A rung is cheap on this key and was dear on the old one — and the reason is the donor.** A row
range's file name is the SHA-1 of the bytes it holds (`kv_segment_write`, `ds4_kvstore.c:2200-2211`),
so ranges are content-shared across everything. But the store only *skips writing* the ranges below
its frontier when it finds a **donor**, and a donor's key text must be a byte prefix of the new
checkpoint's (`kv_cache_find_donor`, `:2163-2179`; the write loop starts at `carry`, `:2557`). The
retired decode key was never a prefix of a replaying client's rendering, so every old ladder write
paid for its whole payload: **`segments=8/8`, 8,532 MiB, 19,590.1 ms** for one rung at 262,144
tokens. A rung on the client-replay key finds the frontier chain as its donor and pays its state
segment (~115 MiB, named from the manifest sha, `:2234-2236`) plus any range past the donor.

**A rung is protected from retirement, not from eviction.** The retire rule marks a shallower head
superseded when a deeper head of the same conversation extends it, and that is exactly what ate the
ladder from the shallow end — 197 same-key ancestors with **0 loadable**, and a 677.8 s rebuild when
a fork needed one (design §10.6). Both halves of the rule now skip a head whose reason is
`continued`: the boot re-derive (`kv_cache_derive_superseded`) and the store's donor marking. When
the store needs room, the ordinary exit order still takes rungs — protection means "not unlinked
while a deeper head exists", never "immortal". The standing price is one state segment per rung:
about 8 rungs and ~920 MiB for a full 512k conversation, measured at +4.40 GiB across the chain in
the design's pricing, which lands the 2026-12-13 fork at ~264 s instead of 678 s.

**Tests.** `rung_protection_case` in `tests/test_kvstore_near_tail.c`: a rung, a frontier that
extends it, and a deeper head that extends the frontier — the rung is never marked superseded
(through the store marking *and* through a fresh boot's re-derive) while the frontier, written under
an ordinary reason, is. Two mutations, two reds. The target rule is covered in `ds4_test --server`
(`test_kv_cache_continued_uses_aligned_frontiers`) with the 219,836-token resume case; reverting the
rule turns two assertions red.

---

## 22. The lineage pointer and the boundary rows — the delta tail (2026-12-16, v4)

**What it is for.** A per-turn checkpoint at 122,530 tokens used to write 56,994 rows
(1.8 GiB) because the donor search demanded a byte-prefix text match and fell back to
the last ladder rung (§12.2 of the private design).  The lineage pointer names the
checkpoint this one extends directly, and row-carriage keeps the inherited ranges
contiguous, so a turn writes only its new rows.

### 22.1 The lineage fields (header bytes 48-147, §3)

- `ids_digest` (kind 1) = SHA-1 over the checkpoint's own token-id list, native 4-byte
  little-endian form — the same form the conversation id uses.
- `parent_sha` + `parent_tokens` + `parent_ids_digest` (`layout_flags` bit 0): the parent
  manifest's sha, its depth, and the SHA-1 over this checkpoint's first `parent_tokens`
  ids.  The claim is verified by comparing `parent_ids_digest` with the parent's own
  `ids_digest` from the inventory — no file read, no text compare.  The two-renderer
trailing mismatch cannot break a digest over ids.
- `parent_tokens` is written whenever a donor was used (the carry cursor), whether or
  not the lineage claim held; the lineage bit and the digests only when it did.
- **Who declares it.** The slot records the manifest sha and depth of the checkpoint it
  last loaded from disk or last wrote; the next store declares them as `parent_sha` /
  `parent_tokens`.  A fork or a new conversation fails the digest and falls back to the
  byte-prefix search — no stale claim is trusted.

### 22.2 The donor

1. The claim verified (the parent entry in the inventory, same model/ctx/frame, tokens ==
   `parent_tokens`, kind 1, `ids_digest == parent_ids_digest`) → that entry is the donor.
2. Otherwise the byte-prefix text search (`kv_cache_find_donor`) as before.

### 22.3 Row-carriage and the boundary rows

- **A donor whose frontier depth is 4-aligned**: inherit its frontier range too (all
  ranges carry) and carry the predictor row for its last token in this checkpoint's own
  state segment.  The tail starts exactly at the donor's edge — block-aligned, no gap,
  no overlap — and the turn writes only its new rows.
- **A donor whose frontier is not 4-aligned**: the tail cannot start on its edge (a range
  start must be on the 4-token block), so the frontier range is rewritten as before and
  only the complete ranges carry.
- **The boundary list accumulates.** Any inherited range that ended at a writer's own
  frontier is short by one predictor row (2,560 bytes k+v+ik, plus the 256-byte block
  key when the boundary is aligned — 2,816).  A chain of aligned frontiers carries one
  row per inherited short range, so the state segment's boundary section is a list, not
  one row: `count u32`, then per entry `boundary_rows u32` + the row.  The store builds
  the list by comparing each carried range's stored bytes with the plain count for its
  span (`bytes + boundary_row_bytes(end) == plain`).
- The reader restores each boundary row into the predictor layer at `boundary_rows-1`,
  and the row loader accepts an inherited range ending at a boundary with its predictor
  layer clipped at `boundary_rows-1` instead of `mtp_rows`.
- **The payload ABI goes 2 → 3** (the state layout changed) and `DS4_SESSION_PAYLOAD_VERSION`
  2 → 3; the envelope version goes 3 → 4 (§3).  The startup sweep removes the old files
  on the first boot (a cache, ruled worthless).

### 22.4 Tests

- `lineage_case` (`tests/test_kvstore_near_tail.c`): a donor found by lineage where
  neither key text is a prefix of the other; the ids digests equal; a touch keeps the
  fields; a claim naming nothing is refused and every range is rewritten (the control).
- `compartment_case`: the aligned chain inherits the donor's frontier range and writes
  one new range per step (`save_rows_calls` 4 → 5 → 6); the coverage identity holds with
  the framing; the shallow head's frontier range stays on disk (named by the two that
  remain).
- `retire_rule_case`: an unaligned head keeps an exclusive frontier range, which leaves
  with its state; an aligned head keeps none.

---

## 23. The ds41 compartment layout — delta checkpoints for DeepSeek V4.1 Flash (designed 2026-12-16, owner's pushback)

**The pushback.** "I'm going to push back a bit on the design change thing. the original
design/intent for the new kv checkpoint file format was to support delta/incremental
files." Right — the compartment format (manifest + state + row ranges + lineage pointer
+ boundary rows) IS the delta format, and V4.1 was writing whole-payload v2 files because
`ds4_session_payload_state_bytes` / `ds4_session_payload_row_bytes` return 0 for every
family but Qwen4 (`ds4.c`). Each V4.1 frontier is the whole conversation (~6.4 KiB per
token — ~5 GiB at 768k). This section is the ds41 layout that makes the same delta tail
apply to V4.1.

### 23.1 The ds41 payload today (`ds41_save_payload`, ds4.c)

Header 13 u32 (tag `0x413431`, h[11] = `DS4_N_VOCAB` = 128,320), token list `4·pos`,
logits `4·N_VOCAB` = 513,280, then the state spans (`ds41_state_spans`):

| Span | Size | Grows? |
|---|---|---|
| `window[0..39]` | `min(pos,128) · 512 · 4` = up to 262,144 each (10.5 MB total) | no (bounded at 128) |
| `compressed[0..2]` | `floor(pos/2) · 512 · 4` = 2,048 per entry | yes — one entry per **2 tokens** |
| `compressed[3]` | `pos · 512 · 4` = 2,048 per entry | yes — one entry per token |
| `index_cache[0..2]` | `floor(pos/2) · 128 · 4` = 512 per entry | yes |
| `index_cache[3]` | `pos · 128 · 4` = 512 per entry | yes |
| `previous_kv[i]`, `previous_score[i]` (i<3, pos odd) | 512 · 4 each → 12,288 total | only when pos is odd |

The growing part is `compressed` + `index_cache` = **6,400 bytes per token** (owners 0..2:
3 × 2,560 / 2 tokens = 3,840; owner 3: 2,560). Measured: the 8,811-token payload is
67,437,024 B, the 768k frontiers in the store are ~5 GiB.

### 23.2 The split

- **State segment**: header + token list + logits + `window` spans + `previous` pairs.
  `ds41_payload_state_bytes(pos)` = 52 + 4·pos + 4·N_VOCAB + 40·min(pos,128)·2,048 +
  (pos odd ? 12,288 : 0) — ~14 MB at 768k (bounded apart from the token list).
- **Row range [start, end)** (`start` even, `end ≤ pos`, `end` odd only at the checkpoint's
  own frontier): for owners 0..2 the compressed and index entries
  `[start/2, floor(end/2))`; for owner 3 the entries `[start, end)`.
  `ds41_payload_row_bytes(start, end)` = (floor(end/2) − start/2) · 7,680 + (end − start) ·
  2,560 — 6,400 per token; a full 32,768-token range is ~209.7 MB.
- **Alignment**: a range's start must be **even** — the 2-token compressed pair boundary
  (the ds41 analogue of Qwen4's 4-token block). The end may be odd only at the frontier.

### 23.3 The frontier range and the donor

- **No boundary row for ds41.** The entries are indexed by absolute token position and do
  not change with the checkpoint's depth, so a range written at its own frontier is
  complete at any deeper checkpoint (Qwen4's predictor row is what made its frontier range
  short). The boundary section stays count 0 for ds41.
- **The donor's frontier range is inherited only when its depth is even.** An odd
  frontier splits the 2-token pair (pos-1, pos): the frontier range holds owners 0..2's
  entries up to floor(pos/2)-1 and owner 3's entry pos-1, and the next range would have
  to start at pos-1 (even) to hold the pair — a one-token overlap. So an odd donor rewrites
  its frontier range (the tail starts at its start, even), the same rule as Qwen4's
  unaligned boundary.
- **The lineage pointer and the donor search are family-agnostic** — the fields (§22) and
  the token-id digests do not depend on the family; the store's carry is the same code.
- **The coverage identity** is §6 without the boundary framing: `state_seg + Σ ranges ==
  payload`.

### 23.4 The dispatch

- `kv_cache_store_live_prefix_text` sends **Qwen4 and ds41** to
  `ds4_kvstore_store_live_prefix_segments`; every other family keeps the whole-payload
  writer.
- `ds4_session_payload_state_bytes`, `ds4_session_payload_row_bytes`,
  `ds4_session_save_state_payload`, `ds4_session_save_rows_payload`,
  `ds4_session_load_state_payload`, `ds4_session_load_rows_payload` each gain a ds41
  branch (`ds4_session_is_ds41(s)`), the way the qwen4 branches already exist.
- The ds41 payload header's version word is `DS4_SESSION_PAYLOAD_VERSION` (3) — the
  compartment loader validates it like the qwen4 one; the envelope stays v4, ABI 3.
- **Built 2026-12-18 (session 53).** The dispatch, the four ds41 branches and `ds4_session_payload_row_align` are in the contract; the store's carry rule and segment-size check read the alignment from the layout (4 Qwen3.8, 2 ds41). The payload ABI stays 3 and the envelope stays v4 — the existing V4.1 files are version-2 whole payloads and stay readable, so nothing is swept. Gates and the build record: `docs/BUILD_PATCHES.md` §Verification record 2026-12-18.
- **The gate is the field proof** (the engine's ds41 branches need a loaded ds41 graph;
  no model-free fixture builds one): on the V4.1 child a `reason=near-tail` store with
  `segments=a/b` where `a` is the new ranges only (one range per turn when the donor's
  frontier is even) and `size_total` is the whole checkpoint; a restart loads it
  (`kv cache hit text … load=`). The store's own coverage identity checks the byte
  arithmetic on the first real store: a wrong state or range count refuses the write
  rather than publishing a checkpoint.

---

## 🔗 Related

- `docs/LOG_LEVELS.md` — the level design the diagnostic in §17 depends on
- `docs/BUILD_PATCHES.md` — how the binary is built, and the standing gates
- `docs/KV_PROFILE_ISOLATION.md` — why one directory per profile, and what the frame id changed
- `docs/RESPONSES_CACHE_MISS.md` — the request-side path that finds these files
- Private store: `the private design doc` §5.1 (the decision record), `the private project notes` M25 (status)