/* The page file manager's storage side (td_fm.h): every card write of the normal build's file system goes through
 * here, inside td_store's write window, and only below 0:/tdongle.
 *
 * Uploads are atomic (README): the data goes to a temp ".<name>.<id8>.tdup" in the target's directory, f_sync'ed
 * every 4 KiB (the durable size is the resume point); commit hashes the temp read back from the card, renames it to
 * ".tdok", moves an existing target aside to ".tdold" (replace only), renames ".tdok" into place and unlinks ".tdold".
 * A reset anywhere in between is rolled forward by td_fm_list / td_fm_up_begin (unambiguous cases only), including
 * the window of a rename in which both names exist (ff.c f_rename_finish completes it without freeing clusters).
 * A move (td_fm_rename) is journalled in /tdongle/.tdongle.tdmv first, so a reset inside FatFs's rename (two names of
 * one object, the cross-link window) is completed at the next job; a case-only rename goes through a temp name so the
 * two names stay distinguishable.
 * Locks: identity by first cluster along the path (case- and Unicode-form-proof); an empty file has no cluster and is
 * identified by its directory and on-disk name (found through FatFs's own case-insensitive lookup). */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/sha256.h"
#include "ff.h"
#include "diskio.h"
#include "td_fm.h"
#include "td_store.h"
#include "td_store_priv.h"

/* ---- The why table (one table: wire key and ESP error code) ---- */

static const struct {
    const char *key;
    esp_err_t err;
} s_why[TD_FM_WHY_COUNT] = {
    [TD_FM_WHY_NONE]         = {"", ESP_OK},
    [TD_FM_WHY_MOUNTED]      = {"mounted", ESP_ERR_NOT_ALLOWED},
    [TD_FM_WHY_ANSWER]       = {"answer", ESP_ERR_NOT_ALLOWED},
    [TD_FM_WHY_BUSY]         = {"busy", ESP_ERR_INVALID_STATE},
    [TD_FM_WHY_FIRMWARE_DIR] = {"firmware-dir", ESP_ERR_NOT_ALLOWED},
    [TD_FM_WHY_EXISTS]       = {"exists", ESP_ERR_INVALID_STATE},
    [TD_FM_WHY_NOT_FOUND]    = {"not-found", ESP_ERR_NOT_FOUND},
    [TD_FM_WHY_NOT_EMPTY]    = {"not-empty", ESP_ERR_INVALID_STATE},
    [TD_FM_WHY_INTO_ITSELF]  = {"into-itself", ESP_ERR_INVALID_ARG},
    [TD_FM_WHY_NAME]         = {"name", ESP_ERR_INVALID_ARG},
    [TD_FM_WHY_LONG]         = {"long", ESP_ERR_INVALID_ARG},
    [TD_FM_WHY_HIDDEN]       = {"hidden", ESP_ERR_INVALID_ARG},
    [TD_FM_WHY_PATH]         = {"path", ESP_ERR_INVALID_ARG},
    [TD_FM_WHY_NO_CWD]       = {"no-cwd", ESP_ERR_INVALID_STATE},
    [TD_FM_WHY_FULL]         = {"full", ESP_ERR_NO_MEM},
    [TD_FM_WHY_OFFSET]       = {"offset", ESP_ERR_INVALID_ARG},
    [TD_FM_WHY_HANDLE]       = {"handle", ESP_ERR_INVALID_ARG},
    [TD_FM_WHY_SIZE]         = {"size", ESP_ERR_INVALID_SIZE},
    [TD_FM_WHY_MISMATCH]     = {"mismatch", ESP_ERR_INVALID_CRC},
    [TD_FM_WHY_READER]       = {"reader", ESP_ERR_NOT_ALLOWED},
    [TD_FM_WHY_NOCARD]       = {"nocard", ESP_ERR_NOT_FOUND},
    [TD_FM_WHY_IO]           = {"io", ESP_FAIL},
};

const char *td_fm_why_key(td_fm_why_t why)
{
    return (unsigned)why < TD_FM_WHY_COUNT && s_why[why].key ? s_why[why].key : "";
}

esp_err_t td_fm_why_err(td_fm_why_t why)
{
    return (unsigned)why < TD_FM_WHY_COUNT ? s_why[why].err : ESP_FAIL;
}

/* ---- Name rules (spec §2; Microsoft "Naming Files, Paths, and Namespaces") ---- */

/* Well-formed UTF-8 (RFC 3629): no overlong form, no surrogate (U+D800..U+DFFF), nothing above U+10FFFF. */
static bool utf8_ok(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p, n;
        uint32_t cp, min;
        if (c < 0x80) { p++; continue; }
        if (c >= 0xc2 && c <= 0xdf) { n = 1; cp = c & 0x1f; min = 0x80; }
        else if (c >= 0xe0 && c <= 0xef) { n = 2; cp = c & 0x0f; min = 0x800; }
        else if (c >= 0xf0 && c <= 0xf4) { n = 3; cp = c & 0x07; min = 0x10000; }
        else { return false; }
        for (unsigned i = 1; i <= n; i++) {
            if ((p[i] & 0xc0) != 0x80) { return false; }
            cp = cp << 6 | (p[i] & 0x3f);
        }
        if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) { return false; }
        p += n + 1;
    }
    return true;
}

static char ascii_upper(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c; }

/* ASCII case-insensitive equality of the first n bytes of a with b (b upper case, n = strlen(b)). */
static bool ascii_prefix_ci(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (ascii_upper(a[i]) != b[i]) { return false; }
    }
    return true;
}

/* A Windows reserved device name, alone or followed by an extension ("nul.txt"): CON PRN AUX NUL COM1-9 LPT1-9. */
static bool reserved_name(const char *name)
{
    static const char *const three[] = {"CON", "PRN", "AUX", "NUL"};
    size_t base = strcspn(name, ".");
    for (unsigned i = 0; i < sizeof(three) / sizeof(three[0]); i++) {
        if (base == 3 && ascii_prefix_ci(name, three[i], 3)) { return true; }
    }
    return base == 4 && (ascii_prefix_ci(name, "COM", 3) || ascii_prefix_ci(name, "LPT", 3)) &&
           name[3] >= '1' && name[3] <= '9';
}

/* allow_hidden: a leading '.' is fine (addressing an existing entry); allow_reserved: a reserved device name is fine
 * (an existing entry another system created can still be stat'ed, read and removed, never created here). */
static td_fm_why_t name_check(const char *name, bool allow_hidden, bool allow_reserved)
{
    size_t len = strlen(name);
    if (len == 0) { return TD_FM_WHY_NAME; }
    if (len > TD_FM_NAME_MAX - 1U) { return TD_FM_WHY_LONG; }
    if (!utf8_ok(name)) { return TD_FM_WHY_NAME; }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f || strchr("\"*/:<>?\\|", c)) { return TD_FM_WHY_NAME; }
    }
    if (!strcmp(name, ".") || !strcmp(name, "..")) { return TD_FM_WHY_NAME; }
    if (name[0] == ' ' || name[len - 1] == ' ' || name[len - 1] == '.') { return TD_FM_WHY_NAME; }
    if (name[0] == '.' && !allow_hidden) { return TD_FM_WHY_HIDDEN; }
    if (!allow_reserved && reserved_name(name)) { return TD_FM_WHY_NAME; }
    return TD_FM_WHY_NONE;
}

bool td_fm_name_ok(const char *name, bool allow_hidden)
{
    return name && name_check(name, allow_hidden, false) == TD_FM_WHY_NONE;
}

#ifndef TD_RECOVERY_ONLY
/* ---- Paths ---- */

#define FM_ROOT "0:/tdongle"
#define FM_ROOT_LEN 10U
#define FM_FULL_MAX (FM_ROOT_LEN + 1U + TD_FM_PATH_MAX + 24U)  /* root + '/' + relative path + a temp suffix */
#define FM_CHUNK 4096U       /* staging/read unit: an upload is f_sync'ed every 4 KiB (its resume granularity) */
#define FM_READ_MS 1000U     /* td_fm_read stops after about this long */
#define FM_DEPTH_MAX 32U     /* directories below /tdongle a path may have */
#define FM_ROLL_MAX 16U      /* roll-forward actions one td_fm_list does at most */
#define FM_JOURNAL FM_ROOT "/.tdongle.tdmv"

/* A relative path: "" (only with allow_root) or names joined by single '/', each one addressable (hidden and
 * reserved names allowed: they may exist), the whole shorter than TD_FM_PATH_MAX. */
static td_fm_why_t path_check(const char *rel, bool allow_root)
{
    if (!rel) { return TD_FM_WHY_PATH; }
    size_t len = strlen(rel);
    if (len == 0) { return allow_root ? TD_FM_WHY_NONE : TD_FM_WHY_PATH; }
    if (len >= TD_FM_PATH_MAX || rel[0] == '/' || rel[len - 1] == '/') { return TD_FM_WHY_PATH; }
    unsigned depth = 0;
    for (const char *p = rel; *p;) {
        size_t n = strcspn(p, "/");
        char comp[TD_FM_NAME_MAX];
        if (n == 0) { return TD_FM_WHY_PATH; }
        if (n >= sizeof(comp)) { return TD_FM_WHY_LONG; }
        memcpy(comp, p, n);
        comp[n] = '\0';
        td_fm_why_t w = name_check(comp, true, true);
        if (w != TD_FM_WHY_NONE) { return w; }
        if (++depth > FM_DEPTH_MAX + 1U) { return TD_FM_WHY_PATH; }
        p += n;
        if (*p == '/') { p++; }
    }
    return TD_FM_WHY_NONE;
}

static const char *last_name(const char *rel)
{
    const char *s = strrchr(rel, '/');
    return s ? s + 1 : rel;
}

/* The directory part of rel ("" for a name in /tdongle). */
static void parent_of(const char *rel, char out[TD_FM_PATH_MAX])
{
    const char *s = strrchr(rel, '/');
    size_t n = s ? (size_t)(s - rel) : 0;
    memcpy(out, rel, n);
    out[n] = '\0';
}

