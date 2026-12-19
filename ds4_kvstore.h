#ifndef DS4_KVSTORE_H
#define DS4_KVSTORE_H

#include "ds4.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define DS4_KVSTORE_FIXED_HEADER 1024u
/* Compartment checkpoints (M25 step 2).  A version-4 envelope is a *manifest*: the
 * same 1 KiB header and the same key text, followed by a segment index instead of
 * a payload.  payload_bytes carries the index length, so the existing size proof in
 * ds4_kvstore_read_entry_file stays true.  An older server reads version 4 as an
 * unsupported version and treats the file as a miss, never as a corrupt read.
 * Version 3 was the 48-byte manifest; version 2 the 48-byte whole payload.
 * docs/KV_CHECKPOINT_FORMAT.md §3 and §22. */
#define DS4_KVSTORE_VERSION_MANIFEST 4u
/* Header bytes 48-49 carry the header's own size; the reader asserts it equals
 * this constant, so a build/layout mismatch is a miss at the first byte. */
#define DS4_KVSTORE_HEADER_BYTES 1024u
/* layout_flags (bytes 50-51): bit 0 = the lineage fields are present.  Rest
 * required zero on read. */
#define DS4_KVSTORE_LAYOUT_LINEAGE (1u << 0)
#define DS4_KVSTORE_IDS_DIGEST_NONE 0u
#define DS4_KVSTORE_IDS_DIGEST_SHA1_IDS 1u
#define DS4_KVSTORE_MAX_ROW_SEGMENTS 4096u
#define DS4_KVSTORE_SEGMENT_NAME 41u
/* The decided range size (design 5.1): 32,768 tokens is about 1.08 GiB at this
 * model's 34,128 bytes per token, a multiple of the 8,192-token prefill chunk so
 * a segment completes on a chunk boundary, and 13 segments cover a 400k
 * conversation. */
#define DS4_KVSTORE_SEGMENT_TOKENS 32768u
#define DS4_KVSTORE_DEFAULT_MB 4096

#define DS4_KVSTORE_EXT_TOOL_MAP          (1u << 0)
#define DS4_KVSTORE_EXT_RESPONSES_VISIBLE (1u << 1)
#define DS4_KVSTORE_EXT_THINKING_VISIBLE  (1u << 2)
#define DS4_KVSTORE_EXT_SESSION_TITLE     (1u << 3)
/* The trailer carries the image identity (positions, row counts, pixel
 * fingerprints) of the images the payload's KV rows were conditioned on.  A
 * multimodal request may restore a checkpoint only when that identity matches
 * its own spans, and a checkpoint without the bit covers no image at all. */
#define DS4_KVSTORE_EXT_VISION_IDENTITY   (1u << 4)
/* The trailer carries the conversation id: the SHA-1 of the first 4,096 of
 * this prompt's token ids, a grouping index for the state-retire rule
 * (docs/KV_CHECKPOINT_FORMAT.md §18).  It is an index, not the rule: the
 * resume path never consults it, so a missing or wrong id costs a missed
 * retirement, never a wrong load. */
#define DS4_KVSTORE_EXT_CONVERSATION_ID   (1u << 5)

/* The conversation-id section's fixed size: a 16-byte header, a 20-byte
 * digest, and the 16-byte footer.  It is written last -- after the tool map
 * and the vision section -- so its footer owns the file's last 16 bytes and
 * the vision footer sits this many bytes in front of the end when the bit
 * is set. */
#define KV_CONV_ID_TOTAL 52u

typedef enum {
    DS4_KVSTORE_REASON_UNKNOWN   = 0,
    DS4_KVSTORE_REASON_COLD      = 1,
    DS4_KVSTORE_REASON_CONTINUED = 2,
    DS4_KVSTORE_REASON_EVICT     = 3,
    DS4_KVSTORE_REASON_SHUTDOWN  = 4,
    DS4_KVSTORE_REASON_AGENT_SYSTEM  = 5,
    DS4_KVSTORE_REASON_AGENT_SESSION = 6,
    DS4_KVSTORE_REASON_NEAR_TAIL = 7, /* Supplementary completed prompt frontier. */
} ds4_kvstore_reason;

