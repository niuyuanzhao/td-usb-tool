/* Host test of the file manager (td_fm.c) and the td: FatFs patches on one generated image file (run_fm.sh makes
 * FAT12/FAT16/FAT32/exFAT images, superfloppy/MBR/GPT, with tests/mkimg.c). The real td_store.c, td_fm.c and ff.c
 * with the project's own ffconf.h; the card is a regular file. Never a device.
 *
 *   test_fm IMAGE fat12|fat16|fat32|exfat */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mbedtls/sha256.h"
#include "ff.h"
#include "diskio.h"
#include "td_fm.h"
#include "td_sd.h"
#include "td_store.h"
#include "td_store_priv.h"

struct td_sd { FILE *file; uint64_t sectors; };
static struct td_sd s_card;
static const char *s_image;
static unsigned s_writes, s_reads;
static int s_fail_write = -1, s_fail_read = -1;  /* countdown to one injected card error (-1: none) */

const char *esp_err_to_name(esp_err_t e) { (void)e; return "host error"; }
esp_err_t td_sd_open(td_sd_t **out, char *detail, size_t n)
{
    if (n) { detail[0] = 0; }
    assert(!s_card.file);
    s_card.file = fopen(s_image, "r+b");
    assert(s_card.file && fseeko(s_card.file, 0, SEEK_END) == 0);
    s_card.sectors = (uint64_t)ftello(s_card.file) / 512;
    *out = &s_card;
    return ESP_OK;
}
uint64_t td_sd_sector_count(const td_sd_t *sd) { assert(sd == &s_card); return sd->sectors; }
esp_err_t td_sd_cardread(td_sd_t *sd, uint64_t lba, void *buf, size_t n)
{
    assert(sd == &s_card && sd->file && lba + n <= sd->sectors);
    s_reads++;
    if (s_fail_read >= 0 && s_fail_read-- == 0) { return ESP_FAIL; }
    assert(fseeko(sd->file, (off_t)(lba * 512), SEEK_SET) == 0);
    return fread(buf, 512, n, sd->file) == n ? ESP_OK : ESP_FAIL;
}
esp_err_t td_sd_cardwrite(td_sd_t *sd, uint64_t lba, const void *buf, size_t n)
{
    assert(sd == &s_card && sd->file && lba + n <= sd->sectors);
    s_writes++;
    if (s_fail_write >= 0 && s_fail_write-- == 0) { return ESP_FAIL; }
    assert(fseeko(sd->file, (off_t)(lba * 512), SEEK_SET) == 0);
    return fwrite(buf, 512, n, sd->file) == n && fflush(sd->file) == 0 ? ESP_OK : ESP_FAIL;
}
esp_err_t td_sd_close(td_sd_t *sd)
{
    assert(sd == &s_card && fclose(sd->file) == 0);
    sd->file = NULL;
    return ESP_OK;
}

/* The injectable clock: every reading advances it by s_step_us (deterministic budgets). */
static int64_t s_now_us, s_step_us;
static int64_t fake_now(void) { return s_now_us += s_step_us; }

static td_fm_why_t w;
#define CHECK(call, want) do { w = (td_fm_why_t)99; esp_err_t e_ = (call); \
    if (w != (want) || e_ != td_fm_why_err(want)) { \
        fprintf(stderr, "%s:%d: %s -> err %d why %s, want %s\n", __FILE__, __LINE__, #call, e_, \
                td_fm_why_key(w), td_fm_why_key(want)); abort(); } } while (0)
#define OK(call) CHECK(call, TD_FM_WHY_NONE)

static td_sd_t *s_held;
static void card_lend(void) { assert(td_sd_open(&s_held, NULL, 0) == ESP_OK); td_store_borrow_card(s_held); }
static void card_return(void) { td_fm_forget(); td_store_borrow_card(NULL); assert(td_sd_close(s_held) == ESP_OK); }
static void begin(void) { OK(td_fm_job_begin(&w)); }
static void end(void)
{
    FATFS *fs = td_store_fm_fs();
    assert(!fs || !fs->wflag);  /* every operation leaves FatFs's window clean */
    td_fm_job_end();
}

/* Raw image access, independent of FatFs: the volume's sectors through the mounted geometry. */
static void raw(uint64_t lba, uint8_t *buf, bool write)
{
    FILE *f = s_card.file;
    assert(f && fseeko(f, (off_t)(lba * 512), SEEK_SET) == 0);
    assert(write ? fwrite(buf, 512, 1, f) == 1 && fflush(f) == 0 : fread(buf, 512, 1, f) == 1);
}

typedef struct { bool dirty, hrderr; unsigned pct; uint32_t fsi_free; bool fats_agree; } marks_t;
static marks_t marks(void)
{
    FATFS *fs = td_store_fm_fs();
    marks_t m = {0};
    uint8_t a[512], b[512];
    assert(fs);
    m.fats_agree = true;
    if (fs->fs_type == FS_EXFAT) {
        raw(fs->volbase, a, false);
        unsigned flags = a[106] | a[107] << 8;
        m.dirty = flags & 2;
        m.hrderr = flags & 4;
        m.pct = a[112];
        return m;
    }
    raw(fs->fatbase, a, false);
    if (fs->n_fats == 2) {
        raw(fs->fatbase + fs->fsize, b, false);
        m.fats_agree = !memcmp(a, b, 512);
    }
    if (fs->fs_type == FS_FAT16) {
        m.dirty = !(a[3] & 0x80);
        m.hrderr = !(a[3] & 0x40);
    } else if (fs->fs_type == FS_FAT32) {
        m.dirty = !(a[7] & 0x08);
        m.hrderr = !(a[7] & 0x04);
        raw(fs->volbase + 1, b, false);
        m.fsi_free = (uint32_t)(b[488] | b[489] << 8 | b[490] << 16 | (uint32_t)b[491] << 24);
    }
    return m;
}

/* exFAT boot checksum (exFAT spec 3.4): sectors 0..10 except VolumeFlags and PercentInUse, repeated in sector 11. */
static bool exfat_checksum_ok(uint64_t base)
{
    uint8_t s[512];
    uint32_t sum = 0;
    for (unsigned i = 0; i < 11; i++) {
        raw(base + i, s, false);
        for (unsigned k = 0; k < 512; k++) {
            if (i == 0 && (k == 106 || k == 107 || k == 112)) { continue; }
            sum = ((sum & 1) ? 0x80000000U : 0) + (sum >> 1) + s[k];
        }
    }
    raw(base + 11, s, false);
    for (unsigned k = 0; k < 512; k += 4) {
        if ((uint32_t)(s[k] | s[k + 1] << 8 | s[k + 2] << 16 | (uint32_t)s[k + 3] << 24) != sum) { return false; }
    }
    return true;
}

/* The backup boot region (exFAT sectors 12..23, FAT32 backup boot sector and the sector after it) as a hash. */
static uint32_t backup_region_crc(void)
{
    FATFS *fs = td_store_fm_fs();
    uint8_t s[512];
    uint32_t h = 2166136261U;
    unsigned first = fs->fs_type == FS_EXFAT ? 12 : 6;
    unsigned count = fs->fs_type == FS_EXFAT ? 12 : (fs->fs_type == FS_FAT32 ? 2 : 0);
    for (unsigned i = 0; i < count; i++) {
        raw(fs->volbase + first + i, s, false);
        for (unsigned k = 0; k < 512; k++) { h = (h ^ s[k]) * 16777619U; }
    }
    return h;
}

static void sha(const uint8_t *data, size_t n, uint8_t out[32]) { assert(mbedtls_sha256(data, n, out, 0) == 0); }
static void id8_of(const uint8_t d[32], char id8[9]) { snprintf(id8, 9, "%02x%02x%02x%02x", d[0], d[1], d[2], d[3]); }

