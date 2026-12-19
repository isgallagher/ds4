#include "ds4_kvstore.h"

/* Shared disk KV checkpoint file support.
 *
 * The low-level file layout and payload helpers are intentionally shared.  The
 * ds4-server still owns the automatic byte-prefix cache policy built on top of
 * this file; ds4-agent uses only the same durable format for explicit sessions,
 * with its own policy in ds4_agent.c.  Protocol-specific extras, such as the
 * server's tool-id -> exact DSML trailer, are attached through trailer hooks and
 * still live with the protocol code that owns those mappings. */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define KV_CACHE_MAGIC0 'K'
#define KV_CACHE_MAGIC1 'V'
#define KV_CACHE_MAGIC2 'C'
#define KV_CACHE_VERSION 2u
/* Header byte 20 carries the graph-payload ABI.  It is separate from the outer
 * file version because the KVC envelope can remain stable while the serialized
 * ds4_session internals become unsafe to restore across runtime changes. */
#define KV_CACHE_PAYLOAD_ABI 3u
#define KV_CACHE_DEFAULT_MIN_TOKENS 512
#define KV_CACHE_DEFAULT_COLD_MAX_TOKENS 30000
/* Tokenizers may merge text across the prompt boundary. Trimming a small tail
 * still improves the cheap token-prefix path, while text-prefix lookup handles
 * cases where canonical prompt tokenization spells the same bytes differently.
 * The 2048 alignment also matches the backend prefill chunk schedule, which
 * keeps compressor row finalization identical to a cold full prompt. */
#define KV_CACHE_DEFAULT_BOUNDARY_TRIM_TOKENS 32
#define KV_CACHE_DEFAULT_BOUNDARY_ALIGN_TOKENS 2048
#define KV_CACHE_DEFAULT_CONTINUED_INTERVAL_TOKENS 10000
/* Exit order is capacity-only.  Nothing is deleted for age, for a low hit count
 * or for living in a supplementary pool: entries accumulate until the store
 * reaches --kv-disk-space-mb, and only then does the exit order free them.
 * Default order is last read (see ds4_kvstore_entry_eviction_score());
 * --kv-cache-evict-order=write switches it to creation.  The decay floor, the
 * continued-prefix factors and the anchor score factor that pr1200 introduced
 * are gone, because the field showed they inverted the intent -- the frontier
 * left first and the never-read anchor stayed.  The near-tail pool's own 16 GiB
 * share and its 2-files-per-session cap are gone too (owner ruling
 * 2026-11-28): they deleted frontiers while the store still had room, and they
 * were the whole of the ~500k-token checkpoint ceiling. */

typedef struct {
    char *ptr;
    size_t len;
    size_t cap;
} kv_buf;

static void kv_die(const char *msg) {
    fprintf(stderr, "ds4-kvstore: %s\n", msg);
    exit(1);
}

static void *kv_xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) kv_die("out of memory");
    return p;
}

static void *kv_xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) kv_die("out of memory");
    return p;
}

static char *kv_xstrdup(const char *s) {
    size_t n = strlen(s);
    char *p = kv_xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

static void kv_buf_reserve(kv_buf *b, size_t add) {
    if (add > SIZE_MAX - b->len - 1) kv_die("buffer overflow");
    size_t need = b->len + add + 1;
    if (need <= b->cap) return;
    size_t cap = b->cap ? b->cap * 2 : 256;
    while (cap < need) cap *= 2;
    b->ptr = kv_xrealloc(b->ptr, cap);
    b->cap = cap;
}

static void kv_buf_append(kv_buf *b, const void *p, size_t n) {
    kv_buf_reserve(b, n);
    memcpy(b->ptr + b->len, p, n);
    b->len += n;
    b->ptr[b->len] = '\0';
}

static void kv_buf_putc(kv_buf *b, char c) {
    kv_buf_append(b, &c, 1);
}

static void kv_buf_puts(kv_buf *b, const char *s) {
    kv_buf_append(b, s, strlen(s));
}

static void kv_buf_printf(kv_buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) kv_die("vsnprintf failed");
    kv_buf_reserve(b, (size_t)n);
    vsnprintf(b->ptr + b->len, b->cap - b->len, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
}

static char *kv_buf_take(kv_buf *b) {
    if (!b->ptr) return kv_xstrdup("");
    char *p = b->ptr;
    memset(b, 0, sizeof(*b));
    return p;
}

static double kv_now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static const char *kv_log_name(const ds4_kvstore *kc) {
    return kc && kc->log_name ? kc->log_name : "ds4";
}

static void kv_logf(ds4_kvstore *kc, ds4_kvstore_log_type type,
                    const char *fmt, ...) {
    if (!kc || !kc->log) return;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    char *msg = kv_xmalloc((size_t)n + 1);
    vsnprintf(msg, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    kc->log(kc->log_ud, type, msg);
    free(msg);
}

ds4_kvstore_options ds4_kvstore_default_options(void) {
    return (ds4_kvstore_options){
        .min_tokens = KV_CACHE_DEFAULT_MIN_TOKENS,
        .cold_max_tokens = KV_CACHE_DEFAULT_COLD_MAX_TOKENS,
        .continued_interval_tokens = KV_CACHE_DEFAULT_CONTINUED_INTERVAL_TOKENS,
        .boundary_trim_tokens = KV_CACHE_DEFAULT_BOUNDARY_TRIM_TOKENS,
        .boundary_align_tokens = KV_CACHE_DEFAULT_BOUNDARY_ALIGN_TOKENS,
    };
}

uint8_t ds4_kvstore_reason_code(const char *reason) {
    if (!reason) return DS4_KVSTORE_REASON_UNKNOWN;
    if (!strcmp(reason, "cold")) return DS4_KVSTORE_REASON_COLD;
    if (!strcmp(reason, "continued")) return DS4_KVSTORE_REASON_CONTINUED;
    if (!strcmp(reason, "evict")) return DS4_KVSTORE_REASON_EVICT;
    if (!strcmp(reason, "shutdown")) return DS4_KVSTORE_REASON_SHUTDOWN;
    if (!strcmp(reason, "agent-system")) return DS4_KVSTORE_REASON_AGENT_SYSTEM;
    if (!strcmp(reason, "agent-session")) return DS4_KVSTORE_REASON_AGENT_SESSION;
    if (!strcmp(reason, "near-tail")) return DS4_KVSTORE_REASON_NEAR_TAIL;
    return DS4_KVSTORE_REASON_UNKNOWN;
}

const char *ds4_kvstore_key_kind(uint8_t ext_flags) {
    if (ext_flags & DS4_KVSTORE_EXT_RESPONSES_VISIBLE) return "responses-visible";
    if (ext_flags & DS4_KVSTORE_EXT_THINKING_VISIBLE) return "thinking-visible";
    return "token-text";
}

bool ds4_kvstore_key_is_client_replay(uint8_t ext_flags) {
    return strcmp(ds4_kvstore_key_kind(ext_flags), "token-text") != 0;
}

void ds4_kvstore_le_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void kv_le_put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static uint16_t kv_le_get16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void kv_le_put64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

uint32_t ds4_kvstore_le_get32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t kv_le_get64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

typedef struct {
    uint32_t h[5];
    uint64_t bytes;
    uint8_t block[64];
    size_t used;
} sha1_ctx;

static uint32_t rol32(uint32_t v, int n) {
    return (v << n) | (v >> (32 - n));
}

static void sha1_transform(sha1_ctx *c, const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++)
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    uint32_t a = c->h[0], b = c->h[1], d = c->h[3], e = c->h[4];
    uint32_t cc = c->h[2];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & cc) | ((~b) & d);
            k = 0x5a827999u;
        } else if (i < 40) {
            f = b ^ cc ^ d;
            k = 0x6ed9eba1u;
        } else if (i < 60) {
            f = (b & cc) | (b & d) | (cc & d);
            k = 0x8f1bbcdcu;
        } else {
            f = b ^ cc ^ d;
            k = 0xca62c1d6u;
        }
        uint32_t tmp = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = cc;
        cc = rol32(b, 30);
        b = a;
        a = tmp;
    }
    c->h[0] += a;
    c->h[1] += b;
    c->h[2] += cc;
    c->h[3] += d;
    c->h[4] += e;
}

static void sha1_init(sha1_ctx *c) {
    c->h[0] = 0x67452301u;
    c->h[1] = 0xefcdab89u;
    c->h[2] = 0x98badcfeu;
    c->h[3] = 0x10325476u;
    c->h[4] = 0xc3d2e1f0u;
    c->bytes = 0;
    c->used = 0;
}

static void sha1_update(sha1_ctx *c, const void *ptr, size_t len) {
    const uint8_t *p = ptr;
    c->bytes += len;
    while (len != 0) {
        size_t n = 64 - c->used;
        if (n > len) n = len;
        memcpy(c->block + c->used, p, n);
        c->used += n;
        p += n;
        len -= n;
        if (c->used == 64) {
            sha1_transform(c, c->block);
            c->used = 0;
        }
    }
}

static void sha1_final(sha1_ctx *c, uint8_t out[20]) {
    uint64_t bits = c->bytes * 8;
    uint8_t one = 0x80;
    uint8_t zero = 0;
    sha1_update(c, &one, 1);
    while (c->used != 56) sha1_update(c, &zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; i++) len[7 - i] = (uint8_t)(bits >> (8 * i));
    sha1_update(c, len, sizeof(len));
    for (int i = 0; i < 5; i++) {
        out[i * 4] = (uint8_t)(c->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)c->h[i];
    }
}

static void hex20(const uint8_t in[20], char out[41]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 20; i++) {
        out[i * 2] = hex[in[i] >> 4];
        out[i * 2 + 1] = hex[in[i] & 15];
    }
    out[40] = '\0';
}

void ds4_kvstore_sha1_bytes_hex(const void *ptr, size_t len, char out[41]) {
    sha1_ctx c;
    sha1_init(&c);
    sha1_update(&c, ptr, len);
    uint8_t digest[20];
    sha1_final(&c, digest);
    hex20(digest, out);
}

void ds4_kvstore_sha1_bytes(const void *ptr, size_t len, uint8_t out[20]) {
    sha1_ctx c;
    sha1_init(&c);
    sha1_update(&c, ptr, len);
    sha1_final(&c, out);
}

/* The conversation-id section, docs/KV_CHECKPOINT_FORMAT.md §18.  Fixed
 * 52 bytes, magic-framed and footer-located, the vision-identity section's
 * shape with a digest in place of the image records.  It is written last --
 * after the tool map and the vision section -- so its footer is the file's
 * and the reader locates it at file_size - 16.  The magics are string
 * literals so the two four-byte words are greppable in the binary. */
static const char kv_conv_id_magic[5] = "KVCI";
static const char kv_conv_id_footer_magic[5] = "KVCS";
#define KV_CONV_ID_VERSION 1u
#define KV_CONV_ID_HEADER 16u
#define KV_CONV_ID_DIGEST 20u
#define KV_CONV_ID_FOOTER 16u

bool ds4_kvstore_conv_id_section_write(FILE *fp, const uint8_t id[20],
                                       uint64_t *written) {
    if (written) *written = 0;
    if (!fp || !id) return false;
    uint8_t h[KV_CONV_ID_HEADER];
    memcpy(h, kv_conv_id_magic, 4);
    ds4_kvstore_le_put32(h + 4, KV_CONV_ID_VERSION);
    ds4_kvstore_le_put32(h + 8, KV_CONV_ID_DIGEST);
    ds4_kvstore_le_put32(h + 12, 0);   /* reserved */
    if (fwrite(h, 1, sizeof(h), fp) != sizeof(h)) return false;
    if (fwrite(id, 1, KV_CONV_ID_DIGEST, fp) != KV_CONV_ID_DIGEST) return false;
    uint8_t f[KV_CONV_ID_FOOTER];
    memcpy(f, kv_conv_id_footer_magic, 4);
    ds4_kvstore_le_put32(f + 4, KV_CONV_ID_VERSION);
    ds4_kvstore_le_put32(f + 8, (uint32_t)KV_CONV_ID_TOTAL);
    memcpy(f + 12, kv_conv_id_magic, 4);
    if (fwrite(f, 1, sizeof(f), fp) != sizeof(f)) return false;
    if (written) *written = KV_CONV_ID_TOTAL;
    return true;
}

/* Read the section back.  A well-framed footer at file_size - 16 plus a
 * matching section header is the only thing that establishes the id; an old
 * file, a write that never computed the digest, or a truncated one all fail
 * here and mean "no id" -- the retire rule treats that as "does not group",
 * so old files and the known-good revert stay safe reading new ones. */
bool ds4_kvstore_conv_id_section_read(FILE *fp, uint64_t file_size,
                                      uint8_t out_id[20]) {
    if (!fp || !out_id || file_size < KV_CONV_ID_TOTAL) return false;
    uint8_t f[KV_CONV_ID_FOOTER];
    if (fseeko(fp, (off_t)(file_size - KV_CONV_ID_FOOTER), SEEK_SET) != 0)
        return false;
    if (fread(f, 1, sizeof(f), fp) != sizeof(f)) return false;
    if (memcmp(f, kv_conv_id_footer_magic, 4) != 0 ||
        ds4_kvstore_le_get32(f + 4) != KV_CONV_ID_VERSION ||
        ds4_kvstore_le_get32(f + 8) != (uint32_t)KV_CONV_ID_TOTAL ||
        memcmp(f + 12, kv_conv_id_magic, 4) != 0)
        return false;
    uint8_t h[KV_CONV_ID_HEADER];
    if (fseeko(fp, (off_t)(file_size - KV_CONV_ID_TOTAL), SEEK_SET) != 0)
        return false;
    if (fread(h, 1, sizeof(h), fp) != sizeof(h)) return false;
    if (memcmp(h, kv_conv_id_magic, 4) != 0 ||
        ds4_kvstore_le_get32(h + 4) != KV_CONV_ID_VERSION ||
        ds4_kvstore_le_get32(h + 8) != KV_CONV_ID_DIGEST ||
        ds4_kvstore_le_get32(h + 12) != 0)
        return false;
    if (fread(out_id, 1, KV_CONV_ID_DIGEST, fp) != KV_CONV_ID_DIGEST)
        return false;
    return true;
}

/* The frame id is the low 24 bits of the digest, because that is all the header
 * has room for (bytes 21-23).  16.7 million values is far past the number of
 * distinct profiles one box runs, and the id never has to be unique across
 * machines -- it only has to disagree when the rows disagree. */
uint32_t ds4_kvstore_frame_id(const void *bytes, size_t len) {
    sha1_ctx c;
    sha1_init(&c);
    sha1_update(&c, bytes, len);
    uint8_t digest[20];
    sha1_final(&c, digest);
    return (uint32_t)digest[0] | ((uint32_t)digest[1] << 8) | ((uint32_t)digest[2] << 16);
}

bool ds4_kvstore_sha_hex_name(const char *name, char sha[41]) {
    if (strlen(name) != 43 || strcmp(name + 40, ".kv")) return false;
    for (int i = 0; i < 40; i++) {
        if (!isxdigit((unsigned char)name[i])) return false;
        sha[i] = (char)tolower((unsigned char)name[i]);
    }
    sha[40] = '\0';
    return true;
}

char *ds4_kvstore_path_join(const char *dir, const char *name) {
    kv_buf b = {0};
    kv_buf_puts(&b, dir);
    if (b.len == 0 || b.ptr[b.len - 1] != '/') kv_buf_putc(&b, '/');
    kv_buf_puts(&b, name);
    return kv_buf_take(&b);
}

char *ds4_kvstore_path_for_sha(ds4_kvstore *kc, const char sha[41]) {
    char name[44];
    memcpy(name, sha, 40);
    memcpy(name + 40, ".kv", 4);
    return ds4_kvstore_path_join(kc->dir, name);
}

static bool kv_mkdir_p(const char *path) {
    if (!path || !path[0]) return false;
    char *tmp = kv_xstrdup(path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
            free(tmp);
            return false;
        }
        *p = '/';
    }
    bool ok = mkdir(tmp, 0700) == 0 || errno == EEXIST;
    free(tmp);
    return ok;
}

void ds4_kvstore_entry_free(ds4_kvstore_entry *e) {
    free(e->path);
    free(e->rows);
    memset(e, 0, sizeof(*e));
}

void ds4_kvstore_clear(ds4_kvstore *kc) {
    for (int i = 0; i < kc->len; i++) ds4_kvstore_entry_free(&kc->entry[i]);
    free(kc->entry);
    kc->entry = NULL;
    kc->len = 0;
    kc->cap = 0;
}

static void kv_cache_push(ds4_kvstore *kc, ds4_kvstore_entry e) {
    if (kc->len == kc->cap) {
        kc->cap = kc->cap ? kc->cap * 2 : 16;
        kc->entry = kv_xrealloc(kc->entry, (size_t)kc->cap * sizeof(kc->entry[0]));
    }
    kc->entry[kc->len++] = e;
}

void ds4_kvstore_fill_header(uint8_t h[DS4_KVSTORE_FIXED_HEADER],
                             uint8_t model_id, uint8_t quant_bits,
                             uint8_t reason, uint8_t ext_flags,
                             uint32_t tokens, uint32_t hits, uint32_t ctx_size,
                             uint64_t created_at, uint64_t last_used,
                             uint64_t payload_bytes) {
    memset(h, 0, DS4_KVSTORE_FIXED_HEADER);
    h[0] = KV_CACHE_MAGIC0;
    h[1] = KV_CACHE_MAGIC1;
    h[2] = KV_CACHE_MAGIC2;
    h[3] = KV_CACHE_VERSION;
    h[4] = quant_bits;
    h[5] = reason;
    h[6] = ext_flags;
    h[7] = model_id;
    ds4_kvstore_le_put32(h + 8, tokens);
    ds4_kvstore_le_put32(h + 12, hits);
    ds4_kvstore_le_put32(h + 16, ctx_size);
    h[20] = KV_CACHE_PAYLOAD_ABI;
    kv_le_put64(h + 24, created_at);
    kv_le_put64(h + 32, last_used);
    kv_le_put64(h + 40, payload_bytes);
    /* v4 (docs §3): the header names its own size; the lineage fields stay zero
     * until a caller stamps them, and the reserved space is required zero on read. */
    kv_le_put16(h + 48, (uint16_t)DS4_KVSTORE_HEADER_BYTES);
}

/* Header bytes 21-23 carry the 24-bit provenance frame id. Kept as a pair of
 * helpers so every write path stamps the same value and no call site invents its
 * own packing. */
static void kv_header_set_frame(uint8_t *h, uint32_t frame_id) {
    h[21] = (uint8_t)(frame_id & 0xffu);
    h[22] = (uint8_t)((frame_id >> 8) & 0xffu);
    h[23] = (uint8_t)((frame_id >> 16) & 0xffu);
}

/* Header bytes 50-147: the lineage fields (docs §22).  Kept as accessors for the
 * same reason the frame id is: the store stamps them once, and the two re-stamp
 * paths (touch, trailer rewrite) copy them back from the entry they just read,
 * because fill_header memsets and would otherwise erase the lineage on the first
 * load. */
static void kv_header_set_digests(uint8_t *h, uint32_t kind, const uint8_t digest[20]) {
    ds4_kvstore_le_put32(h + 56, kind);
    if (kind == DS4_KVSTORE_IDS_DIGEST_SHA1_IDS && digest) memcpy(h + 128, digest, 20);
}

static void kv_header_set_parent(uint8_t *h, const char *parent_sha, uint32_t parent_tokens,
                                 const uint8_t parent_ids_digest[20]) {
    if (!parent_sha || !parent_sha[0] || !parent_tokens || !parent_ids_digest) return;
    kv_le_put16(h + 50, (uint16_t)DS4_KVSTORE_LAYOUT_LINEAGE);
    ds4_kvstore_le_put32(h + 52, parent_tokens);
    memcpy(h + 64, parent_sha, 40);
    memcpy(h + 108, parent_ids_digest, 20);
}

static void kv_header_copy_lineage(uint8_t *h, const ds4_kvstore_entry *e) {
    kv_le_put16(h + 50, e->layout_flags);
    ds4_kvstore_le_put32(h + 52, e->parent_tokens);
    ds4_kvstore_le_put32(h + 56, e->ids_digest_kind);
    if (e->parent_sha[0]) memcpy(h + 64, e->parent_sha, 40);
    memcpy(h + 108, e->parent_ids_digest, 20);
    memcpy(h + 128, e->ids_digest, 20);
}

static bool kv_hex40(const char *s) {
    if (!s) return false;
    for (int i = 0; i < 40; i++) if (!isxdigit((unsigned char)s[i])) return false;
    return s[40] == '\0';
}

/* routed-expert quantizations whose checkpoints the store keys on */
bool ds4_kvstore_quant_bits_supported(int quant_bits) {
    return quant_bits == 2 || quant_bits == 4 || quant_bits == 5 ||
           quant_bits == 6 || quant_bits == 8;
}

static bool kv_read_header_impl(FILE *fp, ds4_kvstore_entry *e,
                                uint32_t *text_bytes, ds4_kvstore_entry *index);

/* ---- Manifest segments (M25 step 2) -------------------------------------
 *
 * A version-3 checkpoint is three kinds of file:
 *   the manifest -- this store's own envelope: the 48-byte header, the key text,
 *                  and the segment index below.  It keeps the version-2 name, the
 *                  SHA-1 of the key text, because the lookup hashes the request
 *                  text and compares a stored byte prefix.
 *   the state    -- one file per checkpoint, named by SHA-1 of "<manifest sha>"
 *                  ++ "state".  It is the only part that changes on every write.
 *   the ranges   -- one file per token range, named by the SHA-1 of its own bytes,
 *                  so two checkpoints whose leading rows agree point at one file.
 *
 * The index, on disk after the key text:
 *   magic u32 | segment_tokens u32 | state present u32 | row_count u32 |
 *   state_bytes u64 | rows_bytes u64 |
 *   ( name[41] | row_start u32 | row_end u32 | bytes u64 ) * row_count
 * payload_bytes carries the index length, so the size proof in
 * ds4_kvstore_read_entry_file stays true and an older server refuses version 3 as
 * a bad version: a miss, never a corrupt read. */
#define KV_MANIFEST_INDEX_MAGIC 0x4d564b34u  /* "4KVM" */
#define KV_MANIFEST_INDEX_BASE  32u
#define KV_MANIFEST_ROW_BYTES   (DS4_KVSTORE_SEGMENT_NAME + 16u)

