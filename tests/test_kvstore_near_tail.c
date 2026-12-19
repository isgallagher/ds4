/* Actual supplementary kvstore regression. Tiny mock session payloads
 * exercise file publication, eligibility and ownership, not model arithmetic. */
#include "ds4.h"
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
struct ds4_engine {
    int qwen;
    int model_id;
};
struct ds4_session {
    ds4_tokens tokens;
    uint32_t state[4];
};
static char fixture_dir[256];
static bool override_payload_size;
static uint64_t reported_payload_bytes;
/* The range that ends at the conversation's own frontier is short by one predictor row
 * (ds4.c sizes the predictor layer by rows-1).  It is deliberately NOT a multiple of the
 * per-token rate, so nothing in the store can get away with assuming a whole token is
 * missing.  The pre-compartment fixtures leave it at 0. */
static uint32_t mock_pred_row;
static int fail_stage, fail_write, fail_rename, stage_calls;
static int fail_dir,fail_read_dir;
static const char *fail_unlink_path;
static const char *fail_update_path,*fail_read_path;
static int fixture_rename(const char *from, const char *to) {
    if (fail_rename) {
        errno=EIO;
        return -1;
    }
    return rename(from,to);
}
static DIR *fixture_opendir(const char *path){
    if(fail_dir){
        errno=EACCES;
        return NULL;
    }
    return opendir(path);
}
static struct dirent *fixture_readdir(DIR *dir){
    if(fail_read_dir){
        errno=EIO;
        return NULL;
    }
    return readdir(dir);
}
static int fixture_unlink(const char *path){
    if(fail_unlink_path&&!strcmp(path,fail_unlink_path)){
        errno=EIO;
        return -1;
    }
    return unlink(path);
}
static FILE *fixture_fopen(const char *path,const char *mode){
    if((fail_update_path&&!strcmp(path,fail_update_path)&&!strcmp(mode,"r+b"))||(fail_read_path&&!strcmp(path,fail_read_path)&&!strcmp(mode,"rb"))){
        errno=EACCES;
        return NULL;
    }
    return fopen(path,mode);
}
#define rename fixture_rename
#define opendir fixture_opendir
#define readdir fixture_readdir
#define unlink fixture_unlink
#define fopen fixture_fopen
#include "../ds4_kvstore.c"
#undef rename
#undef opendir
#undef readdir
#undef unlink
#undef fopen
void ds4_tokens_push(ds4_tokens *t,int x) {
    if(t->len==t->cap){
        t->cap=t->cap?t->cap*2:16;
        t->v=realloc(t->v,(size_t)t->cap*sizeof(int));
        assert(t->v);
    }
    t->v[t->len++]=x;
}
void ds4_tokens_free(ds4_tokens *t){
    free(t->v);
    memset(t,0,sizeof(*t));
}
/* A checkpoint-shaped file the sweep can judge with no model: the fixed header
 * plus a fixed body, written under an envelope the caller chooses.  The name is
 * already the shape this store owns, so the only work left is the header. */
static void write_envelope(const char *path, uint32_t version, uint8_t abi,
                           uint32_t frame, size_t body, uint8_t ext) {
    uint8_t h[DS4_KVSTORE_FIXED_HEADER];
    ds4_kvstore_fill_header(h, 0, 4, DS4_KVSTORE_REASON_NEAR_TAIL, ext, 4096, 0, 32768,
                            1000, 1000, body);
    h[3] = (uint8_t)version;
    h[20] = abi;
    kv_header_set_frame(h, frame);
    FILE *fp = fopen(path, "wb");
    assert(fp);
    assert(fwrite(h, 1, sizeof(h), fp) == sizeof(h));
    /* the 4-byte key-text length the header reader expects after the header, then
     * the payload: without it a file this build keeps is unreadable as a checkpoint
     * and the inventory treats it as an unclaimed segment (measured 2026-12-15). */
    uint8_t tb[4] = { 0, 0, 0, 0 };
    assert(fwrite(tb, 1, sizeof(tb), fp) == sizeof(tb));
    for (size_t i = 0; i < body; i++) fputc((int)(i & 0xff), fp);
    assert(!fclose(fp));
}
/* The sweep's own reporting is part of the acceptance, so the test reads the
 * lines the operator would read. */
static char sweep_log_buf[16384];
static size_t sweep_log_len;
/* Capture for T-18: the store's log is a callback, so a test that wants to read what
 * the store said installs this one and searches the buffer. */
static char cap_log[1 << 16];
static size_t cap_log_n;
static void cap_log_add(void *ud, ds4_kvstore_log_type type, const char *msg) {
    (void)ud;
    (void)type;
    const size_t n = strlen(msg);
    if (cap_log_n + n + 2 < sizeof(cap_log)) {
        memcpy(cap_log + cap_log_n, msg, n);
        cap_log_n += n;
        cap_log[cap_log_n++] = '\n';
        cap_log[cap_log_n] = 0;
    }
}

static void sweep_log(void *ud, ds4_kvstore_log_type type, const char *msg) {
    (void)ud;
    (void)type;
    size_t n = strlen(msg);
    if (sweep_log_len + n + 2 < sizeof(sweep_log_buf)) {
        memcpy(sweep_log_buf + sweep_log_len, msg, n);
        sweep_log_len += n;
        sweep_log_buf[sweep_log_len++] = '\n';
        sweep_log_buf[sweep_log_len] = 0;
    }
}
static void sweep_log_reset(void) {
    sweep_log_buf[0] = 0;
    sweep_log_len = 0;
}
void ds4_tokens_copy(ds4_tokens *to,const ds4_tokens *from){
    to->len=0;
    for(int i=0;i<from->len;i++)ds4_tokens_push(to,from->v[i]);
}
bool ds4_tokens_starts_with(const ds4_tokens *t,const ds4_tokens *p){
    return t->len>=p->len&&!memcmp(t->v,p->v,(size_t)p->len*sizeof(int));
}
int ds4_engine_routed_quant_bits(ds4_engine *e){
    (void)e;
    return 4;
}
int ds4_engine_model_id(ds4_engine *e){
    return e->model_id;
}
bool ds4_engine_is_qwen4(ds4_engine *e){
    return e->qwen!=0;
}
uint32_t ds4_engine_prefill_chunk(ds4_engine *e){
    (void)e;
    return 8192;
}
int ds4_token_eos(ds4_engine *e){
    (void)e;
    return -1;
}
char *ds4_token_text(ds4_engine *e,int id,size_t *n){
    (void)e;
    char *p=malloc(2);
    assert(p);
    p[0]=(char)('a'+id%26);
    p[1]=0;
    *n=1;
    return p;
}
void ds4_tokenize_rendered_chat(ds4_engine *e,const char *s,ds4_tokens *t){
    (void)e;
    for(;*s;s++)ds4_tokens_push(t,(unsigned char)*s);
}
void ds4_tokenize_segmented(ds4_engine *e,const char *s,const ds4_prompt_segment *segs,
                            uint32_t n,size_t from,ds4_tokens *t){
    (void)segs; (void)n; (void)from;
    ds4_tokenize_rendered_chat(e,s,t);
}
const ds4_tokens *ds4_session_tokens(ds4_session *s){
    return &s->tokens;
}
int ds4_session_ctx(ds4_session *s){
    (void)s;
    return 262144;
}
void ds4_session_invalidate(ds4_session *s){
    s->tokens.len=0;
}
uint64_t ds4_session_payload_bytes(ds4_session *s) {
    if (override_payload_size) return reported_payload_bytes;
    /* The engine sizes the predictor layer by rows-1: it holds no row for the
     * conversation's last token.  The total is therefore one predictor row short of
     * a plain rate x rows, and the fixture has to say so or it proves nothing about
     * what the real writer emits. */
    return 4ull + 4ull * s->tokens.len + 16ull - mock_pred_row +
           ds4_session_payload_row_bytes((uint32_t)s->tokens.len);
}
int ds4_session_stage_payload(ds4_session *s,ds4_session_payload_file *out,char *err,size_t cap){
    (void)err;
    (void)cap;
    stage_calls++;
    if(fail_stage)return 1;
    char path[300];
    snprintf(path,sizeof(path),"%s/staged-XXXXXX",fixture_dir);
    int fd=mkstemp(path);
    assert(fd>=0);
    FILE *f=fdopen(fd,"wb");
    assert(f);
    uint32_t n=(uint32_t)s->tokens.len;
    assert(fwrite(&n,4,1,f)==1);
    assert(fwrite(s->tokens.v,4,n,f)==n);
    assert(fwrite(s->state,4,4,f)==4);
    assert(!fclose(f));
    out->path=strdup(path);
    out->bytes=4ull+4ull*n+16ull;
    return 0;
}
int ds4_session_write_staged_payload(const ds4_session_payload_file *p,FILE *out,char *err,size_t cap){
    (void)err;
    (void)cap;
    FILE *f=fopen(p->path,"rb");
    assert(f);
    unsigned char buf[512];
    uint64_t left=p->bytes;
    if(fail_write){
        assert(fwrite("partial",1,7,out)==7);
        fclose(f);
        errno=EIO;
        return 1;
    }
    while(left){
        size_t n=left<sizeof(buf)?(size_t)left:sizeof(buf);
        assert(fread(buf,1,n,f)==n);
        assert(fwrite(buf,1,n,out)==n);
        left-=n;
    }fclose(f);
    return 0;
}
void ds4_session_payload_file_free(ds4_session_payload_file *p){
    if(p->path){
        assert(!unlink(p->path));
        free(p->path);
    }memset(p,0,sizeof(*p));
}
int ds4_session_load_payload(ds4_session *s,FILE *f,uint64_t bytes,char *err,size_t cap){
    (void)err;
    (void)cap;
    uint32_t n=0;
    if(fread(&n,4,1,f)!=1||bytes!=4ull+4ull*n+16ull)return 1;
    s->tokens.len=0;
    for(uint32_t i=0;i<n;i++){
        int x;
        if(fread(&x,4,1,f)!=1)return 1;
        ds4_tokens_push(&s->tokens,x);
    }
    return fread(s->state,4,4,f)==4?0:1;
}
static bool growing_trailer_size(void *ud, const char *text, uint64_t *bytes) {
    (void)ud;
    (void)text;
    *bytes=1;
    return true;
}

static bool growing_trailer_write(void *ud, FILE *fp, const char *text,
                                  uint64_t *bytes) {
    (void)ud;
    (void)text;
    const unsigned char zero[1024]={0};
    *bytes=0;
    for(int i=0;i<200;i++) {
        if(fwrite(zero,1,sizeof(zero),fp)!=sizeof(zero))return false;
        *bytes+=sizeof(zero);
    }
    return true;
}

static bool store(ds4_kvstore *k,ds4_engine *e,ds4_session *s,const char *text,const char *why){
    char err[160];
    return ds4_kvstore_store_live_prefix_text(k,e,s,&s->tokens,s->tokens.len,why,text,DS4_KVSTORE_EXT_RESPONSES_VISIBLE,"responses-prompt",NULL,err,sizeof(err));
}
static char *key_path(ds4_kvstore *k,const char *text){
    char sha[41];
    ds4_kvstore_sha1_bytes_hex(text,strlen(text),sha);
    return ds4_kvstore_path_for_sha(k,sha);
}
/* C10 (owner ruling 2026-11-28): the operator's --kv-disk-space-mb is the only
 * ceiling. The supplementary pool that used to bound near-tail files by their own
 * byte share and their own file count is gone, so what is left to assert is the
 * one rule that replaced them: the store's own bytes never pass its budget, and a
 * checkpoint is refused rather than pushing the store past the cap. */
static void limits(ds4_kvstore *k){
    kv_cache_refresh(k);
    uint64_t total=0;
    for(int i=0;i<k->len;i++)total+=k->entry[i].file_size;
    assert(total<=k->budget_bytes);
}
static unsigned char *file_bytes(const char *path,size_t *n){
    struct stat st;
    assert(!stat(path,&st));
    *n=(size_t)st.st_size;
    unsigned char *p=malloc(*n);
    assert(p);
    FILE *f=fopen(path,"rb");
    assert(f&&fread(p,1,*n,f)==*n);
    fclose(f);
    return p;
}
/* Stamp a stored file's own age into its header, so the exit order is tested
 * against real files and not against a hand-built index. */
static void stamp_ages(const char *path,uint64_t created,uint64_t last){
    FILE *f=fopen(path,"r+b");
    assert(f);
    uint8_t h[DS4_KVSTORE_FIXED_HEADER];
    assert(fread(h,1,sizeof(h),f)==sizeof(h));
    kv_le_put64(h+24,created);
    kv_le_put64(h+32,last);
    assert(!fseek(f,0,SEEK_SET));
    assert(fwrite(h,1,sizeof(h),f)==sizeof(h));
    assert(!fclose(f));
}

/* C10's exit order, tested both ways on real files. The store evicts only because
 * it ran out of room, and --kv-cache-evict-order picks who leaves: `read` (the
 * default) takes the checkpoint read back longest ago, `write` takes the one
 * written longest ago and ignores reads entirely. The three fixtures are built so
 * the two orders disagree -- the oldest file by creation is the newest by read --
 * which is the 2026-11-25 field case in miniature: the cheapest and most-read file
 * in a 240 GiB store ranked 1st of 40 by creation and 39th by last read. */