static uint8_t *pattern(size_t n, unsigned seed)
{
    uint8_t *p = malloc(n ? n : 1);
    for (size_t i = 0; i < n; i++) { p[i] = (uint8_t)((i * 31U + seed * 7U + (i >> 9)) & 0xffU); }
    return p;
}

/* An upload as the page does it: begin, puts of 114 bytes (the wire's largest), commit until done. */
static td_fm_why_t upload(const char *path, const uint8_t *data, size_t n, bool replace, const td_fm_locks_t *locks)
{
    uint8_t d[32];
    char id8[9];
    uint32_t h;
    uint64_t have, hashed, size;
    bool verified, done = false;
    sha(data, n, d);
    id8_of(d, id8);
    if (td_fm_up_begin(path, n, id8, replace, locks, &h, &have, &verified, &w) != ESP_OK) { return w; }
    while (have < n) {
        size_t len = n - have < 114 ? n - have : 114;
        if (td_fm_up_put(h, have, data + have, len, &have, &w) != ESP_OK) { return w; }
    }
    while (!done) {
        if (td_fm_up_commit(h, d, 0, 300, locks, &hashed, &size, &done, &w) != ESP_OK) { return w; }
    }
    return w;
}
#define UPLOAD_OK(path, data, n, replace, locks) assert(upload(path, data, n, replace, locks) == TD_FM_WHY_NONE)

static bool content_is(const char *path, const uint8_t *data, size_t n)
{
    uint8_t *buf = malloc(n + 1);
    size_t at = 0, got;
    uint64_t size;
    uint32_t id;
    bool same = true;
    while (same) {
        OK(td_fm_read(path, at, buf + at, n + 1 - at, &got, &size, &id, NULL, &w));
        same = size == n;
        at += got;
        if (at >= n || !got) { break; }
    }
    same = same && at == n && !memcmp(buf, data, n);
    free(buf);
    return same;
}

static td_fm_page_t s_page;
/* The listed entry of that name and kind, or NULL. */
static const td_fm_entry_t *listed(const char *dir, const char *name, td_fm_kind_t kind, bool all)
{
    OK(td_fm_list(dir, NULL, all, NULL, &s_page, &w));
    for (;;) {
        for (unsigned i = 0; i < s_page.count; i++) {
            if (!strcmp(s_page.e[i].name, name) && s_page.e[i].kind == kind) { return &s_page.e[i]; }
        }
        if (!s_page.more) { return NULL; }
        char after[TD_FM_NAME_MAX];
        memcpy(after, s_page.e[s_page.count - 1].name, sizeof(after));
        OK(td_fm_list(dir, after, all, NULL, &s_page, &w));
    }
}