static bool kv_manifest_read_index(FILE *fp, ds4_kvstore_entry *e, uint64_t index_bytes) {
    if (index_bytes < KV_MANIFEST_INDEX_BASE + KV_MANIFEST_ROW_BYTES ||
        index_bytes > (uint64_t)DS4_KVSTORE_MAX_ROW_SEGMENTS * KV_MANIFEST_ROW_BYTES +
                      KV_MANIFEST_INDEX_BASE)
        return false;
    uint8_t *b = kv_xmalloc((size_t)index_bytes);
    if (fread(b, 1, (size_t)index_bytes, fp) != (size_t)index_bytes) {
        free(b);
        return false;
    }
    if (ds4_kvstore_le_get32(b) != KV_MANIFEST_INDEX_MAGIC) {
        free(b);
        return false;
    }
    const uint32_t row_count = ds4_kvstore_le_get32(b + 12);
    if (row_count == 0u || row_count > DS4_KVSTORE_MAX_ROW_SEGMENTS ||
        index_bytes != KV_MANIFEST_INDEX_BASE + DS4_KVSTORE_SEGMENT_NAME +
                       (uint64_t)row_count * KV_MANIFEST_ROW_BYTES) {
        free(b);
        return false;
    }
    e->segment_tokens = ds4_kvstore_le_get32(b + 4);
    e->index_bytes = index_bytes;
    memcpy(&e->state_bytes, b + 16, sizeof(e->state_bytes));
    uint64_t rows_bytes = 0;
    memcpy(&rows_bytes, b + 24, sizeof(rows_bytes));
    if (ds4_kvstore_le_get32(b + 8))
        memcpy(e->state_sha, b + KV_MANIFEST_INDEX_BASE, DS4_KVSTORE_SEGMENT_NAME - 1);
    e->state_sha[DS4_KVSTORE_SEGMENT_NAME - 1] = 0;
    e->rows = kv_xmalloc((size_t)row_count * sizeof(*e->rows));
    size_t off = KV_MANIFEST_INDEX_BASE + DS4_KVSTORE_SEGMENT_NAME;
    for (uint32_t i = 0; i < row_count; i++) {
        ds4_kvstore_segment *r = &e->rows[i];
        memcpy(r->name, b + off, DS4_KVSTORE_SEGMENT_NAME - 1);
        r->name[DS4_KVSTORE_SEGMENT_NAME - 1] = 0;
        r->row_start = ds4_kvstore_le_get32(b + off + DS4_KVSTORE_SEGMENT_NAME);
        r->row_end = ds4_kvstore_le_get32(b + off + DS4_KVSTORE_SEGMENT_NAME + 4u);
        memcpy(&r->bytes, b + off + DS4_KVSTORE_SEGMENT_NAME + 8u, sizeof(r->bytes));
        off += KV_MANIFEST_ROW_BYTES;
    }
    free(b);
    e->segment_count = (int)row_count;
    /* A range list that does not run from zero to the frontier in order is not a
     * checkpoint this store wrote, and loading it would resume a session with
     * holes where its rows should be.  A start must sit on the family's block --
     * Qwen3.8's 4-token compressed block, ds41's 2-token pair (docs §23) -- and
     * the manifest does not name its family here, so the store checks the common
     * even rule and the engine's row loader enforces its own stricter one. */
    uint64_t sum = 0;
    for (uint32_t i = 0; i < row_count; i++) {
        const ds4_kvstore_segment *r = &e->rows[i];
        if (r->row_start != (i == 0u ? 0u : e->rows[i - 1].row_end) ||
            r->row_end <= r->row_start || r->row_start % 2u != 0u) {
            ds4_kvstore_entry_free(e);
            return false;
        }
        sum += r->bytes;
    }
    if (e->rows[row_count - 1].row_end != e->tokens || sum != rows_bytes ||
        e->state_bytes == 0u) {
        ds4_kvstore_entry_free(e);
        return false;
    }
    /* The whole checkpoint's own cost, reported for the log lines; the budget sums
     * file_size instead, which counts a shared segment once across the store. */
    e->checkpoint_bytes = DS4_KVSTORE_FIXED_HEADER + 4u + e->text_bytes + index_bytes +
                          e->state_bytes + rows_bytes;
    return true;
}

static char *kv_segment_path(const ds4_kvstore *kc, const char sha[41]) {
    char name[64];
    snprintf(name, sizeof(name), "%s.kv", sha);
    return ds4_kvstore_path_join(kc->dir, name);
}

/* Every file in the store is billed once.  A segment two manifests name is
 * charged to neither: each is charged only for the parts no other manifest names,
 * so the sum the budget and the exit order walk is the bytes actually on disk.
 * For a version-2 checkpoint, whose payload is its own file, that is the file's
 * size, which is what it has always been.  The alternative -- billing every
 * manifest its whole checkpoint -- is what makes per-turn frontiers impossible:
 * forty turns of one conversation would sum to 360 GiB of virtual bytes over
 * about 14 GiB of real ones, and the exit order would evict the ladder the write
 * exists to build. */
/* One (segment, manifest) pair, for the single sort that bills every file once. */
typedef struct {
    char name[DS4_KVSTORE_SEGMENT_NAME];
    int owner;
    uint64_t bytes;
} kv_seg_ref;

static int kv_seg_ref_cmp(const void *a, const void *b) {
    const kv_seg_ref *x = a, *y = b;
    int c = memcmp(x->name, y->name, DS4_KVSTORE_SEGMENT_NAME - 1);
    if (c) return c;
    return x->owner < y->owner ? -1 : (x->owner > y->owner ? 1 : 0);
}

static void kv_cache_bill(ds4_kvstore *kc) {
    for (int i = 0; i < kc->len; i++) {
        ds4_kvstore_entry *e = &kc->entry[i];
        e->file_size = e->checkpoint_bytes ?
            DS4_KVSTORE_FIXED_HEADER + 4u + e->text_bytes + e->index_bytes :
            e->st_size;
    }
    uint64_t shared = 0;
    size_t refs = 0;
    for (int i = 0; i < kc->len; i++)
        refs += kc->entry[i].segment_count + (kc->entry[i].state_sha[0] ? 1u : 0u);
    if (refs) {
        kv_seg_ref *list = kv_xmalloc(refs * sizeof(*list));
        size_t n = 0;
        for (int i = 0; i < kc->len; i++) {
            const ds4_kvstore_entry *e = &kc->entry[i];
            if (e->state_sha[0]) {
                memcpy(list[n].name, e->state_sha, DS4_KVSTORE_SEGMENT_NAME);
                list[n].owner = i;
                list[n].bytes = e->state_bytes;
                n++;
            }
            for (int j = 0; j < e->segment_count; j++) {
                memcpy(list[n].name, e->rows[j].name, DS4_KVSTORE_SEGMENT_NAME);
                list[n].owner = i;
                list[n].bytes = e->rows[j].bytes;
                n++;
            }
        }
        qsort(list, n, sizeof(*list), kv_seg_ref_cmp);
        for (size_t i = 0; i < n;) {
            size_t j = i + 1;
            while (j < n && !memcmp(list[j].name, list[i].name, DS4_KVSTORE_SEGMENT_NAME - 1)) j++;
            if (j == i + 1) kc->entry[list[i].owner].file_size += list[i].bytes;
            else shared += list[i].bytes; /* one file, several owners: none alone */
            i = j;
        }
        free(list);
    }
    uint64_t held = shared;
    for (int i = 0; i < kc->len; i++) held += kc->entry[i].file_size;
    kc->bytes_held = held;
}
/* Does any manifest in the inventory still name this segment? */
static bool kv_segment_referenced(const ds4_kvstore *kc, const char sha[41]) {
    for (int i = 0; i < kc->len; i++) {
        const ds4_kvstore_entry *m = &kc->entry[i];
        if (m->state_sha[0] && !strcmp(m->state_sha, sha)) return true;
        for (int j = 0; j < m->segment_count; j++)
            if (!strcmp(m->rows[j].name, sha)) return true;
    }
    return false;
}

/* Is the range still reachable? A manifest without a state can never load, so it is
 * not an owner in the sense that matters: two retired heads sharing a prefix range
 * keep it alive forever under a plain "named by another" test, even though no read
 * can ever reach those bytes. The loadable owner is the one worth protecting. */
static bool kv_segment_named_by_loadable_owner(const ds4_kvstore *kc, int self,
                                               const char sha[41]) {
    for (int i = 0; i < kc->len; i++) {
        if (i == self) continue;
        const ds4_kvstore_entry *m = &kc->entry[i];
        if (!m->state_sha[0]) continue;          /* unloadable: not an owner */
        if (m->state_sha[0] && !strcmp(m->state_sha, sha)) return true;
        for (int j = 0; j < m->segment_count; j++)
            if (!strcmp(m->rows[j].name, sha)) return true;
    }
    return false;
}

/* The same, but the manifest that is about to spend the segment itself does
 * not count as a name: a superseded head is the only owner of its state until
 * the retirement, and referencing it against itself would retire nothing. */
static bool kv_segment_named_by_other(const ds4_kvstore *kc, int self,
                                      const char sha[41]) {
    for (int i = 0; i < kc->len; i++) {
        if (i == self) continue;
        const ds4_kvstore_entry *m = &kc->entry[i];
        if (m->state_sha[0] && !strcmp(m->state_sha, sha)) return true;
        for (int j = 0; j < m->segment_count; j++)
            if (!strcmp(m->rows[j].name, sha)) return true;
    }
    return false;
}

/* The file size behind an open stream, for the footer-located readers.
 * 0 means "cannot tell", which every caller treats as "no id". */
static uint64_t kv_file_size_fp(FILE *fp) {
    if (fseeko(fp, 0, SEEK_END) != 0) return 0;
    const long s = ftell(fp);
    return s > 0 ? (uint64_t)s : 0;
}

/* Retirement unlinks the state file but leaves the manifest header untouched
 * (the spec keeps the manifest on disk, reference-counted), and the loader
 * trusts that header -- so an inventory rebuilt from the disk resurrects the
 * state of a head whose state is gone, bytes that are no longer on disk.
 * Reconcile every state claim against the disk before the bill: a manifest
 * whose state file is absent stays in the inventory -- it is still the record of
 * a conversation, and eviction and the release test need to see it -- but its
 * state stops counting toward the bytes actually held.  This is what keeps
 * bytes_held honest across the rebuild that follows a retirement.
 * Corrected 2026-12-13 (G21). This comment used to say the cleared head "is still
 * a walk candidate, and a load of it misses and falls to the next head". That was
 * written when a load miss did fall through, and it stopped being true twice over:
 * an unreadable head ended the whole search until G20 was fixed (repo 1182894), and
 * once it was fixed the head still cost one of the caller's four attempts. Such a
 * head is now filtered out of the search by name at
 * ds4_kvstore_find_text_prefix_bound, and what stays here is the billing honesty. */
static void kv_cache_reconcile_states(ds4_kvstore *kc) {
    for (int i = 0; i < kc->len; i++) {
        ds4_kvstore_entry *e = &kc->entry[i];
        if (e->state_sha[0] && e->state_bytes) {
            char *sp = kv_segment_path(kc, e->state_sha);
            const int rc = access(sp, F_OK);
            free(sp);
            if (rc == 0) continue;   /* the state is on disk: the claim is true */
            if (e->checkpoint_bytes >= e->state_bytes)
                e->checkpoint_bytes -= e->state_bytes;
            e->state_bytes = 0;
            e->state_sha[0] = '\0';
        }
        /* M26.9 (docs §19), the same honesty for the ranges. A manifest whose state is
         * gone can never load, so a range that is no longer on disk behind it is not a
         * fallback and not a debt -- it is bytes the bill should stop carrying. Measured
         * on the live store 2026-12-02: 169 such heads still claimed 80.88 GiB. A
         * manifest that still HAS its state is left alone on purpose: there a missing
         * range is a hard load miss, and quietly shortening the coverage list would
         * turn a miss into a resume with a hole in the rows. */
        if (e->state_sha[0] || e->segment_count == 0) continue;
        int keep = 0;
        for (int j = 0; j < e->segment_count; j++) {
            ds4_kvstore_segment r = e->rows[j];
            char *rp = kv_segment_path(kc, r.name);
            const int gone = access(rp, F_OK) != 0;
            free(rp);
            if (gone) continue;      /* the claim leaves with the file */
            e->rows[keep++] = r;
        }
        e->segment_count = keep;
    }
}

/* The lineage tree of the inventory (design §14, docs §22): a manifest names its
 * parent in its own header (layout_flags bit 0, parent_sha, parent_tokens,
 * parent_ids_digest), and the claim was verified at store time against the
 * parent's own ids_digest.  An edge is therefore a child whose header names a
 * parent present in the inventory, with the same model, context and frame, the
 * parent's token count equal to parent_tokens, and the two digests equal -- the
 * predicate the donor claim used when the child was written (docs §22.2).
 * parent_tokens alone is written on a failed claim too, so it is not the edge.
 * Counts come from the inventory alone (no file reads) and are indexed in entry
 * order; the caller frees them. */
static uint32_t kv_sha_hash40(const char *sha) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < 40; i++) {
        h ^= (uint8_t)sha[i];
        h *= 16777619u;
    }
    return h;
}

static uint32_t *kv_tree_child_counts(const ds4_kvstore *kc) {
    uint32_t *counts = kv_xmalloc(((size_t)kc->len + 1u) * sizeof(*counts));
    memset(counts, 0, ((size_t)kc->len + 1u) * sizeof(*counts));
    const int n = kc->len;
    if (n < 2) return counts;
    int cap = 1;
    while (cap < n * 2) cap <<= 1;
    int *slots = kv_xmalloc((size_t)cap * sizeof(*slots));
    for (int i = 0; i < cap; i++) slots[i] = -1;
    const uint32_t mask = (uint32_t)(cap - 1);
    for (int i = 0; i < n; i++) {
        uint32_t p = kv_sha_hash40(kc->entry[i].sha) & mask;
        while (slots[p] >= 0) p = (p + 1u) & mask;
        slots[p] = i;
    }
    for (int c = 0; c < n; c++) {
        const ds4_kvstore_entry *child = &kc->entry[c];
        if (!(child->layout_flags & DS4_KVSTORE_LAYOUT_LINEAGE)) continue;
        if (child->ids_digest_kind != DS4_KVSTORE_IDS_DIGEST_SHA1_IDS ||
            !child->parent_sha[0] || child->parent_tokens == 0u) continue;
        uint32_t p = kv_sha_hash40(child->parent_sha) & mask;
        while (slots[p] >= 0) {
            const ds4_kvstore_entry *parent = &kc->entry[slots[p]];
            if (strcmp(parent->sha, child->parent_sha) == 0) {
                if (parent->ids_digest_kind == DS4_KVSTORE_IDS_DIGEST_SHA1_IDS &&
                    parent->tokens == child->parent_tokens &&
                    parent->model_id == child->model_id &&
                    parent->ctx_size == child->ctx_size &&
                    parent->frame_id == child->frame_id &&
                    memcmp(parent->ids_digest, child->parent_ids_digest, 20) == 0)
                    counts[slots[p]]++;
                break;
            }
            p = (p + 1u) & mask;
        }
    }
    free(slots);
    return counts;
}

/* The boot half of the retire rule (docs §18): a crash leaves the flags
 * unset, so a fresh process re-derives them from the disk before the first
 * eviction retires anything.  A manifest is superseded when a deeper manifest
 * in the same id group extends its key text -- a byte-prefix test, not a
 * depth test, so a forked branch's frontier keeps its state and still lands
 * on its own longest prefix.  A manifest without a readable id does not
 * group, and the rule never marks it. */
static void kv_cache_derive_superseded(ds4_kvstore *kc) {
    /* A ladder rung is never marked superseded (docs §21.2, owner ruling 2026-12-14: keep the
     * mid-prefill recovery, on a key a restore can reach). The frontier that extends it is
     * deeper, so the test below would mark every rung and unlink its state -- which is exactly
     * how the ladder used to be eaten from the shallow end: 197 same-key ancestors with 0
     * loadable, and a 677.8 s rebuild when a fork needed one. Rungs are protected from
     * retirement, not from eviction: when the store needs room the ordinary exit order still
     * takes them, and the standing price is the state segment each rung holds. */
    for (int i = 0; i < kc->len; i++) kc->entry[i].superseded = false;
    int n = 0;
    for (int i = 0; i < kc->len; i++)
        if (kc->entry[i].version == DS4_KVSTORE_VERSION_MANIFEST &&
            kc->entry[i].state_sha[0] && kc->entry[i].text_bytes > 0)
            n++;
    if (n < 2) return;
    uint8_t (*ids)[20] = kv_xmalloc((size_t)n * 20);
    char **texts = kv_xmalloc((size_t)n * sizeof(*texts));
    uint32_t *lens = kv_xmalloc((size_t)n * sizeof(*lens));
    int *idx = kv_xmalloc((size_t)n * sizeof(*idx));
    int m = 0;
    for (int i = 0; i < kc->len; i++) {
        ds4_kvstore_entry *e = &kc->entry[i];
        if (e->version != DS4_KVSTORE_VERSION_MANIFEST ||
            !e->state_sha[0] || e->text_bytes == 0) continue;
        FILE *fp = fopen(e->path, "rb");
        if (!fp) continue;
        uint32_t tb = 0;
        ds4_kvstore_entry hdr = {0};
        bool ok = ds4_kvstore_read_header(fp, &hdr, &tb) && tb == e->text_bytes;
        char *text = kv_xmalloc((size_t)tb + 1);
        if (ok) ok = fread(text, 1, tb, fp) == tb;
        uint8_t id[20] = {0};
        const uint64_t fsz = ok ? kv_file_size_fp(fp) : 0;
        if (ok) ok = ds4_kvstore_conv_id_section_read(fp, fsz, id);
        fclose(fp);
        if (!ok) { free(text); continue; }
        memcpy(ids[m], id, 20);
        texts[m] = text;
        lens[m] = tb;
        idx[m] = i;
        m++;
    }
    /* The tree rule (design §14): a manifest with a child in the lineage tree
     * keeps its state.  Retiring it would remove the spawn point under its
     * children -- a precomputed context root is exactly this node -- and the rule
     * is that a node leaves only with its whole subtree.  The byte-prefix predicate
     * still retires a leaf whose text a deeper head extends without a lineage edge
     * (the fallback donor case). */
    uint32_t *children = kv_tree_child_counts(kc);
    for (int a = 0; a < m; a++) {
        for (int b = a + 1; b < m; b++) {
            if (memcmp(ids[a], ids[b], 20) != 0) continue;
            const ds4_kvstore_entry *ei = &kc->entry[idx[a]];
            const ds4_kvstore_entry *ej = &kc->entry[idx[b]];
            if (ei->tokens > ej->tokens) {
                if (lens[b] <= lens[a] &&
                    memcmp(texts[b], texts[a], lens[b]) == 0 &&
                    kc->entry[idx[b]].reason != DS4_KVSTORE_REASON_CONTINUED &&
                    children[idx[b]] == 0u)
                    kc->entry[idx[b]].superseded = true;
            } else if (ej->tokens > ei->tokens) {
                if (lens[a] <= lens[b] &&
                    memcmp(texts[a], texts[b], lens[a]) == 0 &&
                    kc->entry[idx[a]].reason != DS4_KVSTORE_REASON_CONTINUED &&
                    children[idx[a]] == 0u)
                    kc->entry[idx[a]].superseded = true;
            }
        }
    }
    free(children);
    for (int a = 0; a < m; a++) free(texts[a]);
    free(ids);
    free(texts);
    free(lens);
    free(idx);
}

/* Retire one superseded manifest's state segment (docs §18): the only part
 * rewritten on every frontier write.  The manifest and every row range it
 * names stay on disk, still reference-counted (I-16); a request that lands on
 * the stateless head misses and the walk falls to the next candidate, which
 * is the accepted space-versus-speed trade.  Retiring is idempotent: the flag
 * clears with the unlink, and a second retirement frees nothing. */
/* Every path that does not free the state also clears the flag: the evict
 * pass must always make progress, and a flag the disk will not honor now is
 * re-derived at the next boot, so dropping it loses nothing. */
static uint64_t kv_manifest_retire_state(ds4_kvstore *kc, int i) {
    ds4_kvstore_entry *e = &kc->entry[i];
    if (!e->superseded || !e->state_sha[0]) return 0;

    if (kv_segment_named_by_other(kc, i, e->state_sha)) {
        e->superseded = false;
        return 0;
    }
    /* The disk decides: a manifest without a readable id does not group, and
     * the retire rule never touches it.  The id read is 52 bytes against a
     * 114 MiB unlink, so fail-closed is cheap. */
    FILE *fp = fopen(e->path, "rb");
    if (!fp) {
        e->superseded = false;
        return 0;
    }
    const uint64_t fsz = kv_file_size_fp(fp);
    uint8_t id[20] = {0};
    const bool has_id = fsz > 0 && ds4_kvstore_conv_id_section_read(fp, fsz, id);
    fclose(fp);
    if (!has_id) {
        e->superseded = false;
        return 0;
    }

    const uint64_t freed = e->state_bytes;
    char *sp = kv_segment_path(kc, e->state_sha);
    const int rc = unlink(sp);
    if (rc != 0 && errno != ENOENT) {
        kv_logf(kc, DS4_KVSTORE_LOG_WARNING,
                "%s: kv cache state kept file=%s error=%s",
                kv_log_name(kc), sp, strerror(errno));
        free(sp);
        e->superseded = false;
        return 0;
    }
    const bool gone_now = rc == 0;
    free(sp);
    e->state_sha[0] = '\0';
    e->state_bytes = 0;
    e->superseded = false;
    /* M26.9 (docs §19): the state is gone, so this head can never load again. Any
     * range that no surviving manifest names is therefore unreachable bytes, and the
     * store keeps them while it evicts whole checkpoints to make room. Measured on
     * the live store 2026-12-02 09:50: 169 of 351 manifests had no state and still
     * named 80.88 GiB of ranges nothing else named, in a store pinned at its 240 GiB
     * budget that had evicted 368 whole checkpoints the day before. A range another
     * manifest names stays on disk and stays claimed (I-16 unchanged), so the shared
     * prefix of the conversation still loads through its deepest head. A range whose
     * unlink fails keeps both its file and its claim: the bill must not lie. */
    uint64_t rows_freed = 0;
    int ranges_freed = 0;
    int keep = 0;
    for (int j = 0; j < e->segment_count; j++) {
        ds4_kvstore_segment r = e->rows[j];
        if (kv_segment_named_by_loadable_owner(kc, i, r.name)) {
            e->rows[keep++] = r;
            continue;
        }
        char *rp = kv_segment_path(kc, r.name);
        const int rrc = unlink(rp);
        free(rp);
        if (rrc == 0) {
            rows_freed += r.bytes;
            ranges_freed++;
            continue;                       /* the claim leaves with the file */
        }
        if (errno == ENOENT) {
            /* Nothing on disk behind the claim, so nothing to free and nothing to
             * bill. The index can name a range the carry rewrite replaced (the
             * donor's frontier range is rewritten under a new name and the old file
             * goes), and until now the retired head kept billing those bytes. */
            ranges_freed++;
            continue;
        }
        kv_logf(kc, DS4_KVSTORE_LOG_WARNING,
                "%s: kv cache range kept file=%s.kv error=%s",
                kv_log_name(kc), r.name, strerror(errno));
        e->rows[keep++] = r;                /* still on disk: keep the claim */
    }
    e->segment_count = keep;
    kv_cache_bill(kc);
    kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
            "%s: kv cache state retired tokens=%u hits=%u freed=%.2f MiB"
            " rows=%.2f MiB ranges=%d/%d",
            kv_log_name(kc), e->tokens, e->hits,
            (double)(gone_now ? freed : 0) / (1024.0 * 1024.0),
            (double)rows_freed / (1024.0 * 1024.0), ranges_freed, e->segment_count);
    return (gone_now ? freed : 0) + rows_freed;
}