typedef enum {
    DS4_KVSTORE_LOG_DEFAULT,
    DS4_KVSTORE_LOG_KVCACHE,
    DS4_KVSTORE_LOG_WARNING,
} ds4_kvstore_log_type;

/* One row segment named by a manifest: the half-open token range it holds and the
 * bytes it weighs.  The range is stored, not inferred from the size, because the
 * predictor block holds no row for the last token, so the frontier segment is
 * short by exactly that row and no arithmetic on bytes answers the question. */
typedef struct {
    char name[DS4_KVSTORE_SEGMENT_NAME];
    uint32_t row_start;
    uint32_t row_end;
    uint64_t bytes;
} ds4_kvstore_segment;

typedef struct {
    /* The file name is the rendered byte prefix, not the token sequence. The
     * payload still carries the exact tokens and graph state; the hash only
     * answers "does this checkpoint represent the bytes at the front of the
     * incoming prompt?" */
    char sha[41];
    char *path;
    uint8_t quant_bits;
    /* Envelope version: 2 is one whole payload in this file, 3 is a manifest whose
     * payload lives in the segment files its index names. */
    uint32_t version;
    /* Stored in header byte 7.  Flash is 0 for backward compatibility with
     * older cache files where this reserved byte was always written as zero. */
    uint8_t model_id;
    uint8_t reason;
    uint32_t tokens;
    uint32_t hits;
    uint32_t ctx_size;
    /* 24-bit provenance frame id from header bytes 21-23: a digest of the rope
     * frame this process computed plus the model, quant and context the rows were
     * produced under. 0 means "written before the frame existed". */
    uint32_t frame_id;
    /* Header bytes 50-147 (v4, docs §22).  layout_flags bit 0 = lineage present;
     * parent_tokens = the depth this checkpoint inherited rows from (the donor's
     * depth, the carry cursor; 0 = none); ids_digest_kind 1 = the two digests are
     * SHA-1 over the token-id list in 4-byte little-endian form.  parent_ids_digest
     * covers this checkpoint's first parent_tokens ids and must equal the parent's
     * ids_digest; ids_digest covers its own full id list. */
    uint16_t layout_flags;
    uint32_t parent_tokens;
    uint32_t ids_digest_kind;
    char parent_sha[DS4_KVSTORE_SEGMENT_NAME];
    uint8_t parent_ids_digest[20];
    uint8_t ids_digest[20];
    uint8_t ext_flags;
    uint64_t created_at;
    uint64_t last_used;
    uint64_t payload_bytes;
    /* Manifest only.  payload_bytes holds the index length for a version-3 file,
     * which is what keeps the size proof in ds4_kvstore_read_entry_file true. */
    uint64_t index_bytes;
    /* What the whole checkpoint would cost on its own: the manifest, its state
     * segment and every row segment it names.  file_size is the different number:
     * what this manifest owns alone, which is what the budget sums. */
    uint64_t checkpoint_bytes;
    uint64_t state_bytes;
    uint32_t segment_tokens;
    /* The retire rule's in-memory bookkeeping (docs §18): a deeper manifest
     * of the same conversation extends this one, so its state segment is
     * spendable.  Set on the store path for the donor, re-derived from disk
     * at boot; the disk is only touched when eviction or the sweep retires.
     * Cold (false) on every disk read -- kv_cache_refresh carries it over. */
    bool superseded;
    char state_sha[DS4_KVSTORE_SEGMENT_NAME];
    ds4_kvstore_segment *rows;    /* segment_count entries, in load order */
    int segment_count;
    uint64_t text_bytes;
    /* The manifest's own bytes on disk, kept so billing can tell a version-2
     * checkpoint (whose file is its whole cost) from a manifest. */
    uint64_t st_size;
    uint64_t file_size;
} ds4_kvstore_entry;