static void evict_order_case(int write_oldest,ds4_engine *e){
    /* Own session: the main flow frees its token vector before this runs, and the
     * mock stager writes payloads into fixture_dir, which the caller recreates. */
    ds4_session s={0};
    for(int i=0;i<512;i++)ds4_tokens_push(&s.tokens,i%26);
    uint32_t state[4]={0x80000000,0x3f800001,0x7f7fffff,0x00000001};
    memcpy(s.state,state,sizeof(state));
    char dir[256];
    strcpy(dir,"/tmp/ds4-kvstore-order-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k={0};
    ds4_kvstore_options o=ds4_kvstore_default_options();
    o.evict_write_oldest=write_oldest;
    assert(ds4_kvstore_open(&k,dir,1024,false,o,"kvstore-order",NULL,NULL));
    assert(store(&k,e,&s,"order-a","cold"));
    assert(store(&k,e,&s,"order-b","cold"));
    assert(store(&k,e,&s,"order-c","cold"));
    char *oa=key_path(&k,"order-a"),*ob=key_path(&k,"order-b"),*oc=key_path(&k,"order-c");
    stamp_ages(oa,1000,3000);   /* written longest ago, read back most recently */
    stamp_ages(ob,3000,1000);   /* written most recently, read back longest ago */
    stamp_ages(oc,2000,2000);   /* the middle on both clocks */
    kv_cache_refresh(&k);
    uint64_t total=0;
    for(int i=0;i<k.len;i++)total+=k.entry[i].file_size;
    assert(k.len==3);
    k.budget_bytes=total-1;                     /* one byte over: exactly one leaves */
    ds4_kvstore_evict(&k,NULL,0,NULL);
    if(write_oldest){
        assert(access(oa,F_OK)&&!access(ob,F_OK)&&!access(oc,F_OK));
    }else{
        assert(!access(oa,F_OK)&&access(ob,F_OK)&&!access(oc,F_OK));
    }
    /* The victim is gone from the index as well as from the disk, and what is left
     * is inside the cap the operator set. */
    kv_cache_refresh(&k);
    uint64_t held=0;
    for(int i=0;i<k.len;i++)held+=k.entry[i].file_size;
    assert(k.len==2&&held<=k.budget_bytes);
    for(int i=0;i<k.len;i++)assert(!unlink(k.entry[i].path));
    ds4_kvstore_close(&k);
    assert(!rmdir(dir));
    ds4_tokens_free(&s.tokens);
    free(oa);free(ob);free(oc);
}

/* Index of a stored file in the store's own inventory, so an assertion names the
 * checkpoint it means instead of a position that moves with the directory scan. */
static int entry_index(ds4_kvstore *k,const char *path){
    kv_cache_refresh(k);
    for(int i=0;i<k->len;i++)if(!strcmp(k->entry[i].path,path))return i;

    assert(!"candidate is missing from the store inventory");
    return -1;
}

/* ---- Compartment stubs (M25 step 2).  The row side is a fixed number of bytes
 * per token, zero by default so the whole-payload fixtures above keep the sizes
 * they were written against.  A row carries its token id and its position, so two
 * checkpoints that share a prefix write identical bytes for a shared range -- the
 * property content-addressed names exist to exploit. */
static uint32_t mock_row_rate;
static int save_state_calls, save_rows_calls, load_state_calls, load_rows_calls;
static int fail_rows_short;   /* a writer that does not cover the range it claimed */
static int rows_start, rows_end;

uint64_t ds4_session_payload_state_bytes(ds4_session *s) {
    return 4ull + 4ull * s->tokens.len + 16ull;
}
uint64_t ds4_session_payload_boundary_row_bytes(uint32_t boundary_rows) {
    return boundary_rows ? (uint64_t)mock_pred_row : 0ull;
}
uint64_t ds4_session_payload_row_bytes(uint32_t n) {
    return (uint64_t)mock_row_rate * n;
}
uint32_t ds4_session_payload_row_align(ds4_session *s) {
    (void)s;
    return 4u;
}
int ds4_session_save_state_payload(ds4_session *s, FILE *f,
                                   const uint32_t *boundary_rows, uint32_t boundary_count,
                                   char *err, size_t cap) {
    (void)err; (void)cap;
    save_state_calls++;
    uint32_t n = (uint32_t)s->tokens.len;
    assert(fwrite(&n, 4, 1, f) == 1);
    assert(fwrite(s->tokens.v, 4, n, f) == n);
    assert(fwrite(s->state, 4, 4, f) == 4);
    /* The boundary section (docs §22): a count, then per entry the depth and its
     * predictor row. */
    assert(fwrite(&boundary_count, 4, 1, f) == 1);
    for (uint32_t i = 0; i < boundary_count; i++) {
        const uint32_t b = boundary_rows[i];
        assert(b > 0u && b < n);
        assert(fwrite(&b, 4, 1, f) == 1);
        uint8_t *row = calloc(1, mock_pred_row ? (size_t)mock_pred_row : 1u);
        assert(row && fwrite(row, 1, (size_t)mock_pred_row, f) == (size_t)mock_pred_row);
        free(row);
    }
    return 0;
}
int ds4_session_save_rows_payload(ds4_session *s, FILE *f, uint32_t a, uint32_t b,
                                  char *err, size_t cap) {
    (void)err; (void)cap;
    save_rows_calls++;
    rows_start = (int)a;
    rows_end = (int)b;
    assert(a % 4u == 0u);                       /* a range starts on the block */
    assert(b <= (uint32_t)s->tokens.len);
    assert(b % 4u == 0u || b == (uint32_t)s->tokens.len);  /* only the frontier may not */
    const uint64_t full = (uint64_t)mock_row_rate * (b - a);
    const uint64_t want = (b == (uint32_t)s->tokens.len) ? full - mock_pred_row : full;
    uint8_t *img = malloc((size_t)full);
    assert(img);
    for (uint32_t i = a; i < b; i++) {
        uint32_t tok = (uint32_t)s->tokens.v[i], pos = i;
        memcpy(img + (uint64_t)(i - a) * 8u, &tok, 4);
        memcpy(img + (uint64_t)(i - a) * 8u + 4, &pos, 4);
    }
    /* The frontier range emits fewer bytes than it spans, exactly as the engine does. */
    assert(fwrite(img, 1, (size_t)want, f) == want);
    free(img);
    if (fail_rows_short) assert(fwrite("x", 1, 1, f) == 1);
    return 0;
}
int ds4_session_load_state_payload(ds4_session *s, FILE *f, uint64_t bytes,
                                   uint32_t *h, size_t h_count,
                                   uint32_t *boundary_rows_out, uint32_t boundary_cap,
                                   uint32_t *boundary_count_out,
                                   char *err, size_t cap) {
    (void)err; (void)cap;
    load_state_calls++;
    assert(h_count >= DS4_QWEN4_PAYLOAD_HEADER_FIELDS);
    uint32_t n = 0;
    if (fread(&n, 4, 1, f) != 1) return 1;
    s->tokens.len = 0;
    for (uint32_t i = 0; i < n; i++) {
        int x;
        if (fread(&x, 4, 1, f) != 1) return 1;
        ds4_tokens_push(&s->tokens, x);
    }
    if (fread(s->state, 4, 4, f) != 4) return 1;
    uint32_t count = 0;
    if (fread(&count, 4, 1, f) != 1 || count > boundary_cap) return 1;
    if (bytes != 4ull + 4ull * n + 16ull + 4ull + 4ull * count + (uint64_t)count * mock_pred_row) return 1;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t b = 0;
        if (fread(&b, 4, 1, f) != 1 || b == 0u || b >= n) return 1;
        uint8_t *row = malloc((size_t)mock_pred_row + 1u);
        const int ok = row && fread(row, 1, (size_t)mock_pred_row, f) == (size_t)mock_pred_row;
        free(row);
        if (!ok) return 1;
        if (boundary_rows_out) boundary_rows_out[i] = b;
    }
    if (boundary_count_out) *boundary_count_out = count;
    for (size_t i = 0; i < h_count; i++) h[i] = 0;
    h[7] = n;
    return 0;
}
int ds4_session_load_rows_payload(ds4_session *s, FILE *f, uint64_t bytes, const uint32_t *h,
                                  size_t h_count, uint32_t a, uint32_t b,
                                  const uint32_t *boundary_rows, uint32_t boundary_count,
                                  char *err, size_t cap) {
    (void)err; (void)cap; (void)h_count;
    load_rows_calls++;
    const uint64_t full = (uint64_t)mock_row_rate * (b - a);
    /* A range that ended at its writer's own frontier lacks the predictor row; the
     * inherited short ranges ended at a boundary in the state segment's list (docs
     * §22), and this checkpoint's own frontier range ends at its rows. */
    bool clipped = b == (uint32_t)s->tokens.len;
    for (uint32_t i = 0; !clipped && boundary_rows && i < boundary_count; i++)
        clipped = boundary_rows[i] == b;
    const uint64_t want = clipped ? full - mock_pred_row : full;
    if (bytes != want) return 1;
    if ((uint32_t)s->tokens.len != h[7]) return 1;      /* the state comes first */
    for (uint32_t i = a; (uint64_t)(i - a) * 8u + 8u <= want; i++) {
        uint32_t tok = 0, pos = 0;
        if (fread(&tok, 4, 1, f) != 1 || fread(&pos, 4, 1, f) != 1) return 1;
        if (pos != i || tok != (uint32_t)s->tokens.v[i]) return 1;   /* its own rows, in order */
    }
    return 0;
}

/* Files the store owns: every 40-hex .kv name, manifest and segment alike. */
static int kv_file_count(const char *dir) {
    DIR *d = opendir(dir);
    assert(d);
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char sha[41];
        if (ds4_kvstore_sha_hex_name(de->d_name, sha)) n++;
    }
    closedir(d);
    return n;
}
static uint64_t dir_bytes(const char *dir) {
    DIR *d = opendir(dir);
    assert(d);
    uint64_t total = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        char sha[41];
        if (!ds4_kvstore_sha_hex_name(de->d_name, sha)) continue;
        char *p = ds4_kvstore_path_join(dir, de->d_name);
        struct stat st;
        if (!stat(p, &st)) total += (uint64_t)st.st_size;
        free(p);
    }
    closedir(d);
    return total;
}
static bool store_seg(ds4_kvstore *k, ds4_engine *e, ds4_session *s, const char *text,
                      uint32_t seg_tokens) {
    char err[160] = {0};
    const bool ok = ds4_kvstore_store_live_prefix_segments(k, e, s, &s->tokens, s->tokens.len,
                                                           "cold", text,
                                                           DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                           "responses-prompt", NULL,
                                                           seg_tokens, NULL, 0u, NULL,
                                                           err, sizeof(err));
    (void)err;
    return ok;
}

/* M25 step 2 acceptance, on the mock engine: two checkpoints that share their
 * leading rows keep one copy of those files, evicting one manifest frees only the
 * segments nothing else names, and a manifest naming a segment that is not there
 * is a miss that leaves every file in place for the next candidate. */