/* M26.9, the backlog half. A head retired before this change (or by a crash) already
 * lost its state, so it can never load, and the ranges only it names are unreachable
 * bytes: the bill carries them, the room check counts them, and the store evicts whole
 * live checkpoints around them. Measured 2026-12-02 on the box: 169 such heads held
 * 80.88 GiB of exclusive ranges in a 240 GiB store. Free them once per pass; every
 * range another manifest names stays (I-16). */
static uint64_t kv_cache_free_unreachable(ds4_kvstore *kc) {
    uint64_t freed = 0;
    int ranges = 0;
    for (int i = 0; i < kc->len; i++) {
        ds4_kvstore_entry *e = &kc->entry[i];
        if (e->state_sha[0] || e->segment_count == 0) continue;   /* loadable, or nothing to do */
        int keep = 0;
        for (int j = 0; j < e->segment_count; j++) {
            ds4_kvstore_segment r = e->rows[j];
            if (kv_segment_named_by_loadable_owner(kc, i, r.name)) {
                e->rows[keep++] = r;
                continue;
            }
            char *rp = kv_segment_path(kc, r.name);
            const int rc = unlink(rp);
            free(rp);
            if (rc == 0) { freed += r.bytes; ranges++; continue; }
            if (errno == ENOENT) { ranges++; continue; }   /* already gone: drop the claim */
            kv_logf(kc, DS4_KVSTORE_LOG_WARNING,
                    "%s: kv cache range kept file=%s.kv error=%s",
                    kv_log_name(kc), r.name, strerror(errno));
            e->rows[keep++] = r;
        }
        e->segment_count = keep;
    }
    if (freed) kv_cache_bill(kc);
    if (ranges) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache ranges reclaimed ranges=%d freed=%.2f MiB",
                kv_log_name(kc), ranges, (double)freed / (1024.0 * 1024.0));
    }
    return freed;
}

/* A segment leaves the disk only when no manifest in the inventory names it.
 * `gone` is the manifest already unlinked and already taken out of the array, so
 * every name still in the inventory belongs to a checkpoint that survives.  A
 * segment that cannot be unlinked stays counted, which is the store's existing
 * behaviour for a failed unlink and keeps the budget honest. */
/* Returns the bytes this manifest actually took with it: the ranges and the state it
 * was the last to name. A segment another checkpoint still names is not freed and not
 * counted, and a failed unlink is not counted either -- the number is what left the
 * disk, which is the only thing the room check and the operator care about (§13 D-4). */
static uint64_t kv_manifest_drop_orphans(ds4_kvstore *kc, const ds4_kvstore_entry *gone) {
    uint64_t freed = 0;
    for (int i = 0; i < gone->segment_count; i++) {
        const char *sha = gone->rows[i].name;
        if (kv_segment_referenced(kc, sha)) continue;
        char *p = kv_segment_path(kc, sha);
        const int rc = unlink(p);
        if (rc == 0) freed += gone->rows[i].bytes;
        if (rc != 0 && errno != ENOENT)
            kv_logf(kc, DS4_KVSTORE_LOG_WARNING, "%s: kv cache segment kept file=%s error=%s",
                    kv_log_name(kc), p, strerror(errno));
        else
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE, "%s: kv cache segment freed tokens=%u file=%s",
                    kv_log_name(kc), gone->rows[i].row_end - gone->rows[i].row_start, p);
        free(p);
    }
    if (!gone->state_sha[0]) return freed;
    if (kv_segment_referenced(kc, gone->state_sha)) return freed;
    char *sp = kv_segment_path(kc, gone->state_sha);
    const int src = unlink(sp);
    if (src == 0) freed += gone->state_bytes;
    if (src != 0 && errno != ENOENT)
        kv_logf(kc, DS4_KVSTORE_LOG_WARNING, "%s: kv cache segment kept file=%s error=%s",
                kv_log_name(kc), sp, strerror(errno));
    free(sp);
    return freed;
}

bool ds4_kvstore_read_header(FILE *fp, ds4_kvstore_entry *e,
                             uint32_t *text_bytes) {
    return kv_read_header_impl(fp, e, text_bytes, NULL);
}

/* index is non-NULL only for the inventory path, which is the one that has to know
 * what a manifest points at.  A version-3 envelope is a manifest: header, key text,
 * then the segment index whose length the payload_bytes field carries. */
static bool kv_read_header_impl(FILE *fp, ds4_kvstore_entry *e,
                                uint32_t *text_bytes, ds4_kvstore_entry *index) {
    uint8_t h[DS4_KVSTORE_FIXED_HEADER];
    if (fread(h, 1, sizeof(h), fp) != sizeof(h)) return false;
    if (h[0] != KV_CACHE_MAGIC0 || h[1] != KV_CACHE_MAGIC1 ||
        h[2] != KV_CACHE_MAGIC2 ||
        (h[3] != KV_CACHE_VERSION && h[3] != DS4_KVSTORE_VERSION_MANIFEST)) return false;
    if (h[20] != KV_CACHE_PAYLOAD_ABI) return false;
    e->quant_bits = h[4];
    e->version = h[3];
    e->reason = h[5] <= DS4_KVSTORE_REASON_NEAR_TAIL ? h[5] :
                DS4_KVSTORE_REASON_UNKNOWN;
    e->frame_id = (uint32_t)h[21] | ((uint32_t)h[22] << 8) | ((uint32_t)h[23] << 16);
    e->ext_flags = h[6];
    e->model_id = h[7];
    e->tokens = ds4_kvstore_le_get32(h + 8);
    e->hits = ds4_kvstore_le_get32(h + 12);
    e->ctx_size = ds4_kvstore_le_get32(h + 16);
    e->created_at = kv_le_get64(h + 24);
    e->last_used = kv_le_get64(h + 32);
    e->payload_bytes = kv_le_get64(h + 40);
    /* v4 (docs §3): the header names its own size, the reserved space is required
     * zero, and the lineage fields are read into the entry so a donor claim is
     * checked from the inventory without touching the file again. */
    if (kv_le_get16(h + 48) != (uint16_t)DS4_KVSTORE_HEADER_BYTES) return false;
    const uint16_t layout_flags = kv_le_get16(h + 50);
    if (layout_flags & (uint16_t)~DS4_KVSTORE_LAYOUT_LINEAGE) return false;
    if (ds4_kvstore_le_get32(h + 60) != 0u) return false;
    for (unsigned i = 148; i < DS4_KVSTORE_FIXED_HEADER; i++) if (h[i] != 0u) return false;
    const uint32_t digest_kind = ds4_kvstore_le_get32(h + 56);
    if (digest_kind != DS4_KVSTORE_IDS_DIGEST_NONE &&
        digest_kind != DS4_KVSTORE_IDS_DIGEST_SHA1_IDS) return false;
    e->layout_flags = layout_flags;
    e->parent_tokens = ds4_kvstore_le_get32(h + 52);
    e->ids_digest_kind = digest_kind;
    memcpy(e->parent_sha, h + 64, 40);
    e->parent_sha[40] = '\0';
    memcpy(e->parent_ids_digest, h + 108, 20);
    memcpy(e->ids_digest, h + 128, 20);
    if (layout_flags & DS4_KVSTORE_LAYOUT_LINEAGE) {
        if (digest_kind != DS4_KVSTORE_IDS_DIGEST_SHA1_IDS || e->parent_tokens == 0u ||
            !kv_hex40(e->parent_sha)) return false;
    } else if (e->parent_sha[0] != '\0') {
        return false;
    }
    uint8_t tb[4];
    if (fread(tb, 1, sizeof(tb), fp) != sizeof(tb)) return false;
    *text_bytes = ds4_kvstore_le_get32(tb);
    e->text_bytes = *text_bytes;
    if (h[3] == DS4_KVSTORE_VERSION_MANIFEST) {
        /* payload_bytes keeps the index length: the size proof below, the trailer
         * offset and ds4_kvstore_touch_file all read that field, and for a
         * manifest the bytes that follow the text are exactly the index. */
        e->index_bytes = e->payload_bytes;
        if (!index) return e->tokens != 0 && ds4_kvstore_quant_bits_supported(e->quant_bits);
        /* The header reader stopped after the text length; the index sits behind
         * the key text itself. */
        if (fseeko(fp, (off_t)(DS4_KVSTORE_FIXED_HEADER + 4ull + e->text_bytes),
                   SEEK_SET) != 0)
            return false;
        if (!kv_manifest_read_index(fp, index, e->index_bytes)) return false;
    }
    return e->tokens != 0 && ds4_kvstore_quant_bits_supported(e->quant_bits);
}

bool ds4_kvstore_read_entry_file(const char *path, const char sha[41],
                                 ds4_kvstore_entry *out) {
    struct stat st;
    if (stat(path, &st) != 0 ||
        st.st_size < (off_t)(DS4_KVSTORE_FIXED_HEADER + 4))
        return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    ds4_kvstore_entry e = {0};
    uint32_t text_bytes = 0;
    /* The index is read into the same entry: a manifest's own bytes are tiny and
     * only its segments are large, so one pass over the header is enough. */
    bool ok = kv_read_header_impl(fp, &e, &text_bytes, &e);
    fclose(fp);
    if (!ok) return false;
    const uint64_t fixed = DS4_KVSTORE_FIXED_HEADER + 4ull;
    if (UINT64_MAX - fixed < (uint64_t)text_bytes ||
        UINT64_MAX - fixed - (uint64_t)text_bytes < e.payload_bytes)
        return false;
    const uint64_t expected = fixed + (uint64_t)text_bytes + e.payload_bytes;
    if ((uint64_t)st.st_size < expected) return false;
    memcpy(e.sha, sha, 41);
    e.path = kv_xstrdup(path);
    /* file_size is what this store owns.  On its own a manifest is billed at its
     * whole checkpoint, because its segments are its payload; once the inventory
     * is complete kv_cache_bill narrows that to the parts no other manifest
     * names, so the store's total is the bytes actually on disk. */
    e.file_size = e.checkpoint_bytes ? e.checkpoint_bytes : (uint64_t)st.st_size;
    e.st_size = (uint64_t)st.st_size;
    *out = e;
    return true;
}

/* The retire rule's flag (docs §18) is process state, not a file field: a
 * rebuild reads it back cold, so whatever this process set must cross every
 * inventory rebuild.  Both rebuild paths -- kv_cache_refresh and
 * kv_cache_refresh_checked -- take the snapshot before the clear and give it
 * back after the push loop; a flag the disk will not honor is dropped by the
 * retire primitive itself, so the snapshot never hides a stale one. */
static char *kv_superseded_take(const ds4_kvstore *kc, int *n_out) {
    *n_out = 0;
    for (int i = 0; i < kc->len; i++)
        if (kc->entry[i].superseded) (*n_out)++;
    char *buf = *n_out ? kv_xmalloc((size_t)(*n_out) * DS4_KVSTORE_SEGMENT_NAME) : NULL;
    int j = 0;
    for (int i = 0; i < kc->len; i++)
        if (kc->entry[i].superseded)
            memcpy(buf + j++ * DS4_KVSTORE_SEGMENT_NAME,
                   kc->entry[i].sha, DS4_KVSTORE_SEGMENT_NAME);
    return buf;
}
static void kv_superseded_give(ds4_kvstore *kc, const char *buf, int n) {
    for (int i = 0; i < kc->len; i++)
        for (int j = 0; j < n; j++)
            if (!strcmp(kc->entry[i].sha, buf + j * DS4_KVSTORE_SEGMENT_NAME)) {
                kc->entry[i].superseded = true;
                break;
            }
    free((void *)buf);
}

static void kv_cache_refresh(ds4_kvstore *kc) {
    if (!kc->enabled) return;
    int marked = 0;
    char *kept = kv_superseded_take(kc, &marked);
    ds4_kvstore_clear(kc);
    DIR *d = opendir(kc->dir);
    if (!d) { free(kept); return; }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char sha[41];
        if (!ds4_kvstore_sha_hex_name(de->d_name, sha)) continue;
        char *path = ds4_kvstore_path_join(kc->dir, de->d_name);
        ds4_kvstore_entry e = {0};
        if (ds4_kvstore_read_entry_file(path, sha, &e)) kv_cache_push(kc, e);
        free(path);
    }
    closedir(d);
    kv_superseded_give(kc, kept, marked);
    /* A segment named by two manifests is one file, so the per-entry sizes the
     * scan produced double-count it.  Re-bill once the whole directory is known. */
    kv_cache_reconcile_states(kc);
    kv_cache_bill(kc);
}

bool ds4_kvstore_touch_file(const char *path, uint32_t hits) {
    /* Only the manifest is re-stamped.  A segment carries no header and no read
     * count of its own: the exit order ranks checkpoints, and a segment's fate
     * follows the manifests that name it, so a state file has nothing to record
     * and a row file is deliberately cold -- it was read as part of a checkpoint,
     * not as itself.  payload_bytes is the index length for a manifest, which is
     * what this rewrites, so the field keeps its own value rather than a payload
     * size the file no longer holds. */
    FILE *fp = fopen(path, "r+b");
    if (!fp) return false;
    ds4_kvstore_entry e = {0};
    uint32_t text_bytes = 0;
    bool ok = ds4_kvstore_read_header(fp, &e, &text_bytes);
    if (ok) {
        uint8_t h[DS4_KVSTORE_FIXED_HEADER];
        uint64_t now = (uint64_t)time(NULL);
        ds4_kvstore_fill_header(h, e.model_id, e.quant_bits, e.reason, e.ext_flags,
                                e.tokens, hits, e.ctx_size,
                                e.created_at, now, e.payload_bytes);
        kv_header_set_frame(h, e.frame_id); /* a touch rewrites the header; keep the frame */
        /* Keep the envelope version too.  Rewriting a manifest as version 2 keeps
         * its size proof true and quietly stops it from naming anything: the reader
         * would not look for an index, every segment it points at would look
         * unclaimed, and the next startup sweep would delete the checkpoint's
         * whole payload one file at a time. */
        h[3] = (uint8_t)e.version;
        /* fill_header memsets: the lineage fields are copied back from the entry
         * this touch just read, or the first load would erase the parent pointer
         * (docs §22). */
        kv_header_copy_lineage(h, &e);
        ok = fseek(fp, 0, SEEK_SET) == 0 &&
             fwrite(h, 1, sizeof(h), fp) == sizeof(h);
    }
    fclose(fp);
    return ok;
}

/* Exit order for the store: the checkpoint read back longest ago leaves first,
 * and at equal last-read time the one read fewer times leaves first.  The
 * caller evicts the lowest score, so the score is the last-read second, plus
 * one millisecond per recorded read.  The timestamp dominates and the read
 * count only breaks ties.
 *
 * This replaces three rules that the field showed to be inverted (2026-11-25,
 * a 240 GiB store with 380 MiB free): a supplementary (near-tail) frontier
 * scored 0.0 and therefore left before every ordinary checkpoint, while a
 * never-read anchor scored double and stayed.  That store held 168.8 GiB in
 * files nothing had ever read, and the frontier that had served three turns in
 * three minutes was already gone.  Age needs no decay constant, no hit floor
 * and no size term: an entry earns its place by being read, and the cheapest
 * way to keep the reads that matter is to drop the ones that never happened.
 *
 * An entry never read sorts by its creation time, which is the same statement
 * in weaker form: it has earned nothing yet.  `live`, `now` and `incoming` stay
 * in the signature because the callers and the engine's own test pass them. */
double ds4_kvstore_entry_eviction_score(
        const ds4_kvstore_entry *e,
        const ds4_tokens *live,
        uint64_t now,
        const ds4_kvstore_eviction_context *incoming) {
    (void)live;
    (void)now;
    (void)incoming;
    if (!e || e->file_size == 0) return 0.0;
    const uint64_t used_at = e->last_used ? e->last_used : e->created_at;
    return (double)used_at + (double)e->hits * 0.001;
}

/* Exit rank for the store, in the order the host asked for. The default is the
 * checkpoint read longest ago (ds4_kvstore_entry_eviction_score); with
 * --kv-cache-evict-order=write it is the checkpoint written longest ago, which
 * ignores reads entirely. Both are capacity-triggered: nothing here consults a
 * clock to decide *whether* to evict, only which entry leaves first. */
static double kv_evict_rank(const ds4_kvstore *kc, const ds4_kvstore_entry *e) {
    if (kc->opt.evict_write_oldest) return (double)e->created_at;
    return ds4_kvstore_entry_eviction_score(e, NULL, 0, NULL);
}


void ds4_kvstore_evict(ds4_kvstore *kc, const ds4_tokens *live,
                       uint64_t extra_bytes,
                       const ds4_kvstore_eviction_context *incoming) {
    (void)live;      /* the exit order is a store property, not a per-request one */
    (void)incoming;
    if (!kc->enabled || kc->budget_bytes == 0) return;
    if (extra_bytes > kc->budget_bytes) return;
    kv_cache_refresh(kc);
    /* The retire rule (docs §18) spends a superseded head's state segment
     * before the store evicts a whole manifest: the state is the cheapest
     * room in the directory, and the frontier's rows stay on disk.  A fresh
     * process derives the flags from the disk first, because a crash left
     * them unset. */
    if (kc->superseded_cold) {
        kv_cache_derive_superseded(kc);
        kc->superseded_cold = false;
    }
    /* M26.9: heads this build retired before the range half existed still hold the
     * ranges only they name. Spend them before evicting anything whole. */
    kv_cache_free_unreachable(kc);
    /* The lineage tree of the inventory (design §14).  Removal is subtree-aware:
     * a node leaves only with its whole subtree, so the retire loop never spends a
     * state that has a child, and the eviction loop picks among leaves -- a root
     * stays while any branch does and leaves last.  The counts ride every memmove
     * of the entry array below, so they name the same entries after a removal. */
    uint32_t *children = kv_tree_child_counts(kc);
    uint64_t total = kc->bytes_held;
    const uint64_t target = kc->budget_bytes - extra_bytes;
    while (total > target && kc->len > 0) {
        int victim = -1;
        double victim_score = 0;
        for (int i = 0; i < kc->len; i++) {
            const ds4_kvstore_entry *ce = &kc->entry[i];
            if (!ce->superseded || !ce->state_sha[0] || children[i] != 0u) continue;
            const double score = kv_evict_rank(kc, ce);
            if (victim < 0 || score < victim_score ||
                (score == victim_score &&
                 ce->state_bytes > kc->entry[victim].state_bytes)) {
                victim = i;
                victim_score = score;
            }
        }
        if (victim < 0) break;
        kv_manifest_retire_state(kc, victim);
        total = kc->bytes_held;
    }
    while (total > target && kc->len > 0) {
        int victim = -1;
        double victim_score = 0;
        for (int i = 0; i < kc->len; i++) {
            if (children[i] != 0u) continue;
            double score = kv_evict_rank(kc, &kc->entry[i]);
            if (victim < 0 || score < victim_score ||
                (score == victim_score &&
                 kc->entry[i].file_size > kc->entry[victim].file_size))
            {
                /* Equal standing means equal last-read time and equal reads.
                 * Among equals, the biggest file leaves first: one unlink buys
                 * the most room, and the choice stops depending on the order
                 * readdir happened to return. */
                victim = i;
                victim_score = score;
            }
        }
        /* A finite forest always has a leaf, so a parent with children cannot
         * starve the loop; if it somehow did, stopping beats looping forever. */
        if (victim < 0) break;
        ds4_kvstore_entry e = kc->entry[victim];
        if (unlink(e.path) == 0) {
            const bool manifest = e.segment_count || e.state_sha[0];
            /* The manifest's own bytes, from the file the unlink just removed. */
            const uint64_t manifest_bytes = e.st_size ? e.st_size : e.file_size;
            uint64_t seg_bytes = 0;
            /* Take the victim out of the inventory before releasing what it owned:
             * the bytes it held alone move to whoever still names them, and that
             * calculation must not see a manifest that is already gone. */
            memmove(kc->entry + victim, kc->entry + victim + 1,
                    (size_t)(kc->len - victim - 1) * sizeof(kc->entry[0]));
            kc->len--;
            memmove(children + victim, children + victim + 1,
                    (size_t)(kc->len - victim) * sizeof(children[0]));
            if (manifest) {
                seg_bytes = kv_manifest_drop_orphans(kc, &e);
                kv_cache_bill(kc);
                total = kc->bytes_held;
            } else if (total >= e.file_size) total -= e.file_size;
            else total = 0;
            /* D-4's other half, and the same lie in the other direction: this line
             * used to print the manifest's billed total as `size=` before anything it
             * owned was released, so it reported bytes that stayed on disk (shared
             * ranges) and said nothing about the gigabytes that actually left. The
             * number now adds up: what the directory lost is the manifest plus the
             * segments no other checkpoint named. */
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache evicted reason=disk-cache-full tokens=%u hits=%u"
                    " freed=%.2f MiB (manifest=%.2f MiB, segments=%.2f MiB) file=%s",
                    kv_log_name(kc),
                    e.tokens,
                    e.hits,
                    (double)(manifest_bytes + seg_bytes) / (1024.0 * 1024.0),
                    (double)manifest_bytes / (1024.0 * 1024.0),
                    (double)seg_bytes / (1024.0 * 1024.0),
                    e.path ? e.path : "?");
        } else {
            /* An eviction that cannot run destroys nothing: the file stays on the
             * disk, the loop stops, and the next inventory read picks the file up
             * again.  It leaves the index now because its bytes are still held and
             * the entry that owns them cannot be freed twice. */
            total = 0;
            memmove(kc->entry + victim, kc->entry + victim + 1,
                    (size_t)(kc->len - victim - 1) * sizeof(kc->entry[0]));
            kc->len--;
            memmove(children + victim, children + victim + 1,
                    (size_t)(kc->len - victim) * sizeof(children[0]));
        }
        ds4_kvstore_entry_free(&e);
    }
    free(children);
}

