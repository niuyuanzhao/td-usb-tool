/* Crash-consistency harness for the file manager (td_fm.c) on the real td_store.c and ff.c (the idea of CardputerAdv's
 * components/cp_file/test/crash, rewritten for this module; nothing is linked from there). Host only: the card is an
 * in-memory image (base file + an overlay of written sectors); never a device.
 *
 *   crash_fm prep  BASE FMT                    populate a freshly made image (mkimg) with the scenarios' old files
 *   crash_fm run   BASE FMT SCENARIO DROPS SEED  record every sector write (and every CTRL_SYNC barrier) of one
 *                                              scenario, then for every in-order cut point (model a) and DROPS random
 *                                              subsets of the last <= 8 writes since the last barrier per cut
 *                                              (model b: a card that loses acknowledged writes, never across a
 *                                              flush), "reboot" in a fresh process (mount, job, td_fm_list of the
 *                                              scenario's directories = the roll-forward, the scenario's own resume,
 *                                              settle), write the resulting image and judge it with fatcheck.py:
 *     - the target is its old or its new version byte for byte, never neither (both names of a move: exactly one);
 *     - no cross-linked cluster, no cluster used but free, no broken chain, entry set or ".." after the cleanup;
 *     - lost clusters, differing FATs, orphan LFN/secondary entries only while the volume is marked dirty: the dirty
 *       mark is set whenever the metadata may be inconsistent;
 *     - the final state (no cut) is consistent and clean.
 * Model a must pass completely; model b's content results are reported (a lying card can lose data), its dirty-mark
 * invariant is enforced. Prints one JSON summary line; exit status 1 on any model-a failure. */
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "cJSON.h"
#include "mbedtls/sha256.h"
#include "td_fm.h"
#include "td_sd.h"
#include "td_store.h"

/* td_store.c is compiled into this file so its CTRL_SYNC can be seen: FatFs calls td_ro_disk_ioctl (ffconf.h), which
 * this harness defines; td_store.c's own definition is renamed to store_disk_ioctl and called from it. */
#define td_ro_disk_ioctl store_disk_ioctl
#include "../td_store.c"
#undef td_ro_disk_ioctl

/* ---- The card: base image in memory plus an overlay of written sectors ---- */

struct td_sd { int unused; };
static struct td_sd s_hcard;
static uint8_t *s_base;
static uint64_t s_sectors;
typedef struct { uint64_t lba; uint32_t idx; } ov_slot_t;
static ov_slot_t *s_ov;          /* open addressing, lba + 1 as the key (0: empty) */
static uint32_t s_ov_cap, s_ov_used;
static uint8_t *s_pool;          /* overlay sector data */
static uint32_t s_pool_cap;
/* The write log of a recorded run: a sector write (lba, data) or a barrier (CTRL_SYNC). */
typedef struct { uint64_t lba; bool barrier; uint32_t data; } logrec_t;
static logrec_t *s_log;
static uint32_t s_log_n, s_log_cap;
static uint8_t *s_logdata;
static uint32_t s_logdata_n, s_logdata_cap;
static bool s_recording;

static uint8_t *ov_find(uint64_t lba, bool create)
{
    uint32_t h = (uint32_t)(lba * 2654435761U) & (s_ov_cap - 1);
    while (s_ov[h].lba) {
        if (s_ov[h].lba == lba + 1) { return s_pool + (size_t)s_ov[h].idx * 512; }
        h = (h + 1) & (s_ov_cap - 1);
    }
    if (!create) { return NULL; }
    assert(s_ov_used < s_ov_cap / 2 && s_ov_used < s_pool_cap);
    s_ov[h].lba = lba + 1;
    s_ov[h].idx = s_ov_used++;
    uint8_t *p = s_pool + (size_t)s_ov[h].idx * 512;
    memcpy(p, s_base + lba * 512, 512);
    return p;
}

static void ov_reset(void)
{
    memset(s_ov, 0, sizeof(*s_ov) * s_ov_cap);
    s_ov_used = 0;
}