typedef struct {
    int min_tokens;
    int cold_max_tokens;
    int continued_interval_tokens;
    int boundary_trim_tokens;
    int boundary_align_tokens;
    /* This server's 24-bit provenance frame id: a digest of the rotary mapping it
     * computed, the model and quantization it loaded, and the context those rows
     * were validated at.  Computed once at startup by the host and stamped into
     * every checkpoint this process writes.  0 is what a store holds before the
     * frame existed, and what a test that never sets it writes. */
    uint32_t frame_id;
    /* Exit order when the store is full. 0 (default) = the checkpoint read
     * longest ago leaves first, with never-read files sorted by creation and
     * the biggest file winning a tie. 1 = the checkpoint written longest ago
     * leaves first, and reads are ignored entirely. The host sets this from
     * --kv-cache-evict-order=read|write. Nothing else in the store consults a
     * clock: eviction happens only because the bytes ran out. */
    int evict_write_oldest;
} ds4_kvstore_options;

typedef struct {
    bool enabled;
    char *dir;
    uint64_t budget_bytes;
    /* This server's provenance frame id. The startup sweep unlinks any checkpoint
     * whose stored frame differs, because those rows were produced by a different
     * rotary mapping or model and can never be restored correctly here. */
    uint32_t frame_id;
    /* Resident sessions the host server keeps.  The supplementary (near-tail)
     * pool is sized per session, because every session's frontier has to
     * survive its own turn, not just the server's.  0 is read as 1, so a store
     * opened without this set behaves exactly as a single-session box. */
    int resident_sessions;
    /* Strict startup sweep on (true) or report-only (false).  The name is the
     * legacy flag that used to gate a load-time quant comparison; the sweep does
     * that job now, because a foreign checkpoint does not survive boot. */
    bool sweep_enforce;
    /* The retire rule's flags are cold on a fresh process: a crash left them
     * unset, so the first eviction pass re-derives them from the disk (docs §18)
     * before it retires anything.  Set by ds4_kvstore_open, cleared on the
     * first derivation. */
    bool superseded_cold;
    /* Why the last inventory rebuild failed, in the operator's words: the room check
     * refuses a write on that failure, and until now it printed a stale errno from an
     * unrelated call ("Inappropriate ioctl for device") while the real reason sat on
     * the line above it. Set by kv_cache_refresh_checked at the point of failure,
     * cleared at the start of every attempt, printed by the two refusal sites.
     * docs/KV_CHECKPOINT_FORMAT.md §19 D-19.2. */
    char inventory_error[160];
    ds4_kvstore_options opt;
    int continued_last_store_tokens;
    ds4_kvstore_entry *entry;
    int len;
    int cap;
    /* What the directory actually holds, in bytes: every file counted once, so a
     * row segment two checkpoints share is charged once.  Set by kv_cache_bill
     * whenever the inventory is read or an unlink releases a segment, and it is
     * the number the operator's --kv-disk-space-mb bounds.  An entry's own
     * file_size is the different number: the bytes its unlink would free. */
    uint64_t bytes_held;
    const char *log_name;
    void *log_ud;
    void (*log)(void *ud, ds4_kvstore_log_type type, const char *msg);
} ds4_kvstore;

typedef struct {
    const char *text;
    size_t text_len;
    uint8_t model_id;
    uint8_t quant_bits;
    uint32_t ctx_size;
} ds4_kvstore_eviction_context;

/* One request's own limits on the checkpoint search, passed to the *_bound
 * lookups.  A candidate the caller has already judged is not a candidate for
 * that caller, and the store keeps it for everyone else:
 *   exclude           files the caller read and rejected on this request, by path
 *   exclude_count     entries in that array
 *   frontier_max_tokens  deepest frontier the caller can still resume whole, or 0
 *                        for no ceiling.  A checkpoint's recurrent state belongs to
 *                        its own frontier, so a file longer than the point where
 *                        the request diverges cannot be loaded and truncated -- it
 *                        is a miss for this request, not a shorter resume.
 * Zeroed means "no bound", which is what every caller that has not rejected
 * anything passes.  Owner ruling 2026-11-28 (design C11(c)): a request never
 * destroys a checkpoint, so the rejection has to travel with the request. */