/* A file with no readable envelope, waiting for pass two to say whether a
 * surviving manifest names it. */
typedef struct {
    char sha[41];
    char *path;
    uint64_t bytes;
} kv_sweep_seg;

static int kv_sweep_name_cmp(const void *a, const void *b) {
    return memcmp(a, b, DS4_KVSTORE_SEGMENT_NAME - 1);
}

/* Two kinds of file live in the cache directory, and each is judged by its own
 * rule.
 *
 *   A manifest or a version-2 checkpoint carries this store's envelope.  A
 *   version, payload-ABI or provenance-frame mismatch means it can never be
 *   restored here, and while it sits in the directory it consumes real disk the
 *   store cannot see, because every budget and eviction sum walks the indexed
 *   entries and a header that fails to read keeps a file out of the index
 *   entirely (kv_cache_refresh pushes only on success).  Owner ruling
 *   2026-11-26: delete on ANY mismatch, newer or older, and sweep at startup
 *   only.  Startup only is not caution but correctness: a file being written has
 *   no valid header until its write completes, so sweeping during serving would
 *   unlink a live write out from under its own writer.  The frame digest carries
 *   the rope frame, the model, the routed-expert quantization and the context, so
 *   one comparison enforces all four.
 *
 *   A segment carries no envelope, only the bytes of one state or one row range.
 *   It survives this sweep when a manifest that survives the sweep names it.  An
 *   unclaimed segment is what a crash leaves behind between writing a segment and
 *   publishing the manifest that names it, and nothing will read it again.  A
 *   foreign-frame manifest is deleted before its names are collected, so its
 *   segments are orphaned by the same rule that removed the manifest.
 *
 * Returns files removed. */
static int kv_cache_sweep_version(ds4_kvstore *kc, uint64_t *freed) {
    DIR *d = opendir(kc->dir);
    if (!d) return 0;
    int removed = 0, kept = 0, would = 0;
    int n_short = 0, n_magic = 0, n_version = 0, n_abi = 0, n_frame = 0, n_index = 0;
    int n_segment = 0, n_orphan = 0, n_kind = 0;
    struct dirent *de;
    uint8_t h[DS4_KVSTORE_FIXED_HEADER];

    /* What pass one decides about a manifest, pass two needs: the segment names a
     * surviving checkpoint still points at. */
    char *names = NULL;
    size_t names_n = 0, names_cap = 0;
    /* Segment candidates: files with no readable envelope, judged after the
     * manifests are known. */
    kv_sweep_seg *segs = NULL;
    size_t segs_n = 0, segs_cap = 0;

    while ((de = readdir(d)) != NULL) {
        char sha[41];
        if (!ds4_kvstore_sha_hex_name(de->d_name, sha)) continue;
        char *path = ds4_kvstore_path_join(kc->dir, de->d_name);
        struct stat st;
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) { free(path); continue; }
        size_t got = 0;
        FILE *fp = fopen(path, "rb");
        if (fp) { got = fread(h, 1, sizeof(h), fp); fclose(fp); }
        const bool envelope = got == sizeof(h) && h[0] == KV_CACHE_MAGIC0 &&
                              h[1] == KV_CACHE_MAGIC1 && h[2] == KV_CACHE_MAGIC2;
        if (!envelope) {
            if (got < sizeof(h)) n_short++;
            else n_magic++;
            if (segs_n == segs_cap) {
                segs_cap = segs_cap ? segs_cap * 2 : 64;
                segs = kv_xrealloc(segs, segs_cap * sizeof(*segs));
            }
            memcpy(segs[segs_n].sha, sha, 41);
            segs[segs_n].path = path;
            segs[segs_n].bytes = (uint64_t)st.st_size;
            segs_n++;
            continue;
        }
        const char *why = NULL;
        /* Two envelopes are restorable by this build: version 3 is a manifest (the
         * Qwen4 compartment layout) and version 2 is one whole payload.  Version 2 is
         * written again for every family that has no compartment layout -- measured
         * 2026-12-15 on DeepSeek V4.1 Flash at 1M: the engine reports state=0, so the
         * compartment writer skipped every store and the model held no checkpoint at
         * all; the server falls back to the whole-payload writer for those families.
         * The payload ABI and frame checks below still remove a file from the
         * pre-compartment store -- that was the 2026-11-29 wipe's real effect -- and
         * the key-kind check still removes the retired kind. */
        if (h[3] != (uint8_t)DS4_KVSTORE_VERSION_MANIFEST &&
            h[3] != (uint8_t)KV_CACHE_VERSION) { why = "version"; n_version++; }
        else if (h[20] != (uint8_t)KV_CACHE_PAYLOAD_ABI) { why = "payload-abi"; n_abi++; }
        else if (((uint32_t)h[21] | ((uint32_t)h[22] << 8) | ((uint32_t)h[23] << 16)) !=
                 (kc->frame_id & 0xffffffu)) { why = "frame"; n_frame++; }
        /* The single-kind rule, removal half (docs §21, owner ruling 2026-12-14: the old
         * kind is decommissioned, not merely ignored).  A checkpoint keyed by the server's
         * own decode cannot serve a restore -- the search does not offer it -- and it holds
         * bytes the one kind needs: measured on the live 512k store, 66 such manifests held
         * 84 row ranges and 66 state segments nothing else named, 13.54 GiB of a 240 GiB
         * store.  Deciding it here, at startup, is the same rule that already removes a
         * header this build can never load, and pass two below is what frees its segments: a
         * manifest judged here contributes no names, so a segment no surviving checkpoint
         * names is unlinked by the orphan rule and a segment a frontier also names stays. */
        else if (!ds4_kvstore_key_is_client_replay(h[6])) { why = "retired-key-kind"; n_kind++; }
        ds4_kvstore_entry e = {0};
        /* Only a manifest is read further: it is the one envelope that names other
         * files, and pass two needs those names.  A version-2 checkpoint's body is
         * nobody else's business, and an index that will not parse is a checkpoint
         * that can never resume anything, so it goes. */
        if (!why && h[3] == (uint8_t)DS4_KVSTORE_VERSION_MANIFEST &&
            !ds4_kvstore_read_entry_file(path, sha, &e)) { why = "index"; n_index++; }
        if (!why && e.version == DS4_KVSTORE_VERSION_MANIFEST) {
            const size_t add = (size_t)e.segment_count + (e.state_sha[0] ? 1u : 0u);
            if (names_n + add > names_cap) {
                names_cap = (names_n + add) * 2;
                names = kv_xrealloc(names, names_cap * DS4_KVSTORE_SEGMENT_NAME);
            }
            if (e.state_sha[0])
                memcpy(names + names_n++ * DS4_KVSTORE_SEGMENT_NAME, e.state_sha,
                       DS4_KVSTORE_SEGMENT_NAME);
            for (int i = 0; i < e.segment_count; i++)
                memcpy(names + names_n++ * DS4_KVSTORE_SEGMENT_NAME, e.rows[i].name,
                       DS4_KVSTORE_SEGMENT_NAME);
        }
        ds4_kvstore_entry_free(&e);
        if (!why) { kept++; free(path); continue; }
        if (!kc->sweep_enforce) {
            would++;
            *freed += (uint64_t)st.st_size;
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache sweep would remove reason=%s file=%s size=%.2f MiB",
                    kv_log_name(kc), why, path, (double)st.st_size / (1024.0 * 1024.0));
            free(path); continue;
        }
        if (unlink(path) == 0) {
            removed++;
            *freed += (uint64_t)st.st_size;
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache sweep removed reason=%s file=%s size=%.2f MiB",
                    kv_log_name(kc), why, path, (double)st.st_size / (1024.0 * 1024.0));
        } else {
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache sweep FAILED to remove reason=%s file=%s: %s",
                    kv_log_name(kc), why, path, strerror(errno));
        }
        free(path);
    }
    closedir(d);

    /* Pass two: a file with no envelope is this build's segment only if a
     * checkpoint above still names it. */
    if (names_n > 1)
        qsort(names, names_n, DS4_KVSTORE_SEGMENT_NAME, kv_sweep_name_cmp);
    for (size_t i = 0; i < segs_n; i++) {
        const bool claimed = names_n > 0 &&
            bsearch(segs[i].sha, names, names_n, DS4_KVSTORE_SEGMENT_NAME,
                    kv_sweep_name_cmp) != NULL;
        if (claimed) { n_segment++; free(segs[i].path); continue; }
        n_orphan++;
        if (!kc->sweep_enforce) {
            would++;
            *freed += segs[i].bytes;
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache sweep would remove reason=segment-orphan file=%s size=%.2f MiB",
                    kv_log_name(kc), segs[i].path, (double)segs[i].bytes / (1024.0 * 1024.0));
            free(segs[i].path); continue;
        }
        if (unlink(segs[i].path) == 0) {
            removed++;
            *freed += segs[i].bytes;
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache sweep removed reason=segment-orphan file=%s size=%.2f MiB",
                    kv_log_name(kc), segs[i].path, (double)segs[i].bytes / (1024.0 * 1024.0));
        } else {
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache sweep FAILED to remove reason=segment-orphan file=%s: %s",
                    kv_log_name(kc), segs[i].path, strerror(errno));
        }
        free(segs[i].path);
    }
    free(segs);
    free(names);
    kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
            "%s: kv cache sweep dir=%s mode=%s version=%u payload_abi=%u frame=%06x removed=%d would_remove=%d kept=%d segments=%d orphan_segments=%d freed=%llu bytes (%.2f GiB) (unreadable=%d bad-magic=%d version=%d payload-abi=%d frame=%d index=%d retired-key-kind=%d)",
            kv_log_name(kc), kc->dir, kc->sweep_enforce ? "enforce" : "report-only",
            (unsigned)DS4_KVSTORE_VERSION_MANIFEST,
            (unsigned)KV_CACHE_PAYLOAD_ABI, (unsigned)(kc->frame_id & 0xffffffu), removed, would, kept,
            n_segment, n_orphan,
            (unsigned long long)*freed,
            (double)*freed / (1024.0 * 1024.0 * 1024.0),
            n_short, n_magic, n_version, n_abi, n_frame, n_index, n_kind);
    return removed;
}

bool ds4_kvstore_open(ds4_kvstore *kc, const char *dir, uint64_t budget_mb,
                      bool sweep_enforce, ds4_kvstore_options opt,
                      const char *log_name,
                      void (*log)(void *ud, ds4_kvstore_log_type type, const char *msg),
                      void *log_ud) {
    memset(kc, 0, sizeof(*kc));
    if (!dir) return false;
    kc->log_name = log_name;
    kc->log = log;
    kc->log_ud = log_ud;
    if (!kv_mkdir_p(dir)) {
        kv_logf(kc, DS4_KVSTORE_LOG_DEFAULT,
                "%s: failed to create KV cache directory %s: %s",
                kv_log_name(kc), dir, strerror(errno));
        return false;
    }
    kc->enabled = true;
    kc->dir = kv_xstrdup(dir);
    if (budget_mb == 0) budget_mb = DS4_KVSTORE_DEFAULT_MB;
    kc->budget_bytes = budget_mb * 1024ull * 1024ull;
    kc->sweep_enforce = sweep_enforce;
    kc->superseded_cold = true;
    kc->opt = opt;
    /* Both of these land before the sweep: the sweep is the one that judges the
     * frame, so it has to run knowing which frame this process speaks. */
    kc->frame_id = opt.frame_id & 0xffffffu;
    /* Sweep before the first eviction pass, so bytes reclaimed from files this
     * build can never restore are already off the disk when the budget is applied. */
    uint64_t sweep_freed = 0;
    kv_cache_sweep_version(kc, &sweep_freed);
    ds4_kvstore_evict(kc, NULL, 0, NULL);
    kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
            "%s: KV disk cache %s (budget=%llu MiB, frame=%06x, sweep=%s, min=%d, cold_max=%d, continued=%d, trim=%d, align=%d, evict=%s)",
            kv_log_name(kc),
            kc->dir,
            (unsigned long long)(kc->budget_bytes / (1024ull * 1024ull)),
            (unsigned)(kc->frame_id & 0xffffffu),
            sweep_enforce ? "enforce" : "report-only",
            kc->opt.min_tokens,
            kc->opt.cold_max_tokens,
            kc->opt.continued_interval_tokens,
            kc->opt.boundary_trim_tokens,
            kc->opt.boundary_align_tokens,
            kc->opt.evict_write_oldest ? "write" : "read");
    return true;
}

void ds4_kvstore_close(ds4_kvstore *kc) {
    ds4_kvstore_clear(kc);
    free(kc->dir);
    memset(kc, 0, sizeof(*kc));
}

char *ds4_kvstore_render_tokens_text(ds4_engine *engine,
                                     const ds4_tokens *tokens,
                                     size_t *out_len) {
    kv_buf b = {0};
    for (int i = 0; i < tokens->len; i++) {
        size_t len = 0;
        char *piece = ds4_token_text(engine, tokens->v[i], &len);
        kv_buf_append(&b, piece, len);
        free(piece);
    }
    if (out_len) *out_len = b.len;
    return kv_buf_take(&b);
}

bool ds4_kvstore_byte_prefix_match(const char *text, size_t text_len,
                                   const char *prefix, size_t prefix_len) {
    return prefix_len <= text_len &&
           (prefix_len == 0 || memcmp(text, prefix, prefix_len) == 0);
}

int ds4_kvstore_token_text_prefix_tokens(ds4_engine *engine,
                                         const ds4_tokens *stored,
                                         const char *prompt_text,
                                         size_t *bytes_out) {
    if (bytes_out) *bytes_out = 0;
    if (!engine || !stored || !prompt_text || stored->len <= 0) return 0;
    const size_t plen = strlen(prompt_text);
    size_t off = 0;
    int agree = 0;
    for (int i = 0; i < stored->len; i++) {
        size_t n = 0;
        char *piece = ds4_token_text(engine, stored->v[i], &n);
        if (!piece) break;
        const bool bad = off + n > plen ||
                         (n != 0 && memcmp(piece, prompt_text + off, n) != 0);
        free(piece);
        if (bad) break;
        off += n;
        agree++;
    }
    if (bytes_out) *bytes_out = off;
    return agree;
}

bool ds4_kvstore_token_text_prefix_agrees(ds4_engine *engine,
                                          const ds4_tokens *stored,
                                          const char *prompt_text) {
    size_t off = 0;
    const int agree = ds4_kvstore_token_text_prefix_tokens(engine, stored, prompt_text, &off);
    return stored && stored->len > 0 && agree == stored->len && off > 0;
}

size_t ds4_kvstore_text_suffix_offset(const char *cached_text, const char *prompt_text,
                                      size_t prefix_bytes, uint8_t ext_flags,
                                      const ds4_tokens *exact_prefix,
                                      int eos_token, bool is_qwen) {
    /* Old Qwen tool-visible keys omitted EOS even when the exact payload had
     * already committed it. Skip only that duplicated incoming boundary. Keys
     * and payloads without committed EOS retain their original suffix. */
    const char *end = "</tool_call>", *eos = "<|im_end|>";
    if (!is_qwen || !(ext_flags & DS4_KVSTORE_EXT_THINKING_VISIBLE) ||
        !exact_prefix || exact_prefix->len <= 0 || eos_token < 0 ||
        exact_prefix->v[exact_prefix->len - 1] != eos_token ||
        strncmp(prompt_text + prefix_bytes, eos, strlen(eos))) return prefix_bytes;
    size_t n = prefix_bytes;
    while (n && isspace((unsigned char)cached_text[n - 1])) n--;
    if (n >= strlen(end) && !memcmp(cached_text + n - strlen(end), end, strlen(end)))
        return prefix_bytes + strlen(eos);
    return prefix_bytes;
}

void ds4_kvstore_tokens_copy_prefix(ds4_tokens *dst, const ds4_tokens *src, int n) {
    dst->len = 0;
    if (!src) return;
    if (n > src->len) n = src->len;
    for (int i = 0; i < n; i++) ds4_tokens_push(dst, src->v[i]);
}

static void tokens_append(ds4_tokens *dst, const ds4_tokens *src) {
    if (!dst || !src) return;
    for (int i = 0; i < src->len; i++) ds4_tokens_push(dst, src->v[i]);
}

void ds4_kvstore_build_prompt_from_exact_prefix_and_text_suffix(
        ds4_engine *engine,
        const ds4_tokens *exact_prefix,
        const char *prompt_text,
        const ds4_prompt_segment *segs,
        uint32_t seg_count,
        size_t suffix_off,
        ds4_tokens *out) {
    ds4_tokens_copy(out, exact_prefix);

    ds4_tokens suffix = {0};
    /* The suffix may start with DS4 chat markers, so the default is the
     * rendered-chat tokenizer, not plain text BPE -- except for the Qwen4-35B
     * protocol, whose renderer tokenized the prompt segment-wise and recorded
     * its boundaries: a suffix tokenized whole-text merges across a boundary
     * the renderer kept apart (gap G38). */
    if (segs && seg_count > 0u && prompt_text)
        ds4_tokenize_segmented(engine, prompt_text, segs, seg_count, suffix_off, &suffix);
    else
        ds4_tokenize_rendered_chat(engine, prompt_text ? prompt_text + suffix_off : "", &suffix);
    tokens_append(out, &suffix);
    ds4_tokens_free(&suffix);
}

/* Tokenize prompt_text[from, to) into `prompt`.  The window is copied because
 * the tokenizer takes a NUL-terminated string. */
static void kv_tokenize_window(ds4_engine *engine, const char *prompt_text,
                               size_t from, size_t to, ds4_tokens *prompt) {
    if (to <= from) return;
    char *text = kv_xmalloc(to - from + 1);
    memcpy(text, prompt_text + from, to - from);
    text[to - from] = '\0';
    ds4_tokenize_rendered_chat(engine, text, prompt);
    free(text);
}

bool ds4_kvstore_build_prompt_with_vision_suffix(
        ds4_engine *engine,
        const ds4_tokens *exact_prefix,
        const char *prompt_text,
        size_t suffix_off,
        ds4_kvstore_vision_tail *tail,
        ds4_tokens *out) {
    if (!prompt_text || !tail || !tail->images || tail->count < 0) return false;
    const size_t total = strlen(prompt_text);
    if (suffix_off > total) return false;

    ds4_tokens prompt = {0};
    ds4_tokens_copy(&prompt, exact_prefix);
    size_t cursor = suffix_off;
    bool ok = true;
    for (int i = 0; i < tail->count; i++) {
        ds4_kvstore_vision_tail_image *im = &tail->images[i];
        im->in_tail = false;
        im->ok = false;
        im->new_start = 0;
        /* Inside the payload: those rows are already in the session at the
         * position the trailer identity was verified against. */
        if (im->marker_off < suffix_off) continue;
        if (im->marker_off < cursor || im->marker_bytes == 0 ||
            im->marker_off + im->marker_bytes > total || !im->source)
            { ok = false; break; }
        /* Literal text must not impersonate an image: the key masked exactly
         * this run to \036, so anything else means the offsets and the text
         * disagree and the rebuild would splice rows into the wrong place. */
        for (size_t b = 0; b < im->marker_bytes; b++) {
            if (prompt_text[im->marker_off + b] != '\036') { ok = false; break; }
        }
        if (!ok) break;
        kv_tokenize_window(engine, prompt_text, cursor, im->marker_off, &prompt);
        const size_t bs = im->block_start;
        const size_t rows = im->block_rows;
        /* The span records the first pad, so the tail carries the full vision
         * block: the token before it, the rows, and the closing token.  Same
         * shape the live tier splices (build_live_prompt_suffix). */
        if (bs < 1 || bs + rows >= (size_t)im->source->len) { ok = false; break; }
        ds4_tokens_push(&prompt, im->source->v[bs - 1]);
        im->new_start = (size_t)prompt.len;
        for (size_t p = bs; p <= bs + rows; p++) ds4_tokens_push(&prompt, im->source->v[p]);
        im->in_tail = true;
        im->ok = true;
        cursor = im->marker_off + im->marker_bytes;
    }
    if (ok) kv_tokenize_window(engine, prompt_text, cursor, total, &prompt);
    if (!ok) {
        for (int i = 0; i < tail->count; i++) {
            tail->images[i].in_tail = false;
            tail->images[i].ok = false;
        }
        ds4_tokens_free(&prompt);
        return false;
    }
    ds4_tokens_free(out);
    *out = prompt;
    return true;
}

int ds4_kvstore_store_len(const ds4_kvstore *kc, int tokens) {
    const int trim = kc->opt.boundary_trim_tokens;
    const int align = kc->opt.boundary_align_tokens;
    if (tokens > kc->opt.min_tokens + trim) {
        int stable = tokens - trim;
        if (align > 0) stable -= stable % align;
        if (stable >= kc->opt.min_tokens) return stable;
    }
    return tokens;
}