const char *esp_err_to_name(esp_err_t e) { (void)e; return "host error"; }
esp_err_t td_sd_open(td_sd_t **out, char *detail, size_t n)
{
    if (n) { detail[0] = 0; }
    *out = &s_hcard;
    return ESP_OK;
}
uint64_t td_sd_sector_count(const td_sd_t *sd) { (void)sd; return s_sectors; }
esp_err_t td_sd_close(td_sd_t *sd) { (void)sd; return ESP_OK; }
esp_err_t td_sd_cardread(td_sd_t *sd, uint64_t lba, void *buf, size_t n)
{
    (void)sd;
    assert(lba + n <= s_sectors);
    for (size_t i = 0; i < n; i++) {
        const uint8_t *p = ov_find(lba + i, false);
        memcpy((uint8_t *)buf + i * 512, p ? p : s_base + (lba + i) * 512, 512);
    }
    return ESP_OK;
}
static void log_push(uint64_t lba, bool barrier, const uint8_t *data)
{
    if (s_log_n == s_log_cap) {
        s_log_cap = s_log_cap ? s_log_cap * 2 : 4096;
        s_log = realloc(s_log, sizeof(*s_log) * s_log_cap);
    }
    s_log[s_log_n].lba = lba;
    s_log[s_log_n].barrier = barrier;
    s_log[s_log_n].data = s_logdata_n;
    if (data) {
        if (s_logdata_n + 512 > s_logdata_cap) {
            s_logdata_cap = s_logdata_cap ? s_logdata_cap * 2 : 1 << 20;
            s_logdata = realloc(s_logdata, s_logdata_cap);
        }
        memcpy(s_logdata + s_logdata_n, data, 512);
        s_logdata_n += 512;
    }
    s_log_n++;
}
esp_err_t td_sd_cardwrite(td_sd_t *sd, uint64_t lba, const void *buf, size_t n)
{
    (void)sd;
    assert(lba + n <= s_sectors);
    for (size_t i = 0; i < n; i++) {
        memcpy(ov_find(lba + i, true), (const uint8_t *)buf + i * 512, 512);
        if (s_recording) { log_push(lba + i, false, (const uint8_t *)buf + i * 512); }
    }
    return ESP_OK;
}
DRESULT td_ro_disk_ioctl(BYTE drive, BYTE cmd, void *arg)
{
    if (cmd == CTRL_SYNC && s_recording) { log_push(0, true, NULL); }
    return store_disk_ioctl(drive, cmd, arg);
}

static int64_t s_now;
static int64_t fake_now(void) { return s_now += 1000; }

/* ---- Data and scenarios ---- */

static uint8_t *pat(size_t n, unsigned seed)
{
    uint8_t *p = malloc(n ? n : 1);
    for (size_t i = 0; i < n; i++) { p[i] = (uint8_t)((i * 131U + seed * 17U + (i >> 8) * 7U) & 0xffU); }
    return p;
}
static void hex_sha(const uint8_t *d, size_t n, char out[65])
{
    uint8_t h[32];
    assert(mbedtls_sha256(d, n, h, 0) == 0);
    for (int i = 0; i < 32; i++) { snprintf(out + 2 * i, 3, "%02x", h[i]); }
}

static td_fm_why_t s_w;
static void job(void)
{
    if (td_fm_job_begin(&s_w) != ESP_OK) {
        fprintf(stderr, "job %s\n", td_fm_why_key(s_w));
        exit(4);
    }
}
static void unjob(void) { td_fm_job_end(); }
#define MUST(call) do { if ((call) != ESP_OK) { fprintf(stderr, "%s:%d %s: %s\n", __FILE__, __LINE__, #call, \
                                                      td_fm_why_key(s_w)); exit(4); } } while (0)

