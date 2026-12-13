/* Bulk-Only Transport tests against a fake endpoint layer and a host that behaves like Linux usb-storage:
 * CBW, data until the length, a short packet or a stall (cleared at once), then the CSW. */
#include "td_bot.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct {
    uint8_t *in_buf, *out_buf;
    uint32_t in_len, out_len;
    bool in_q, out_q, in_stall, out_stall;
    unsigned stalls;
} ep;

static struct {
    bool deferred;        /* complete medium requests later (the card worker) or at once (RAM) */
    bool pending;
    td_bot_io_t req;
    int fail_at;          /* fail the n-th request (1-based), 0 never */
    int count;
    unsigned max_inflight;
} io;

static uint8_t image[64 * 2048];  /* the medium: disk (512-byte blocks) or disc (2048) */
static td_bot_t bot;
static td_scsi_t scsi;
static uint8_t buf0[TD_BOT_CHUNK], buf1[TD_BOT_CHUNK];
static uint8_t frame[TD_CD_FRAME_BYTES], sector[TD_CD_FRAME_BYTES + 296 + 96];

static bool op_xfer(void *ctx, bool in, uint8_t *buf, uint32_t len)
{
    (void)ctx;
    if (in) {
        assert(!ep.in_q && !ep.in_stall);
        ep.in_buf = buf;
        ep.in_len = len;
        ep.in_q = true;
    } else {
        assert(!ep.out_q && !ep.out_stall);
        ep.out_buf = buf;
        ep.out_len = len;
        ep.out_q = true;
    }
    assert(len <= TD_BOT_CHUNK);
    return true;
}

static void op_stall(void *ctx, bool in)
{
    (void)ctx;
    ep.stalls++;
    if (in) { ep.in_stall = true; ep.in_q = false; }
    else { ep.out_stall = true; ep.out_q = false; }
}

static const uint8_t *user_of(void *ctx, uint32_t k)
{
    const td_bot_io_t *r = ctx;
    return &image[(size_t)(r->plan.lba + k) * 2048U];
}

static bool serve(const td_bot_io_t *r)
{
    io.count++;
    if (io.fail_at && io.count == io.fail_at) { return false; }
    if (r->plan.cd) {
        return td_scsi_fill_cd(&r->plan, r->offset, r->buf, r->len, user_of, (void *)r, frame, sector);
    }
    uint64_t at = (uint64_t)r->plan.lba * r->plan.unit + r->offset;
    assert(at + r->len <= sizeof(image));
    if (r->write) { memcpy(&image[at], r->buf, r->len); }
    else { memcpy(r->buf, &image[at], r->len); }
    return true;
}

static void op_io(void *ctx, const td_bot_io_t *req)
{
    (void)ctx;
    assert(!io.pending);  /* one medium request at a time */
    if (!io.deferred) {
        td_bot_io_done(&bot, req->seq, serve(req));
        return;
    }
    io.req = *req;
    io.pending = true;
}

static void service_io(void)
{
    unsigned inflight = (unsigned)io.pending + (unsigned)(ep.in_q || (ep.out_q && bot.state != 0));
    if (inflight > io.max_inflight) { io.max_inflight = inflight; }
    if (io.pending) {
        io.pending = false;
        td_bot_io_t r = io.req;
        td_bot_io_done(&bot, r.seq, serve(&r));
    }
}

static uint32_t clock_ms;
static uint32_t op_now(void *ctx) { (void)ctx; return clock_ms; }
static const td_bot_ops_t s_ops = {op_xfer, op_stall, op_io, op_now};

typedef struct { uint8_t status; uint32_t residue, got; bool stalled_data, stalled_csw, zlp_data; } result_t;

static void put_le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) { p[i] = (uint8_t)(v >> (8 * i)); } }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void send_cbw(uint32_t tag, uint32_t host_len, bool in, uint8_t lun, const uint8_t *cdb, uint8_t cblen)
{
    assert(ep.out_q && !ep.out_stall && ep.out_len == 64 && ep.out_buf == bot.cbw_buf);
    uint8_t *c = ep.out_buf;
    memset(c, 0, 31);
    put_le32(c, 0x43425355U);
    put_le32(&c[4], tag);
    put_le32(&c[8], host_len);
    c[12] = in ? 0x80 : 0x00;
    c[13] = lun;
    c[14] = cblen;
    memcpy(&c[15], cdb, cblen);
    ep.out_q = false;
    td_bot_xfer_done(&bot, false, 31);
}

