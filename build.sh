#!/bin/bash
# build.sh — reproducible local build:
#   1. resolve the upstream commit to build from (default: CONTRACT_REF below, no
#      network; REF=<branch> fetches that branch from antirez/ds4 over HTTPS)
#   2. apply the contract patch (one generated file, the whole local contract)
#      in a throwaway worktree
#   3. build ./ds4-server, install it, ad-hoc re-sign it
#
# Nothing here touches the working tree or any branch. The build is
# deterministic for a given (upstream commit + patch set): re-run it any time.
#
# RUNBOOK: docs/BUILD_PATCHES.md — the safety behaviors, how to update a
# patch, what to do when upstream moves or absorbs a PR, and how to swap the
# live server. Read it before changing patches/ or this script.
#
# ---------------------------------------------------------------------------
# THE CONTRACT ON THIS PIN (f231d4e) — one file, generated
#
#   patches/0021-contract-on-f231d4e.patch   18,462 lines, 18 files
#
# It is the whole local contract as ONE diff against the pin, and it is never
# hand-edited. Regenerate it from the contract branch:
#
#   git diff "$(git rev-parse f231d4e)" <the code commit> \
#       > patches/0021-contract-on-f231d4e.patch        # no file list (T-7)
#
# The code commit holds code only: launch scripts, docs, this script and the
# patch directory are tracked artifacts and must stay out of the diff, or the
# replay writes them into a tree that already has them.
#
# Why one patch instead of 27: upstream moved 48 commits onto this pin and the
# 27-file stack had to be re-verified against it. Replaying 27 files onto a moved
# base tests whether patch TEXT fits; merging tests whether our change COEXISTS
# with upstream's, and that is the question that decides a pin move. The merge
# (all 27 replayed onto b3f5018, committed as one state, upstream merged in with
# the real base) produced one conflicted file in two hunks. Carrying 27 files
# forward would mean carrying 27 seams that nothing re-tests, and the owner's
# standing ruling is to combine: "20 patches to maintain on an inference engine
# is already an insane number" (2026-11-26).
#
# What each concern was, and the measurement that justified it, stays below as
# section A and B, and the files themselves are in patches/archive/b3f5018/.
# That is where REQ-2's per-concern history lives on this pin; the live apply
# list is one entry.
#
# ---------------------------------------------------------------------------
# THE CONTRACT (applied in this exact order) — HISTORY ON PIN b3f5018
#
# [Retained 2026-12-11. build.sh no longer applies these 27; they are the record
#  of what the single patch above contains, file by file and reason by reason.
#  The .patch files are in patches/archive/b3f5018/, and patches/0021 is the
#  diff of the same state against 68112aa.]
#
# A. Upstream PRs we build on, not yet merged upstream (patches/upstream/).
#    These are other people's diffs, stored verbatim so the build needs no
#    network beyond the main fetch. Pinned heads (2026-10-16):
#
#   upstream/pr1175.patch        PR #1175 @ 4e8706d — validate the parent
#                                history before the live tool-ID shortcut.
#   upstream/pr1169.patch        PR #1169 @ 395a3ed — preserve sampled tool-call
#                                spans/IDs across checkpoint restore; align
#                                committed EOS, continuation tails, visible keys.
#   upstream/pr1206-integrated.patch
#                                PR #1206 @ a08bce5 — preserve the Qwen Responses
#                                live frontier when the client replays an emitted
#                                final-answer reasoning summary (also covers
#                                clients that omit it). STORED INTEGRATED: the
#                                raw PR conflicts with #1175 in two places and
#                                leaves one call site short an argument; this
#                                file carries those three resolutions folded in,
#                                so the build never sees conflict markers.
#                                Supersedes our old patch 0005 (see archive/).
#   upstream/pr1200.patch        PR #1200 @ d18057e — save eligible completed
#                                text-only Qwen Responses prompts as a
#                                `near-tail` checkpoint before generation.
#   upstream/pr1212.patch        PR #1212 @ a05decc — fix the Qwen Chat tool-turn
#                                disk checkpoint key for reasoning-echo
#                                histories (fixes #1211): the turn used to
#                                persist a reasoning-free alias, so the next
#                                return could not match the checkpoint. Same
#                                class as our 2026-10-16 20:12:17 and 20:35:32
#                                misses.
#   upstream/pr1216.patch        PR #1216 @ 402c80b — pick the LONGEST text-
#                                prefix disk checkpoint in one pass instead of
#                                the first one that beats the current best, and
#                                stop re-hashing the prompt per candidate.
#                                Measured need: 2026-10-16 20:35:32, where the
#                                miss path knew the divergence sat at token
#                                40297 and still loaded the 29580 checkpoint
#                                (40,610 tokens re-prefilled).
#   upstream/pr1221.patch        PR #1221 @ 2b720e8 — let the memory-text tier
#                                survive images (fixes #1214: the request's
#                                DS4_IMAGE_<nonce> marker vs the checkpoint's
#                                expanded vision run made that tier dead).
#   upstream/pr1197.patch        PR #1197 @ cea545e — accept WebP images on
#                                macOS through ImageIO. Pasted/clipboard images
#                                arrive as WebP and the server answered a
#                                generic 400. Vision input fix, no new
#                                dependency, Apple-only path.
#
#    Upstream tracker for A: issue #1201. Merge order there is
#    1175 -> 1169 -> 1206 -> 1200, with "#1206 must merge after #1169".
#    1212 and 1216 join that workstream from outside the tracker; 1197 is
#    independent (image decode) and goes last.
#
#    Rejected from the same survey, with the reason (2026-10-16):
#      #1170  checkpoint selection + eviction, 25 KB. Overlaps #1216 on the
#             lookup we needed, conflicts with our 0002 disk guard (2 regions
#             measured), and interacts with #1200. Revisit if #1216 proves
#             insufficient.
#      #1168  speculative-drafting backoff, 70 KB, 2 conflict regions. MTP is
#             live here (--mtp); we hold --mtp-timing data to judge it on
#             first.
#      #1205  the GLM-5.3 only variant of our option C. Not applicable to Qwen.
#      #1153  new --image-prefix-snapshot flag for issue #1007. Conflicts with
#             0002; our 0004 already fixes the truncated-vision-block cause.
#
# B. Our own fixes (patches/):
#
#   0001-responses-accept-nonterminal-status.patch
#       Responses replay: accept non-terminal item status, drop unknown
#       item types (the "400 API" fix). No upstream PR.
#   0002-responses-heal-forked-checkpoint.patch
#       Responses fork-heal in the miss path (offered upstream as antirez/ds4#1194,
#       CLOSED UNMERGED 2026-12-11 — the branch is retired and the concern stays ours):
#       skip the forked evict-store, reject a forked disk load, heal-sync the
#       canonical prompt. Kept as the safety net while #1169/#1175/#1170 aim
#       to prevent the forks in the first place.
#   0003-responses-cache-miss-probe.patch
#       Diagnostic (env-gated, DS4_CACHE_MISS_DEBUG=1): on a live KV cache
#       miss, dump the first-diff index plus a +/-32-token window (ids +
#       base64 text). No behavior change without the env var.
#   0004-responses-vision-block-continuation.patch
#       Copy the full vision block into the live KV continuation suffix, not
#       just the pads (tests/test_responses_image_read_repro.py).
#   0006-vision-embedding-cache-fingerprint-key.patch
#       Key the vision embedding cache on the pixel fingerprint (SHA-256 of
#       the decoded width/height/RGB, the same identity the KV tier matches)
#       instead of exact client bytes, so a client re-encoding the same
#       pixels turn to turn still hits. 0005 is archived (superseded by
#       #1206), so this patch takes the next free number.
#   0007-responses-fork-guard-visible-keys.patch
#       Narrow the 0002 fork guard to visible-keyed checkpoints, on both the
#       load side and the store side. A token-text payload is byte-verified
#       against the incoming prompt by the loader (ds4_kvstore.c
#       try_load_text), so the token-id compare there is not evidence of a
#       fork: the loader rebuilds the prompt from the stored token history
#       plus the tokenized suffix, so ids differ at every earlier splice
#       boundary while the bytes are the same history. The compare therefore
#       discarded long spliced checkpoints and accepted short freshly
#       tokenized ones — inverted. On a single-slot server every client
#       switch took that path, so the heal never converged. Store side: the
#       departing checkpoint is persisted when its key is token-text, and
#       skipped only when a visible key would hide the fork. Measured need
#       (2026-10-29, this box, two pi clients, one resident session):
#       19:10:15 discarded a 294912-token payload (loaded=294912
#       common=243669) and re-prefilled 307066 tokens in 436.664 s, against
#       4.459 s for the same class of switch at 19:19:23. Multi-client
#       serving itself is --batched-session N (docs/SERVER.md:58, and the
#       reuse-aware router job_slot_score); this patch keeps the disk tier
#       usable on the way there and for N+1 clients.
#   0008-kv-discard-reason-per-decision-site.patch
#       kv_cache_discard_failed_disk_entry -> kv_cache_discard_disk_entry with
#       a reason argument, so the three decision sites stop sharing one label.
#       "forked-payload" is a deliberate policy discard of a checkpoint that is
#       valid for its own owner; "cold-prefix-sync-failed" / "prompt-sync-
#       failed" are engine errors; "cancelled-during-*" is a client that
#       stopped reading. Measured confusion: 2026-10-29 19:19:22 printed
#       reason=prefill-failed for a cancelled 140796-token prefill whose only
#       effect was deleting the payload it had loaded — read as corruption.
#       Diagnostic only: same unlink, same session invalidation.
#   0009-kv-tail-pool-sizes-with-resident-sessions.patch
#       Size the near-tail (supplementary) pool by resident sessions instead
#       of by server: cap 16 GiB -> 16 GiB x sessions, entry limit 2 -> 2 x
#       sessions, driven by a new ds4_kvstore.resident_sessions set from
#       slot_count after kv_cache_open. 0 is read as 1, so a single-session
#       box is byte-for-byte the old policy and tests/test_kvstore_near_tail
#       still passes unchanged. Measured need: a 393k checkpoint is ~12.3 GiB
#       (KV_PROFILE_ISOLATION.md §5), so the old 16 GiB ceiling could never
#       hold two clients' frontiers at any --kv-disk-space-mb — 240 GiB still
#       yields min(30, 16) = 16 GiB. Deviation from "local patches touch
#       ds4_server.c only": the sizing lives in ds4_kvstore.c, so the knob
#       must live there too (4 files, 38 insertions). Extends
#       tests/test_kvstore_near_tail with the policy cases (sessions unset =
#       16 GiB at a 240 GiB budget, 2 sessions = 30 GiB, 3 and 8 sessions =
#       30 GiB because the eighth-of-budget share binds), so the new branch is
#       proven rather than asserted in prose.
#   0010-kvstore-test-stub-payload-bytes.patch
#       A6's model-free test (tests/test_qwen_tool_disk_key.c) does not link once
#       A4 is in the tree: A4 made ds4_kvstore.c call ds4_session_payload_bytes,
#       which lives in ds4.c, and that target links only the store plus rax.
#       A4 ships the same stub in its own test; A6 needs one too. Diagnostic value
#       is nil and the near-tail branch is not what that fixture exercises, so the
#       value only has to be plausible. Found 2026-10-31: verification step 3 ran
#       only ds4_test --server, so this target had never been run in our contract.
#       NOTE: with the stub it links and then fails 8 rows, because A2 (PR #1169)
#       and A6 (PR #1212) changed the same key-and-suffix rule from opposite sides
#       and upstream never ran them together. That red is documented in
#       docs/BUILD_PATCHES.md and is NOT this patch's concern.
#   0011-responses-cancel-remember-visible.patch
#       An interrupted Responses turn cleared every live handle, so the next
#       request (the escape-and-continue message) reused nothing: routing
#       evicted a resident checkpoint and the whole prompt re-prefilled
#       (observed 2026-10-31 19:48: 201,688 tokens, 229 s, for a conversation
#       31 tokens from its frontier). The visible tier also cannot fire after
#       an abort even without the clear: the handle sits at the last
#       completed-turn boundary and the tier demands live_tokens == live_pos.
#       On the cancel branches, remember the visible surface at the CURRENT
#       frontier via the same turn-end builder (strict equality then holds;
#       no KV rewind is needed - rewind is GLM-only), and log the cancel -
#       those branches were silent, which is why the Oct-17 and Oct-31
#       disconnect lines were "missing". A client that replays bytes the
#       server never streamed, or drops the aborted turn, misses exactly as
#       before: a safe miss, never a wrong reuse. Tests: probe case 8 +
#       test_responses_cancel_release_live.
#   0012-kv-fork-next-shorter-candidate.patch
#       A forked visible-keyed disk payload ended the disk tier and the turn
#       re-prefilled from token zero. The 0007 discard stays (protective),
#       but the turn now retries the lookup: the refresh inside the lookup
#       rescans the store directory, so the discarded file is never offered
#       again and the next-shorter text-prefix candidate gets its own
#       lockstep check. A pre-fork ladder checkpoint is token-exact by
#       construction and loads; recovery costs prompt-minus-frontier instead
#       of the whole prompt (observed shape: 172k rejected above 65k ladder
#       files; full 229 s prefill becomes ~154 s). Bounded at 4 attempts.
#       Live-smoke-verified (model-free unit coverage is the refresh-rescan
#       behavior the loop depends on; precedent: 0007 shipped the same way).
#   0013-responses-cancel-remember-partial-visible.patch
#       Scope fix for 0011: the escape path does not reach the branches 0011
#       instruments. generate_job_inner has SEVEN request_live_state_clear()
#       sites under job_cancelled, and an interrupted decode returns at the
#       first one after the decode loop ("cancelled during generation after
#       N tokens"), which 0011 left as a silent clear - so 0011's log line can
#       never appear for an escape, and the 2026-11-01 23:14/23:18 recoveries
#       came from the disk and memory-token tiers, not from 0011. That branch
#       also cannot reuse 0011's helper: the completed-turn builder closes the
#       surface with the model's end-of-turn marker, and a cancelled turn never
#       commits that token (the decode path skips it under cancel), so the
#       handle would claim one token more than the live KV holds - wrong reuse,
#       not the safe miss the tier contract demands. This patch remembers a
#       PARTIAL surface instead: prompt text + reasoning-so-far, or prompt text
#       + content-so-far, with no marker appended, so the next request
#       re-tokenizes the boundary and end-of-turn tokens onto the live KV. Only
#       a single-surface partial qualifies (a partial with both needs the
#       boundary marker between them; a partial that reached a tool call needs
#       the call markup), and everything else keeps the pre-fix clear. The
#       parser is asked without the closed-thinking requirement, because the
#       cancelled turn is unclosed by definition. Test:
#       test_responses_cancel_release_live_partial (mutation-checked: breaking
#       the surface-length assertion turns the suite red).
#   0014-kv-keep-payload-on-cancelled-prefill.patch
#       A cancelled prefill unlinked the disk payload it had just loaded. The
#       sync fails because the client went away, not because the checkpoint is
#       corrupt - but the failure path discarded the file either way, with a
#       distinct reason label as the only difference. Observed 2026-11-01 10:16
#       (owner's escape): 65,536-token hit from file 66b52486…, prefill
#       cancelled, same file unlinked, next request could only resume at 30,985
#       and re-prefilled 112,866 tokens (~5 min). Each interrupt made the cache
#       permanently worse. Now: keep the payload, keep the session and schedule
#       bookkeeping exactly as before (the live session is mid-sync, so it is
#       still invalidated), and log "kv cache entry kept reason=cancelled-*".
#       The forked-payload discard (0007/0012) is untouched - that payload IS
#       wrong for the prompt and must go.
#   0016-kv-vision-identity-in-checkpoint-trailer.patch
#       The disk KV tier was closed to multimodal by nine !multimodal guards,
#       because a payload carries image-conditioned KV rows that the token text
#       cannot name. Cost, measured 2026-11-14 15:06 (owner's escape in the
#       vision profile): live=242,039, prompt=240,227, common=240,217 - 99.996 %
#       of the prompt was already computed and the resume re-prefilled all of it
#       (51.2 % in 92.7 s, so ~181 s) for a 10-token suffix. Now the checkpoint
#       trailer names the images its own range covers - ordered token_start,
#       row count and pixel fingerprint, taken from the session that produced
#       the rows - and the loader verifies that list before the payload is read
#       into a session. A mismatch is a miss, never an unlink. No header format
#       bump: the section is appended after the tool map and framed from EOF, so
#       a pre-existing checkpoint keeps its bytes, its tool map keeps its
#       position, and "no identity" simply means "covers no image". A frontier
#       inside an image span is not stored at all. Stage 1 opens the ladder
#       (continued) store, the store-before-evict and the load; the near-tail,
#       prompt-tail and cold sites stay closed. Tests:
#       test_vision_identity_trailer (mutation-checked four ways: a verify that
#       always passes, a prepare that accepts a straddling frontier, a verify
#       that ignores token_start, and a promised-but-missing identity treated as
#       a miss instead of a reject each turn the suite red).
#   0017-kv-vision-load-requires-full-image-coverage.patch
#       Narrows 0016 after the owner's field run 2026-11-14 19:28. A multimodal
#       request loaded a checkpoint whose frontier covered only some of its
#       images: `kv cache hit text tokens=32768` then `chat ctx=32768..292451`
#       for a 307,893-token prompt. The disk tier rebuilds the tail by
#       tokenizing the text after the cached prefix, and image markers in that
#       tail tokenize to a few tokens instead of the thousand placeholder rows
#       the prompt holds, so the engine refused the sync ("image span does not
#       cover image placeholder tokens"), the client got a 500, and the payload
#       was discarded as prompt-sync-failed. Now a vision checkpoint loads only
#       when its frontier covers EVERY image the request names - exactly the
#       condition under which the rebuilt tail holds no image markers. Serving a
#       request that APPENDS an image needs the live tier's marker-splice helper
#       in this path (stage 2); until then that shape is a miss, a slow turn and
#       not a broken one. The same hook closes a pre-existing hole:
#       `canonicalize_tool_checkpoint` reached the disk load with no image
#       identity, so before 0016 a multimodal tool turn could load a text
#       checkpoint and hit the same corruption. Test: `test_vision_identity_
#       trailer` gains the uncovered-image case (mutation-checked: deleting the
#       coverage rule turns the suite red).
#   0018-kv-reclose-vision-disk-tier-until-key-and-tail-are-vision-aware.patch
#       Re-closes the sites 0016 opened, because the mechanism behind them
#       cannot work with a text key. The disk key is a decode of the stored
#       token ids (`ds4_kvstore_render_tokens_text` -> per-token
#       `ds4_token_text`), and an image placeholder token decodes to its own
#       text, not to the client's marker with its request-local nonce. So no
#       checkpoint spanning an image can ever byte-match a later request: the
#       ladder writes files, and the lookup can only ever reach the ones that
#       end before the first image -- which 0017 then rejects on coverage.
#       Measured 2026-11-14 19:55-19:56: the turn stored a 9.5 GiB frontier, the
#       resume 4 s later found only the 32,768-token file, took `identity miss`,
#       and rebuilt all 307,893 tokens -- 20+ GiB written per turn, the store at
#       233 of 240 GiB evicting the text profile's usable checkpoints, and the
#       prefill rate down from 884 t/s to 527 t/s. Net effect of 0016+0017 on
#       this workload: no win, real cost. KEPT: the trailer identity format, the
#       pre-payload `verify` hook, the engine accessors, and the
#       `canonicalize_tool_checkpoint` identity pass -- that last one closes a
#       hole that predates 0016 and stays closed. Reopening needs a
#       marker-normalized key (the `visible_prompt_key` masking is the existing
#       precedent) AND the tail splice, in one patch, with an end-to-end test
#       that asserts the rebuilt prompt's token count equals the request's.
#
# ARCHIVE: patches/archive/0005-…superseded-by-pr-1206.patch — our FIX-1. The
# visible-suffix gate change is replaced by #1206's two-key design, which also
# covers clients that omit the reasoning. Kept for the record; not applied.
# ---------------------------------------------------------------------------
#
# Upstream branch is `main` (origin/HEAD), not `master`.
#
# Fetch note (this machine): SSH to github.com times out and a global
# url.insteadOf rewrite forces SSH for HTTPS too, so a plain
# `git fetch origin` hangs. The fetch below bypasses the global config
# and goes anonymous over HTTPS; antirez/ds4 is public, so no credential
# is needed. If you run on a machine where `git fetch origin main` works
# normally, the bypass is harmless (it just also works).
#
# Usage:
#   ./build.sh                 # build ./ds4-server from CONTRACT_REF + patches
#   REF=<sha> ./build.sh       # build from a different upstream commit
#   REF=main ./build.sh        # build current upstream main (expects re-verification)
#
# If a patch no longer applies, the build STOPS with the patch named and a
# `git apply` error — resolve it deliberately (docs/BUILD_PATCHES.md) rather
# than letting a half-applied tree build. apply() falls back to a 3-way merge
# and then refuses to continue if any conflict marker survived anywhere in the
# tree. On this pin the single contract patch applies clean against the pin by
# construction — it was generated from it — so a refusal means the pin moved or
# the working tree carries uncommitted code.