static td_fm_why_t upload(const char *path, size_t n, unsigned seed, bool replace)
{
    uint8_t *data = pat(n, seed), d[32];
    char id8[9];
    uint32_t h;
    uint64_t have, hashed, size;
    bool verified, done = false;
    assert(mbedtls_sha256(data, n, d, 0) == 0);
    snprintf(id8, sizeof(id8), "%02x%02x%02x%02x", d[0], d[1], d[2], d[3]);
    td_fm_why_t r = TD_FM_WHY_NONE;
    if (td_fm_up_begin(path, n, id8, replace, NULL, &h, &have, &verified, &s_w) != ESP_OK) { r = s_w; goto out; }
    while (have < n) {
        if (td_fm_up_put(h, have, data + have, n - have < 114 ? n - have : 114, &have, &s_w) != ESP_OK) {
            r = s_w;
            goto out;
        }
    }
    while (!done) {
        if (td_fm_up_commit(h, d, 0, 1000000, NULL, &hashed, &size, &done, &s_w) != ESP_OK) { r = s_w; goto out; }
    }
out:
    free(data);
    return r;
}

typedef struct {
    const char *name;
    void (*act)(void);
    void (*resume)(void);
    const char *a, *b;        /* the paths judged */
    size_t old_n, new_n;      /* sizes (0 with old_seed 0: absent) */
    unsigned old_seed, new_seed;
    char kind;                /* 'f': a is old or new; 'm': exactly one of a, b holds new (a move); 'd': a dir or not;
                               * 'D': a moved directory: exactly one of a, b exists, holding f.bin = new */
} scenario_t;

static void act_new(void) { job(); MUST(upload("crash/new.bin", 10000, 1, false)); unjob(); }
static void act_same(void) { job(); MUST(upload("crash/same.bin", 8192, 2, true)); unjob(); }
static void act_larger(void) { job(); MUST(upload("crash/larger.bin", 20000, 3, true)); unjob(); }
static void act_smaller(void) { job(); MUST(upload("crash/smaller.bin", 3000, 4, true)); unjob(); }
static void act_rmf(void) { unsigned h; job(); MUST(td_fm_remove("crash/rmf.bin", NULL, &s_w, &h)); unjob(); }
static void act_rmd(void) { unsigned h; job(); MUST(td_fm_remove("crash/rmd", NULL, &s_w, &h)); unjob(); }
static void act_mkdir(void) { job(); MUST(td_fm_mkdir("crash/newd", NULL, &s_w)); unjob(); }
static void act_mv(void) { job(); MUST(td_fm_rename("crash/mv1.bin", "crash/mv1b.bin", NULL, &s_w)); unjob(); }
static void act_mvdir(void) { job(); MUST(td_fm_rename("crash/sub1/mvd", "crash/sub2/mvd", NULL, &s_w)); unjob(); }
static void act_case(void) { job(); MUST(td_fm_rename("crash/case.txt", "crash/CASE.TXT", NULL, &s_w)); unjob(); }
static void act_resume(void) { job(); MUST(upload("crash/res.bin", 30000, 7, false)); unjob(); }
/* After a reset the client starts the same upload again: it resumes from the durable size, or finds it placed. */
static void resume_upload(void)
{
    td_fm_why_t r = upload("crash/res.bin", 30000, 7, false);
    if (r != TD_FM_WHY_NONE && r != TD_FM_WHY_EXISTS) { fprintf(stderr, "resume: %s\n", td_fm_why_key(r)); exit(4); }
}