static result_t transact(uint8_t lun, const uint8_t *cdb, uint8_t cblen, uint32_t host_len, bool in, uint8_t *data)
{
    static uint32_t tag = 100;
    result_t r = {0};
    send_cbw(++tag, host_len, in, lun, cdb, cblen);
    if (host_len && in) {
        for (int guard = 0; guard < 100000; guard++) {
            service_io();
            if (ep.in_stall) {  /* data ended by a stall: clear it, then the CSW */
                ep.in_stall = false;
                r.stalled_data = true;
                td_bot_clear_halt(&bot, true);
                break;
            }
            if (!ep.in_q) { continue; }
            assert(ep.in_buf != NULL);  /* DWC2 DMA requires a non-NULL buffer pointer even for ZLP */
            uint32_t len = ep.in_len;
            if (len) {
                memcpy(data + r.got, ep.in_buf, len);
                r.got += len;
            } else {
                r.zlp_data = true;
            }
            ep.in_q = false;
            td_bot_xfer_done(&bot, true, len);
            if (r.got >= host_len || len == 0 || len % 64) { break; }
        }
    } else if (host_len) {
        uint32_t sent = 0;
        for (int guard = 0; guard < 100000 && sent < host_len; guard++) {
            service_io();
            if (ep.out_stall) {
                ep.out_stall = false;
                r.stalled_data = true;
                td_bot_clear_halt(&bot, false);
                break;
            }
            if (!ep.out_q || bot.state == 0) { continue; }
            uint32_t n = ep.out_len < host_len - sent ? ep.out_len : host_len - sent;
            memcpy(ep.out_buf, data + sent, n);
            sent += n;
            ep.out_q = false;
            td_bot_xfer_done(&bot, false, n);
        }
        r.got = sent;
    }
    for (int guard = 0; guard < 100000; guard++) {
        service_io();
        if (ep.in_stall) {
            ep.in_stall = false;
            r.stalled_csw = true;
            td_bot_clear_halt(&bot, true);
            continue;
        }
        if (ep.in_q) { break; }
    }
    assert(ep.in_q && ep.in_len == 13 && ep.in_buf == bot.csw_buf &&
           le32(ep.in_buf) == 0x53425355U && le32(&ep.in_buf[4]) == tag);
    r.residue = le32(&ep.in_buf[8]);
    r.status = ep.in_buf[12];
    ep.in_q = false;
    td_bot_xfer_done(&bot, true, 13);
    assert(ep.out_q && !ep.out_stall && ep.out_len == 64 && ep.out_buf == bot.cbw_buf);  /* ready for the next CBW */
    return r;
}

#define CDB(...) (const uint8_t[]){__VA_ARGS__}, (uint8_t)sizeof((const uint8_t[]){__VA_ARGS__})

static void sense_is(uint8_t lun, uint8_t key, uint8_t asc, uint8_t ascq)
{
    uint8_t s[18];
    result_t r = transact(lun, CDB(0x03, 0, 0, 0, 18, 0), 18, true, s);
    assert(r.status == 0 && r.got == 18 && s[2] == key && s[12] == asc && s[13] == ascq);
}

static void setup_disk(bool writable)
{
    memset(&ep, 0, sizeof(ep));
    memset(&io, 0, sizeof(io));
    td_scsi_init(&scsi);
    td_scsi_set_disk(&scsi, 0, 128, writable, "Card image disk");
    td_bot_init(&bot, &scsi, &s_ops, NULL, buf0, buf1);
    td_bot_bus_reset(&bot);
    td_bot_open(&bot);
    for (size_t i = 0; i < sizeof(image); i++) { image[i] = (uint8_t)(i * 7U + i / 512U); }
}