/* Bounded string building (truncates, always terminates). The lengths are validated before (path_check, name rules),
 * so nothing is ever cut; these only keep the compiler's -Wformat-truncation analysis out of the picture. */
static void str_cat(char *dst, size_t n, const char *src, size_t len)
{
    size_t at = strnlen(dst, n - 1);
    if (len > n - 1 - at) { len = n - 1 - at; }
    memcpy(dst + at, src, len);
    dst[at + len] = '\0';
}

static void str_set(char *dst, size_t n, const char *src)
{
    dst[0] = '\0';
    str_cat(dst, n, src, strlen(src));
}

/* "0:/tdongle", "0:/tdongle/<dir>", and with a name "0:/tdongle[/<dir>]/<name>". Lengths are validated before. */
static void full_path(char out[FM_FULL_MAX], const char *dir, const char *name)
{
    str_set(out, FM_FULL_MAX, FM_ROOT);
    if (dir[0]) {
        str_cat(out, FM_FULL_MAX, "/", 1);
        str_cat(out, FM_FULL_MAX, dir, strlen(dir));
    }
    if (name) {
        str_cat(out, FM_FULL_MAX, "/", 1);
        str_cat(out, FM_FULL_MAX, name, strlen(name));
    }
}

/* ---- Temp names ---- */

typedef enum { FM_T_NONE, FM_T_UP, FM_T_OK, FM_T_OLD, FM_T_MV } fm_temp_t;
static const char *const s_temp_ext[] = {[FM_T_UP] = ".tdup", [FM_T_OK] = ".tdok", [FM_T_OLD] = ".tdold",
                                         [FM_T_MV] = ".tdmv"};

static bool id8_ok(const char *id8)
{
    for (unsigned i = 0; i < 8; i++) {
        if (!((id8[i] >= '0' && id8[i] <= '9') || (id8[i] >= 'a' && id8[i] <= 'f'))) { return false; }
    }
    return id8[8] == '\0';
}

/* ".<target>.<id8>.tdup|.tdok|.tdold" with a creatable target name and 8 lowercase hex digits; any ".*.tdmv" (the
 * move journal, the temp name of a case-only rename). Anything else is a name like any other. */
static fm_temp_t temp_parse(const char *fname, char target[TD_FM_NAME_MAX], char id8[9])
{
    size_t len = strlen(fname);
    if (fname[0] != '.') { return FM_T_NONE; }
    if (len > 5 && !strcmp(fname + len - 5, s_temp_ext[FM_T_MV])) { return FM_T_MV; }
    for (fm_temp_t k = FM_T_UP; k <= FM_T_OLD; k++) {
        size_t el = strlen(s_temp_ext[k]);
        if (len < 1 + 1 + 1 + 8 + el || strcmp(fname + len - el, s_temp_ext[k])) { continue; }
        const char *h = fname + len - el - 8;
        size_t tl = (size_t)(h - 1 - (fname + 1));
        if (h[-1] != '.' || tl == 0 || tl >= TD_FM_NAME_MAX) { return FM_T_NONE; }
        memcpy(id8, h, 8);
        id8[8] = '\0';
        memcpy(target, fname + 1, tl);
        target[tl] = '\0';
        return id8_ok(id8) && td_fm_name_ok(target, false) ? k : FM_T_NONE;
    }
    return FM_T_NONE;
}

static void temp_full(char out[FM_FULL_MAX], const char *dir, const char *target, const char *id8, fm_temp_t k)
{
    char t[TD_FM_NAME_MAX + 24];
    str_set(t, sizeof(t), ".");
    str_cat(t, sizeof(t), target, strlen(target));
    str_cat(t, sizeof(t), ".", 1);
    str_cat(t, sizeof(t), id8, strlen(id8));
    str_cat(t, sizeof(t), s_temp_ext[k], strlen(s_temp_ext[k]));
    full_path(out, dir, t);
}

/* ---- State (sole storage worker) ---- */

typedef struct {
    bool active, fil_open, hashing, verified, replace;
    uint32_t handle;
    char dir[TD_FM_PATH_MAX];   /* the target's directory, relative to /tdongle */
    char name[TD_FM_NAME_MAX];  /* the target name */
    char id8[9];
    uint64_t size, durable, hashed;
    uint32_t staged;            /* bytes in buf not yet on the card (they end at the next 4 KiB file offset) */
    WORD fil_mount;             /* FatFs mount id the open FIL belongs to */
    FIL fil;
    uint8_t *buf;               /* FM_CHUNK bytes while the upload is active */
    mbedtls_sha256_context sha;
} fm_upload_t;

static bool s_job;              /* inside td_fm_job_begin .. td_fm_job_end */
static FATFS *s_fs;             /* the borrowed mount, during a job */
static bool s_drop;             /* a card or FatFs error in this job: unmount at its end (FatFs starts afresh) */
static bool s_mount_known, s_journal_done;
static WORD s_mount_id;
static uint32_t s_next_handle;
static fm_upload_t s_up;
static struct {
    bool active;
    char rel[TD_FM_PATH_MAX];
    DWORD clust;
    uint64_t size, hashed;
    WORD fdate, ftime;
    mbedtls_sha256_context sha;
} s_sum;
static struct {
    bool valid, done;
    WORD mount;
    uint32_t next, free;        /* next: index (cluster - 2) of the next cluster to count */
} s_df;

static esp_err_t fail(td_fm_why_t *why, td_fm_why_t w)
{
    if (why) { *why = w; }
    return td_fm_why_err(w);
}

static esp_err_t ok(td_fm_why_t *why)
{
    return fail(why, TD_FM_WHY_NONE);
}

static td_fm_why_t fr_why(FRESULT fr)
{
    switch (fr) {
    case FR_OK: return TD_FM_WHY_NONE;
    case FR_NO_FILE:
    case FR_NO_PATH: return TD_FM_WHY_NOT_FOUND;
    case FR_EXIST: return TD_FM_WHY_EXISTS;
    case FR_DENIED: return TD_FM_WHY_FULL;          /* no free cluster or directory entry (callers refine) */
    case FR_LOCKED:
    case FR_TOO_MANY_OPEN_FILES: return TD_FM_WHY_BUSY;
    case FR_INVALID_NAME: return TD_FM_WHY_NAME;
    default: return TD_FM_WHY_IO;
    }
}

static esp_err_t fr_fail(td_fm_why_t *why, FRESULT fr)
{
    if (fr == FR_DISK_ERR || fr == FR_INT_ERR || fr == FR_NOT_READY || fr == FR_INVALID_OBJECT) { s_drop = true; }
    return fail(why, fr_why(fr));
}

/* ---- Resolving paths, identity, locks ---- */

typedef struct {
    bool exists, dir;
    BYTE attr;
    DWORD clust;                /* first cluster (0: an empty file) */
    DWORD parent;               /* first cluster of the containing directory */
    uint64_t size;
    WORD fdate, ftime;
    char name[TD_FM_NAME_MAX];  /* on-disk name of the last component ("" for /tdongle itself) */
    unsigned depth;             /* entries in anc */
    DWORD anc[FM_DEPTH_MAX + 2];/* /tdongle's cluster, then every directory down to the parent */
} fm_obj_t;

static void obj_fill(fm_obj_t *o, const FILINFO *info)
{
    o->exists = true;
    o->dir = (info->fattrib & AM_DIR) != 0;
    o->attr = info->fattrib;
    o->clust = info->fclust;
    o->size = info->fsize;
    o->fdate = info->fdate;
    o->ftime = info->ftime;
    str_set(o->name, sizeof(o->name), info->fname);
}

/* Resolve a validated relative path component by component. FR_OK with exists = false: only the last component is
 * missing (its parent is known). FR_NO_PATH: a directory on the way is missing or a file. */
static FRESULT fm_resolve(const char *rel, fm_obj_t *o)
{
    char full[FM_FULL_MAX];
    FILINFO info;
    memset(o, 0, sizeof(*o));
    FRESULT fr = f_stat(FM_ROOT, &info);
    if (fr != FR_OK) { return fr == FR_NO_FILE ? FR_NO_PATH : fr; }
    if (!(info.fattrib & AM_DIR)) { return FR_NO_PATH; }
    obj_fill(o, &info);
    o->name[0] = '\0';
    memcpy(full, FM_ROOT, FM_ROOT_LEN + 1U);
    size_t fl = FM_ROOT_LEN;
    for (const char *p = rel; *p;) {
        size_t n = strcspn(p, "/");
        if (!o->dir || o->depth >= FM_DEPTH_MAX + 1U) { return FR_NO_PATH; }
        o->parent = o->clust;
        o->anc[o->depth++] = o->clust;
        full[fl++] = '/';
        memcpy(full + fl, p, n);
        fl += n;
        full[fl] = '\0';
        p += n;
        bool last = *p == '\0';
        if (!last) { p++; }
        fr = f_stat(full, &info);
        if (fr == FR_NO_FILE && last) {
            o->exists = o->dir = false;
            o->clust = 0;
            o->size = 0;
            o->name[0] = '\0';
            str_cat(o->name, sizeof(o->name), full + fl - n, n);
            return FR_OK;
        }
        if (fr != FR_OK) { return fr == FR_NO_FILE ? FR_NO_PATH : fr; }
        obj_fill(o, &info);
    }
    return FR_OK;
}

static bool same_obj(const fm_obj_t *a, const fm_obj_t *b)
{
    if (!a->exists || !b->exists || a->dir != b->dir) { return false; }
    if (a->clust || b->clust) { return a->clust == b->clust; }
    return a->depth == b->depth && a->parent == b->parent && !strcmp(a->name, b->name);  /* two empty files */
}

/* Whether x lies inside the directory whose first cluster is dirclust (not the directory itself). */
static bool within(const fm_obj_t *x, DWORD dirclust)
{
    for (unsigned i = 0; dirclust && i < x->depth; i++) {
        if (x->anc[i] == dirclust) { return true; }
    }
    return false;
}

