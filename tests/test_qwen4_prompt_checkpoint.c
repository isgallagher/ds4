/* Optional real Qwen Metal checkpoint oracle; not part of default make test.
 *
 * Build: make tests/test_qwen4_prompt_checkpoint
 * Run: ./tests/test_qwen4_prompt_checkpoint MODEL PROMPT PREFIX APPEND NEW_DIR
 * Use tests/long_context_story_prompt.txt as PROMPT, PREFIX=16384 or 131072,
 * and APPEND=1, 8 or 8192. Run the six combinations serially with no server or
 * other model process. Native ctx262144/chunk8192, one active session at a time.
 * The native Q4 matrix requires ample memory (128 GiB host used locally).
 * NEW_DIR must not exist; retain five payload files plus the isolated cache.
 * Allow room for several full states and temporary payload staging on disk.
 *
 * This compares valid serialized state and full logits at equal computational
 * boundaries, including a nonzero-temperature speculative-API history frozen in-process.
 * MTP capability is required; draft acceptance or cycle counts are not asserted.
 * The opaque visible key/trailer tests storage transport; it does not test the
 * HTTP renderer/tool-ID map or equivalence to ordinary sampled generation.
 */
#include "ds4.h"
#include "ds4_kvstore.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <sys/stat.h>

static void check(int ok, const char *why) {
    if (!ok) {
        fprintf(stderr, "Qwen prompt checkpoint failed: %s\n", why);
        exit(1);
    }
}

static int number(const char *text) {
    char *end;
    long n = strtol(text, &end, 10);
    check(text[0] && !*end && n >= 0 && n <= 131072, "integer argument");
    return (int)n;
}

static void path_join(char *out, size_t cap, const char *dir, const char *name) {
    int n = snprintf(out, cap, "%s/%s", dir, name);
    check(n >= 0 && (size_t)n < cap, "output path length");
}

static char *read_text(const char *path) {
    FILE *fp = fopen(path, "rb");
    check(fp != NULL, "prompt open");
    check(!fseek(fp, 0, SEEK_END), "prompt seek");
    long n = ftell(fp);
    check(n > 0 && !fseek(fp, 0, SEEK_SET), "prompt size");
    char *text = malloc((size_t)n + 1);
    check(text != NULL, "prompt allocation");
    check(fread(text, 1, (size_t)n, fp) == (size_t)n, "prompt read");
    text[n] = 0;
    check(!fclose(fp), "prompt close");
    return text;
}

static void logits(ds4_session *s, float *out, int vocab) {
    check(ds4_session_copy_logits(s, out, vocab) == vocab, "logits copy");
    for (int i = 0; i < vocab; i++) check(isfinite(out[i]), "finite logits");
}

static void save_payload(ds4_session *s, const char *path) {
    FILE *fp = fopen(path, "wbx");
    check(fp != NULL, "fresh payload file");
    char err[256] = {0};
    check(!ds4_session_save_payload(s, fp, err, sizeof(err)), err);
    check(!fclose(fp), "payload close");
}

static void equal_payloads(const char *a, const char *b) {
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    check(fa && fb, "payload compare open");
    unsigned char x[65536], y[65536];
    for (;;) {
        size_t nx = fread(x, 1, sizeof(x), fa), ny = fread(y, 1, sizeof(y), fb);
        check(nx == ny && !memcmp(x, y, nx), "valid serialized payload changed");
        if (nx < sizeof(x)) {
            check(!ferror(fa) && !ferror(fb), "payload compare read");
            break;
        }
    }
    check(!fclose(fa) && !fclose(fb), "payload compare close");
}

static FILE *fresh_file(const char *path) {
    FILE *fp = fopen(path, "wbx");
    check(fp != NULL, "fresh compartment file");
    return fp;
}