static void test_cases(void)
{
    uint8_t data[16384];
    setup_disk(false);
    assert(td_bot_max_lun(&bot) == 0);
    result_t r = transact(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);  /* 6: Hi = Di */
    assert(r.status == 0 && r.residue == 0 && r.got == 36 && data[8] == 'T' && !r.stalled_data && !r.stalled_csw);
    /* 5 (BOT 1.0 §6.7.2 p. 20): short packet ends data URB, then device STALLs Bulk-IN (host clears on CSW step 5). */
    r = transact(0, CDB(0x12, 0, 0, 0, 36, 0), 255, true, data);
    assert(r.status == 0 && r.got == 36 && r.residue == 219 && !r.stalled_data && r.stalled_csw);
    r = transact(0, CDB(0x28, 0, 0, 0, 0, 2, 0, 0, 1, 0), 1024, true, data);  /* 5, aligned: STALL ends data URB */
    assert(r.status == 0 && r.got == 512 && r.residue == 512 && r.stalled_data && !r.stalled_csw && !r.zlp_data &&
           !memcmp(data, &image[1024], 512));
    r = transact(0, CDB(0x00, 0, 0, 0, 0, 0), 8, true, data);              /* 4: Hi > Dn (Di=0 still stalls) */
    assert(r.status == 0 && r.got == 0 && r.residue == 8 && r.stalled_data && !r.zlp_data);
    r = transact(0, CDB(0x12, 0, 0, 0, 36, 0), 0, true, data);             /* 2: Hn < Di */
    assert(r.status == 2 && r.residue == 0);
    r = transact(0, CDB(0x12, 0, 0, 0, 36, 0), 20, true, data);            /* 7: Hi < Di, small response */
    assert(r.status == 2 && r.got == 20 && r.residue == 0);
    r = transact(0, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 2, 0), 512, true, data);  /* 7 for a stream: nothing */
    assert(r.status == 2 && r.got == 0 && r.stalled_data);
    r = transact(0, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0), 512, false, data);  /* 10: Ho <> Di */
    assert(r.status == 2 && r.stalled_data && r.residue == 512);
    r = transact(0, CDB(0x2A, 0, 0, 0, 0, 0, 0, 0, 1, 0), 512, false, data);  /* 9 via CHECK: write protect */
    assert(r.status == 1 && r.stalled_data && r.residue == 512);
    sense_is(0, 0x07, 0x27, 0x00);
    r = transact(1, CDB(0x00, 0, 0, 0, 0, 0), 0, true, data);              /* LUN beyond the table */
    assert(r.status == 1);
    sense_is(1, 0x05, 0x25, 0x00);
    puts("PASS td_bot: cases 2, 4, 5 (short packet and aligned STALL, BOT 1.0 §6.7.2), 6, 7 (response and stream), 9, 10; absent LUN");
}

static void test_writes(void)
{
    uint8_t data[16384], before[sizeof(image)];
    for (int deferred = 0; deferred < 2; deferred++) {
        setup_disk(true);
        io.deferred = deferred;
        for (size_t i = 0; i < sizeof(data); i++) { data[i] = (uint8_t)(0xA0 ^ i); }
        result_t r = transact(0, CDB(0x2A, 0, 0, 0, 0, 3, 0, 0, 9, 0), 9 * 512, false, data);  /* 12 */
        assert(r.status == 0 && r.residue == 0 && !memcmp(&image[3 * 512], data, 9 * 512));
        r = transact(0, CDB(0x2A, 0, 0, 0, 0, 20, 0, 0, 1, 0), 1024, false, data);  /* 11: Ho > Do */
        assert(r.status == 0 && r.residue == 512 && r.stalled_data && !memcmp(&image[20 * 512], data, 512));
        memcpy(before, image, sizeof(image));
        r = transact(0, CDB(0x2A, 0, 0, 0, 0, 30, 0, 0, 2, 0), 512, false, data);   /* 13: Ho < Do */
        assert(r.status == 2 && r.stalled_data && !memcmp(before, image, sizeof(image)));  /* nothing written */
        r = transact(0, CDB(0x2A, 0, 0, 0, 0, 30, 0, 0, 1, 0), 512, true, data);    /* 8: Hi <> Do */
        assert(r.status == 2 && r.stalled_data && !memcmp(before, image, sizeof(image)));
        /* A write error in the second chunk (last chunk): first 4096 B committed, no spurious EP_OUT stall,
         * residue reports uncommitted bytes (4096). */
        io.fail_at = io.count + 2;
        r = transact(0, CDB(0x2A, 0, 0, 0, 0, 40, 0, 0, 16, 0), 16 * 512, false, data);
        assert(r.status == 1 && !r.stalled_data && r.residue == 16 * 512 - 4096 &&
               !memcmp(&image[40 * 512], data, 4096));
        sense_is(0, 0x03, 0x0C, 0x00);
        /* A write error mid-stream on a 32-block (16384 B) write: fails chunk 2 while chunk 4 is still unsent,
         * so EP_OUT stalls to refuse remaining host data and residue reports 12288 uncommitted bytes. */
        io.fail_at = io.count + 2;
        r = transact(0, CDB(0x2A, 0, 0, 0, 0, 60, 0, 0, 32, 0), 32 * 512, false, data);
        assert(r.status == 1 && r.stalled_data && r.residue == 32 * 512 - 4096 &&
               !memcmp(&image[60 * 512], data, 4096));
        sense_is(0, 0x03, 0x0C, 0x00);
        io.fail_at = 0;
        /* MODE SELECT parameter list: non-stream OUT arms rounded up to 64 B; current page ok, change refused. */
        uint8_t ms[24] = {0}, page[255];
        r = transact(0, CDB(0x1A, 0x08, 0x08, 0, 255, 0), 255, true, page);
        assert(r.status == 0 && page[4] == 0x08);
        memcpy(&ms[4], &page[4], 20);
        send_cbw(901, 24, false, 0, CDB(0x15, 0x10, 0, 0, 24, 0));
        assert(ep.out_q && ep.out_len == 64 && ep.out_buf == buf0);  /* rounded up to MPS for DWC2 DMA */
        memcpy(ep.out_buf, ms, 24);
        ep.out_q = false;
        td_bot_xfer_done(&bot, false, 24);
        assert(ep.in_q && ep.in_len == 13 && ep.in_buf == bot.csw_buf &&
               le32(&ep.in_buf[4]) == 901 && le32(&ep.in_buf[8]) == 0 && ep.in_buf[12] == 0);
        ep.in_q = false;
        td_bot_xfer_done(&bot, true, 13);
        /* Oversized non-stream OUT packet (32 B delivered for 24 B parameter list): phase error + guarded residue 0. */
        send_cbw(902, 24, false, 0, CDB(0x15, 0x10, 0, 0, 24, 0));
        assert(ep.out_q && ep.out_len == 64 && ep.out_buf == buf0);
        memset(ep.out_buf, 0, 32);
        ep.out_q = false;
        td_bot_xfer_done(&bot, false, 32);
        assert(ep.in_q && ep.in_len == 13 && ep.in_buf == bot.csw_buf &&
               le32(&ep.in_buf[4]) == 902 && le32(&ep.in_buf[8]) == 0 && ep.in_buf[12] == 2);
        ep.in_q = false;
        td_bot_xfer_done(&bot, true, 13);
        ms[6] ^= 0x04;
        r = transact(0, CDB(0x15, 0x10, 0, 0, 24, 0), 24, false, ms);
        assert(r.status == 1);
        sense_is(0, 0x05, 0x26, 0x00);
    }
    puts("PASS td_bot: writes in chunks (sync and deferred producer), cases 8, 11, 12, 13 (nothing written), "
         "write error residue, MODE SELECT data-out (64B DMA arm + oversized phase error)");
}