typedef struct {
    const char *const *exclude;
    int exclude_count;
    int frontier_max_tokens;
    /* The Qwen4-35B prompt's segment boundaries (ds4_prompt_segment), so the
     * disk rebuild tokenizes the suffix the way the renderer tokenized the
     * prompt (gap G38).  NULL = the whole-text rendered-chat tokenizer. */
    const ds4_prompt_segment *prompt_segs;
    uint32_t prompt_seg_count;
} ds4_kvstore_lookup_bound;

/* One image of the incoming request, described the way the loader needs it.
 * A multimodal prompt carries each image as a short request-local marker, and
 * the disk key is that text with every marker masked to \036, so marker_off
 * is an offset in the *normalized* text the lookup used -- normalization
 * preserves byte offsets, so the same offset is valid in the raw text too.
 * An image whose marker sits before the cached prefix is already inside the
 * payload and is left alone; one that sits after it must be spliced from the
 * request's own prompt tokens, because tokenizing the marker text yields a
 * few literal tokens instead of the placeholder rows the KV rows came from. */
typedef struct {
    size_t marker_off;
    size_t marker_bytes;
    const ds4_tokens *source;   /* the request's real prompt tokens */
    size_t block_start;         /* index in source of the first placeholder row */
    size_t block_rows;          /* placeholder row count */
    /* Out. */
    size_t new_start;           /* index in the rebuilt prompt of the first row */
    bool in_tail;               /* the marker sat in the suffix and was spliced */
    bool ok;                    /* the splice produced a block for this image */
} ds4_kvstore_vision_tail_image;

typedef struct {
    ds4_kvstore_vision_tail_image *images;
    int count;
} ds4_kvstore_vision_tail;

typedef struct {
    void *ud;
    uint8_t ext_flag;
    bool (*serialized_size)(void *ud, const char *text, uint64_t *bytes_out);
    bool (*write)(void *ud, FILE *fp, const char *text, uint64_t *written_bytes);
    int (*load)(void *ud, FILE *fp, const void *wanted);
    const void *load_wanted;
    /* Consulted after the header and the cached text verify and *before* the KV
     * payload is read into the session, so a payload this request cannot trust
     * becomes a miss instead of restored state.  Returning false never unlinks:
     * the file stays valid for the request it does describe.  text_bytes locates
     * the trailer (fixed header + 4 + text + payload).
     *
     * reject_depth_out (I-13, added 2026-12-01): a rejection names the deepest
     * token position at which this request could still resume from this file -- the
     * start of the first image whose content disagrees, or of the first image the
     * file cannot account for.  The caller turns it into a search ceiling, so a
     * rejection is a miss that falls to the next-shorter checkpoint instead of the
     * end of the search (D-6: the depth did not exist before, the path was freed
     * here, and the four-attempt walk never knew a candidate had been rejected).
     * A zero depth means nothing below is resumable and the walk stops. */
    bool (*verify)(void *ud, FILE *fp, const ds4_kvstore_entry *hdr,
                   uint32_t text_bytes, const void *wanted,
                   uint32_t *reject_depth_out);
    const void *verify_wanted;
    /* Header bits this call's trailer additionally establishes, ORed in beside
     * ext_flag.  A section the host locates by its own framing does not need
     * one, but the log and the eviction probes read these bits. */
    uint8_t extra_ext_flags;
    /* Multimodal load only: the images of the incoming request, in prompt
     * order, so the loader can splice the placeholder rows of the ones that
     * follow the cached prefix instead of tokenizing their marker text.  NULL
     * keeps the text-only rebuild. */
    ds4_kvstore_vision_tail *vision_tail;
} ds4_kvstore_trailer_hooks;