static void copy_prefix(const char *src_path, const char *dst, uint64_t bytes) {
    /* The destination is a scratch buffer this test reuses between fixtures,
     * so the open truncates instead of demanding a fresh path. */
    FILE *in = fopen(src_path, "rb"), *out = fopen(dst, "wb");
    check(in && out, "truncation open");
    unsigned char buffer[65536];
    while (bytes > 0) {
        size_t want = bytes < sizeof(buffer) ? (size_t)bytes : sizeof(buffer);
        size_t got = fread(buffer, 1, want, in);
        check(got == want && fwrite(buffer, 1, got, out) == got, "truncation copy");
        bytes -= got;
    }
    check(!fclose(in) && !fclose(out), "truncation close");
}

/* What a segment weighs on disk is what the store bills it for. */
static uint64_t file_bytes(const char *path) {
    struct stat st;
    check(!stat(path, &st), "segment stat");
    return (uint64_t)st.st_size;
}

static void equal_files(const char *a, const char *b, const char *what) {
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    check(fa && fb, "file compare open");
    unsigned char x[65536], y[65536];
    for (;;) {
        size_t nx = fread(x, 1, sizeof(x), fa), ny = fread(y, 1, sizeof(y), fb);
        check(nx == ny && !memcmp(x, y, nx), what);
        if (nx < sizeof(x)) {
            check(!ferror(fa) && !ferror(fb), "file compare read");
            break;
        }
    }
    check(!fclose(fa) && !fclose(fb), "file compare close");
}

static bool trailer_size(void *ud, const char *text, uint64_t *bytes) {
    (void)ud; (void)text;
    *bytes = 8;
    return true;
}

static bool trailer_write(void *ud, FILE *fp, const char *text, uint64_t *bytes) {
    (void)ud; (void)text;
    *bytes = 8;
    return fwrite("QWENMAP1", 1, 8, fp) == 8;
}