static bool is_temp_obj(const fm_obj_t *o)
{
    char t[TD_FM_NAME_MAX], id8[9];
    return o->exists && temp_parse(o->name, t, id8) != FM_T_NONE;
}

/* /tdongle itself and its images, answers, scripts and profiles (ASCII names: FatFs folds A-Z only). */
static bool firmware_dir(const fm_obj_t *t)
{
    static const char *const dirs[] = {"IMAGES", "ANSWERS", "SCRIPTS", "PROFILES"};
    if (t->exists && t->depth == 0) { return true; }
    if (!t->exists || !t->dir || t->depth != 1) { return false; }
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        if (strlen(t->name) == strlen(dirs[i]) && ascii_prefix_ci(t->name, dirs[i], strlen(dirs[i]))) { return true; }
    }
    return false;
}

typedef enum { FM_LK_READ, FM_LK_CHANGE, FM_LK_CREATE } fm_lk_t;

/* The first lock the operation breaks, checked inside the operation's own call. READ: reading t (deny_read locks).
 * CHANGE: writing, replacing, removing or moving t (and, for a directory, everything inside it). CREATE: creating
 * something in the directory t. A lock whose path does not exist protects nothing. */
static td_fm_why_t fm_locks(const td_fm_locks_t *locks, const fm_obj_t *t, fm_lk_t op)
{
    for (unsigned i = 0; locks && locks->items && i < locks->count; i++) {
        const td_fm_lock_t *l = &locks->items[i];
        fm_obj_t lo;
        if (!l->path || path_check(l->path, true) != TD_FM_WHY_NONE || fm_resolve(l->path, &lo) != FR_OK ||
            !lo.exists) {
            continue;
        }
        bool in_subtree = l->subtree && lo.dir && within(t, lo.clust);
        bool hit = false;
        switch (op) {
        case FM_LK_READ: hit = l->deny_read && (same_obj(t, &lo) || in_subtree); break;
        case FM_LK_CHANGE: hit = same_obj(t, &lo) || (t->dir && within(&lo, t->clust)) || in_subtree; break;
        case FM_LK_CREATE: hit = l->subtree && lo.dir && (same_obj(t, &lo) || in_subtree); break;
        }
        if (hit) { return l->why == TD_FM_WHY_ANSWER ? TD_FM_WHY_ANSWER : TD_FM_WHY_MOUNTED; }
    }
    return TD_FM_WHY_NONE;
}

/* ---- Roll-forward of interrupted commits, the move journal ---- */

typedef struct {
    bool exists, dir;
    BYTE attr;
    DWORD clust;
    uint64_t size;
} fm_ent_t;

static FRESULT fm_ent(const char *full, fm_ent_t *e)
{
    FILINFO info;
    memset(e, 0, sizeof(*e));
    FRESULT fr = f_stat(full, &info);
    if (fr == FR_NO_FILE) { return FR_OK; }
    if (fr != FR_OK) { return fr; }
    e->exists = true;
    e->dir = (info.fattrib & AM_DIR) != 0;
    e->attr = info.fattrib;
    e->clust = info.fclust;
    e->size = info.fsize;
    return FR_OK;
}

/* Two names of one object: the same nonzero first cluster (a rename a reset interrupted). */
static bool shares(const fm_ent_t *a, const fm_ent_t *b)
{
    return a->exists && b->exists && a->clust && a->clust == b->clust && a->dir == b->dir;
}

/* f_unlink, clearing AM_RDO first: removing is what the user (or the commit) asked for. */
static FRESULT unlink_file(const char *full)
{
    FRESULT fr = f_unlink(full);
    if (fr == FR_DENIED) {
        fm_ent_t e;
        if (fm_ent(full, &e) == FR_OK && e.exists && !e.dir && (e.attr & AM_RDO) &&
            f_chmod(full, 0, AM_RDO) == FR_OK) {
            fr = f_unlink(full);
        }
    }
    return fr;
}

/* The modified time of a file: local seconds (> 0) or the session clock (FAT date/time, td_store_fat_time). Its own
 * frame: FILINFO is large and f_utime only reads fdate/ftime. */
static __attribute__((noinline)) FRESULT fm_utime(const char *full, int64_t mtime_local)
{
    FILINFO t;
    DWORD ft = td_store_fat_time(mtime_local);
    memset(&t, 0, sizeof(t));
    t.fdate = (WORD)(ft >> 16);
    t.ftime = (WORD)ft;
    return f_utime(full, &t);
}

typedef enum { FM_ROLL, FM_ROLL_DRY, FM_ABORT } fm_roll_t;

/* The temp group (dir, name, id8): target T, .tdup U, .tdok K, .tdold O. One rule applies per step until none does.
 * FM_ROLL (README, "roll forward", unambiguous cases only):
 *   U and K one object -> finish U->K;   K and T one object -> finish K->T;   O and T one object -> finish T->O
 *   (the commit's own renames, completed without freeing clusters, f_rename_finish);
 *   K with T missing -> rename K->T;   O with T present -> unlink O (their clusters differ now);
 *   O alone (no T, no K) -> rename O->T (back);   anything else stays (and is listed).
 * FM_ROLL_DRY only says whether a rule applies (*changed). FM_ABORT never places an upload and keeps the user's file:
 *   U and K one object -> forget U;   K and T one -> forget K;   O and T one -> forget O;   O with T missing -> rename
 *   O->T (the replaced file comes back); then U, K and O (now the replaced version only) are unlinked.
 * A directory under the target name: nothing is unambiguous, nothing is done. *removed counts temp entries removed. */
static FRESULT fm_roll_group(const char *dir, const char *name, const char *id8, fm_roll_t mode, bool *changed,
                             unsigned *removed)
{
    char pt[FM_FULL_MAX], pu[FM_FULL_MAX], pk[FM_FULL_MAX], po[FM_FULL_MAX];
    full_path(pt, dir, name);
    temp_full(pu, dir, name, id8, FM_T_UP);
    temp_full(pk, dir, name, id8, FM_T_OK);
    temp_full(po, dir, name, id8, FM_T_OLD);
    for (unsigned step = 0; step < 8; step++) {
        fm_ent_t t, u, k, o;
        FRESULT fr = fm_ent(pt, &t);
        if (fr == FR_OK) { fr = fm_ent(pu, &u); }
        if (fr == FR_OK) { fr = fm_ent(pk, &k); }
        if (fr == FR_OK) { fr = fm_ent(po, &o); }
        if (fr != FR_OK || (t.exists && t.dir)) { return fr; }
        const char *a = NULL, *b = NULL;
        enum { NOTHING, FINISH, RENAME, UNLINK } act = NOTHING;
        if (shares(&u, &k)) { act = FINISH; a = pu; b = pk; }
        else if (shares(&k, &t)) { act = FINISH; a = pk; b = pt; }
        else if (shares(&o, &t)) { act = FINISH; a = mode == FM_ABORT ? po : pt; b = mode == FM_ABORT ? pt : po; }
        else if (mode != FM_ABORT) {
            if (k.exists && !t.exists) { act = RENAME; a = pk; b = pt; }
            else if (o.exists && t.exists) { act = UNLINK; a = po; }
            else if (o.exists && !k.exists) { act = RENAME; a = po; b = pt; }
        } else {
            if (o.exists && !t.exists) { act = RENAME; a = po; b = pt; }
            else if (u.exists) { act = UNLINK; a = pu; }
            else if (k.exists) { act = UNLINK; a = pk; }
            else if (o.exists) { act = UNLINK; a = po; }
        }
        if (act == NOTHING) { return FR_OK; }
        if (changed) { *changed = true; }
        if (mode == FM_ROLL_DRY) { return FR_OK; }
        fr = act == FINISH ? f_rename_finish(a, b) : act == RENAME ? f_rename(a, b) : unlink_file(a);
        if (fr != FR_OK) { return fr; }
        if (removed && (act == UNLINK || (act == FINISH && a != pt))) { (*removed)++; }
        s_df.valid = false;
    }
    return FR_OK;
}

/* Whether a lock covers what rolling the group (dir, name) forward would touch, by the identity rule the operations
 * use (fm_locks): the directory (every roll-forward action creates, renames or unlinks in it: refused inside a subtree
 * lock) or the target (renamed aside, replaced or given back: refused for a locked file). An error while checking
 * counts as locked: the temps then stay as they are, and are listed. */
static bool group_locked(const char *dir, const char *name, const td_fm_locks_t *locks)
{
    char rel[TD_FM_PATH_MAX + TD_FM_NAME_MAX];
    fm_obj_t o;
    if (!locks || !locks->items || !locks->count) { return false; }
    if (fm_resolve(dir, &o) != FR_OK || !o.exists || fm_locks(locks, &o, FM_LK_CREATE) != TD_FM_WHY_NONE) {
        return true;
    }
    str_set(rel, sizeof(rel), dir);
    if (dir[0]) { str_cat(rel, sizeof(rel), "/", 1); }
    str_cat(rel, sizeof(rel), name, strlen(name));
    if (fm_resolve(rel, &o) != FR_OK) { return true; }
    return o.exists && fm_locks(locks, &o, FM_LK_CHANGE) != TD_FM_WHY_NONE;
}

/* Roll every temp group of a directory forward: scan it (read-only checks while it is open), act on the first group a
 * rule applies to with the directory closed, scan again; at most FM_ROLL_MAX actions per call. A group that cannot be
 * acted on now (FR_LOCKED: the active upload's open file) or that a lock covers (group_locked: a presented image or
 * answer set) stays as it is, and is listed. */
