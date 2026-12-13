#include "td_bot.h"
#include <string.h>

enum { ST_CMD, ST_DATA_IN, ST_DATA_OUT, ST_STATUS, ST_STATUS_SENT, ST_NEED_RESET };
/* Buffer states. IN: FREE -> IO (being filled) -> READY -> BUS (being sent) -> FREE.
 * OUT: FREE -> BUS (being received) -> READY (holds host data) -> IO (being written) -> FREE. */
enum { B_FREE, B_IO, B_READY, B_BUS };

#define CBW_SIGNATURE 0x43425355U
#define CSW_SIGNATURE 0x53425355U
#define CBW_BYTES 31U
#define CSW_BYTES 13U
#define PACKET 64U

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t now_ms(const td_bot_t *b) { return b->ops->now_ms ? b->ops->now_ms(b->ctx) : 0; }
static void trace_event(td_bot_t *b, td_trace_kind_t kind, uint32_t detail)
{
    if (b->trace) { td_trace_event(b->trace, now_ms(b), kind, detail); }
}

static bool xfer(td_bot_t *b, bool in, uint8_t *buf, uint32_t len)
{
    if (!b->ops->xfer(b->ctx, in, buf, len)) {
        return false;
    }
    if (in) {
        b->in_busy = true;
    } else {
        b->out_busy = true;
        b->out_buf = buf;
    }
    return true;
}

/* A stall aborts whatever was queued on that endpoint; the host clears it with CLEAR FEATURE. */
static void stall(td_bot_t *b, bool in)
{
    b->ops->stall(b->ctx, in);
    if (b->trace) { td_trace_flag(b->trace, in ? TD_TRACE_F_STALL_IN : TD_TRACE_F_STALL_OUT); }
    if (in) {
        b->in_stalled = true;
        b->in_busy = false;
    } else {
        b->out_stalled = true;
        b->out_busy = false;
        b->cbw_armed = false;
    }
}

/* Request numbers stay within 31 bits, never 0, so a completion fits one pointer-sized word with its result. */
static uint32_t next_seq(td_bot_t *b)
{
    b->seq = (b->seq + 1U) & 0x7FFFFFFFU;
    if (!b->seq) {
        b->seq = 1;
    }
    return b->seq;
}

static void reset_data(td_bot_t *b)
{
    b->total = b->moved = b->queued = b->done = 0;
    b->stall_after = b->failed = b->io_busy = b->pumping = false;
    memset(b->bstate, B_FREE, sizeof(b->bstate));
    memset(b->blen, 0, sizeof(b->blen));
    memset(b->boff, 0, sizeof(b->boff));
    b->next_bus = b->next_io = 0;
    b->io_seq = 0;  /* any producer request still running is stale */
}

static void prime_cbw(td_bot_t *b)
{
    b->state = ST_CMD;
    if (!b->out_stalled && !b->out_busy) {
        /* DWC2 Buffer DMA requires OUT DOEPTSIZ.XferSize to be a multiple of wMaxPacketSize (64 B).
         * Using dedicated cbw_buf also prevents BOMSR from colliding with an in-flight Bulk-IN on buf[0]. */
        b->cbw_armed = xfer(b, false, b->cbw_buf, PACKET);
    }
}

static void need_reset(td_bot_t *b, uint32_t detail)
{
    /* An invalid CBW: both endpoints stay stalled until Reset Recovery (BOT 6.6.1). */
    trace_event(b, TD_TRACE_BAD_CBW, detail);
    b->state = ST_NEED_RESET;
    stall(b, true);
    stall(b, false);
    b->phase_errors++;
}

static void send_csw(td_bot_t *b)
{
    uint8_t *c = b->csw_buf;
    uint32_t residue = b->host_len > b->moved ? b->host_len - b->moved : 0U;
    put_le32(c, CSW_SIGNATURE);
    put_le32(&c[4], b->tag);
    put_le32(&c[8], residue);
    c[12] = b->status;
    b->state = ST_STATUS_SENT;
    if (b->trace) {
        const td_sense_t *sense = b->lun < TD_SCSI_LUNS ? &b->scsi->lun[b->lun].sense : NULL;
        td_trace_end(b->trace, now_ms(b), b->status, b->moved, sense ? sense->key : 0, sense ? sense->asc : 0,
                     sense ? sense->ascq : 0);
    }
    if (!xfer(b, true, c, CSW_BYTES)) {
        need_reset(b, 0);
    }
}

