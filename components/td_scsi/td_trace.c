#include "td_trace.h"
#include <stdio.h>
#include <string.h>

static uint16_t sat16(uint32_t v) { return v > 0xFFFFU ? 0xFFFFU : (uint16_t)v; }

static td_trace_rec_t *push(td_trace_t *tr, uint32_t now_ms, uint8_t kind)
{
    td_trace_rec_t *r = &tr->rec[tr->total % TD_TRACE_LIVE];
    memset(r, 0, sizeof(*r));
    r->t_ms = now_ms;
    r->kind = kind;
    tr->total++;
    tr->last_ms = now_ms;
    return r;
}

/* The command awaiting its CSW, if it is still in the ring. */
static td_trace_rec_t *open_rec(td_trace_t *tr)
{
    if (!tr->open || tr->total - (tr->open - 1U) > TD_TRACE_LIVE) { return NULL; }
    return &tr->rec[(tr->open - 1U) % TD_TRACE_LIVE];
}

static void anomaly(td_trace_t *tr, uint32_t reason)
{
    tr->reasons |= reason;
    tr->anomaly_seq++;
}

void td_trace_clear(td_trace_t *tr)
{
    memset(tr, 0, sizeof(*tr));
    tr->magic = TD_TRACE_MAGIC;
}

void td_trace_init(td_trace_t *tr, uint32_t now_ms, uint32_t detail)
{
    if (tr->magic != TD_TRACE_MAGIC) {
        td_trace_clear(tr);
    } else {
        tr->open = 0;  /* a command open before the restart never gets its CSW */
    }
    td_trace_rec_t *r = push(tr, now_ms, TD_TRACE_START);
    r->host_len = detail;
    tr->since_reset = 0;
}

void td_trace_begin(td_trace_t *tr, uint32_t now_ms, uint8_t lun, uint8_t opcode, uint32_t host_len, bool in,
                    uint32_t lba, uint32_t blocks, uint32_t di)
{
    td_trace_rec_t *r = push(tr, now_ms, TD_TRACE_CMD);
    r->lun = lun;
    r->opcode = opcode;
    r->host_len = host_len;
    r->flags = in ? TD_TRACE_F_IN : 0;
    r->lba = lba;
    r->blocks = sat16(blocks);
    r->di = di;
    tr->open = tr->total;  /* 1 + its index */
    tr->counts.cmds++;
    tr->since_reset++;
}

void td_trace_flag(td_trace_t *tr, uint8_t flags)
{
    td_trace_rec_t *r = open_rec(tr);
    if (!r) { return; }
    if ((flags & (TD_TRACE_F_STALL_IN | TD_TRACE_F_STALL_OUT)) && !(r->flags & (TD_TRACE_F_STALL_IN | TD_TRACE_F_STALL_OUT))) {
        tr->counts.stalls++;
    }
    if ((flags & TD_TRACE_F_MEDIUM) && !(r->flags & TD_TRACE_F_MEDIUM)) {
        tr->counts.medium++;
        anomaly(tr, TD_TRACE_R_MEDIUM);
    }
    r->flags |= flags;
}

static void close_open(td_trace_t *tr, uint32_t now_ms)
{
    td_trace_rec_t *r = open_rec(tr);
    if (r) {
        uint32_t dur = now_ms - r->t_ms;
        r->dur_ms = sat16(dur);
        if (dur > tr->counts.max_ms) { tr->counts.max_ms = dur; }
        tr->last_ms = now_ms;
    }
    tr->open = 0;
}

void td_trace_end(td_trace_t *tr, uint32_t now_ms, uint8_t status, uint32_t moved, uint8_t key, uint8_t asc,
                  uint8_t ascq)
{
    td_trace_rec_t *r = open_rec(tr);
    if (!r) { tr->open = 0; return; }
    r->status = status;
    r->moved = moved;
    if (status) {
        r->key = key;
        r->asc = asc;
        r->ascq = ascq;
        tr->counts.failed++;
    }
    if (status == 2) {
        tr->counts.phase++;
        anomaly(tr, TD_TRACE_R_PHASE);
    }
    if (status == 1 && key == 0x06 && asc == 0x28) { anomaly(tr, TD_TRACE_R_UA); }
    close_open(tr, now_ms);
}

