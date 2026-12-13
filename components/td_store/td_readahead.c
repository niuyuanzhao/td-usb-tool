#include "td_readahead.h"
#include <string.h>

static bool is_pow2(uint32_t v)
{
    return v != 0U && (v & (v - 1U)) == 0U;
}

static bool ra_usable(const td_readahead_t *ra)
{
    return ra && ra->buf && ra->window_bytes >= TD_READAHEAD_MIN_BYTES &&
           ra->window_bytes <= TD_READAHEAD_MAX_BYTES && is_pow2(ra->window_bytes) &&
           ra->slot_bytes == ra->window_bytes / TD_READAHEAD_SLOTS &&
           (ra->block_size == 512U || ra->block_size == 2048U) &&
           ra->block_count > 0U && ra->image_bytes == (uint64_t)ra->block_count * ra->block_size;
}

static void ra_sync_summary(td_readahead_t *ra)
{
    uint8_t cur = ra->active_slot & 1U;
    uint8_t other = (uint8_t)(cur ^ 1U);
    if (ra->slots[cur].valid) {
        ra->valid = true;
        ra->win_off = ra->slots[cur].off;
        ra->win_len = ra->slots[cur].len;
    } else if (ra->slots[other].valid) {
        ra->valid = true;
        ra->win_off = ra->slots[other].off;
        ra->win_len = ra->slots[other].len;
    } else {
        ra->valid = false;
        ra->win_off = 0U;
        ra->win_len = 0U;
    }
}

void td_readahead_init(td_readahead_t *ra, uint8_t *buf, uint32_t window_bytes,
                       uint8_t lun, uint16_t block_size, uint32_t block_count)
{
    if (!ra) {
        return;
    }
    memset(ra, 0, sizeof(*ra));
    ra->buf = buf;
    ra->window_bytes = window_bytes;
    ra->slot_bytes = window_bytes / TD_READAHEAD_SLOTS;
    ra->lun = lun;
    ra->block_size = block_size;
    ra->block_count = block_count;
    ra->image_bytes = (uint64_t)block_count * block_size;
}

void td_readahead_invalidate(td_readahead_t *ra)
{
    if (!ra) {
        return;
    }
    memset(ra->slots, 0, sizeof(ra->slots));
    ra->active_slot = 0U;
    ra->pending_slot = 0U;
    ra->valid = false;
    ra->win_off = 0U;
    ra->win_len = 0U;
    ra->have_last = false;
    ra->last_end = 0U;
    ra->sequential = false;
}

void td_readahead_on_write(td_readahead_t *ra, uint8_t lun)
{
    if (!ra || lun != ra->lun) {
        return;
    }
    td_readahead_invalidate(ra);
}

void td_readahead_on_eject(td_readahead_t *ra, uint8_t lun)
{
    if (!ra || lun != ra->lun) {
        return;
    }
    td_readahead_invalidate(ra);
}

void td_readahead_set_media(td_readahead_t *ra, uint8_t lun, uint16_t block_size, uint32_t block_count)
{
    if (!ra) {
        return;
    }
    ra->lun = lun;
    ra->block_size = block_size;
    ra->block_count = block_count;
    ra->image_bytes = (uint64_t)block_count * block_size;
    td_readahead_invalidate(ra);
}