static void test_streams(void)
{
    uint8_t data[64 * 2448];
    for (int deferred = 0; deferred < 2; deferred++) {
        memset(&ep, 0, sizeof(ep));
        memset(&io, 0, sizeof(io));
        io.deferred = deferred;
        td_scsi_init(&scsi);
        td_scsi_set_disk(&scsi, 0, 128, false, "Answers");
        td_scsi_set_drive(&scsi, 1, "Virtual DVD-ROM", NULL);
        td_bot_init(&bot, &scsi, &s_ops, NULL, buf0, buf1);
        td_bot_bus_reset(&bot);
        td_bot_open(&bot);
        assert(td_bot_max_lun(&bot) == 1);
        td_scsi_set_disk(&scsi, 2, 96, false, "T-Dongle answers");  /* a third LUN behind the drive */
        assert(td_bot_max_lun(&bot) == 2);
        result_t a = transact(2, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
        assert(a.status == 0 && a.got == 36 && !memcmp(&data[16], "T-Dongle answers", 16));
        for (size_t i = 0; i < sizeof(image); i++) { image[i] = (uint8_t)(i ^ (i >> 11)); }
        td_disc_t cd;
        assert(td_disc_make(sizeof(image), TD_DISC_AUTO, &cd) == TD_DISC_OK && cd.kind == TD_DISC_CD);
        assert(td_scsi_tray(&scsi, 1, true) && td_scsi_put_disc(&scsi, 1, &cd) && td_scsi_tray(&scsi, 1, false));
        result_t r = transact(1, CDB(0x00, 0, 0, 0, 0, 0), 0, true, data);
        assert(r.status == 1);  /* power-on attention first ... */
        sense_is(1, 0x06, 0x29, 0x00);
        r = transact(1, CDB(0x00, 0, 0, 0, 0, 0), 0, true, data);
        assert(r.status == 1);  /* ... then the new disc */
        sense_is(1, 0x06, 0x28, 0x00);
        r = transact(1, CDB(0x28, 0, 0, 0, 0, 3, 0, 0, 5, 0), 5 * 2048, true, data);  /* 4096 + 4096 + 2048 */
        assert(r.status == 0 && r.residue == 0 && r.got == 5 * 2048 && !memcmp(data, &image[3 * 2048], 5 * 2048));
        r = transact(1, CDB(0xA8, 0, 0, 0, 0, 10, 0, 0, 0, 20, 0, 0), 20 * 2048, true, data);
        assert(r.status == 0 && r.got == 20 * 2048 && !memcmp(data, &image[10 * 2048], 20 * 2048));
        /* READ CD, whole raw sectors with sub-channel: 2448-byte units across 4096-byte chunks. */
        r = transact(1, CDB(0xBE, 0, 0, 0, 0, 7, 0, 0, 5, 0xF8, 0x01, 0), 5 * 2448, true, data);
        assert(r.status == 0 && r.got == 5 * 2448);
        for (uint32_t k = 0; k < 5; k++) {
            uint8_t raw[TD_CD_FRAME_BYTES];
            td_cd_mode1(7 + k, &image[(7 + k) * 2048], raw);
            assert(!memcmp(&data[k * 2448], raw, sizeof(raw)));
        }
        /* An unrecoverable read in the third chunk: two chunks arrive, then a stall and MEDIUM ERROR at the
         * first block of that chunk. */
        io.fail_at = io.count + 3;
        r = transact(1, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 8, 0), 8 * 2048, true, data);
        assert(r.status == 1 && r.got == 8192 && r.stalled_data && r.residue == 8 * 2048 - 8192);
        uint8_t s[18];
        r = transact(1, CDB(0x03, 0, 0, 0, 18, 0), 18, true, s);
        uint32_t info = (uint32_t)s[3] << 24 | (uint32_t)s[4] << 16 | (uint32_t)s[5] << 8 | s[6];
        assert(s[0] == 0xF0 && s[2] == 0x03 && s[12] == 0x11 && info == 4);  /* valid, block 4 */
        io.fail_at = 0;
        assert(io.max_inflight <= 2);
    }
    puts("PASS td_bot: streamed READ(10)/READ(12)/READ CD raw frames through two buffers (sync and deferred), "
         "attention sequence, read error mid-stream");
}