static const scenario_t s_scen[] = {
    {"new", act_new, NULL, "/tdongle/crash/new.bin", NULL, 0, 10000, 0, 1, 'f'},
    {"replace-same", act_same, NULL, "/tdongle/crash/same.bin", NULL, 8192, 8192, 12, 2, 'f'},
    {"replace-larger", act_larger, NULL, "/tdongle/crash/larger.bin", NULL, 3000, 20000, 13, 3, 'f'},
    {"replace-smaller", act_smaller, NULL, "/tdongle/crash/smaller.bin", NULL, 20000, 3000, 14, 4, 'f'},
    {"rm-file", act_rmf, NULL, "/tdongle/crash/rmf.bin", NULL, 5000, 0, 15, 0, 'f'},
    {"rm-dir", act_rmd, NULL, "/tdongle/crash/rmd", NULL, 1, 0, 0, 0, 'd'},
    {"mkdir", act_mkdir, NULL, "/tdongle/crash/newd", NULL, 0, 1, 0, 0, 'd'},
    {"mv-within", act_mv, NULL, "/tdongle/crash/mv1.bin", "/tdongle/crash/mv1b.bin", 6000, 6000, 16, 16, 'm'},
    {"mv-dir-across", act_mvdir, NULL, "/tdongle/crash/sub1/mvd", "/tdongle/crash/sub2/mvd", 2500, 2500, 17, 17, 'D'},
    {"mv-case-only", act_case, NULL, "/tdongle/crash/case.txt", "/tdongle/crash/CASE.TXT", 700, 700, 18, 18, 'm'},
    {"resume-after-cut", act_resume, resume_upload, "/tdongle/crash/res.bin", NULL, 30000, 30000, 7, 7, 'f'},
};

/* The old files every scenario starts from. */
static void prep(void)
{
    job();
    assert(f_mkdir("0:/tdongle") == FR_OK);
    MUST(td_fm_mkdir("crash", NULL, &s_w));
    MUST(td_fm_mkdir("crash/sub1", NULL, &s_w));
    MUST(td_fm_mkdir("crash/sub2", NULL, &s_w));
    MUST(td_fm_mkdir("crash/sub1/mvd", NULL, &s_w));
    MUST(td_fm_mkdir("crash/rmd", NULL, &s_w));
    MUST(upload("crash/same.bin", 8192, 12, false));
    MUST(upload("crash/larger.bin", 3000, 13, false));
    MUST(upload("crash/smaller.bin", 20000, 14, false));
    MUST(upload("crash/rmf.bin", 5000, 15, false));
    MUST(upload("crash/mv1.bin", 6000, 16, false));
    MUST(upload("crash/sub1/mvd/f.bin", 2500, 17, false));
    MUST(upload("crash/case.txt", 700, 18, false));
    for (unsigned i = 0; i < 12; i++) {  /* neighbours, so entries cross sector boundaries */
        char p[64];
        snprintf(p, sizeof(p), "crash/neighbour file with a long name %02u.txt", i);
        MUST(upload(p, 100 + i, 40 + i, false));
    }
    unjob();
    assert(td_fm_settle() == ESP_OK);
}

/* ---- Images, the reboot, the judge ---- */

static void load_base(const char *path)
{
    FILE *f = fopen(path, "rb");
    assert(f && fseeko(f, 0, SEEK_END) == 0);
    s_sectors = (uint64_t)ftello(f) / 512;
    s_base = malloc(s_sectors * 512);
    assert(s_base && fseeko(f, 0, SEEK_SET) == 0 && fread(s_base, 512, s_sectors, f) == s_sectors && fclose(f) == 0);
    s_ov_cap = 1U << 20;
    s_pool_cap = 1U << 18;  /* 128 MiB of overlay at most: far more than a scenario writes */
    s_ov = calloc(s_ov_cap, sizeof(*s_ov));
    s_pool = malloc((size_t)s_pool_cap * 512);
    assert(s_ov && s_pool);
}

static void mount_card(void) { td_store_borrow_card(&s_hcard); }

/* The reboot, in a fresh process (all RAM state of td_store/td_fm/FatFs is the power-on state): the state's writes
 * applied, then what the dongle does: a job (journal recovery), td_fm_list of the scenario's directories (the
 * roll-forward), the scenario's resume, settle. The overlay (state + reboot writes) goes to fd as (lba, sector). */