static void compartment_case(ds4_engine *e) {
    mock_row_rate = 8;
    mock_pred_row = 3;
    save_state_calls = save_rows_calls = load_state_calls = load_rows_calls = 0;
    ds4_session shallow = {0}, mid = {0}, deep = {0};
    for (int i = 0; i < 512; i++) ds4_tokens_push(&shallow.tokens, i % 26);
    for (int i = 0; i < 640; i++) ds4_tokens_push(&mid.tokens, i % 26);
    for (int i = 0; i < 768; i++) ds4_tokens_push(&deep.tokens, i % 26);
    uint32_t state[4] = {0x80000000, 0x3f800001, 0x7f7fffff, 0x00000001};
    memcpy(shallow.state, state, sizeof(state));
    memcpy(mid.state, state, sizeof(state));
    memcpy(deep.state, state, sizeof(state));
    char dir[256];
    strcpy(dir, "/tmp/ds4-kvstore-seg-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k = {0};
    ds4_kvstore_options o = ds4_kvstore_default_options();
    assert(ds4_kvstore_open(&k, dir, 1024, false, o, "kvstore-seg", NULL, NULL));

    /* The first checkpoint owns everything: a manifest, a state file, and one file
     * per 128-token range. */
    assert(store_seg(&k, e, &shallow, "foo", 128));
    assert(save_rows_calls == 4 && save_state_calls == 1);
    assert(kv_file_count(dir) == 6);
    /* The write half of the single-kind rule (docs §21), on the writer the server calls and
     * immediately beside the call above that succeeds: the same session and depth with NO key
     * text is the retired kind -- the server's own decode -- and it publishes nothing, no
     * manifest and no segment. Owner ruling 2026-12-14: one checkpoint type. */
    {
        const int f0 = kv_file_count(dir);
        char werr[160];
        assert(!ds4_kvstore_store_live_prefix_segments(&k, e, &shallow, &shallow.tokens,
                                                      shallow.tokens.len, "continued",
                                                      NULL, 0, NULL, NULL, 128u,
                                                      NULL, 0u, NULL,
                                                      werr, sizeof(werr)));
        assert(kv_file_count(dir) == f0);
    }
    char *shallow_p = key_path(&k, "foo");
    kv_cache_refresh(&k);
    int si = entry_index(&k, shallow_p);
    assert(k.entry[si].version == DS4_KVSTORE_VERSION_MANIFEST);
    assert(k.entry[si].segment_count == 4);
    assert(k.entry[si].rows[0].row_start == 0 && k.entry[si].rows[3].row_end == 512);
    char shared[4][DS4_KVSTORE_SEGMENT_NAME];
    for (int i = 0; i < 4; i++) memcpy(shared[i], k.entry[si].rows[i].name, sizeof(shared[i]));
    char shallow_state[DS4_KVSTORE_SEGMENT_NAME];
    memcpy(shallow_state, k.entry[si].state_sha, sizeof(shallow_state));

    /* The next frontier of the same conversation inherits the donor's frontier range
     * too (docs §22, row-carriage): the predictor row for its last token travels in
     * this checkpoint's state segment, so the ranges stay contiguous and the turn
     * writes only its new rows.  The shallow frontier is 512 tokens -- on the
     * 4-token block -- so its last range is inherited and one new range [512,640)
     * is written. */
    assert(store_seg(&k, e, &mid, "foo-bar", 128));
    assert(save_rows_calls == 5);
    assert(kv_file_count(dir) == 9);
    assert(store_seg(&k, e, &deep, "foo-bar-baz-qux", 128));
    assert(save_rows_calls == 6);
    assert(kv_file_count(dir) == 12);
    char *mid_p = key_path(&k, "foo-bar"), *deep_p = key_path(&k, "foo-bar-baz-qux");
    kv_cache_refresh(&k);
    const int mi = entry_index(&k, mid_p);
    assert(k.entry[mi].segment_count == 5);
    for (int i = 0; i < 4; i++) assert(!strcmp(k.entry[mi].rows[i].name, shared[i]));
    assert(k.entry[mi].rows[4].row_start == 512 && k.entry[mi].rows[4].row_end == 640);
    assert(k.entry[mi].parent_tokens == 512);
    assert(k.entry[mi].layout_flags == 0);      /* no lineage claim: no parent sha passed */
    const int di = entry_index(&k, deep_p);
    assert(k.entry[di].segment_count == 6);
    for (int i = 0; i < 4; i++) assert(!strcmp(k.entry[di].rows[i].name, shared[i]));
    assert(!strcmp(k.entry[di].rows[4].name, k.entry[mi].rows[4].name));
    assert(k.entry[di].rows[5].row_start == 640 && k.entry[di].rows[5].row_end == 768);
    assert(k.entry[di].parent_tokens == 640);
    /* Coverage of every checkpoint, measured against the bytes on disk: the rule above is
     * what makes this hold at the second frontier and beyond, not only at the first. */
    /* The boundary section's framing (4 + 4 per inherited short range) is the one
     * part of a state segment that is not payload (docs §22); each short range is
     * short by its boundary row, which the state carries. */
    const ds4_session *which[3] = { &shallow, &mid, &deep };
    char *paths[3] = { shallow_p, mid_p, deep_p };
    for (int c = 0; c < 3; c++) {
        const int ix = entry_index(&k, paths[c]);
        assert(ix >= 0);
        const ds4_kvstore_entry *en = &k.entry[ix];
        uint64_t sum = en->state_bytes;
        uint64_t short_count = 0;
        for (int i = 0; i < en->segment_count; i++) {
            sum += en->rows[i].bytes;
            const uint64_t plain = ds4_session_payload_row_bytes(
                en->rows[i].row_end - en->rows[i].row_start);
            const uint64_t br = ds4_session_payload_boundary_row_bytes(en->rows[i].row_end);
            /* The checkpoint's own frontier range is short by design (it is the
             * payload's own missing predictor row); only inherited short ranges
             * have a boundary entry. */
            if (br && en->rows[i].row_end != en->tokens && en->rows[i].bytes + br == plain)
                short_count++;
        }
        assert(sum == ds4_session_payload_bytes((ds4_session *)which[c]) +
                      4ull + 4ull * short_count);
    }
    /* Coverage: the segments of a checkpoint are its payload, once each, plus the
     * boundary section's framing. */
    uint64_t covered = k.entry[di].state_bytes;
    for (int i = 0; i < k.entry[di].segment_count; i++) covered += k.entry[di].rows[i].bytes;
    assert(covered == ds4_session_payload_bytes(&deep) + 4ull + 4ull * 2ull);
    assert(k.entry[di].checkpoint_bytes == ds4_session_payload_bytes(&deep) + 4ull + 4ull * 2ull +
           DS4_KVSTORE_FIXED_HEADER + 4ull + strlen("foo-bar-baz-qux") +
           k.entry[di].index_bytes);
    /* Billing: what the store sums is what the directory holds.  A segment two
     * manifests name is counted once, which is what makes a per-turn frontier
     * affordable inside --kv-disk-space-mb. */
    assert(k.bytes_held == dir_bytes(dir));
    uint64_t billed = k.bytes_held;
    /* Three checkpoints of one conversation cost less than three copies: the three
     * ranges below the shallowest frontier are on the disk once, not three times. */
    assert(billed < k.entry[di].checkpoint_bytes * 3);

    /* A segment nothing else names is deleted; one another manifest names stays.
     * The exit order takes the checkpoint read back longest ago, so the ages are
     * stamped rather than assumed: all three were written in the same second. */
    stamp_ages(shallow_p, 1000, 1000);
    stamp_ages(mid_p, 2000, 2000);
    stamp_ages(deep_p, 3000, 3000);
    kv_cache_refresh(&k);
    billed = k.bytes_held;
    k.budget_bytes = billed - 1;
    ds4_kvstore_evict(&k, NULL, 0, NULL);
    assert(access(shallow_p, F_OK) != 0);
    assert(access(mid_p, F_OK) == 0 && access(deep_p, F_OK) == 0);
    for (int i = 0; i < 3; i++) {
        char name[64];
        snprintf(name, sizeof(name), "%s.kv", shared[i]);
        char *p = ds4_kvstore_path_join(dir, name);
        assert(access(p, F_OK) == 0);        /* still named by the two that remain */
        free(p);
    }
    /* The shallowest checkpoint's frontier range is inherited by the two that remain,
     * so it stays on disk; only its own state file leaves with its manifest. */
    {
        char name[64];
        snprintf(name, sizeof(name), "%s.kv", shared[3]);
        char *p = ds4_kvstore_path_join(dir, name);
        assert(access(p, F_OK) == 0);        /* still named by the two that remain */
        free(p);
    }
    {
        char name[64];
        snprintf(name, sizeof(name), "%s.kv", shallow_state);
        char *p = ds4_kvstore_path_join(dir, name);
        assert(access(p, F_OK) != 0);        /* its own state file left with it */
        free(p);
    }
    kv_cache_refresh(&k);
    assert(k.len == 2 && k.bytes_held == dir_bytes(dir) && k.bytes_held <= k.budget_bytes);
    billed = k.bytes_held;

    /* A manifest naming a segment that is not there is a miss, and every file it
     * names survives the attempt. */
    kv_cache_refresh(&k);
    const int d2 = entry_index(&k, deep_p);
    char *tail = k.entry[d2].rows[k.entry[d2].segment_count - 1].name;
    char tail_name[64];
    snprintf(tail_name, sizeof(tail_name), "%s.kv", tail);
    char *tail_path = ds4_kvstore_path_join(dir, tail_name);
    const uint64_t tail_bytes =
        k.entry[d2].rows[k.entry[d2].segment_count - 1].bytes;
    assert(!unlink(tail_path));
    ds4_session sink = {0};
    ds4_tokens effective = {0};
    ds4_kvstore_load_result lr = {0};
    const char *prompt = "foo-bar-baz-qux and the turn that follows it";
    assert(ds4_kvstore_try_load_text_bound(&k, e, &sink, prompt, &effective, &lr, NULL,
                                           false, NULL) == 0);
    assert(!access(deep_p, F_OK));           /* a miss never unlinks */
    ds4_kvstore_load_result_free(&lr);
    ds4_tokens_free(&effective);
    /* The walk the server does: reject what missed, take the next candidate. */
    const char *seen[1] = { deep_p };
    ds4_kvstore_lookup_bound bound = {0};
    bound.exclude = seen;
    bound.exclude_count = 1;
    ds4_kvstore_load_result lr2 = {0};
    ds4_tokens effective2 = {0};
    assert(ds4_kvstore_try_load_text_bound(&k, e, &sink, prompt, &effective2, &lr2, NULL,
                                           false, &bound) == 640);
    assert(!access(mid_p, F_OK) && !access(deep_p, F_OK));
    ds4_kvstore_load_result_free(&lr2);
    ds4_tokens_free(&effective2);
    ds4_tokens_free(&sink.tokens);

    /* The startup sweep is the crash recovery: a segment written before the
     * manifest that names it died is reaped, and one a manifest names is not. */
    ds4_kvstore_close(&k);
    char orphan[300];
    snprintf(orphan, sizeof(orphan), "%s/%s.kv", dir,
             "1111111111111111111111111111111111111111");
    FILE *bad = fopen(orphan, "wb");
    assert(bad && fwrite("nobody names me", 1, 15, bad) == 15 && !fclose(bad));
    const int before = kv_file_count(dir);
    ds4_kvstore sw = {0};
    assert(ds4_kvstore_open(&sw, dir, 1024, true, o, "kvstore-seg", NULL, NULL));
    assert(kv_file_count(dir) == before - 1);
    assert(access(orphan, F_OK) != 0);
    assert(access(deep_p, F_OK) == 0);
    kv_cache_refresh(&sw);
    /* A manifest still bills the segments its index names, including the one this
     * fixture removed: the store does not stat every segment on every scan, so it
     * charges what the index says and errs on the side of holding less, not more. */
    assert(sw.len == 2 && sw.bytes_held == dir_bytes(dir) + tail_bytes);

    /* The single-kind rule, removal half (docs §21, owner ruling 2026-12-14: the old kind is
     * decommissioned, not merely ignored). The startup sweep is what takes it out of the
     * system: a manifest keyed by the server's own decode is judged the way a header this
     * build can never load is judged, and pass two below reaps the segments no surviving
     * manifest names -- while a range the frontier also names stays. Flip the shallower
     * survivor's two key bits, because no writer can produce that kind any more. */
    int flip = -1;
    for (int i = 0; i < sw.len; i++)
        if (flip < 0 || sw.entry[i].tokens < sw.entry[flip].tokens) flip = i;
    assert(flip >= 0);
    char flip_path[400];
    snprintf(flip_path, sizeof(flip_path), "%s", sw.entry[flip].path);
    const uint32_t flip_tokens = sw.entry[flip].tokens;
    const ds4_kvstore_entry *keep_e = &sw.entry[flip == 0 ? 1 : 0];
    /* Snapshot the survivor's names before the close: ds4_kvstore_close frees the inventory
     * these pointers live in, and the check below runs after the next boot. */
    int keep_row_count = keep_e->segment_count;
    char keep_rows[64][DS4_KVSTORE_SEGMENT_NAME];
    if (keep_row_count > 64) keep_row_count = 64;
    for (int i = 0; i < keep_row_count; i++)
        snprintf(keep_rows[i], DS4_KVSTORE_SEGMENT_NAME, "%s", keep_e->rows[i].name);
    /* What the sweep owes the survivor: a segment the retired manifest named alone goes with
     * it, and a segment the survivor also names stays. Counted against the files that exist
     * now, because this fixture deliberately unlinks one range above (the billing case). */
    int expect_gone = 1;                       /* the manifest itself */
    {
        const ds4_kvstore_entry *f = &sw.entry[flip];
        char probe[400];
        int named_by_keeper = 0;
        if (f->state_sha[0]) {
            for (int i = 0; i < keep_e->segment_count + 1; i++) {
                const char *n = i < keep_e->segment_count ? keep_e->rows[i].name : keep_e->state_sha;
                if (!strcmp(n, f->state_sha)) { named_by_keeper = 1; break; }
            }
            snprintf(probe, sizeof(probe), "%s/%s.kv", dir, f->state_sha);
            if (!named_by_keeper && access(probe, F_OK) == 0) expect_gone++;
        }
        for (int j = 0; j < f->segment_count; j++) {
            named_by_keeper = 0;
            for (int i = 0; i < keep_e->segment_count; i++)
                if (!strcmp(keep_e->rows[i].name, f->rows[j].name)) { named_by_keeper = 1; break; }
            snprintf(probe, sizeof(probe), "%s/%s.kv", dir, f->rows[j].name);
            if (!named_by_keeper && access(probe, F_OK) == 0) expect_gone++;
        }
    }
    const int files_before = kv_file_count(dir);
    {
        FILE *rf = fopen(flip_path, "r+b");
        assert(rf);
        uint8_t hb = 0;
        assert(fseek(rf, 6, SEEK_SET) == 0 && fread(&hb, 1, 1, rf) == 1);
        hb = (uint8_t)(hb & ~(DS4_KVSTORE_EXT_RESPONSES_VISIBLE |
                              DS4_KVSTORE_EXT_THINKING_VISIBLE));
        assert(fseek(rf, 6, SEEK_SET) == 0 && fwrite(&hb, 1, 1, rf) == 1);
        assert(!fclose(rf));
    }
    ds4_kvstore_close(&sw);
    sweep_log_reset();
    ds4_kvstore kf = {0};
    assert(ds4_kvstore_open(&kf, dir, 1024, true, o, "kvstore-seg", sweep_log, NULL));
    assert(strstr(sweep_log_buf, "reason=retired-key-kind"));
    assert(strstr(sweep_log_buf, "retired-key-kind=1"));
    assert(access(flip_path, F_OK) != 0);
    assert(kv_file_count(dir) == files_before - expect_gone);
    kv_cache_refresh(&kf);
    assert(kf.len == 1 && kf.entry[0].tokens != flip_tokens);
    /* The frontier that stays is still whole: every segment it names that was on the disk
     * before this boot is still there, so the removal took the retired head's own bytes and
     * nothing else. */
    for (int i = 0; i < keep_row_count; i++) {
        char seg[400];
        snprintf(seg, sizeof(seg), "%s/%s.kv", dir, keep_rows[i]);
        assert(access(seg, F_OK) == 0 || !strcmp(seg, tail_path));   /* tail_path: the hole this fixture dug above */
    }
    ds4_kvstore_close(&kf);

    /* A different frame is a different server, and the wipe reaches the segments.
     * The manifest goes on the frame rule; every file it named is then unclaimed,
     * so the same sweep takes the payload with it. This is the whole point of the
     * field id -- the 512k launcher bug wrote 83 GiB of native-frame rows into a
     * YaRN directory and no reader could tell. */
    sweep_log_reset();
    ds4_kvstore xf = {0};
    ds4_kvstore_options xopt = o;
    xopt.frame_id = 0x000001;         /* these manifests were written under frame 0 */
    assert(ds4_kvstore_open(&xf, dir, 1024, true, xopt, "kvstore-seg", sweep_log, NULL));
    assert(strstr(sweep_log_buf, "reason=frame"));
    assert(kv_file_count(dir) == 0);
    ds4_kvstore_close(&xf);

    free(shallow_p); free(mid_p); free(deep_p); free(tail_path);
    ds4_tokens_free(&shallow.tokens);
    ds4_tokens_free(&mid.tokens);
    ds4_tokens_free(&deep.tokens);
    mock_row_rate = 0;
}

/* A writer that does not cover the range it promised publishes nothing: the store
 * checks the bytes it wrote against the payload the engine reported, and a
 * checkpoint that covers less than that would resume a session with holes in it. */
static void coverage_refusal_case(ds4_engine *e) {
    mock_row_rate = 8;
    mock_pred_row = 3;
    fail_rows_short = 1;
    ds4_session s = {0};
    for (int i = 0; i < 512; i++) ds4_tokens_push(&s.tokens, i % 26);
    uint32_t state[4] = {1, 2, 3, 4};
    memcpy(s.state, state, sizeof(state));
    char dir[256];
    strcpy(dir, "/tmp/ds4-kvstore-cov-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k = {0};
    assert(ds4_kvstore_open(&k, dir, 1024, false, ds4_kvstore_default_options(),
                            "kvstore-cov", NULL, NULL));
    assert(!store_seg(&k, e, &s, "coverage", 128));
    assert(kv_file_count(dir) == 0);
    ds4_kvstore_close(&k);
    fail_rows_short = 0;
    mock_row_rate = 0;
    ds4_tokens_free(&s.tokens);
}
/* M26.7 Part B (docs/KV_CHECKPOINT_FORMAT.md §18, T-14): the state-retire
 * rule, on the mock store.  One conversation's prefix chain
 * foo -> foo-bar -> foo-bar-baz at frontiers 1024 / 2048 / 3072 tokens, plus
 * one forked frontier at 2560 in the same id group.  The evict pass owes the
 * budget and must pay it with the two shallower same-branch heads' state
 * segments: the forked frontier is not extended by any deeper same-id
 * manifest, and the deepest head keeps its state.  The row ranges stay on
 * disk, still named by a survivor.  Mutate the derivation to a pure depth
 * test (drop the byte-prefix check) and the fork's state goes with it: red.
 */
static bool retire_id_size(void *ud, const char *text, uint64_t *bytes) {
    (void)ud;
    (void)text;
    if (bytes) *bytes = KV_CONV_ID_TOTAL;
    return true;
}
static bool retire_id_write(void *ud, FILE *fp, const char *text,
                            uint64_t *written) {
    (void)text;
    return ds4_kvstore_conv_id_section_write(fp, (const uint8_t *)ud, written);
}
static void retire_rule_case(ds4_engine *e) {
    mock_row_rate = 8;
    mock_pred_row = 3;
    uint8_t id[20];
    for (int i = 0; i < 20; i++) id[i] = (uint8_t)(0x5a + i * 7);
    ds4_session a = {0}, b = {0}, c = {0}, f = {0};
    /* 1022 and 2046, not 1024 and 2048: an unaligned frontier range cannot be
     * inherited (the tail cannot start on it), so it stays exclusive to the head that
     * wrote it -- the ranges this case exists to prove leave with the retired head
     * (docs §22, row-carriage: an aligned frontier range is inherited by the deeper
     * head, so a retired head keeps no exclusive range). */
    for (int i = 0; i < 1022; i++) ds4_tokens_push(&a.tokens, i % 26);
    for (int i = 0; i < 2046; i++) ds4_tokens_push(&b.tokens, i % 26);
    for (int i = 0; i < 3072; i++) ds4_tokens_push(&c.tokens, i % 26);
    for (int i = 0; i < 2560; i++) ds4_tokens_push(&f.tokens, i % 26);
    f.tokens.v[1500] = 999;   /* the fork: diverges from the chain at 1500 */
    char dir[256];
    strcpy(dir, "/tmp/ds4-kvstore-retire-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k = {0};
    assert(ds4_kvstore_open(&k, dir, 1024, false, ds4_kvstore_default_options(),
                            "kvstore-retire", NULL, NULL));
    const ds4_kvstore_trailer_hooks hooks = {
        .ud = (void *)id,
        .extra_ext_flags = DS4_KVSTORE_EXT_CONVERSATION_ID,
        .serialized_size = retire_id_size,
        .write = retire_id_write,
    };
    char err[160];
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &a, &a.tokens, a.tokens.len,
                                                  "cold", "foo",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", &hooks, 128,
                                                  NULL, 0u, NULL,
                                                  err, sizeof(err)));
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &b, &b.tokens, b.tokens.len,
                                                  "cold", "foo-bar",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", &hooks, 128,
                                                  NULL, 0u, NULL,
                                                  err, sizeof(err)));
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &c, &c.tokens, c.tokens.len,
                                                  "cold", "foo-bar-baz",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", &hooks, 128,
                                                  NULL, 0u, NULL,
                                                  err, sizeof(err)));
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &f, &f.tokens, f.tokens.len,
                                                  "cold", "foo-bar-FORK",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", &hooks, 128,
                                                  NULL, 0u, NULL,
                                                  err, sizeof(err)));
    kv_cache_refresh(&k);
    const char *keys[4] = {"foo", "foo-bar", "foo-bar-baz", "foo-bar-FORK"};
    char state_sha[4][41], row0[4][41];
    uint64_t state_bytes[4] = {0};
    for (int r = 0; r < 4; r++) {
        char *want = key_path(&k, keys[r]);
        int found = -1;
        for (int i = 0; i < k.len; i++) {
            if (strcmp(k.entry[i].path, want)) continue;
            found = i;
            memcpy(state_sha[r], k.entry[i].state_sha, 41);
            memcpy(row0[r], k.entry[i].rows[0].name, 41);
            state_bytes[r] = k.entry[i].state_bytes;
            break;
        }
        free(want);
        assert(found >= 0 && state_sha[r][0] && row0[r][0]);
    }
    /* M26.9 (docs §19): a retired head loses the ranges nothing else names, because a
     * head with no state can never load them. Snapshot the reference counts before the
     * evict so the assertion is about who names what, not about file order: a range
     * named only by the retiring head must leave, and a range a survivor names must
     * stay (I-16 unchanged). */
    char excl[2][20][41]; int excl_n[2] = {0, 0};
    char sharedr[2][20][41]; int shared_n[2] = {0, 0};
    for (int r = 0; r < 2; r++) {
        char *want = key_path(&k, keys[r]);
        int idx = -1;
        for (int i = 0; i < k.len; i++)
            if (!strcmp(k.entry[i].path, want)) { idx = i; break; }
        free(want);
        assert(idx >= 0);
        for (int j = 0; j < k.entry[idx].segment_count; j++) {
            const char *nm = k.entry[idx].rows[j].name;
            int refs = 0;
            for (int i = 0; i < k.len; i++)
                for (int q = 0; q < k.entry[i].segment_count; q++)
                    if (!strcmp(k.entry[i].rows[q].name, nm)) refs++;
            if (refs == 1) memcpy(excl[r][excl_n[r]++], nm, 41);
            else memcpy(sharedr[r][shared_n[r]++], nm, 41);
        }
        assert(excl_n[r] > 0 && shared_n[r] > 0);
    }
    /* The budget owes exactly the two shallower same-branch states, so the
     * evict pass must settle it by retirement alone -- a whole-manifest
     * eviction would leave the budget under-owed and a manifest missing. */
    const uint64_t held0 = k.bytes_held;
    k.budget_bytes = held0 - state_bytes[0] - state_bytes[1];
    /* Force the boot half of the rule (docs §18) to run in this evict: the store
     * set the flags in memory, but a crash would leave them unset, so the evict
     * must re-derive them from the on-disk id.  That makes the byte-prefix
     * predicate -- not the store's donor mark -- the decision under test. */
    k.superseded_cold = true;
    ds4_kvstore_evict(&k, NULL, 0, NULL);
    char p[320];
    snprintf(p, sizeof(p), "%s/%s.kv", dir, state_sha[0]);
    assert(access(p, F_OK) != 0);   /* the 1022 head's state is gone */
    snprintf(p, sizeof(p), "%s/%s.kv", dir, state_sha[1]);
    assert(access(p, F_OK) != 0);   /* the 2046 head's state is gone */
    snprintf(p, sizeof(p), "%s/%s.kv", dir, state_sha[2]);
    assert(access(p, F_OK) == 0);   /* the deepest head keeps its state */
    snprintf(p, sizeof(p), "%s/%s.kv", dir, state_sha[3]);
    assert(access(p, F_OK) == 0);   /* the forked frontier keeps its state */
    /* Retirement spent state, not checkpoints: every manifest survives. */
    for (int r = 0; r < 4; r++) {
        char *m = key_path(&k, keys[r]);
        assert(access(m, F_OK) == 0);
        free(m);
    }
    /* The row ranges a survivor still names stay on disk. */
    snprintf(p, sizeof(p), "%s/%s.kv", dir, row0[0]);
    assert(access(p, F_OK) == 0);
    /* M26.9: the ranges only the retired head named are gone, and every range a
     * survivor names is still there. */
    for (int r = 0; r < 2; r++) {
        for (int j = 0; j < excl_n[r]; j++) {
            snprintf(p, sizeof(p), "%s/%s.kv", dir, excl[r][j]);
            assert(access(p, F_OK) != 0);
        }
        for (int j = 0; j < shared_n[r]; j++) {
            snprintf(p, sizeof(p), "%s/%s.kv", dir, sharedr[r][j]);
            assert(access(p, F_OK) == 0);
        }
    }
    kv_cache_refresh(&k);
    char *cm = key_path(&k, "foo-bar-baz");
    int ci = -1;
    for (int i = 0; i < k.len; i++)
        if (!strcmp(k.entry[i].path, cm)) ci = i;
    free(cm);
    assert(ci >= 0);
    bool named = false;
    for (int r = 0; r < k.entry[ci].segment_count; r++)
        if (!strcmp(k.entry[ci].rows[r].name, row0[0])) named = true;
    assert(named);
    /* The retirement paid the debt -- and it paid it by freeing exactly what the
     * directory no longer holds: the bill is the disk, which is the property the box
     * lost for eleven hours on 2026-12-01. */
    assert(k.bytes_held <= k.budget_bytes);
    /* The bill is the disk, up to the one thing the bill does not carry: a manifest's
     * 52-byte id trailer (`kv_cache_bill` sizes a manifest at header + text + index).
     * Stated as a number rather than hidden, because it is the same accounting gap D-4
     * is about. */
    assert(k.bytes_held + 4ull * KV_CONV_ID_TOTAL == dir_bytes(dir));
    for (int i = 0; i < k.len; i++) assert(!k.entry[i].superseded);
    /* The two retired heads are still walk candidates with no state and only the
     * ranges a survivor shares with them. */
    for (int r = 0; r < 2; r++) {
        char *want = key_path(&k, keys[r]);
        int idx = -1;
        for (int i = 0; i < k.len; i++)
            if (!strcmp(k.entry[i].path, want)) { idx = i; break; }
        free(want);
        assert(idx >= 0);
        assert(!k.entry[idx].state_sha[0]);
        assert(k.entry[idx].segment_count == shared_n[r]);
    }
    /* M26.9, the backlog half. A head retired by the rule as it stood before this
     * change kept the ranges only it named. Simulate that store: unlink the deepest
     * head's state behind the inventory's back, rebuild, and the reclaim pass must
     * spend the ranges nothing else names while every shared range survives. */
    {
        char *want = key_path(&k, keys[2]);
        int idx = -1;
        for (int i = 0; i < k.len; i++)
            if (!strcmp(k.entry[i].path, want)) { idx = i; break; }
        free(want);
        assert(idx >= 0);
        char ssha[41];
        memcpy(ssha, k.entry[idx].state_sha, 41);
        assert(ssha[0]);
        char xex[24][41], xsh[24][41];
        int nex = 0, nsh = 0;
        for (int j = 0; j < k.entry[idx].segment_count; j++) {
            const char *nm = k.entry[idx].rows[j].name;
            int refs = 0;
            for (int i = 0; i < k.len; i++)
                for (int q = 0; q < k.entry[i].segment_count; q++)
                    if (!strcmp(k.entry[i].rows[q].name, nm)) refs++;
            if (refs == 1) memcpy(xex[nex++], nm, 41);
            else memcpy(xsh[nsh++], nm, 41);
        }
        assert(nex > 0 && nsh > 0);
        char sp[320];
        snprintf(sp, sizeof(sp), "%s/%s.kv", dir, ssha);
        assert(!unlink(sp));
        kv_cache_refresh(&k);              /* the reconcile clears the state claim */
        assert(kv_cache_free_unreachable(&k) > 0);
        for (int j = 0; j < nex; j++) {
            snprintf(sp, sizeof(sp), "%s/%s.kv", dir, xex[j]);
            assert(access(sp, F_OK) != 0); /* unreachable: freed */
        }
        for (int j = 0; j < nsh; j++) {
            snprintf(sp, sizeof(sp), "%s/%s.kv", dir, xsh[j]);
            assert(access(sp, F_OK) == 0); /* a survivor names it: I-16 */
        }
        assert(k.bytes_held + 4ull * KV_CONV_ID_TOTAL == dir_bytes(dir));
    }
    /* Phase 3: no loadable owner anywhere. A prefix range two retired heads share is
     * not reachable just because a second unloadable manifest names it -- the
     * reference that matters belongs to a manifest that can still load. Take the
     * fork's state too and the whole payload is unreachable, so the pass takes all of
     * it and only the four manifests remain. */
    {
        char *want = key_path(&k, keys[3]);
        int idx = -1;
        for (int i = 0; i < k.len; i++)
            if (!strcmp(k.entry[i].path, want)) { idx = i; break; }
        free(want);
        assert(idx >= 0);
        char sp[320];
        snprintf(sp, sizeof(sp), "%s/%s.kv", dir, k.entry[idx].state_sha);
        assert(!unlink(sp));
        kv_cache_refresh(&k);
        assert(kv_cache_free_unreachable(&k) > 0);
        assert(kv_file_count(dir) == 4);
        assert(k.bytes_held + 4ull * KV_CONV_ID_TOTAL == dir_bytes(dir));
    }
    ds4_kvstore_close(&k);
    ds4_tokens_free(&a.tokens);
    ds4_tokens_free(&b.tokens);
    ds4_tokens_free(&c.tokens);
    ds4_tokens_free(&f.tokens);
    DIR *d = opendir(dir);
    assert(d);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *q = malloc(strlen(dir) + strlen(de->d_name) + 2);
        sprintf(q, "%s/%s", dir, de->d_name);
        assert(!unlink(q));
        free(q);
    }
    closedir(d);
    assert(!rmdir(dir));
    mock_row_rate = 0;
    mock_pred_row = 0;
}

