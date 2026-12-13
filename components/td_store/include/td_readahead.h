/* Pure C read-ahead window and Core-1 worker scheduling policy for streamed media.
 * No FreeRTOS, FatFs or ESP-IDF runtime dependencies, so all rules are host-tested. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Double-window aligned read-ahead cache (default 16 KiB = 2 x 8 KiB slots, up to 32 KiB = 2 x 16 KiB)
 * for read-only streamed LUN 0 transfers. The caller supplies and owns the backing buffer (allocated in
 * DMA-capable internal RAM only while a read-only streamed image is mounted, and freed on unmount). */
#define TD_READAHEAD_DEFAULT_BYTES 16384U
#define TD_READAHEAD_MAX_BYTES     32768U
#define TD_READAHEAD_MIN_BYTES     1024U
#define TD_READAHEAD_SLOTS         2U

typedef struct {
    bool valid;            /* slot holds bytes [off, off + len) */
    uint64_t off;
    uint32_t len;
} td_ra_slot_t;

typedef struct {
    uint8_t *buf;          /* caller-owned window buffer, or NULL when disabled */
    uint32_t window_bytes; /* total buffer size in bytes (power of two, 1024..32768) */
    uint32_t slot_bytes;   /* bytes per slot (window_bytes / 2; power of two >= 512) */
    uint16_t block_size;   /* logical block size: 512 or 2048 */
    uint32_t block_count;  /* logical block count of the mounted LUN */
    uint8_t lun;           /* LUN this state is bound to */
    uint64_t image_bytes;  /* block_count * block_size */

    td_ra_slot_t slots[TD_READAHEAD_SLOTS];
    uint8_t active_slot;   /* most recently hit or refilled slot (0 or 1) */
    uint8_t pending_slot;  /* slot targeted by the most recent TD_RA_REFILL plan */

    bool valid;            /* summary: true if at least one slot is valid (matches slots[active_slot]) */
    uint64_t win_off;
    uint32_t win_len;

    bool have_last;        /* sequential detector: end of the previous read request */
    uint64_t last_end;
    bool sequential;       /* true once two consecutive reads are contiguous (next starts where last ended) */
} td_readahead_t;

/* Action returned by td_readahead_plan() for a requested byte range [offset, offset + len). */
typedef enum {
    TD_RA_BYPASS = 0, /* read straight from the medium into the caller's buffer */
    TD_RA_HIT,        /* prefix [offset, offset + copy_len) sits in a valid slot at buf + copy_off */
    TD_RA_REFILL,     /* refill slot_idx from medium at [fill_off, fill_off + fill_len), then copy from buf + copy_off */
} td_ra_action_t;

typedef struct {
    td_ra_action_t action;
    uint64_t fill_off; /* TD_RA_REFILL: slot-aligned byte offset to read into buf + slot_idx * slot_bytes */
    uint32_t fill_len; /* TD_RA_REFILL: bytes to read (clamped at image_bytes, always a multiple of 512) */
    uint32_t copy_off; /* TD_RA_HIT / TD_RA_REFILL: byte offset inside ra->buf where the served prefix starts */
    uint32_t copy_len; /* TD_RA_HIT / TD_RA_REFILL: bytes served from the window for this step */
    uint8_t slot_idx;  /* TD_RA_HIT / TD_RA_REFILL: slot index (0 or 1) */
} td_ra_step_t;

/* Bind (or rebind) the read-ahead state to a mounted LUN. Always invalidates any cached window and
 * resets sequential tracking. Passing buf == NULL or window_bytes == 0 disables caching cleanly. */
void td_readahead_init(td_readahead_t *ra, uint8_t *buf, uint32_t window_bytes,
                       uint8_t lun, uint16_t block_size, uint32_t block_count);

/* Discard cached data and sequential state (mount change, LUN change, eject, size change, I/O error). */
void td_readahead_invalidate(td_readahead_t *ra);

/* Invalidate on a write to `lun` (no-op if `lun != ra->lun`). */
void td_readahead_on_write(td_readahead_t *ra, uint8_t lun);

/* Invalidate on eject / tray open of `lun` (no-op if `lun != ra->lun`). */
void td_readahead_on_eject(td_readahead_t *ra, uint8_t lun);

/* Update media geometry on mount change, LUN change, or size change; always invalidates. */
void td_readahead_set_media(td_readahead_t *ra, uint8_t lun, uint16_t block_size, uint32_t block_count);