static int reboot_state(const scenario_t *sc, const uint32_t *apply, uint32_t napply, int fd)
{
    ov_reset();
    for (uint32_t i = 0; i < napply; i++) {
        memcpy(ov_find(s_log[apply[i]].lba, true), s_logdata + s_log[apply[i]].data, 512);
    }
    s_recording = false;
    mount_card();
    td_fm_page_t pg;
    int rc = 0;
    if (td_fm_job_begin(&s_w) != ESP_OK) {
        rc = 3;
    } else {
        static const char *const dirs[] = {"crash", "crash/sub1", "crash/sub2"};
        for (unsigned i = 0; i < 3 && !rc; i++) {
            char after[TD_FM_NAME_MAX] = "";
            do {
                if (td_fm_list(dirs[i], after, true, NULL, &pg, &s_w) != ESP_OK) { rc = 3; break; }
                if (pg.count) { memcpy(after, pg.e[pg.count - 1].name, sizeof(after)); }
            } while (pg.more);
        }
        if (!rc && sc->resume) { sc->resume(); }
        td_fm_job_end();
        if (!rc && td_fm_settle() != ESP_OK) { rc = 3; }
    }
    for (uint32_t i = 0; i < s_ov_cap; i++) {
        if (!s_ov[i].lba) { continue; }
        uint64_t lba = s_ov[i].lba - 1;
        assert(write(fd, &lba, sizeof(lba)) == sizeof(lba));
        assert(write(fd, s_pool + (size_t)s_ov[i].idx * 512, 512) == 512);
    }
    return rc;
}

static FILE *s_ck_in, *s_ck_out;
static void checker_start(const char *fatcheck)
{
    int to[2], from[2];
    assert(pipe(to) == 0 && pipe(from) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        dup2(to[0], 0);
        dup2(from[1], 1);
        close(to[1]);
        close(from[0]);
        execlp("python3", "python3", "-I", fatcheck, "--serve", "--hash", (char *)NULL);
        _exit(127);
    }
    close(to[0]);
    close(from[1]);
    s_ck_in = fdopen(to[1], "w");
    s_ck_out = fdopen(from[0], "r");
}
static cJSON *check_image(const char *img)
{
    static char line[1 << 20];
    fprintf(s_ck_in, "%s\n", img);
    fflush(s_ck_in);
    assert(fgets(line, sizeof(line), s_ck_out));
    return cJSON_Parse(line);
}

static const char *const s_severe[] = {"crosslink", "used-free", "bad-chain", "set-checksum", "set-broken",
                                       "name-hash", "upcase", "boot-checksum", "backup-boot", "bpb", "dot-entry",
                                       "fsinfo"};
static const char *const s_benign[] = {"lost", "fat-mismatch", "chain-size", "orphan-lfn", "orphan-secondary"};
#define NSEV (sizeof(s_severe) / sizeof(s_severe[0]))
#define NBEN (sizeof(s_benign) / sizeof(s_benign[0]))

typedef struct {
    unsigned states, reboot_fail, content, severe, undirty, final_bad;
    unsigned sev[NSEV], ben[NBEN], dirty_states;
} stats_t;

static const char *file_sha(cJSON *files, const char *path, char *type)
{
    cJSON *e = cJSON_GetObjectItemCaseSensitive(files, path);
    *type = 0;
    if (!e) { return NULL; }
    cJSON *t = cJSON_GetObjectItemCaseSensitive(e, "type"), *h = cJSON_GetObjectItemCaseSensitive(e, "sha256");
    *type = cJSON_IsString(t) ? t->valuestring[0] : '?';
    return cJSON_IsString(h) ? h->valuestring : "";
}