set -euo pipefail
cd "$(dirname "$0")"

# CONTRACT_REF is the upstream commit the whole patch set in patches/ is verified
# against, and it is the default so a plain ./build.sh always builds a tree the
# contract is known to apply to. Upstream moves without asking: on 2026-11-01
# `main` was `b4e3faf` and `pr1175` stopped applying (`ds4_server.c:9937`), so an
# unpinned build failed for a reason that was not a defect in this repo. Pinning
# makes the failure disappear and puts the decision where it belongs.
#
# Move this line only as part of a re-verification, never to chase a feature:
# forward-apply every patch on the new commit, build both model-free targets,
# then swap the pin in the same commit (docs/BUILD_PATCHES.md §C.3).
#
# f231d4e (2026-12-17) is the current pin: 40 commits past 893c405 — the V4.1
# Metal SSD expert-dispatch improvements (a804790, a6de644, f231d4e) and the
# V4.1 vision/steering/TP work before Mistral 5 — taken by MERGE (60de9a8).
# Upstream touched 45 files; ds4.c, ds4_metal.m, Makefile and ds4_help.c are in
# the 18 paths the contract carries, and merge-tree reported a clean tree.
# Coverage was proved on lines: our added lines at the old base against our
# added lines at the new base — 14,531 out, 14,531 in, 0 lost. The previous
# pin's patch is kept in patches/archive/893c405/. Upstream main past f231d4e
# carries Mistral 5, which conflicts with ds4_server.c and the vision-live-state
# test; the pin stops before it.
#
# 893c405 (2026-12-15) is the previous pin: 37 commits past 9954874 — the V4.1
# SSD-prefill and ROCm improvements the owner asked for — taken by MERGE. Upstream
# touched 10 files between the pins, two of them in the 18 paths the contract carries
# (ds4.c, ds4_metal.m); merge-tree reported a clean tree and the merge agrees.
# Coverage was proved on lines: our added lines at the old base against our added lines
# at the new base — 13,655 out, 13,655 in, 0 lost. The previous pin's patch is kept in
# patches/archive/9954874/.
#
# 9954874 (2026-12-14) is the previous pin: "Download DeepSeek V4.1 Flash 1214 for Q2
# and MXFP4", one commit past 68112aa, taken by MERGE (64f2ab4). It touches
# docs/MODELS.md, download_model.sh and tests/test_model_download.py — none of them in
# the 18 paths the contract carries, and we have never edited those three, so the merge
# was clean and the patch is byte-identical in size across the move (16,599 lines both
# sides). The reason to take it the same day: it is the commit that names the December
# 1214 weights, and the 340.6 GiB Q2 file the owner downloaded is named exactly as that
# commit expects.
#
# 68112aa (2026-12-09) is the previous pin. The re-verification of 2026-12-11 was
# done by MERGE and not by replay: the 27 patches were replayed onto b3f5018, that
# one state was committed, and upstream was merged into it with the real base.
# One file conflicted, in two hunks. The result is this single patch, and the 27
# are history in patches/archive/b3f5018/. Replay measures whether patch text fits;
# a merge answers whether our change coexists with upstream's, and that is the
# question a pin move has to answer (docs/BUILD_PATCHES.md §The 68112aa landing).
CONTRACT_REF="f231d4e"
REF="${REF:-${CONTRACT_REF}}"
UPSTREAM="https://github.com/antirez/ds4.git"