/* The ladder's fallback must survive the rule that used to eat it (docs §21.2, owner ruling
 * 2026-12-14: implement the mid-prefill functionality on the new key). A rung is a shallower
 * head of the same conversation, so the retire rule marks it superseded the moment a deeper
 * frontier extends it, unlinks its state, and a fork lands on nothing -- measured on the live
 * box as 197 same-key ancestors with 0 loadable and a 677.8 s rebuild. Both halves are guarded:
 * the boot re-derive and the store's donor marking. The control is in the same flow: the
 * frontier head, written under an ordinary reason, IS retired. */
static int entry_superseded_at(ds4_kvstore *k, const char *path) {
    for (int i = 0; i < k->len; i++)
        if (!strcmp(k->entry[i].path, path)) return k->entry[i].superseded ? 1 : 0;
    return -1;
}

static void rung_protection_case(ds4_engine *e) {
    mock_row_rate = 8;
    mock_pred_row = 3;
    uint8_t id[20];
    for (int i = 0; i < 20; i++) id[i] = (uint8_t)(0x11 + i * 3);
    ds4_session rung = {0}, frontier = {0}, deeper = {0};
    for (int i = 0; i < 1024; i++) ds4_tokens_push(&rung.tokens, i % 26);
    for (int i = 0; i < 2048; i++) ds4_tokens_push(&frontier.tokens, i % 26);
    for (int i = 0; i < 3072; i++) ds4_tokens_push(&deeper.tokens, i % 26);
    char dir[256];
    strcpy(dir, "/tmp/ds4-kvstore-rung-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k = {0};
    assert(ds4_kvstore_open(&k, dir, 1024, false, ds4_kvstore_default_options(),
                            "kvstore-rung", NULL, NULL));
    const ds4_kvstore_trailer_hooks hooks = {
        .ud = (void *)id,
        .extra_ext_flags = DS4_KVSTORE_EXT_CONVERSATION_ID,
        .serialized_size = retire_id_size,
        .write = retire_id_write,
    };
    char err[160];
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &rung, &rung.tokens, rung.tokens.len,
                                                  "continued", "rung",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", &hooks, 128,
                                                  NULL, 0u, NULL,
                                                  err, sizeof(err)));
    char *rung_p = key_path(&k, "rung");
    kv_cache_refresh(&k);
    char rung_state[41] = {0};
    for (int i = 0; i < k.len; i++)
        if (!strcmp(k.entry[i].path, rung_p)) memcpy(rung_state, k.entry[i].state_sha, 41);
    assert(rung_state[0]);
    assert(entry_superseded_at(&k, rung_p) == 0);

    /* The frontier extends the rung. The store marks its donor spendable -- unless the donor is
     * a rung, which is the guard under test. */
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &frontier, &frontier.tokens,
                                                  frontier.tokens.len, "near-tail",
                                                  "rung-deeper",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", &hooks, 128,
                                                  NULL, 0u, NULL,
                                                  err, sizeof(err)));
    assert(entry_superseded_at(&k, rung_p) == 0);

    /* A third head extends the frontier: the frontier is now the shallow one, and the rule
     * still fires for it. That is the control -- the guard is about rungs, not about the rule. */
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &deeper, &deeper.tokens,
                                                  deeper.tokens.len, "near-tail",
                                                  "rung-deeper-zoom",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", &hooks, 128,
                                                  NULL, 0u, NULL,
                                                  err, sizeof(err)));
    char *frontier_p = key_path(&k, "rung-deeper");
    assert(entry_superseded_at(&k, rung_p) == 0);
    assert(entry_superseded_at(&k, frontier_p) == 1);

    /* The boot half: a fresh process re-derives the flags from the disk, and the rung still
     * comes back unsuperseded with its state on the disk. */
    ds4_kvstore_close(&k);
    ds4_kvstore bk = {0};
    assert(ds4_kvstore_open(&bk, dir, 1024, false, ds4_kvstore_default_options(),
                            "kvstore-rung", NULL, NULL));
    kv_cache_refresh(&bk);
    assert(entry_superseded_at(&bk, rung_p) == 0);
    ds4_kvstore_close(&bk);
    char sp[400];
    snprintf(sp, sizeof(sp), "%s/%s.kv", dir, rung_state);
    assert(access(sp, F_OK) == 0);

    free(rung_p);
    free(frontier_p);
    ds4_tokens_free(&rung.tokens);
    ds4_tokens_free(&frontier.tokens);
    ds4_tokens_free(&deeper.tokens);
    DIR *d = opendir(dir);
    assert(d);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *q = malloc(strlen(dir) + strlen(de->d_name) + 2);
        sprintf(q, "%s/%s", dir, de->d_name);
        assert(!unlink(q));
        free(q);
    }
    closedir(d);
    assert(!rmdir(dir));
    mock_row_rate = 0;
    mock_pred_row = 0;
}
/* M26.7 Part A (docs/KV_CHECKPOINT_FORMAT.md §18): the conversation id is a
 * fixed 52-byte footer-located section, the trailer's last.  Round trip: store
 * a manifest through a hook that writes the section, then seek file_size - 16,
 * read the footer back, and read the digest back, and assert both agree with
 * what the store computed.  A file without a well-framed footer is "no id",
 * which the retire rule treats as "does not group" -- never corrupt. */
static bool conv_id_trailer_size(void *ud, const char *text, uint64_t *bytes) {
    (void)ud;
    (void)text;
    if (bytes) *bytes = KV_CONV_ID_TOTAL;
    return true;
}
static bool conv_id_trailer_write(void *ud, FILE *fp, const char *text,
                                  uint64_t *written) {
    (void)text;
    return ds4_kvstore_conv_id_section_write(fp, (const uint8_t *)ud, written);
}
static void conv_id_case(ds4_engine *e) {
    ds4_session s = {0};
    for (int i = 0; i < 512; i++) ds4_tokens_push(&s.tokens, i % 26);
    uint32_t state[4] = {1, 2, 3, 4};
    memcpy(s.state, state, sizeof(state));
    /* The id the store will carry: the SHA-1 of the first min(4096, len)
     * token ids, each its native 4-byte little-endian word -- the server's
     * rule, computed here the same way. */
    uint8_t expect[20];
    int n = s.tokens.len < 4096 ? s.tokens.len : 4096;
    ds4_kvstore_sha1_bytes(s.tokens.v, (size_t)n * sizeof(int), expect);
    char dir[256];
    strcpy(dir, "/tmp/ds4-kvstore-conv-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k = {0};
    assert(ds4_kvstore_open(&k, dir, 1024, false, ds4_kvstore_default_options(),
                            "kvstore-conv", NULL, NULL));
    ds4_kvstore_trailer_hooks hooks = {
        .ud = (void *)expect,
        .extra_ext_flags = DS4_KVSTORE_EXT_CONVERSATION_ID,
        .serialized_size = conv_id_trailer_size,
        .write = conv_id_trailer_write,
    };
    char err[160];
    assert(ds4_kvstore_store_live_prefix_text(&k, e, &s, &s.tokens, s.tokens.len,
                                              "near-tail", "conv-id-key",
                                              DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                              "responses-prompt", &hooks,
                                              err, sizeof(err)));
    char *p = key_path(&k, "conv-id-key");
    struct stat st;
    assert(!stat(p, &st));
    /* The header bit is set... */
    uint8_t h[DS4_KVSTORE_FIXED_HEADER];
    FILE *fp = fopen(p, "rb");
    assert(fp);
    assert(fread(h, 1, sizeof(h), fp) == sizeof(h));
    assert(h[6] & DS4_KVSTORE_EXT_CONVERSATION_ID);
    /* ...and the section is the file's last 52 bytes: footer at
     * file_size - 16, header and digest behind it. */
    assert(fseeko(fp, (off_t)(st.st_size - 16), SEEK_SET) == 0);
    uint8_t f[16];
    assert(fread(f, 1, sizeof(f), fp) == sizeof(f));
    assert(memcmp(f, "KVCS", 4) == 0);
    assert(ds4_kvstore_le_get32(f + 4) == 1);
    assert(ds4_kvstore_le_get32(f + 8) == (uint32_t)KV_CONV_ID_TOTAL);
    assert(memcmp(f + 12, "KVCI", 4) == 0);
    uint8_t got[20];
    assert(ds4_kvstore_conv_id_section_read(fp, (uint64_t)st.st_size, got));
    assert(memcmp(got, expect, 20) == 0);
    fclose(fp);
    /* A file missing the section's last byte is "no id", not a corrupt one. */
    size_t tlen;
    unsigned char *tbytes = file_bytes(p, &tlen);
    assert(tlen == (size_t)st.st_size);
    char tpath[320];
    snprintf(tpath, sizeof(tpath), "%s/truncated.kv", dir);
    FILE *tfp = fopen(tpath, "wb");
    assert(tfp && fwrite(tbytes, 1, tlen - 1, tfp) == tlen - 1 && fclose(tfp) == 0);
    fp = fopen(tpath, "rb");
    assert(fp);
    assert(!ds4_kvstore_conv_id_section_read(fp, (uint64_t)(st.st_size - 1), got));
    fclose(fp);
    free(tbytes);
    assert(!unlink(tpath));
    /* The trailer did not break the index: the manifest still answers a
     * prefix search, and its file size is what the store recorded. */
    kv_cache_refresh(&k);
    ds4_kvstore_lookup_bound bound = {0};
    char *ep = key_path(&k, "conv-id-key");
    assert(ds4_kvstore_find_text_prefix_bound(
               &k, "conv-id-key and the turn that follows it", 0, 4, 262144,
               &bound) == entry_index(&k, ep));
    free(ep);
    /* T-16 (docs/KV_CHECKPOINT_FORMAT.md §18, field receipt 2026-12-01 22:32): re-writing
     * the trailer keeps the envelope version it found. ds4_kvstore_fill_header stamps the
     * version-2 whole-payload envelope, and a manifest downgraded that way keeps its
     * size proof true, stops naming any segment (the reader parses the index only for
     * version 3), and poisons the store: every later write is refused because the
     * segments of that one file read as unclaimed. On the box that was 109 refusals
     * over 10 hours and zero checkpoints written. The manifest case is in
     * compartment_case; this fixture publishes a whole-payload file, so the property
     * here is that the rewrite changes nothing the reader depends on. */
    uint8_t hv[DS4_KVSTORE_FIXED_HEADER];
    FILE *vf = fopen(p, "rb");
    assert(vf);
    int rd = (int)fread(hv, 1, sizeof(hv), vf);
    fclose(vf);
    assert(rd == (int)sizeof(hv));
    const uint8_t version_before_rewrite = hv[3];
    kv_cache_rewrite_trailer(&k, p, "conv-id-key", &hooks);
    vf = fopen(p, "rb");
    assert(vf);
    rd = (int)fread(hv, 1, sizeof(hv), vf);
    fclose(vf);
    assert(rd == (int)sizeof(hv));
    assert(hv[3] == version_before_rewrite);
    assert(hv[6] & DS4_KVSTORE_EXT_CONVERSATION_ID);
    /* The whole-store property the field lost: an inventory rebuilt from the disk
     * still claims every byte in it, so a write is admitted. */
    assert(kv_cache_refresh_checked(&k));
    free(p);
    ds4_kvstore_close(&k);
    ds4_tokens_free(&s.tokens);
    DIR *d = opendir(dir);
    assert(d);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *q = malloc(strlen(dir) + strlen(de->d_name) + 2);
        sprintf(q, "%s/%s", dir, de->d_name);
        assert(!unlink(q));
        free(q);
    }
    closedir(d);
    assert(!rmdir(dir));
}
/* T-16 (docs/KV_CHECKPOINT_FORMAT.md §18): re-writing a published manifest's trailer
 * keeps the envelope version. ds4_kvstore_fill_header stamps the version-2 whole-payload
 * envelope, and a manifest downgraded that way keeps its size proof true and stops naming
 * any segment -- the reader parses the 4KVM index only for version 3 -- so every segment
 * it points at reads as unclaimed and the store refuses every write after it. Field
 * receipt: file 87e57d6970d3 re-stamped 2026-12-01 22:32, and from 22:38:12 the box
 * printed `kv cache segment unclaimed` plus `the store inventory could not be read` on
 * 109 turns and wrote no checkpoint at all. The mutation that turns this red is deleting
 * the version restore in kv_cache_rewrite_trailer. */