void td_trace_event(td_trace_t *tr, uint32_t now_ms, td_trace_kind_t kind, uint32_t detail)
{
    if (kind == TD_TRACE_MSR || kind == TD_TRACE_BUS_RESET || kind == TD_TRACE_BAD_CBW) {
        td_trace_flag(tr, TD_TRACE_F_ABORTED);
        close_open(tr, now_ms);
    }
    td_trace_rec_t *r = push(tr, now_ms, (uint8_t)kind);
    r->host_len = detail;
    switch (kind) {
    case TD_TRACE_MSR: tr->counts.msr++; anomaly(tr, TD_TRACE_R_MSR); break;
    case TD_TRACE_CLEAR_IN: case TD_TRACE_CLEAR_OUT: tr->counts.clears++; break;
    case TD_TRACE_BAD_CBW: tr->counts.bad_cbw++; anomaly(tr, TD_TRACE_R_BAD_CBW); break;
    case TD_TRACE_BUS_RESET:
        tr->counts.bus_resets++;
        if (tr->since_reset) { anomaly(tr, TD_TRACE_R_HANDOFF); }
        tr->since_reset = 0;
        break;
    default: break;
    }
}

bool td_trace_due(const td_trace_t *tr, uint32_t saved_seq, uint32_t last_save_ms, bool saved_before,
                  uint32_t now_ms, uint32_t idle_ms, uint32_t min_gap_ms)
{
    if (tr->magic != TD_TRACE_MAGIC || tr->anomaly_seq == saved_seq || tr->open) { return false; }
    if (now_ms - tr->last_ms < idle_ms) { return false; }
    return !saved_before || now_ms - last_save_ms >= min_gap_ms;
}

const td_trace_rec_t *td_trace_latest(const td_trace_t *tr, uint32_t n, uint32_t i)
{
    uint32_t have = tr->total < TD_TRACE_LIVE ? tr->total : TD_TRACE_LIVE;
    if (n > have) { n = have; }
    if (i >= n) { return NULL; }
    return &tr->rec[(tr->total - n + i) % TD_TRACE_LIVE];
}

uint32_t td_trace_snapshot(const td_trace_t *tr, uint32_t now_ms, td_trace_snap_t *out)
{
    uint32_t seq = tr->anomaly_seq;
    memset(out, 0, sizeof(*out));
    out->version = 1;
    out->saved_ms = now_ms;
    out->reasons = tr->reasons;
    out->total = tr->total;
    out->counts = tr->counts;
    for (uint32_t i = 0; i < TD_TRACE_KEEP; i++) {
        const td_trace_rec_t *r = td_trace_latest(tr, TD_TRACE_KEEP, i);
        if (!r) { break; }
        out->rec[out->count++] = *r;
    }
    return seq;
}

static const char *kind_name(uint8_t kind)
{
    static const char *const names[] = {"?", "cmd", "msr", "clr-in", "clr-out", "reset", "badcbw", "start"};
    return kind < sizeof(names) / sizeof(names[0]) ? names[kind] : "?";
}

void td_trace_format(const td_trace_rec_t *r, char *out, unsigned size)
{
    if (r->kind != TD_TRACE_CMD) {
        snprintf(out, size, "t %lu %s d=%lu", (unsigned long)r->t_ms, kind_name(r->kind), (unsigned long)r->host_len);
        return;
    }
    char f[6] = "-----";
    if (r->flags & TD_TRACE_F_IN) { f[0] = 'i'; }
    if (r->flags & TD_TRACE_F_STALL_IN) { f[1] = 'S'; }
    if (r->flags & TD_TRACE_F_STALL_OUT) { f[2] = 's'; }
    if (r->flags & TD_TRACE_F_MEDIUM) { f[3] = 'M'; }
    if (r->flags & TD_TRACE_F_ABORTED) { f[4] = 'A'; }
    snprintf(out, size, "t %lu cmd l%u %02x lba=%lu n=%u hi=%lu di=%lu mv=%lu st=%u s=%x/%02x/%02x ms=%u f=%s",
             (unsigned long)r->t_ms, r->lun, r->opcode, (unsigned long)r->lba, r->blocks, (unsigned long)r->host_len,
             (unsigned long)r->di, (unsigned long)r->moved, r->status, r->key, r->asc, r->ascq, r->dur_ms, f);
}