# --- 1. Resolve the upstream commit to build from ---
# REF is either an exact commit (the default, CONTRACT_REF) or a branch name to
# fetch. A raw SHA cannot be fetched by name — the remote refuses sha1-in-want
# for a commit that is not a ref tip — so a pinned commit is resolved from this
# object store instead of fetched. Without this branch the documented
# `REF=<sha> ./build.sh` died with "couldn't find remote ref <sha>" (observed
# 2026-11-01), which is the failure that makes a re-verified contract
# unbuildable once upstream has moved.
CONTRACT_SHA=$(git rev-parse --verify "${CONTRACT_REF}^{commit}" 2>/dev/null || echo "unknown")
note_off_contract() {
    if [ "${FRESH}" != "${CONTRACT_SHA}" ]; then
        echo "NOTE: building ${FRESH}, which is NOT the contract commit ${CONTRACT_SHA}." >&2
        echo "      The patch set is verified on the contract commit only. A patch failure" >&2
        echo "      here is expected until someone re-verifies here and moves CONTRACT_REF." >&2
    fi
}
if printf '%s' "${REF}" | grep -Eq '^[0-9a-fA-F]{7,40}$'; then
    echo "upstream ${REF} is a pinned commit; resolving locally, no fetch ..."
    FRESH=$(git rev-parse --verify "${REF}^{commit}" 2>/dev/null) || {
        echo "not in this object store: ${REF}" >&2
        echo "if it is a real commit, it is an ancestor of upstream main, and a branch" >&2
        echo "fetch brings it: GIT_CONFIG_GLOBAL=/dev/null git -c credential.helper= \\" >&2
        echo "                     fetch ${UPSTREAM} main" >&2
        echo "and retry (this box cannot reach origin over SSH; see §Fetch in the runbook)." >&2
        exit 1
    }
    echo "upstream ${REF} = ${FRESH} (pinned commit, no fetch)"
    note_off_contract