static FRESULT fm_roll_dir(const char *dir, const td_fm_locks_t *locks)
{
    char dfull[FM_FULL_MAX];
    full_path(dfull, dir, NULL);
    for (unsigned n = 0; n < FM_ROLL_MAX; n++) {
        FF_DIR dp;
        FILINFO info;
        char name[TD_FM_NAME_MAX], id8[9];
        bool found = false;
        FRESULT fr = f_opendir(&dp, dfull);
        if (fr != FR_OK) { return fr; }
        while ((fr = f_readdir(&dp, &info)) == FR_OK && info.fname[0]) {
            fm_temp_t k = temp_parse(info.fname, name, id8);
            if (k == FM_T_NONE || k == FM_T_MV) { continue; }
            fr = fm_roll_group(dir, name, id8, FM_ROLL_DRY, &found, NULL);
            if (fr == FR_OK && found && group_locked(dir, name, locks)) { found = false; }  /* left as it is */
            if (fr != FR_OK || found) { break; }
        }
        FRESULT cfr = f_closedir(&dp);
        if (fr == FR_OK) { fr = cfr; }
        if (fr != FR_OK) { return fr; }
        if (!found) { return FR_OK; }
        fr = fm_roll_group(dir, name, id8, FM_ROLL, NULL, NULL);
        if (fr == FR_LOCKED) { return FR_OK; }
        if (fr != FR_OK) { return fr; }
    }
    return FR_OK;
}

/* The journal of a move, written (and closed, so durable) before FatFs's rename starts:
 *   "tdmv1\n<from>\n<to>\n<via>\n"   paths relative to /tdongle; via: the temp name of a case-only rename, or empty. */
static FRESULT journal_write(const char *from, const char *to, const char *via)
{
    FIL f;
    FRESULT fr = f_open(&f, FM_JOURNAL, FA_WRITE | FA_CREATE_ALWAYS);
    if (fr != FR_OK) { return fr; }
    const char *parts[] = {"tdmv1\n", from, "\n", to, "\n", via, "\n"};
    for (unsigned i = 0; fr == FR_OK && i < sizeof(parts) / sizeof(parts[0]); i++) {
        UINT len = (UINT)strlen(parts[i]), bw = 0;
        fr = f_write(&f, parts[i], len, &bw);
        if (fr == FR_OK && bw != len) { fr = FR_DENIED; }  /* card full */
    }
    FRESULT cfr = f_close(&f);
    if (fr == FR_OK) { fr = cfr; }
    if (fr != FR_OK) { (void)f_unlink(FM_JOURNAL); }
    return fr;
}

/* One step a -> b of a journalled move after a reset. Returns true when the next step may follow. */
static FRESULT journal_step(const char *a_rel, const char *b_rel, bool roll_forward, bool *next)
{
    char a[FM_FULL_MAX], b[FM_FULL_MAX];
    fm_ent_t ea, eb;
    *next = false;
    full_path(a, a_rel, NULL);
    full_path(b, b_rel, NULL);
    FRESULT fr = fm_ent(a, &ea);
    if (fr == FR_OK) { fr = fm_ent(b, &eb); }
    if (fr != FR_OK) { return fr; }
    if (ea.exists && eb.exists) {
        /* Both names: one object (the rename's window), finished; two empty files are one object only here, where b
         * did not exist when the move started (a move never overwrites) */
        bool one = shares(&ea, &eb) || (!ea.clust && !eb.clust && !ea.dir && !eb.dir && !ea.size && !eb.size);
        if (!one) { return FR_OK; }
        fr = f_rename_finish(a, b);
        *next = fr == FR_OK;
        return fr;
    }
    if (ea.exists && roll_forward) {  /* the temp name of a case-only rename: complete its second step */
        fr = f_rename(a, b);
        *next = fr == FR_OK;
        return fr;
    }
    *next = !ea.exists && eb.exists;  /* done; or never started / nothing there: the state stays */
    return FR_OK;
}

/* The first job after a mount: a journal left by a reset is completed (unambiguous cases only) and removed. A journal
 * that is incomplete or malformed was written before its rename started: it is just removed. */
static FRESULT journal_recover(void)
{
    FIL f;
    FRESULT fr = f_open(&f, FM_JOURNAL, FA_READ);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) { return FR_OK; }  /* no journal (or no /tdongle at all) */
    if (fr != FR_OK) { return fr; }
    size_t max = 6U + 3U * TD_FM_PATH_MAX + 3U;
    char *text = malloc(max + 1U);
    UINT got = 0;
    if (!text) {
        f_close(&f);
        return FR_NOT_ENOUGH_CORE;
    }
    if (f_size(&f) <= max) { fr = f_read(&f, text, (UINT)f_size(&f), &got); }
    FRESULT cfr = f_close(&f);
    if (fr == FR_OK) { fr = cfr; }
    text[got] = '\0';
    char *line[4] = {NULL, NULL, NULL, NULL};
    char *p = text;
    unsigned lines = 0;
    while (fr == FR_OK && lines < 4 && *p) {
        char *nl = strchr(p, '\n');
        if (!nl) { break; }
        *nl = '\0';
        line[lines++] = p;
        p = nl + 1;
    }
    if (fr == FR_OK && lines == 4 && !strcmp(line[0], "tdmv1") && !*p &&
        path_check(line[1], false) == TD_FM_WHY_NONE && path_check(line[2], false) == TD_FM_WHY_NONE &&
        (!line[3][0] || path_check(line[3], false) == TD_FM_WHY_NONE)) {
        bool next = false;
        if (line[3][0]) {
            fr = journal_step(line[1], line[3], false, &next);
            if (fr == FR_OK && next) { fr = journal_step(line[3], line[2], true, &next); }
        } else {
            fr = journal_step(line[1], line[2], false, &next);
        }
    }
    free(text);
    if (fr == FR_OK) { fr = f_unlink(FM_JOURNAL); }
    if (fr == FR_OK) { s_df.valid = false; }
    return fr;
}

/* ---- Jobs, settle, state ---- */

static void up_close(void)
{
    if (s_up.fil_open) {
        s_up.fil_open = false;
        if (f_close(&s_up.fil) != FR_OK) { s_drop = true; }  /* the open-object entry may leak: remount */
    }
}

/* The upload ends: file closed, RAM freed, handle invalid. The temp stays on the card. */
static void up_end(void)
{
    if (s_job) { up_close(); }
    s_up.fil_open = false;
    if (s_up.hashing) { mbedtls_sha256_free(&s_up.sha); }
    free(s_up.buf);
    memset(&s_up, 0, sizeof(s_up));
}

esp_err_t td_fm_job_begin(td_fm_why_t *why)
{
    FATFS *fs = NULL;
    FRESULT fr = FR_OK;
    if (s_job) { return fail(why, TD_FM_WHY_BUSY); }
    esp_err_t err = td_store_fm_open(&fs, &fr);
    if (err == ESP_ERR_INVALID_STATE && fr == FR_OK) { return fail(why, TD_FM_WHY_NOCARD); }
    if (err != ESP_OK) { return fail(why, TD_FM_WHY_IO); }
    s_job = true;
    s_fs = fs;
    s_drop = false;
    if (!s_mount_known || fs->id != s_mount_id) {  /* a new mount: the open FIL died with the old one */
        s_mount_known = true;
        s_mount_id = fs->id;
        s_journal_done = false;
        s_up.fil_open = false;
        s_df.valid = false;
    }
    if (!s_journal_done) {
        fr = journal_recover();
        if (fr != FR_OK) {
            err = fr_fail(why, fr);
            td_fm_job_end();
            return err;
        }
        s_journal_done = true;
    }
    return ok(why);
}

void td_fm_job_end(void)
{
    if (!s_job) { return; }
    /* Never leave a dirty FatFs window behind a closed write window (every operation ends synced; this is a guard):
     * drop the mount instead, as after a card error. */
    bool drop = s_drop || (s_fs && s_fs->wflag);
    if (drop && s_fs && s_fs->vioerr == 1) {
        (void)f_hold(FM_ROOT, 2);  /* a card I/O error: HrdErrBit / MediaFailure recorded before the mount goes */
    }
    if (drop) {
        s_up.fil_open = false;
        s_mount_known = false;
    }
    td_store_fm_close(drop);
    s_job = false;
    s_fs = NULL;
}

static esp_err_t up_flush(td_fm_why_t *why);

esp_err_t td_fm_settle(void)
{
    td_fm_why_t why = TD_FM_WHY_NONE;
    bool own = !s_job;
    if (own) {
        if (!td_store_fm_mounted()) {  /* nothing on a card to settle: the upload ends all the same */
            up_end();
            return ESP_OK;
        }
        esp_err_t err = td_fm_job_begin(&why);
        if (err != ESP_OK) { return err; }
    }
    esp_err_t err = ESP_OK;
    if (s_up.active) {
        err = up_flush(&why);
        up_end();
    }
    FRESULT fr = f_hold(FM_ROOT, 0);
    if (fr != FR_OK) {
        esp_err_t e = fr_fail(&why, fr);
        if (err == ESP_OK) { err = e; }
    }
    if (own) { td_fm_job_end(); }
    return err;
}

void td_fm_forget(void)
{
    if (td_store_fm_mounted()) { (void)td_fm_settle(); }
    up_end();
    if (s_sum.active) { mbedtls_sha256_free(&s_sum.sha); }
    memset(&s_sum, 0, sizeof(s_sum));
    memset(&s_df, 0, sizeof(s_df));
    s_mount_known = false;
    s_journal_done = false;
}

void td_fm_state(td_fm_state_t *out)
{
    memset(out, 0, sizeof(*out));
    FATFS *fs = td_store_fm_fs();
    out->mounted = td_store_fm_mounted();
    if (out->mounted && fs) {
        out->fs_type = fs->fs_type;
        out->dirty_found = fs->vfound != 0;
        out->holding = fs->vmark || fs->vhold;
    }
    out->upload_active = s_up.active;
    if (s_up.active) {
        out->upload_handle = s_up.handle;
        out->upload_have = s_up.durable + s_up.staged;
        out->upload_size = s_up.size;
        memcpy(out->upload_name, s_up.name, sizeof(out->upload_name));
    }
}

void td_fm_set_clock(int64_t local_seconds, int64_t now_us)
{
    td_store_clock_set(local_seconds, now_us);
}

void td_fm_set_now_fn(int64_t (*now_us)(void))
{
    td_store_set_now_fn(now_us);
}

static bool budget_left(int64_t start_us, uint32_t budget_ms)
{
    return td_store_now_us() - start_us < (int64_t)budget_ms * 1000;
}