int ds4_kvstore_chat_anchor_pos(const ds4_kvstore *kc,
                                const ds4_tokens *prompt,
                                int user_token_id,
                                int assistant_token_id) {
    if (!prompt || user_token_id < 0 || assistant_token_id < 0) return -1;

    /* Cold checkpoints maximize reuse across independent agent sessions.  The
     * stable rendered chat prefix is everything before the user message that
     * asks this specific task.  Some clients put stable user-role scaffolding
     * first, so use the last user marker before the first assistant marker. */
    int last_user = -1;
    for (int i = 0; i < prompt->len; i++) {
        const int token = prompt->v[i];
        if (token == assistant_token_id) break;
        if (token == user_token_id) last_user = i;
    }
    return last_user >= kc->opt.min_tokens ? last_user : -1;
}

static int kv_cache_continued_step(const ds4_kvstore *kc) {
    if (!kc->enabled || kc->opt.continued_interval_tokens <= 0) return 0;
    int step = kc->opt.continued_interval_tokens;
    const int align = kc->opt.boundary_align_tokens;
    if (align > 0) {
        step = ((step + align - 1) / align) * align;
        if (step <= 0) step = align;
    }
    return step;
}

int ds4_kvstore_continued_store_target(const ds4_kvstore *kc, int live_tokens) {
    const int step = kv_cache_continued_step(kc);
    if (step <= 0) return 0;
    if (live_tokens < kc->opt.min_tokens) return 0;
    /* The boundary is the TRIGGER, not the depth written.
     * Two facts, both measured. (1) The old rule required `live_tokens % step == 0`, and a
     * prefill reports its position only at chunk boundaries: a run resuming from a checkpoint
     * at 219,836 tokens with an 8,192-token chunk is always congruent to 23,228 modulo 65,536,
     * so it never fired -- which is most runs, because resuming is the normal case (7 ladder
     * writes across a day of deep prefills). (2) Relaxing it to the boundary already passed then
     * asked the store for a depth the session is not at, and the store refused correctly:
     * `kv cache skipped tokens=327680 reason=continued because live checkpoint is at 349033`,
     * three times at 2026-12-14 09:36:14. The refusal is right -- the state segment is the
     * recurrent state AT the live frontier, and it cannot be captured at an earlier depth once
     * the session has moved past it. So: cross a boundary and the rung is written where the
     * session actually is. The parameter stays the ladder size: the rebuild distance is bounded
     * by one interval plus one prefill chunk. */
    const int64_t next = ((int64_t)(kc->continued_last_store_tokens / step) + 1) * step;
    if ((int64_t)live_tokens < next) return 0;
    return live_tokens;
}

void ds4_kvstore_note_store(ds4_kvstore *kc, int tokens) {
    if (tokens > kc->continued_last_store_tokens) {
        kc->continued_last_store_tokens = tokens;
    }
}

int ds4_kvstore_suppress_continued_store(ds4_kvstore *kc, int tokens) {
    if (ds4_kvstore_continued_store_target(kc, tokens) != tokens) return -1;
    int old = kc->continued_last_store_tokens;
    ds4_kvstore_note_store(kc, tokens);
    return old;
}

void ds4_kvstore_restore_suppressed_continued(ds4_kvstore *kc,
                                              int old_tokens,
                                              int suppressed_tokens) {
    if (old_tokens >= 0 && kc->continued_last_store_tokens == suppressed_tokens) {
        kc->continued_last_store_tokens = old_tokens;
    }
}

static bool kv_cache_file_size_bytes(uint64_t text_bytes,
                                     uint64_t payload_bytes,
                                     uint64_t trailer_bytes,
                                     uint64_t *file_bytes) {
    const uint64_t fixed = DS4_KVSTORE_FIXED_HEADER + 4ull;
    if (UINT64_MAX - fixed < text_bytes ||
        UINT64_MAX - fixed - text_bytes < payload_bytes ||
        UINT64_MAX - fixed - text_bytes - payload_bytes < trailer_bytes)
        return false;
    if (file_bytes) *file_bytes = fixed + text_bytes + payload_bytes + trailer_bytes;
    return true;
}

static bool kv_cache_budget_required(uint64_t file_bytes,
                                     uint64_t *required_bytes) {
    /* The serialized size is deterministic for one snapshot, including the
     * optional trailer.  Reserve 1% headroom so filesystem/accounting surprises
     * cannot produce a file that is immediately removed by the budget pass. */
    uint64_t slack = file_bytes / 100u;
    if (file_bytes % 100u) slack++;
    if (UINT64_MAX - file_bytes < slack) return false;
    if (required_bytes) *required_bytes = file_bytes + slack;
    return true;
}

bool ds4_kvstore_file_size_fits(const ds4_kvstore *kc,
                                uint64_t text_bytes,
                                uint64_t payload_bytes,
                                uint64_t trailer_bytes,
                                uint64_t *file_bytes_out,
                                uint64_t *required_bytes_out) {
    uint64_t file_bytes = 0;
    if (!kv_cache_file_size_bytes(text_bytes, payload_bytes, trailer_bytes,
                                  &file_bytes))
        return false;
    if (file_bytes_out) *file_bytes_out = file_bytes;
    if (!kc || kc->budget_bytes == 0) return true;
    uint64_t required = 0;
    if (!kv_cache_budget_required(file_bytes, &required)) return false;
    if (required_bytes_out) *required_bytes_out = required;
    return required <= kc->budget_bytes;
}

static bool kv_cache_file_text_matches(const char *path, const char sha[41],
                                       const char *text, size_t text_len) {
    if (text_len > UINT32_MAX) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;

    ds4_kvstore_entry hdr = {0};
    uint32_t text_bytes = 0;
    bool ok = ds4_kvstore_read_header(fp, &hdr, &text_bytes) &&
              text_bytes == (uint32_t)text_len;
    char *stored = NULL;
    if (ok) {
        stored = kv_xmalloc((size_t)text_bytes + 1);
        ok = fread(stored, 1, text_bytes, fp) == text_bytes;
    }
    fclose(fp);
    if (!ok) {
        free(stored);
        return false;
    }

    char stored_sha[41];
    ds4_kvstore_sha1_bytes_hex(stored, text_bytes, stored_sha);
    ok = !strcmp(stored_sha, sha) &&
         (text_len == 0 || memcmp(stored, text, text_len) == 0);
    free(stored);
    return ok;
}

static bool kv_cache_existing_compatible(ds4_kvstore *kc, const char *path,
                                         const char sha[41],
                                         const char *text, size_t text_len,
                                         int model_id, int quant_bits, int ctx_size) {
    /* quant_bits is no longer consulted: a file written under a different routed
     * quantization has a different frame id and the startup sweep already deleted
     * it, so there is nothing left for a load-time comparison to protect. */
    (void)quant_bits;
    if (access(path, F_OK) != 0) return false;
    ds4_kvstore_entry e = {0};
    if (!ds4_kvstore_read_entry_file(path, sha, &e)) return false;
    bool compatible = e.model_id == (uint8_t)model_id &&
                      e.ctx_size <= (uint32_t)ctx_size &&
                      kv_cache_file_text_matches(path, sha, text, text_len);
    ds4_kvstore_entry_free(&e);
    if (!compatible) {
        if (unlink(path) == 0) {
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache replaced incompatible file %s",
                    kv_log_name(kc), path);
        }
        return false;
    }
    return true;
}

static bool kv_trailer_serialized_size(const ds4_kvstore_trailer_hooks *hooks,
                                       const char *text,
                                       uint64_t *bytes_out) {
    if (bytes_out) *bytes_out = 0;
    if (!hooks || !hooks->serialized_size) return true;
    return hooks->serialized_size(hooks->ud, text, bytes_out);
}

static bool kv_trailer_write(const ds4_kvstore_trailer_hooks *hooks,
                             FILE *fp, const char *text,
                             uint64_t *written_bytes) {
    if (written_bytes) *written_bytes = 0;
    if (!hooks || !hooks->write) return true;
    return hooks->write(hooks->ud, fp, text, written_bytes);
}

static void kv_cache_rewrite_trailer(ds4_kvstore *kc, const char *path,
                                     const char *text,
                                     const ds4_kvstore_trailer_hooks *hooks) {
    uint64_t trailer_est = 0;
    if (!hooks || !hooks->write || !hooks->serialized_size ||
        !kv_trailer_serialized_size(hooks, text, &trailer_est) ||
        trailer_est == 0)
    {
        return;
    }
    FILE *fp = fopen(path, "r+b");
    if (!fp) return;
    ds4_kvstore_entry hdr = {0};
    uint32_t text_bytes = 0;
    bool ok = ds4_kvstore_read_header(fp, &hdr, &text_bytes);
    uint64_t end = DS4_KVSTORE_FIXED_HEADER + 4ull +
                   (uint64_t)text_bytes + hdr.payload_bytes;
    if (ok && end <= (uint64_t)INT64_MAX &&
        fseeko(fp, (off_t)end, SEEK_SET) == 0 &&
        ftruncate(fileno(fp), (off_t)end) == 0)
    {
        uint64_t ignored = 0;
        ok = kv_trailer_write(hooks, fp, text, &ignored) && fflush(fp) == 0;
        if (ok && ignored > 0) {
            uint8_t h[DS4_KVSTORE_FIXED_HEADER];
            uint64_t now = (uint64_t)time(NULL);
            ds4_kvstore_fill_header(h, hdr.model_id, hdr.quant_bits, hdr.reason,
                                    (uint8_t)(hdr.ext_flags | hooks->ext_flag |
                                              hooks->extra_ext_flags),
                                    hdr.tokens, hdr.hits, hdr.ctx_size,
                                    hdr.created_at, now, hdr.payload_bytes);
            kv_header_set_frame(h, hdr.frame_id); /* re-stamp: fill_header memsets */
            /* fill_header stamps the version-2 whole-payload envelope.  A manifest
             * has to keep version 3 here for the same reason ds4_kvstore_touch_file
             * restates it: the reader parses the segment index only when the version
             * byte says manifest, so a downgrade leaves the file's size proof true
             * and stops it naming anything -- every segment it points at reads as
             * unclaimed, and the store then refuses every write.  Field receipt:
             * file 87e57d6970d3, ver=2 on disk, re-stamped 2026-12-01 22:32, and
             * from 22:38:12 every frontier write printed
             * `kv cache segment unclaimed` + `the store inventory could not be
             * read` and the disk cache wrote nothing. */
            h[3] = (uint8_t)hdr.version;
            kv_header_copy_lineage(h, &hdr);
            ok = fseeko(fp, 0, SEEK_SET) == 0 &&
                 fwrite(h, 1, sizeof(h), fp) == sizeof(h) &&
                 fflush(fp) == 0;
        }
    }
    fclose(fp);
    (void)kc;
    (void)ok;
}

/* Supplementary storage: no ordinary entry is removed to
 * admit a tail. Published tails use at most one eighth of budget, capped at
 * 16 GiB per resident session, and at most two per session. Existing atomic
 * publication completes before pruning.
 * A replacement temporarily needs room for both old and new published files. */
/* The store's cap is only true if every byte in the directory is accounted for.
 * Two kinds of file are: a checkpoint this build can read, which enters the
 * inventory, and a segment a checkpoint in the same directory names, which is
 * billed through the manifest that points at it.  Anything else -- a truncated
 * write, a file from a store that never published, a foreign tool's leftover --
 * is a byte the budget cannot see, and the answer is to refuse the write rather
 * than publish over an inventory that lies. */
/* Recreate the store's own directory after someone removed it underneath a running
 * server.  Called only where the inventory walk failed with ENOENT -- see the call
 * site in kv_cache_refresh_checked.  ds4_kvstore_open makes this directory once
 * (:1551), so before this helper the only way back was a restart. */
static bool kv_cache_recreate_dir(ds4_kvstore *kc) {
    if (!kv_mkdir_p(kc->dir)) return false;
    kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
            "%s: kv cache store directory %s was missing; recreated empty",
            kv_log_name(kc), kc->dir);
    return true;
}

static bool kv_cache_refresh_checked(ds4_kvstore *kc) {
    kc->inventory_error[0] = '\0';
    #define KV_INV_FAIL(fmt, ...) do { \
        snprintf(kc->inventory_error, sizeof(kc->inventory_error), fmt, __VA_ARGS__); \
    } while (0)
    int marked = 0;
    char *kept = kv_superseded_take(kc, &marked);
    ds4_kvstore_clear(kc);
    DIR *dir = opendir(kc->dir);
    /* The directory is the store's own, and only ds4_kvstore_open made it, once, at
     * :1551.  Clearing the cache from outside -- the operator's `rm -rf
     * ~/.ds4/kv/<profile>` -- therefore stopped every checkpoint for the life of the
     * process: this opendir failure is the one inventory error the write path treats as
     * fatal (both writers refuse on it), and nothing but a restart put the path back.
     * Field receipt, 2026-12-14 from 20:40:21: `kv cache skipped … because the store
     * inventory could not be read (opendir …: No such file or directory)` on every
     * reason, and `prompt checkpoint not written reason=store-refused` under each one.
     *
     * Recreate on ENOENT only.  EACCES, EROFS and a stale mount are not this failure,
     * and answering them with mkdir would put a cache directory somewhere its owner did
     * not intend -- the existing fixture asserts the EACCES refusal for exactly that
     * reason.  The line prints rather than passing silently: an operator who deleted
     * the cache should see the store come back, and one who did not should see a
     * directory appear that nobody made. */
    if (!dir && errno == ENOENT && kv_cache_recreate_dir(kc)) dir = opendir(kc->dir);
    if (!dir) { KV_INV_FAIL("opendir %s: %s", kc->dir, strerror(errno)); return false; }
    bool ok = true;
    struct dirent *de;
    char *loose = NULL;        /* hex-named files with no envelope */
    size_t loose_n = 0, loose_cap = 0;
    for (;;) {
        errno = 0;
        de = readdir(dir);
        if (!de) {
            if (errno) { KV_INV_FAIL("readdir %s: %s", kc->dir, strerror(errno)); ok = false; }
            break;
        }
        char sha[41];
        if (!ds4_kvstore_sha_hex_name(de->d_name, sha)) continue;
        char *path = ds4_kvstore_path_join(kc->dir, de->d_name);
        ds4_kvstore_entry entry = {0};
        if (ds4_kvstore_read_entry_file(path, sha, &entry)) {
            kv_cache_push(kc, entry);
        } else {
            struct stat st;
            const bool readable = stat(path, &st) == 0;
            if (!readable) { KV_INV_FAIL("stat %s: %s", path, strerror(errno)); ok = false; }
            else if (loose_n == loose_cap) {
                loose_cap = loose_cap ? loose_cap * 2 : 16;
                loose = kv_xrealloc(loose, loose_cap * DS4_KVSTORE_SEGMENT_NAME);
            }
            if (readable && ok) memcpy(loose + loose_n++ * DS4_KVSTORE_SEGMENT_NAME, sha, 41);
        }
        free(path);
        if (!ok) break;
    }
    if (closedir(dir) != 0) { KV_INV_FAIL("closedir %s: %s", kc->dir, strerror(errno)); ok = false; }
    if (ok) kv_superseded_give(kc, kept, marked);
    else free(kept);
    if (ok && loose_n) {
        char *claimed = NULL;
        size_t claimed_n = 0;
        size_t claimed_cap = 0;
        for (int i = 0; i < kc->len; i++) {
            const ds4_kvstore_entry *e = &kc->entry[i];
            const size_t add = (size_t)e->segment_count + (e->state_sha[0] ? 1u : 0u);
            if (claimed_n + add > claimed_cap) {
                claimed_cap = (claimed_n + add) * 2;
                claimed = kv_xrealloc(claimed, claimed_cap * DS4_KVSTORE_SEGMENT_NAME);
            }
            if (e->state_sha[0])
                memcpy(claimed + claimed_n++ * DS4_KVSTORE_SEGMENT_NAME, e->state_sha, 41);
            for (int j = 0; j < e->segment_count; j++)
                memcpy(claimed + claimed_n++ * DS4_KVSTORE_SEGMENT_NAME, e->rows[j].name, 41);
        }
        if (claimed_n > 1) qsort(claimed, claimed_n, DS4_KVSTORE_SEGMENT_NAME, kv_sweep_name_cmp);
        for (size_t i = 0; ok && i < loose_n; i++) {
            if (claimed_n && bsearch(loose + i * DS4_KVSTORE_SEGMENT_NAME, claimed, claimed_n,
                                     DS4_KVSTORE_SEGMENT_NAME, kv_sweep_name_cmp))
                continue;
            ok = false;
            if (!kc->inventory_error[0])
                KV_INV_FAIL("segment %s.kv is unclaimed: no manifest that reads names it",
                            loose + i * DS4_KVSTORE_SEGMENT_NAME);
            kv_logf(kc, DS4_KVSTORE_LOG_WARNING,
                    "%s: kv cache segment unclaimed file=%s.kv", kv_log_name(kc),
                    loose + i * DS4_KVSTORE_SEGMENT_NAME);
        }
        free(claimed);
    }
    free(loose);
    #undef KV_INV_FAIL
    /* The inventory was rebuilt from scratch, so the held total has to be rebuilt
     * with it: the room check that follows reads bytes_held. */
    if (ok) {
        kv_cache_reconcile_states(kc);
        kv_cache_bill(kc);
    }
    return ok;
}

/* Sessions, not servers: a checkpoint is a frontier for one conversation, so a
 * box that serves N resident sessions needs room for N of them. Read 0 as 1 so
 * a store opened without the field keeps the single-session figures exactly. */

static bool kv_cache_tail_promote(const char *path, uint8_t reason) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    ds4_kvstore_entry entry = {0};
    uint32_t text_bytes = 0;
    bool ok = ds4_kvstore_read_header(fp, &entry, &text_bytes);
    if (fclose(fp) != 0) ok = false;
    if (!ok || entry.reason != DS4_KVSTORE_REASON_NEAR_TAIL) return ok;
    fp = fopen(path, "r+b");
    if (!fp) return false;
    /* Only the policy reason changes. The exact payload/key are retained. */
    ok = fseek(fp, 5, SEEK_SET) == 0 && fputc(reason, fp) != EOF && fflush(fp) == 0;
    if (fclose(fp) != 0) ok = false;
    return ok;
}

/* ---- Publishing a compartment checkpoint (M25 step 2) --------------------
 *
 * The write is: every row range this checkpoint needs and does not already have,
 * then the state segment, then the manifest that names them.  A range the store
 * already holds under a previous checkpoint of the same conversation is carried
 * forward by name, so a frontier write costs the state plus the tokens since the
 * last checkpoint -- about 213 MiB for a 3,000-token turn at this model's rate,
 * against the 7.2 GiB the same turn pays with one whole-payload file.
 *
 * Nothing here stages the payload first.  Staging writes the whole conversation
 * to a temporary and copies it out again, which is exactly the traffic the
 * compartments exist to stop; each segment is written once, straight from the
 * session, and a segment whose digest is already on disk is discarded rather
 * than renamed. */

/* Stream a file through SHA-1 without holding it in memory: a row segment is
 * about 1.08 GiB and the store cannot afford a second copy of it. */
static bool kv_sha1_file(const char *path, char out[41], uint64_t *bytes) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    const size_t cap = 1u << 20;
    uint8_t *buf = malloc(cap);
    if (!buf) { fclose(fp); return false; }
    sha1_ctx c;
    sha1_init(&c);
    uint64_t total = 0;
    size_t got;
    while ((got = fread(buf, 1, cap, fp)) > 0) {
        sha1_update(&c, buf, got);
        total += got;
    }
    bool bad = ferror(fp);
    free(buf);
    if (fclose(fp) != 0) bad = true;
    if (bad) return false;
    uint8_t digest[20];
    sha1_final(&c, digest);
    hex20(digest, out);
    if (bytes) *bytes = total;
    return true;
}

/* A temporary inside the cache directory whose name can never be read as a
 * checkpoint or a segment: the inventory and the sweep both key on the 40-hex
 * name, and a dotfile is outside both.  A crash leaves it there, harmless, until
 * an operator clears the directory. */
static char *kv_tmp_name(const ds4_kvstore *kc, const char *kind) {
    kv_buf b = {0};
    kv_buf_printf(&b, "%s/.%s.tmp.%ld", kc->dir, kind, (long)getpid());
    return kv_buf_take(&b);
}

/* Is the text stored in this file a byte prefix of `text`?  The same relation the
 * load path insists on, in the other direction. */
static bool kv_cache_file_text_is_prefix(const char *path, const char sha[41],
                                         const char *text, size_t text_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    ds4_kvstore_entry hdr = {0};
    uint32_t text_bytes = 0;
    bool ok = ds4_kvstore_read_header(fp, &hdr, &text_bytes) &&
              text_bytes > 0 && text_bytes <= (uint32_t)text_len;
    char *stored = NULL;
    if (ok) {
        stored = kv_xmalloc((size_t)text_bytes + 1);
        ok = fread(stored, 1, text_bytes, fp) == text_bytes;
    }
    fclose(fp);
    if (!ok) { free(stored); return false; }
    char stored_sha[41];
    ds4_kvstore_sha1_bytes_hex(stored, text_bytes, stored_sha);
    ok = !strcmp(stored_sha, sha) && memcmp(stored, text, text_bytes) == 0;
    free(stored);
    return ok;
}

/* The deepest manifest whose own key text is a byte prefix of this text.  That
 * relation is the whole argument for carrying a row range forward instead of
 * writing it again: the donor covers a shorter conversation that shares this
 * one's beginning, the engine writes rows at absolute positions, so the bytes
 * behind a shared prefix are the bytes already on disk.  A model, context or
 * provenance frame has to agree too, because those are what decide the numbers in
 * the rows.  A manifest that is not a prefix is simply not the donor, and the
 * write then pays for every range it holds. */
static int kv_cache_find_donor(const ds4_kvstore *kc, const char *text, size_t text_len,
                               int model_id, int ctx_size, uint32_t rows) {
    int best = -1;
    for (int i = 0; i < kc->len; i++) {
        const ds4_kvstore_entry *e = &kc->entry[i];
        if (e->version != DS4_KVSTORE_VERSION_MANIFEST) continue;
        if (e->segment_count == 0 || !e->state_sha[0]) continue;
        if (e->tokens == 0 || e->tokens >= rows) continue;
        if (e->text_bytes == 0 || e->text_bytes > text_len) continue;
        if (e->model_id != (uint8_t)model_id) continue;
        if (e->ctx_size != (uint32_t)ctx_size) continue;
        if (e->frame_id != kc->frame_id) continue;
        if (best >= 0 && e->tokens <= kc->entry[best].tokens) continue;
        if (!kv_cache_file_text_is_prefix(e->path, e->sha, text, text_len)) continue;
        best = i;
    }
    return best;
}