else
    echo "fetching upstream ${REF} ..."
    GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null \
        git -c credential.helper= fetch --quiet "${UPSTREAM}" "${REF}" \
        && FRESH=$(git rev-parse FETCH_HEAD)
    echo "upstream ${REF} = ${FRESH}"
    note_off_contract
fi

# --- 2. Throwaway worktree at that upstream commit, patches applied ---
WT=$(mktemp -d /tmp/ds4-build-XXXXXX)
trap 'git worktree remove --force "${WT}" 2>/dev/null || rm -rf "${WT}"; git worktree prune 2>/dev/null' EXIT
git worktree add --detach "${WT}" "${FRESH}" >/dev/null

# Each patch is committed before the next one is applied: the 3-way fallback
# needs an index that matches HEAD, and the per-step commit is also what makes
# "which patch broke the tree" answerable when one stops the build.
apply() {
    local p="$1"
    local abs; abs=$(cd "$(dirname "$0")" && pwd)/${p}
    : > /tmp/ds4-build-apply.err
    if git -C "${WT}" apply "${abs}" 2>>/tmp/ds4-build-apply.err; then
        echo "applied (clean):  ${p}"
    elif git -C "${WT}" apply -3 "${abs}" 2>>/tmp/ds4-build-apply.err; then
        echo "applied (3-way):  ${p}"
    else
        echo "" >&2
        echo "PATCH DOES NOT APPLY on upstream ${FRESH}: ${p}" >&2
        if [ "${FRESH}" = "${CONTRACT_SHA}" ]; then
            echo "(this IS the contract commit, so the patch set itself changed since it" >&2
            echo " was verified — see docs/BUILD_PATCHES.md §Rebasing a patch)" >&2
        else
            echo "(upstream or the cluster moved; see docs/BUILD_PATCHES.md §Rebasing a patch," >&2
            echo " or build the verified contract commit with no REF at all)" >&2
        fi >&2
        sed -n '1,40p' /tmp/ds4-build-apply.err >&2
        exit 1
    fi
    # A 3-way merge can succeed while leaving conflict markers behind.
    # Never compile that: it fails with a confusing syntax error instead.
    if git -C "${WT}" grep -l -e '^<<<<<<< ' -e '^>>>>>>> ' -- . > /tmp/ds4-build-conflicts.txt 2>/dev/null; then
        echo "" >&2
        echo "CONFLICT MARKERS LEFT BY ${p} — refusing to build:" >&2
        sed -n '1,20p' /tmp/ds4-build-conflicts.txt >&2
        exit 1
    fi
    git -C "${WT}" add -A
    git -C "${WT}" -c user.email=build@local -c user.name=build \
        commit -q -m "build.sh apply ${p}" >/dev/null
}