static void trailer_rewrite_case(ds4_engine *e) {
    mock_row_rate = 8;
    mock_pred_row = 3;
    ds4_session s = {0};
    for (int i = 0; i < 512; i++) ds4_tokens_push(&s.tokens, i % 26);
    uint32_t state[4] = {1, 2, 3, 4};
    memcpy(s.state, state, sizeof(state));
    uint8_t expect[20];
    ds4_kvstore_sha1_bytes(s.tokens.v, (size_t)s.tokens.len * sizeof(int), expect);
    char dir[256];
    strcpy(dir, "/tmp/ds4-kvstore-rewrite-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k = {0};
    assert(ds4_kvstore_open(&k, dir, 1024, false, ds4_kvstore_default_options(),
                            "kvstore-rewrite", NULL, NULL));
    assert(store_seg(&k, e, &s, "rewrite-key", 128));
    char *p = key_path(&k, "rewrite-key");
    kv_cache_refresh(&k);
    assert(entry_index(&k, p) >= 0);
    uint8_t h[DS4_KVSTORE_FIXED_HEADER];
    FILE *fp = fopen(p, "rb");
    assert(fp && fread(h, 1, sizeof(h), fp) == sizeof(h) && fclose(fp) == 0);
    assert(h[3] == (uint8_t)DS4_KVSTORE_VERSION_MANIFEST);
    const int segments_claimed = k.entry[entry_index(&k, p)].segment_count;
    assert(segments_claimed > 0);

    ds4_kvstore_trailer_hooks hooks = {
        .ud = (void *)expect,
        .extra_ext_flags = DS4_KVSTORE_EXT_CONVERSATION_ID,
        .serialized_size = conv_id_trailer_size,
        .write = conv_id_trailer_write,
    };
    kv_cache_rewrite_trailer(&k, p, "rewrite-key", &hooks);

    fp = fopen(p, "rb");
    assert(fp && fread(h, 1, sizeof(h), fp) == sizeof(h) && fclose(fp) == 0);
    assert(h[3] == (uint8_t)DS4_KVSTORE_VERSION_MANIFEST);
    assert(h[6] & DS4_KVSTORE_EXT_CONVERSATION_ID);
    /* The property the box lost: an inventory rebuilt from the disk still claims
     * every byte in the directory, so the next frontier write is admitted. */
    assert(kv_cache_refresh_checked(&k));
    /* And the rebuilt inventory still reads the index: the manifest still names its
     * state and its ranges. With the version byte downgraded this entry comes back
     * naming nothing, which is what made its segments look unclaimed. */
    const int ri = entry_index(&k, p);
    assert(ri >= 0);
    assert(k.entry[ri].segment_count == segments_claimed);
    assert(k.entry[ri].state_sha[0]);
    ds4_kvstore_close(&k);

    DIR *d = opendir(dir);
    assert(d);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *q = malloc(strlen(dir) + strlen(de->d_name) + 2);
        sprintf(q, "%s/%s", dir, de->d_name);
        assert(!unlink(q));
        free(q);
    }
    closedir(d);
    assert(!rmdir(dir));
    mock_row_rate = 0;
    mock_pred_row = 0;
    free(p);
    ds4_tokens_free(&s.tokens);
}

/* T-18 (docs/KV_CHECKPOINT_FORMAT.md §13 D-4 and §19 D-19.2): the two log lines that
 * lied. Field receipt 2026-12-01 22:38 onward: the box printed `the store inventory
 * could not be read (Inappropriate ioctl for device)` 190 times while the real reason
 * was the `segment unclaimed` line above it, and `evicted … size=` reported the
 * manifest's billed total -- bytes that stayed on disk because a survivor named them.
 * The refusal must name the reason; the eviction must add up. */
/* The operator clears the cache from outside: the directory the store opened at boot is
 * gone while the server is still running. Before the recreate at ds4_kvstore.c's
 * inventory walk, this stopped every checkpoint for the life of the process and only a
 * restart healed it (field receipt 2026-12-14 20:40:21, `the store inventory could not
 * be read (opendir …: No such file or directory)`). The mutation that turns this red is
 * dropping the ENOENT retry -- the store then refuses and the directory stays gone. */
static void cleared_directory_case(ds4_engine *e) {
    mock_row_rate = 8;
    mock_pred_row = 3;
    ds4_session s = {0};
    for (int i = 0; i < 512; i++) ds4_tokens_push(&s.tokens, i % 26);
    uint32_t state[4] = {1, 2, 3, 4};
    memcpy(s.state, state, sizeof(state));
    char dir[256];
    strcpy(dir, "/tmp/ds4-kvstore-cleared-XXXXXX");
    assert(mkdtemp(dir));
    cap_log_n = 0;
    cap_log[0] = '\0';
    ds4_kvstore k = {0};
    assert(ds4_kvstore_open(&k, dir, 1024, false, ds4_kvstore_default_options(),
                            "kvstore-cleared", cap_log_add, NULL));
    assert(store_seg(&k, e, &s, "cleared-before", 128));
    assert(kv_file_count(dir) > 0);
    /* Remove what the store published, then the directory itself. */
    DIR *d = opendir(dir);
    assert(d);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *q = malloc(strlen(dir) + strlen(de->d_name) + 2);
        sprintf(q, "%s/%s", dir, de->d_name);
        assert(!unlink(q));
        free(q);
    }
    closedir(d);
    assert(!rmdir(dir));
    assert(access(dir, F_OK) != 0);
    /* The turn that used to be lost: the next checkpoint must write, and the path must
     * come back with it. */
    cap_log_n = 0;
    cap_log[0] = '\0';
    assert(store_seg(&k, e, &s, "cleared-after", 128));
    struct stat st;
    assert(!stat(dir, &st) && S_ISDIR(st.st_mode));
    assert(kv_file_count(dir) > 0);
    assert(strstr(cap_log, "was missing; recreated empty"));
    /* And the scoping that keeps this honest: a directory that exists but cannot be
     * opened is NOT this failure, and the store must not mkdir its way past it. */
    fail_dir = 1;
    cap_log_n = 0;
    cap_log[0] = '\0';
    assert(!store_seg(&k, e, &s, "cleared-denied", 128));
    fail_dir = 0;
    assert(!strstr(cap_log, "was missing; recreated empty"));
    ds4_kvstore_close(&k);
    d = opendir(dir);
    assert(d);
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *q = malloc(strlen(dir) + strlen(de->d_name) + 2);
        sprintf(q, "%s/%s", dir, de->d_name);
        assert(!unlink(q));
        free(q);
    }
    closedir(d);
    assert(!rmdir(dir));
    mock_row_rate = 0;
    mock_pred_row = 0;
    ds4_tokens_free(&s.tokens);
}

static void inventory_reason_case(ds4_engine *e) {
    mock_row_rate = 8;
    mock_pred_row = 3;
    ds4_session s = {0};
    for (int i = 0; i < 512; i++) ds4_tokens_push(&s.tokens, i % 26);
    uint32_t state[4] = {1, 2, 3, 4};
    memcpy(s.state, state, sizeof(state));
    char dir[256];
    strcpy(dir, "/tmp/ds4-kvstore-reason-XXXXXX");
    assert(mkdtemp(dir));
    cap_log_n = 0;
    cap_log[0] = '\0';
    ds4_kvstore k = {0};
    assert(ds4_kvstore_open(&k, dir, 1024, false, ds4_kvstore_default_options(),
                            "kvstore-reason", cap_log_add, NULL));
    for (int round = 1; round <= 5; round++) {
        char key[64];
        snprintf(key, sizeof(key), "reason-key-%d", round);
        while ((int)s.tokens.len < 512 * round)
            ds4_tokens_push(&s.tokens, (int)s.tokens.len % 26);
        assert(store_seg(&k, e, &s, key, 128));
    }
    /* The eviction line adds up: freed = the manifest it removed + the segments no
     * other checkpoint named, and the words say so. */
    kv_cache_refresh(&k);
    uint64_t held0 = k.bytes_held;
    k.budget_bytes = held0 / 2;
    ds4_kvstore_evict(&k, NULL, 0, NULL);
    assert(strstr(cap_log, "evicted reason=disk-cache-full"));
    const char *ev = strstr(cap_log, "evicted reason=disk-cache-full");
    const char *eol = strchr(ev, '\n');
    assert(eol);
    {   /* the honest line: freed, and the two numbers that add up to it */
        char seg[512];
        size_t n = (size_t)(eol - ev);
        if (n >= sizeof(seg)) n = sizeof(seg) - 1;
        memcpy(seg, ev, n);
        seg[n] = 0;
        assert(strstr(seg, " freed="));
        assert(strstr(seg, "(manifest="));
        assert(strstr(seg, "segments="));
    }
    assert(k.bytes_held < held0);
    /* Now the shape a downgraded manifest leaves: a hex-named file no manifest reads.
     * The inventory refuses, and the refusal says why. */
    /* Back to a budget the next write fits: this case is about the inventory, not
     * about room. */
    k.budget_bytes = 1024ull * 1024ull * 1024ull;
    const char *bogus = "0123456789abcdef0123456789abcdef01234567";
    char bp[400];
    snprintf(bp, sizeof(bp), "%s/%s.kv", dir, bogus);
    FILE *bf = fopen(bp, "wb");
    assert(bf && fwrite("nobody names me", 1, 15, bf) == 15 && fclose(bf) == 0);
    assert(!kv_cache_refresh_checked(&k));
    assert(k.inventory_error[0]);
    assert(strstr(k.inventory_error, "unclaimed"));
    assert(strstr(k.inventory_error, bogus));
    errno = 0;
    cap_log_n = 0;
    cap_log[0] = '\0';
    assert(!store_seg(&k, e, &s, "reason-key-refused", 128));
    const char *r = strstr(cap_log, "could not be read");
    assert(r);
    assert(strstr(r, "unclaimed"));
    assert(!strstr(r, "Inappropriate ioctl"));
    assert(!strstr(r, "(Success)"));
    /* The other writer takes the same refusal (ds4_kvstore_store_live_prefix_text),
     * and it printed the same stale errno on the box. Both sites are gated. */
    cap_log_n = 0;
    cap_log[0] = '\0';
    char err2[160];
    assert(!ds4_kvstore_store_live_prefix_text(&k, e, &s, &s.tokens, s.tokens.len,
               "near-tail", "reason-key-text", DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
               "responses-prompt", NULL, err2, sizeof(err2)));
    const char *r2 = strstr(cap_log, "could not be read");
    assert(r2);
    assert(strstr(r2, "unclaimed"));
    assert(!strstr(r2, "Inappropriate ioctl"));
    assert(!strstr(r2, "(Success)"));
    /* Now the retired kind, on the writer that the continued ladder and the cold
     * first-prompt save used to call: no key text means the server's own decode, and
     * the store refuses it on both writers with a line that names the kind and the
     * section (docs §21, owner ruling 2026-12-14 -- one checkpoint type). */
    cap_log_n = 0;
    cap_log[0] = '\0';
    char err3[160];
    assert(!ds4_kvstore_store_live_prefix_text(&k, e, &s, &s.tokens, s.tokens.len,
               "continued", NULL, 0, NULL, NULL, err3, sizeof(err3)));
    assert(strstr(cap_log, "kv cache store refused"));
    assert(strstr(cap_log, "key=token-text"));
    ds4_kvstore_close(&k);
    DIR *d = opendir(dir);
    assert(d);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *q = malloc(strlen(dir) + strlen(de->d_name) + 2);
        sprintf(q, "%s/%s", dir, de->d_name);
        assert(!unlink(q));
        free(q);
    }
    closedir(d);
    assert(!rmdir(dir));
    mock_row_rate = 0;
    mock_pred_row = 0;
    ds4_tokens_free(&s.tokens);
}

/* C11(c) (owner ruling 2026-11-28): a request never destroys a checkpoint, so a
 * candidate it rejects is passed over by the search instead of unlinked. For the
 * server's fork walk the store owes two things: a reject list the request owns,
 * and a ceiling at the depth the two histories still agree on -- a checkpoint's
 * recurrent state belongs to its own frontier, so a deeper file is not a resume
 * with fewer rows, it is a miss. The three fixtures are nested prefixes of one
 * prompt at three depths, which is the 2026-11-28 17:46 shape in miniature: four
 * candidates deeper than the divergence and the usable one far below them. */