static void status_phase(td_bot_t *b)
{
    b->state = ST_STATUS;
    if (!b->in_stalled && !b->in_busy) {
        send_csw(b);
    }  /* else the CSW goes out once the host clears the halt or a stale IN finishes */
}

static void phase_error(td_bot_t *b)
{
    b->status = 2;
    b->phase_errors++;
}

static void failed_at(td_bot_t *b, uint8_t i, bool write)
{
    b->failed = true;
    if (b->status == 0) {
        b->status = 1;
    }
    b->medium_errors++;
    if (b->trace) { td_trace_flag(b->trace, TD_TRACE_F_MEDIUM); }
    td_scsi_medium_error(b->scsi, b->lun, b->plan.lba + (uint32_t)(b->boff[i] / b->plan.unit), write);
}

static void end_in(td_bot_t *b)
{
    b->moved = b->done;
    if (b->failed) {
        if (b->done < b->host_len) {
            stall(b, true);  /* failed short of Hi: stall Bulk-IN so the host ends the data phase */
        }
        status_phase(b);
        return;
    }
    if (b->stall_after) {
        /* USB MSC BOT 1.0 §6.7.2 (p. 20), Case (4)/(5) (Hi > Di): "If the device actually transfers less data
         * than the host indicated, then: The device may end the transfer with a short packet. The device shall
         * STALL the Bulk-In pipe." The host accepts the data, clears the halt (before CSW, step 3 or 5), and
         * reads the CSW. */
        b->stall_after = false;
        stall(b, true);
    }
    status_phase(b);
}

static void end_out(td_bot_t *b)
{
    bool more_on_bus = b->moved < b->host_len;
    if (b->plan.stream) {
        b->moved = b->done;  /* BOT 1.0 §6.7.3: residue reflects bytes actually committed to the medium */
    }
    if (more_on_bus && (b->failed || b->stall_after)) {
        stall(b, false);  /* refuse the rest of the host's data */
    }
    status_phase(b);
}

static void pump_in(td_bot_t *b)
{
    if (b->pumping) {
        return;  /* a synchronous completion inside ops->io: the loop below picks it up */
    }
    b->pumping = true;
    bool progress = true;
    while (progress && b->state == ST_DATA_IN) {
        progress = false;
        uint8_t s = b->next_bus;
        if (!b->in_busy && b->bstate[s] == B_READY) {
            b->bstate[s] = B_BUS;
            if (!xfer(b, true, b->buf[s], b->blen[s])) {
                b->bstate[s] = B_FREE;
                failed_at(b, s, false);
            }
            progress = true;
        }
        uint8_t f = b->next_io;
        if (b->plan.stream && !b->io_busy && !b->failed && b->queued < b->total && b->bstate[f] == B_FREE) {
            uint32_t len = b->total - b->queued < TD_BOT_CHUNK ? b->total - b->queued : TD_BOT_CHUNK;
            b->bstate[f] = B_IO;
            b->boff[f] = b->queued;
            b->blen[f] = len;
            b->queued += len;
            b->io_busy = true;
            b->io_seq = next_seq(b);
            b->next_io ^= 1U;
            td_bot_io_t req = {.seq = b->io_seq, .lun = b->lun, .write = false, .plan = b->plan,
                               .offset = b->boff[f], .buf = b->buf[f], .len = len};
            b->ops->io(b->ctx, &req);
            progress = true;
        }
        if (b->done == b->total ||
            (b->failed && !b->in_busy && !b->io_busy && b->bstate[b->next_bus] != B_READY)) {
            end_in(b);
        }
    }
    b->pumping = false;
}