# One patch carries the whole contract on this pin. It is generated, never edited:
#   git diff <CONTRACT_REF> <the code commit> > patches/0021-contract-on-f231d4e.patch
# from the contract branch, with no file list (T-7 in docs/KV_CHECKPOINT_FORMAT.md:
# a diff narrowed by pathspec silently drops whatever the next change adds). The
# previous 27 patches live in patches/archive/b3f5018/ and are NOT applied here;
# they were the same contract on the previous pin.
echo "applying the contract patch ..."
apply patches/0021-contract-on-f231d4e.patch

# --- 3. Build in the worktree ---
# CC must be /usr/bin/clang: the default `cc` on this box is a nix LLVM shim
# that fails on ds4_metal.m.
echo "building ds4-server ..."
make -C "${WT}" -j"$(sysctl -n hw.ncpu)" CC=/usr/bin/clang ds4-server

# --- 3b. Snapshot the binary we are about to replace ---
# The server that serves this agent is built by this script, and the old binary is
# unrecoverable once it is overwritten: it is not in git, and macOS gives no way to
# read another process's image (measured 2026-11-29: lldb attach to the running
# server fails with "could not pause execution", and `--pid` is not a flag). Owner
# requirement 2026-11-29: if a new executable does not work, the previous one must be
# back online so the agent keeps working. So every install keeps the previous binary,
# and docs/BUILD_PATCHES.md §Swapping the live server names the rollback.
BIN_DIR="${HOME}/.ds4/bin"
mkdir -p "${BIN_DIR}"
if [ -f ./ds4-server ]; then
    STAMP=$(date '+%Y-%m-%d-%H%M')
    cp ./ds4-server "${BIN_DIR}/ds4-server.${STAMP}"
    ln -sf "ds4-server.${STAMP}" "${BIN_DIR}/ds4-server.previous"
    echo "previous binary kept: ${BIN_DIR}/ds4-server.${STAMP}"
    shasum -a 256 "${BIN_DIR}/ds4-server.${STAMP}" | sed 's| .*/|  |'