/* ---- Upload ---- */

static FRESULT up_open(void)
{
    char p[FM_FULL_MAX];
    if (s_up.fil_open && s_up.fil_mount == s_fs->id) { return FR_OK; }
    s_up.fil_open = false;
    temp_full(p, s_up.dir, s_up.name, s_up.id8, s_up.verified ? FM_T_OK : FM_T_UP);
    FRESULT fr = f_open(&s_up.fil, p, s_up.verified ? FA_READ : FA_READ | FA_WRITE | FA_OPEN_EXISTING);
    if (fr == FR_OK) {
        s_up.fil_open = true;
        s_up.fil_mount = s_fs->id;
    }
    return fr;
}

/* Write the staged bytes and f_sync: afterwards they are durable (the resume point). A short write is a full card:
 * what fit stays (synced), the rest is dropped and the client resends from have. */
static esp_err_t up_flush(td_fm_why_t *why)
{
    UINT bw = 0;
    if (!s_up.staged) { return ok(why); }
    FRESULT fr = up_open();
    if (fr != FR_OK) {
        s_up.staged = 0;
        return fr_fail(why, fr);
    }
    if (f_size(&s_up.fil) != s_up.durable) {  /* the card no longer holds what this upload wrote: resync */
        s_up.durable = f_size(&s_up.fil) <= s_up.size ? f_size(&s_up.fil) : 0;
        s_up.staged = 0;
        return fail(why, TD_FM_WHY_OFFSET);
    }
    fr = f_lseek(&s_up.fil, (FSIZE_t)s_up.durable);
    if (fr == FR_OK) { fr = f_write(&s_up.fil, s_up.buf, s_up.staged, &bw); }
    FRESULT sfr = f_sync(&s_up.fil);
    if (fr == FR_OK) { fr = sfr; }
    uint32_t staged = s_up.staged;
    s_up.staged = 0;
    s_df.valid = false;
    if (fr != FR_OK) {
        up_close();
        return fr_fail(why, fr);
    }
    s_up.durable += bw;
    return bw < staged ? fail(why, TD_FM_WHY_FULL) : ok(why);
}

esp_err_t td_fm_up_begin(const char *path, uint64_t size, const char id8[9], bool replace,
                         const td_fm_locks_t *locks, uint32_t *handle, uint64_t *have, bool *verified,
                         td_fm_why_t *why)
{
    char dir[TD_FM_PATH_MAX], p[FM_FULL_MAX];
    fm_obj_t o;
    fm_ent_t e;
    *handle = 0;
    *have = 0;
    *verified = false;
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    td_fm_why_t w = path_check(path, false);
    if (w == TD_FM_WHY_NONE) { w = name_check(last_name(path), false, false); }
    if (w != TD_FM_WHY_NONE) { return fail(why, w); }
    if (!id8 || !id8_ok(id8)) { return fail(why, TD_FM_WHY_NAME); }
    if (s_fs->fs_type != FS_EXFAT && size > 0xFFFFFFFFULL) { return fail(why, TD_FM_WHY_SIZE); }  /* FAT: < 4 GiB */
    parent_of(path, dir);
    const char *name = last_name(path);
    if (s_up.active) {
        if (strcmp(s_up.dir, dir) || strcmp(s_up.name, name) || strcmp(s_up.id8, id8)) {
            return fail(why, TD_FM_WHY_BUSY);  /* one upload at a time: td_fm_state names it */
        }
        if (size != s_up.size) { return fail(why, TD_FM_WHY_SIZE); }
        (void)up_flush(why);  /* the same upload again (a reconnect): resume from what is durable */
        up_end();
    }
    FRESULT fr = fm_resolve(dir, &o);
    if (fr != FR_OK) { return fr_fail(why, fr); }
    if (!o.exists || !o.dir) { return fail(why, TD_FM_WHY_NOT_FOUND); }
    if ((w = fm_locks(locks, &o, FM_LK_CREATE)) != TD_FM_WHY_NONE) { return fail(why, w); }
    fr = group_locked(dir, name, locks) ? FR_OK : fm_roll_group(dir, name, id8, FM_ROLL, NULL, NULL);
    if (fr == FR_OK) { fr = fm_resolve(path, &o); }
    if (fr != FR_OK) { return fr_fail(why, fr); }
    if (o.exists && (o.dir || !replace)) { return fail(why, TD_FM_WHY_EXISTS); }
    if (o.exists && (w = fm_locks(locks, &o, FM_LK_CHANGE)) != TD_FM_WHY_NONE) { return fail(why, w); }
    temp_full(p, dir, name, id8, FM_T_OK);
    fr = fm_ent(p, &e);
    bool tdok = fr == FR_OK && e.exists && !e.dir;
    if (fr == FR_OK && !tdok) {
        temp_full(p, dir, name, id8, FM_T_UP);
        fr = fm_ent(p, &e);
    }
    if (fr != FR_OK) { return fr_fail(why, fr); }
    if (e.exists && (e.dir || (tdok ? e.size != size : e.size > size))) { return fail(why, TD_FM_WHY_SIZE); }
    uint8_t *buf = malloc(FM_CHUNK);
    if (!buf) { return fail(why, TD_FM_WHY_BUSY); }
    memset(&s_up, 0, sizeof(s_up));
    s_up.buf = buf;
    str_set(s_up.dir, sizeof(s_up.dir), dir);
    str_set(s_up.name, sizeof(s_up.name), name);
    memcpy(s_up.id8, id8, 9);
    s_up.size = size;
    s_up.replace = replace;
    s_up.verified = tdok;
    s_up.durable = e.exists ? e.size : 0;
    if (!e.exists) {  /* a new temp: created empty, durable size 0 */
        fr = f_open(&s_up.fil, p, FA_READ | FA_WRITE | FA_CREATE_NEW);
        if (fr == FR_OK) {
            s_up.fil_open = true;
            s_up.fil_mount = s_fs->id;
            fr = f_sync(&s_up.fil);  /* f_open leaves the new entry in FatFs's window: written before the job ends */
        }
        if (fr != FR_OK) {
            up_close();
            free(buf);
            memset(&s_up, 0, sizeof(s_up));
            return fr == FR_DENIED ? fail(why, TD_FM_WHY_FULL) : fr_fail(why, fr);
        }
        s_df.valid = false;
    }
    if (++s_next_handle == 0) { ++s_next_handle; }
    s_up.handle = s_next_handle;
    s_up.active = true;
    *handle = s_up.handle;
    *have = s_up.durable;
    *verified = s_up.verified;
    return ok(why);
}

esp_err_t td_fm_up_put(uint32_t handle, uint64_t off, const uint8_t *data, size_t len, uint64_t *have,
                       td_fm_why_t *why)
{
    *have = s_up.active ? s_up.durable + s_up.staged : 0;
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    if (!s_up.active || handle != s_up.handle) { return fail(why, TD_FM_WHY_HANDLE); }
    if (off != *have) { return fail(why, TD_FM_WHY_OFFSET); }
    if (len > s_up.size - *have || (len && (s_up.verified || s_up.hashing))) { return fail(why, TD_FM_WHY_SIZE); }
    while (len) {
        uint32_t limit = FM_CHUNK - (uint32_t)(s_up.durable % FM_CHUNK);  /* the chunk ends at a 4 KiB offset */
        uint32_t take = limit - s_up.staged;
        if (take > len) { take = (uint32_t)len; }
        memcpy(s_up.buf + s_up.staged, data, take);
        s_up.staged += take;
        data += take;
        len -= take;
        if (s_up.staged == limit || s_up.durable + s_up.staged == s_up.size) {
            esp_err_t err = up_flush(why);
            if (err != ESP_OK) {
                *have = s_up.durable + s_up.staged;
                return err;
            }
        }
    }
    *have = s_up.durable + s_up.staged;
    return ok(why);
}

/* The commit's renames, under the hold (README "Atomic upload"): .tdup -> .tdok, the modified time, target ->
 * .tdold (replace only), .tdok -> target, unlink .tdold unless it still is the target's object. A reset between
 * any two of them is rolled forward later; an error leaves the temps for the same roll-forward. */
static esp_err_t up_place(int64_t mtime_local, const td_fm_locks_t *locks, td_fm_why_t *why)
{
    char a[FM_FULL_MAX], b[FM_FULL_MAX], rel[TD_FM_PATH_MAX + TD_FM_NAME_MAX];
    fm_obj_t o;
    up_close();
    FRESULT fr = f_hold(FM_ROOT, 1);
    if (fr == FR_OK) { fr = fm_resolve(s_up.dir, &o); }
    if (fr != FR_OK) { return fr_fail(why, fr); }
    td_fm_why_t w = (!o.exists || !o.dir) ? TD_FM_WHY_NOT_FOUND : fm_locks(locks, &o, FM_LK_CREATE);
    if (w != TD_FM_WHY_NONE) { return fail(why, w); }
    temp_full(b, s_up.dir, s_up.name, s_up.id8, FM_T_OK);
    if (!s_up.verified) {
        temp_full(a, s_up.dir, s_up.name, s_up.id8, FM_T_UP);
        if ((fr = f_rename(a, b)) != FR_OK) { return fr_fail(why, fr); }
        s_up.verified = true;
    }
    if ((fr = fm_utime(b, mtime_local)) != FR_OK) { return fr_fail(why, fr); }
    str_set(rel, sizeof(rel), s_up.dir);
    if (s_up.dir[0]) { str_cat(rel, sizeof(rel), "/", 1); }
    str_cat(rel, sizeof(rel), s_up.name, strlen(s_up.name));
    if ((fr = fm_resolve(rel, &o)) != FR_OK) { return fr_fail(why, fr); }
    bool had_old = o.exists;
    if (o.exists) {
        if (o.dir || !s_up.replace) { return fail(why, TD_FM_WHY_EXISTS); }
        if ((w = fm_locks(locks, &o, FM_LK_CHANGE)) != TD_FM_WHY_NONE) { return fail(why, w); }
        full_path(a, s_up.dir, s_up.name);
        temp_full(b, s_up.dir, s_up.name, s_up.id8, FM_T_OLD);
        if ((fr = f_rename(a, b)) != FR_OK) { return fr_fail(why, fr); }
    }
    temp_full(a, s_up.dir, s_up.name, s_up.id8, FM_T_OK);
    full_path(b, s_up.dir, s_up.name);
    if ((fr = f_rename(a, b)) != FR_OK) { return fr_fail(why, fr); }
    if (had_old) {
        fm_ent_t eo, en;
        temp_full(a, s_up.dir, s_up.name, s_up.id8, FM_T_OLD);
        fr = fm_ent(a, &eo);
        if (fr == FR_OK) { fr = fm_ent(b, &en); }
        if (fr == FR_OK && eo.exists && !shares(&eo, &en)) { fr = unlink_file(a); }
        if (fr != FR_OK) { return fr_fail(why, fr); }
    }
    return ok(why);
}