td_ra_step_t td_readahead_plan(td_readahead_t *ra, uint8_t lun, uint64_t offset, uint32_t len)
{
    td_ra_step_t s = {.action = TD_RA_BYPASS};
    if (!ra || len == 0U) {
        return s;
    }
    if (lun != ra->lun) {
        td_readahead_invalidate(ra);
        return s;
    }
    if (!ra_usable(ra) || (offset % 512U) != 0U || (len % 512U) != 0U ||
        offset >= ra->image_bytes || len > ra->image_bytes - offset) {
        return s;
    }

    /* Check both slots (active slot first) for a cached hit covering `offset`. */
    for (uint8_t n = 0U; n < TD_READAHEAD_SLOTS; n++) {
        uint8_t idx = (uint8_t)((ra->active_slot + n) & 1U);
        const td_ra_slot_t *sl = &ra->slots[idx];
        if (sl->valid && offset >= sl->off && offset < sl->off + sl->len) {
            uint32_t in_slot = (uint32_t)(offset - sl->off);
            uint32_t avail = sl->len - in_slot;
            uint32_t take = len < avail ? len : avail;
            ra->sequential = ra->have_last && (offset == ra->last_end);
            ra->have_last = true;
            ra->last_end = offset + take;
            ra->active_slot = idx;
            ra_sync_summary(ra);
            s.action = TD_RA_HIT;
            s.slot_idx = idx;
            s.copy_off = (uint32_t)idx * ra->slot_bytes + in_slot;
            s.copy_len = take;
            return s;
        }
    }

    /* Miss: update sequential detector (contiguous continuation from the previous read's end). */
    bool seq = ra->have_last && (offset == ra->last_end);
    ra->sequential = seq;

    if (!seq) {
        /* First read at a new position: bypass the cache so random single-block probes do not
         * pay a full slot refill. Record last_end so the next contiguous read triggers refill. */
        ra->have_last = true;
        ra->last_end = offset + len;
        return s;
    }

    /* Sequential miss: choose an invalid slot or evict the LRU (other) slot. */
    uint8_t target;
    if (!ra->slots[0].valid && !ra->slots[1].valid) {
        target = 0U;
    } else if (!ra->slots[ra->active_slot & 1U].valid) {
        target = ra->active_slot & 1U;
    } else {
        target = (uint8_t)((ra->active_slot & 1U) ^ 1U);
    }

    /* Align slot start down to slot_bytes, clamp fill_len at image_bytes. */
    uint64_t mask = (uint64_t)(ra->slot_bytes - 1U);
    uint64_t fill_off = offset & ~mask;
    uint64_t remain = ra->image_bytes - fill_off;
    uint32_t fill_len = remain < ra->slot_bytes ? (uint32_t)remain : ra->slot_bytes;
    uint32_t in_slot = (uint32_t)(offset - fill_off);
    uint32_t avail = fill_len - in_slot;
    uint32_t take = len < avail ? len : avail;

    ra->have_last = true;
    ra->last_end = offset + take;
    ra->pending_slot = target;

    s.action = TD_RA_REFILL;
    s.slot_idx = target;
    s.fill_off = fill_off;
    s.fill_len = fill_len;
    s.copy_off = (uint32_t)target * ra->slot_bytes + in_slot;
    s.copy_len = take;
    return s;
}

void td_readahead_commit(td_readahead_t *ra, uint64_t fill_off, uint32_t fill_len)
{
    if (!ra || !ra_usable(ra) || fill_len == 0U || fill_len > ra->slot_bytes ||
        fill_off >= ra->image_bytes || fill_len > ra->image_bytes - fill_off) {
        return;
    }
    uint8_t idx = ra->pending_slot & 1U;
    uint8_t other = (uint8_t)(idx ^ 1U);
    if (ra->slots[other].valid && ra->slots[other].off == fill_off) {
        ra->slots[other] = (td_ra_slot_t){0};
    }
    ra->slots[idx].valid = true;
    ra->slots[idx].off = fill_off;
    ra->slots[idx].len = fill_len;
    ra->active_slot = idx;
    ra_sync_summary(ra);
}

bool td_readahead_prefetch_plan(const td_readahead_t *ra, uint8_t lun, uint64_t *fill_off,
                                uint32_t *fill_len, uint8_t **slot_buf, uint8_t *slot_idx)
{
    if (!ra || !ra_usable(ra) || lun != ra->lun || !ra->sequential) {
        return false;
    }
    uint8_t cur = ra->active_slot & 1U;
    const td_ra_slot_t *active = &ra->slots[cur];
    if (!active->valid) {
        return false;
    }
    if (active->off >= ra->image_bytes || ra->image_bytes - active->off <= ra->slot_bytes) {
        return false;
    }
    uint64_t next_off = active->off + ra->slot_bytes;
    uint64_t remain = ra->image_bytes - next_off;
    uint32_t want_len = remain < ra->slot_bytes ? (uint32_t)remain : ra->slot_bytes;
    uint8_t other_idx = (uint8_t)(cur ^ 1U);
    const td_ra_slot_t *other = &ra->slots[other_idx];
    if (other->valid && other->off == next_off && other->len == want_len) {
        return false;
    }
    if (fill_off) {
        *fill_off = next_off;
    }
    if (fill_len) {
        *fill_len = want_len;
    }
    if (slot_buf) {
        *slot_buf = ra->buf + (size_t)other_idx * ra->slot_bytes;
    }
    if (slot_idx) {
        *slot_idx = other_idx;
    }
    return true;
}