typedef struct {
    int tokens;
    uint32_t text_bytes;
    uint8_t quant_bits;
    uint8_t ext_flags;
    double load_ms;
    char *path;
    /* Set only when a candidate was *rejected*, in which case tokens is 0 and path
     * names the file the caller must not offer again (it is kept on disk).  A
     * verdict with a depth is what lets the caller search below it (I-13). */
    uint32_t rejected_depth;
} ds4_kvstore_load_result;

ds4_kvstore_options ds4_kvstore_default_options(void);
uint8_t ds4_kvstore_reason_code(const char *reason);
const char *ds4_kvstore_key_kind(uint8_t ext_flags);
/* The single-kind rule (docs/KV_CHECKPOINT_FORMAT.md §21, owner ruling 2026-12-14):
 * a checkpoint is keyed by the text the client replays, and that is what its header
 * says.  True for the visible-transcript and thinking-visible keys, false for the
 * retired kind (the server's own decode of the tokens it holds, logged as
 * `key=token-text`).  The store refuses to write the retired kind and the disk
 * search refuses to return it, so a restore can only ever land on the one kind. */
bool ds4_kvstore_key_is_client_replay(uint8_t ext_flags);

bool ds4_kvstore_open(ds4_kvstore *kc, const char *dir, uint64_t budget_mb,
                      bool sweep_enforce, ds4_kvstore_options opt,
                      const char *log_name,
                      void (*log)(void *ud, ds4_kvstore_log_type type, const char *msg),
                      void *log_ud);
void ds4_kvstore_close(ds4_kvstore *kc);
void ds4_kvstore_clear(ds4_kvstore *kc);
void ds4_kvstore_entry_free(ds4_kvstore_entry *e);

char *ds4_kvstore_render_tokens_text(ds4_engine *engine,
                                     const ds4_tokens *tokens,
                                     size_t *out_len);
bool ds4_kvstore_byte_prefix_match(const char *text, size_t text_len,
                                   const char *prefix, size_t prefix_len);
/* A replay fork is either a tokenization drift or a content fork.  BPE is many-to-one:
 * the model can sample a valid-but-non-canonical tokenization of a substring, and the
 * client's fresh re-tokenization of the same text differs from the stored ids from that
 * point on (2026-10-09 capture: three tokens for steam/logs against two).  Or the text
 * itself differs (a client replay that dropped a word the engine sampled, 2026-12-13).
 * The KV rows belong to the stored ids, so the text decides which one this is: true
 * when the stored token history renders to a byte prefix of prompt_text. */
bool ds4_kvstore_token_text_prefix_agrees(ds4_engine *engine,
                                          const ds4_tokens *stored,
                                          const char *prompt_text);
/* The number of the stored tokens whose rendered text matches prompt_text as a
 * byte prefix (bytes_out = the matched byte length).  The fork-heal's ceiling
 * for the disk search: a tokenization drift agrees on text past the point the
 * token ids diverge, so the ceiling is this depth and not the id common
 * prefix. */
int ds4_kvstore_token_text_prefix_tokens(ds4_engine *engine,
                                         const ds4_tokens *stored,
                                         const char *prompt_text,
                                         size_t *bytes_out);
/* The cached bytes have already been verified as a prefix of prompt_text. */
size_t ds4_kvstore_text_suffix_offset(const char *cached_text, const char *prompt_text,
                                      size_t prefix_bytes, uint8_t ext_flags,
                                      const ds4_tokens *exact_prefix,
                                      int eos_token, bool is_qwen);
void ds4_kvstore_tokens_copy_prefix(ds4_tokens *dst, const ds4_tokens *src, int n);
void ds4_kvstore_build_prompt_from_exact_prefix_and_text_suffix(
        ds4_engine *engine,
        const ds4_tokens *exact_prefix,
        const char *prompt_text,
        const ds4_prompt_segment *segs,
        uint32_t seg_count,
        size_t suffix_off,
        ds4_tokens *out);