/* The content rule of the scenario on the checker's file list. */
static bool content_ok(const scenario_t *sc, cJSON *files, const char *old_h, const char *new_h)
{
    char ta, tb;
    const char *ha = file_sha(files, sc->a, &ta);
    switch (sc->kind) {
    case 'f':
        if (!ha) { return (sc->old_seed == 0 && !sc->old_n) || (sc->new_seed == 0 && !sc->new_n); }
        return ta == 'f' && ((old_h[0] && !strcmp(ha, old_h)) || (new_h[0] && !strcmp(ha, new_h)));
    case 'd':
        return !ha || ta == 'd';
    case 'm': {
        /* a case-only rename: the checker lists the on-disk name; exactly one of the two spellings */
        const char *hb = file_sha(files, sc->b, &tb);
        if (!strcasecmp(sc->a, sc->b) && ha && hb) { return false; }
        return (!!ha + !!hb) == 1 && !strcmp(ha ? ha : hb, new_h);
    }
    case 'D': {
        char pa[160], pb[160];
        snprintf(pa, sizeof(pa), "%s/f.bin", sc->a);
        snprintf(pb, sizeof(pb), "%s/f.bin", sc->b);
        const char *hb = file_sha(files, sc->b, &tb);
        char tfa, tfb;
        const char *fa = file_sha(files, pa, &tfa), *fb = file_sha(files, pb, &tfb);
        if ((!!ha + !!hb) != 1 || (ha && ta != 'd') || (hb && tb != 'd')) { return false; }
        const char *f = ha ? fa : fb;
        return f && !strcmp(f, new_h);
    }
    }
    return false;
}

/* One state judged; returns false on a model-a failure class. */
static void judge(const scenario_t *sc, cJSON *r, int rc, bool final, const char *old_h, const char *new_h,
                  stats_t *st, char *why, size_t n)
{
    why[0] = 0;
    st->states++;
    if (!r || cJSON_GetObjectItemCaseSensitive(r, "error")) {
        st->severe++;
        snprintf(why, n, "checker error");
        return;
    }
    if (rc) { st->reboot_fail++; snprintf(why, n, "reboot failed (%d)", rc); }
    cJSON *counts = cJSON_GetObjectItemCaseSensitive(r, "counts");
    bool dirty = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "dirty"));
    st->dirty_states += dirty;
    bool sev = false, ben = false;
    for (unsigned i = 0; i < NSEV; i++) {
        cJSON *c = cJSON_GetObjectItemCaseSensitive(counts, s_severe[i]);
        if (c && c->valueint) {
            st->sev[i]++;
            sev = true;
            snprintf(why + strlen(why), n - strlen(why), " %s", s_severe[i]);
        }
    }
    for (unsigned i = 0; i < NBEN; i++) {
        cJSON *c = cJSON_GetObjectItemCaseSensitive(counts, s_benign[i]);
        if (c && c->valueint) { st->ben[i]++; ben = true; }
    }
    if (sev) { st->severe++; }
    if (ben && !dirty) { st->undirty++; snprintf(why + strlen(why), n - strlen(why), " inconsistent-but-clean"); }
    if (!content_ok(sc, cJSON_GetObjectItemCaseSensitive(r, "files"), old_h, new_h)) {
        st->content++;
        snprintf(why + strlen(why), n - strlen(why), " content");
    }
    if (final && (dirty || sev || ben)) { st->final_bad++; snprintf(why + strlen(why), n - strlen(why), " final"); }
}

static uint64_t s_rng = 0x9e3779b97f4a7c15ULL;
static uint32_t rnd(void) { s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17; return (uint32_t)s_rng; }

static void apply_delta(int wfd, const uint8_t *delta, size_t n, bool restore)
{
    for (size_t at = 0; at + 8 + 512 <= n; at += 8 + 512) {
        uint64_t lba;
        memcpy(&lba, delta + at, 8);
        const uint8_t *src = restore ? s_base + lba * 512 : delta + at + 8;
        assert(pwrite(wfd, src, 512, (off_t)(lba * 512)) == 512);
    }
}