fi

# --- 4. Install the binary over ./ds4-server (run scripts exec ./ds4-server) ---
# Staging + rename, not `cp` onto the path: a router child for DeepSeek V4.1 runs the
# repo build directly (its row has no PROFILE= pointer), and `cp` truncates the
# running executable's inode in place -- on macOS that kills a healthy server on a
# page fault mid-build (the build-router.sh lesson, 2026-12-11). The rename swaps the
# directory entry; the running child keeps its own inode and the next spawn uses the
# new binary.
cp "${WT}/ds4-server" ./ds4-server.staging
chmod +x ./ds4-server.staging
# Ad-hoc re-sign after the copy: an unsigned/copy-modified binary is SIGKILLed
# at startup by macOS code signing ("Invalid Page" inside dyld). See
# docs/BUILD_PATCHES.md §Swapping the live server.
codesign --force -s - ./ds4-server.staging
mv -f ./ds4-server.staging ./ds4-server
# The counts are counted, not written down: a hardcoded pair went stale twice
# (it read "8 upstream PR patches + 11 local patches" while the sequence was 21).
# On this pin there is one patch, so the line names it and its size instead.
N_PATCH=$(grep -c '^apply patches/' "$0" || true)
N_LINES=$(wc -l < patches/0021-contract-on-f231d4e.patch | tr -d ' ')
echo "done: ./ds4-server built from upstream ${FRESH} + ${N_PATCH} contract patch (${N_LINES} lines)"
echo "run:  ./start-qwen38-512k.sh  |  ./start-qwen38-1m.sh  |  ./start-qwen4-35b-1m.sh"
echo "      lifecycle: ./ds4srv [JOB=<profile>] status|start|stop|restart|logs|install|doctor"
echo "      (runbook: docs/BUILD_PATCHES.md, profile layout: docs/KV_PROFILE_ISOLATION.md)"