esp_err_t td_fm_up_commit(uint32_t handle, const uint8_t sha256[32], int64_t mtime_local, uint32_t budget_ms,
                          const td_fm_locks_t *locks, uint64_t *hashed, uint64_t *size, bool *done,
                          td_fm_why_t *why)
{
    *hashed = s_up.active ? s_up.hashed : 0;
    *size = s_up.active ? s_up.size : 0;
    *done = false;
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    if (!s_up.active || handle != s_up.handle) { return fail(why, TD_FM_WHY_HANDLE); }
    int64_t start = td_store_now_us();
    if (!s_up.hashing) {
        esp_err_t err = up_flush(why);
        if (err != ESP_OK) { return err; }
        if (s_up.durable != s_up.size) { return fail(why, TD_FM_WHY_SIZE); }
        mbedtls_sha256_init(&s_up.sha);
        s_up.hashing = true;
        s_up.hashed = 0;
        if (mbedtls_sha256_starts(&s_up.sha, 0) != 0) { return fail(why, TD_FM_WHY_IO); }
    }
    FRESULT fr = up_open();  /* read back from the card: f_sync left no data sector in FatFs's window */
    if (fr == FR_OK) { fr = f_lseek(&s_up.fil, (FSIZE_t)s_up.hashed); }
    while (fr == FR_OK && s_up.hashed < s_up.size) {
        UINT want = (UINT)(s_up.size - s_up.hashed < FM_CHUNK ? s_up.size - s_up.hashed : FM_CHUNK), got = 0;
        fr = f_read(&s_up.fil, s_up.buf, want, &got);
        if (fr == FR_OK && got != want) { fr = FR_INT_ERR; }
        if (fr == FR_OK && mbedtls_sha256_update(&s_up.sha, s_up.buf, got) != 0) { fr = FR_INT_ERR; }
        if (fr == FR_OK) { s_up.hashed += got; }
        if (!budget_left(start, budget_ms)) { break; }
    }
    *hashed = s_up.hashed;
    if (fr != FR_OK) { return fr_fail(why, fr); }
    if (s_up.hashed < s_up.size) { return ok(why); }  /* the next call goes on */
    uint8_t digest[32];
    int herr = mbedtls_sha256_finish(&s_up.sha, digest);
    mbedtls_sha256_free(&s_up.sha);
    s_up.hashing = false;
    *done = true;
    esp_err_t err;
    if (herr != 0) {
        err = fail(why, TD_FM_WHY_IO);
    } else if (memcmp(digest, sha256, 32) != 0) {  /* not what the client sent: the temp is removed */
        char p[FM_FULL_MAX];
        up_close();
        temp_full(p, s_up.dir, s_up.name, s_up.id8, s_up.verified ? FM_T_OK : FM_T_UP);
        fr = unlink_file(p);
        err = fr == FR_OK ? fail(why, TD_FM_WHY_MISMATCH) : fr_fail(why, fr);
    } else {
        err = up_place(mtime_local, locks, why);
    }
    up_end();
    s_df.valid = false;
    return err;
}

esp_err_t td_fm_up_abort(const char *path, unsigned *removed, td_fm_why_t *why)
{
    char dir[TD_FM_PATH_MAX], dfull[FM_FULL_MAX];
    *removed = 0;
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    td_fm_why_t w = path_check(path, false);
    if (w == TD_FM_WHY_NONE) { w = name_check(last_name(path), false, false); }
    if (w != TD_FM_WHY_NONE) { return fail(why, w); }
    parent_of(path, dir);
    const char *name = last_name(path);
    if (s_up.active && !strcmp(s_up.dir, dir) && !strcmp(s_up.name, name)) { up_end(); }
    full_path(dfull, dir, NULL);
    /* Every id8 of that target: find one group, close the directory, abort it, scan again (bounded). */
    for (unsigned n = 0; n < 64; n++) {
        FF_DIR dp;
        FILINFO info;
        char t[TD_FM_NAME_MAX], id8[9];
        bool found = false;
        FRESULT fr = f_opendir(&dp, dfull);
        if (fr != FR_OK) { return fr_fail(why, fr); }
        while ((fr = f_readdir(&dp, &info)) == FR_OK && info.fname[0]) {
            fm_temp_t k = temp_parse(info.fname, t, id8);
            if (k != FM_T_NONE && k != FM_T_MV && !strcmp(t, name)) {
                found = true;
                break;
            }
        }
        FRESULT cfr = f_closedir(&dp);
        if (fr == FR_OK) { fr = cfr; }
        if (fr == FR_OK && found) { fr = fm_roll_group(dir, name, id8, FM_ABORT, NULL, removed); }
        if (fr != FR_OK) { return fr_fail(why, fr); }
        if (!found) { break; }
    }
    return ok(why);
}

/* ---- Listing, stat ---- */

/* Page order: name (byte order), then a file or directory before the uploads of that name, then id8, partial first. */
static int entry_cmp(const td_fm_entry_t *a, const td_fm_entry_t *b)
{
    int c = strcmp(a->name, b->name);
    if (c) { return c; }
    if ((a->kind == TD_FM_KIND_UPLOAD) != (b->kind == TD_FM_KIND_UPLOAD)) {
        return a->kind == TD_FM_KIND_UPLOAD ? 1 : -1;
    }
    c = strcmp(a->id8, b->id8);
    return c ? c : (int)a->verified - (int)b->verified;
}

/* Keep the TD_FM_PAGE smallest entries in order; *excl: the smallest entry that did not fit (*have_excl). */
static void page_offer(td_fm_page_t *pg, const td_fm_entry_t *e, td_fm_entry_t *excl, bool *have_excl)
{
    const td_fm_entry_t *out = e;
    unsigned pos = 0;
    while (pos < pg->count && entry_cmp(&pg->e[pos], e) < 0) { pos++; }
    if (pg->count == TD_FM_PAGE) {
        if (pos == TD_FM_PAGE) {
            out = e;
        } else {
            td_fm_entry_t last = pg->e[TD_FM_PAGE - 1U];
            memmove(&pg->e[pos + 1U], &pg->e[pos], (TD_FM_PAGE - 1U - pos) * sizeof(pg->e[0]));
            pg->e[pos] = *e;
            if (!*have_excl || entry_cmp(&last, excl) < 0) { *excl = last; *have_excl = true; }
            return;
        }
        if (!*have_excl || entry_cmp(out, excl) < 0) { *excl = *out; *have_excl = true; }
        return;
    }
    memmove(&pg->e[pos + 1U], &pg->e[pos], (pg->count - pos) * sizeof(pg->e[0]));
    pg->e[pos] = *e;
    pg->count++;
}

static void entry_from(td_fm_entry_t *e, const FILINFO *info)
{
    memset(e, 0, sizeof(*e));
    str_set(e->name, sizeof(e->name), info->fname);
    e->kind = (info->fattrib & AM_DIR) ? TD_FM_KIND_DIR : TD_FM_KIND_FILE;
    e->hidden = info->fname[0] == '.';
    e->size = (info->fattrib & AM_DIR) ? 0 : info->fsize;
    e->fclust = info->fclust;
    e->fdate = info->fdate;
    e->ftime = info->ftime;
}

esp_err_t td_fm_list(const char *dir, const char *after, bool all, const td_fm_locks_t *locks, td_fm_page_t *out,
                     td_fm_why_t *why)
{
    char dfull[FM_FULL_MAX], target[TD_FM_NAME_MAX], id8[9];
    fm_obj_t o;
    memset(out, 0, sizeof(*out));
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    td_fm_why_t w = path_check(dir, true);
    if (w != TD_FM_WHY_NONE) { return fail(why, w); }
    if (!after) { after = ""; }
    FRESULT fr = fm_resolve(dir, &o);
    if (fr != FR_OK) { return fr_fail(why, fr); }
    if (!o.exists || !o.dir) { return fail(why, TD_FM_WHY_NOT_FOUND); }
    if ((fr = fm_roll_dir(dir, locks)) != FR_OK) { return fr_fail(why, fr); }
    full_path(dfull, dir, NULL);
    FF_DIR dp;
    FILINFO info;
    td_fm_entry_t e, excl;
    bool have_excl = false;
    if ((fr = f_opendir(&dp, dfull)) != FR_OK) { return fr_fail(why, fr); }
    while ((fr = f_readdir(&dp, &info)) == FR_OK && info.fname[0]) {
        fm_temp_t k = temp_parse(info.fname, target, id8);
        if (k == FM_T_MV) { continue; }  /* a move's journal or temp name: never listed, never counted */
        entry_from(&e, &info);
        if (k != FM_T_NONE) {  /* an upload, shown under its target name */
            memcpy(e.name, target, sizeof(e.name));
            memcpy(e.id8, id8, sizeof(e.id8));
            e.kind = TD_FM_KIND_UPLOAD;
            e.hidden = false;
            e.verified = k == FM_T_OK;
        } else if (strlen(info.fname) > TD_FM_NAME_MAX - 1U || name_check(info.fname, true, true) != TD_FM_WHY_NONE) {
            out->long_names++;  /* cannot be addressed */
            continue;
        } else if (e.hidden) {
            out->hidden++;
            if (!all) { continue; }
        }
        out->total++;
        if (e.kind == TD_FM_KIND_DIR) { out->dirs++; }
        if (strcmp(e.name, after) > 0) { page_offer(out, &e, &excl, &have_excl); }
    }
    FRESULT cfr = f_closedir(&dp);
    if (fr == FR_OK) { fr = cfr; }
    if (fr != FR_OK) {
        memset(out, 0, sizeof(*out));  /* no partial page */
        return fr_fail(why, fr);
    }
    if (have_excl) {  /* a run of one name never straddles two pages (unless it alone is longer than a page) */
        out->more = true;
        if (!strcmp(excl.name, out->e[TD_FM_PAGE - 1U].name)) {
            unsigned j = TD_FM_PAGE - 1U;
            while (j > 0 && !strcmp(out->e[j - 1U].name, excl.name)) { j--; }
            if (j > 0) { out->count = j; }
        }
    }
    return ok(why);
}