/* Decide how to serve the next piece of a read [offset, offset + len) on `lun` (read-only path).
 * - If `lun != ra->lun`, invalidates and returns TD_RA_BYPASS.
 * - If `offset` lies inside the valid window, returns TD_RA_HIT for the covered prefix (up to len).
 * - Otherwise checks whether `offset == last_end` (sequential). Non-sequential misses bypass the
 *   window so single-block random reads do not pay a full window refill; sequential misses return
 *   TD_RA_REFILL aligned down to window_bytes and clamped to image_bytes. */
td_ra_step_t td_readahead_plan(td_readahead_t *ra, uint8_t lun, uint64_t offset, uint32_t len);

/* Record that the TD_RA_REFILL returned by td_readahead_plan succeeded and the target slot holds [fill_off, fill_off+fill_len). */
void td_readahead_commit(td_readahead_t *ra, uint64_t fill_off, uint32_t fill_len);

/* Plan an asynchronous/idle prefetch of the next sequential slot following the active slot.
 * Returns true when `ra` is in sequential mode, active slot S is valid, end_off = slots[S].off + slot_bytes
 * lies before image_bytes, and the other slot (S ^ 1) does not already hold end_off. On true, writes
 * fill_off, fill_len (clamped to image_bytes), slot_buf (buf + (S ^ 1) * slot_bytes), and slot_idx (S ^ 1). */
bool td_readahead_prefetch_plan(const td_readahead_t *ra, uint8_t lun, uint64_t *fill_off,
                                uint32_t *fill_len, uint8_t **slot_buf, uint8_t *slot_idx);

/* Commit a completed prefetch into `slot_idx` without disturbing the active slot or sequential state. */
void td_readahead_prefetch_commit(td_readahead_t *ra, uint8_t slot_idx, uint64_t fill_off, uint32_t fill_len);

/* Invalidate a single slot before overwriting its buffer or after a failed/cancelled prefetch. */
void td_readahead_prefetch_abort(td_readahead_t *ra, uint8_t slot_idx);

/* Zero-copy slice lookup: returns a direct pointer into the cached slot if [offset, offset + len)
 * lies wholly within one valid slot for `lun`, or NULL otherwise. */
const uint8_t *td_readahead_peek(const td_readahead_t *ra, uint8_t lun, uint64_t offset, uint32_t len);

/* Medium read callback for td_readahead_read: reads `size` bytes at `byte_off` into `dst`; returns `size` on success, < 0 on error. */
typedef int32_t (*td_ra_read_fn)(void *ctx, uint64_t byte_off, void *dst, uint32_t size);

/* Complete a read of `len` bytes at `offset` on `lun` into `out` using the read-ahead window (or bypassing it).
 * Returns (int32_t)len on success, or -1 on error (invalidates the window on any medium read failure). */
int32_t td_readahead_read(td_readahead_t *ra, uint8_t lun, uint64_t offset, void *out, uint32_t len,
                          td_ra_read_fn read_fn, void *ctx);

/* ---- Worker scheduling policy (Core-1 storage worker) ----
 * Classifies control jobs as urgent vs background and bounds how long a background job defers
 * to active streaming I/O before running anyway. Pure C so the policy is host-tested directly. */
#define TD_WORKER_QUIET_MS     200U  /* wait until streaming I/O has been quiet this long */
#define TD_WORKER_MAX_DEFER_MS 2000U /* never starve a background job beyond this bound */
#define TD_LAZY_SCAN_IDLE_MS   3000U /* run the initial boot scan once USB has been quiet this long */

typedef enum {
    TD_JOB_URGENT = 0,     /* I/O-adjacent or host-visible state change: run immediately */
    TD_JOB_BACKGROUND = 1, /* listings, scan, inspect, verify: defer while streaming is active */
} td_job_urgency_t;