void td_readahead_prefetch_commit(td_readahead_t *ra, uint8_t slot_idx, uint64_t fill_off, uint32_t fill_len)
{
    if (!ra || !ra_usable(ra) || slot_idx >= TD_READAHEAD_SLOTS ||
        fill_len == 0U || fill_len > ra->slot_bytes ||
        fill_off >= ra->image_bytes || fill_len > ra->image_bytes - fill_off) {
        return;
    }
    uint8_t other = (uint8_t)(slot_idx ^ 1U);
    if (ra->slots[other].valid && ra->slots[other].off == fill_off) {
        ra->slots[other] = (td_ra_slot_t){0};
    }
    ra->slots[slot_idx].valid = true;
    ra->slots[slot_idx].off = fill_off;
    ra->slots[slot_idx].len = fill_len;
    ra_sync_summary(ra);
}

void td_readahead_prefetch_abort(td_readahead_t *ra, uint8_t slot_idx)
{
    if (!ra || slot_idx >= TD_READAHEAD_SLOTS) {
        return;
    }
    ra->slots[slot_idx] = (td_ra_slot_t){0};
    ra_sync_summary(ra);
}

const uint8_t *td_readahead_peek(const td_readahead_t *ra, uint8_t lun, uint64_t offset, uint32_t len)
{
    if (!ra || !ra_usable(ra) || lun != ra->lun || len == 0U) {
        return NULL;
    }
    for (uint8_t n = 0U; n < TD_READAHEAD_SLOTS; n++) {
        uint8_t idx = (uint8_t)((ra->active_slot + n) & 1U);
        const td_ra_slot_t *sl = &ra->slots[idx];
        if (sl->valid && offset >= sl->off && offset < sl->off + sl->len) {
            uint32_t in_slot = (uint32_t)(offset - sl->off);
            if (len <= sl->len - in_slot) {
                return ra->buf + (size_t)idx * ra->slot_bytes + in_slot;
            }
            return NULL;
        }
    }
    return NULL;
}