static void fork_walk_case(ds4_engine *e){
    ds4_session shallow={0},mid={0},deep={0};
    for(int i=0;i<512;i++)ds4_tokens_push(&shallow.tokens,i%26);
    for(int i=0;i<640;i++)ds4_tokens_push(&mid.tokens,i%26);
    for(int i=0;i<768;i++)ds4_tokens_push(&deep.tokens,i%26);
    uint32_t state[4]={0x80000000,0x3f800001,0x7f7fffff,0x00000001};
    memcpy(shallow.state,state,sizeof(state));
    memcpy(mid.state,state,sizeof(state));
    memcpy(deep.state,state,sizeof(state));
    char dir[256];
    strcpy(dir,"/tmp/ds4-kvstore-fork-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k={0};
    ds4_kvstore_options o=ds4_kvstore_default_options();
    assert(ds4_kvstore_open(&k,dir,1024,false,o,"kvstore-fork",NULL,NULL));
    assert(store(&k,e,&shallow,"foo","cold"));
    assert(store(&k,e,&mid,"foo-bar","cold"));
    assert(store(&k,e,&deep,"foo-bar-baz-qux","cold"));
    char *short_p=key_path(&k,"foo"),*mid_p=key_path(&k,"foo-bar"),
         *deep_p=key_path(&k,"foo-bar-baz-qux");
    const char *prompt="foo-bar-baz-qux and the turn that follows it";
    ds4_kvstore_lookup_bound bound={0};
    /* Nothing rejected: the deepest checkpoint whose text is a prefix of the prompt
     * wins. This is the candidate a re-rendered client forks inside. */
    assert(ds4_kvstore_find_text_prefix_bound(&k,prompt,0,4,262144,&bound)
           ==entry_index(&k,deep_p));
    /* The reject list: "not this one" moves the search to the next candidate the
     * request could still use, and the rejected file stays in the index and on the
     * disk -- it is exactly right for the rendering that wrote it. */
    const char *seen[3]={deep_p,mid_p,short_p};
    bound.exclude=seen;bound.exclude_count=1;
    assert(ds4_kvstore_find_text_prefix_bound(&k,prompt,0,4,262144,&bound)
           ==entry_index(&k,mid_p));
    assert(!access(deep_p,F_OK));
    bound.exclude_count=2;
    assert(ds4_kvstore_find_text_prefix_bound(&k,prompt,0,4,262144,&bound)
           ==entry_index(&k,short_p));
    bound.exclude_count=3;
    assert(ds4_kvstore_find_text_prefix_bound(&k,prompt,0,4,262144,&bound)<0);
    /* The ceiling, with nothing rejected: every checkpoint deeper than the depth
     * the two histories agree on is passed over without being opened. */
    bound.exclude=NULL;bound.exclude_count=0;
    bound.frontier_max_tokens=640;
    assert(ds4_kvstore_find_text_prefix_bound(&k,prompt,0,4,262144,&bound)
           ==entry_index(&k,mid_p));
    bound.frontier_max_tokens=512;
    assert(ds4_kvstore_find_text_prefix_bound(&k,prompt,0,4,262144,&bound)
           ==entry_index(&k,short_p));
    bound.frontier_max_tokens=1;
    assert(ds4_kvstore_find_text_prefix_bound(&k,prompt,0,4,262144,&bound)<0);
    /* The load honors the same bound, and a bounded-out file is still on the disk
     * afterwards: a miss never unlinks (the contract the trailer hooks already
     * carry, now true for a fork as well). */
    bound.frontier_max_tokens=640;
    ds4_session sink={0};
    ds4_tokens effective={0};
    ds4_kvstore_load_result lr={0};
    assert(ds4_kvstore_try_load_text_bound(&k,e,&sink,prompt,&effective,&lr,NULL,true,
                                          &bound)==640);
    assert(!access(deep_p,F_OK)&&!access(mid_p,F_OK)&&!access(short_p,F_OK));
    ds4_kvstore_load_result_free(&lr);
    ds4_tokens_free(&effective);
    ds4_tokens_free(&sink.tokens);
    /* The whole walk removed nothing from the store: six lookups, one load, three
     * files, and the inventory still holds all three. */
    kv_cache_refresh(&k);
    assert(k.len==3);
    for(int i=0;i<k.len;i++)assert(!access(k.entry[i].path,F_OK));
    /* The single-kind rule, read half (docs §21, owner ruling 2026-12-14: the old kind is
     * decommissioned). A checkpoint keyed by the server's own decode carries neither visible
     * bit in header byte 6, and it is not a candidate even when its text is the longest byte
     * prefix of the prompt -- the shape that made the aligned ladder cost 8,532 MiB and
     * 19,590.1 ms for a resume no fork could use (measured 2026-12-13 21:53:25). The writer
     * cannot produce that kind any more, so the fixture stands one up by clearing the two key
     * bits and leaving the conversation-id bit alone. */
    {
        FILE *rf = fopen(deep_p, "r+b");
        assert(rf);
        uint8_t hb = 0;
        assert(fseek(rf, 6, SEEK_SET) == 0 && fread(&hb, 1, 1, rf) == 1);
        hb = (uint8_t)(hb & ~(DS4_KVSTORE_EXT_RESPONSES_VISIBLE |
                              DS4_KVSTORE_EXT_THINKING_VISIBLE));
        assert(fseek(rf, 6, SEEK_SET) == 0 && fwrite(&hb, 1, 1, rf) == 1);
        assert(!fclose(rf));
    }
    bound.frontier_max_tokens=0;   /* no ceiling: the pass-over must be about the kind */
    assert(ds4_kvstore_find_text_prefix_bound(&k,prompt,0,4,262144,&bound)
           ==entry_index(&k,mid_p));
    /* Passing it over does not destroy it -- C11 still holds on a miss. */
    assert(!access(deep_p,F_OK));
    for(int i=0;i<k.len;i++)assert(!unlink(k.entry[i].path));
    ds4_kvstore_close(&k);
    assert(!rmdir(dir));
    ds4_tokens_free(&shallow.tokens);
    ds4_tokens_free(&mid.tokens);
    ds4_tokens_free(&deep.tokens);
    free(short_p);free(mid_p);free(deep_p);
}

/* Two properties, one case.  (1) A candidate the store cannot read must be named back
 * to the caller, the way an identity refusal is: the field shape is a manifest whose
 * payload is incomplete, and here it is a row segment that is gone while the state
 * remains.  (2) A manifest whose STATE is gone is no longer offered at all -- the retire
 * rule unlinks that segment and leaves the manifest, the reconcile erases the claim on
 * every refresh, and the search now refuses such a head (G21).  On the live box 2,810 of
 * 2,922 manifests were in that state (read-only header audit,
 * ~/.ds4/scratch/store-inventory.py, 2026-12-13), and before G20 each one that won the
 * longest-prefix search ended the whole disk walk: the caller could not exclude a file
 * it was not told about, so `if (!retry_shorter) break;` fired and the turn rebuilt from
 * token zero.  Measured cost, same day 11:11:24 on the 512k profile: a fork at token
 * 196,642 of a 317,958-token prompt and 318,956 tokens rebuilt in 382.6 s.  Twenty
 * such events in ~/ds4-router.log, every one of them followed by `ctx=0..`. */
static void unreadable_candidate_names_itself_case(ds4_engine *e){
    mock_row_rate=8;
    mock_pred_row=3;
    ds4_session shallow={0},mid={0},deep={0};
    for(int i=0;i<512;i++)ds4_tokens_push(&shallow.tokens,i%26);
    for(int i=0;i<640;i++)ds4_tokens_push(&mid.tokens,i%26);
    for(int i=0;i<768;i++)ds4_tokens_push(&deep.tokens,i%26);
    uint32_t state[4]={0x80000000,0x3f800001,0x7f7fffff,0x00000001};
    memcpy(shallow.state,state,sizeof(state));
    memcpy(mid.state,state,sizeof(state));
    memcpy(deep.state,state,sizeof(state));
    char dir[256];
    strcpy(dir,"/tmp/ds4-kvstore-unreadable-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k={0};
    ds4_kvstore_options o=ds4_kvstore_default_options();
    assert(ds4_kvstore_open(&k,dir,1024,false,o,"kvstore-unreadable",cap_log_add,NULL));
    assert(store_seg(&k,e,&shallow,"foo",128));
    assert(store_seg(&k,e,&mid,"foo-bar",128));
    assert(store_seg(&k,e,&deep,"foo-bar-baz-qux",128));
    char *short_p=key_path(&k,"foo"),*mid_p=key_path(&k,"foo-bar"),
         *deep_p=key_path(&k,"foo-bar-baz-qux");
    /* Retire the deepest head the way the store does: its state segment leaves, its
     * manifest and shared rows stay. It is still the longest text prefix. */
    kv_cache_refresh(&k);
    const int di=entry_index(&k,deep_p);
    char sp[320];
    assert(k.entry[di].state_sha[0]);
    /* G20 is proven on a ROW segment, not on the state.  A manifest whose STATE is gone
     * is no longer offered to the search at all (G21, phase two below), so the naming
     * guarantee has to be checked on a head the search still hands back. */
    assert(k.entry[di].segment_count>0);
    /* The LAST row, not the first: the three heads repeat the same token pattern, so
     * their leading row segments are the same files (that sharing is the store's design,
     * §10.1), and unlinking a leading one would break the shallower heads too. */
    snprintf(sp,sizeof(sp),"%s/%s.kv",dir,k.entry[di].rows[k.entry[di].segment_count-1].name);
    assert(!unlink(sp));
    kv_cache_refresh(&k);
    const char *prompt="foo-bar-baz-qux and the turn that follows it";
    ds4_session sink={0};
    ds4_tokens effective={0};
    ds4_kvstore_load_result lr={0};
    /* It is still the candidate the unbounded search picks, and it still cannot
     * load: the miss is correct, the silence is not. */
    ds4_kvstore_lookup_bound open_bound={0};
    assert(ds4_kvstore_find_text_prefix_bound(&k,prompt,0,4,262144,&open_bound)==di);
    cap_log_n=0;cap_log[0]='\0';
    assert(ds4_kvstore_try_load_text_bound(&k,e,&sink,prompt,&effective,&lr,NULL,true,
                                          NULL)==0);
    /* The reason string is the other half of the fix.  Every one of the twenty field
     * refusals printed `kv cache load failed ... : ` and stopped, because the
     * segment-miss returns wrote nothing into err and the operator got no cause. */
    assert(strstr(cap_log,"kv cache segment miss"));
    char *why=strstr(cap_log,"kv cache load failed");
    assert(why);
    assert(strstr(why,"row segment "));
    assert(strstr(why,"is absent"));
    /* The store must say which file it could not read, and how deep that file was,
     * or the caller has nothing to exclude and the search ends here. */
    assert(lr.path);                          /* the red assertion, now the fix */
    assert(!strcmp(lr.path,deep_p));
    assert(lr.rejected_depth==(uint32_t)k.entry[di].tokens);
    assert(!access(deep_p,F_OK));             /* a miss never unlinks */
    ds4_tokens_free(&effective);
    /* That verdict is exactly what the server's walk consumes: the path onto its
     * exclude list, the depth as its ceiling.  The same search then reaches the next
     * shallower head instead of ending and rebuilding the prompt from token zero. */
    const char *seen[1]={lr.path};
    ds4_kvstore_lookup_bound bound={0};
    bound.exclude=seen;bound.exclude_count=1;
    bound.frontier_max_tokens=(int)lr.rejected_depth;
    ds4_kvstore_load_result lr2={0};
    ds4_tokens effective2={0};
    assert(ds4_kvstore_try_load_text_bound(&k,e,&sink,prompt,&effective2,&lr2,NULL,true,
                                          &bound)==640);
    assert(!access(deep_p,F_OK)&&!access(mid_p,F_OK)&&!access(short_p,F_OK));
    /* G21, phase two: a manifest whose state segment is gone is not a candidate.  The
     * reconcile already erases the claim on every refresh (ds4_kvstore.c:741-753); the
     * search now refuses to offer what can never load, so the caller's four attempts go
     * to heads that can answer.  The population it removes from the live walk is
     * measured: 2,810 of 2,922 manifests in the 512k store. */
    assert(k.entry[di].state_sha[0]);
    snprintf(sp,sizeof(sp),"%s/%s.kv",dir,k.entry[di].state_sha);
    assert(!unlink(sp));
    kv_cache_refresh(&k);
    const int di2=entry_index(&k,deep_p);
    assert(!k.entry[di2].state_sha[0]);        /* the reconcile cleared the claim */
    ds4_kvstore_lookup_bound open2={0};
    const int below=ds4_kvstore_find_text_prefix_bound(&k,prompt,0,4,262144,&open2);
    assert(below>=0&&below!=di2);
    assert(!strcmp(k.entry[below].path,mid_p));
    assert(!access(deep_p,F_OK));              /* filtered out of the search, never deleted */
    ds4_kvstore_load_result_free(&lr);
    ds4_kvstore_load_result_free(&lr2);
    ds4_tokens_free(&effective2);
    ds4_kvstore_close(&k);
    ds4_tokens_free(&shallow.tokens);
    ds4_tokens_free(&mid.tokens);
    ds4_tokens_free(&deep.tokens);
    ds4_tokens_free(&sink.tokens);
    DIR *d=opendir(dir);assert(d);
    struct dirent *de;
    while((de=readdir(d))){
        if(!strcmp(de->d_name,".")||!strcmp(de->d_name,".."))continue;
        char *q=malloc(strlen(dir)+strlen(de->d_name)+2);
        sprintf(q,"%s/%s",dir,de->d_name);
        assert(!unlink(q));free(q);
    }
    closedir(d);
    assert(!rmdir(dir));
    mock_row_rate=0;
    mock_pred_row=0;
    free(short_p);free(mid_p);free(deep_p);
}

/* The lineage pointer (docs §22): a manifest names the checkpoint it extends by
 * sha, depth and the token-id digests, and the next store carries rows from it
 * without asking a text question.  A re-stamp (touch) keeps the fields; a wrong
 * claim is refused and the byte-prefix fallback decides. */
static void lineage_case(ds4_engine *e) {
    mock_row_rate = 8;
    mock_pred_row = 3;
    save_state_calls = save_rows_calls = load_state_calls = load_rows_calls = 0;
    ds4_session p = {0}, c = {0};
    for (int i = 0; i < 512; i++) ds4_tokens_push(&p.tokens, i % 26);
    for (int i = 0; i < 640; i++) ds4_tokens_push(&c.tokens, i % 26);
    uint32_t state[4] = {0x80000000, 0x3f800001, 0x7f7fffff, 0x00000001};
    memcpy(p.state, state, sizeof(state));
    memcpy(c.state, state, sizeof(state));
    char dir[256];
    strcpy(dir, "/tmp/ds4-kvstore-lineage-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k = {0};
    assert(ds4_kvstore_open(&k, dir, 1024, false, ds4_kvstore_default_options(),
                            "kvstore-lineage", NULL, NULL));
    char err[160], msha[41] = {0};
    /* Parent, key text "alpha": the manifest carries its own ids_digest (kind 1). */
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &p, &p.tokens, p.tokens.len,
                                                  "cold", "alpha",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", NULL, 128,
                                                  NULL, 0u, msha, err, sizeof(err)));
    char *p_p = key_path(&k, "alpha");
    kv_cache_refresh(&k);
    const int pi = entry_index(&k, p_p);
    assert(k.entry[pi].version == DS4_KVSTORE_VERSION_MANIFEST);
    assert(k.entry[pi].ids_digest_kind == DS4_KVSTORE_IDS_DIGEST_SHA1_IDS);
    assert(k.entry[pi].layout_flags == 0u && k.entry[pi].parent_tokens == 0u);
    assert(!strcmp(k.entry[pi].sha, msha));
    uint8_t want_digest[20];
    ds4_kvstore_sha1_bytes(p.tokens.v, (size_t)p.tokens.len * sizeof(int), want_digest);
    assert(!memcmp(k.entry[pi].ids_digest, want_digest, 20));
    /* Child, key text "beta": NOT a prefix of the parent's text, so only the lineage
     * pointer can find the donor.  The claim names the parent's sha and depth. */
    char csha[41] = {0};
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &c, &c.tokens, c.tokens.len,
                                                  "near-tail", "beta",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", NULL, 128,
                                                  msha, 512u, csha, err, sizeof(err)));
    char *c_p = key_path(&k, "beta");
    kv_cache_refresh(&k);
    const int ci = entry_index(&k, c_p);
    const int pi2 = entry_index(&k, p_p);   /* the child's store refreshed the array */
    assert(k.entry[ci].layout_flags == DS4_KVSTORE_LAYOUT_LINEAGE);
    assert(k.entry[ci].parent_tokens == 512u);
    assert(!strcmp(k.entry[ci].parent_sha, msha));
    assert(k.entry[ci].ids_digest_kind == DS4_KVSTORE_IDS_DIGEST_SHA1_IDS);
    uint8_t want_parent[20];
    ds4_kvstore_sha1_bytes(c.tokens.v, 512u * sizeof(int), want_parent);
    assert(!memcmp(k.entry[ci].parent_ids_digest, want_parent, 20));
    assert(!memcmp(k.entry[ci].parent_ids_digest, k.entry[pi2].ids_digest, 20));
    /* The donor came by lineage: the parent's ranges are all inherited and the child
     * writes only its tail [512,640).  The text search alone would find nothing. */
    assert(k.entry[ci].segment_count == 5);
    for (int i = 0; i < 4; i++)
        assert(!strcmp(k.entry[ci].rows[i].name, k.entry[pi2].rows[i].name));
    assert(k.entry[ci].rows[4].row_start == 512 && k.entry[ci].rows[4].row_end == 640);
    /* A re-stamp keeps the lineage: touch the manifest and read it back. */
    assert(ds4_kvstore_touch_file(k.entry[ci].path, 7));
    ds4_kvstore_entry re = {0};
    uint32_t tb = 0;
    FILE *rf = fopen(k.entry[ci].path, "rb");
    assert(rf && ds4_kvstore_read_header(rf, &re, &tb));
    fclose(rf);
    assert(re.layout_flags == DS4_KVSTORE_LAYOUT_LINEAGE);
    assert(re.parent_tokens == 512u && !strcmp(re.parent_sha, msha));
    assert(!memcmp(re.parent_ids_digest, want_parent, 20));
    assert(!memcmp(re.ids_digest, k.entry[ci].ids_digest, 20));
    assert(re.ids_digest_kind == DS4_KVSTORE_IDS_DIGEST_SHA1_IDS);
    ds4_kvstore_entry_free(&re);
    /* A claim naming nothing is refused: no lineage, and with no text-prefix donor
     * the child rewrites every range -- the control that the digest decides it. */
    ds4_session w = {0};
    for (int i = 0; i < 768; i++) ds4_tokens_push(&w.tokens, i % 26);
    memcpy(w.state, state, sizeof(state));
    char bad_sha[41];
    memcpy(bad_sha, msha, 41);
    bad_sha[0] = bad_sha[0] == '0' ? '1' : '0';
    char werr[160] = {0};
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &w, &w.tokens, w.tokens.len,
                                                  "near-tail", "gamma",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", NULL, 128,
                                                  bad_sha, 512u, NULL, werr, sizeof(werr)));
    char *w_p = key_path(&k, "gamma");
    kv_cache_refresh(&k);
    const int wi = entry_index(&k, w_p);
    assert(k.entry[wi].layout_flags == 0u);
    assert(k.entry[wi].parent_tokens == 0u);
    assert(k.entry[wi].segment_count == 6);   /* every range rewritten, no donor */
    free(p_p); free(c_p); free(w_p);
    ds4_tokens_free(&p.tokens);
    ds4_tokens_free(&c.tokens);
    ds4_tokens_free(&w.tokens);
    ds4_kvstore_close(&k);
    DIR *d = opendir(dir);
    assert(d);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char q[400];
        snprintf(q, sizeof(q), "%s/%s", dir, de->d_name);
        assert(!unlink(q));
    }
    closedir(d);
    assert(!rmdir(dir));
    mock_row_rate = 0;
    mock_pred_row = 0;
}

/* The drift classifier: the stored token history's rendered text against the
 * prompt text.  The mock token_text maps id -> 'a' + id%26, so [0,1,2] renders
 * "abc".  Same text with a longer prompt is the tokenization drift (accept the
 * stored ids); a differing byte is a content fork (reject). */
static void drift_text_case(ds4_engine *e) {
    ds4_tokens stored = {0};
    ds4_tokens_push(&stored, 0);
    ds4_tokens_push(&stored, 1);
    ds4_tokens_push(&stored, 2);
    assert(ds4_kvstore_token_text_prefix_agrees(e, &stored, "abcdef"));
    assert(!ds4_kvstore_token_text_prefix_agrees(e, &stored, "abdcef"));
    assert(!ds4_kvstore_token_text_prefix_agrees(e, &stored, "ab"));
    assert(!ds4_kvstore_token_text_prefix_agrees(e, &stored, NULL));
    ds4_tokens empty = {0};
    assert(!ds4_kvstore_token_text_prefix_agrees(e, &empty, "abc"));
    ds4_tokens_free(&stored);
}

/* The lineage tree's removal rule (design §14): a node leaves only with its whole
 * subtree, so a root with a child keeps its state through the retire rule and
 * survives eviction until its last child is gone.  The root here is a precomputed
 * context: the child extends its text (so the byte-prefix retire predicate would
 * mark it) and names it as its parent (so the tree says it has a child). */