esp_err_t td_fm_stat(const char *path, td_fm_entry_t *out, td_fm_why_t *why)
{
    fm_obj_t o;
    memset(out, 0, sizeof(*out));
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    td_fm_why_t w = path_check(path, true);
    if (w != TD_FM_WHY_NONE) { return fail(why, w); }
    FRESULT fr = fm_resolve(path, &o);
    if (fr != FR_OK) { return fr_fail(why, fr); }
    if (!o.exists || is_temp_obj(&o)) { return fail(why, TD_FM_WHY_NOT_FOUND); }
    memcpy(out->name, o.name, sizeof(out->name));
    out->kind = o.dir ? TD_FM_KIND_DIR : TD_FM_KIND_FILE;
    out->hidden = o.name[0] == '.';
    out->size = o.dir ? 0 : o.size;
    out->fclust = o.clust;
    out->fdate = o.fdate;
    out->ftime = o.ftime;
    return ok(why);
}

/* ---- mkdir, remove, rename ---- */

esp_err_t td_fm_mkdir(const char *path, const td_fm_locks_t *locks, td_fm_why_t *why)
{
    char dir[TD_FM_PATH_MAX], full[FM_FULL_MAX];
    fm_obj_t o;
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    td_fm_why_t w = path_check(path, false);
    if (w == TD_FM_WHY_NONE) { w = name_check(last_name(path), false, false); }
    if (w != TD_FM_WHY_NONE) { return fail(why, w); }
    parent_of(path, dir);
    FRESULT fr = fm_resolve(dir, &o);
    if (fr != FR_OK) { return fr_fail(why, fr); }
    if (!o.exists || !o.dir) { return fail(why, TD_FM_WHY_NOT_FOUND); }
    if ((w = fm_locks(locks, &o, FM_LK_CREATE)) != TD_FM_WHY_NONE) { return fail(why, w); }
    if ((fr = fm_resolve(path, &o)) != FR_OK) { return fr_fail(why, fr); }
    if (o.exists) { return fail(why, TD_FM_WHY_EXISTS); }  /* checked first: a refused call writes nothing */
    full_path(full, path, NULL);
    fr = f_mkdir(full);
    s_df.valid = false;
    return fr == FR_OK ? ok(why) : fr_fail(why, fr);
}

esp_err_t td_fm_remove(const char *path, const td_fm_locks_t *locks, td_fm_why_t *why, unsigned *hidden_left)
{
    char full[FM_FULL_MAX];
    fm_obj_t o;
    *hidden_left = 0;
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    td_fm_why_t w = path_check(path, true);
    if (w != TD_FM_WHY_NONE) { return fail(why, w); }
    FRESULT fr = fm_resolve(path, &o);
    if (fr != FR_OK) { return fr_fail(why, fr); }
    if (!o.exists || is_temp_obj(&o)) { return fail(why, TD_FM_WHY_NOT_FOUND); }
    if (firmware_dir(&o)) { return fail(why, TD_FM_WHY_FIRMWARE_DIR); }
    if ((w = fm_locks(locks, &o, FM_LK_CHANGE)) != TD_FM_WHY_NONE) { return fail(why, w); }
    full_path(full, path, NULL);
    if (o.dir) {
        FF_DIR dp;
        FILINFO info;
        unsigned entries = 0, hidden = 0;
        if ((fr = f_opendir(&dp, full)) != FR_OK) { return fr_fail(why, fr); }
        while ((fr = f_readdir(&dp, &info)) == FR_OK && info.fname[0]) {
            entries++;
            hidden += info.fname[0] == '.';
        }
        FRESULT cfr = f_closedir(&dp);
        if (fr == FR_OK) { fr = cfr; }
        if (fr != FR_OK) { return fr_fail(why, fr); }
        if (entries) {
            *hidden_left = hidden;
            return fail(why, TD_FM_WHY_NOT_EMPTY);
        }
    }
    fr = unlink_file(full);
    s_df.valid = false;
    if (fr == FR_DENIED) { return fail(why, o.dir ? TD_FM_WHY_NOT_EMPTY : TD_FM_WHY_BUSY); }
    return fr == FR_OK ? ok(why) : fr_fail(why, fr);
}

esp_err_t td_fm_rename(const char *from, const char *to, const td_fm_locks_t *locks, td_fm_why_t *why)
{
    char dir[TD_FM_PATH_MAX], via[TD_FM_PATH_MAX] = "", pf[FM_FULL_MAX], pt[FM_FULL_MAX];
    fm_obj_t f, o;
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    td_fm_why_t w = path_check(from, false);
    if (w == TD_FM_WHY_NONE) { w = path_check(to, false); }
    if (w == TD_FM_WHY_NONE) { w = name_check(last_name(to), false, false); }
    if (w != TD_FM_WHY_NONE) { return fail(why, w); }
    FRESULT fr = fm_resolve(from, &f);
    if (fr != FR_OK) { return fr_fail(why, fr); }
    if (!f.exists || is_temp_obj(&f)) { return fail(why, TD_FM_WHY_NOT_FOUND); }
    if (firmware_dir(&f)) { return fail(why, TD_FM_WHY_FIRMWARE_DIR); }
    if ((w = fm_locks(locks, &f, FM_LK_CHANGE)) != TD_FM_WHY_NONE) { return fail(why, w); }
    if (f.dir && s_up.active) {  /* the active upload's directory would move under it */
        if ((fr = fm_resolve(s_up.dir, &o)) != FR_OK) { return fr_fail(why, fr); }
        if (same_obj(&o, &f) || within(&o, f.clust)) { return fail(why, TD_FM_WHY_BUSY); }
    }
    parent_of(to, dir);
    if ((fr = fm_resolve(dir, &o)) != FR_OK) { return fr_fail(why, fr); }
    if (!o.exists || !o.dir) { return fail(why, TD_FM_WHY_NOT_FOUND); }
    if ((w = fm_locks(locks, &o, FM_LK_CREATE)) != TD_FM_WHY_NONE) { return fail(why, w); }
    if (f.dir && (same_obj(&o, &f) || within(&o, f.clust))) { return fail(why, TD_FM_WHY_INTO_ITSELF); }
    if ((fr = fm_resolve(to, &o)) != FR_OK) { return fr_fail(why, fr); }
    if (o.exists) {
        if (!same_obj(&o, &f)) { return fail(why, TD_FM_WHY_EXISTS); }
        if (!strcmp(last_name(to), f.name)) { return ok(why); }  /* the name it already has */
        /* A case-only rename: FatFs finds the old entry under the new name, and in the window of its rename the two
         * entries would differ only in case (indistinguishable by lookup); going through a temp name keeps every
         * window of the journal unambiguous. */
        char pdir[TD_FM_PATH_MAX];
        parent_of(from, pdir);
        if (strlen(pdir) + 2U + strlen(f.name) + 5U >= sizeof(via)) { return fail(why, TD_FM_WHY_PATH); }
        str_set(via, sizeof(via), pdir);
        str_cat(via, sizeof(via), pdir[0] ? "/." : ".", pdir[0] ? 2 : 1);
        str_cat(via, sizeof(via), f.name, strlen(f.name));
        str_cat(via, sizeof(via), ".tdmv", 5);
    }
    if ((fr = journal_write(from, to, via)) != FR_OK) { return fr_fail(why, fr); }
    full_path(pf, from, NULL);
    full_path(pt, to, NULL);
    if (via[0]) {
        char pv[FM_FULL_MAX];
        full_path(pv, via, NULL);
        fr = f_rename(pf, pv);
        if (fr == FR_OK) {
            fr = f_rename(pv, pt);
            if (fr != FR_OK) { (void)f_rename(pv, pf); }  /* back to where it was */
        }
    } else {
        fr = f_rename(pf, pt);
    }
    FRESULT jr = f_unlink(FM_JOURNAL);
    s_df.valid = false;
    if (fr == FR_OK && jr != FR_OK) { s_drop = true; }  /* done; the next mount's recovery removes the journal */
    return fr == FR_OK ? ok(why) : fr_fail(why, fr);
}

/* ---- Reading, SHA-256, free space ---- */

/* A readable file at path: validated, not a temp, not a directory, not behind a deny_read lock. */
static esp_err_t readable(const char *path, const td_fm_locks_t *locks, fm_obj_t *o, td_fm_why_t *why)
{
    td_fm_why_t w = path_check(path, false);
    if (w != TD_FM_WHY_NONE) { return fail(why, w); }
    FRESULT fr = fm_resolve(path, o);
    if (fr != FR_OK) { return fr_fail(why, fr); }
    if (!o->exists || o->dir || is_temp_obj(o)) { return fail(why, TD_FM_WHY_NOT_FOUND); }
    if ((w = fm_locks(locks, o, FM_LK_READ)) != TD_FM_WHY_NONE) { return fail(why, w); }
    return ok(why);
}