static int trailer_load(void *ud, FILE *fp, const void *wanted) {
    (void)wanted;
    char bytes[8];
    check(fread(bytes, 1, 8, fp) == 8 && !memcmp(bytes, "QWENMAP1", 8), "trailer roundtrip");
    (*(int *)ud)++;
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 6) {
        fprintf(stderr, "usage: %s MODEL PROMPT PREFIX APPEND(1|8|8192) NEW_DIR\n", argv[0]);
        return 2;
    }
    int prefix = number(argv[3]), append = number(argv[4]);
    check(prefix >= 16384 && prefix <= 131072 &&
          (append == 1 || append == 8 || append == 8192), "arguments");
    check(!mkdir(argv[5], 0700), "new output directory only");
    char cache[4096], before[4096], after[4096], expected[4096], restored[4096], loaded_path[4096];
    char state_path[4096], seg_a[4096], seg_b[4096], joined_again[4096], scratch[4096];
    path_join(cache, sizeof(cache), argv[5], "kv");
    path_join(before, sizeof(before), argv[5], "before.payload");
    path_join(after, sizeof(after), argv[5], "after.payload");
    path_join(expected, sizeof(expected), argv[5], "expected.payload");
    path_join(restored, sizeof(restored), argv[5], "restored.payload");
    path_join(loaded_path, sizeof(loaded_path), argv[5], "loaded.payload");
    path_join(scratch, sizeof(scratch), argv[5], "scratch.payload");
    path_join(joined_again, sizeof(joined_again), argv[5], "joined_again.payload");
    path_join(seg_b, sizeof(seg_b), argv[5], "seg_b.payload");
    path_join(seg_a, sizeof(seg_a), argv[5], "seg_a.payload");
    path_join(state_path, sizeof(state_path), argv[5], "state_path.payload");
    ds4_engine_options options = {
        .model_path = argv[1], .backend = DS4_BACKEND_METAL, .n_threads = 1,
        .context_size = 262144, .prefill_chunk = 8192, .warm_weights = true,
        .glm_mtp = true, .dspark_exact_sampling = false,
    };
    ds4_engine *engine = NULL;
    check(!ds4_engine_open(&engine, &options), "engine open");
    check(ds4_engine_is_qwen4(engine), "Qwen model");
    check(ds4_engine_mtp_draft_tokens(engine) > 1, "Qwen model with MTP support");
    char *text = read_text(argv[2]);
    ds4_tokens fixture = {0}, prompt = {0};
    ds4_tokenize_text(engine, text, &fixture);
    free(text);
    check(fixture.len > 0, "nonempty fixture");
    for (int i = 0; i < prefix; i++) ds4_tokens_push(&prompt, fixture.v[i % fixture.len]);
    ds4_session *session = NULL;
    char err[256] = {0};
    check(!ds4_session_create(&session, engine, 262144), "session create");
    check(!ds4_session_sync(session, &prompt, err, sizeof(err)), err);
    uint64_t rng = 12345;
    int generated = 0;
    while (generated < 32) {
        int token = ds4_session_sample(session, 0.6f, 0, 1.0f, 0.05f, &rng);
        check(token >= 0, "sample");
        int ids[4];
        int n = ds4_session_eval_speculative(session, token, 32 - generated, -1,
                  0.6f, 0, 1.0f, 0.05f, &rng, ids, 4, err, sizeof(err));
        check(n > 0 && n <= 4 && n <= 32 - generated, "speculative history count");
        generated += n;
    }
    ds4_tokens frontier = {0};
    ds4_tokens_copy(&frontier, ds4_session_tokens(session));
    check(frontier.len == prefix + 32, "history frontier length");
    int vocab = ds4_engine_vocab_size(engine);
    size_t row_bytes = (size_t)vocab * sizeof(float);
    float *start = malloc(row_bytes), *a = malloc(row_bytes);
    float *b = malloc(row_bytes), *next_row = malloc(row_bytes);
    check(start && a && b && next_row, "row allocation");
    logits(session, start, vocab);
    save_payload(session, before);
    ds4_kvstore store = {0};
    check(ds4_kvstore_open(&store, cache, 256000, false,
          ds4_kvstore_default_options(), "qwen-checkpoint-test", NULL, NULL), "cache open");
    int trailer_seen = 0;
    ds4_kvstore_trailer_hooks hooks = {
        .ud = &trailer_seen, .ext_flag = DS4_KVSTORE_EXT_TOOL_MAP,
        .serialized_size = trailer_size, .write = trailer_write, .load = trailer_load,
    };
    const char *key = "Qwen synthetic visible prefix";
    check(ds4_kvstore_store_live_prefix_text(&store, engine, session,
          &frontier, frontier.len, "near-tail", key,
          DS4_KVSTORE_EXT_RESPONSES_VISIBLE, "responses-prompt", &hooks, err, sizeof(err)), err);
    logits(session, b, vocab);
    check(!memcmp(start, b, row_bytes), "save changed logits");
    check(ds4_tokens_starts_with(ds4_session_tokens(session), &frontier) &&
          ds4_session_tokens(session)->len == frontier.len, "save changed tokens");
    save_payload(session, after);
    equal_payloads(before, after);
    ds4_tokens extended = {0};
    ds4_tokens_copy(&extended, &frontier);
    for (int i = 0; i < append; i++) ds4_tokens_push(&extended, fixture.v[i % fixture.len]);
    check(!ds4_session_sync(session, &extended, err, sizeof(err)), err);
    logits(session, a, vocab);
    int next = ds4_session_argmax(session);
    check(next >= 0 && !ds4_session_eval(session, next, err, sizeof(err)), err);
    logits(session, next_row, vocab);
    save_payload(session, expected);
    ds4_session_free(session);
    session = NULL;
    check(!ds4_session_create(&session, engine, 262144), "restored session");
    ds4_tokens effective = {0};
    ds4_kvstore_load_result loaded = {0};
    char incoming[128];
    snprintf(incoming, sizeof(incoming), "%s suffix", key);
    check(ds4_kvstore_try_load_text(&store, engine, session, incoming,
          &effective, &loaded, &hooks, true) == frontier.len, "visible key load");
    check((loaded.ext_flags & DS4_KVSTORE_EXT_RESPONSES_VISIBLE) &&
          trailer_seen == 1, "visible flag/trailer");
    check(ds4_tokens_starts_with(&effective, &frontier) &&
          effective.len > frontier.len, "exact tokens plus suffix");
    logits(session, b, vocab);
    check(!memcmp(start, b, row_bytes), "restored frontier logits");
    check(ds4_tokens_starts_with(ds4_session_tokens(session), &frontier) &&
          ds4_session_tokens(session)->len == frontier.len, "restored frontier tokens");
    save_payload(session, loaded_path);
    equal_payloads(before, loaded_path);

    /* The production path on the model (M25 step 3).  Everything above writes and
     * reads one whole-payload file; the server now writes a manifest whose payload
     * lives in separate segment files.  This is the only place that can prove the
     * segments rebuild the same session: the same frontier, the same logits, and a
     * whole-payload save byte-identical to the one taken before anything was
     * written.  A failure here is a wrong checkpoint in production, so it is
     * asserted rather than measured. */
    {
        const char *seg_key = "Qwen synthetic compartment prefix";
        const ds4_tokens *now_tokens = ds4_session_tokens(session);
        check(ds4_kvstore_store_live_prefix_segments(&store, engine, session,
              now_tokens, now_tokens->len, "near-tail", seg_key,
              DS4_KVSTORE_EXT_RESPONSES_VISIBLE, "responses-prompt", &hooks,
              DS4_KVSTORE_SEGMENT_TOKENS, NULL, 0u, NULL, err, sizeof(err)), err);
        ds4_session *from_segments = NULL;
        check(!ds4_session_create(&from_segments, engine, 262144), "segment store session");
        ds4_tokens seg_effective = {0};
        ds4_kvstore_load_result seg_loaded = {0};
        char seg_incoming[128];
        snprintf(seg_incoming, sizeof(seg_incoming), "%s suffix", seg_key);
        check(ds4_kvstore_try_load_text(&store, engine, from_segments, seg_incoming,
              &seg_effective, &seg_loaded, &hooks, true) == frontier.len,
              "a checkpoint written as segments did not load back");
        logits(from_segments, b, vocab);
        check(!memcmp(start, b, row_bytes), "segment restore changed the frontier logits");
        save_payload(from_segments, joined_again);
        equal_files(before, joined_again, "a checkpoint restored from segments is not the same session");
        ds4_kvstore_load_result_free(&seg_loaded);
        ds4_tokens_free(&seg_effective);
        ds4_session_free(from_segments);
    }

    /* Compartments (M25 step 1).  The state segment plus the row segments of
     * [0, rows) cover every payload byte exactly once, and a session rebuilt from
     * those segments must write that same whole payload again.  They are not a
     * concatenation of the whole-payload file: that file interleaves the two sides
     * layer by layer, while a segment holds one side of one range.  Row segments
     * are addressed by range, so they may be loaded in any order; coverage of [0, rows)
     * is the caller's bookkeeping, which is why a truncated or mis-sized segment is
     * the refusal this checks for, not a late one. */
    {
        const uint32_t rows_total = (uint32_t)ds4_session_tokens(session)->len;
        const uint32_t split_at = 16384u;
        check(rows_total % 4u == 0u && split_at > 0u && split_at < rows_total, "compartment row count");
        uint64_t state_bytes = ds4_session_payload_state_bytes(session);
        check(state_bytes > 0, "state byte count");
        check(ds4_session_payload_row_bytes(rows_total) ==
                  ds4_session_payload_row_bytes(split_at) +
                  ds4_session_payload_row_bytes(rows_total - split_at),
              "row byte count does not add across a segment boundary");
        FILE *fp = fresh_file(state_path);
        check(!ds4_session_save_state_payload(session, fp, NULL, 0u, err, sizeof(err)), err);
        check(!fclose(fp), "state segment close");
        fp = fresh_file(seg_a);
        check(!ds4_session_save_rows_payload(session, fp, 0u, split_at, err, sizeof(err)), err);
        check(!fclose(fp), "row segment a close");
        fp = fresh_file(seg_b);
        check(!ds4_session_save_rows_payload(session, fp, split_at, rows_total, err, sizeof(err)), err);
        check(!fclose(fp), "row segment b close");
        /* The store bills a checkpoint by what its segments weigh, so the byte
         * counts the engine publishes have to agree with the bytes on disk.  The
         * frontier segment is the one that can drift: the predictor block holds no
         * row for the last token, so it is short by exactly that row. */
        const uint64_t state_written = file_bytes(state_path);
        const uint64_t seg_a_bytes = file_bytes(seg_a);
        const uint64_t seg_b_bytes = file_bytes(seg_b);
        check(state_written == state_bytes, "the state count is not the state segment");
        check(seg_a_bytes == ds4_session_payload_row_bytes(split_at),
              "an interior row segment is not the size its range predicts");
        check(seg_b_bytes <= ds4_session_payload_row_bytes(rows_total - split_at),
              "a frontier row segment is longer than its range predicts");
        check(state_bytes + seg_a_bytes + seg_b_bytes == ds4_session_payload_bytes(session),
              "the segments do not cover the whole payload exactly once");

        ds4_session *probe = NULL;
        check(!ds4_session_create(&probe, engine, 262144), "compartment probe session");
        uint32_t header[DS4_QWEN4_PAYLOAD_HEADER_FIELDS] = {0};
        /* The state file holds exactly state_bytes, so the trailing-byte
         * fixture is the whole file plus one written byte: a prefix copy of
         * state_bytes + 1 asks the file for a byte it does not have, and the
         * copy is what fails, not the reader the check exists to refuse. */
        copy_prefix(state_path, scratch, state_bytes);
        {
            FILE *fa = fopen(scratch, "ab");
            check(fa != NULL, "trailing state append open");
            check(fputc(0, fa) == 0 && !fclose(fa), "trailing state append");
        }
        fp = fopen(scratch, "rb");
        check(fp != NULL, "trailing state open");
        check(ds4_session_load_state_payload(probe, fp, state_bytes + 1u, header,
              DS4_QWEN4_PAYLOAD_HEADER_FIELDS, NULL, 0u, NULL, err, sizeof(err)) != 0,
              "a state segment with a trailing byte was accepted");
        check(!fclose(fp), "trailing state close");
        copy_prefix(seg_a, scratch, seg_a_bytes - 1u);
        fp = fopen(scratch, "rb");
        check(fp != NULL, "truncated segment open");
        check(ds4_session_load_state_payload(probe, fp, state_bytes, header,
              DS4_QWEN4_PAYLOAD_HEADER_FIELDS, NULL, 0u, NULL, err, sizeof(err)) != 0,
              "a state load was answered from a row segment");
        check(!fclose(fp), "row segment reopen");
        fp = fopen(scratch, "rb");
        check(fp != NULL, "row segment reopen");
        check(ds4_session_load_rows_payload(probe, fp,
              seg_a_bytes - 1u, header,
              DS4_QWEN4_PAYLOAD_HEADER_FIELDS, 0u, split_at, NULL, 0u, err, sizeof(err)) != 0,
              "a truncated row segment was accepted");
        check(!fclose(fp), "truncated segment close");
        fp = fopen(seg_a, "rb");
        check(fp != NULL, "wrong-range segment open");
        check(ds4_session_load_rows_payload(probe, fp, seg_a_bytes, header,
              DS4_QWEN4_PAYLOAD_HEADER_FIELDS, 0u, split_at - 4u, NULL, 0u, err, sizeof(err)) != 0,
              "a row segment was accepted for a range it does not hold");
        check(!fclose(fp), "wrong-range segment close");
        fp = fopen(seg_b, "rb");
        check(fp != NULL, "frontier segment open");
        check(ds4_session_load_rows_payload(probe, fp, seg_b_bytes + 4u, header,
              DS4_QWEN4_PAYLOAD_HEADER_FIELDS, split_at, rows_total, NULL, 0u, err, sizeof(err)) != 0,
              "a frontier row segment was accepted at the wrong length");
        check(!fclose(fp), "frontier segment close");
        check(ds4_session_load_rows_payload(probe, NULL, 0u, header,
              DS4_QWEN4_PAYLOAD_HEADER_FIELDS, 1u, 2u, NULL, 0u, err, sizeof(err)) != 0,
              "an off-boundary row range was accepted");
        /* A conversation stops at any row count, so the frontier end is allowed to
         * stay unaligned while an interior boundary may not. */
        check(ds4_session_load_rows_payload(probe, NULL, 0u, header,
              DS4_QWEN4_PAYLOAD_HEADER_FIELDS, split_at, rows_total - 1u, NULL, 0u, err, sizeof(err)) != 0,
              "an unaligned interior row end was accepted");
        ds4_session_free(probe);

        ds4_session *rebuilt = NULL;
        check(!ds4_session_create(&rebuilt, engine, 262144), "compartment session");
        fp = fopen(state_path, "rb");
        check(fp != NULL, "state segment open");
        check(!ds4_session_load_state_payload(rebuilt, fp, state_bytes, header,
              DS4_QWEN4_PAYLOAD_HEADER_FIELDS, NULL, 0u, NULL, err, sizeof(err)), err);
        check(!fclose(fp), "state segment close");
        check(header[7] == rows_total, "state header row count");
        fp = fopen(seg_b, "rb");
        check(fp != NULL, "row segment b open");
        check(!ds4_session_load_rows_payload(rebuilt, fp,
              seg_b_bytes, header,
              DS4_QWEN4_PAYLOAD_HEADER_FIELDS, split_at, rows_total, NULL, 0u, err, sizeof(err)), err);
        check(!fclose(fp), "row segment b close");
        fp = fopen(seg_a, "rb");
        check(fp != NULL, "row segment a open");
        check(!ds4_session_load_rows_payload(rebuilt, fp,
              seg_a_bytes, header,
              DS4_QWEN4_PAYLOAD_HEADER_FIELDS, 0u, split_at, NULL, 0u, err, sizeof(err)), err);
        check(!fclose(fp), "row segment a close");
        /* The production section above already wrote this path; the fresh-file
         * save demands a new one, so reset it before the rebuild rewrites it. */
        check(!unlink(joined_again), "joined_again reset");
        save_payload(rebuilt, joined_again);
        equal_files(before, joined_again, "a compartment rebuild changed the payload");
        ds4_session_free(rebuilt);
    }
    check(!ds4_session_sync(session, &extended, err, sizeof(err)), err);
    logits(session, b, vocab);
    check(!memcmp(a, b, row_bytes), "same-boundary append logits");
    check(!ds4_session_eval(session, next, err, sizeof(err)), err);
    logits(session, b, vocab);
    check(!memcmp(next_row, b, row_bytes), "next decode logits");
    save_payload(session, restored);
    equal_payloads(expected, restored);
    printf("Qwen checkpoint PASS model=%s prompt=%s prefix=%d history=%d frontier=%d append=%d next=%d vocab=%d\n",
           argv[1], argv[2], prefix, generated, frontier.len, append, next, vocab);
    ds4_kvstore_load_result_free(&loaded);
    ds4_tokens_free(&effective); ds4_tokens_free(&extended); ds4_tokens_free(&frontier);
    ds4_tokens_free(&fixture); ds4_tokens_free(&prompt);
    free(start); free(a); free(b); free(next_row);
    ds4_kvstore_close(&store);
    ds4_session_free(session);
    ds4_engine_close(engine);
    return 0;
}