/* One row range, written to its own file and named by what it holds.  A digest
 * already on disk at the same size is the same bytes: the temporary is discarded
 * and the existing name is used, which is what makes two checkpoints that share
 * their leading rows share those files. */
static bool kv_segment_write(ds4_kvstore *kc, ds4_session *session,
                             uint32_t row_start, uint32_t row_end,
                             ds4_kvstore_segment *out, char *err, size_t errlen) {
    char *tmp = kv_tmp_name(kc, "seg");
    FILE *fp = fopen(tmp, "wbx");
    if (!fp) {
        if (errlen) snprintf(err, errlen, "cannot create row segment: %s", strerror(errno));
        free(tmp);
        return false;
    }
    int rc = ds4_session_save_rows_payload(session, fp, row_start, row_end, err, errlen);
    if (rc == 0 && fflush(fp) != 0) rc = 1;
    if (fclose(fp) != 0) rc = 1;
    if (rc != 0) { unlink(tmp); free(tmp); return false; }
    char sha[41];
    uint64_t bytes = 0;
    if (!kv_sha1_file(tmp, sha, &bytes)) {
        if (errlen) snprintf(err, errlen, "cannot digest row segment: %s", strerror(errno));
        unlink(tmp); free(tmp);
        return false;
    }
    char *path = kv_segment_path(kc, sha);
    struct stat st;
    bool published = false;
    if (stat(path, &st) == 0 && (uint64_t)st.st_size == bytes) {
        published = true;                 /* the same bytes are already published */
    } else if (rename(tmp, path) == 0) {
        published = true;
    } else if (errlen) {
        snprintf(err, errlen, "cannot publish row segment: %s", strerror(errno));
    }
    unlink(tmp);
    free(tmp);
    free(path);
    if (!published) return false;
    memcpy(out->name, sha, DS4_KVSTORE_SEGMENT_NAME);
    out->row_start = row_start;
    out->row_end = row_end;
    out->bytes = bytes;
    return true;
}

/* The state segment, named after the checkpoint rather than after its bytes: it
 * is the one part that changes on every write, and a content name for it would
 * hash 113 MiB to produce a name nothing else can ever reuse. */
static bool kv_state_write(ds4_kvstore *kc, ds4_session *session,
                           const char manifest_sha[41],
                           const uint32_t *boundary_rows, uint32_t boundary_count,
                           ds4_kvstore_segment *out,
                           char *err, size_t errlen) {
    char seed[64];
    snprintf(seed, sizeof(seed), "%sstate", manifest_sha);
    ds4_kvstore_sha1_bytes_hex(seed, strlen(seed), out->name);
    char *tmp = kv_tmp_name(kc, "state");
    FILE *fp = fopen(tmp, "wbx");
    if (!fp) {
        if (errlen) snprintf(err, errlen, "cannot create state segment: %s", strerror(errno));
        free(tmp);
        return false;
    }
    int rc = ds4_session_save_state_payload(session, fp, boundary_rows, boundary_count,
                                            err, errlen);
    if (rc == 0 && fflush(fp) != 0) rc = 1;
    if (fclose(fp) != 0) rc = 1;
    if (rc != 0) { unlink(tmp); free(tmp); return false; }
    uint64_t bytes = 0;
    struct stat st;
    if (stat(tmp, &st) != 0) {
        if (errlen) snprintf(err, errlen, "cannot measure state segment: %s", strerror(errno));
        unlink(tmp); free(tmp);
        return false;
    }
    bytes = (uint64_t)st.st_size;
    char *path = kv_segment_path(kc, out->name);
    bool published = rename(tmp, path) == 0;
    if (!published && errlen)
        snprintf(err, errlen, "cannot publish state segment: %s", strerror(errno));
    unlink(tmp);
    free(tmp);
    free(path);
    if (!published) return false;
    out->row_start = 0;
    out->row_end = 0;
    out->bytes = bytes;
    return true;
}

/* The index, in the byte order kv_manifest_read_index expects: the state name in
 * its own slot, then one entry per row range. */