static void pump_out(td_bot_t *b)
{
    if (b->pumping) {
        return;
    }
    b->pumping = true;
    bool progress = true;
    while (progress && b->state == ST_DATA_OUT) {
        progress = false;
        uint8_t r = b->next_bus;
        if (!b->out_busy && !b->failed && b->queued < b->total && b->bstate[r] == B_FREE) {
            uint32_t len = b->total - b->queued < TD_BOT_CHUNK ? b->total - b->queued : TD_BOT_CHUNK;
            b->bstate[r] = B_BUS;
            b->boff[r] = b->queued;
            b->blen[r] = len;
            if (xfer(b, false, b->buf[r], len)) {
                b->queued += len;
            } else {
                b->bstate[r] = B_FREE;
                failed_at(b, r, true);
            }
            progress = true;
        }
        uint8_t w = b->next_io;
        if (b->plan.stream && !b->io_busy && !b->failed && b->bstate[w] == B_READY) {
            b->bstate[w] = B_IO;
            b->io_busy = true;
            b->io_seq = next_seq(b);
            b->next_io ^= 1U;
            td_bot_io_t req = {.seq = b->io_seq, .lun = b->lun, .write = true, .plan = b->plan,
                               .offset = b->boff[w], .buf = b->buf[w], .len = b->blen[w]};
            b->ops->io(b->ctx, &req);
            progress = true;
        }
        if (b->done == b->total || (b->failed && !b->out_busy && !b->io_busy)) {
            end_out(b);
        }
    }
    b->pumping = false;
}

/* Compare what the host expects (CBW length and direction) with what the command needs: the thirteen cases
 * of BOT 6.7. A short final packet ends a shorter IN transfer by itself; otherwise the endpoint stalls. */
static void start_data(td_bot_t *b)
{
    td_dir_t dev = b->plan.dir;
    uint32_t need = b->plan.length;
    if (b->host_len == 0) {  /* 1: Hn = Dn; 2, 3: Hn < Di, Hn < Do */
        if (dev != TD_DIR_NONE) {
            phase_error(b);
        }
        status_phase(b);
        return;
    }
    if (b->host_in) {
        if (dev != TD_DIR_IN || (b->plan.stream && need > b->host_len)) {
            /* 4: Hi > Dn; 8: Hi <> Do; 7 for a medium stream: nothing sent, phase error */
            if (dev != TD_DIR_NONE) {
                phase_error(b);
            }
            stall(b, true);
            status_phase(b);
            return;
        }
        if (need > b->host_len) {  /* 7: Hi < Di for a small response: the first Hi bytes, phase error */
            need = b->host_len;
            phase_error(b);
        }
        b->total = need;
        b->stall_after = need > 0 && need < b->host_len;  /* 5: Hi > Di -> shall STALL Bulk-IN (BOT 1.0 §6.7.2 p. 20) */
        b->state = ST_DATA_IN;
        if (!b->plan.stream) {  /* the response is in buffer 0 */
            b->bstate[0] = B_READY;
            b->blen[0] = need;
            b->queued = need;
        }
        pump_in(b);
        return;
    }
    if (dev != TD_DIR_OUT || need > b->host_len) {
        /* 9: Ho > Dn; 10: Ho <> Di; 13: Ho < Do — refused before any byte is written */
        if (dev != TD_DIR_NONE) {
            phase_error(b);
        }
        stall(b, false);
        status_phase(b);
        return;
    }
    b->total = need;
    b->stall_after = need < b->host_len;  /* 11: Ho > Do */
    b->state = ST_DATA_OUT;
    if (!b->plan.stream) {  /* a parameter list: one transfer into buffer 0 */
        /* Round OUT DMA transfer length up to wMaxPacketSize (clamped to TD_BOT_CHUNK) so DWC2 DMA never
         * truncates an oversized OUT packet; bus_done_out still checks len != b->total. */
        uint32_t arm = (need + PACKET - 1U) & ~(PACKET - 1U);
        if (arm > TD_BOT_CHUNK) {
            arm = TD_BOT_CHUNK;
        }
        b->bstate[0] = B_BUS;
        b->blen[0] = need;
        if (xfer(b, false, b->buf[0], arm)) {
            b->queued = need;
        } else {
            b->bstate[0] = B_FREE;
            phase_error(b);
            end_out(b);
        }
        return;
    }
    pump_out(b);
}

