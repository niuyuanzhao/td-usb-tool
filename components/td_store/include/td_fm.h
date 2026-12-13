/* The page file manager's storage side: list, stat, mkdir, remove, rename, atomic upload, read and SHA-256 of files
 * below 0:/tdongle on the TF card, for main/fm_cmd.c and main/profiles.c (the single Core-1 storage worker).
 *
 * Every operation runs on the storage worker with the card borrowed (td_store_borrow_card), between td_fm_job_begin and
 * td_fm_job_end on the same task: only then is td_store's write window open, and only then may FatFs write the card
 * (outside it disk_status reports STA_PROTECT and disk_write refuses, RES_WRPRT). Paths are decoded UTF-8, relative to
 * 0:/tdongle ("" is /tdongle itself), '/' separated, never leading or trailing '/'. Nothing outside 0:/tdongle is ever
 * touched; nothing is formatted, erased or trimmed.
 *
 * Every function reports a why for every non-ESP_OK result, and TD_FM_WHY_NONE for ESP_OK; the ESP error code that
 * goes with a why is td_fm_why_err(why), one table. Time-bounded calls (commit, sum, df: budget_ms; read: about 1 s)
 * measure time with td_store's injectable clock (td_fm_set_now_fn), so host tests are deterministic.
 *
 * The card must stay lent (and its session open) while td_fm_state() says mounted && (holding || upload_active): the
 * dirty marks this session wrote are cleared, and the upload file closed, only by td_fm_settle (run it as its own job
 * when the file manager goes idle, and for `fm close`). Before the card is given away (reader mode, another card
 * session, closing the session) call td_fm_forget. The recovery build (TD_RECOVERY_ONLY) has only the RAM-only
 * helpers marked [all builds]; it contains no card write code at all. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TD_FM_NAME_MAX 101U   /* a name, bytes + NUL */
#define TD_FM_PATH_MAX 264U   /* cwd (<= 147) + '/' + name (<= 100) + slack, bytes + NUL */
#define TD_FM_PAGE 16U

typedef enum { TD_FM_WHY_NONE, TD_FM_WHY_MOUNTED, TD_FM_WHY_ANSWER, TD_FM_WHY_BUSY, TD_FM_WHY_FIRMWARE_DIR,
               TD_FM_WHY_EXISTS, TD_FM_WHY_NOT_FOUND, TD_FM_WHY_NOT_EMPTY, TD_FM_WHY_INTO_ITSELF, TD_FM_WHY_NAME,
               TD_FM_WHY_LONG, TD_FM_WHY_HIDDEN, TD_FM_WHY_PATH, TD_FM_WHY_NO_CWD, TD_FM_WHY_FULL, TD_FM_WHY_OFFSET,
               TD_FM_WHY_HANDLE, TD_FM_WHY_SIZE, TD_FM_WHY_MISMATCH, TD_FM_WHY_READER, TD_FM_WHY_NOCARD,
               TD_FM_WHY_IO, TD_FM_WHY_COUNT } td_fm_why_t;

/* [all builds] The wire key of a why ("mounted", "busy", ...), from one table; "" for TD_FM_WHY_NONE and out of
 * range. */
const char *td_fm_why_key(td_fm_why_t why);
/* [all builds] The ESP error code that goes with a why (the same table): ESP_OK for NONE; e.g. ESP_ERR_NOT_ALLOWED for
 * mounted/answer/firmware-dir/reader, ESP_ERR_NOT_FOUND for not-found/nocard, ESP_ERR_NO_MEM for full,
 * ESP_ERR_INVALID_CRC for mismatch, ESP_FAIL for io. Every td_fm function returns exactly td_fm_why_err(*why). */
esp_err_t td_fm_why_err(td_fm_why_t why);

typedef enum { TD_FM_KIND_FILE, TD_FM_KIND_DIR, TD_FM_KIND_UPLOAD } td_fm_kind_t;
typedef struct {
    char name[TD_FM_NAME_MAX];  /* the shown name (an upload: its target name) */
    td_fm_kind_t kind;
    bool hidden, verified;      /* verified: an upload in the .tdok state */
    char id8[9];                /* an upload's id8 */
    uint64_t size;              /* bytes (an upload: durable bytes) */
    uint32_t fclust;            /* first cluster, 0 for an empty file */
    uint16_t fdate, ftime;      /* FAT date/time */
} td_fm_entry_t;
typedef struct {
    td_fm_entry_t e[TD_FM_PAGE];
    unsigned count, total, dirs, hidden, long_names;
    bool more;
} td_fm_page_t;
/* The things the worker presents; an operation that would change or remove them is refused. */
typedef struct {
    const char *path;   /* below /tdongle ("images/x.iso", "profiles/demo", "answers/set") or NULL */
    bool subtree;       /* true: everything inside path too (a directory) */
    td_fm_why_t why;    /* TD_FM_WHY_MOUNTED / TD_FM_WHY_ANSWER */
    bool deny_read;     /* also refuse td_fm_read/td_fm_sum (a writable mounted image) */
} td_fm_lock_t;
typedef struct { const td_fm_lock_t *items; unsigned count; } td_fm_locks_t;
typedef struct {
    unsigned fs_type;      /* 0 unknown, 1 FAT12, 2 FAT16, 3 FAT32, 4 exFAT */
    bool mounted, dirty_found, holding, upload_active;
    uint32_t upload_handle;
    uint64_t upload_have, upload_size;
    char upload_name[TD_FM_NAME_MAX];
} td_fm_state_t;

/* [all builds] Name rules (spec §2): valid UTF-8, 1..100 bytes, none of "*:<>?\| / control bytes / DEL, not "." or
 * "..", no leading or trailing space, no trailing '.', not a Windows reserved device name (CON, PRN, AUX, NUL,
 * COM1-COM9, LPT1-LPT9, any case, also with an extension: Microsoft "Naming Files, Paths, and Namespaces"). A
 * leading '.' (hidden) only with allow_hidden. Pure. */