esp_err_t td_fm_read(const char *path, uint64_t off, uint8_t *buf, size_t len, size_t *got, uint64_t *size,
                     uint32_t *id, const td_fm_locks_t *locks, td_fm_why_t *why)
{
    char full[FM_FULL_MAX];
    fm_obj_t o;
    FIL f;
    *got = 0;
    *size = 0;
    *id = 0;
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    esp_err_t err = readable(path, locks, &o, why);
    if (err != ESP_OK) { return err; }
    *size = o.size;
    *id = o.clust;
    if (off > o.size) { return fail(why, TD_FM_WHY_OFFSET); }
    full_path(full, path, NULL);
    FRESULT fr = f_open(&f, full, FA_READ);
    if (fr != FR_OK) { return fr_fail(why, fr); }
    int64_t start = td_store_now_us();
    if (f_size(&f) != o.size) { fr = FR_INT_ERR; }
    if (fr == FR_OK) { fr = f_lseek(&f, (FSIZE_t)off); }
    if (len > o.size - off) { len = (size_t)(o.size - off); }
    while (fr == FR_OK && *got < len) {  /* stops early after about FM_READ_MS; the caller reports what it sent */
        UINT want = (UINT)(len - *got < FM_CHUNK ? len - *got : FM_CHUNK), n = 0;
        fr = f_read(&f, buf + *got, want, &n);
        if (fr == FR_OK && n != want) { fr = FR_INT_ERR; }
        if (fr == FR_OK) { *got += n; }
        if (!budget_left(start, FM_READ_MS)) { break; }
    }
    FRESULT cfr = f_close(&f);
    if (fr == FR_OK) { fr = cfr; }
    return fr == FR_OK ? ok(why) : fr_fail(why, fr);
}

esp_err_t td_fm_sum(const char *path, uint32_t budget_ms, const td_fm_locks_t *locks, uint64_t *hashed,
                    uint64_t *size, bool *done, uint8_t sha256[32], uint32_t *id, td_fm_why_t *why)
{
    char full[FM_FULL_MAX];
    fm_obj_t o;
    FIL f;
    *hashed = 0;
    *size = 0;
    *done = false;
    *id = 0;
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    esp_err_t err = readable(path, locks, &o, why);
    if (err != ESP_OK) { return err; }
    *size = o.size;
    *id = o.clust;
    /* Another name, or the same name now another object or changed (cluster, size, time): start again */
    if (!s_sum.active || strcmp(s_sum.rel, path) || s_sum.clust != o.clust || s_sum.size != o.size ||
        s_sum.fdate != o.fdate || s_sum.ftime != o.ftime) {
        if (s_sum.active) { mbedtls_sha256_free(&s_sum.sha); }
        memset(&s_sum, 0, sizeof(s_sum));
        str_set(s_sum.rel, sizeof(s_sum.rel), path);
        s_sum.clust = o.clust;
        s_sum.size = o.size;
        s_sum.fdate = o.fdate;
        s_sum.ftime = o.ftime;
        mbedtls_sha256_init(&s_sum.sha);
        s_sum.active = true;
        if (mbedtls_sha256_starts(&s_sum.sha, 0) != 0) { return fail(why, TD_FM_WHY_IO); }
    }
    uint8_t *buf = s_up.buf && !s_up.staged && !s_up.hashing ? s_up.buf : malloc(FM_CHUNK);
    if (!buf) { return fail(why, TD_FM_WHY_BUSY); }
    full_path(full, path, NULL);
    int64_t start = td_store_now_us();
    FRESULT fr = f_open(&f, full, FA_READ);
    if (fr == FR_OK) {
        fr = f_lseek(&f, (FSIZE_t)s_sum.hashed);
        while (fr == FR_OK && s_sum.hashed < s_sum.size) {
            UINT want = (UINT)(s_sum.size - s_sum.hashed < FM_CHUNK ? s_sum.size - s_sum.hashed : FM_CHUNK), n = 0;
            fr = f_read(&f, buf, want, &n);
            if (fr == FR_OK && n != want) { fr = FR_INT_ERR; }
            if (fr == FR_OK && mbedtls_sha256_update(&s_sum.sha, buf, n) != 0) { fr = FR_INT_ERR; }
            if (fr == FR_OK) { s_sum.hashed += n; }
            if (!budget_left(start, budget_ms)) { break; }
        }
        FRESULT cfr = f_close(&f);
        if (fr == FR_OK) { fr = cfr; }
    }
    if (buf != s_up.buf) { free(buf); }
    *hashed = s_sum.hashed;
    if (fr != FR_OK) {
        mbedtls_sha256_free(&s_sum.sha);
        memset(&s_sum, 0, sizeof(s_sum));
        return fr_fail(why, fr);
    }
    if (s_sum.hashed == s_sum.size) {
        int herr = mbedtls_sha256_finish(&s_sum.sha, sha256);
        mbedtls_sha256_free(&s_sum.sha);
        memset(&s_sum, 0, sizeof(s_sum));  /* the next call for it starts again */
        if (herr != 0) { return fail(why, TD_FM_WHY_IO); }
        *done = true;
    }
    return ok(why);
}

/* Free clusters counted straight from the FAT (FAT12/16/32: entry value 0) or the allocation bitmap (exFAT: bit
 * clear, bit i = cluster i + 2), a sector at a time within the budget; the count is kept until something changes the
 * volume (any write of this module) or another mount. FatFs's own f_getfree would scan the whole FAT in one call
 * (seconds on a large FAT32 card) and FSInfo's count is never trusted (FF_FS_NOFSINFO). */
/* One FAT/bitmap sector for td_fm_df, read past FatFs's window; a card error is recorded as FatFs records its own
 * (ff.c vol_ioerr: HrdErrBit / MediaFailure when the mount is dropped at the end of the job). */
static FRESULT df_read(FATFS *fs, uint8_t *sec, LBA_t sect)
{
    DRESULT dr = disk_read(fs->pdrv, sec, sect, 1);
    if (dr == RES_ERROR && !fs->vioerr) { fs->vioerr = 1; }
    return dr == RES_OK ? FR_OK : FR_DISK_ERR;
}

esp_err_t td_fm_df(uint32_t budget_ms, uint64_t *free_bytes, uint64_t *total_bytes, unsigned *pct, bool *done,
                   td_fm_why_t *why)
{
    uint8_t sec[512];
    *free_bytes = 0;
    *total_bytes = 0;
    *pct = 0;
    *done = false;
    if (!s_job) { return fail(why, TD_FM_WHY_BUSY); }
    FATFS *fs = s_fs;
    uint32_t n = fs->n_fatent - 2U;
    uint64_t cbytes = (uint64_t)fs->csize * 512U;
    *total_bytes = (uint64_t)n * cbytes;
    if (!s_df.valid || s_df.mount != fs->id) {
        memset(&s_df, 0, sizeof(s_df));
        s_df.valid = true;
        s_df.mount = fs->id;
    }
    int64_t start = td_store_now_us();
    LBA_t cached = (LBA_t)0 - 1;
    while (!s_df.done) {
        uint32_t i = s_df.next;  /* cluster i + 2 */
        if (i >= n) {
            s_df.done = true;
            break;
        }
        if (fs->fs_type == FS_EXFAT) {
            LBA_t sect = fs->bitbase + i / 4096U;
            if (df_read(fs, sec, sect) != FR_OK) { return fr_fail(why, FR_DISK_ERR); }
            uint32_t end = (i / 4096U + 1U) * 4096U;
            if (end > n) { end = n; }
            for (; i < end; i++) { s_df.free += !(sec[i % 4096U / 8U] >> (i % 8U) & 1U); }
        } else if (fs->fs_type == FS_FAT12) {
            uint32_t c = i + 2U, bc = c + c / 2U;  /* 12-bit entries may straddle two sectors */
            unsigned v = 0;
            for (unsigned k = 0; k < 2; k++) {
                LBA_t sect = fs->fatbase + (bc + k) / 512U;
                if (sect != cached) {
                    if (df_read(fs, sec, sect) != FR_OK) { return fr_fail(why, FR_DISK_ERR); }
                    cached = sect;
                }
                v |= (unsigned)sec[(bc + k) % 512U] << (8U * k);
            }
            s_df.free += ((c & 1U) ? v >> 4 : v & 0xfffU) == 0;
            i++;
        } else {
            unsigned per = fs->fs_type == FS_FAT16 ? 256U : 128U;
            uint32_t c = i + 2U;
            LBA_t sect = fs->fatbase + c / per;
            if (df_read(fs, sec, sect) != FR_OK) { return fr_fail(why, FR_DISK_ERR); }
            uint32_t end = (c / per + 1U) * per - 2U;
            if (end > n) { end = n; }
            for (; i < end; i++, c++) {
                uint32_t v = per == 256U ? (uint32_t)(sec[c % 256U * 2U] | sec[c % 256U * 2U + 1U] << 8)
                                         : ((uint32_t)sec[c % 128U * 4U] | (uint32_t)sec[c % 128U * 4U + 1U] << 8 |
                                            (uint32_t)sec[c % 128U * 4U + 2U] << 16 |
                                            (uint32_t)sec[c % 128U * 4U + 3U] << 24) & 0x0FFFFFFFU;
                s_df.free += v == 0;
            }
        }
        s_df.next = i;
        if (!budget_left(start, budget_ms)) { break; }
    }
    *done = s_df.done || s_df.next >= n;
    if (*done) {
        s_df.done = true;
        uint64_t used = (uint64_t)n - s_df.free;
        *free_bytes = (uint64_t)s_df.free * cbytes;
        *pct = n ? (unsigned)((used * 200U + n) / (2U * (uint64_t)n)) : 0;  /* percent used, rounded */
    }
    return ok(why);
}

#else  /* TD_RECOVERY_ONLY: no card write code at all; only the RAM-only helpers exist */

void td_fm_state(td_fm_state_t *out)
{
    memset(out, 0, sizeof(*out));
}

void td_fm_set_clock(int64_t local_seconds, int64_t now_us)
{
    (void)local_seconds;
    (void)now_us;
}

void td_fm_set_now_fn(int64_t (*now_us)(void))
{
    td_store_set_now_fn(now_us);
}

void td_fm_forget(void)
{
}

#endif