static void tree_case(ds4_engine *e) {
    mock_row_rate = 8;
    mock_pred_row = 3;
    uint8_t id[20];
    for (int i = 0; i < 20; i++) id[i] = (uint8_t)(0x3a + i * 5);
    ds4_session root = {0}, child = {0};
    for (int i = 0; i < 512; i++) ds4_tokens_push(&root.tokens, i % 26);
    for (int i = 0; i < 640; i++) ds4_tokens_push(&child.tokens, i % 26);
    uint32_t state[4] = {0x80000000, 0x3f800001, 0x7f7fffff, 0x00000001};
    memcpy(root.state, state, sizeof(state));
    memcpy(child.state, state, sizeof(state));
    char dir[256];
    strcpy(dir, "/tmp/ds4-kvstore-tree-XXXXXX");
    assert(mkdtemp(dir));
    ds4_kvstore k = {0};
    assert(ds4_kvstore_open(&k, dir, 1024, false, ds4_kvstore_default_options(),
                            "kvstore-tree", NULL, NULL));
    const ds4_kvstore_trailer_hooks hooks = {
        .ud = (void *)id,
        .extra_ext_flags = DS4_KVSTORE_EXT_CONVERSATION_ID,
        .serialized_size = retire_id_size,
        .write = retire_id_write,
    };
    char err[160], msha[41] = {0};
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &root, &root.tokens, root.tokens.len,
                                                  "cold", "alpha",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", &hooks, 128,
                                                  NULL, 0u, msha, err, sizeof(err)));
    assert(ds4_kvstore_store_live_prefix_segments(&k, e, &child, &child.tokens, child.tokens.len,
                                                  "near-tail", "alpha-beta",
                                                  DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
                                                  "responses-prompt", &hooks, 128,
                                                  msha, 512u, NULL, err, sizeof(err)));
    char *root_p = key_path(&k, "alpha");
    char *child_p = key_path(&k, "alpha-beta");
    kv_cache_refresh(&k);
    const int ri = entry_index(&k, root_p);
    const int ci = entry_index(&k, child_p);
    assert(k.entry[ci].layout_flags == DS4_KVSTORE_LAYOUT_LINEAGE);
    assert(!strcmp(k.entry[ci].parent_sha, msha));
    assert(k.entry[ci].segment_count == 5);
    /* The child's text extends the root's, so the byte-prefix predicate alone would
     * mark the root superseded; the tree says the root has a child and it keeps its
     * state.  The store-path mark is skipped for the same reason. */
    assert(k.entry[ri].superseded == 0);
    char root_state[DS4_KVSTORE_SEGMENT_NAME];
    memcpy(root_state, k.entry[ri].state_sha, sizeof(root_state));
    assert(root_state[0]);
    k.superseded_cold = true;
    ds4_kvstore_evict(&k, NULL, 0, NULL);   /* the boot half derives: the root stays */
    kv_cache_refresh(&k);
    assert(k.entry[entry_index(&k, root_p)].superseded == 0);
    /* Read the child once so its exit rank is above the root's (the root's
     * last-used is its creation second, the child's is now + one read): without
     * the tree filter the root would be the lowest-ranked victim, so the case
     * depends on the filter it claims to test. */
    assert(ds4_kvstore_touch_file(child_p, 1));
    kv_cache_refresh(&k);
    /* Eviction: the child is the leaf and leaves first; the root keeps its state
     * and its manifest. */
    k.budget_bytes = k.bytes_held - 1;
    ds4_kvstore_evict(&k, NULL, 0, NULL);
    char p[400];
    snprintf(p, sizeof(p), "%s/%s.kv", dir, root_state);
    assert(access(p, F_OK) == 0);          /* the root's state survives its child */
    assert(access(root_p, F_OK) == 0);     /* the root is still the spawn point */
    assert(access(child_p, F_OK) != 0);    /* the child is the leaf that left */
    /* With its last child gone the root is a leaf; now it leaves. */
    kv_cache_refresh(&k);
    k.budget_bytes = k.bytes_held - 1;
    ds4_kvstore_evict(&k, NULL, 0, NULL);
    assert(access(root_p, F_OK) != 0);
    free(root_p); free(child_p);
    ds4_tokens_free(&root.tokens);
    ds4_tokens_free(&child.tokens);
    ds4_kvstore_close(&k);
    DIR *d = opendir(dir);
    assert(d);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char q[400];
        snprintf(q, sizeof(q), "%s/%s", dir, de->d_name);
        assert(!unlink(q));
    }
    closedir(d);
    assert(!rmdir(dir));
}