int32_t td_readahead_read(td_readahead_t *ra, uint8_t lun, uint64_t offset, void *out, uint32_t len,
                          td_ra_read_fn read_fn, void *ctx)
{
    if (!read_fn || (!out && len)) {
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    if (!ra || !ra_usable(ra)) {
        return read_fn(ctx, offset, out, len);
    }

    uint8_t *dst = (uint8_t *)out;
    uint32_t done = 0U;
    while (done < len) {
        uint64_t cur_off = offset + done;
        uint32_t cur_len = len - done;
        td_ra_step_t step = td_readahead_plan(ra, lun, cur_off, cur_len);
        if (step.action == TD_RA_BYPASS) {
            int32_t got = read_fn(ctx, cur_off, dst + done, cur_len);
            if (got != (int32_t)cur_len) {
                td_readahead_invalidate(ra);
                return -1;
            }
            done += cur_len;
        } else if (step.action == TD_RA_HIT) {
            memcpy(dst + done, ra->buf + step.copy_off, step.copy_len);
            done += step.copy_len;
        } else {
            /* TD_RA_REFILL: invalidate the target slot before overwriting its slice so a failed read
             * never leaves stale bytes marked valid. */
            uint8_t idx = step.slot_idx & 1U;
            td_readahead_prefetch_abort(ra, idx);
            int32_t got = read_fn(ctx, step.fill_off, ra->buf + (size_t)idx * ra->slot_bytes, step.fill_len);
            if (got != (int32_t)step.fill_len) {
                td_readahead_invalidate(ra);
                return -1;
            }
            td_readahead_commit(ra, step.fill_off, step.fill_len);
            memcpy(dst + done, ra->buf + step.copy_off, step.copy_len);
            done += step.copy_len;
        }
    }
    return (int32_t)len;
}

/* One row per worker job. uses_card_fs: reads or writes the card through FatFs/td_store (ACTIVATE verifies legacy
 * packages on the card; ANSWER_SET reads the set's answer.json to check the value; ANSWER_APPLY renders from the
 * card). writes_fs: may open td_store's write window (td_fm jobs, the separate seed build). */
typedef struct {
    td_job_urgency_t urgency;
    bool uses_card_fs;
    bool writes_fs;
} td_worker_job_attr_t;

static const td_worker_job_attr_t s_job_table[TD_WJOB_COUNT] = {
    /*                        urgency            card fs  writes fs */
    [TD_WJOB_SCAN]         = {TD_JOB_BACKGROUND, true,  false},
    [TD_WJOB_VERIFY]       = {TD_JOB_BACKGROUND, true,  false},
    [TD_WJOB_INSPECT]      = {TD_JOB_BACKGROUND, true,  false},
    [TD_WJOB_ACTIVATE]     = {TD_JOB_URGENT,     true,  false},
    [TD_WJOB_MOUNT]        = {TD_JOB_URGENT,     true,  false},
    [TD_WJOB_UMOUNT]       = {TD_JOB_URGENT,     false, false},
    [TD_WJOB_IMAGES]       = {TD_JOB_BACKGROUND, true,  false},
    [TD_WJOB_BOOT_CLEAR]   = {TD_JOB_URGENT,     false, false},
    [TD_WJOB_BOOT_RELEASE] = {TD_JOB_URGENT,     false, false},
    [TD_WJOB_TOOLS]        = {TD_JOB_URGENT,     false, false},
    [TD_WJOB_ANSWERS]      = {TD_JOB_BACKGROUND, true,  false},
    [TD_WJOB_ANSWER_SHOW]  = {TD_JOB_BACKGROUND, true,  false},
    [TD_WJOB_ANSWER_SET]   = {TD_JOB_URGENT,     true,  false},
    [TD_WJOB_ANSWER_APPLY] = {TD_JOB_URGENT,     true,  false},
    [TD_WJOB_SCRIPTS]      = {TD_JOB_BACKGROUND, true,  false},
    [TD_WJOB_SCRIPT_READ]  = {TD_JOB_URGENT,     true,  false},
    [TD_WJOB_SEED]         = {TD_JOB_URGENT,     true,  true},
    [TD_WJOB_FM]           = {TD_JOB_BACKGROUND, true,  true},
    [TD_WJOB_FM_SETTLE]    = {TD_JOB_BACKGROUND, true,  true},
    [TD_WJOB_READER_ON]    = {TD_JOB_URGENT,     false, false},
    [TD_WJOB_READER_OFF]   = {TD_JOB_URGENT,     false, false},
};

td_job_urgency_t td_worker_job_urgency(td_worker_job_t job)
{
    return (unsigned)job < TD_WJOB_COUNT ? s_job_table[job].urgency : TD_JOB_URGENT;
}

bool td_worker_job_uses_card_fs(td_worker_job_t job)
{
    return (unsigned)job < TD_WJOB_COUNT ? s_job_table[job].uses_card_fs : true;
}

bool td_worker_job_writes_fs(td_worker_job_t job)
{
    return (unsigned)job < TD_WJOB_COUNT && s_job_table[job].writes_fs;
}

bool td_worker_job_ready(td_job_urgency_t urgency, bool have_io, uint32_t last_io_ms,
                         uint32_t queued_ms, uint32_t now_ms, uint32_t quiet_ms, uint32_t max_defer_ms)
{
    if (urgency == TD_JOB_URGENT || !have_io) {
        return true;
    }
    if ((uint32_t)(now_ms - last_io_ms) >= quiet_ms) {
        return true;
    }
    if ((uint32_t)(now_ms - queued_ms) >= max_defer_ms) {
        return true;
    }
    return false;
}

uint32_t td_worker_job_wait_ms(td_job_urgency_t urgency, bool have_io, uint32_t last_io_ms,
                               uint32_t queued_ms, uint32_t now_ms, uint32_t quiet_ms, uint32_t max_defer_ms)
{
    if (td_worker_job_ready(urgency, have_io, last_io_ms, queued_ms, now_ms, quiet_ms, max_defer_ms)) {
        return 0U;
    }
    uint32_t io_rem = quiet_ms - (uint32_t)(now_ms - last_io_ms);
    uint32_t defer_rem = max_defer_ms - (uint32_t)(now_ms - queued_ms);
    return io_rem < defer_rem ? io_rem : defer_rem;
}

bool td_worker_lazy_scan_due(bool scan_done, bool mounted, bool busy, bool have_io,
                             uint32_t boot_ms, uint32_t last_io_ms, uint32_t now_ms, uint32_t idle_ms)
{
    if (scan_done || mounted || busy) {
        return false;
    }
    uint32_t ref_ms = have_io ? last_io_ms : boot_ms;
    return (uint32_t)(now_ms - ref_ms) >= idle_ms;
}

bool td_trace_save_due(bool trace_due, bool has_non_handoff)
{
    return trace_due && has_non_handoff;
}

td_sd_retry_action_t td_sd_retry_decide(uint32_t failures, uint32_t elapsed_ms,
                                        uint32_t budget_ms, uint32_t max_attempts)
{
    if (failures == 0U || failures >= max_attempts || elapsed_ms >= budget_ms) {
        return TD_SD_RETRY_STOP;
    }
    if (failures == 2U) {
        return TD_SD_RETRY_RECOVER;
    }
    return TD_SD_RETRY_BACKOFF;
}