typedef enum {
    TD_WJOB_SCAN = 0,
    TD_WJOB_VERIFY,
    TD_WJOB_INSPECT,
    TD_WJOB_ACTIVATE,
    TD_WJOB_MOUNT,
    TD_WJOB_UMOUNT,
    TD_WJOB_IMAGES,
    TD_WJOB_BOOT_CLEAR,
    TD_WJOB_BOOT_RELEASE,
    TD_WJOB_TOOLS,
    TD_WJOB_ANSWERS,
    TD_WJOB_ANSWER_SHOW,
    TD_WJOB_ANSWER_SET,
    TD_WJOB_ANSWER_APPLY,
    TD_WJOB_SCRIPTS,
    TD_WJOB_SCRIPT_READ,
    TD_WJOB_SEED,
    TD_WJOB_FM,          /* one file-manager operation (td_fm.h): background, yields to a host stream (2 s cap) */
    TD_WJOB_FM_SETTLE,   /* td_fm_settle as its own job: background */
    TD_WJOB_READER_ON,   /* hand the whole card to the computer as a card reader: urgent */
    TD_WJOB_READER_OFF,  /* take it back (the power-on restore): urgent */
    TD_WJOB_COUNT,
} td_worker_job_t;

/* Table-driven classification of every Core-1 worker job: one row per job with its urgency, whether it reads or
 * writes the card through FatFs/td_store (refused while the card is lent to the computer in reader mode), and
 * whether it may write the file system (the file-manager and seed jobs, the only ones that open td_store's write
 * window). Out-of-range ids: urgent, uses the card file system, never writes it. */
td_job_urgency_t td_worker_job_urgency(td_worker_job_t job);
bool td_worker_job_uses_card_fs(td_worker_job_t job);
bool td_worker_job_writes_fs(td_worker_job_t job);

/* Whether a queued job of `urgency` should run now or stay deferred.
 * - Urgent jobs always run immediately.
 * - Background jobs run immediately if no streamed read occurred yet (`!have_io`), or at least
 *   `quiet_ms` elapsed since `last_io_ms`, or the job has waited at least `max_defer_ms` since `queued_ms`.
 * Uses modular uint32_t subtraction so millisecond wrap-around is safe. */
bool td_worker_job_ready(td_job_urgency_t urgency, bool have_io, uint32_t last_io_ms,
                         uint32_t queued_ms, uint32_t now_ms, uint32_t quiet_ms, uint32_t max_defer_ms);

/* How many ms the worker should wait at most before re-checking a deferred background job
 * (0 if it is already ready). */
uint32_t td_worker_job_wait_ms(td_job_urgency_t urgency, bool have_io, uint32_t last_io_ms,
                               uint32_t queued_ms, uint32_t now_ms, uint32_t quiet_ms, uint32_t max_defer_ms);

/* Lazy boot scan trigger: run once when no scan has happened yet, no streamed image is mounted,
 * the worker is not busy, and USB has been idle (no I/O) for at least `idle_ms` since `boot_ms` / `last_io_ms`. */
bool td_worker_lazy_scan_due(bool scan_done, bool mounted, bool busy, bool have_io,
                             uint32_t boot_ms, uint32_t last_io_ms, uint32_t now_ms, uint32_t idle_ms);

/* Trace save filter (main/trace_store.c): a snapshot is written only when the flight recorder reports one due
 * (td_trace_due: unsaved anomaly, bus quiet for TD_TRACE_SAVE_IDLE_MS, gap since the last save) AND at least one
 * anomaly since the last save is not a bare TD_TRACE_R_HANDOFF (a normal OS handoff bus reset). */
#define TD_TRACE_SAVE_IDLE_MS 10000U
#define TD_TRACE_SAVE_GAP_MS  10000U

bool td_trace_save_due(bool trace_due, bool has_non_handoff);

/* ---- Bounded SD retry policy ---- */
#define TD_SD_RETRY_ATTEMPTS   4U
#define TD_SD_RETRY_BUDGET_MS  2000U
#define TD_SD_RETRY_BACKOFF_MS 10U

typedef enum {
    TD_SD_RETRY_STOP = 0,    /* stop retrying (budget exhausted or max attempts reached) */
    TD_SD_RETRY_BACKOFF,     /* wait TD_SD_RETRY_BACKOFF_MS and retry */
    TD_SD_RETRY_RECOVER,     /* call td_sd_recover() on the second failure, then retry if within budget */
} td_sd_retry_action_t;

/* Decide what to do after `failures` consecutive retryable card I/O failures (1-based)
 * when `elapsed_ms` ms have passed since the start of the first attempt. */
td_sd_retry_action_t td_sd_retry_decide(uint32_t failures, uint32_t elapsed_ms,
                                        uint32_t budget_ms, uint32_t max_attempts);

#ifdef __cplusplus
}
#endif