static void on_cbw(td_bot_t *b, const uint8_t *cbw, uint32_t len)
{
    uint8_t cblen = len == CBW_BYTES ? (uint8_t)(cbw[14] & 0x1FU) : 0;
    /* BOT 1.0 §6.2.2: valid CBW is 31 bytes with valid signature, CDB length 1..16, and zero reserved bits. */
    if (len != CBW_BYTES || le32(cbw) != CBW_SIGNATURE || cblen < 1U || cblen > 16U ||
        (cbw[12] & 0x7FU) != 0 || (cbw[13] & 0xF0U) != 0 || (cbw[14] & 0xE0U) != 0) {
        need_reset(b, len);
        return;
    }
    b->tag = le32(&cbw[4]);
    b->host_len = le32(&cbw[8]);
    b->host_in = (cbw[12] & 0x80U) != 0;
    b->lun = cbw[13] & 0x0FU;
    memset(b->cdb, 0, sizeof(b->cdb));
    memcpy(b->cdb, &cbw[15], cblen);  /* copied out before buffer 0 receives the response */
    reset_data(b);
    int st = td_scsi_command(b->scsi, b->lun, b->cdb, cblen, b->buf[0], TD_BOT_CHUNK, &b->plan);
    b->status = st == TD_SCSI_GOOD ? 0U : 1U;
    if (b->trace) {
        td_trace_begin(b->trace, now_ms(b), b->lun, b->cdb[0], b->host_len, b->host_in,
                       b->plan.stream ? b->plan.lba : 0, b->plan.stream ? b->plan.count : 0,
                       b->plan.dir == TD_DIR_NONE ? 0 : b->plan.length);
    }
    start_data(b);
}

static void bus_done_out(td_bot_t *b, uint32_t len)
{
    uint8_t i = b->next_bus;
    if (b->bstate[i] != B_BUS) {
        return;
    }
    b->next_bus ^= 1U;
    b->moved += len;
    if (!b->plan.stream) {
        b->bstate[i] = B_FREE;
        if (len != b->total) {
            phase_error(b);
        } else if (td_scsi_data_out(b->scsi, b->lun, b->cdb, b->buf[0], len) != TD_SCSI_GOOD && b->status == 0) {
            b->status = 1;
        }
        b->done = b->total;
        end_out(b);
        return;
    }
    if (len != b->blen[i]) {  /* the host sent less than its CBW announced */
        b->bstate[i] = B_FREE;
        b->failed = true;
        phase_error(b);
    } else {
        b->bstate[i] = B_READY;
    }
    pump_out(b);
}

void td_bot_init(td_bot_t *b, td_scsi_t *scsi, const td_bot_ops_t *ops, void *ctx, uint8_t *buf0, uint8_t *buf1)
{
    memset(b, 0, sizeof(*b));
    b->scsi = scsi;
    b->ops = ops;
    b->ctx = ctx;
    b->buf[0] = buf0;
    b->buf[1] = buf1;
}

void td_bot_set_trace(td_bot_t *b, td_trace_t *tr) { b->trace = tr; }

void td_bot_open(td_bot_t *b)
{
    reset_data(b);
    b->in_stalled = b->out_stalled = b->in_busy = b->out_busy = b->cbw_armed = false;
    prime_cbw(b);
}

void td_bot_bus_reset(td_bot_t *b)
{
    trace_event(b, TD_TRACE_BUS_RESET, b->state);
    reset_data(b);
    b->state = ST_CMD;
    b->in_stalled = b->out_stalled = b->in_busy = b->out_busy = b->cbw_armed = false;
    td_scsi_bus_reset(b->scsi);
    b->resets++;
}

bool td_bot_mass_storage_reset(td_bot_t *b)
{
    /* USB MSC BOT 1.0 §3.1: Bulk-Only Mass Storage Reset readies the device for the next CBW while preserving
     * bulk endpoint STALL conditions and data toggles. Never stall an active endpoint here — that violates §3.1
     * and enters DWC2's endpoint-disable poll loop. */
    trace_event(b, TD_TRACE_MSR, b->state | (b->in_busy ? 0x100U : 0) | (b->out_busy ? 0x200U : 0));
    reset_data(b);
    b->state = ST_CMD;
    prime_cbw(b);
    b->resets++;
    return true;
}

uint8_t td_bot_max_lun(const td_bot_t *b)
{
    return (uint8_t)(b->scsi->lun_count - 1U);
}