static void test_recovery(void)
{
    uint8_t data[8192];
    setup_disk(false);
    /* An invalid CBW stalls both endpoints until a Mass Storage Reset; clearing a halt alone is not enough. */
    assert(ep.out_q);
    memset(ep.out_buf, 0, 31);
    ep.out_q = false;
    td_bot_xfer_done(&bot, false, 31);
    assert(ep.in_stall && ep.out_stall);
    ep.in_stall = ep.out_stall = false;
    td_bot_clear_halt(&bot, true);
    td_bot_clear_halt(&bot, false);
    assert(ep.in_stall && ep.out_stall && !ep.out_q);
    assert(td_bot_mass_storage_reset(&bot));
    ep.in_stall = ep.out_stall = false;
    td_bot_clear_halt(&bot, true);
    td_bot_clear_halt(&bot, false);
    assert(ep.out_q);
    result_t r = transact(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && r.got == 36);
    /* A 30-byte CBW or 64-byte oversized CBW is invalid too (64-byte arm catches oversized CBWs). */
    ep.out_q = false;
    td_bot_xfer_done(&bot, false, 30);
    assert(ep.in_stall && ep.out_stall);
    td_bot_mass_storage_reset(&bot);
    ep.in_stall = ep.out_stall = false;
    td_bot_clear_halt(&bot, true);
    td_bot_clear_halt(&bot, false);
    assert(ep.out_q && ep.out_len == 64 && ep.out_buf == bot.cbw_buf);
    memset(ep.out_buf, 0, 64);
    put_le32(ep.out_buf, 0x43425355U);
    ep.out_buf[14] = 6;
    ep.out_q = false;
    td_bot_xfer_done(&bot, false, 64);
    assert(ep.in_stall && ep.out_stall);
    td_bot_mass_storage_reset(&bot);
    ep.in_stall = ep.out_stall = false;
    td_bot_clear_halt(&bot, true);
    td_bot_clear_halt(&bot, false);

    /* BOT 1.0 §6.2.2: non-zero reserved bits in bmCBWFlags (bits 6..0), bCBWLUN (bits 7..4),
     * and bCBWCBLength (bits 7..5) must all trigger Reset Recovery. */
    static const struct { unsigned byte; uint8_t mask; } bad_cbw_bits[] = {
        {12, 0x01}, {12, 0x40}, {13, 0x10}, {13, 0x80}, {14, 0x20}, {14, 0x80},
    };
    for (size_t i = 0; i < sizeof(bad_cbw_bits) / sizeof(bad_cbw_bits[0]); i++) {
        assert(ep.out_q && ep.out_len == 64 && ep.out_buf == bot.cbw_buf);
        memset(ep.out_buf, 0, 31);
        put_le32(ep.out_buf, 0x43425355U);
        put_le32(&ep.out_buf[4], (uint32_t)(500 + i));
        ep.out_buf[14] = 6;
        ep.out_buf[bad_cbw_bits[i].byte] |= bad_cbw_bits[i].mask;
        ep.out_q = false;
        td_bot_xfer_done(&bot, false, 31);
        assert(ep.in_stall && ep.out_stall);
        td_bot_mass_storage_reset(&bot);
        ep.in_stall = ep.out_stall = false;
        td_bot_clear_halt(&bot, true);
        td_bot_clear_halt(&bot, false);
        assert(ep.out_q && ep.out_len == 64);
    }

    /* Mass Storage Reset in the middle of a data phase: per BOT 1.0 §3.1, BOMSR preserves STALL state and
     * must NOT stall active endpoints (avoiding DWC2 edpt_disable deadlock). Dedicated cbw_buf keeps EP_OUT
     * from colliding with the in-flight Bulk-IN DMA on buf[0]. */
    assert(((uintptr_t)bot.cbw_buf % 4U) == 0 && ((uintptr_t)bot.csw_buf % 4U) == 0);
    io.deferred = true;
    unsigned stalls_before = ep.stalls;
    send_cbw(7, 16 * 512, true, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 0, 0, 0, 16, 0}, 10);
    service_io();
    assert(ep.in_q && ep.in_buf == buf0 && io.pending);  /* chunk 1 on the bus, chunk 2 being filled */
    assert(td_bot_mass_storage_reset(&bot));
    assert(ep.stalls == stalls_before && !ep.in_stall && !ep.out_stall);  /* BOT §3.1: no stall added */
    assert(ep.out_q && ep.out_buf == bot.cbw_buf && ep.out_buf != ep.in_buf && ep.out_len == 64);
    service_io();      /* producer finishes the old request: ignored */
    /* Simulate Reset Recovery ClearFeature(HALT) clearing TinyUSB BUSY + STALLED on both endpoints. */
    ep.in_q = false;
    ep.in_stall = false;
    td_bot_clear_halt(&bot, true);
    ep.out_stall = false;
    td_bot_clear_halt(&bot, false);  /* EP_OUT was already armed for CBW; must NOT double-queue */
    assert(ep.out_q && !ep.in_q);
    r = transact(0, CDB(0x28, 0, 0, 0, 0, 1, 0, 0, 2, 0), 1024, true, data);
    assert(r.status == 0 && r.got == 1024 && !memcmp(data, &image[512], 1024));

    /* Quirky BIOS: BOMSR alone (without ClearHalt) while idle with CBW already armed, then another CBW. */
    stalls_before = ep.stalls;
    assert(ep.out_q && !ep.out_stall);
    assert(td_bot_mass_storage_reset(&bot));
    assert(ep.stalls == stalls_before && ep.out_q && !ep.out_stall);
    r = transact(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && r.got == 36);

    /* Quirky BIOS: BOMSR mid-DATA-IN, stale IN completes instead of ClearHalt, next CBW still works. */
    send_cbw(8, 16 * 512, true, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 0, 0, 0, 16, 0}, 10);
    service_io();
    assert(ep.in_q && io.pending);
    assert(td_bot_mass_storage_reset(&bot));
    assert(!ep.in_stall && !ep.out_stall && ep.out_q);
    ep.in_q = false;
    td_bot_xfer_done(&bot, true, 4096);  /* stale IN completion arrives in ST_CMD: ignored cleanly */
    service_io();                        /* stale I/O completion arrives in ST_CMD: ignored cleanly */
    assert(!ep.in_q && ep.out_q);
    r = transact(0, CDB(0x28, 0, 0, 0, 0, 2, 0, 0, 1, 0), 512, true, data);
    assert(r.status == 0 && r.got == 512 && !memcmp(data, &image[1024], 512));

    /* BOMSR mid-DATA-OUT (writable disk), then Reset Recovery ClearHalt(IN) + ClearHalt(OUT). */
    setup_disk(true);
    io.deferred = true;
    stalls_before = ep.stalls;
    send_cbw(11, 8 * 512, false, 0, (const uint8_t[]){0x2A, 0, 0, 0, 0, 0, 0, 0, 8, 0}, 10);
    assert(ep.out_q && ep.out_len == 4096);
    assert(td_bot_mass_storage_reset(&bot));
    assert(ep.stalls == stalls_before && !ep.in_stall && !ep.out_stall);
    ep.out_q = false;  /* host ClearFeature(OUT) clears BUSY in TinyUSB */
    td_bot_clear_halt(&bot, true);
    td_bot_clear_halt(&bot, false);
    assert(ep.out_q && ep.out_len == 64 && ep.out_buf == bot.cbw_buf);  /* EP_OUT now re-armed for CBW */
    r = transact(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && r.got == 36);

    /* Unsolicited ClearFeature(HALT) on EP_IN during ST_DATA_IN: clears in_busy and finishes cleanly with CSW. */
    send_cbw(12, 16 * 512, true, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 0, 0, 0, 16, 0}, 10);
    service_io();
    assert(ep.in_q && io.pending);
    ep.in_q = false;  /* usbd_edpt_clear_stall cleared BUSY */
    td_bot_clear_halt(&bot, true);
    assert(ep.in_q && ep.in_len == 13 && ep.in_buf == bot.csw_buf &&
           le32(ep.in_buf) == 0x53425355U && le32(&ep.in_buf[4]) == 12 &&
           ep.in_buf[12] == 1 && le32(&ep.in_buf[8]) == 16 * 512);
    ep.in_q = false;
    td_bot_xfer_done(&bot, true, 13);
    service_io();  /* old I/O completion is stale */
    assert(ep.out_q);
    r = transact(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && r.got == 36);

    /* Unsolicited ClearFeature(HALT) on EP_OUT during ST_DATA_OUT: aborts cleanly and sends CSW. */
    send_cbw(13, 8 * 512, false, 0, (const uint8_t[]){0x2A, 0, 0, 0, 0, 0, 0, 0, 8, 0}, 10);
    assert(ep.out_q && ep.out_len == 4096);
    ep.out_q = false;
    td_bot_clear_halt(&bot, false);
    assert(ep.in_q && ep.in_len == 13 && ep.in_buf == bot.csw_buf && le32(&ep.in_buf[4]) == 13 && ep.in_buf[12] == 1);
    ep.in_q = false;
    td_bot_xfer_done(&bot, true, 13);
    assert(ep.out_q && ep.out_len == 64 && ep.out_buf == bot.cbw_buf);

    /* td_bot_xfer_failed(): transport error drops in-flight data and enters ST_NEED_RESET until Reset Recovery. */
    send_cbw(14, 8 * 512, true, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 0, 0, 0, 8, 0}, 10);
    service_io();
    assert(ep.in_q);
    ep.in_q = false;
    td_bot_xfer_failed(&bot, true);
    assert(ep.in_stall && ep.out_stall && !bot.in_busy && !bot.out_busy);
    ep.in_stall = ep.out_stall = false;
    td_bot_clear_halt(&bot, true);
    td_bot_clear_halt(&bot, false);
    assert(ep.in_stall && ep.out_stall);  /* stays stalled until BOMSR */
    assert(td_bot_mass_storage_reset(&bot));
    assert(ep.in_stall && ep.out_stall);  /* BOT §3.1: BOMSR preserves STALLs */
    ep.in_stall = ep.out_stall = false;
    td_bot_clear_halt(&bot, true);
    td_bot_clear_halt(&bot, false);
    assert(ep.out_q);
    service_io();  /* old I/O ignored */
    r = transact(0, CDB(0x28, 0, 0, 0, 0, 3, 0, 0, 1, 0), 512, true, data);
    assert(r.status == 0 && r.got == 512 && !memcmp(data, &image[3 * 512], 512));

    /* Bus reset with a medium request outstanding: its completion is stale. */
    send_cbw(9, 8 * 512, true, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 0, 0, 0, 8, 0}, 10);
    assert(io.pending);
    td_bot_io_t old = io.req;
    io.pending = false;
    memset(&ep, 0, sizeof(ep));
    td_bot_bus_reset(&bot);
    td_bot_io_done(&bot, old.seq, true);
    assert(!ep.in_q);
    td_bot_open(&bot);
    r = transact(0, CDB(0x28, 0, 0, 0, 0, 4, 0, 0, 1, 0), 512, true, data);
    assert(r.status == 0 && r.got == 512 && !memcmp(data, &image[4 * 512], 512));
    puts("PASS td_bot: invalid CBW reset recovery, BOMSR preserves STALLs (mid-IN/OUT/idle), unsolicited ClearHalt, "
         "xfer_failed recovery, stale medium completion after bus reset");
}