bool td_fm_name_ok(const char *name, bool allow_hidden);
/* [all builds] RAM only, any task (a lock-free snapshot: fields may be a call apart). mounted: FatFs is mounted on the
 * borrowed card. dirty_found: that mount found the volume marked dirty (it stays so: only a host check clears it).
 * holding: this session wrote dirty marks or holds them, not yet settled. upload_*: the active upload (have = bytes
 * accepted: durable on the card plus at most 4 KiB staged in RAM). */
void td_fm_state(td_fm_state_t *out);
/* [all builds] The session clock for timestamps (FatFs get_fattime): local seconds since 1970-01-01 at now_us of the
 * injectable clock; 0 = none (FatFs then stamps 2026-01-01 00:00). */
void td_fm_set_clock(int64_t local_seconds, int64_t now_us);
/* [all builds] The injectable monotonic clock in microseconds (host tests); NULL restores esp_timer_get_time. */
void td_fm_set_now_fn(int64_t (*now_us)(void));

/* A job: open the write window on the borrowed card (mounting FatFs if needed). Every operation below must run
 * between td_fm_job_begin and td_fm_job_end on the same task; outside it FatFs writes are refused (RES_WRPRT), and the
 * operations themselves refuse with busy. The first job after a mount also finishes an interrupted move (the
 * /tdongle/.tdongle.tdmv journal). nocard: no borrowed card; io: the mount failed (no FAT/exFAT volume, card error). */
esp_err_t td_fm_job_begin(td_fm_why_t *why);
void td_fm_job_end(void);
/* Ends the active upload: its staged bytes are written, its file closed (the temp stays on the card: td_fm_up_begin
 * with the same name and id8 resumes it, have = the durable size) and its handle is invalid from now on (put/commit
 * give why=handle). Then the hold is released and the dirty marks this session set are cleared (never a mark found
 * set at mount). Runs inside the current job, or as a job of its own when none is open. */
esp_err_t td_fm_settle(void);
/* One page of dir: entries sorted by name (byte order), an upload right after a file or directory of its target name,
 * the TD_FM_PAGE first names strictly greater than after (NULL or "" = from the start). A page never splits a run of
 * entries with one name: such a run starts the next page (cut only when it alone is longer than a page; more is set
 * then). Hidden entries are listed only with all. total and dirs count the listed set of the whole directory (hidden
 * ones only with all), hidden counts hidden entries whether listed or not, long_names names over 100 bytes (and names
 * that cannot be addressed); temp files never appear under their raw names: an upload entry counts once in total.
 * Before reading, the interrupted commits of uploads in dir are rolled forward (unambiguous cases only, README),
 * except a group a lock covers (its directory inside a subtree lock, or its target a locked object, by the identity
 * rule the operations use): those temps stay as they are and are listed as uploads. locks NULL = none. */
esp_err_t td_fm_list(const char *dir, const char *after, bool all, const td_fm_locks_t *locks, td_fm_page_t *out,
                     td_fm_why_t *why);
esp_err_t td_fm_stat(const char *path, td_fm_entry_t *out, td_fm_why_t *why);
esp_err_t td_fm_mkdir(const char *path, const td_fm_locks_t *locks, td_fm_why_t *why);
/* A file, or an empty directory; a directory holding only hidden entries is not-empty with *hidden_left = their number
 * (*hidden_left is the number of hidden entries of a non-empty directory, else 0). */
esp_err_t td_fm_remove(const char *path, const td_fm_locks_t *locks, td_fm_why_t *why, unsigned *hidden_left);
/* to is the whole new path (a rename in place keeps the directory); never overwrites (exists); a directory into its own
 * subtree is into-itself; a case-only rename is allowed. Crash-safe: journalled, see README. */
esp_err_t td_fm_rename(const char *from, const char *to, const td_fm_locks_t *locks, td_fm_why_t *why);
esp_err_t td_fm_up_begin(const char *path, uint64_t size, const char id8[9], bool replace,
                         const td_fm_locks_t *locks, uint32_t *handle, uint64_t *have, bool *verified,
                         td_fm_why_t *why);
esp_err_t td_fm_up_put(uint32_t handle, uint64_t off, const uint8_t *data, size_t len, uint64_t *have,
                       td_fm_why_t *why);
esp_err_t td_fm_up_commit(uint32_t handle, const uint8_t sha256[32], int64_t mtime_local, uint32_t budget_ms,
                          const td_fm_locks_t *locks, uint64_t *hashed, uint64_t *size, bool *done,
                          td_fm_why_t *why);
esp_err_t td_fm_up_abort(const char *path, unsigned *removed, td_fm_why_t *why);
esp_err_t td_fm_read(const char *path, uint64_t off, uint8_t *buf, size_t len, size_t *got, uint64_t *size,
                     uint32_t *id, const td_fm_locks_t *locks, td_fm_why_t *why);
esp_err_t td_fm_sum(const char *path, uint32_t budget_ms, const td_fm_locks_t *locks, uint64_t *hashed,
                    uint64_t *size, bool *done, uint8_t sha256[32], uint32_t *id, td_fm_why_t *why);
esp_err_t td_fm_df(uint32_t budget_ms, uint64_t *free_bytes, uint64_t *total_bytes, unsigned *pct, bool *done,
                   td_fm_why_t *why);
/* [all builds] The card is about to be given away (reader mode, a new card session): settle and drop all state
 * (cwd-independent). In the recovery build: nothing to drop. */
void td_fm_forget(void);

#ifdef __cplusplus
}
#endif