static uint8_t *kv_manifest_build_index(const ds4_kvstore_entry *plan, size_t *out_len) {
    const size_t len = KV_MANIFEST_INDEX_BASE + DS4_KVSTORE_SEGMENT_NAME +
                       (size_t)plan->segment_count * KV_MANIFEST_ROW_BYTES;
    uint8_t *b = kv_xmalloc(len);
    ds4_kvstore_le_put32(b, KV_MANIFEST_INDEX_MAGIC);
    ds4_kvstore_le_put32(b + 4, plan->segment_tokens);
    ds4_kvstore_le_put32(b + 8, plan->state_sha[0] ? 1u : 0u);
    ds4_kvstore_le_put32(b + 12, (uint32_t)plan->segment_count);
    memcpy(b + 16, &plan->state_bytes, sizeof(plan->state_bytes));
    uint64_t rows_bytes = 0;
    for (int i = 0; i < plan->segment_count; i++) rows_bytes += plan->rows[i].bytes;
    memcpy(b + 24, &rows_bytes, sizeof(rows_bytes));
    size_t off = KV_MANIFEST_INDEX_BASE;
    memcpy(b + off, plan->state_sha, DS4_KVSTORE_SEGMENT_NAME - 1);
    off += DS4_KVSTORE_SEGMENT_NAME;
    for (int i = 0; i < plan->segment_count; i++) {
        const ds4_kvstore_segment *r = &plan->rows[i];
        memcpy(b + off, r->name, DS4_KVSTORE_SEGMENT_NAME - 1);
        ds4_kvstore_le_put32(b + off + DS4_KVSTORE_SEGMENT_NAME, r->row_start);
        ds4_kvstore_le_put32(b + off + DS4_KVSTORE_SEGMENT_NAME + 4u, r->row_end);
        memcpy(b + off + DS4_KVSTORE_SEGMENT_NAME + 8u, &r->bytes, sizeof(r->bytes));
        off += KV_MANIFEST_ROW_BYTES;
    }
    *out_len = len;
    return b;
}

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
                                            size_t err_len) {
    if (!kc->enabled) return false;
    if (!tokens || store_len < kc->opt.min_tokens) return false;
    /* The single-kind rule, write half (docs §21): a checkpoint is keyed by the text
     * the client replays.  A caller that supplies no key text is asking to store the
     * retired kind -- the server's own decode of the tokens in memory -- and that key
     * is what the two-kind failure came from: an aligned head written every
     * `--kv-cache-continued-interval-tokens` cost 19.6 s and 8.5 GiB to write (measured
     * 2026-12-13 21:53:25, tokens=262144), shared no range with the frontier of the
     * same conversation, and was the first thing the retire rule deleted.  Refusing
     * here stops every writer of that kind at once -- the continued ladder, the cold
     * first-prompt save, and the evict/shutdown fallback -- and names the one that
     * still asks. */
    if (!(cache_text_override && cache_text_override[0])) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache store refused tokens=%d reason=%s key=token-text "
                "because the retired key kind is not written (docs §21)",
                kv_log_name(kc), store_len, reason ? reason : "unknown");
        return false;
    }
    if (segment_tokens == 0u) segment_tokens = DS4_KVSTORE_SEGMENT_TOKENS;
    /* The block comes from the session's layout: Qwen3.8's 4-token compressed
     * block, ds41's 2-token pair (docs §23).  The store asks the layout rather
     * than the family, so the check and the carry rule below are the same code. */
    const uint32_t align = ds4_session_payload_row_align(session);
    if (align == 0u) {
        if (err_len) snprintf(err, err_len, "the session's family has no compartment layout");
        return false;
    }
    if (segment_tokens % align != 0u) {
        if (err_len) snprintf(err, err_len, "segment size %u is not on the %u-token block",
                              segment_tokens, align);
        return false;
    }
    const int original_len = tokens->len;
    ds4_tokens store_tokens = {0};
    ds4_kvstore_tokens_copy_prefix(&store_tokens, tokens, store_len);

    const int quant_bits = ds4_engine_routed_quant_bits(engine);
    if (!ds4_kvstore_quant_bits_supported(quant_bits)) {
        ds4_tokens_free(&store_tokens);
        return false;
    }
    const int model_id = ds4_engine_model_id(engine);
    const int ctx_size = ds4_session_ctx(session);
    const ds4_tokens *live_tokens = ds4_session_tokens(session);
    if (!live_tokens ||
        live_tokens->len != store_tokens.len ||
        !ds4_tokens_starts_with(live_tokens, &store_tokens)) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d reason=%s because live checkpoint is at %d",
                kv_log_name(kc), store_tokens.len, reason, live_tokens ? live_tokens->len : -1);
        ds4_tokens_free(&store_tokens);
        return false;
    }

    size_t text_len = 0;
    char *text = NULL;
    const bool text_override = cache_text_override && cache_text_override[0];
    if (text_override) {
        text = kv_xstrdup(cache_text_override);
        text_len = strlen(text);
    } else {
        text = ds4_kvstore_render_tokens_text(engine, &store_tokens, &text_len);
    }
    if (text_len > UINT32_MAX) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d because rendered text is too large",
                kv_log_name(kc), store_tokens.len);
        free(text);
        ds4_tokens_free(&store_tokens);
        return false;
    }
    uint64_t trailer_est_bytes = 0;
    if (!kv_trailer_serialized_size(hooks, text, &trailer_est_bytes)) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d reason=%s because tool map size overflowed",
                kv_log_name(kc), store_tokens.len, reason);
        free(text);
        ds4_tokens_free(&store_tokens);
        return false;
    }
    char sha[41];
    ds4_kvstore_sha1_bytes_hex(text, text_len, sha);
    /* The checkpoint's own id digest (docs §22): SHA-1 over the token ids in
     * native 4-byte little-endian form -- the same form the conversation id uses.
     * A child's parent_ids_digest covers its first parent_tokens ids and must equal
     * the parent's ids_digest, so the claim is checkable against the token list the
     * state segment carries, not against another header. */
    uint8_t ids_digest[20];
    ds4_kvstore_sha1_bytes(store_tokens.v, (size_t)store_tokens.len * sizeof(int), ids_digest);
    char *path = ds4_kvstore_path_for_sha(kc, sha);
    const uint8_t reason_code = ds4_kvstore_reason_code(reason);

    if (reason_code == DS4_KVSTORE_REASON_NEAR_TAIL) {
        struct stat existing;
        if (stat(path, &existing) == 0) {
            ds4_kvstore_entry entry = {0};
            bool compatible = ds4_kvstore_read_entry_file(path, sha, &entry) &&
                entry.model_id == (uint8_t)model_id &&
                entry.ctx_size <= (uint32_t)ctx_size &&
                kv_cache_file_text_matches(path, sha, text, text_len);
            ds4_kvstore_entry_free(&entry);
            free(text); free(path); ds4_tokens_free(&store_tokens);
            return compatible;
        }
        if (errno != ENOENT) {
            free(text); free(path); ds4_tokens_free(&store_tokens);
            return false;
        }
    } else if (kv_cache_existing_compatible(kc, path, sha, text, text_len,
                                            model_id, quant_bits, ctx_size)) {
        if (!kv_cache_tail_promote(path, reason_code)) {
            kv_logf(kc, DS4_KVSTORE_LOG_WARNING, "%s: kv cache promotion failed file=%s",
                    kv_log_name(kc), path);
            free(text); free(path); ds4_tokens_free(&store_tokens);
            return false;
        }
        kv_cache_rewrite_trailer(kc, path, text, hooks);
        free(text); free(path); ds4_tokens_free(&store_tokens);
        return true;
    }

    /* The split the engine owns.  state_bytes is the header, the token list, the
     * logits row and every fixed-size tensor; everything else is rows, and the two
     * sides together are exactly ds4_session_payload_bytes.  A store that cannot be
     * shown that arithmetic refuses, because publishing a checkpoint that covers
     * less than the payload would resume a session with holes in its rows. */
    const uint32_t rows = (uint32_t)store_tokens.len;
    const uint64_t payload_bytes = ds4_session_payload_bytes(session);
    const uint64_t state_bytes = ds4_session_payload_state_bytes(session);
    const uint64_t row_rate = ds4_session_payload_row_bytes(1u);
    if (!payload_bytes || !state_bytes || !row_rate || state_bytes >= payload_bytes) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%u reason=%s because the engine reports no"
                " compartment layout (payload=%llu state=%llu)",
                kv_log_name(kc), rows, reason,
                (unsigned long long)payload_bytes, (unsigned long long)state_bytes);
        free(text); free(path); ds4_tokens_free(&store_tokens);
        return false;
    }

    /* Carry forward the ranges the donor already holds, EXCLUDING the range that ends
     * at the donor's frontier.  A range's bytes depend on the position it was written
     * at, not only on the range: the range that ends at its own checkpoint's frontier
     * holds no predictor row for its last token, because at that moment that token WAS
     * the conversation's last token (ds4.c sizes the predictor layer by rows-1).  In a
     * deeper checkpoint the same range is interior and needs that row, so inheriting it
     * leaves the new checkpoint one predictor row -- 2,816 bytes on this model -- short
     * of the payload, at any depth, on every write that has a donor.  Measured
     * 2026-11-30: 27 of 27 writes refused for exactly that amount, and the only writes
     * that passed were the ones with no donor to inherit from.  The frontier range is
     * therefore always rewritten. */
    /* The donor is the checkpoint this one extends (docs §22): the lineage pointer
     * the slot carries names it, and the token-id digests prove the claim -- the
     * two-renderer tail that defeats a byte-prefix text compare cannot break a
     * digest over ids.  When no claim is verified (a fresh conversation, a fork,
     * an evicted parent) the byte-prefix search is the fallback it always was. */
    kv_cache_refresh(kc);
    int donor = -1;
    bool lineage = false;
    uint8_t parent_ids_digest[20] = {0};
    if (parent_sha && parent_sha[0] && parent_tokens > 0u && parent_tokens < rows &&
        kv_hex40(parent_sha)) {
        ds4_kvstore_sha1_bytes(store_tokens.v, (size_t)parent_tokens * sizeof(int),
                               parent_ids_digest);
        for (int i = 0; i < kc->len; i++) {
            const ds4_kvstore_entry *e = &kc->entry[i];
            if (e->version != DS4_KVSTORE_VERSION_MANIFEST) continue;
            if (e->segment_count == 0 || !e->state_sha[0]) continue;
            if (strncmp(e->sha, parent_sha, 40) != 0 || e->tokens != parent_tokens) continue;
            if (e->model_id != (uint8_t)model_id || e->ctx_size != (uint32_t)ctx_size) continue;
            if (e->frame_id != kc->frame_id) continue;
            if (e->ids_digest_kind != DS4_KVSTORE_IDS_DIGEST_SHA1_IDS) continue;
            if (memcmp(e->ids_digest, parent_ids_digest, 20) != 0) continue;
            donor = i;
            lineage = true;
            break;
        }
    }
    if (donor < 0)
        donor = kv_cache_find_donor(kc, text, text_len, model_id, ctx_size, rows);
    /* The donor's identity survives the evict and refresh below, which can
     * renumber the entry array the index was taken against. */
    char donor_sha[DS4_KVSTORE_SEGMENT_NAME] = {0};
    uint32_t donor_tokens = 0;
    if (donor >= 0) {
        memcpy(donor_sha, kc->entry[donor].sha, DS4_KVSTORE_SEGMENT_NAME);
        donor_tokens = kc->entry[donor].tokens;
    }
    int carry = 0;
    if (donor >= 0) {
        const ds4_kvstore_entry *d = &kc->entry[donor];
        if (d->tokens % align == 0u && d->segment_count > 0) {
            /* Row-carriage (docs §22, design §12.7): inherit the donor's frontier
             * range too and carry the predictor row for its last token in this
             * checkpoint's own state segment (Qwen3.8; ds41 has no boundary row,
             * docs §23.3).  The tail then starts exactly at the donor's edge,
             * aligned, with no gap and no overlap -- and the turn writes only its
             * new rows.  A donor whose frontier is not on the block cannot be
             * followed by an aligned range start, so its frontier range is rewritten
             * as before and only the complete ranges carry. */
            carry = d->segment_count;
        } else {
            while (carry < d->segment_count && d->rows[carry].row_end < d->tokens) carry++;
        }
    }
    /* Every carried range is a full segment_tokens wide except the donor's frontier
     * range (only inherited when the boundary is block-aligned, and the boundary
     * row covers what it lacks), so the cursor stays on the 4-token block that a new
     * range must start on. */
    uint32_t cursor = carry > 0 ? kc->entry[donor].rows[carry - 1].row_end : 0u;
    /* The plan: inherited ranges, then one range per segment_tokens, then the
     * frontier range to `rows` even when it is unaligned -- the case the engine
     * accepts since repo 430c450, because a conversation stops at any row count. */
    uint32_t plan_cap = (uint32_t)carry + 2u + (rows - cursor) / segment_tokens;
    if (plan_cap > DS4_KVSTORE_MAX_ROW_SEGMENTS) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%u reason=%s because %u segments exceed the limit",
                kv_log_name(kc), rows, reason, plan_cap);
        free(text); free(path); ds4_tokens_free(&store_tokens);
        return false;
    }
    ds4_kvstore_entry plan = {0};
    plan.rows = kv_xmalloc((size_t)plan_cap * sizeof(*plan.rows));
    plan.segment_count = carry;
    plan.segment_tokens = segment_tokens;
    for (int i = 0; i < carry; i++) plan.rows[i] = kc->entry[donor].rows[i];
    uint64_t new_rows_bytes_est = 0;
    while (rows - cursor >= segment_tokens) {
        plan.rows[plan.segment_count].row_start = cursor;
        plan.rows[plan.segment_count].row_end = cursor + segment_tokens;
        plan.segment_count++;
        cursor += segment_tokens;
    }
    if (cursor < rows) {
        plan.rows[plan.segment_count].row_start = cursor;
        plan.rows[plan.segment_count].row_end = rows;
        plan.segment_count++;
    }
    for (int i = carry; i < plan.segment_count; i++)
        new_rows_bytes_est += ds4_session_payload_row_bytes(
            plan.rows[i].row_end - plan.rows[i].row_start);

    /* The boundary list (docs §22): every inherited range that ended at a writer's
     * own frontier is short by one predictor row (the plain count for its span,
     * less the boundary row bytes), and that row travels in this checkpoint's own
     * state segment -- one entry per short inherited range, ascending.  A chain of
     * aligned frontiers therefore carries several rows, not one: each inherited
     * short range keeps needing its row. */
    uint32_t *boundary_list = NULL;
    uint32_t boundary_count = 0;
    uint64_t boundary_rows_total = 0;
    if (carry > 0) {
        boundary_list = kv_xmalloc((size_t)carry * sizeof(*boundary_list));
        for (int i = 0; i < carry; i++) {
            const uint32_t end = plan.rows[i].row_end;
            const uint64_t plain = ds4_session_payload_row_bytes(end - plan.rows[i].row_start);
            const uint64_t br = ds4_session_payload_boundary_row_bytes(end);
            if (br && plan.rows[i].bytes + br == plain) {
                boundary_list[boundary_count++] = end;
                boundary_rows_total += br;
            }
        }
    }
    /* The boundary section's framing (count u32 + one depth u32 per entry) is the
     * one part that is not payload; the row bytes compensate the short ranges. */
    const uint64_t boundary_framing = sizeof(uint32_t) +
        (uint64_t)boundary_count * sizeof(uint32_t);

    /* The index names the state segment in its own slot plus one entry per row
     * range.  Its length is decided here because payload_bytes carries it and every
     * size proof downstream reads that field. */
    const uint64_t index_bytes = KV_MANIFEST_INDEX_BASE + DS4_KVSTORE_SEGMENT_NAME +
        (uint64_t)plan.segment_count * KV_MANIFEST_ROW_BYTES;
    const uint64_t marginal = state_bytes + boundary_framing + boundary_rows_total +
                              new_rows_bytes_est;
    uint64_t est_file_bytes = 0, est_required_bytes = 0;
    if (!ds4_kvstore_file_size_fits(kc, (uint64_t)text_len, index_bytes + marginal,
                                    trailer_est_bytes, &est_file_bytes, &est_required_bytes)) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%u reason=%s because this write's %.2f MiB"
                " exceeds budget %.2f MiB (state=%.2f MiB, new rows=%.2f MiB of %u ranges)",
                kv_log_name(kc), rows, reason,
                (double)est_required_bytes / (1024.0 * 1024.0),
                (double)kc->budget_bytes / (1024.0 * 1024.0),
                (double)state_bytes / (1024.0 * 1024.0),
                (double)new_rows_bytes_est / (1024.0 * 1024.0),
                (unsigned)(plan.segment_count - carry));
        free(plan.rows);
        free(text); free(path); ds4_tokens_free(&store_tokens);
        return false;
    }
    ds4_kvstore_eviction_context incoming = {
        .text = text, .text_len = text_len,
        .model_id = (uint8_t)model_id, .quant_bits = (uint8_t)quant_bits,
        .ctx_size = (uint32_t)ctx_size,
    };
    ds4_kvstore_evict(kc, live_tokens, est_required_bytes, &incoming);
    if (!kv_cache_refresh_checked(kc)) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%u reason=%s because the store inventory"
                " could not be read (%s)",
                kv_log_name(kc), rows, reason,
                kc->inventory_error[0] ? kc->inventory_error : "reason not recorded");
        free(plan.rows);
        free(text); free(path); ds4_tokens_free(&store_tokens);
        return false;
    }
    uint64_t room_total = kc->bytes_held;
    if (kc->budget_bytes &&
        (est_required_bytes > kc->budget_bytes ||
         room_total + est_required_bytes > kc->budget_bytes)) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%u reason=%s because the store could not make room"
                " (held=%.2f MiB, needed=%.2f MiB, budget=%.2f MiB)",
                kv_log_name(kc), rows, reason,
                (double)room_total / (1024.0 * 1024.0),
                (double)est_required_bytes / (1024.0 * 1024.0),
                (double)kc->budget_bytes / (1024.0 * 1024.0));
        free(plan.rows);
        free(text); free(path); ds4_tokens_free(&store_tokens);
        return false;
    }

    char save_err[160] = {0};
    const double save_t0 = kv_now_sec();
    int new_ranges = 0;
    uint64_t new_ranges_bytes = 0;
    /* The payload size as the coverage check measured it, for the report line (D-4). */
    uint64_t payload_total_bytes = 0;
    bool ok = true;
    for (int i = carry; ok && i < plan.segment_count; i++) {
        ok = kv_segment_write(kc, session, plan.rows[i].row_start, plan.rows[i].row_end,
                              &plan.rows[i], save_err, sizeof(save_err));
        if (ok) {
            new_ranges++;
            new_ranges_bytes += plan.rows[i].bytes;
        }
    }
    ds4_kvstore_segment state_seg = {0};
    if (ok) ok = kv_state_write(kc, session, sha, boundary_list, boundary_count, &state_seg,
                                save_err, sizeof(save_err));
    if (ok) {
        memcpy(plan.state_sha, state_seg.name, DS4_KVSTORE_SEGMENT_NAME);
        plan.state_bytes = state_seg.bytes;
    }
    /* Coverage, measured against the bytes on disk rather than against a formula:
     * the segments of a checkpoint cover the payload exactly once, so their sizes
     * have to add up to what the engine says the payload is.  A predictor block
     * holds no row for the last token, so the frontier segment is short by that row
     * and no arithmetic on token counts predicts it. */
    if (ok) {
        uint64_t covered = plan.state_bytes;
        for (int i = 0; i < plan.segment_count; i++) covered += plan.rows[i].bytes;
        /* Kept for the report line: D-4 is fixed by naming both numbers, and a
         * second sum here would be exactly the "two computations of one size" defect
         * section 6 bans -- this is the same `covered` the identity was checked with. */
        payload_total_bytes = covered;
        /* The boundary section's framing (count u32 + per-entry depth u32) is the one
         * part that is not payload: state_seg = engine state + framing + boundary
         * rows, and each short inherited range is short by exactly its boundary row,
         * so covered == payload + framing (docs §22). */
        if (covered != payload_bytes + boundary_framing) {
            ok = false;
            if (save_err[0] == '\0')
                snprintf(save_err, sizeof(save_err),
                         "segments cover %llu of %llu payload bytes (boundary framing %llu)",
                         (unsigned long long)covered, (unsigned long long)payload_bytes,
                         (unsigned long long)boundary_framing);
        }
    }

    uint8_t *index = NULL;
    size_t index_len = 0;
    uint64_t trailer_bytes = 0;
    if (ok) index = kv_manifest_build_index(&plan, &index_len);
    if (ok) {
        char *tmp = kv_tmp_name(kc, "manifest");
        FILE *fp = fopen(tmp, "wbx");
        if (!fp) {
            if (err_len) snprintf(err, err_len, "cannot create manifest: %s", strerror(errno));
            ok = false;
        } else {
            const uint8_t ext_flags = (uint8_t)((trailer_est_bytes > 0 && hooks ? hooks->ext_flag : 0) |
                                                (hooks ? hooks->extra_ext_flags : 0) |
                                                (text_override ? cache_text_ext : 0));
            const uint64_t now = (uint64_t)time(NULL);
            uint8_t h[DS4_KVSTORE_FIXED_HEADER];
            ds4_kvstore_fill_header(h, (uint8_t)model_id, (uint8_t)quant_bits, reason_code,
                                    ext_flags, rows, 0, (uint32_t)ctx_size, now, now,
                                    index_len);
            /* The version byte is the reader's switch: an older server refuses 3 the
             * way it refuses any version it does not know, which is a miss and never
             * a corrupt read. */
            h[3] = (uint8_t)DS4_KVSTORE_VERSION_MANIFEST;
            kv_header_set_frame(h, kc->frame_id);
            kv_header_set_digests(h, DS4_KVSTORE_IDS_DIGEST_SHA1_IDS, ids_digest);
            /* parent_tokens names the inherited boundary (the donor's depth) whether or
             * not the lineage claim was verified: the reader needs it for the boundary
             * row.  The lineage bit, parent_sha and parent_ids_digest are set only when
             * the claim held. */
            if (donor_tokens) ds4_kvstore_le_put32(h + 52, donor_tokens);
            if (lineage) kv_header_set_parent(h, parent_sha, parent_tokens, parent_ids_digest);
            uint8_t tb[4];
            ds4_kvstore_le_put32(tb, (uint32_t)text_len);
            errno = 0;
            bool written = fwrite(h, 1, sizeof(h), fp) == sizeof(h) &&
                           fwrite(tb, 1, sizeof(tb), fp) == sizeof(tb) &&
                           fwrite(text, 1, text_len, fp) == text_len &&
                           fwrite(index, 1, index_len, fp) == index_len &&
                           kv_trailer_write(hooks, fp, text, &trailer_bytes) &&
                           fflush(fp) == 0;
            int saved_errno = errno;
            if (fclose(fp) != 0) written = false;
            if (written && rename(tmp, path) != 0) { written = false; saved_errno = errno; }
            ok = written;
            if (!ok) {
                unlink(tmp);
                if (err_len)
                    snprintf(err, err_len, "%s", saved_errno ? strerror(saved_errno)
                                                              : "manifest write failed");
            }
            free(tmp);
        }
    }
    free(index);

    if (!ok) {
        /* A range written for a checkpoint that never published is claimed by no
         * manifest.  Release the ones this call created; a range that was already
         * on disk belongs to whoever names it and stays. */
        for (int i = carry; i < plan.segment_count; i++) {
            if (plan.rows[i].name[0] == '\0') continue;
            if (kv_segment_referenced(kc, plan.rows[i].name)) continue;
            char *p = kv_segment_path(kc, plan.rows[i].name);
            unlink(p);
            free(p);
        }
        if (plan.state_sha[0]) {
            char *p = kv_segment_path(kc, plan.state_sha);
            unlink(p);
            free(p);
        }
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache store failed (%s): %s save=%.1f ms",
                kv_log_name(kc), reason,
                save_err[0] ? save_err : (err[0] ? err : "unknown error"),
                (kv_now_sec() - save_t0) * 1000.0);
        if (err_len && !err[0])
            snprintf(err, err_len, "%s", save_err[0] ? save_err : "unknown error");
    } else {
        /* The retire rule's store half (docs §18): this frontier extends the
         * donor, so the donor's state is spendable.  The flag is bookkeeping
         * only -- the donor stays on disk until eviction or the boot sweep
         * retires it.  The tree rule (design §14): when the claim verified this
         * checkpoint is the donor's child, so the donor keeps its state while it
         * has children -- a precomputed context root is exactly this node.  A
         * donor found by the byte-prefix fallback has no child edge and stays
         * spendable as it always was. */
        if (donor_sha[0] && !lineage) {
            for (int i = 0; i < kc->len; i++)
                if (!strcmp(kc->entry[i].sha, donor_sha)) {
                    /* A rung is not spendable by the frontier that extends it -- that is what
                     * makes it a fallback a fork can still land on (see the boot half above). */
                    if (kc->entry[i].reason != DS4_KVSTORE_REASON_CONTINUED)
                        kc->entry[i].superseded = true;
                    break;
                }
        }
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache stored tokens=%u trimmed=%d reason=%s key=%s segments=%d/%d new_bytes=%.2f MiB size_total=%.2f MiB save=%.1f ms",
                kv_log_name(kc), rows, original_len - store_tokens.len, reason,
                text_override ? (cache_text_key ? cache_text_key : "visible-transcript") : "token-text",
                new_ranges, plan.segment_count,
                /* G27: new_bytes is what this call wrote -- the state segment (with
                 * the boundary row when one was carried), the new ranges it wrote,
                 * the manifest parts and the trailer.  Before this fix it counted
                 * state + manifest only, so a 2 GiB write printed as 114 MiB. */
                (double)(plan.state_bytes + new_ranges_bytes + index_len +
                         DS4_KVSTORE_FIXED_HEADER + 4ull + text_len + trailer_bytes) / (1024.0 * 1024.0),
                (double)payload_total_bytes / (1024.0 * 1024.0),
                (kv_now_sec() - save_t0) * 1000.0);
        if (manifest_sha_out) memcpy(manifest_sha_out, sha, 41);
    }
    free(plan.rows);
    free(text);
    free(path);
    ds4_tokens_free(&store_tokens);
    return ok;
}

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
                                        size_t err_len) {
    if (!kc->enabled) return false;
    if (!tokens || store_len < kc->opt.min_tokens) return false;
    /* The same write half of the single-kind rule as ds4_kvstore_store_live_prefix_segments
     * (docs §21): no key text means the retired kind, and the retired kind is not written.
     * This is also what makes ds4_kvstore_maybe_store_continued above unable to produce a
     * checkpoint, whatever its caller does. */
    if (!(cache_text_override && cache_text_override[0])) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache store refused tokens=%d reason=%s key=token-text "
                "because the retired key kind is not written (docs §21)",
                kv_log_name(kc), store_len, reason ? reason : "unknown");
        return false;
    }
    const int original_len = tokens->len;

    ds4_tokens store_tokens = {0};
    ds4_kvstore_tokens_copy_prefix(&store_tokens, tokens, store_len);

    const int quant_bits = ds4_engine_routed_quant_bits(engine);
    if (!ds4_kvstore_quant_bits_supported(quant_bits)) {
        ds4_tokens_free(&store_tokens);
        return false;
    }
    const int model_id = ds4_engine_model_id(engine);

    char save_err[160] = {0};
    const ds4_tokens *live_tokens = ds4_session_tokens(session);
    if (!live_tokens ||
        live_tokens->len != store_tokens.len ||
        !ds4_tokens_starts_with(live_tokens, &store_tokens))
    {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d reason=%s because live checkpoint is at %d",
                kv_log_name(kc),
                store_tokens.len,
                reason,
                live_tokens ? live_tokens->len : -1);
        ds4_tokens_free(&store_tokens);
        return false;
    }

    size_t text_len = 0;
    char *text = NULL;
    const bool text_override = cache_text_override && cache_text_override[0];
    if (text_override) {
        text = kv_xstrdup(cache_text_override);
        text_len = strlen(text);
    } else {
        text = ds4_kvstore_render_tokens_text(engine, &store_tokens, &text_len);
    }
    if (text_len > UINT32_MAX) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d because rendered text is too large",
                kv_log_name(kc), store_tokens.len);
        free(text);
        ds4_tokens_free(&store_tokens);
        return false;
    }

    uint64_t trailer_est_bytes = 0;
    if (!kv_trailer_serialized_size(hooks, text, &trailer_est_bytes)) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d reason=%s because tool map size overflowed",
                kv_log_name(kc), store_tokens.len, reason);
        free(text);
        ds4_tokens_free(&store_tokens);
        return false;
    }
    char sha[41];
    ds4_kvstore_sha1_bytes_hex(text, text_len, sha);
    char *path = ds4_kvstore_path_for_sha(kc, sha);
    const uint8_t reason_code = ds4_kvstore_reason_code(reason);

    if (reason_code == DS4_KVSTORE_REASON_NEAR_TAIL) {
        struct stat existing;
        if (stat(path, &existing) == 0) {
            /* Supplementary writes neither replace incompatible published
             * anchors nor rewrite compatible payloads/trailers. */
            ds4_kvstore_entry entry = {0};
            bool compatible = ds4_kvstore_read_entry_file(path, sha, &entry) &&
                entry.model_id == (uint8_t)model_id &&
                entry.ctx_size <= (uint32_t)ds4_session_ctx(session) &&
                kv_cache_file_text_matches(path, sha, text, text_len);
            ds4_kvstore_entry_free(&entry);
            free(text); free(path); ds4_tokens_free(&store_tokens);
            return compatible;
        }
        if (errno != ENOENT) {
            free(text); free(path); ds4_tokens_free(&store_tokens);
            return false;
        }
    } else if (kv_cache_existing_compatible(kc, path, sha, text, text_len,
                                     model_id,
                                     quant_bits, ds4_session_ctx(session))) {
        if (!kv_cache_tail_promote(path, reason_code)) {
            kv_logf(kc, DS4_KVSTORE_LOG_WARNING, "%s: kv cache promotion failed file=%s", kv_log_name(kc), path);
            free(text); free(path); ds4_tokens_free(&store_tokens);
            return false;
        }
        kv_cache_rewrite_trailer(kc, path, text, hooks);
        free(text);
        free(path);
        ds4_tokens_free(&store_tokens);
        return true;
    }


    /* Cheaper to ask the session than to stage it. A payload that cannot fit the
     * operator's cap is refused before the engine writes a temporary copy of the
     * whole conversation's KV, which at this model's rate is 33.33 KiB per token --
     * 10 GiB for a 313k-token frontier. A session that reports no payload bytes has
     * nothing to store. Both checks belong to every reason, not to one pool. */
    const uint64_t payload_est = ds4_session_payload_bytes(session);
    uint64_t pre_file_est = 0, pre_required_est = 0;
    if (!payload_est ||
        !ds4_kvstore_file_size_fits(kc, (uint64_t)text_len, payload_est,
                                    trailer_est_bytes, &pre_file_est,
                                    &pre_required_est)) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d reason=%s because the estimated payload"
                " does not fit the store budget (payload=%llu bytes, budget=%.2f MiB)",
                kv_log_name(kc), store_tokens.len, reason,
                (unsigned long long)payload_est,
                (double)kc->budget_bytes / (1024.0 * 1024.0));
        free(text);
        free(path);
        ds4_tokens_free(&store_tokens);
        return false;
    }

    ds4_session_payload_file staged = {0};
    if (ds4_session_stage_payload(session, &staged,
                                  save_err, sizeof(save_err)) != 0) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d reason=%s because KV payload staging failed: %s",
                kv_log_name(kc),
                store_tokens.len,
                reason,
                save_err[0] ? save_err : "unknown error");
        if (err && err_len) snprintf(err, err_len, "%s",
                                     save_err[0] ? save_err : "unknown error");
        free(text);
        free(path);
        ds4_tokens_free(&store_tokens);
        return false;
    }
    uint64_t payload_bytes = staged.bytes;

    uint64_t est_file_bytes = 0, est_required_bytes = 0;
    if (!ds4_kvstore_file_size_fits(kc, (uint64_t)text_len, payload_bytes,
                                    trailer_est_bytes,
                                    &est_file_bytes, &est_required_bytes)) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d reason=%s because estimated file size %.2f MiB (%.2f MiB with safety) exceeds budget %.2f MiB",
                kv_log_name(kc),
                store_tokens.len,
                reason,
                (double)est_file_bytes / (1024.0 * 1024.0),
                (double)est_required_bytes / (1024.0 * 1024.0),
                (double)kc->budget_bytes / (1024.0 * 1024.0));
        ds4_session_payload_file_free(&staged);
        free(text);
        free(path);
        ds4_tokens_free(&store_tokens);
        return false;
    }

    ds4_kvstore_eviction_context incoming = {
        .text = text,
        .text_len = text_len,
        .model_id = (uint8_t)model_id,
        .quant_bits = (uint8_t)quant_bits,
        .ctx_size = (uint32_t)ds4_session_ctx(session),
    };
    /* One admission rule for every checkpoint, the frontier included: the store
     * fills to --kv-disk-space-mb and the exit order then frees room. There is
     * no supplementary budget and no separate pool ceiling (owner ruling
     * 2026-11-28, design C10). The check that follows is what keeps the operator's
     * cap true when an eviction cannot run at all. */
    ds4_kvstore_evict(kc, live_tokens, est_required_bytes, &incoming);
    /* The cap is only real if the store can account for what it already holds, so
     * an inventory it cannot read is a refusal and not a write. This is the
     * property the supplementary pool used to enforce by accident of its own
     * admission check; it now belongs to every checkpoint. */
    if (!kv_cache_refresh_checked(kc)) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d reason=%s because the store inventory"
                " could not be read (%s)",
                kv_log_name(kc), store_tokens.len, reason,
                kc->inventory_error[0] ? kc->inventory_error : "reason not recorded");
        ds4_session_payload_file_free(&staged);
        free(text);
        free(path);
        ds4_tokens_free(&store_tokens);
        return false;
    }
    uint64_t room_total = 0;
    for (int i = 0; i < kc->len; i++) room_total += kc->entry[i].file_size;
    if (kc->budget_bytes &&
        (est_required_bytes > kc->budget_bytes ||
         room_total + est_required_bytes > kc->budget_bytes)) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache skipped tokens=%d reason=%s because the store could not make room"
                " (held=%.2f MiB, needed=%.2f MiB, budget=%.2f MiB)",
                kv_log_name(kc), store_tokens.len, reason,
                (double)room_total / (1024.0 * 1024.0),
                (double)est_required_bytes / (1024.0 * 1024.0),
                (double)kc->budget_bytes / (1024.0 * 1024.0));
        ds4_session_payload_file_free(&staged);
        free(text);
        free(path);
        ds4_tokens_free(&store_tokens);
        return false;
    }

    kv_buf tmpb = {0};
    kv_buf_printf(&tmpb, "%s.tmp.%ld", path, (long)getpid());
    char *tmp = kv_buf_take(&tmpb);
    const double save_t0 = kv_now_sec();
    FILE *fp = fopen(tmp, "wb");
    if (!fp) {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache failed to create %s: %s save=%.1f ms",
                kv_log_name(kc), tmp, strerror(errno),
                (kv_now_sec() - save_t0) * 1000.0);
        ds4_session_payload_file_free(&staged);
        free(tmp);
        free(text);
        free(path);
        ds4_tokens_free(&store_tokens);
        return false;
    }

    const uint64_t now = (uint64_t)time(NULL);
    uint8_t h[DS4_KVSTORE_FIXED_HEADER];
    uint8_t ext_flags = trailer_est_bytes > 0 && hooks ? hooks->ext_flag : 0;
    if (hooks) ext_flags |= hooks->extra_ext_flags;
    if (text_override) ext_flags |= cache_text_ext;
    ds4_kvstore_fill_header(h, (uint8_t)model_id, (uint8_t)quant_bits,
                            reason_code, ext_flags,
                            (uint32_t)store_tokens.len, 0,
                            (uint32_t)ds4_session_ctx(session),
                            now, now, payload_bytes);
    kv_header_set_frame(h, kc->frame_id); /* this server's provenance frame */
    uint8_t tb[4];
    ds4_kvstore_le_put32(tb, (uint32_t)text_len);
    uint64_t trailer_bytes = 0;
    errno = 0;
    bool ok = fwrite(h, 1, sizeof(h), fp) == sizeof(h) &&
              fwrite(tb, 1, sizeof(tb), fp) == sizeof(tb) &&
              fwrite(text, 1, text_len, fp) == text_len &&
              ds4_session_write_staged_payload(&staged, fp,
                                               save_err, sizeof(save_err)) == 0 &&
              kv_trailer_write(hooks, fp, text, &trailer_bytes) &&
              fflush(fp) == 0;
    int saved_errno = errno;
    if (fclose(fp) != 0) {
        if (!saved_errno) saved_errno = errno;
        ok = false;
    }
    uint64_t final_file_bytes = 0, final_required_bytes = 0;
    bool final_size_over_budget = false;
    if (ok && !ds4_kvstore_file_size_fits(kc, (uint64_t)text_len, payload_bytes,
                                          trailer_bytes,
                                          &final_file_bytes,
                                          &final_required_bytes))
    {
        final_size_over_budget = true;
        ok = false;
    }
    /* Trailer hooks may have changed size since the estimate. The final-size
     * check above is the only admission gate left, and it holds for every
     * reason: the store is bounded by --kv-disk-space-mb and nothing else. */
    if (ok && rename(tmp, path) != 0) {
        saved_errno = errno;
        ok = false;
    }
    const double save_ms = (kv_now_sec() - save_t0) * 1000.0;
    if (!ok) {
        if (final_size_over_budget) {
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache skipped tokens=%d reason=%s because final file size %.2f MiB (%.2f MiB with safety) exceeds budget %.2f MiB save=%.1f ms",
                    kv_log_name(kc),
                    store_tokens.len,
                    reason,
                    (double)final_file_bytes / (1024.0 * 1024.0),
                    (double)final_required_bytes / (1024.0 * 1024.0),
                    (double)kc->budget_bytes / (1024.0 * 1024.0),
                    save_ms);
        } else {
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache store failed (%s): %s save=%.1f ms",
                    kv_log_name(kc),
                    reason,
                    saved_errno ? strerror(saved_errno) :
                    (save_err[0] ? save_err : "unknown error"),
                    save_ms);
        }
        if (err && err_len) {
            snprintf(err, err_len, "%s",
                     saved_errno ? strerror(saved_errno) :
                     (save_err[0] ? save_err : "unknown error"));
        }
        unlink(tmp);
    } else {
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache stored tokens=%d trimmed=%d reason=%s key=%s size=%.2f MiB save=%.1f ms",
                kv_log_name(kc),
                store_tokens.len,
                original_len - store_tokens.len,
                reason,
                text_override ? (cache_text_key ? cache_text_key : "visible-transcript") : "token-text",
                (double)(DS4_KVSTORE_FIXED_HEADER + 4ull + text_len + payload_bytes + trailer_bytes) / (1024.0 * 1024.0),
                save_ms);
    }
    ds4_session_payload_file_free(&staged);
    free(tmp);
    free(text);
    free(path);
    ds4_tokens_free(&store_tokens);
    return ok;
}

bool ds4_kvstore_store_live_prefix(ds4_kvstore *kc,
                                   ds4_engine *engine,
                                   ds4_session *session,
                                   const ds4_tokens *tokens,
                                   int store_len,
                                   const char *reason,
                                   const ds4_kvstore_trailer_hooks *hooks,
                                   char *err,
                                   size_t err_len) {
    return ds4_kvstore_store_live_prefix_text(kc, engine, session, tokens,
                                              store_len, reason, NULL, 0, NULL,
                                              hooks, err, err_len);
}

bool ds4_kvstore_maybe_store_continued(ds4_kvstore *kc,
                                       ds4_engine *engine,
                                       ds4_session *session,
                                       const ds4_kvstore_trailer_hooks *hooks,
                                       char *err,
                                       size_t err_len) {
    const ds4_tokens *tokens = ds4_session_tokens(session);
    if (!tokens) return false;
    const int target = ds4_kvstore_continued_store_target(kc, tokens->len);
    if (target == 0) return false;
    if (ds4_kvstore_store_live_prefix(kc, engine, session, tokens, target,
                                      "continued", hooks, err, err_len))
    {
        ds4_kvstore_note_store(kc, target);
        return true;
    }
    return false;
}