/* The flight recorder sees what the transport did: lengths, stalls, phase errors, sense, medium errors, reset
 * recovery and bus resets, at the hook points in td_bot. */
static const td_trace_rec_t *last_cmd(const td_trace_t *tr)
{
    for (uint32_t i = TD_TRACE_LIVE; i-- > 0;) {
        const td_trace_rec_t *r = td_trace_latest(tr, TD_TRACE_LIVE, i);
        if (r && r->kind == TD_TRACE_CMD) { return r; }
    }
    return NULL;
}
static void test_trace(void)
{
    static td_trace_t tr;
    static uint8_t data[16384];
    setup_disk(false);
    td_trace_clear(&tr);
    td_trace_init(&tr, 0, 0);
    td_bot_set_trace(&bot, &tr);
    clock_ms = 1000;

    result_t r = transact(0, CDB(0x28, 0, 0, 0, 0, 4, 0, 0, 8, 0), 4096, true, data);  /* READ(10): a stream */
    const td_trace_rec_t *c = last_cmd(&tr);
    assert(r.status == 0 && c->kind == TD_TRACE_CMD && c->opcode == 0x28 && c->lba == 4 && c->blocks == 8);
    assert(c->host_len == 4096 && c->di == 4096 && c->moved == 4096 && c->status == 0 && c->flags == TD_TRACE_F_IN);

    r = transact(0, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0), 1024, true, data);  /* Hi > Di at a packet multiple: STALL */
    c = last_cmd(&tr);
    assert(r.residue == 512 && r.stalled_data && !r.zlp_data && c->di == 512 && c->moved == 512 &&
           (c->flags & TD_TRACE_F_STALL_IN) && c->status == 0);

    r = transact(0, CDB(0x28, 0, 0, 0, 0, 200, 0, 0, 1, 0), 512, true, data);  /* past the end: CHECK + stall IN */
    c = last_cmd(&tr);
    assert(r.status == 1 && r.stalled_data && c->status == 1 && (c->flags & TD_TRACE_F_STALL_IN) &&
           c->key == 0x05 && c->asc == 0x21 && c->di == 0);
    assert(tr.anomaly_seq == 0);  /* an ordinary failure */
    sense_is(0, 0x05, 0x21, 0x00);

    r = transact(0, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0), 256, true, data);  /* Hi < Di for a stream: case 7 */
    c = last_cmd(&tr);
    assert(r.status == 2 && c->status == 2 && c->moved == 0 && (tr.reasons & TD_TRACE_R_PHASE) && tr.anomaly_seq == 1);

    io.fail_at = io.count + 1;  /* the card fails the first chunk */
    r = transact(0, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 16, 0), 8192, true, data);
    c = last_cmd(&tr);
    assert(r.status == 1 && (c->flags & TD_TRACE_F_MEDIUM) && c->key == 0x03 && c->asc == 0x11);
    assert((tr.reasons & TD_TRACE_R_MEDIUM) && tr.counts.medium == 1);
    io.fail_at = 0;

    /* The host gives up on a slow read: Mass Storage Reset while the card request runs, then both halts. */
    io.deferred = true;
    clock_ms = 2000;
    send_cbw(777, 8192, true, 0, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 16, 0));
    clock_ms = 7000;
    assert(td_bot_mass_storage_reset(&bot));
    io.pending = false;  /* its completion would be stale anyway */
    td_bot_clear_halt(&bot, true);
    td_bot_clear_halt(&bot, false);
    const td_trace_rec_t *a = td_trace_latest(&tr, 4, 0), *m = td_trace_latest(&tr, 4, 1);
    assert(a->kind == TD_TRACE_CMD && (a->flags & TD_TRACE_F_ABORTED) && a->dur_ms == 5000 && tr.counts.max_ms == 5000);
    assert(m->kind == TD_TRACE_MSR && td_trace_latest(&tr, 4, 2)->kind == TD_TRACE_CLEAR_IN &&
           td_trace_latest(&tr, 4, 3)->kind == TD_TRACE_CLEAR_OUT && (tr.reasons & TD_TRACE_R_MSR));
    io.deferred = false;
    r = transact(0, CDB(0x00, 0, 0, 0, 0, 0), 0, false, NULL);  /* the transport works on */
    assert(r.status == 0 && last_cmd(&tr)->opcode == 0x00);

    /* A bus reset after commands is a handoff; an invalid CBW is recorded with its length. */
    uint32_t seq = tr.anomaly_seq;
    td_bot_bus_reset(&bot);
    ep.in_q = ep.out_q = ep.in_stall = ep.out_stall = false;  /* a bus reset aborts queued transfers */
    assert(tr.anomaly_seq == seq + 1 && (tr.reasons & TD_TRACE_R_HANDOFF));
    td_bot_open(&bot);
    assert(ep.out_q);
    memset(ep.out_buf, 0, 31);
    ep.out_q = false;
    td_bot_xfer_done(&bot, false, 20);
    c = td_trace_latest(&tr, 1, 0);
    assert(c->kind == TD_TRACE_BAD_CBW && c->host_len == 20 && (tr.reasons & TD_TRACE_R_BAD_CBW));
    td_bot_set_trace(&bot, NULL);
    puts("PASS trace hooks: lengths, stall, sense, phase error, medium error, reset recovery, handoff, bad CBW");
}

int main(void)
{
    test_cases();
    test_writes();
    test_streams();
    test_recovery();
    test_trace();
    return 0;
}