int main(void){
    strcpy(fixture_dir,"/tmp/ds4-kvstore-tail-XXXXXX");
    assert(mkdtemp(fixture_dir));
    ds4_engine e={
        .qwen=1
    };
    ds4_session s={
        0
    },loaded={
        0
    };
    for(int i=0;i<512;i++)ds4_tokens_push(&s.tokens,i%26);
    uint32_t state[4]={
        0x80000000,0x3f800001,0x7f7fffff,0x00000001
    };
    memcpy(s.state,state,sizeof(state));
    ds4_kvstore k={
        0
    };
    ds4_kvstore_options opt=ds4_kvstore_default_options();
    assert(ds4_kvstore_open(&k,fixture_dir,1,false,opt,"kvstore-test",NULL,NULL));
    assert(store(&k,&e,&s,"ordinary","cold"));
    char *ordinary=key_path(&k,"ordinary");
    struct stat old;
    assert(!stat(ordinary,&old));
    assert(store(&k,&e,&s,"prefix-A","near-tail"));
    char *a=key_path(&k,"prefix-A");
    assert(store(&k,&e,&s,"prefix-B","near-tail"));
    char *b=key_path(&k,"prefix-B");
    limits(&k);
    /* Failed staging/write/rename leaves both prior tails and ordinary anchor. */
    for(int i=0;i<3;i++){
        fail_stage=i==0;
        fail_write=i==1;
        fail_rename=i==2;
        assert(!store(&k,&e,&s,"failed","near-tail"));
        assert(!access(a,F_OK)&&!access(b,F_OK)&&!access(ordinary,F_OK));
        limits(&k);
    }fail_stage=fail_write=fail_rename=0;
    fail_dir=1;
    assert(!store(&k,&e,&s,"dir-failure","near-tail"));
    fail_dir=0;
    fail_read_dir=1;
    assert(!store(&k,&e,&s,"read-dir-failure","near-tail"));
    fail_read_dir=0;
    limits(&k);
    fail_read_path=ordinary;
    assert(!store(&k,&e,&s,"unreadable-inventory","near-tail"));
    fail_read_path=NULL;
    assert(!access(ordinary,F_OK));
    limits(&k);
    char badpath[300];
    snprintf(badpath,sizeof(badpath),"%s/0000000000000000000000000000000000000000.kv",fixture_dir);
    FILE *bad=fopen(badpath,"wb");
    assert(bad&&fwrite("bad",1,3,bad)==3&&!fclose(bad));
    assert(!store(&k,&e,&s,"bad-inventory","near-tail"));
    assert(!access(ordinary,F_OK));
    assert(!unlink(badpath));
    limits(&k);
    /* An eviction that cannot run destroys nothing. Under the cap a write needs no
     * eviction at all, so a blocked unlink is invisible to it and the checkpoint
     * lands. At the cap, where room has to be made first, the same blocked unlink
     * becomes a refusal and every file stays exactly where it was -- the store
     * never buys a write by leaving a checkpoint half-deleted. This is the shape
     * the supplementary pool used to enforce with its own rollback; with one
     * admission rule (C10) it is now the store's behaviour for every reason. */
    kv_cache_refresh(&k);
    uint64_t held=0;
    for(int i=0;i<k.len;i++)held+=k.entry[i].file_size;
    const ds4_kvstore_entry *victim=NULL;
    for(int i=0;i<k.len;i++){
        double r=kv_evict_rank(&k,&k.entry[i]);
        if(!victim||r<kv_evict_rank(&k,victim))victim=&k.entry[i];
    }
    assert(victim);
    char *vpath=strdup(victim->path);
    fail_unlink_path=vpath;
    k.budget_bytes=held+1024ull*1024ull;        /* room to spare: no eviction needed */
    assert(store(&k,&e,&s,"evict-not-needed","near-tail"));
    assert(!access(a,F_OK)&&!access(b,F_OK));
    char *landed=key_path(&k,"evict-not-needed");
    assert(!access(landed,F_OK));
    free(landed);
    kv_cache_refresh(&k);
    held=0;
    for(int i=0;i<k.len;i++)held+=k.entry[i].file_size;
    k.budget_bytes=held;                        /* not one byte free */
    assert(!store(&k,&e,&s,"evict-blocked","near-tail"));
    fail_unlink_path=NULL;
    free(vpath);
    assert(!access(a,F_OK)&&!access(b,F_OK));
    char *blocked=key_path(&k,"evict-blocked");
    assert(access(blocked,F_OK));               /* refused: never published */
    free(blocked);
    k.budget_bytes=1024ull*1024ull;
    limits(&k);
    /* Compatible ordinary read-only duplicate is neither demoted nor rewritten. */
    assert(!chmod(ordinary,0400));
    int stages=stage_calls;
    assert(store(&k,&e,&s,"ordinary","near-tail"));
    assert(stage_calls==stages);
    struct stat now;
    assert(!stat(ordinary,&now)&&old.st_size==now.st_size);
    assert(!chmod(ordinary,0600));
    /* The same visible key from another model cannot replace an anchor. */
    size_t model_n1,model_n2;
    unsigned char *model_before=file_bytes(ordinary,&model_n1);
    e.model_id=1;
    stages=stage_calls;
    assert(!store(&k,&e,&s,"ordinary","near-tail")&&stage_calls==stages);
    unsigned char *model_after=file_bytes(ordinary,&model_n2);
    assert(model_n1==model_n2&&!memcmp(model_before,model_after,model_n1));
    free(model_before);
    free(model_after);
    e.model_id=0;
    /* Growing trailer can pass estimation but must fail the final published cap.
     * The estimate says one byte and the write produces 200 KiB, so the budget is
     * set between the two: the refusal is about the growth, not about a pool share
     * that no longer exists. A refusal publishes nothing and destroys nothing. */
    ds4_kvstore_trailer_hooks growing={.serialized_size=growing_trailer_size,
                                      .write=growing_trailer_write};
    char trailer_err[160];
    stages=stage_calls;
    kv_cache_refresh(&k);
    uint64_t held_before_grow=0;
    for(int i=0;i<k.len;i++)held_before_grow+=k.entry[i].file_size;
    k.budget_bytes=held_before_grow+100ull*1024ull;   /* the estimate fits, 200 KiB does not */
    assert(!ds4_kvstore_store_live_prefix_text(&k,&e,&s,&s.tokens,s.tokens.len,
        "near-tail","growing-trailer",DS4_KVSTORE_EXT_RESPONSES_VISIBLE,
        "responses-prompt",&growing,trailer_err,sizeof(trailer_err)));
    k.budget_bytes=1024*1024;
    char *grown_path=key_path(&k,"growing-trailer");
    assert(stage_calls==stages+1&&access(grown_path,F_OK)&&!access(ordinary,F_OK));
    free(grown_path);
    limits(&k);
    /* Incompatible published ordinary path is never unlinked or replaced. */
    FILE *f=fopen(ordinary,"r+b");
    assert(f);
    assert(!fseek(f,16,SEEK_SET));
    uint8_t ctx[4];
    ds4_kvstore_le_put32(ctx,524288);
    assert(fwrite(ctx,1,4,f)==4&&!fclose(f));
    size_t n1,n2;
    unsigned char *before=file_bytes(ordinary,&n1);
    stages=stage_calls;
    assert(!store(&k,&e,&s,"ordinary","near-tail"));
    unsigned char *after=file_bytes(ordinary,&n2);
    assert(n1==n2&&!memcmp(before,after,n1)&&stage_calls==stages);
    free(before);
    free(after);
    f=fopen(ordinary,"r+b");
    assert(f&&!fseek(f,16,SEEK_SET));
    ds4_kvstore_le_put32(ctx,262144);
    assert(fwrite(ctx,1,4,f)==4&&!fclose(f));
    assert(store(&k,&e,&s,"prefix-C","near-tail"));
    limits(&k);
    assert(!access(ordinary,F_OK));
    /* Prefix/hash and mock payload restoration, including exact f32 bit patterns. */
    ds4_tokens effective={
        0
    };
    ds4_kvstore_load_result result={
        0
    };
    assert(ds4_kvstore_try_load_text(&k,&e,&loaded,"prefix-C-suffix",&effective,&result,NULL,true)==512);
    assert(!memcmp(loaded.state,state,sizeof(state)));
    assert(ds4_tokens_starts_with(&effective,&s.tokens)&&effective.len==519);
    ds4_kvstore_load_result_free(&result);
    ds4_tokens_free(&effective);
    assert(ds4_kvstore_find_text_prefix(&k,"prefix-D",0,4,262144)<0);
    /* No reason class is expendable by definition. A frontier checkpoint scores
     * on when it was last read, exactly like an ordinary one. */
    kv_cache_refresh(&k);
    for(int i=0;i<k.len;i++){
        k.entry[i].hits=UINT32_MAX;
        k.entry[i].last_used=(uint64_t)time(NULL);
        double x=ds4_kvstore_entry_eviction_score(&k.entry[i],NULL,(uint64_t)time(NULL),NULL);
        assert(x>0);
    }
    /* The frontier is not first out any more: one read now scores above an
     * ordinary anchor read a day ago. */
    ds4_kvstore_entry tail={.reason=DS4_KVSTORE_REASON_NEAR_TAIL,.tokens=512,.hits=0,
        .file_size=1024,.last_used=(uint64_t)time(NULL)};
    ds4_kvstore_entry old_anchor={.reason=DS4_KVSTORE_REASON_COLD,.tokens=512,.hits=0,
        .file_size=1024,.created_at=(uint64_t)time(NULL)-86400};
    assert(ds4_kvstore_entry_eviction_score(&old_anchor,NULL,(uint64_t)time(NULL),NULL)
        <ds4_kvstore_entry_eviction_score(&tail,NULL,(uint64_t)time(NULL),NULL));
    k.budget_bytes=1024;
    stages=stage_calls;
    assert(!store(&k,&e,&s,"too-large","near-tail"));
    assert(!access(ordinary,F_OK));
    assert(stage_calls==stages);
    k.budget_bytes=1024*1024;
    /* Reject known oversized/invalid payloads before readback, on the session's own
     * byte estimate. Test metadata sizes only; never allocate what they represent.
     * A full store is no longer a refusal (C10 runs the exit order instead), so what
     * is refused here is refused on size alone. */
    override_payload_size=true;
    uint64_t sizes[]={
        0, UINT64_MAX, 1024*1024
    };
    for(size_t i=0;i<sizeof(sizes)/sizeof(sizes[0]);i++){
        reported_payload_bytes=sizes[i];
        stages=stage_calls;
        assert(!store(&k,&e,&s,"preflight-oversized","near-tail"));
        assert(stage_calls==stages&&!access(ordinary,F_OK));
    }
    override_payload_size=false;
    /* Large-size metadata boundary, no payload allocation or inference. With the
     * pool gone this is the one admission arithmetic left: a checkpoint whose own
     * estimated file, with its safety slack, does not fit the operator's budget is
     * refused, and one that fits is admitted. The budget here is 250 GiB, so the
     * boundary is the whole budget -- not the retired 16 GiB pool share. */
    k.budget_bytes=256000ull*1024*1024;
    const uint64_t gib=1024ull*1024ull*1024ull;
    uint64_t fits_file=0,fits_required=0;
    assert(ds4_kvstore_file_size_fits(&k,64ull,200ull*gib,64ull,&fits_file,&fits_required));
    assert(fits_required<=k.budget_bytes);
    assert(!ds4_kvstore_file_size_fits(&k,64ull,250ull*gib,64ull,&fits_file,&fits_required));
    /* An addition that would overflow is refused, never wrapped into the budget. */
    assert(!ds4_kvstore_file_size_fits(&k,UINT64_MAX,gib,UINT64_MAX,&fits_file,&fits_required));
    k.budget_bytes=1024*1024;
    /* Same-key ordinary periodic store promotes policy without changing payload. */
    char *c=key_path(&k,"prefix-C");
    size_t cb1,cb2;
    unsigned char *oldc=file_bytes(c,&cb1);
    fail_update_path=c;
    assert(!store(&k,&e,&s,"prefix-C","continued"));
    fail_update_path=NULL;
    unsigned char *failedc=file_bytes(c,&cb2);
    assert(cb1==cb2&&!memcmp(oldc,failedc,cb1));
    free(failedc);
    assert(store(&k,&e,&s,"prefix-C","continued"));
    unsigned char *newc=file_bytes(c,&cb2);
    assert(cb1==cb2&&oldc[5]==DS4_KVSTORE_REASON_NEAR_TAIL&&newc[5]==DS4_KVSTORE_REASON_CONTINUED);
    oldc[5]=newc[5];
    assert(!memcmp(oldc,newc,cb1));
    free(oldc);
    free(newc);
    free(c);
    limits(&k);
    /* Reopen retains reason/priority; old reason header values still parse. */
    ds4_kvstore_close(&k);
    assert(ds4_kvstore_open(&k,fixture_dir,1,false,opt,"kvstore-test",NULL,NULL));
    limits(&k);
    for(int reason=0;reason<=DS4_KVSTORE_REASON_AGENT_SESSION;reason++){
        FILE *f=tmpfile();
        assert(f);
        uint8_t h[DS4_KVSTORE_FIXED_HEADER],tb[4];
        ds4_kvstore_fill_header(h,0,4,(uint8_t)reason,0,512,0,262144,1,1,0);
        ds4_kvstore_le_put32(tb,0);
        assert(fwrite(h,1,sizeof(h),f)==sizeof(h)&&fwrite(tb,1,4,f)==4);
        rewind(f);
        ds4_kvstore_entry ent={
            0
        };
        uint32_t size;
        assert(ds4_kvstore_read_header(f,&ent,&size)&&ent.reason==reason);
        fclose(f);
    }
    /* Field shape of 2026-11-25, in miniature: the store is exactly full, where
     * the old rule refused the frontier outright. Under C10 there is no separate
     * frontier budget to be refused, so the store takes the file nothing has read,
     * read-longest-ago first, and the frontier lands. */
    for(int i=0;i<400;i++){
        kv_cache_refresh(&k);
        uint64_t filled=0;
        for(int j=0;j<k.len;j++)filled+=k.entry[j].file_size;
        if(k.len>0&&filled/8u>=4ull*(filled/(uint64_t)k.len))break;
        char filler[32];
        snprintf(filler,sizeof(filler),"filler-%d",i);
        assert(store(&k,&e,&s,filler,"cold"));
    }
    kv_cache_refresh(&k);
    uint64_t used=0;
    for(int i=0;i<k.len;i++)used+=k.entry[i].file_size;
    assert(k.len>0&&used/8u>=4ull*(used/(uint64_t)k.len));
    stamp_ages(ordinary,time(NULL)-86400,time(NULL)-86400);
    k.budget_bytes=used;                        /* not one byte free */
    assert(store(&k,&e,&s,"full-store","near-tail"));
    assert(access(ordinary,F_OK)!=0);           /* the never-read anchor left instead */
    char *fresh_tail=key_path(&k,"full-store");
    assert(!access(fresh_tail,F_OK));
    free(fresh_tail);
    k.budget_bytes=1024*1024;
    free(a);
    free(b);
    free(ordinary);
    ds4_tokens_free(&s.tokens);
    ds4_tokens_free(&loaded.tokens);
    kv_cache_refresh(&k);
    for(int i=0;i<k.len;i++)assert(!unlink(k.entry[i].path));
    ds4_kvstore_close(&k);
    assert(!rmdir(fixture_dir));
    /* ---- The vision tail: the consequence 0016 never asserted.
     * A vision checkpoint loaded by a request that appends an image must put
     * that image's placeholder rows into the rebuilt prompt. Tokenizing the
     * marker instead is the defect the owner hit on 2026-11-14 19:28:13: a
     * 32,768-token payload plus a tokenized tail came out 15,442 tokens short
     * of the 307,893-token prompt, the engine refused the sync ("image span
     * does not cover image placeholder tokens"), the client got a 500 and the
     * payload was discarded. Here the shortfall is a number, and it is red. */
    {
        char vdir[256];
        strcpy(vdir,"/tmp/ds4-kvstore-vision-XXXXXX");
        assert(mkdtemp(vdir));
        /* The mock session stages every payload into fixture_dir, which the
         * section above removed on cleanup. Recreate it for this section and
         * remove it again at the end. */
        assert(!mkdir(fixture_dir,0700));
        ds4_kvstore vk={0};
        assert(ds4_kvstore_open(&vk,vdir,1,false,opt,"kvstore-vision",NULL,NULL));
        ds4_session vs={0};
        for(int i=0;i<512;i++)ds4_tokens_push(&vs.tokens,i%26);
        memcpy(vs.state,state,sizeof(state));
        /* Normalized prompt text: each image marker masked to \036, byte
         * offsets preserved. The mock tokenizer yields one token per byte, so
         * every length below is exact and the assertion is arithmetic. */
        const char m4[5]={'\036','\036','\036','\036','\0'};
        char stored[64],full[64],bad[64];
        snprintf(stored,sizeof(stored),"prefix%s",m4);            /* 10 bytes */
        snprintf(full,sizeof(full),"prefix%sab%scd",m4,m4);   /* 18 bytes */
        assert(store(&vk,&e,&vs,stored,"near-tail"));
        char *vpath=key_path(&vk,stored);
        /* The request's real prompt tokens; image 1's block is v[4] then
         * v[5..12] = 9 tokens for 7 placeholder rows. */
        ds4_tokens src={0};
        for(int i=0;i<32;i++)ds4_tokens_push(&src,i+100);
        ds4_kvstore_vision_tail_image imgs[2]={0};
        for(int i=0;i<2;i++){
            imgs[i].marker_bytes=4;
            imgs[i].source=&src;
            imgs[i].block_start=5;
            imgs[i].block_rows=7;
        }
        imgs[0].marker_off=6;    /* inside the payload: left alone */
        imgs[1].marker_off=12;   /* in the suffix: spliced */
        ds4_kvstore_vision_tail tail={.images=imgs,.count=2};
        ds4_kvstore_trailer_hooks hk={0};
        hk.vision_tail=&tail;
        ds4_tokens eff={0};
        ds4_kvstore_load_result lr={0};
        ds4_session vs2={0};
        int got=ds4_kvstore_try_load_text(&vk,&e,&vs2,full,&eff,&lr,&hk,false);
        assert(got==512);
        /* 512 payload + "ab" + the 9-token block + "cd". */
        assert(eff.len==512+2+9+2);
        assert(imgs[0].in_tail==false);
        assert(imgs[1].in_tail==true);
        assert(imgs[1].new_start==(size_t)(512+2+1));   /* after the block's leading token */
        /* The rows are really in the prompt, at the position the request will
         * be told about: the token before the span, then the placeholder rows. */
        assert(eff.v[imgs[1].new_start-1]==src.v[4]);
        for(int i=0;i<=7;i++)assert(eff.v[imgs[1].new_start+i]==src.v[5+i]);
        /* The same load without the splice is exactly the defect: the marker
         * becomes four literal tokens and the prompt is short by the rows. */
        ds4_tokens plain={0};
        ds4_kvstore_load_result lr2={0};
        ds4_session vs3={0};
        assert(ds4_kvstore_try_load_text(&vk,&e,&vs3,full,&plain,&lr2,NULL,false)==512);
        assert(plain.len==512+8);
        assert(eff.len>plain.len);
        ds4_tokens_free(&eff);
        ds4_tokens_free(&plain);
        ds4_kvstore_load_result_free(&lr);
        ds4_kvstore_load_result_free(&lr2);
        /* A run that is not the mask is not an image: refuse the load, keep the
         * file -- it is still exactly right for the request that wrote it. */
        strcpy(bad,stored);
        strcat(bad,"abx");
        strcat(bad,"\036\036\036");
        strcat(bad,"cd");
        ds4_kvstore_vision_tail_image one[2]={0};
        memcpy(one,imgs,sizeof(one));
        ds4_kvstore_vision_tail badtail={.images=one,.count=2};
        ds4_kvstore_trailer_hooks bh={0};
        bh.vision_tail=&badtail;
        ds4_tokens eff3={0};
        ds4_kvstore_load_result lr3={0};
        ds4_session vs4={0};
        assert(ds4_kvstore_try_load_text(&vk,&e,&vs4,bad,&eff3,&lr3,&bh,false)==0);
        struct stat keep;
        assert(!stat(vpath,&keep));
        ds4_kvstore_load_result_free(&lr3);   /* G20: a refusal now names its file */
        /* A block that would read past the request's prompt is refused the same
         * way; the payload is never published with a truncated image. */
        ds4_kvstore_vision_tail_image far[2]={0};
        memcpy(far,imgs,sizeof(far));
        far[1].block_start=30;
        far[1].block_rows=7;
        ds4_kvstore_vision_tail fartail={.images=far,.count=2};
        ds4_kvstore_trailer_hooks fh={0};
        fh.vision_tail=&fartail;
        ds4_tokens eff4={0};
        ds4_kvstore_load_result lr4={0};
        ds4_session vs5={0};
        assert(ds4_kvstore_try_load_text(&vk,&e,&vs5,full,&eff4,&lr4,&fh,false)==0);
        assert(!stat(vpath,&keep));
        ds4_kvstore_load_result_free(&lr4);   /* G20: a refusal now names its file */
        free(vpath);
        ds4_tokens_free(&src);
        ds4_tokens_free(&vs.tokens);
        kv_cache_refresh(&vk);
        for(int i=0;i<vk.len;i++)assert(!unlink(vk.entry[i].path));
        ds4_kvstore_close(&vk);
        DIR *vd=opendir(vdir);
        assert(vd);
        struct dirent *vde;
        while((vde=readdir(vd))){
            if(!strcmp(vde->d_name,".")||!strcmp(vde->d_name,".."))continue;
            char *p=malloc(strlen(vdir)+strlen(vde->d_name)+2);
            sprintf(p,"%s/%s",vdir,vde->d_name);
            assert(!unlink(p));
            free(p);
        }
        closedir(vd);
        assert(!rmdir(vdir));
        assert(!rmdir(fixture_dir));
    }
/* ---- The startup sweep, in files.
     * A checkpoint whose envelope this build cannot read, or whose provenance
     * frame is not this server's, is deleted where it stands.  Two rulings in
     * one patch (owner, 2026-11-26): strict on the version -- newer as well as
     * older -- and strict on the frame, which carries the rope table, the model,
     * the routed quantization and the context.  The reason it is deletion and
     * not skipping is the budget: kv_cache_refresh keeps a file with a bad
     * header out of the index, so it spends real disk while counting as zero. */
    {
        char sdir[256];
        strcpy(sdir, "/tmp/ds4-kvstore-sweep-XXXXXX");
        assert(mkdtemp(sdir));
        const uint32_t mine = 0x0abcde;
        const uint64_t pad = 4096;
        char good[300], oldkind[300], stale[300], newer[300], other_frame[300], dead_abi[300], junk[300], alien[300];
        snprintf(good, sizeof(good), "%s/%040d.kv", sdir, 1);
        snprintf(oldkind, sizeof(oldkind), "%s/%040d.kv", sdir, 7);
        snprintf(stale, sizeof(stale), "%s/%040d.kv", sdir, 2);
        snprintf(newer, sizeof(newer), "%s/%040d.kv", sdir, 3);
        snprintf(other_frame, sizeof(other_frame), "%s/%040d.kv", sdir, 4);
        snprintf(dead_abi, sizeof(dead_abi), "%s/%040d.kv", sdir, 5);
        snprintf(junk, sizeof(junk), "%s/%040d.kv", sdir, 6);
        snprintf(alien, sizeof(alien), "%s/not-a-checkpoint.txt", sdir);
        write_envelope(good, KV_CACHE_VERSION, KV_CACHE_PAYLOAD_ABI, mine, pad,
                       DS4_KVSTORE_EXT_RESPONSES_VISIBLE);
        write_envelope(oldkind, KV_CACHE_VERSION, KV_CACHE_PAYLOAD_ABI, mine, pad, 0);
        write_envelope(stale, KV_CACHE_VERSION - 1, KV_CACHE_PAYLOAD_ABI, mine, pad, 0);
        write_envelope(newer, KV_CACHE_VERSION + 1, KV_CACHE_PAYLOAD_ABI, mine, pad, 0);
        write_envelope(other_frame, KV_CACHE_VERSION, KV_CACHE_PAYLOAD_ABI, mine ^ 0x000001, pad, 0);
        write_envelope(dead_abi, KV_CACHE_VERSION, (uint8_t)(KV_CACHE_PAYLOAD_ABI ^ 0xff), mine, pad, 0);
        FILE *jf = fopen(junk, "wb");
        assert(jf && fwrite("no header here", 1, 14, jf) == 14 && !fclose(jf));
        FILE *af = fopen(alien, "wb");
        assert(af && fwrite("mine", 1, 4, af) == 4 && !fclose(af));

        /* Report-only: every verdict is printed and nothing is unlinked.  This
         * is what --kv-cache-reject-different-quant=off means now. */
        sweep_log_reset();
        ds4_kvstore rk = {0};
        ds4_kvstore_options ropt = ds4_kvstore_default_options();
        ropt.frame_id = mine;
        assert(ds4_kvstore_open(&rk, sdir, 1024, false, ropt, "sweep-test", sweep_log, NULL));
        assert(!access(good, F_OK) && !access(stale, F_OK) && !access(newer, F_OK) &&
               !access(other_frame, F_OK) && !access(dead_abi, F_OK) && !access(junk, F_OK));
        assert(strstr(sweep_log_buf, "mode=report-only"));
        assert(strstr(sweep_log_buf, " removed=0"));
        /* A whole-payload file this build can load is kept: version 2 is written
         * again for a family with no compartment layout (DeepSeek V4.1 Flash,
         * measured 2026-12-15), so `good` survives -- matching version, ABI, frame
         * and key kind. What goes: the wrong version (stale, newer), the foreign
         * frame, the dead ABI, the retired key kind (oldkind, ext=0), and the
         * unreadable orphan. Six files leave, one stays. */
        assert(strstr(sweep_log_buf, "would_remove=6"));
        assert(strstr(sweep_log_buf, "kept=1"));
        assert(strstr(sweep_log_buf, "reason=version") &&
               strstr(sweep_log_buf, "reason=segment-orphan") &&
               strstr(sweep_log_buf, "reason=retired-key-kind"));
        assert(strstr(sweep_log_buf, "payload-abi=1 frame=1"));
        /* A file with our name and no envelope is judged as a segment: it goes
         * because no manifest claims it, and the summary still says why it was not
         * read as a checkpoint. */
        assert(strstr(sweep_log_buf, "unreadable=1"));
        assert(strstr(sweep_log_buf, "frame=0abcde"));
        ds4_kvstore_close(&rk);

        /* Enforce: the six that failed a rule leave, the whole-payload file this
         * build can load stays. The unparseable file is never named ours either. */
        sweep_log_reset();
        ds4_kvstore sk = {0};
        assert(ds4_kvstore_open(&sk, sdir, 1024, true, ropt, "sweep-test", sweep_log, NULL));
        assert(access(good, F_OK) == 0);          /* version 2, matching frame, ABI and key kind */
        assert(access(oldkind, F_OK) != 0);
        assert(access(stale, F_OK) != 0 && access(newer, F_OK) != 0);
        assert(access(other_frame, F_OK) != 0 && access(dead_abi, F_OK) != 0);
        assert(access(junk, F_OK) != 0);
        assert(!access(alien, F_OK));            /* not our name pattern, not ours to delete */
        assert(strstr(sweep_log_buf, "mode=enforce"));
        assert(strstr(sweep_log_buf, " removed=6"));
        assert(strstr(sweep_log_buf, "would_remove=0"));
        assert(strstr(sweep_log_buf, "kept=1"));
        /* The summary's byte total is exactly what left the disk: five envelopes
         * of header + text length + body, plus the 14-byte junk file. */
        char expect[64];
        snprintf(expect, sizeof(expect), "freed=%llu bytes",
                 (unsigned long long)(5ull * (DS4_KVSTORE_FIXED_HEADER + 4ull + pad) + 14ull));
        assert(strstr(sweep_log_buf, expect));
        ds4_kvstore_close(&sk);

        /* A second boot of the same frame, on a directory the sweep emptied,
         * removes nothing. The frame rule itself is proven on real manifests in
         * compartment_case, where a foreign frame deletes the manifest and the
         * segments it named go as orphans in the same pass. */
        sweep_log_reset();
        ds4_kvstore fk = {0};
        ds4_kvstore_options fopt = ds4_kvstore_default_options();
        fopt.frame_id = mine;
        assert(ds4_kvstore_open(&fk, sdir, 1024, true, fopt, "sweep-test", sweep_log, NULL));
        assert(strstr(sweep_log_buf, " removed=0") && strstr(sweep_log_buf, "would_remove=0"));
        ds4_kvstore_close(&fk);

        /* What the sweep writes is what the sweep keeps: a store opened by the
         * same frame stamps its own checkpoints with that frame, so a second
         * boot of the same profile deletes nothing. */
        ds4_kvstore kk = {0};
        ds4_kvstore_options kopt = ds4_kvstore_default_options();
        kopt.frame_id = mine;
        assert(ds4_kvstore_open(&kk, sdir, 1024, true, kopt, "sweep-test", sweep_log, NULL));
        /* The mock session stages every payload into fixture_dir, which the
         * earlier blocks already removed, so put it back for this one store. */
        assert(!mkdir(fixture_dir, 0700));
        ds4_engine ke = { .model_id = 0, .qwen = 1 };
        ds4_session ks = {0};
        for (int i = 0; i < 512; i++) ds4_tokens_push(&ks.tokens, i % 26);
        assert(store(&kk, &ke, &ks, "stamped", "near-tail"));
        char *spath = key_path(&kk, "stamped");
        FILE *sfp = fopen(spath, "rb");
        assert(sfp);
        uint8_t sh[DS4_KVSTORE_FIXED_HEADER];
        assert(fread(sh, 1, sizeof(sh), sfp) == sizeof(sh));
        fclose(sfp);
        assert(((uint32_t)sh[21] | ((uint32_t)sh[22] << 8) | ((uint32_t)sh[23] << 16)) == mine);
        assert(sh[3] == (uint8_t)KV_CACHE_VERSION);
        /* And that whole-payload file, written by this very process, survives the
         * next boot of the same frame: it is the format a family without a
         * compartment layout writes, and this build loads it (2026-12-15). */
        ds4_kvstore_close(&kk);
        sweep_log_reset();
        ds4_kvstore wk = {0};
        assert(ds4_kvstore_open(&wk, sdir, 1024, true, kopt, "sweep-test", sweep_log, NULL));
        assert(access(spath, F_OK) == 0);
        assert(strstr(sweep_log_buf, " removed=0") && strstr(sweep_log_buf, "kept=2"));
        ds4_kvstore_close(&wk);
        free(spath);
        ds4_tokens_free(&ks.tokens);
        assert(!rmdir(fixture_dir));
        assert(!unlink(alien));
        DIR *sd = opendir(sdir);
        assert(sd);
        struct dirent *sde;
        while ((sde = readdir(sd))) {
            if (!strcmp(sde->d_name, ".") || !strcmp(sde->d_name, "..")) continue;
            char *p = malloc(strlen(sdir) + strlen(sde->d_name) + 2);
            sprintf(p, "%s/%s", sdir, sde->d_name);
            assert(!unlink(p));
            free(p);
        }
        closedir(sd);
        assert(!rmdir(sdir));
    }
    /* C10: the operator's --kv-disk-space-mb is the only ceiling, and the exit
     * order is the store's own, chosen by --kv-cache-evict-order. Both orders run
     * against real files in their own directory, and the two must disagree. */
    assert(!mkdir(fixture_dir,0700));   /* the mock stager writes payloads here */
    evict_order_case(0,&e);
    evict_order_case(1,&e);
    fork_walk_case(&e);
    compartment_case(&e);
    coverage_refusal_case(&e);
    conv_id_case(&e);
    trailer_rewrite_case(&e);
    inventory_reason_case(&e);
    cleared_directory_case(&e);
    retire_rule_case(&e);
    rung_protection_case(&e);
    unreadable_candidate_names_itself_case(&e);
    lineage_case(&e);
    drift_text_case(&e);
    tree_case(&e);
    assert(!rmdir(fixture_dir));
    puts("KV checkpoint store fixture PASS (mock payload; no model oracle)");
    return 0;
}