/* Plant a file through FatFs directly (inside a job, window open), as another system would have written it. */
static void plant(const char *full, const uint8_t *data, size_t n)
{
    FIL f;
    UINT bw;
    assert(f_open(&f, full, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    assert(f_write(&f, data, (UINT)n, &bw) == FR_OK && bw == n && f_close(&f) == FR_OK);
}
static bool exists(const char *full)
{
    FILINFO info;
    return f_stat(full, &info) == FR_OK;
}

static bool s_marks;   /* FAT16/32/exFAT: the volume has dirty marks (FAT12 has none) */
static bool s_exfat;

/* The write window, the dirty marks, settle, the boot checksum and backup region, PercentInUse, FSInfo. */
static void test_window_and_marks(void)
{
    uint8_t sec[512] = {0};
    CHECK(td_fm_job_begin(&w), TD_FM_WHY_NOCARD);  /* no borrowed card */
    card_lend();
    begin();
    FATFS *fs = td_store_fm_fs();
    s_exfat = fs->fs_type == FS_EXFAT;
    s_marks = fs->fs_type != FS_FAT12;
    uint32_t backup = backup_region_crc();
    if (s_exfat) { assert(exfat_checksum_ok(fs->volbase)); }
    marks_t m = marks();
    assert(!m.dirty && !m.hrderr && m.fats_agree);
    CHECK(td_fm_list("", NULL, false, NULL, &s_page, &w), TD_FM_WHY_NOT_FOUND);  /* no /tdongle yet */
    assert(!marks().dirty);  /* nothing written by reading */
    assert(f_mkdir("0:/tdongle") == FR_OK);  /* the test makes the root; td_fm never creates outside it */
    m = marks();
    assert(m.dirty == s_marks && m.fats_agree);
    if (fs->fs_type == FS_FAT32) { assert(m.fsi_free == 0xFFFFFFFFU); }
    if (s_exfat) { assert(m.pct == 0xFF); }  /* the directory's cluster: an allocation change */
    td_fm_state_t st;
    td_fm_state(&st);
    assert(st.mounted && st.holding && !st.dirty_found && st.fs_type == fs->fs_type && !st.upload_active);
    end();
    /* Outside a job: FatFs writes are refused before they touch anything, disk_write itself too, td_fm refuses */
    unsigned writes = s_writes;
    assert(f_mkdir("0:/tdongle/outside") == FR_WRITE_PROTECTED);
    assert(disk_write(0, sec, 0, 1) == RES_WRPRT);
    CHECK(td_fm_mkdir("outside", NULL, &w), TD_FM_WHY_BUSY);
    assert(s_writes == writes);
    begin();
    CHECK(td_fm_job_begin(&w), TD_FM_WHY_BUSY);  /* one job at a time */
    end();
    /* settle: the marks this session wrote are cleared in every FAT; nothing else of the boot region changed */
    assert(td_fm_settle() == ESP_OK);
    begin();
    m = marks();
    assert(!m.dirty && m.fats_agree && backup_region_crc() == backup);
    if (s_exfat) { assert(exfat_checksum_ok(td_store_fm_fs()->volbase)); }
    td_fm_state(&st);
    assert(!st.holding);
    /* A refused call (exists) still writes nothing new once the volume is clean? It is checked before FatFs. */
    writes = s_writes;
    OK(td_fm_mkdir("images", NULL, &w));
    assert(s_writes > writes && marks().dirty == s_marks);
    writes = s_writes;
    CHECK(td_fm_mkdir("images", NULL, &w), TD_FM_WHY_EXISTS);
    assert(s_writes == writes);
    end();
    assert(td_fm_settle() == ESP_OK && !marks().dirty);
    printf("  window: writes refused outside a job (FR_WRITE_PROTECTED, RES_WRPRT, busy); marks %s, settle clears "
           "them in every FAT, boot checksum and backup region unchanged\n", s_marks ? "set at the first write" :
           "(FAT12 has none)");
}

/* Set (dirty) or clear the volume's dirty mark and error mark by hand, as another system or a check would. */
static void hand_marks(uint64_t vb, uint64_t fat1, uint64_t mir, BYTE type, bool dirty, bool hrderr)
{
    uint8_t s[512];
    assert((s_card.file = fopen(s_image, "r+b")) != NULL);
    if (type == FS_EXFAT) {
        raw(vb, s, false);
        s[106] = (uint8_t)((s[106] & ~6) | (dirty ? 2 : 0) | (hrderr ? 4 : 0));
        raw(vb, s, true);
    } else {
        unsigned at = type == FS_FAT16 ? 3 : 7, cln = type == FS_FAT16 ? 0x80 : 0x08;
        unsigned hrd = type == FS_FAT16 ? 0x40 : 0x04;
        raw(fat1, s, false);
        s[at] = (uint8_t)((s[at] | cln | hrd) & ~((dirty ? cln : 0) | (hrderr ? hrd : 0)));
        raw(fat1, s, true);
        if (mir) { raw(mir, s, true); }
    }
    assert(fclose(s_card.file) == 0);
    s_card.file = NULL;
}

/* A mark found at mount stays; a card I/O error is recorded (HrdErrBit cleared / MediaFailure set) and keeps the
 * volume dirty. */
static void test_found_and_hrderr(void)
{
    if (!s_marks) { return; }
    begin();
    FATFS *fs = td_store_fm_fs();
    uint64_t vb = fs->volbase, fat1 = fs->fatbase, mir = fs->n_fats == 2 ? fs->fatbase + fs->fsize : 0;
    BYTE type = fs->fs_type;
    end();
    card_return();
    hand_marks(vb, fat1, mir, type, true, false);
    card_lend();
    begin();
    td_fm_state_t st;
    td_fm_state(&st);
    assert(st.dirty_found);
    OK(td_fm_mkdir("found", NULL, &w));
    end();
    assert(td_fm_settle() == ESP_OK);
    begin();
    assert(marks().dirty && marks().fats_agree);  /* found dirty: only a check clears it */
    unsigned hidden;
    OK(td_fm_remove("found", NULL, &w, &hidden));
    end();
    card_return();
    hand_marks(vb, fat1, mir, type, false, false);  /* "a check" */
    card_lend();
    begin();
    OK(td_fm_mkdir("err1", NULL, &w));
    s_fail_write = 0;  /* the next card write fails */
    CHECK(td_fm_mkdir("err2", NULL, &w), TD_FM_WHY_IO);
    s_fail_write = -1;
    td_fm_job_end();  /* the error drops the mount after recording it (what the failed write left is discarded) */
    begin();
    marks_t m = marks();
    assert(m.dirty && m.hrderr && m.fats_agree);
    td_fm_state(&st);
    assert(st.dirty_found);
    td_fm_entry_t e;
    OK(td_fm_stat("err1", &e, &w));
    OK(td_fm_remove("err1", NULL, &w, &hidden));
    if (exists("0:/tdongle/err2")) { assert(f_unlink("0:/tdongle/err2") == FR_OK); }
    end();
    card_return();
    hand_marks(vb, fat1, mir, type, false, false);
    card_lend();
    begin();
    /* A read error: recorded too (the mount is dropped, the volume was not written: not dirty) */
    uint64_t fb, tb;
    unsigned pct;
    bool done;
    s_fail_read = 0;
    CHECK(td_fm_df(300, &fb, &tb, &pct, &done, &w), TD_FM_WHY_IO);
    s_fail_read = -1;
    td_fm_job_end();
    begin();
    m = marks();
    assert(!m.dirty && m.hrderr);
    end();
    card_return();
    hand_marks(vb, fat1, mir, type, false, false);
    card_lend();
    printf("  a mark found at mount survives settle; card write and read errors set %s and drop the mount\n",
           type == FS_EXFAT ? "MediaFailure" : "the HrdErrBit (cleared)");
}

static void test_names(void)
{
    static const char *const good[] = {"a", "hello world.txt", "中文目录", "📁照片 2026", "x.y.z", "cons.d", "com0",
                                       "lpt10", "nul2.txt", "e\xcc\x81t\xc3\xa9"};
    static const char *const bad[] = {"", ".", "..", " lead", "trail ", "dot.", "a/b", "a\\b", "a:b", "a*b", "a?b",
                                      "a\"b", "a<b", "a>b", "a|b", "tab\tx", "del\x7f", "CON", "con", "Nul.txt",
                                      "com1", "LPT9.log", "aux.tar.gz", "\xc0\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80",
                                      "\xe2\x82"};
    for (unsigned i = 0; i < sizeof(good) / sizeof(good[0]); i++) { assert(td_fm_name_ok(good[i], false)); }
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) { assert(!td_fm_name_ok(bad[i], true)); }
    assert(!td_fm_name_ok(".hidden", false) && td_fm_name_ok(".hidden", true));
    char n100[101], n101[102];
    memset(n100, 'a', 100); n100[100] = 0;
    memset(n101, 'a', 101); n101[101] = 0;
    assert(td_fm_name_ok(n100, false) && !td_fm_name_ok(n101, false));
    /* every why has its key and code, from the one table */
    for (unsigned i = 1; i < TD_FM_WHY_COUNT; i++) {
        assert(td_fm_why_key((td_fm_why_t)i)[0] && td_fm_why_err((td_fm_why_t)i) != ESP_OK);
    }
    assert(!td_fm_why_key(TD_FM_WHY_NONE)[0] && td_fm_why_err(TD_FM_WHY_NONE) == ESP_OK);
    assert(!strcmp(td_fm_why_key(TD_FM_WHY_FIRMWARE_DIR), "firmware-dir") &&
           td_fm_why_err(TD_FM_WHY_FULL) == ESP_ERR_NO_MEM && td_fm_why_err(TD_FM_WHY_MISMATCH) == ESP_ERR_INVALID_CRC);
    begin();
    OK(td_fm_mkdir("answers", NULL, &w));
    OK(td_fm_mkdir("scripts", NULL, &w));
    OK(td_fm_mkdir("profiles", NULL, &w));
    OK(td_fm_mkdir("docs", NULL, &w));
    OK(td_fm_mkdir("中文目录", NULL, &w));
    OK(td_fm_mkdir("中文目录/📁照片 2026", NULL, &w));
    CHECK(td_fm_mkdir("docs", NULL, &w), TD_FM_WHY_EXISTS);
    CHECK(td_fm_mkdir("DOCS", NULL, &w), TD_FM_WHY_EXISTS);  /* FatFs names are case-insensitive */
    CHECK(td_fm_mkdir(".hidden", NULL, &w), TD_FM_WHY_HIDDEN);
    CHECK(td_fm_mkdir("con", NULL, &w), TD_FM_WHY_NAME);
    CHECK(td_fm_mkdir("nul.txt", NULL, &w), TD_FM_WHY_NAME);
    CHECK(td_fm_mkdir("a:b", NULL, &w), TD_FM_WHY_NAME);
    CHECK(td_fm_mkdir(n101, NULL, &w), TD_FM_WHY_LONG);
    CHECK(td_fm_mkdir("missing/x", NULL, &w), TD_FM_WHY_NOT_FOUND);
    CHECK(td_fm_mkdir("/abs", NULL, &w), TD_FM_WHY_PATH);
    CHECK(td_fm_mkdir("docs//x", NULL, &w), TD_FM_WHY_PATH);
    CHECK(td_fm_mkdir("docs/../x", NULL, &w), TD_FM_WHY_NAME);
    CHECK(td_fm_mkdir("", NULL, &w), TD_FM_WHY_PATH);
    td_fm_entry_t e;
    OK(td_fm_stat("中文目录/📁照片 2026", &e, &w));
    assert(e.kind == TD_FM_KIND_DIR && !strcmp(e.name, "📁照片 2026") && e.fclust);
    OK(td_fm_stat("", &e, &w));
    assert(e.kind == TD_FM_KIND_DIR && !e.name[0]);
    CHECK(td_fm_stat("nothing", &e, &w), TD_FM_WHY_NOT_FOUND);
    end();
    printf("  names: UTF-8/CJK/emoji ok; reserved, forbidden, dot, space, overlong, surrogate, >100 bytes refused\n");
}

static void test_uploads(void)
{
    uint8_t d[32];
    char id8[9];
    uint32_t h, h2;
    uint64_t have, hashed, size;
    bool verified, done;
    td_fm_entry_t e;
    begin();
    uint8_t *small = pattern(100, 1);
    UPLOAD_OK("docs/hello.txt", small, 100, false, NULL);
    assert(content_is("docs/hello.txt", small, 100));
    OK(td_fm_stat("docs/hello.txt", &e, &w));
    assert(e.kind == TD_FM_KIND_FILE && e.size == 100 && e.fclust && e.fdate == ((2026 - 1980) << 9 | 1 << 5 | 1));
    UPLOAD_OK("docs/empty", small, 0, false, NULL);
    OK(td_fm_stat("docs/empty", &e, &w));
    assert(e.size == 0 && e.fclust == 0);
    UPLOAD_OK("中文目录/📁照片 2026/图片 1.jpg", small, 100, false, NULL);
    /* the session clock stamps the file; t= (mtime_local) wins */
    td_fm_set_clock(1767225600 + 86400 * 40 + 3600 * 13 + 61, s_now_us);  /* 2026-02-10 13:01:01 local */
    UPLOAD_OK("docs/clock.txt", small, 10, false, NULL);
    OK(td_fm_stat("docs/clock.txt", &e, &w));
    assert(e.fdate == ((2026 - 1980) << 9 | 2 << 5 | 10) && e.ftime == (13 << 11 | 1 << 5 | 0));
    td_fm_set_clock(0, 0);
    /* a large file, 4 KiB-unaligned, its commit hashed over several calls of a 3 ms budget (the clock steps 1 ms) */
    size_t big = 300 * 1024 + 123;
    uint8_t *data = pattern(big, 2);
    sha(data, big, d);
    id8_of(d, id8);
    OK(td_fm_up_begin("docs/big.bin", big, id8, false, NULL, &h, &have, &verified, &w));
    assert(have == 0 && !verified);
    td_fm_state_t st;
    td_fm_state(&st);
    assert(st.upload_active && st.upload_handle == h && st.upload_size == big && !strcmp(st.upload_name, "big.bin"));
    CHECK(td_fm_up_begin("docs/other.bin", 5, "00000000", false, NULL, &h2, &have, &verified, &w), TD_FM_WHY_BUSY);
    CHECK(td_fm_up_put(h + 1, 0, data, 10, &have, &w), TD_FM_WHY_HANDLE);
    CHECK(td_fm_up_put(h, 5, data, 10, &have, &w), TD_FM_WHY_OFFSET);
    assert(have == 0);
    for (have = 0; have < big / 2;) { OK(td_fm_up_put(h, have, data + have, 114, &have, &w)); }
    end();
    /* settle ends the upload: the handle is invalid, the temp is kept with every accepted byte durable */
    uint64_t accepted = have;
    assert(td_fm_settle() == ESP_OK);
    begin();
    CHECK(td_fm_up_put(h, have, data + have, 114, &have, &w), TD_FM_WHY_HANDLE);
    const td_fm_entry_t *u = listed("docs", "big.bin", TD_FM_KIND_UPLOAD, false);
    assert(u && !u->verified && u->size == accepted && !strcmp(u->id8, id8));
    OK(td_fm_up_begin("docs/big.bin", big, id8, false, NULL, &h, &have, &verified, &w));
    assert(have == accepted && !verified);
    CHECK(td_fm_up_put(h, have, data + have, big - have + 1, &have, &w), TD_FM_WHY_SIZE);
    while (have < big) { OK(td_fm_up_put(h, have, data + have, big - have < 114 ? big - have : 114, &have, &w)); }
    s_step_us = 1000;
    unsigned calls = 0;
    done = false;
    while (!done) {
        OK(td_fm_up_commit(h, d, 0, 3, NULL, &hashed, &size, &done, &w));
        calls++;
        assert(size == big && hashed <= big);
    }
    s_step_us = 0;
    assert(calls > 3 && content_is("docs/big.bin", data, big));
    assert(!listed("docs", "big.bin", TD_FM_KIND_UPLOAD, true));
    /* a mismatch removes the temp; exists without replace; replace */
    uint8_t *other = pattern(5000, 3), wrong[32] = {0};
    sha(other, 5000, d);
    id8_of(d, id8);
    CHECK(td_fm_up_begin("docs/big.bin", 5000, id8, false, NULL, &h, &have, &verified, &w), TD_FM_WHY_EXISTS);
    OK(td_fm_up_begin("docs/m.bin", 5000, id8, false, NULL, &h, &have, &verified, &w));
    for (have = 0; have < 5000;) {
        OK(td_fm_up_put(h, have, other + have, 5000 - have < 114 ? 5000 - have : 114, &have, &w));
    }
    CHECK(td_fm_up_commit(h, wrong, 0, 300, NULL, &hashed, &size, &done, &w), TD_FM_WHY_MISMATCH);
    assert(done && !listed("docs", "m.bin", TD_FM_KIND_UPLOAD, true));
    assert(!listed("docs", "m.bin", TD_FM_KIND_FILE, true));
    td_fm_state(&st);
    assert(!st.upload_active);
    CHECK(td_fm_up_commit(h, d, 0, 300, NULL, &hashed, &size, &done, &w), TD_FM_WHY_HANDLE);
    UPLOAD_OK("docs/big.bin", other, 5000, true, NULL);
    assert(content_is("docs/big.bin", other, 5000));
    CHECK(td_fm_up_begin("docs", 1, "00000000", true, NULL, &h, &have, &verified, &w), TD_FM_WHY_EXISTS);  /* a dir */
    CHECK(td_fm_up_begin("docs/x", 1, "0000000G", false, NULL, &h, &have, &verified, &w), TD_FM_WHY_NAME);
    CHECK(td_fm_up_begin("docs/.x", 1, "00000000", false, NULL, &h, &have, &verified, &w), TD_FM_WHY_HIDDEN);
    CHECK(td_fm_up_begin("nodir/x", 1, "00000000", false, NULL, &h, &have, &verified, &w), TD_FM_WHY_NOT_FOUND);
    if (!s_exfat) {
        CHECK(td_fm_up_begin("docs/x", 0x100000000ULL, "00000000", false, NULL, &h, &have, &verified, &w),
              TD_FM_WHY_SIZE);
    }
    /* verified, then the target appears before the commit: exists, the .tdok is kept (k) and resumed with replace */
    sha(small, 100, d);
    id8_of(d, id8);
    OK(td_fm_up_begin("docs/race.txt", 100, id8, false, NULL, &h, &have, &verified, &w));
    OK(td_fm_up_put(h, 0, small, 100, &have, &w));
    uint8_t *x = pattern(7, 9);
    plant("0:/tdongle/docs/race.txt", x, 7);
    CHECK(td_fm_up_commit(h, d, 0, 300, NULL, &hashed, &size, &done, &w), TD_FM_WHY_EXISTS);
    u = listed("docs", "race.txt", TD_FM_KIND_UPLOAD, false);
    assert(u && u->verified && u->size == 100);
    assert(s_page.count >= 2);  /* the file and its upload: one run */
    OK(td_fm_up_begin("docs/race.txt", 100, id8, true, NULL, &h, &have, &verified, &w));
    assert(verified && have == 100);
    for (done = false; !done;) { OK(td_fm_up_commit(h, d, 0, 300, NULL, &hashed, &size, &done, &w)); }
    assert(content_is("docs/race.txt", small, 100) && !listed("docs", "race.txt", TD_FM_KIND_UPLOAD, true));
    /* abort removes every temp of the target and ends the active upload */
    OK(td_fm_up_begin("docs/ab.bin", 5000, "0badc0de", false, NULL, &h, &have, &verified, &w));
    OK(td_fm_up_put(h, 0, other, 114, &have, &w));
    unsigned removed;
    OK(td_fm_up_abort("docs/ab.bin", &removed, &w));
    td_fm_state(&st);
    assert(removed == 1 && !st.upload_active && !listed("docs", "ab.bin", TD_FM_KIND_UPLOAD, true));
    OK(td_fm_up_abort("docs/ab.bin", &removed, &w));
    assert(removed == 0);
    end();
    free(small); free(data); free(other); free(x);
    printf("  uploads: 300 KiB in %u commit calls (3 ms budget), resume after settle, offset/size/handle/busy, "
           "mismatch removes the temp, exists/replace, verified .tdok resumed, abort, empty file, clock/mtime\n",
           calls);
}

/* Card full: the temp keeps what fit, the upload resumes once there is room. */
static void test_full(void)
{
    uint8_t d[32];
    char id8[9];
    uint32_t h;
    uint64_t have, hashed, size, fb, tb;
    unsigned pct;
    bool verified, done;
    begin();
    for (done = false; !done;) { OK(td_fm_df(300, &fb, &tb, &pct, &done, &w)); }
    /* a filler leaves 64 KiB free, the upload wants 256 KiB */
    uint64_t clus = (uint64_t)td_store_fm_fs()->csize * 512U;
    uint64_t fill = fb - 64 * 1024 - clus * 4;
    {
        FIL f;
        UINT bw;
        static uint8_t zero[32768];
        assert(f_open(&f, "0:/tdongle/filler.bin", FA_WRITE | FA_CREATE_NEW) == FR_OK);
        for (uint64_t at = 0; at < fill; at += bw) {
            UINT n = (UINT)(fill - at < sizeof(zero) ? fill - at : sizeof(zero));
            assert(f_write(&f, zero, n, &bw) == FR_OK && bw == n);
        }
        assert(f_close(&f) == FR_OK);
    }
    size_t n = 256 * 1024;
    uint8_t *data = pattern(n, 5);
    sha(data, n, d);
    id8_of(d, id8);
    OK(td_fm_up_begin("docs/full.bin", n, id8, false, NULL, &h, &have, &verified, &w));
    esp_err_t err = ESP_OK;
    while (have < n && err == ESP_OK) {
        err = td_fm_up_put(h, have, data + have, n - have < 114 ? n - have : 114, &have, &w);
    }
    assert(err == ESP_ERR_NO_MEM && w == TD_FM_WHY_FULL && have < n && have > 0);
    uint64_t kept = have;
    const td_fm_entry_t *u = listed("docs", "full.bin", TD_FM_KIND_UPLOAD, false);
    assert(u && u->size == kept);
    unsigned hidden;
    OK(td_fm_remove("filler.bin", NULL, &w, &hidden));
    OK(td_fm_up_begin("docs/full.bin", n, id8, false, NULL, &h, &have, &verified, &w));
    assert(have == kept);
    while (have < n) { OK(td_fm_up_put(h, have, data + have, n - have < 114 ? n - have : 114, &have, &w)); }
    for (done = false; !done;) { OK(td_fm_up_commit(h, d, 0, 300, NULL, &hashed, &size, &done, &w)); }
    assert(content_is("docs/full.bin", data, n));
    OK(td_fm_remove("docs/full.bin", NULL, &w, &hidden));
    end();
    free(data);
    printf("  card full: why=full with %llu bytes kept, resumed after space was freed\n", (unsigned long long)kept);
}

static void test_listing(void)
{
    char name[64];
    uint8_t one = 1;
    begin();
    OK(td_fm_mkdir("many", NULL, &w));
    for (unsigned i = 0; i < 40; i++) {  /* written out of order */
        snprintf(name, sizeof(name), "0:/tdongle/many/f%02u", (i * 17) % 40);
        plant(name, &one, 1);
    }
    OK(td_fm_mkdir("many/d07x", NULL, &w));
    plant("0:/tdongle/many/.hidden", &one, 1);
    /* uploads under f15 (two id8s) and f16: the run f15 + 2 uploads straddles the first page boundary */
    plant("0:/tdongle/many/.f15.aaaaaaaa.tdup", &one, 1);
    plant("0:/tdongle/many/.f15.bbbbbbbb.tdup", &one, 1);
    plant("0:/tdongle/many/.f16.cccccccc.tdup", &one, 1);
    plant("0:/tdongle/many/.f16.cccccccc.tdmv", &one, 1);  /* a move's temp: never listed or counted */
    char longname[160];
    memset(longname, 'L', 120);
    longname[120] = 0;
    snprintf(name, sizeof(name), "0:/tdongle/many/");
    char lfull[200];
    snprintf(lfull, sizeof(lfull), "%s%s", name, longname);
    plant(lfull, &one, 1);
    td_fm_page_t pg;
    OK(td_fm_list("many", NULL, false, NULL, &pg, &w));
    /* 40 files + 1 dir + 3 uploads visible; .hidden counted as hidden only; the 120-byte name as long */
    assert(pg.total == 44 && pg.dirs == 1 && pg.hidden == 1 && pg.long_names == 1 && pg.more);
    /* f00..f07 (8), d07x sorts after f07? no: 'd' < 'f': d07x first, then f00..f14 = 16 entries; f15's run (3) is
     * next and must not be split */
    assert(pg.count == 16 && !strcmp(pg.e[0].name, "d07x") && pg.e[0].kind == TD_FM_KIND_DIR);
    assert(!strcmp(pg.e[15].name, "f14"));
    OK(td_fm_list("many", "f14", false, NULL, &pg, &w));
    assert(!strcmp(pg.e[0].name, "f15") && pg.e[0].kind == TD_FM_KIND_FILE);
    assert(!strcmp(pg.e[1].name, "f15") && pg.e[1].kind == TD_FM_KIND_UPLOAD && !strcmp(pg.e[1].id8, "aaaaaaaa"));
    assert(!strcmp(pg.e[2].name, "f15") && !strcmp(pg.e[2].id8, "bbbbbbbb"));
    assert(!strcmp(pg.e[3].name, "f16") && !strcmp(pg.e[4].name, "f16") && pg.e[4].kind == TD_FM_KIND_UPLOAD);
    /* a page that would end inside a run ends before it: after f02 come f03..f14 (12), f15 x3, f16 and its upload
     * (17 entries): the f16 run starts the next page */
    OK(td_fm_list("many", "f02", false, NULL, &pg, &w));
    assert(pg.count == 15 && !strcmp(pg.e[14].name, "f15") && !strcmp(pg.e[14].id8, "bbbbbbbb") && pg.more);
    OK(td_fm_list("many", "f15", false, NULL, &pg, &w));
    assert(!strcmp(pg.e[0].name, "f16") && pg.e[0].kind == TD_FM_KIND_FILE && pg.e[1].kind == TD_FM_KIND_UPLOAD);
    /* all: the hidden entry is listed */
    OK(td_fm_list("many", NULL, true, NULL, &pg, &w));
    assert(pg.total == 45 && pg.hidden == 1 && !strcmp(pg.e[0].name, ".hidden") && pg.e[0].hidden);
    /* walking the pages yields every visible entry once */
    unsigned seen = 0, pages = 0;
    char after[TD_FM_NAME_MAX] = "";
    for (;;) {
        OK(td_fm_list("many", after, false, NULL, &pg, &w));
        pages++;
        seen += pg.count;
        if (!pg.more) { break; }
        memcpy(after, pg.e[pg.count - 1].name, sizeof(after));
    }
    assert(seen == 44 && pages == 3);
    CHECK(td_fm_list("missing", NULL, false, NULL, &pg, &w), TD_FM_WHY_NOT_FOUND);
    CHECK(td_fm_list("docs/hello.txt", NULL, false, NULL, &pg, &w), TD_FM_WHY_NOT_FOUND);
    /* a temp is never addressed under its raw name */
    td_fm_entry_t e;
    CHECK(td_fm_stat("many/.f15.aaaaaaaa.tdup", &e, &w), TD_FM_WHY_NOT_FOUND);
    unsigned removed, hidden;
    OK(td_fm_up_abort("many/f15", &removed, &w));
    assert(removed == 2);
    OK(td_fm_up_abort("many/f16", &removed, &w));
    assert(removed == 1);
    assert(f_unlink("0:/tdongle/many/.f16.cccccccc.tdmv") == FR_OK && f_unlink(lfull) == FR_OK);
    for (unsigned i = 0; i < 40; i++) {
        snprintf(name, sizeof(name), "many/f%02u", i);
        OK(td_fm_remove(name, NULL, &w, &hidden));
    }
    OK(td_fm_remove("many/d07x", NULL, &w, &hidden));
    CHECK(td_fm_remove("many", NULL, &w, &hidden), TD_FM_WHY_NOT_EMPTY);
    assert(hidden == 1);  /* only .hidden is left */
    OK(td_fm_remove("many/.hidden", NULL, &w, &hidden));
    OK(td_fm_remove("many", NULL, &w, &hidden));
    end();
    printf("  listing: 16 per page by name, runs of one name never split, after = strictly greater, counts\n");
}

static void test_rename_remove(void)
{
    unsigned hidden;
    td_fm_entry_t e;
    uint8_t *data = pattern(3000, 7);
    begin();
    OK(td_fm_mkdir("docs/sub", NULL, &w));
    OK(td_fm_mkdir("docs/sub/deep", NULL, &w));
    UPLOAD_OK("docs/sub/deep/f.txt", data, 3000, false, NULL);
    UPLOAD_OK("docs/Readme.txt", data, 100, false, NULL);
    /* in place, case-only, back */
    OK(td_fm_rename("docs/Readme.txt", "docs/README.TXT", NULL, &w));
    assert(listed("docs", "README.TXT", TD_FM_KIND_FILE, false));
    assert(!listed("docs", "Readme.txt", TD_FM_KIND_FILE, false));
    OK(td_fm_rename("docs/README.TXT", "docs/README.TXT", NULL, &w));  /* its own name: nothing to do */
    OK(td_fm_rename("docs/readme.txt", "docs/说明 📄.txt", NULL, &w));
    assert(content_is("docs/说明 📄.txt", data, 100));
    /* across directories, a directory too (FAT: its ".." follows, checked by fatcheck.py afterwards) */
    OK(td_fm_rename("docs/sub/deep", "中文目录/deep", NULL, &w));
    assert(content_is("中文目录/deep/f.txt", data, 3000));
    OK(td_fm_rename("中文目录/deep", "docs/sub/deep", NULL, &w));
    CHECK(td_fm_rename("docs/sub", "docs/sub/deep/x", NULL, &w), TD_FM_WHY_INTO_ITSELF);
    CHECK(td_fm_rename("docs/sub", "docs/sub/x", NULL, &w), TD_FM_WHY_INTO_ITSELF);
    CHECK(td_fm_rename("docs/sub", "docs/hello.txt", NULL, &w), TD_FM_WHY_EXISTS);
    CHECK(td_fm_rename("docs/sub", "docs/HELLO.TXT", NULL, &w), TD_FM_WHY_EXISTS);
    CHECK(td_fm_rename("docs/sub", "docs/.sub", NULL, &w), TD_FM_WHY_HIDDEN);
    CHECK(td_fm_rename("docs/sub", "docs/aux", NULL, &w), TD_FM_WHY_NAME);
    CHECK(td_fm_rename("docs/none", "docs/x", NULL, &w), TD_FM_WHY_NOT_FOUND);
    CHECK(td_fm_rename("docs/sub", "nodir/x", NULL, &w), TD_FM_WHY_NOT_FOUND);
    CHECK(td_fm_rename("images", "pictures", NULL, &w), TD_FM_WHY_FIRMWARE_DIR);
    CHECK(td_fm_rename("Answers", "a2", NULL, &w), TD_FM_WHY_FIRMWARE_DIR);
    assert(!exists("0:/tdongle/.tdongle.tdmv"));
    /* remove */
    CHECK(td_fm_remove("", NULL, &w, &hidden), TD_FM_WHY_FIRMWARE_DIR);
    CHECK(td_fm_remove("scripts", NULL, &w, &hidden), TD_FM_WHY_FIRMWARE_DIR);
    CHECK(td_fm_remove("docs/sub", NULL, &w, &hidden), TD_FM_WHY_NOT_EMPTY);
    assert(hidden == 0);
    CHECK(td_fm_remove("docs/nothing", NULL, &w, &hidden), TD_FM_WHY_NOT_FOUND);
    assert(f_chmod("0:/tdongle/docs/sub/deep/f.txt", AM_RDO, AM_RDO) == FR_OK);  /* read-only: still removed */
    OK(td_fm_remove("docs/sub/deep/f.txt", NULL, &w, &hidden));
    OK(td_fm_remove("docs/sub/deep", NULL, &w, &hidden));
    /* FR_LOCKED -> busy: a file open elsewhere */
    FIL f;
    assert(f_open(&f, "0:/tdongle/docs/hello.txt", FA_READ) == FR_OK);
    CHECK(td_fm_remove("docs/hello.txt", NULL, &w, &hidden), TD_FM_WHY_BUSY);
    CHECK(td_fm_rename("docs/hello.txt", "docs/h2.txt", NULL, &w), TD_FM_WHY_BUSY);
    assert(f_close(&f) == FR_OK);
    OK(td_fm_stat("docs/hello.txt", &e, &w));
    end();
    free(data);
    printf("  rename: in place, case-only, CJK/emoji, across directories (dir), into-itself, exists, hidden, "
           "firmware-dir; remove: file, empty dir, not-empty, read-only, FR_LOCKED -> busy\n");
}

static void test_locks(void)
{
    unsigned hidden;
    uint8_t *data = pattern(2048, 11), buf[64];
    size_t got;
    uint64_t size, hashed;
    uint32_t id;
    bool done;
    uint8_t d[32];
    begin();
    UPLOAD_OK("images/a.img", data, 2048, false, NULL);
    OK(td_fm_mkdir("answers/set", NULL, &w));
    OK(td_fm_mkdir("answers/set/sub", NULL, &w));
    UPLOAD_OK("answers/set/answer.json", data, 50, false, NULL);
    UPLOAD_OK("docs/sub/locked.txt", data, 10, false, NULL);
    /* the image mounted read-write (deny_read), the answer set presented, a file inside docs/sub, an empty file */
    td_fm_lock_t items[] = {
        {.path = "IMAGES/A.IMG", .why = TD_FM_WHY_MOUNTED, .deny_read = true},  /* another case: same cluster */
        {.path = "answers/set", .subtree = true, .why = TD_FM_WHY_ANSWER},
        {.path = "docs/sub/locked.txt", .why = TD_FM_WHY_MOUNTED},
        {.path = "docs/empty", .why = TD_FM_WHY_MOUNTED},
        {.path = "docs/missing", .why = TD_FM_WHY_MOUNTED},
    };
    td_fm_locks_t locks = {items, sizeof(items) / sizeof(items[0])};
    CHECK(td_fm_remove("images/a.img", &locks, &w, &hidden), TD_FM_WHY_MOUNTED);
    CHECK(td_fm_rename("images/a.img", "images/b.img", &locks, &w), TD_FM_WHY_MOUNTED);
    CHECK(td_fm_read("images/a.img", 0, buf, 64, &got, &size, &id, &locks, &w), TD_FM_WHY_MOUNTED);
    CHECK(td_fm_sum("images/a.img", 300, &locks, &hashed, &size, &done, d, &id, &w), TD_FM_WHY_MOUNTED);
    assert(upload("images/a.img", data, 100, true, &locks) == TD_FM_WHY_MOUNTED);
    OK(td_fm_read("images/a.img", 0, buf, 64, &got, &size, &id, NULL, &w));  /* without the lock: readable */
    assert(got == 64 && size == 2048 && !memcmp(buf, data, 64));
    CHECK(td_fm_mkdir("answers/set/new", &locks, &w), TD_FM_WHY_ANSWER);
    CHECK(td_fm_mkdir("answers/set/sub/new", &locks, &w), TD_FM_WHY_ANSWER);
    assert(upload("answers/set/x.txt", data, 10, false, &locks) == TD_FM_WHY_ANSWER);
    CHECK(td_fm_remove("answers/set/answer.json", &locks, &w, &hidden), TD_FM_WHY_ANSWER);
    CHECK(td_fm_rename("answers/set/answer.json", "answers/a.json", &locks, &w), TD_FM_WHY_ANSWER);
    CHECK(td_fm_rename("docs/hello.txt", "answers/set/hello.txt", &locks, &w), TD_FM_WHY_ANSWER);
    CHECK(td_fm_rename("answers/set", "answers/set2", &locks, &w), TD_FM_WHY_ANSWER);
    CHECK(td_fm_remove("answers/set/sub", &locks, &w, &hidden), TD_FM_WHY_ANSWER);
    OK(td_fm_read("answers/set/answer.json", 0, buf, 50, &got, &size, &id, &locks, &w));  /* reading is fine */
    CHECK(td_fm_rename("docs/sub", "docs/sub2", &locks, &w), TD_FM_WHY_MOUNTED);  /* contains a locked file */
    CHECK(td_fm_rename("docs", "docs2", &locks, &w), TD_FM_WHY_MOUNTED);
    CHECK(td_fm_remove("DOCS/EMPTY", &locks, &w, &hidden), TD_FM_WHY_MOUNTED);  /* an empty file: by name */
    OK(td_fm_rename("docs/sub/locked.txt", "docs/unlocked.txt", NULL, &w));
    OK(td_fm_rename("docs/unlocked.txt", "docs/sub/locked.txt", NULL, &w));
    OK(td_fm_rename("docs/hello.txt", "docs/hello2.txt", &locks, &w));  /* unrelated: fine */
    OK(td_fm_rename("docs/hello2.txt", "docs/hello.txt", &locks, &w));
    OK(td_fm_remove("answers/set/sub", NULL, &w, &hidden));
    end();
    free(data);
    printf("  locks: file (by cluster, any case), deny_read, subtree (create/write/rm/mv inside, the dir itself), "
           "a directory holding a locked file, an empty file by name, a missing path\n");
}

/* Interrupted commits and moves planted as a reset leaves them: rolled forward by list / up_begin / the next mount. */
static void test_roll_forward(void)
{
    uint8_t *a = pattern(1500, 21), *b = pattern(900, 22);
    unsigned hidden;
    begin();
    OK(td_fm_mkdir("rf", NULL, &w));
    plant("0:/tdongle/rf/.r1.txt.0123abcd.tdok", a, 1500);                 /* .tdok, no target: placed */
    plant("0:/tdongle/rf/r2.txt", b, 900);                                 /* target + .tdold: .tdold removed */
    plant("0:/tdongle/rf/.r2.txt.0123abcd.tdold", a, 1500);
    plant("0:/tdongle/rf/.r3.txt.0123abcd.tdold", a, 1500);                /* .tdold alone: back to the target */
    plant("0:/tdongle/rf/.r4.txt.0123abcd.tdup", a, 700);                  /* partial: stays, listed p */
    plant("0:/tdongle/rf/r5.txt", b, 900);                                 /* target + .tdok: ambiguous, stays */
    plant("0:/tdongle/rf/.r5.txt.0123abcd.tdok", a, 1500);
    plant("0:/tdongle/rf/.r6.txt.0123abcd.tdok", a, 1500);                 /* .tdok + .tdold, no target: placed, */
    plant("0:/tdongle/rf/.r6.txt.0123abcd.tdold", b, 900);                 /* then the old version removed */
    td_fm_page_t pg;
    OK(td_fm_list("rf", NULL, false, NULL, &pg, &w));
    assert(content_is("rf/r1.txt", a, 1500) && !exists("0:/tdongle/rf/.r1.txt.0123abcd.tdok"));
    assert(content_is("rf/r2.txt", b, 900) && !exists("0:/tdongle/rf/.r2.txt.0123abcd.tdold"));
    assert(content_is("rf/r3.txt", a, 1500) && !exists("0:/tdongle/rf/.r3.txt.0123abcd.tdold"));
    assert(content_is("rf/r6.txt", a, 1500) && !exists("0:/tdongle/rf/.r6.txt.0123abcd.tdold"));
    assert(exists("0:/tdongle/rf/.r4.txt.0123abcd.tdup") && exists("0:/tdongle/rf/.r5.txt.0123abcd.tdok"));
    /* r1 r2 r3 r4(p) r5 r5(k) r6 */
    assert(pg.count == 7 && pg.total == 7 && !pg.more);
    assert(!strcmp(pg.e[3].name, "r4.txt") && pg.e[3].kind == TD_FM_KIND_UPLOAD && !pg.e[3].verified &&
           pg.e[3].size == 700 && !strcmp(pg.e[3].id8, "0123abcd"));
    assert(!strcmp(pg.e[5].name, "r5.txt") && pg.e[5].kind == TD_FM_KIND_UPLOAD && pg.e[5].verified);
    /* A lock covers a group: a presented answer set (subtree) holding a .tdok without target and a target with its
     * .tdold, and a locked image with a .tdold next to it. A listing with the locks leaves them as they are and lists
     * them as uploads; without the locks they roll forward. */
    OK(td_fm_mkdir("rf/set", NULL, &w));
    plant("0:/tdongle/rf/set/.a.txt.0123abcd.tdok", a, 1500);
    plant("0:/tdongle/rf/set/b.txt", b, 900);
    plant("0:/tdongle/rf/set/.b.txt.0123abcd.tdold", a, 1500);
    plant("0:/tdongle/rf/lk.img", b, 900);
    plant("0:/tdongle/rf/.lk.img.0123abcd.tdold", a, 1500);
    td_fm_lock_t items[] = {{.path = "RF/SET", .subtree = true, .why = TD_FM_WHY_ANSWER},
                            {.path = "rf/LK.IMG", .why = TD_FM_WHY_MOUNTED, .deny_read = true}};
    td_fm_locks_t locks = {items, 2};
    OK(td_fm_list("rf/set", NULL, false, &locks, &pg, &w));
    assert(pg.count == 3 && pg.total == 3);  /* a.txt (k), b.txt, b.txt (the .tdold, p) */
    assert(!strcmp(pg.e[0].name, "a.txt") && pg.e[0].kind == TD_FM_KIND_UPLOAD && pg.e[0].verified);
    assert(!strcmp(pg.e[2].name, "b.txt") && pg.e[2].kind == TD_FM_KIND_UPLOAD && !pg.e[2].verified);
    assert(exists("0:/tdongle/rf/set/.a.txt.0123abcd.tdok") && exists("0:/tdongle/rf/set/.b.txt.0123abcd.tdold") &&
           !exists("0:/tdongle/rf/set/a.txt"));
    OK(td_fm_list("rf", NULL, false, &locks, &pg, &w));
    assert(exists("0:/tdongle/rf/.lk.img.0123abcd.tdold"));
    assert(listed("rf", "lk.img", TD_FM_KIND_FILE, false));  /* listed() itself passes no locks: rolls forward */
    assert(!exists("0:/tdongle/rf/.lk.img.0123abcd.tdold"));
    OK(td_fm_list("rf/set", NULL, false, NULL, &pg, &w));
    assert(pg.count == 2 && content_is("rf/set/a.txt", a, 1500) && content_is("rf/set/b.txt", b, 900));
    assert(!exists("0:/tdongle/rf/set/.a.txt.0123abcd.tdok") && !exists("0:/tdongle/rf/set/.b.txt.0123abcd.tdold"));
    /* up_begin under the same locks leaves a locked target's group alone too */
    plant("0:/tdongle/rf/.lk.img.0123abcd.tdold", a, 1500);
    uint32_t h;
    uint64_t have;
    bool verified;
    CHECK(td_fm_up_begin("rf/lk.img", 1500, "0123abcd", true, &locks, &h, &have, &verified, &w), TD_FM_WHY_MOUNTED);
    assert(exists("0:/tdongle/rf/.lk.img.0123abcd.tdold"));
    OK(td_fm_list("rf", NULL, false, NULL, &pg, &w));
    assert(!exists("0:/tdongle/rf/.lk.img.0123abcd.tdold"));
    /* abort keeps the user's file: a .tdold with the target missing comes back, the temps go */
    plant("0:/tdongle/rf/.r7.txt.0123abcd.tdold", b, 900);
    plant("0:/tdongle/rf/.r7.txt.0123abcd.tdok", a, 1500);
    unsigned removed;
    OK(td_fm_up_abort("rf/r7.txt", &removed, &w));
    assert(removed == 1 && content_is("rf/r7.txt", b, 900) && !exists("0:/tdongle/rf/.r7.txt.0123abcd.tdok"));
    OK(td_fm_up_abort("rf/r4.txt", &removed, &w));
    OK(td_fm_up_abort("rf/r5.txt", &removed, &w));
    assert(removed == 1 && content_is("rf/r5.txt", b, 900));
    /* journals of a move a reset interrupted: done (the journal goes), not started (nothing moves), malformed */
    static const char done_j[] = "tdmv1\nrf/old-name.txt\nrf/r1.txt\n\n";
    plant("0:/tdongle/.tdongle.tdmv", (const uint8_t *)done_j, sizeof(done_j) - 1);
    end();
    card_return();
    card_lend();
    begin();  /* a new mount: the journal is processed */
    assert(!exists("0:/tdongle/.tdongle.tdmv") && content_is("rf/r1.txt", a, 1500));
    static const char not_started[] = "tdmv1\nrf/r2.txt\nrf/moved.txt\n\n";
    plant("0:/tdongle/.tdongle.tdmv", (const uint8_t *)not_started, sizeof(not_started) - 1);
    end();
    card_return();
    card_lend();
    begin();
    assert(!exists("0:/tdongle/.tdongle.tdmv") && content_is("rf/r2.txt", b, 900) &&
           !exists("0:/tdongle/rf/moved.txt"));
    static const char via_j[] = "tdmv1\nrf/r3.txt\nrf/R3.TXT\nrf/.r3.txt.tdmv\n";  /* case-only, cut after step 1 */
    assert(f_rename("0:/tdongle/rf/r3.txt", "0:/tdongle/rf/.r3.txt.tdmv") == FR_OK);
    plant("0:/tdongle/.tdongle.tdmv", (const uint8_t *)via_j, sizeof(via_j) - 1);
    end();
    card_return();
    card_lend();
    begin();
    assert(!exists("0:/tdongle/.tdongle.tdmv") && listed("rf", "R3.TXT", TD_FM_KIND_FILE, false) &&
           content_is("rf/R3.TXT", a, 1500) && !exists("0:/tdongle/rf/.r3.txt.tdmv"));
    plant("0:/tdongle/.tdongle.tdmv", (const uint8_t *)"garbage", 7);
    end();
    card_return();
    card_lend();
    begin();
    assert(!exists("0:/tdongle/.tdongle.tdmv"));
    static const char *const rm[] = {"rf/r1.txt", "rf/r2.txt", "rf/R3.TXT", "rf/r5.txt", "rf/r6.txt", "rf/r7.txt",
                                     "rf/set/a.txt", "rf/set/b.txt", "rf/set", "rf/lk.img", "rf"};
    for (unsigned i = 0; i < sizeof(rm) / sizeof(rm[0]); i++) { OK(td_fm_remove(rm[i], NULL, &w, &hidden)); }
    end();
    free(a);
    free(b);
    printf("  roll-forward: .tdok placed, .tdold removed / given back, partial and ambiguous kept and listed (p/k), "
           "groups a lock covers left as they are (list, up_begin), abort keeps the user's file; move journals done / "
           "not started / case-only step 2 / malformed\n");
}

static void test_read_sum_df(void)
{
    size_t n = 200 * 1024 + 7;
    uint8_t *data = pattern(n, 31), d[32], got_d[32], buf[16384];
    size_t got;
    uint64_t size, hashed, fb, tb;
    uint32_t id;
    unsigned pct, calls = 0, sum_calls;
    bool done = false;
    begin();
    UPLOAD_OK("docs/sum.bin", data, n, false, NULL);
    sha(data, n, d);
    td_fm_entry_t e;
    OK(td_fm_stat("docs/sum.bin", &e, &w));
    OK(td_fm_read("docs/sum.bin", 1000, buf, sizeof(buf), &got, &size, &id, NULL, &w));
    assert(got == sizeof(buf) && size == n && id == e.fclust && !memcmp(buf, data + 1000, got));
    OK(td_fm_read("docs/sum.bin", n - 5, buf, sizeof(buf), &got, &size, &id, NULL, &w));
    assert(got == 5 && !memcmp(buf, data + n - 5, 5));
    OK(td_fm_read("docs/sum.bin", n, buf, 10, &got, &size, &id, NULL, &w));
    assert(got == 0);
    CHECK(td_fm_read("docs/sum.bin", n + 1, buf, 10, &got, &size, &id, NULL, &w), TD_FM_WHY_OFFSET);
    CHECK(td_fm_read("docs", 0, buf, 10, &got, &size, &id, NULL, &w), TD_FM_WHY_NOT_FOUND);
    s_step_us = 400000;  /* 400 ms per clock reading: the 1 s read budget stops after three 4 KiB chunks */
    OK(td_fm_read("docs/sum.bin", 0, buf, sizeof(buf), &got, &size, &id, NULL, &w));
    assert(got > 0 && got < sizeof(buf) && !memcmp(buf, data, got));
    s_step_us = 1000;
    while (!done) {
        OK(td_fm_sum("docs/sum.bin", 3, NULL, &hashed, &size, &done, got_d, &id, &w));
        calls++;
        if (calls == 2) {  /* another name restarts; then back */
            bool d2;
            uint8_t x[32];
            OK(td_fm_sum("docs/hello.txt", 300, NULL, &hashed, &size, &d2, x, &id, &w));
        }
    }
    assert(calls > 3 && !memcmp(got_d, d, 32) && size == n && id == e.fclust);
    sum_calls = calls;
    s_step_us = 1;
    calls = 0;
    for (done = false; !done; calls++) { OK(td_fm_df(1, &fb, &tb, &pct, &done, &w)); }
    s_step_us = 0;
    DWORD nfree;
    FATFS *fs;
    assert(f_getfree("0:", &nfree, &fs) == FR_OK);  /* FatFs's own full scan, for comparison */
    assert(fb == (uint64_t)nfree * fs->csize * 512U && tb == (uint64_t)(fs->n_fatent - 2) * fs->csize * 512U);
    assert(pct <= 100);
    OK(td_fm_df(300, &fb, &tb, &pct, &done, &w));  /* kept until something changes */
    assert(done);
    unsigned hidden;
    OK(td_fm_remove("docs/sum.bin", NULL, &w, &hidden));
    end();
    free(data);
    printf("  read (ranges, 1 s budget), sum (%u calls, restart on another name), df (%u calls) = f_getfree\n",
           sum_calls, calls);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    s_image = argv[1];
    td_fm_set_now_fn(fake_now);
    printf("test_fm %s (%s)\n", argv[1], argv[2]);
    test_window_and_marks();
    test_found_and_hrderr();
    test_names();
    test_uploads();
    test_full();
    test_listing();
    test_rename_remove();
    test_locks();
    test_roll_forward();
    test_read_sum_df();
    /* forget: the active upload ends, the session is settled */
    begin();
    uint32_t h;
    uint64_t have;
    bool verified;
    OK(td_fm_up_begin("docs/forgot.bin", 10, "00000000", false, NULL, &h, &have, &verified, &w));
    OK(td_fm_up_put(h, 0, (const uint8_t *)"abc", 3, &have, &w));
    end();
    td_fm_forget();
    td_fm_state_t st;
    td_fm_state(&st);
    assert(!st.upload_active && !st.holding);
    begin();
    const td_fm_entry_t *u = listed("docs", "forgot.bin", TD_FM_KIND_UPLOAD, false);
    assert(u && u->size == 3);
    unsigned removed;
    OK(td_fm_up_abort("docs/forgot.bin", &removed, &w));
    end();
    card_return();
    card_lend();
    begin();
    marks_t m = marks();
    assert(!m.dirty && !m.hrderr && m.fats_agree);
    end();
    card_return();
    printf("PASS fm %s %s: window, marks, names, uploads, full, listing, rename/remove, locks, roll-forward, "
           "read/sum/df, forget (%u card writes)\n", argv[2], argv[1], s_writes);
    return 0;
}