/* One state: reboot in a child, the result into the work image, judged, the work image restored. */
static void one_state(const scenario_t *sc, const uint32_t *apply, uint32_t napply, const char *work, int wfd,
                      bool final, const char *old_h, const char *new_h, stats_t *st, const char *label,
                      unsigned *printed, const char *keep_as)
{
    int p[2];
    assert(pipe(p) == 0);
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(p[0]);
        int rc = reboot_state(sc, apply, napply, p[1]);
        close(p[1]);
        _exit(rc);
    }
    close(p[1]);
    size_t cap = 1 << 20, n = 0;
    uint8_t *delta = malloc(cap);
    for (;;) {
        if (n == cap) { delta = realloc(delta, cap *= 2); }
        ssize_t got = read(p[0], delta + n, cap - n);
        if (got <= 0) { break; }
        n += (size_t)got;
    }
    close(p[0]);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    apply_delta(wfd, delta, n, false);
    cJSON *r = check_image(work);
    char why[256];
    judge(sc, r, rc, final, old_h, new_h, st, why, sizeof(why));
    if (keep_as) {  /* a copy for the fsck cross-check of run_crash.sh */
        char cmd[1024];
        snprintf(cmd, sizeof(cmd), "cp '%s' '%s'", work, keep_as);
        assert(system(cmd) == 0);
    }
    if (why[0] && (*printed)++ < 6) { printf("  %s %s: %s\n", sc->name, label, why); }
    cJSON_Delete(r);
    apply_delta(wfd, delta, n, true);
    free(delta);
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "prep")) {
        load_base(argv[2]);
        td_fm_set_now_fn(fake_now);
        mount_card();
        prep();
        td_store_borrow_card(NULL);
        FILE *f = fopen(argv[2], "r+b");
        assert(f);
        for (uint32_t i = 0; i < s_ov_cap; i++) {
            if (!s_ov[i].lba) { continue; }
            assert(fseeko(f, (off_t)((s_ov[i].lba - 1) * 512), SEEK_SET) == 0);
            assert(fwrite(s_pool + (size_t)s_ov[i].idx * 512, 512, 1, f) == 1);
        }
        assert(fclose(f) == 0);
        return 0;
    }
    if (argc != 8 || strcmp(argv[1], "run")) {
        fprintf(stderr, "usage: crash_fm prep BASE FMT | crash_fm run BASE FMT SCENARIO DROPS SEED FATCHECK\n");
        return 2;
    }
    const char *base = argv[2], *fmt = argv[3];
    const scenario_t *sc = NULL;
    for (unsigned i = 0; i < sizeof(s_scen) / sizeof(s_scen[0]); i++) {
        if (!strcmp(s_scen[i].name, argv[4])) { sc = &s_scen[i]; }
    }
    assert(sc);
    unsigned drops = (unsigned)atoi(argv[5]);
    s_rng ^= strtoull(argv[6], NULL, 10) * 0x2545F4914F6CDD1DULL;
    load_base(base);
    td_fm_set_now_fn(fake_now);
    /* Record the scenario in a child (the parent keeps the power-on state every reboot child starts from) */
    char logpath[1024], work[1024];
    snprintf(logpath, sizeof(logpath), "%s.%s.log", base, sc->name);
    snprintf(work, sizeof(work), "%s.%s.work", base, sc->name);
    pid_t pid = fork();
    if (pid == 0) {
        s_recording = true;
        mount_card();
        sc->act();
        if (td_fm_settle() != ESP_OK) { _exit(5); }
        s_recording = false;
        FILE *f = fopen(logpath, "wb");
        for (uint32_t i = 0; i < s_log_n; i++) {
            uint8_t b = s_log[i].barrier;
            fwrite(&b, 1, 1, f);
            fwrite(&s_log[i].lba, 8, 1, f);
            if (!b) { fwrite(s_logdata + s_log[i].data, 512, 1, f); }
        }
        _exit(fclose(f) == 0 ? 0 : 6);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    FILE *f = fopen(logpath, "rb");
    assert(f);
    for (;;) {
        uint8_t b;
        uint64_t lba;
        uint8_t data[512];
        if (fread(&b, 1, 1, f) != 1) { break; }
        assert(fread(&lba, 8, 1, f) == 1);
        if (!b) { assert(fread(data, 512, 1, f) == 1); }
        log_push(lba, b, b ? NULL : data);
    }
    fclose(f);
    unlink(logpath);
    int wfd = open(work, O_RDWR | O_CREAT | O_TRUNC, 0600);
    assert(wfd >= 0 && pwrite(wfd, s_base, s_sectors * 512, 0) == (ssize_t)(s_sectors * 512));
    checker_start(argv[7]);
    char old_h[65] = "", new_h[65] = "";
    if (sc->old_seed) { uint8_t *d = pat(sc->old_n, sc->old_seed); hex_sha(d, sc->old_n, old_h); free(d); }
    if (sc->new_seed) { uint8_t *d = pat(sc->new_n, sc->new_seed); hex_sha(d, sc->new_n, new_h); free(d); }
    /* the write indices, the barrier before each */
    uint32_t nw = 0, *wi = malloc(sizeof(uint32_t) * (s_log_n + 1)), *bar = malloc(sizeof(uint32_t) * (s_log_n + 1));
    uint32_t last_bar = 0;
    for (uint32_t i = 0; i < s_log_n; i++) {
        if (s_log[i].barrier) { last_bar = nw; continue; }
        bar[nw] = last_bar;  /* writes [bar[k], k] form the epoch write k belongs to */
        wi[nw++] = i;
    }
    stats_t a = {0}, b = {0};
    unsigned pa = 0, pb = 0;
    uint32_t *apply = malloc(sizeof(uint32_t) * (nw + 1));
    char keep_final[1100], keep_dirty[1100];
    snprintf(keep_final, sizeof(keep_final), "%s.final.img", work);
    snprintf(keep_dirty, sizeof(keep_dirty), "%s.cut.img", work);
    bool kept_cut = false;
    for (uint32_t k = 0; k <= nw; k++) {  /* model a: the first k writes, in order */
        char label[64];
        snprintf(label, sizeof(label), "model a cut %u/%u", k, nw);
        unsigned before = a.states;
        stats_t probe = a;
        const char *keep = getenv("CRASH_KEEP_CUT");  /* debugging: keep the state after cut k */
        char keep_k[1100];
        snprintf(keep_k, sizeof(keep_k), "%s.cut%u.img", work, k);
        one_state(sc, wi, k, work, wfd, k == nw, old_h, new_h, &a, label, &pa,
                  keep && (uint32_t)atoi(keep) == k ? keep_k :
                  k == nw ? keep_final : (!kept_cut && k == nw / 2 ? keep_dirty : NULL));
        kept_cut = kept_cut || k == nw / 2;
        (void)before; (void)probe;
        for (unsigned d = 0; d < drops && k > 0; d++) {  /* model b: drop a subset of the last epoch's writes */
            uint32_t lo = bar[k - 1], span = k - lo;
            if (span > 8) { lo = k - 8; span = 8; }
            uint32_t mask = 0;
            while (!mask) { mask = rnd() & ((1U << span) - 1U); }
            uint32_t m = 0;
            for (uint32_t j = 0; j < k; j++) {
                if (j >= lo && (mask >> (j - lo) & 1U)) { continue; }
                apply[m++] = wi[j];
            }
            snprintf(label, sizeof(label), "model b cut %u drop %x", k, mask);
            one_state(sc, apply, m, work, wfd, false, old_h, new_h, &b, label, &pb, NULL);
        }
    }
    close(wfd);
    unlink(work);
    printf("JSON {\"fs\":\"%s\",\"scenario\":\"%s\",\"writes\":%u,"
           "\"a\":{\"states\":%u,\"reboot_fail\":%u,\"content\":%u,\"severe\":%u,\"inconsistent_clean\":%u,"
           "\"final_bad\":%u,\"dirty_states\":%u,\"lost\":%u,\"fat_mismatch\":%u,\"orphans\":%u},"
           "\"b\":{\"states\":%u,\"reboot_fail\":%u,\"content\":%u,\"severe\":%u,\"inconsistent_clean\":%u}}\n",
           fmt, sc->name, nw, a.states, a.reboot_fail, a.content, a.severe, a.undirty, a.final_bad, a.dirty_states,
           a.ben[0], a.ben[1], a.ben[3] + a.ben[4], b.states, b.reboot_fail, b.content, b.severe, b.undirty);
    return (a.reboot_fail || a.content || a.severe || a.undirty || a.final_bad) ? 1 : 0;
}