/* The multimodal rebuild: the payload's exact tokens, the request's suffix
 * text, and every image marker in that suffix replaced by the request's real
 * placeholder rows (the same shape the live tier builds).  Returns false when
 * a block cannot be spliced or a marker offset is not the masked run it
 * claims to be, so the caller treats the load as a miss instead of publishing
 * a prompt that is short by every image row it skipped. */
bool ds4_kvstore_build_prompt_with_vision_suffix(
        ds4_engine *engine,
        const ds4_tokens *exact_prefix,
        const char *prompt_text,
        size_t suffix_off,
        ds4_kvstore_vision_tail *tail,
        ds4_tokens *out);

int ds4_kvstore_store_len(const ds4_kvstore *kc, int tokens);
int ds4_kvstore_chat_anchor_pos(const ds4_kvstore *kc,
                                const ds4_tokens *prompt,
                                int user_token_id,
                                int assistant_token_id);
int ds4_kvstore_continued_store_target(const ds4_kvstore *kc, int live_tokens);
void ds4_kvstore_note_store(ds4_kvstore *kc, int tokens);
int ds4_kvstore_suppress_continued_store(ds4_kvstore *kc, int tokens);
void ds4_kvstore_restore_suppressed_continued(ds4_kvstore *kc,
                                              int old_tokens,
                                              int suppressed_tokens);

bool ds4_kvstore_file_size_fits(const ds4_kvstore *kc,
                                uint64_t text_bytes,
                                uint64_t payload_bytes,
                                uint64_t trailer_bytes,
                                uint64_t *file_bytes_out,
                                uint64_t *required_bytes_out);
double ds4_kvstore_entry_eviction_score(const ds4_kvstore_entry *e,
                                        const ds4_tokens *live,
                                        uint64_t now,
                                        const ds4_kvstore_eviction_context *incoming);
void ds4_kvstore_evict(ds4_kvstore *kc, const ds4_tokens *live,
                       uint64_t extra_bytes,
                       const ds4_kvstore_eviction_context *incoming);
int ds4_kvstore_find_text_prefix(ds4_kvstore *kc, const char *prompt_text,
                                 int model_id, int quant_bits, int ctx_size);
/* Same search, with one request's reject list and frontier ceiling applied. */
int ds4_kvstore_find_text_prefix_bound(ds4_kvstore *kc, const char *prompt_text,
                                       int model_id, int quant_bits, int ctx_size,
                                       const ds4_kvstore_lookup_bound *bound);

/* Compartment write (M25 step 2): the payload is cut into one state segment and
 * row segments of segment_tokens tokens, each stored under the SHA-1 of its own
 * bytes, and a version-3 manifest names them in order.  A segment whose digest is
 * already on disk is not rewritten, which is what makes two checkpoints sharing
 * their leading rows share those files.  The last row range runs to the frontier
 * even when the frontier is not block-aligned; the engine accepts exactly that
 * since repo 430c450.  segment_tokens must be a multiple of 4. */
bool ds4_kvstore_store_live_prefix_segments(ds4_kvstore *kc,
                                            ds4_engine *engine,
                                            ds4_session *session,
                                            const ds4_tokens *tokens,
                                            int store_len,
                                            const char *reason,
                                            const char *cache_text_override,
                                            uint8_t cache_text_ext,
                                            const char *cache_text_key,
                                            const ds4_kvstore_trailer_hooks *hooks,
                                            uint32_t segment_tokens,
                                            const char *parent_sha,
                                            uint32_t parent_tokens,
                                            char manifest_sha_out[41],
                                            char *err,
                                            size_t err_len);

bool ds4_kvstore_store_live_prefix_text(ds4_kvstore *kc,
                                        ds4_engine *engine,
                                        ds4_session *session,
                                        const ds4_tokens *tokens,
                                        int store_len,
                                        const char *reason,
                                        const char *cache_text_override,
                                        uint8_t cache_text_ext,
                                        const char *cache_text_key,
                                        const ds4_kvstore_trailer_hooks *hooks,
                                        char *err,
                                        size_t err_len);