typedef struct {
    uint64_t bytes;
    int idx;
} kv_text_candidate;

static int kv_text_candidate_cmp(const void *a, const void *b) {
    const kv_text_candidate *x = a, *y = b;
    if (x->bytes != y->bytes) return x->bytes < y->bytes ? -1 : 1;
    return x->idx - y->idx;
}

/* One request's own limits on the candidate search.  Both exist so a candidate
 * the caller has already judged can be passed over without being destroyed:
 * `exclude` names the files it read and rejected, by path, and `frontier_max_tokens`
 * is the deepest frontier the caller can still resume whole.  Neither belongs to
 * the store -- a checkpoint that is wrong for one rendering is still right for
 * the rendering that wrote it, and it stays on disk for that request.  Owner
 * ruling 2026-11-28 (design C11(c)): a request never destroys a checkpoint. */
static bool kv_text_path_excluded(const ds4_kvstore_lookup_bound *bound,
                                  const char *path) {
    if (!bound || !path) return false;
    for (int i = 0; i < bound->exclude_count; i++)
        if (bound->exclude[i] && !strcmp(bound->exclude[i], path)) return true;
    return false;
}

/* Find the entry whose text is the longest prefix of prompt_text (more tokens
 * on ties, then the earlier entry).  Candidates are hashed in order of text
 * length with one running SHA-1, finalizing a copy at each length, so the
 * prompt is read once however many checkpoints the directory holds.
 * `bound` is the caller's own reject list and frontier ceiling: a bounded
 * candidate is treated as absent, so the search returns the next candidate the
 * caller can still use instead of the same file again.  That is what lets a
 * rejected checkpoint be kept rather than unlinked.  NULL means no bound. */
int ds4_kvstore_find_text_prefix_bound(ds4_kvstore *kc, const char *prompt_text,
                                       int model_id, int quant_bits, int ctx_size,
                                       const ds4_kvstore_lookup_bound *bound) {
    (void)quant_bits;   /* see kv_cache_existing_compatible: the sweep owns quant */
    if (!prompt_text) return -1;
    const size_t prompt_bytes = strlen(prompt_text);
    kv_cache_refresh(kc);
    kv_text_candidate *cand = kv_xmalloc((size_t)(kc->len ? kc->len : 1) * sizeof(cand[0]));
    int n = 0;
    for (int i = 0; i < kc->len; i++) {
        ds4_kvstore_entry *e = &kc->entry[i];
        if (kv_text_path_excluded(bound, e->path)) continue;
        if (bound && bound->frontier_max_tokens > 0 &&
            (int)e->tokens > bound->frontier_max_tokens) continue;
        if (e->text_bytes > prompt_bytes) continue;
        if ((int)e->tokens < kc->opt.min_tokens) continue;
        if (e->model_id != (uint8_t)model_id) continue;
        if ((uint32_t)ctx_size < e->ctx_size) continue;
        /* G21. A manifest whose state segment is gone can never load, and
         * kv_cache_reconcile_states already discovers that on every refresh and erases
         * the claim (ds4_kvstore.c:741-753) -- it clears state_sha and leaves the
         * manifest in the inventory. Version 2 has no state segment by design, so the
         * test is per envelope, not per entry: a v2 file is whole on its own.
         * Offering a head that cannot load used to cost the whole search (G20), and now
         * costs one of the caller's four attempts. The measured population in the live
         * 512k store: 2,922 manifests, 2,810 of them in this state. */
        if (e->version == DS4_KVSTORE_VERSION_MANIFEST && !e->state_sha[0]) continue;
        /* The single-kind rule, read half (docs §21, owner ruling 2026-12-14): a restore
         * is served only by a checkpoint keyed by the text the client replays.  The
         * search is a byte-prefix match on the stored key text, so it never asked which
         * kind it was hitting -- which is how a retired-kind head could win a restore and
         * hand back a shallower resume than the conversation's own frontier.  Measured on
         * the live 512k store 2026-12-14: 66 of 2,731 manifests are of the retired kind
         * and they hold 13.54 GiB nothing else names (84 ranges + 66 state segments),
         * while sharing 106 GiB of ranges with the frontier of the same conversations.
         * Those 66 files stay on disk (C11: a request never destroys a checkpoint) and
         * leave through the budget like anything else nothing asks for. */
        if (!ds4_kvstore_key_is_client_replay(e->ext_flags)) continue;
        cand[n++] = (kv_text_candidate){ e->text_bytes, i };
    }
    qsort(cand, (size_t)n, sizeof(cand[0]), kv_text_candidate_cmp);

    int best = -1;
    sha1_ctx running;
    sha1_init(&running);
    uint64_t hashed = 0;
    char sha[41] = {0};
    for (int k = 0; k < n; k++) {
        const ds4_kvstore_entry *e = &kc->entry[cand[k].idx];
        if (k == 0 || cand[k].bytes != hashed) {
            sha1_update(&running, prompt_text + hashed, (size_t)(cand[k].bytes - hashed));
            hashed = cand[k].bytes;
            sha1_ctx done = running;
            uint8_t digest[20];
            sha1_final(&done, digest);
            hex20(digest, sha);
        }
        if (strcmp(sha, e->sha)) continue;
        /* Ascending length order: a match is at least as long as best. */
        if (best >= 0 && e->text_bytes == kc->entry[best].text_bytes &&
            e->tokens <= kc->entry[best].tokens) continue;
        best = cand[k].idx;
    }
    free(cand);
    return best;
}

int ds4_kvstore_find_text_prefix(ds4_kvstore *kc, const char *prompt_text,
                                 int model_id, int quant_bits, int ctx_size) {
    return ds4_kvstore_find_text_prefix_bound(kc, prompt_text, model_id,
                                              quant_bits, ctx_size, NULL);
}

int ds4_kvstore_try_load_text(ds4_kvstore *kc,
                              ds4_engine *engine,
                              ds4_session *session,
                              const char *prompt_text,
                              ds4_tokens *effective_prompt,
                              ds4_kvstore_load_result *result,
                              const ds4_kvstore_trailer_hooks *hooks,
                              bool responses_protocol) {
    return ds4_kvstore_try_load_text_bound(kc, engine, session, prompt_text,
                                           effective_prompt, result, hooks,
                                           responses_protocol, NULL);
}

/* Resume a session from a manifest: the state file first, because it carries the
 * header the row loads need, then every range the index names, in the order it
 * names them.  A segment that is missing or unreadable is a miss and nothing is
 * discarded -- the manifest is still exactly right for the request that wrote it,
 * and the search falls through to the next candidate the way a text mismatch
 * already does.  The row ranges are independent of each other, so an absent one
 * cannot be patched over by loading a neighbour: the session would come back with
 * holes where its attention rows should be. */
static bool kv_manifest_load_payload(ds4_kvstore *kc, ds4_session *session,
                                     ds4_kvstore_entry *hdr, FILE *manifest_fp,
                                     char *err, size_t errlen) {
    (void)manifest_fp;
    char *sp = kv_segment_path(kc, hdr->state_sha);
    FILE *fp = fopen(sp, "rb");
    if (!fp) {
        kv_logf(kc, DS4_KVSTORE_LOG_WARNING, "%s: kv cache segment miss file=%s",
                kv_log_name(kc), sp);
        /* The caller prints err on its refusal line.  Without it that line reads
         * `kv cache load failed ... : ` and stops -- which is every one of the twenty
         * refusals in ~/ds4-router.log on 2026-12-13.  The warning above carries the
         * full path; err carries the name, and the name is the segment's sha. */
        if (errlen)
            snprintf(err, errlen, "state segment %.40s is absent", hdr->state_sha);
        free(sp);
        return false;
    }
    uint32_t h[DS4_QWEN4_PAYLOAD_HEADER_FIELDS] = {0};
    /* The boundary list comes from the state segment's own boundary section (docs
     * §22): one entry per inherited short range.  The capacity is the number of
     * aligned depths below the checkpoint (rows/4 + 1). */
    uint32_t boundary_cap = hdr->tokens / 4u + 1u;
    uint32_t *boundary_rows = kv_xmalloc((size_t)boundary_cap * sizeof(*boundary_rows));
    uint32_t boundary_count = 0;
    int rc = ds4_session_load_state_payload(session, fp, hdr->state_bytes,
                                            h, DS4_QWEN4_PAYLOAD_HEADER_FIELDS,
                                            boundary_rows, boundary_cap, &boundary_count,
                                            err, errlen);
    fclose(fp);
    free(sp);
    if (rc != 0) { free(boundary_rows); return false; }
    if (h[7] != hdr->tokens) {
        if (errlen) snprintf(err, errlen,
                             "state segment holds %u rows, the manifest names %u",
                             h[7], hdr->tokens);
        free(boundary_rows);
        return false;
    }
    for (int i = 0; i < hdr->segment_count; i++) {
        char *p = kv_segment_path(kc, hdr->rows[i].name);
        FILE *rf = fopen(p, "rb");
        if (!rf) {
            kv_logf(kc, DS4_KVSTORE_LOG_WARNING, "%s: kv cache segment miss file=%s",
                    kv_log_name(kc), p);
            if (errlen)
                snprintf(err, errlen, "row segment %.40s is absent", hdr->rows[i].name);
            free(p);
            free(boundary_rows);
            return false;
        }
        rc = ds4_session_load_rows_payload(session, rf, hdr->rows[i].bytes, h,
                                           DS4_QWEN4_PAYLOAD_HEADER_FIELDS,
                                           hdr->rows[i].row_start, hdr->rows[i].row_end,
                                           boundary_rows, boundary_count, err, errlen);
        fclose(rf);
        free(p);
        if (rc != 0) { free(boundary_rows); return false; }
    }
    free(boundary_rows);
    /* Nothing to position: the manifest holds no payload, so its trailer begins right
     * after its index, which is where the caller already seeked this stream (the
     * version-aware seek in ds4_kvstore_try_load_text_bound).  An earlier version seeked
     * here by the size of the SEGMENTS, which put the trailer read gigabytes past the end
     * of the manifest -- the tool map, the session title and the vision identity would all
     * have been read from nothing. */
    return true;
}

/* One payload, whichever envelope names it. */
static bool kv_payload_load(ds4_kvstore *kc, ds4_session *session, ds4_kvstore_entry *hdr,
                            FILE *fp, char *err, size_t errlen) {
    if (hdr->version == DS4_KVSTORE_VERSION_MANIFEST)
        return kv_manifest_load_payload(kc, session, hdr, fp, err, errlen);
    return ds4_session_load_payload(session, fp, hdr->payload_bytes, err, errlen) == 0;
}

int ds4_kvstore_try_load_text_bound(ds4_kvstore *kc,
                                    ds4_engine *engine,
                                    ds4_session *session,
                                    const char *prompt_text,
                                    ds4_tokens *effective_prompt,
                                    ds4_kvstore_load_result *result,
                                    const ds4_kvstore_trailer_hooks *hooks,
                                    bool responses_protocol,
                                    const ds4_kvstore_lookup_bound *bound) {
    if (result) memset(result, 0, sizeof(*result));
    if (effective_prompt) effective_prompt->len = 0;
    if (!kc->enabled || !prompt_text) return 0;
    const int quant_bits = ds4_engine_routed_quant_bits(engine);
    if (!ds4_kvstore_quant_bits_supported(quant_bits)) return 0;
    const int model_id = ds4_engine_model_id(engine);
    const size_t prompt_bytes = strlen(prompt_text);
    int idx = ds4_kvstore_find_text_prefix_bound(kc, prompt_text, model_id,
                                                 quant_bits,
                                                 ds4_session_ctx(session), bound);
    if (idx < 0) return 0;

    ds4_kvstore_entry e = kc->entry[idx];
    char *path = kv_xstrdup(e.path);
    const double load_t0 = kv_now_sec();
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        /* G20. The manifest itself is not readable -- deleted under us, permissions,
         * an I/O error.  Nothing here may unlink what it cannot read (C11), so the
         * file stays, and a file that stays is a file the caller has to be able to
         * exclude.  The header was never read, so the depth comes from the inventory. */
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache load failed%s%s %s: manifest is not readable load=0.0 ms",
                kv_log_name(kc),
                responses_protocol ? " " : "",
                responses_protocol ? "RESPPROTO" : "",
                path);
        if (result) {
            result->path = path;
            result->rejected_depth = e.tokens;
        } else {
            free(path);
        }
        return 0;
    }
    uint32_t text_bytes = 0;
    ds4_kvstore_entry hdr = {0};
    const char *fail_reason = "invalid header";
    /* The index comes with the header for a manifest: the load below needs the
     * segment names from the file itself, not from the inventory that found it. */
    bool header_ok = kv_read_header_impl(fp, &hdr, &text_bytes, &hdr);
    char *cached_text = NULL;
    if (header_ok) {
        if (hdr.model_id != (uint8_t)model_id) {
            header_ok = false;
            fail_reason = "cached checkpoint was written for a different model";
        } else if ((uint64_t)text_bytes > prompt_bytes) {
            header_ok = false;
            fail_reason = "cached text is longer than prompt";
        } else {
            cached_text = kv_xmalloc((size_t)text_bytes + 1);
            /* Name the offset rather than trusting the position: reading a
             * manifest's index above left the file past its key text. */
            if (fseeko(fp, (off_t)(DS4_KVSTORE_FIXED_HEADER + 4ull), SEEK_SET) != 0 ||
                fread(cached_text, 1, text_bytes, fp) != text_bytes) {
                header_ok = false;
                fail_reason = "truncated cached text";
            } else {
                cached_text[text_bytes] = '\0';
                char text_sha[41];
                ds4_kvstore_sha1_bytes_hex(cached_text, text_bytes, text_sha);
                if (strcmp(text_sha, e.sha)) {
                    header_ok = false;
                    fail_reason = "cached text hash mismatch";
                } else if (!ds4_kvstore_byte_prefix_match(prompt_text, prompt_bytes,
                                                          cached_text, text_bytes)) {
                    header_ok = false;
                    fail_reason = "cached text prefix mismatch";
                }
            }
        }
    }
    char err[160] = {0};
    int loaded = 0;
    bool tail_rebuild_failed = false;
    /* The trailer authenticates a payload *before* any of it becomes live
     * state.  A checkpoint this request cannot match is a miss and is never
     * discarded: it stays exactly right for the request that wrote it. */
    if (header_ok && hooks && hooks->verify) {
        uint32_t reject_depth = 0;
        if (!hooks->verify(hooks->ud, fp, &hdr, text_bytes, hooks->verify_wanted,
                           &reject_depth)) {
            kv_logf(kc, DS4_KVSTORE_LOG_WARNING,
                    "%s: kv cache identity miss%s%s file=%s resume_below=%u",
                    kv_log_name(kc),
                    responses_protocol ? " " : "",
                    responses_protocol ? "RESPPROTO" : "",
                    path, reject_depth);
            /* I-13. The file is kept and nothing loads, but the caller learns two
             * things it could not learn before: which file refused, and the depth
             * below which this request can still resume. D-6 was exactly this -- the
             * path was freed here, the walk never saw a rejection, and the turn
             * rebuilt from token zero. */
            if (result) {
                result->path = path;
                result->rejected_depth = reject_depth;
                path = NULL;
            } else {
                free(path);
            }
            fclose(fp);
            free(cached_text);
            ds4_kvstore_entry_free(&hdr);
            return 0;
        }
    }
    /* Point the stream at the trailer before the payload load: the index read
     * inside the header (manifest) or the text read above leaves it elsewhere,
     * and the trailer load reads from the current position.  For a whole file
     * the target is where the stream already sits, and the payload loader
     * continues from it.  It runs for any hook set, not only one that
     * verifies, because the trailer read must not depend on the verify hook.
     * A manifest's trailer sits behind its index; the old gate on hooks->verify
     * only held because the server always passes a verify hook on the load
     * path, and every other caller read the index magic instead of the
     * trailer. */
    if (header_ok && hooks &&
        fseeko(fp, (off_t)(DS4_KVSTORE_FIXED_HEADER + 4ull + text_bytes +
                           (hdr.version == DS4_KVSTORE_VERSION_MANIFEST ? hdr.index_bytes : 0)),
               SEEK_SET) != 0)
        header_ok = false;
    if (header_ok && kv_payload_load(kc, session, &hdr, fp, err, sizeof(err)))
    {
        const ds4_tokens *loaded_tokens = ds4_session_tokens(session);
        if (loaded_tokens && loaded_tokens->len == (int)hdr.tokens) {
            loaded = (int)hdr.tokens;
            if (effective_prompt) {
                /* The cache lookup was by bytes, but the graph state is still
                 * the exact token history stored in the payload.  Build the
                 * prompt from that exact history and tokenize only the text
                 * suffix after the byte prefix. */
                size_t suffix_off = ds4_kvstore_text_suffix_offset(
                    cached_text, prompt_text, text_bytes, hdr.ext_flags,
                    loaded_tokens, ds4_token_eos(engine), ds4_engine_is_qwen4(engine));
                if (hooks && hooks->vision_tail) {
                    /* Multimodal: the suffix carries image markers, and a text
                     * tokenizer turns each into a few literal tokens instead of
                     * the placeholder rows the payload's KV rows came from.  A
                     * prompt short by those rows is what the engine then refuses
                     * with "image span does not cover image placeholder
                     * tokens" -- measured 2026-11-14 19:28:13 as a 500 to the
                     * client and a destroyed checkpoint.  Refuse the load here
                     * instead: a miss, never a discard, because the file is
                     * still exactly right for the request that wrote it. */
                    if (!ds4_kvstore_build_prompt_with_vision_suffix(
                            engine, loaded_tokens, prompt_text, suffix_off,
                            hooks->vision_tail, effective_prompt)) {
                        tail_rebuild_failed = true;
                    }
                } else {
                    ds4_kvstore_build_prompt_from_exact_prefix_and_text_suffix(
                        engine, loaded_tokens, prompt_text,
                        bound ? bound->prompt_segs : NULL,
                        bound ? bound->prompt_seg_count : 0u,
                        suffix_off,
                        effective_prompt);
                }
            }
            if (tail_rebuild_failed) {
                ds4_session_invalidate(session);
                loaded = 0;
            } else if (hooks && hooks->load && (hdr.ext_flags & hooks->ext_flag)) {
                hooks->load(hooks->ud, fp, hooks->load_wanted);
            }
            if (tail_rebuild_failed) {
                kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                        "%s: kv cache vision tail refused%s%s tokens=%d images=%d file=%s",
                        kv_log_name(kc),
                        responses_protocol ? " " : "",
                        responses_protocol ? "RESPPROTO" : "",
                        (int)hdr.tokens,
                        hooks && hooks->vision_tail ? hooks->vision_tail->count : 0,
                        path);
            }
        } else {
            ds4_session_invalidate(session);
            unlink(path);
            if (hdr.segment_count || hdr.state_sha[0]) {
                /* The manifest is gone, so what it alone owned is now unclaimed.
                 * Re-read the directory first: the release test asks who still
                 * names each segment, and a stale inventory would still name this
                 * one. */
                kv_cache_refresh(kc);
                kv_manifest_drop_orphans(kc, &hdr);
            }
            kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                    "%s: kv cache discarded corrupt text-prefix payload%s%s %s",
                    kv_log_name(kc),
                    responses_protocol ? " " : "",
                    responses_protocol ? "RESPPROTO" : "",
                    path);
        }
    } else {
        if (header_ok) ds4_session_invalidate(session);
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache load failed%s%s %s: %s load=%.1f ms",
                kv_log_name(kc),
                responses_protocol ? " " : "",
                responses_protocol ? "RESPPROTO" : "",
                path,
                header_ok ? err : fail_reason,
                (kv_now_sec() - load_t0) * 1000.0);
    }
    fclose(fp);

    if (loaded > 0) {
        const double load_ms = (kv_now_sec() - load_t0) * 1000.0;
        kc->continued_last_store_tokens = loaded;
        const char *key_kind = ds4_kvstore_key_kind(hdr.ext_flags);
        ds4_kvstore_touch_file(path, hdr.hits + 1);
        kv_logf(kc, DS4_KVSTORE_LOG_KVCACHE,
                "%s: kv cache hit text%s%s tokens=%d text=%u quant=%u key=%s load=%.1f ms file=%s",
                kv_log_name(kc),
                responses_protocol ? " " : "",
                responses_protocol ? "RESPPROTO" : "",
                loaded, text_bytes, hdr.quant_bits, key_kind, load_ms, path);
        if (result) {
            result->tokens = loaded;
            result->text_bytes = text_bytes;
            result->quant_bits = hdr.quant_bits;
            result->ext_flags = hdr.ext_flags;
            result->load_ms = load_ms;
            result->path = kv_xstrdup(path);
        }
    }
    if (loaded == 0 && result && !result->path) {
        /* G20, and the reason this function now names every candidate it keeps.
         * Every failure above that leaves the file on disk -- a state segment the
         * retire rule unlinked, a header that will not parse, a cached text whose hash
         * does not match its own index, a vision tail the request could not splice --
         * used to return 0 with result->path NULL.  The caller can only retry on a
         * named file, so `if (!retry_shorter) break;` ended the entire disk search and
         * the turn rebuilt from token zero: twenty such events in ~/ds4-router.log on
         * 2026-12-13, every one of them followed by `chat ctx=0..`, the worst a
         * 318,956-token rebuild in 382.6 s on the door that serves the owner's agent,
         * while readable heads sat shallower in the same store.  An identity refusal
         * already handed this pair back (I-13); these failures never had one.
         * The depth is the file's own frontier: this checkpoint is unusable, and
         * everything at or below that depth stays a candidate -- including a second
         * file at the same depth, which the name, not the depth, is what excludes.
         * The discard path names its file too: it is already unlinked, so the entry on
         * the caller's exclude list costs the walk nothing and buys it another look. */
        const uint32_t depth = hdr.tokens ? hdr.tokens : e.tokens;
        result->path = kv_xstrdup(path);
        result->rejected_depth = depth;
    }
    free(cached_text);
    free(path);
    ds4_kvstore_entry_free(&hdr);
    return loaded;
}

void ds4_kvstore_load_result_free(ds4_kvstore_load_result *result) {
    if (!result) return;
    free(result->path);
    memset(result, 0, sizeof(*result));
}