void td_bot_clear_halt(td_bot_t *b, bool in)
{
    trace_event(b, in ? TD_TRACE_CLEAR_IN : TD_TRACE_CLEAR_OUT, b->state);
    if (b->state == ST_NEED_RESET) {
        stall(b, in);  /* USB MSC BOT 1.0 §6.6.1: only a Mass Storage Reset ends ST_NEED_RESET */
        return;
    }
    if (in) {
        /* USB 2.0 §9.4.1 ClearFeature(ENDPOINT_HALT). TinyUSB's usbd_edpt_clear_stall clears STALLED and BUSY. */
        b->in_stalled = false;
        b->in_busy = false;
        if (b->state == ST_STATUS) {  /* the CSW was held back by the stall: send it now */
            send_csw(b);
        } else if (b->state == ST_DATA_IN) {
            /* Unsolicited ClearFeature(HALT) mid-data-IN: abort the interrupted transfer and finish with CSW. */
            uint32_t moved = b->done;
            reset_data(b);
            b->moved = moved;
            if (b->status == 0) {
                b->status = 1;
            }
            status_phase(b);
        }
    } else {
        b->out_stalled = false;
        if (b->state == ST_CMD) {
            if (!b->cbw_armed) {
                b->out_busy = false;
                prime_cbw(b);
            }
        } else if (b->state == ST_DATA_OUT) {
            /* Unsolicited ClearFeature(HALT) mid-data-OUT: abort the interrupted transfer and finish with CSW. */
            uint32_t moved = b->plan.stream ? b->done : b->moved;
            b->out_busy = false;
            b->cbw_armed = false;
            reset_data(b);
            b->moved = moved;
            if (b->status == 0) {
                b->status = 1;
            }
            status_phase(b);
        } else {
            b->out_busy = false;
            b->cbw_armed = false;
        }
    }
}

void td_bot_xfer_done(td_bot_t *b, bool in, uint32_t len)
{
    if (in ? !b->in_busy : !b->out_busy) {
        return;  /* not ours any more (aborted by a stall or reset) */
    }
    bool was_cbw = !in && b->cbw_armed;
    if (in) {
        b->in_busy = false;
    } else {
        b->out_busy = false;
        b->cbw_armed = false;
    }
    switch (b->state) {
    case ST_CMD:
        if (!in) {
            if (was_cbw || (len == CBW_BYTES && le32(b->out_buf) == CBW_SIGNATURE)) {
                on_cbw(b, b->out_buf, len);
            } else {
                prime_cbw(b);  /* stale DATA-OUT completion after BOMSR: discard and arm for CBW */
            }
        }
        break;
    case ST_DATA_IN:
        if (in) {
            if (b->bstate[b->next_bus] == B_BUS) {
                b->bstate[b->next_bus] = B_FREE;
                b->done += len;
                b->next_bus ^= 1U;
            }
            pump_in(b);
        }
        break;
    case ST_DATA_OUT:
        if (!in) {
            bus_done_out(b, len);
        }
        break;
    case ST_STATUS:
        if (in && !b->in_stalled) {
            send_csw(b);
        }
        break;
    case ST_STATUS_SENT:
        if (in) {
            prime_cbw(b);
        }
        break;
    case ST_NEED_RESET:
        if (in && !b->in_stalled) {
            stall(b, true);
        } else if (!in && !b->out_stalled) {
            stall(b, false);
        }
        break;
    default:
        break;
    }
}

void td_bot_xfer_failed(td_bot_t *b, bool in)
{
    if (in) {
        b->in_busy = false;
    } else {
        b->out_busy = false;
        b->cbw_armed = false;
    }
    if (b->state == ST_NEED_RESET) {
        if (in && !b->in_stalled) {
            stall(b, true);
        } else if (!in && !b->out_stalled) {
            stall(b, false);
        }
        return;
    }
    if (b->trace) { td_trace_flag(b->trace, TD_TRACE_F_ABORTED); }
    reset_data(b);
    b->state = ST_NEED_RESET;
    b->phase_errors++;
    if (!b->in_busy && !b->in_stalled) {
        stall(b, true);
    }
    if (!b->out_busy && !b->out_stalled) {
        stall(b, false);
    }
}

void td_bot_io_done(td_bot_t *b, uint32_t seq, bool ok)
{
    if (!b->io_busy || seq != b->io_seq) {
        return;  /* stale: a reset happened since */
    }
    b->io_busy = false;
    uint8_t i = b->next_io ^ 1U;  /* the buffer of the request just finished */
    if (b->state == ST_DATA_IN) {
        if (ok) {
            b->bstate[i] = B_READY;
        } else {
            b->bstate[i] = B_FREE;
            failed_at(b, i, false);
        }
        pump_in(b);
    } else if (b->state == ST_DATA_OUT) {
        b->bstate[i] = B_FREE;
        if (ok) {
            b->done += b->blen[i];
        } else {
            failed_at(b, i, true);
        }
        pump_out(b);
    }
}