bool ds4_kvstore_store_live_prefix(ds4_kvstore *kc,
                                   ds4_engine *engine,
                                   ds4_session *session,
                                   const ds4_tokens *tokens,
                                   int store_len,
                                   const char *reason,
                                   const ds4_kvstore_trailer_hooks *hooks,
                                   char *err,
                                   size_t err_len);
bool ds4_kvstore_maybe_store_continued(ds4_kvstore *kc,
                                       ds4_engine *engine,
                                       ds4_session *session,
                                       const ds4_kvstore_trailer_hooks *hooks,
                                       char *err,
                                       size_t err_len);
int ds4_kvstore_try_load_text(ds4_kvstore *kc,
                              ds4_engine *engine,
                              ds4_session *session,
                              const char *prompt_text,
                              ds4_tokens *effective_prompt,
                              ds4_kvstore_load_result *result,
                              const ds4_kvstore_trailer_hooks *hooks,
                              bool responses_protocol);
/* Same load, with one request's reject list and frontier ceiling applied, so a
 * candidate it already rejected is skipped and stays on disk.  NULL = no bound. */
int ds4_kvstore_try_load_text_bound(ds4_kvstore *kc,
                                    ds4_engine *engine,
                                    ds4_session *session,
                                    const char *prompt_text,
                                    ds4_tokens *effective_prompt,
                                    ds4_kvstore_load_result *result,
                                    const ds4_kvstore_trailer_hooks *hooks,
                                    bool responses_protocol,
                                    const ds4_kvstore_lookup_bound *bound);
void ds4_kvstore_load_result_free(ds4_kvstore_load_result *result);

bool ds4_kvstore_read_header(FILE *fp, ds4_kvstore_entry *e,
                             uint32_t *text_bytes);
bool ds4_kvstore_read_entry_file(const char *path, const char sha[41],
                                 ds4_kvstore_entry *out);
void ds4_kvstore_fill_header(uint8_t h[DS4_KVSTORE_FIXED_HEADER],
                             uint8_t model_id, uint8_t quant_bits,
                             uint8_t reason, uint8_t ext_flags,
                             uint32_t tokens, uint32_t hits, uint32_t ctx_size,
                             uint64_t created_at, uint64_t last_used,
                             uint64_t payload_bytes);
bool ds4_kvstore_touch_file(const char *path, uint32_t hits);
bool ds4_kvstore_sha_hex_name(const char *name, char sha[41]);
void ds4_kvstore_sha1_bytes_hex(const void *ptr, size_t len, char out[41]);
/* The raw 20-byte SHA-1, the form the conversation-id trailer carries.  The
 * _bytes_hex form is for names, where a string is wanted. */
void ds4_kvstore_sha1_bytes(const void *ptr, size_t len, uint8_t out[20]);
/* The 52-byte conversation-id section (docs §18), written after the tool map
 * and the vision section so its footer is the file's.  A well-framed footer
 * is the only thing that establishes the id; anything else is "no id", which
 * the retire rule treats as "does not group". */
bool ds4_kvstore_conv_id_section_write(FILE *fp, const uint8_t id[20],
                                       uint64_t *written);
bool ds4_kvstore_conv_id_section_read(FILE *fp, uint64_t file_size,
                                      uint8_t out_id[20]);
/* The 24-bit provenance frame id: the store's own SHA-1 over the identity bytes
 * the host assembles (rope frame, model, quant, context, model-file shape).
 * Truncated to the three free header bytes.  Digest the derived values, never a
 * path or an mtime -- moving a model file must not invalidate a store. */
uint32_t ds4_kvstore_frame_id(const void *bytes, size_t len);
char *ds4_kvstore_path_join(const char *dir, const char *name);
char *ds4_kvstore_path_for_sha(ds4_kvstore *kc, const char sha[41]);
void ds4_kvstore_le_put32(uint8_t *p, uint32_t v);
uint32_t ds4_kvstore_le_get32(const uint8_t *p);

bool ds4_kvstore_quant_bits_supported(int quant_bits);

#endif
