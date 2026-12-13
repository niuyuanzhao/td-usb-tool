/* A software T-Dongle for emulated hosts: the firmware's own Bulk-Only transport and SCSI/MMC target
 * (components/td_scsi: td_bot, td_scsi, td_trace) behind QEMU's usb-redir, serving an ISO or disk image file.
 *
 * What is hardware in the dongle is modelled, so an emulated PC firmware sees the same timing a real one would:
 *   - the Core-1 card read behind every medium request: a latency per 4 KiB (measured 725 us), random jitter,
 *     and rare long pauses (an SD card collecting garbage);
 *   - the full-speed bus: bytes per second (measured ~880 KiB/s through a hub, 1187 KiB/s at most);
 *   - USB packet rules: a host's IN request ends when it is full or when the device ends a transfer with a short
 *     packet; a transfer whose length is a packet multiple runs on into the next one; a stall ends it.
 * Every streamed byte sent is checked against the image (a wrong buffer or offset shows as DATA MISMATCH), and
 * every command and transport event goes to the flight recorder, written out at the end in `trace` format for
 * tools/trace_decode.py. Linux only (the usbredir parser library), single-threaded.
 *
 * The device is the firmware's composite one (IAD; CDC ACM, mass storage, keyboard and mouse; same interface numbers,
 * endpoints and ids, components/td_usb/td_usb_desc.c), its serial idle; --msc-only presents the mass-storage
 * interface alone.
 *
 * The keyboard and mouse are the firmware's HID interface: the shared report descriptor (components/td_hid), TinyUSB's
 * protocol handling (report protocol at interface open, SET/GET_PROTOCOL, GET_REPORT per report ID) and the output
 * semantics of components/td_usb/include/td_usb_hid.h: the gate is closed unless a run is active, a stop sends the
 * all-released keyboard and mouse reports ahead of anything else, a USB reset or detach stops, boot protocol sends the
 * keyboard's 8 bytes and withholds mouse reports. --hid-control PATH is the operator's channel, a Unix socket taking
 * one line per command: `run FILE` (a DuckyScript file on this machine; the firmware's `hid run <name>` reads it off
 * the card), `stop` (`hid stop`) and `status`. Split of the coverage: the firmware's command path, its echo rules and
 * the gate's race with a stop are covered by the host tests (tests/test_usb_*.c) and the device batch; this emulator
 * covers what the guest sees on 0x84 (descriptors, protocol, report bytes and their pacing, the stop's releases).
 * The same channel takes `medium FILE`: LUN 0 changes its medium while USB stays connected, as the firmware's
 * td_usb_change (an .img for the disk, an .iso for the drive, once the host has ejected it; see ctl_medium).
 *
 *   sim_dongle --socket PATH (--image FILE [--disk] | --reader FILE) [--msc-only] [--seconds S] [--trace OUT]
 *              [--rate KIBPS]
 *              [--card-us US] [--jitter-us US] [--pause-ppm N] [--pause-ms MS] [--fail-ppm N] [--seed N]
 * --fail-ppm makes that many card reads per million fail, as a marginal card or supply would; like the firmware
 * (main/profiles.c sd_io) a failed read is tried up to 4 times before the host hears of it (--no-retry: once).
 * --tools-image FILE adds the tools disk (tools/gen_tools.py --output), as the firmware presents it by default: a
 * read-only disk served from flash inline by the USB task (no card latency, no card failures). Its bytes are checked
 * like the image's. It comes after the answer disk when one is presented, else right after the image (the LUNs
 * stay contiguous). --answer-image FILE adds the answer disk the same way: right after the image, before the tools disk.
 * --answer-dir DIR --answer-set SET [--answer-value KEY=VALUE ...] instead synthesizes the answer disk as the firmware
 * does (components/td_answer, the same source), from DIR/SET/answer.json and its files read off this machine in
 * place of the card; its reads take the card's time, like the firmware's worker. Every byte it sends is checked
 * against the whole volume read once at the start.
 * --reader FILE (instead of --image) is reader mode: FILE stands for the whole TF card, presented read-write on LUN 0
 * as the firmware presents the card (td_usb's reader medium: the SBC disk with INQUIRY product "TF card reader",
 * removable, writable). Its READs and WRITEs go through the firmware's own map code, td_extents_whole_card and
 * td_media_transfer, as main/profiles.c serve_io does on the Core-1 worker, with the card's latency and --fail-ppm
 * failures (reads and writes alike, as sd_io retries both). Every READ is still checked against FILE, which holds the
 * host's writes. The log shows each START STOP UNIT (the host's eject: LoEj 1 Start 0), PREVENT ALLOW MEDIUM REMOVAL
 * and SYNCHRONIZE CACHE on the reader, write progress, and at the end the counts of WRITE commands, card write
 * requests and sectors. The answer and tools disks follow it as they follow an image.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "usbredirparser.h"
#include "td_answer.h"
#include "td_bot.h"
#include "td_extents.h"
#include "td_hid.h"
#include "td_hogp.h"
#include "td_media.h"
#include "td_trace.h"
#include "td_usb_guard.h"
#include "td_usb_hid.h"

#define EP_OUT TD_EP_MSC_OUT  /* the firmware's endpoints (td_usb_guard.h) */
#define EP_IN TD_EP_MSC_IN
#define EP_CDC_NOTIFY TD_EP_CDC_NOTIFY
#define EP_CDC_OUT TD_EP_CDC_OUT
#define EP_CDC_IN TD_EP_CDC_IN
#define EP_HID_IN TD_EP_HID_IN
#define PACKET 64U
#define QUEUE 16

static struct {
    const char *socket, *image, *trace, *tools_image, *answer_image, *answer_dir, *answer_set, *answer_values_file,
        *hid_control, *reader;
    bool disk, msc_only, no_retry;
    double seconds, rate_kibps, card_us, jitter_us, pause_ms;
    unsigned pause_ppm, fail_ppm, seed;
} o = {.seconds = 300, .rate_kibps = 880, .card_us = 725, .jitter_us = 300, .pause_ms = 150, .pause_ppm = 2000,
       .seed = 1};

static struct usbredirparser *s_p;
static int s_fd = -1;
static bool s_eof, s_stop, s_connected, s_configured;
static uint64_t s_t0;
static int s_img;
static uint64_t s_img_size;
/* The disks after the image, served from files: LUN n is in use when s_lun_name[n] is set. */
static int s_lun_fd[TD_SCSI_LUNS];
static bool s_lun_ram[TD_SCSI_LUNS];       /* served from memory, inline: no card latency or failures */
static const char *s_lun_name[TD_SCSI_LUNS], *s_lun_file[TD_SCSI_LUNS];
static int lun_fd(uint8_t lun) { return lun == 0 ? s_img : s_lun_fd[lun]; }
/* The synthesized answer disk (--answer-dir), on LUN s_answer_lun, and the whole volume read once for the checks. */
static td_answer_vol_t *s_answer_vol;
static int s_answer_lun = -1;
static uint8_t *s_answer_all;
static td_answer_values_t s_answer_values;
/* Bytes [at, at + len) of a LUN's medium: the image file, or the synthesized answer volume. */
static bool lun_read(uint8_t lun, uint64_t at, uint8_t *buf, uint32_t len)
{
    if ((int)lun == s_answer_lun) { return td_answer_read(s_answer_vol, at, buf, len) == 0; }
    return pread(lun_fd(lun), buf, len, (off_t)at) == (ssize_t)len;
}
/* --reader: the whole card's map, built by the firmware's td_extents_whole_card, and what the host did with it. */
static td_extent_map_t s_reader_map;
static struct {
    uint64_t write_cmds, write_failed, write_bytes, write_reqs, write_sectors, read_reqs, syncs, start_stops;
    uint64_t next_report;  /* write_bytes at which the next progress line is printed */
} s_reader;
static td_scsi_t s_scsi;
static td_bot_t s_bot;
static td_trace_t s_trace;
static uint8_t s_buf[2][TD_BOT_CHUNK];
static struct { uint64_t card_failures, cmds_in_bytes, mismatches, stalls_in, stalls_out, msr, bus_resets, cancels; } s_stat;

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000U + (uint64_t)ts.tv_nsec / 1000U;
}
static uint32_t now_ms(void *ctx) { (void)ctx; return (uint32_t)((now_us() - s_t0) / 1000U); }
static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("%9.3f ", (double)(now_us() - s_t0) / 1e6);
    vprintf(fmt, ap);
    putchar('\n');
    fflush(stdout);
    va_end(ap);
}

/* ---- timers: a card read finishing, bytes finishing on the bus ---- */
typedef enum { T_NONE, T_IO, T_IN } tkind_t;
static struct { tkind_t kind; uint64_t due; } s_tm[2];  /* [0] io, [1] bus */
static void arm(int slot, tkind_t kind, uint64_t due) { s_tm[slot].kind = kind; s_tm[slot].due = due; }

/* ---- the host's requests (QEMU bulk packets) and what td_bot queued ---- */
typedef struct { uint64_t id; uint32_t want, got; uint8_t *data; } hin_t;
typedef struct { uint64_t id; uint8_t *data; uint32_t len, off; } hout_t;
static hin_t s_hin[QUEUE];
static unsigned s_hin_n;
static hout_t s_hout[QUEUE];
static unsigned s_hout_n;
static struct { uint8_t *buf; uint32_t len, off; bool armed; } s_din, s_dout;
static bool s_halt_in, s_halt_out;
static uint32_t s_in_move;      /* bytes on the bus until the T_IN timer */
static uint64_t s_bus_free;     /* the bus carries earlier bytes until then */
static td_bot_io_t s_io;        /* the card request in progress (T_IO) */
static bool s_io_fail;          /* every attempt at it failed */

static void reply_in(hin_t *h, uint8_t status)
{
    struct usb_redir_bulk_packet_header hd = {.endpoint = EP_IN, .status = status,
                                              .length = (uint16_t)h->got, .length_high = (uint16_t)(h->got >> 16)};
    usbredirparser_send_bulk_packet(s_p, h->id, &hd, h->data, (int)h->got);
    free(h->data);
}
static void reply_out(hout_t *h, uint8_t status, uint32_t len)
{
    struct usb_redir_bulk_packet_header hd = {.endpoint = EP_OUT, .status = status,
                                              .length = (uint16_t)len, .length_high = (uint16_t)(len >> 16)};
    usbredirparser_send_bulk_packet(s_p, h->id, &hd, NULL, 0);
    usbredirparser_free_packet_data(s_p, h->data);
}
static void pop_in(void) { memmove(&s_hin[0], &s_hin[1], (--s_hin_n) * sizeof(s_hin[0])); }
static void pop_out(void) { memmove(&s_hout[0], &s_hout[1], (--s_hout_n) * sizeof(s_hout[0])); }

static void hex(const uint8_t *b, size_t n, char *out);

/* Streamed bytes leaving the device must be the image's bytes at that place in the command's stream. */
static void check_in(const uint8_t *data, uint32_t len)
{
    const td_plan_t *pl = &s_bot.plan;
    int i = s_din.buf == s_buf[0] ? 0 : s_din.buf == s_buf[1] ? 1 : -1;
    if (!len || i < 0 || !pl->stream || pl->cd || pl->dir != TD_DIR_IN) { return; }
    if (s_din.len == 13 && !memcmp(s_din.buf, "USBS", 4)) { return; }  /* the CSW */
    uint64_t at = (uint64_t)pl->lba * pl->unit + s_bot.boff[i] + s_din.off;
    static uint8_t want[TD_BOT_CHUNK];
    bool same = (int)s_bot.lun == s_answer_lun ? !memcmp(s_answer_all + at, data, len)
                                               : pread(lun_fd(s_bot.lun), want, len, (off_t)at) == (ssize_t)len &&
                                                 !memcmp(want, data, len);
    if (!same) {
        s_stat.mismatches++;
        say("DATA MISMATCH op=%02x lba=%u image offset=%llu len=%u", s_bot.cdb[0], pl->lba,
             (unsigned long long)at, len);
    }
}

/* Move the device's armed IN transfer into the host's oldest IN request, at bus speed. */
static void pump_in(void)
{
    if (s_tm[1].kind != T_NONE || !s_din.armed || !s_hin_n) { return; }
    hin_t *h = &s_hin[0];
    uint32_t move = s_din.len - s_din.off;
    if (move > h->want - h->got) { move = h->want - h->got; }
    if (move) {
        check_in(s_din.buf + s_din.off, move);
        memcpy(h->data + h->got, s_din.buf + s_din.off, move);
    }
    uint64_t start = s_bus_free > now_us() ? s_bus_free : now_us();
    s_bus_free = start + (uint64_t)((double)move * 1e6 / (o.rate_kibps * 1024.0));
    s_in_move = move;
    arm(1, T_IN, s_bus_free);
}
static void in_moved(void)
{
    hin_t *h = &s_hin[0];
    uint32_t move = s_in_move;
    s_din.off += move;
    h->got += move;
    s_stat.cmds_in_bytes += move;
    bool done = s_din.off == s_din.len, shortp = done && (s_din.len == 0 || s_din.len % PACKET != 0);
    if (h->got == h->want || shortp) {
        reply_in(h, usb_redir_success);
        pop_in();
    }
    if (done) {
        s_din.armed = false;
        td_bot_xfer_done(&s_bot, true, s_din.len);  /* may queue the next chunk or the CSW */
    }
    pump_in();
}

static void pump_out(void)
{
    while (s_dout.armed && s_hout_n) {
        hout_t *h = &s_hout[0];
        uint32_t move = s_dout.len - s_dout.off;
        if (move > h->len - h->off) { move = h->len - h->off; }
        memcpy(s_dout.buf + s_dout.off, h->data + h->off, move);
        s_dout.off += move;
        h->off += move;
        bool host_done = h->off == h->len, shortp = host_done && h->len % PACKET != 0;
        if (host_done) {
            reply_out(h, usb_redir_success, h->len);
            pop_out();
        }
        if (s_dout.off == s_dout.len || shortp) {
            s_dout.armed = false;
            td_bot_xfer_done(&s_bot, false, s_dout.off);
        }
    }
}

/* ---- --reader: the host's commands on the whole card, seen as each one's CSW goes out ---- */
static const char *csw_name(uint8_t status)
{
    return status == 0 ? "GOOD" : status == 1 ? "CHECK CONDITION" : "PHASE ERROR";
}
/* With an image, LUN 0's START STOP UNIT and PREVENT ALLOW MEDIUM REMOVAL only (as `lun0:`): the host's hold, which
 * `medium FILE` depends on. */
static void reader_csw(const uint8_t *csw)
{
    if (s_bot.lun != 0 || (!o.reader && s_bot.cdb[0] != 0x1B && s_bot.cdb[0] != 0x1E)) { return; }
    const uint8_t *cdb = s_bot.cdb;
    uint8_t status = csw[12];
    const td_lun_state_t *l = &s_scsi.lun[0];
    const td_sense_t *sense = &l->sense;
    const char *who = o.reader ? "reader" : "lun0";
    char held[48];
    if (l->type == TD_LUN_OPTICAL) {
        snprintf(held, sizeof(held), "tray %s, disc %s", l->tray_open ? "open" : "closed",
                 l->disc.kind == TD_DISC_DVD ? "DVD" : l->disc.kind == TD_DISC_CD ? "CD" : "none");
    } else {
        snprintf(held, sizeof(held), "medium %s", l->present ? "present" : "ejected");
    }
    switch (cdb[0]) {
    case 0x1B:  /* START STOP UNIT: LoEj 1 Start 0 is the host's eject (SBC-3 START STOP UNIT) */
        s_reader.start_stops++;
        say("%s: START STOP UNIT power=%u loej=%u start=%u: %s (sense %02x/%02x/%02x); %s%s", who,
            (unsigned)(cdb[4] >> 4), (unsigned)((cdb[4] >> 1) & 1U), (unsigned)(cdb[4] & 1U), csw_name(status),
            sense->key, sense->asc, sense->ascq, held, l->locked ? ", removal prevented" : "");
        break;
    case 0x1E:  /* PREVENT ALLOW MEDIUM REMOVAL */
        say("%s: PREVENT ALLOW MEDIUM REMOVAL prevent=%u: %s", who, (unsigned)(cdb[4] & 3U), csw_name(status));
        break;
    case 0x35:
    case 0x91:  /* SYNCHRONIZE CACHE (10) / (16): nothing is cached, GOOD */
        s_reader.syncs++;
        say("reader: SYNCHRONIZE CACHE (%s): %s; %llu bytes written so far", cdb[0] == 0x35 ? "10" : "16",
            csw_name(status), (unsigned long long)s_reader.write_bytes);
        break;
    case 0x0A: case 0x2A: case 0xAA: case 0x8A:  /* WRITE (6) / (10) / (12) / (16) */
        if (status == 0) {
            s_reader.write_cmds++;
            s_reader.write_bytes += s_bot.moved;
        } else {
            s_reader.write_failed++;
            say("reader: WRITE %02x failed: %s (sense %02x/%02x/%02x)", cdb[0], csw_name(status), sense->key,
                sense->asc, sense->ascq);
        }
        if (s_reader.write_bytes >= s_reader.next_report) {
            say("reader: %llu WRITE commands, %llu bytes written", (unsigned long long)s_reader.write_cmds,
                (unsigned long long)s_reader.write_bytes);
            while (s_reader.next_report <= s_reader.write_bytes) { s_reader.next_report += 16ULL << 20; }
        }
        break;
    default:
        break;
    }
}

/* ---- td_bot's side of the endpoints and the card ---- */
static bool op_xfer(void *ctx, bool in, uint8_t *buf, uint32_t len)
{
    (void)ctx;
    if (in) {
        if (s_din.armed || s_halt_in) { return false; }
        if (buf == s_bot.csw_buf && len == 13) { reader_csw(buf); }  /* a command's CSW leaves: its outcome */
        s_din.buf = buf; s_din.len = len; s_din.off = 0; s_din.armed = true;
        pump_in();
    } else {
        if (s_dout.armed || s_halt_out) { return false; }
        s_dout.buf = buf; s_dout.len = len; s_dout.off = 0; s_dout.armed = true;
        /* Armed only, as TinyUSB's usbd_edpt_xfer: the transfer completes later (pump_out from the host's packet or
         * the main loop), never inside td_bot's own call, which marks the endpoint busy only after this returns and
         * ignores a completion before that. A WRITE's host packet spans many 4 KiB chunks: each next chunk is armed
         * from inside the completion of the one before. */
    }
    return true;
}
static void op_stall(void *ctx, bool in)
{
    (void)ctx;
    if (in) {
        s_halt_in = true;
        s_din.armed = false;
        if (s_tm[1].kind == T_IN) {  /* the bytes on the bus still reach the host, then the stall */
            s_hin[0].got += s_in_move;
            arm(1, T_NONE, 0);
        }
        s_stat.stalls_in++;
        while (s_hin_n) { reply_in(&s_hin[0], usb_redir_stall); pop_in(); }
    } else {
        s_halt_out = true;
        s_dout.armed = false;
        s_stat.stalls_out++;
        while (s_hout_n) { reply_out(&s_hout[0], usb_redir_stall, 0); pop_out(); }
    }
}
static uint64_t latency_us(uint32_t len)
{
    double us = o.card_us * len / 4096.0 + o.jitter_us * (rand() / (double)RAND_MAX);
    if (o.pause_ppm && (unsigned)rand() % 1000000U < o.pause_ppm) { us += o.pause_ms * 1000.0; }
    return (uint64_t)us;
}
static void op_io(void *ctx, const td_bot_io_t *req)
{
    (void)ctx;
    s_io = *req;
    if (s_lun_ram[req->lun]) {  /* the tools or answer disk: read inline by the USB task (td_usb.c ram_read) */
        s_io_fail = false;
        arm(0, T_IO, now_us());
        return;
    }
    uint64_t lat = latency_us(req->len);
    int attempt = 0, attempts = o.no_retry ? 1 : 4;
    for (; o.fail_ppm && attempt < attempts; attempt++) {
        if ((unsigned)rand() % 1000000U >= o.fail_ppm) { break; }
        s_stat.card_failures++;
        say("card %s fails: lba=%u offset=%llu attempt %d", req->write ? "write" : "read", req->plan.lba,
            (unsigned long long)req->offset, attempt + 1);
        lat += 2000U * (uint64_t)(attempt + 1) + latency_us(req->len);  /* the firmware's pause, then the read again */
    }
    s_io_fail = o.fail_ppm && attempt == attempts;
    arm(0, T_IO, now_us() + lat);
}
/* The card read finished: fill td_bot's buffer only if the request is still current (the firmware copies out
 * of its worker buffer under the same rule), then report. */
static uint8_t s_cd_user[3][TD_CD_USER_BYTES], s_frame[TD_CD_FRAME_BYTES], s_sector[TD_CD_FRAME_BYTES + 296 + TD_CD_SUB_BYTES];
static td_span_t s_span;
static const uint8_t *cd_user(void *ctx, uint32_t k)
{
    (void)ctx;
    return k >= s_span.first && k < s_span.last ? s_cd_user[k - s_span.first] : NULL;
}
/* --reader: the card itself, FILE, behind td_media_transfer's io hook (main/profiles.c passes sd_io there). */
static esp_err_t reader_io(void *ctx, uint64_t lba, void *buf, uint32_t count, bool write)
{
    (void)ctx;
    size_t n = (size_t)count * 512U;
    off_t at = (off_t)(lba * 512U);
    if ((write ? pwrite(s_img, buf, n, at) : pread(s_img, buf, n, at)) != (ssize_t)n) { return ESP_FAIL; }
    if (write) {
        s_reader.write_reqs++;
        s_reader.write_sectors += count;
    } else {
        s_reader.read_reqs++;
    }
    return ESP_OK;
}
static void io_done(void)
{
    const td_bot_io_t *r = &s_io;
    bool ok = false;
    bool current = !s_io_fail && s_bot.io_busy && s_bot.io_seq == r->seq;
    if (current && o.reader && r->lun == 0) {
        /* As main/profiles.c serve_io for a writable map: the request's bytes through the whole-card map. */
        uint64_t at = (uint64_t)r->plan.lba * r->plan.unit + r->offset;
        ok = !r->plan.cd &&
             td_media_transfer(&s_reader_map, at, r->buf, r->len, r->write, reader_io, NULL) == (int32_t)r->len;
    } else if (current && !r->write) {
        if (r->plan.cd) {
            s_span = td_scsi_stream_span(&r->plan, r->offset, r->len);
            uint32_t n = s_span.last - s_span.first;
            ok = n <= 3;
            if (ok && r->plan.layout.last > 16U) {
                off_t at = (off_t)(r->plan.lba + s_span.first) * TD_CD_USER_BYTES;
                ok = pread(s_img, s_cd_user, n * TD_CD_USER_BYTES, at) == (ssize_t)(n * TD_CD_USER_BYTES);
            }
            ok = ok && td_scsi_fill_cd(&r->plan, r->offset, r->buf, r->len, cd_user, NULL, s_frame, s_sector);
        } else {
            ok = lun_read(r->lun, (uint64_t)r->plan.lba * r->plan.unit + r->offset, r->buf, r->len);
        }
    }
    td_bot_io_done(&s_bot, r->seq, ok);
}
static const td_bot_ops_t s_ops = {op_xfer, op_stall, op_io, now_ms};

/* ---- descriptors: as the firmware's (td_usb_desc.c, TinyUSB's CDC/MSC/HID macros), or MSC alone ----
 * The HID interface: boot subclass, keyboard protocol, report descriptor td_hid_report_descriptor() (keyboard report
 * ID 1, mouse report ID 2), EP 0x84 interrupt IN of TD_HID_REPORT_MAX bytes every 10 ms. */
#define HID_INTERVAL_MS 10U
static const uint8_t s_dev_composite[18] = {18, 1, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 0x3A, 0x30, 0x10, 0x40,
                                            0x02, 0x00, 1, 2, 3, 1};
static const uint8_t s_dev_msc[18] = {18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x3A, 0x30, 0x10, 0x40, 0x02, 0x00, 1, 2, 3, 1};
static const uint8_t s_cfg_composite[123] = {
    9, 2, 123, 0, 4, 1, 0, 0x80, 125,
    /* CDC ACM: IAD, communication interface 0 (header, call management, ACM, union, notification), data 1 */
    8, 0x0B, 0, 2, 0x02, 0x02, 0x00, 0,
    9, 4, 0, 0, 1, 0x02, 0x02, 0x00, 4,
    5, 0x24, 0x00, 0x20, 0x01, 5, 0x24, 0x01, 0x00, 1, 4, 0x24, 0x02, 0x02, 5, 0x24, 0x06, 0, 1,
    7, 5, EP_CDC_NOTIFY, 3, 8, 0, 16,
    9, 4, 1, 0, 2, 0x0A, 0x00, 0x00, 0,
    7, 5, EP_CDC_OUT, 2, 64, 0, 0, 7, 5, EP_CDC_IN, 2, 64, 0, 0,
    /* mass storage, interface 2 */
    9, 4, 2, 0, 2, 0x08, 0x06, 0x50, 5,
    7, 5, EP_OUT, 2, 64, 0, 0, 7, 5, EP_IN, 2, 64, 0, 0,
    /* keyboard and mouse, interface 3 (TUD_HID_DESCRIPTOR) */
    9, 4, 3, 0, 1, 0x03, 0x01, 0x01, 6,
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, TD_HID_REPORT_DESC_LEN & 0xFF, TD_HID_REPORT_DESC_LEN >> 8,
    7, 5, EP_HID_IN, 3, TD_HID_REPORT_MAX, 0, HID_INTERVAL_MS,
};
#define HID_DESC_AT (sizeof(s_cfg_composite) - 16)  /* the HID class descriptor inside the configuration */
static const uint8_t s_cfg_msc[32] = {
    9, 2, 32, 0, 1, 1, 0, 0x80, 125,
    9, 4, 0, 0, 2, 0x08, 0x06, 0x50, 0,
    7, 5, EP_OUT, 2, 64, 0, 0,
    7, 5, EP_IN, 2, 64, 0, 0,
};
static uint32_t string_desc(uint8_t index, uint8_t *out)
{
    static const char *const s[] = {NULL, "Local tools", "T-Dongle USB Tool", "SIM000000001", "Control console",
                                    "T-Dongle storage", "T-Dongle keyboard"};
    if (index == 0) { out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04; return 4; }
    if (index >= sizeof(s) / sizeof(s[0])) { return 0; }
    uint32_t n = (uint32_t)strlen(s[index]);
    out[0] = (uint8_t)(2 + 2 * n);
    out[1] = 3;
    for (uint32_t i = 0; i < n; i++) { out[2 + 2 * i] = (uint8_t)s[index][i]; out[3 + 2 * i] = 0; }
    return 2 + 2 * n;
}
/* IN requests on the serial endpoint: held, as the idle console never answers them. */
static uint64_t s_idle_ids[QUEUE];
static uint8_t s_idle_eps[QUEUE];
static unsigned s_idle_n;

/* ---- the keyboard and mouse: interface 3, EP 0x84 ----
 * The firmware's own gate and report queue, linked (components/td_usb/td_usb_guard.c, the lock-free part of
 * td_usb_hid.c): every submit, stop, take/sent, GET_REPORT and SET_REPORT below is a call into it, so the stop table (a
 * finished script keeps its queue, every other stop drops it), the releases, the counters and the boot formatting are
 * the device's. Around it, as main/hid_runner.c and td_usb_hid.c do: the script runner (td_hid_parse, td_hid_run_step
 * on the real clock; a report the full queue refuses is kept and submitted again before anything else; the end of the
 * script is a FINISHED stop; the gate closing ends the run) and the USB task (take, send, sent: one report per endpoint
 * transfer). QEMU buffers what usbredir delivers, hands one packet to each guest poll and drops packets for an endpoint
 * the guest is not polling, so here a transfer is one report per bInterval, sent only while the guest polls (interrupt
 * receiving started) and the device is configured. */
#define HID_EP_BUFSIZE TD_HID_REPORT_MAX  /* CFG_TUD_HID_EP_BUFSIZE: the control buffer of TinyUSB's HID driver */
static td_usb_hid_gate_t s_gate;
static struct {
    bool polling;                 /* the guest polls 0x84 */
    uint64_t first_poll;          /* when it first did (us since the host connected, plus 1), 0 never */
    uint8_t protocol, idle;       /* TinyUSB's protocol_mode and idle_rate */
    uint64_t next_send;           /* the endpoint takes the next report then, us */
    bool running;                 /* the runner holds a script (until it sees the gate closed) */
    td_hid_run_t run;
    uint32_t wake;                /* the runner's next step, ms */
    uint8_t pend[TD_HID_REPORT_MAX];  /* a report the full queue refused: submitted again before anything else */
    size_t pend_len;
    unsigned runs;
    bool account;                 /* the last run's account is not printed yet */
    td_usb_hid_status_t start;    /* the gate's counters when that run began */
    uint32_t script, dry_reports, hash, dry_hash;  /* reports the runner queued and the dry run's, their FNV-1a */
    uint8_t last[TD_HID_REPORT_MAX];  /* the bytes last sent on 0x84 since that run began */
    size_t last_len;
    uint8_t ep_last[TD_HID_REPORT_MAX];  /* the bytes last sent on 0x84 overall (scripts, HOGP, releases) */
    size_t ep_last_len;
} s_hid;
static td_hid_op_t s_hid_ops[TD_HID_OPS_MAX];

/* ---- Mode 3 HOGP receiver state (linked td_hogp.c + td_usb_guard.c) ---- */
#define HOGP_PEND_MAX 32U  /* buffered reports when the 8-slot HID gate queue is full (e.g. bursts or large mouse splits) */
static struct {
    td_hogp_map_t map[TD_HOGP_SLOTS];
    bool map_valid[TD_HOGP_SLOTS];
    bool auth[TD_HOGP_SLOTS];
    td_hogp_mixer_t mx;
    bool paused;          /* set by `stop`, cleared by `hogp_arm` */
    uint32_t emitted;     /* reports emitted by mixer and accepted for delivery */
    uint32_t dropped;     /* reports dropped (encode error, gate closed/busy, or retry FIFO full) */
    uint8_t pend[HOGP_PEND_MAX][TD_HID_REPORT_MAX];
    uint8_t pend_len[HOGP_PEND_MAX];
    unsigned pend_head, pend_count;
} s_hogp;

static void hogp_clear_pending(void) { s_hogp.pend_head = s_hogp.pend_count = 0; }
static void hogp_drain(void)
{
    while (s_hogp.pend_count) {
        esp_err_t err = td_usb_hid_gate_submit(&s_gate, s_hogp.pend[s_hogp.pend_head], s_hogp.pend_len[s_hogp.pend_head]);
        if (err == ESP_ERR_TIMEOUT) { return; }  /* gate queue still full; retry after next endpoint send */
        s_hogp.pend_head = (s_hogp.pend_head + 1U) % HOGP_PEND_MAX;
        s_hogp.pend_count--;
        if (err != ESP_OK) {
            s_hogp.dropped++;
            say("hogp: queued report rejected err=%d (open=%d)", (int)err, s_gate.open);
        }
    }
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}
/* Decodes a hex string (spaces/colons ignored) into out[cap]; returns byte count or -1 on invalid input. */
static int hex_decode(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (*s) {
        while (*s == ' ' || *s == '\t' || *s == ':') { s++; }
        if (!*s) { break; }
        int hi = hex_nibble(s[0]), lo = s[1] ? hex_nibble(s[1]) : -1;
        if (hi < 0 || lo < 0 || n >= cap) { return -1; }
        out[n++] = (uint8_t)((hi << 4) | lo);
        s += 2;
    }
    return (int)n;
}
static bool parse_slot(const char *s, unsigned *out, const char **rest)
{
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (end == s || v >= TD_HOGP_SLOTS) { return false; }
    *out = (unsigned)v;
    if (rest) {
        while (*end == ' ' || *end == '\t') { end++; }
        *rest = end;
    }
    return true;
}
static size_t hogp_submit_reports(const td_hid_report_t *reports, size_t count)
{
    hogp_drain();
    size_t accepted = 0;
    for (size_t i = 0; i < count; i++) {
        uint8_t enc[TD_HID_REPORT_MAX];
        size_t elen = 0;
        if (td_hid_encode(&reports[i], TD_HID_PROTO_REPORT, enc, sizeof(enc), &elen) != TD_HID_OK) {
            s_hogp.dropped++;
            say("hogp: failed to encode report kind=%d", (int)reports[i].kind);
            continue;
        }
        esp_err_t err = s_hogp.pend_count ? ESP_ERR_TIMEOUT : td_usb_hid_gate_submit(&s_gate, enc, elen);
        if (err == ESP_OK) {
            accepted++;
            s_hogp.emitted++;
        } else if (err == ESP_ERR_TIMEOUT && s_hogp.pend_count < HOGP_PEND_MAX) {
            unsigned tail = (s_hogp.pend_head + s_hogp.pend_count++) % HOGP_PEND_MAX;
            memcpy(s_hogp.pend[tail], enc, elen);
            s_hogp.pend_len[tail] = (uint8_t)elen;
            accepted++;
            s_hogp.emitted++;
        } else {
            s_hogp.dropped++;
            say("hogp: gate submit rejected kind=%d err=%d (queued=%u pend=%u open=%d)", (int)reports[i].kind,
                (int)err, s_gate.count, s_hogp.pend_count, s_gate.open);
        }
    }
    return accepted;
}

static const char *stop_name(td_hid_stop_t why)
{
    static const char *const names[] = {
        [TD_HID_STOP_NONE] = "unfinished",         [TD_HID_STOP_COMMAND] = "stopped by command",
        [TD_HID_STOP_FINISHED] = "finished",       [TD_HID_STOP_LINK] = "stopped by the link",
        [TD_HID_STOP_USB] = "stopped by USB",      [TD_HID_STOP_TIMEOUT] = "stopped by timeout",
        [TD_HID_STOP_BUTTON] = "stopped by the button", [TD_HID_STOP_FAULT] = "stopped by a fault"};
    return (unsigned)why < sizeof(names) / sizeof(names[0]) && names[why] ? names[why] : "stopped";
}
static void hex(const uint8_t *b, size_t n, char *out)
{
    out[0] = 0;
    for (size_t i = 0; i < n; i++) { sprintf(out + 3 * i, "%02x ", b[i]); }
    if (n) { out[3 * n - 1] = 0; }  /* no space after the last byte */
}
/* The run's account, once its last report has left (or when the next run starts, or at the end of the session): the
 * gate's counters since the run began. */
static void hid_account(const char *tail)
{
    td_usb_hid_status_t now;
    char last[3 * TD_HID_REPORT_MAX + 1];
    td_usb_hid_gate_status(&s_gate, &now);
    hex(s_hid.last, s_hid.last_len, last);
    say("hid run %u %s: sent %u (non-zero %u), held %u, dropped by the stop %u, last sent [%s]; script reports %u of "
        "%u, hash %08x (dry run %08x)%s", s_hid.runs, now.open ? "unfinished" : stop_name(now.last_stop),
        now.sent - s_hid.start.sent, now.nonzero - s_hid.start.nonzero, now.held - s_hid.start.held,
        now.dropped - s_hid.start.dropped, s_hid.last_len ? last : "none", s_hid.script, s_hid.dry_reports, s_hid.hash,
        s_hid.dry_hash, tail);
    s_hid.account = false;
}
/* main/hid_runner.c's step for a script: the kept report first, then the engine when it is due. */
static void hid_runner(void)
{
    if (!s_hid.running) { return; }
    if (!s_gate.open) {  /* finished or stopped: what is still to send is discarded */
        s_hid.running = false;
        s_hid.pend_len = 0;
        return;
    }
    uint32_t now = now_ms(NULL);
    for (;;) {
        if (s_hid.pend_len) {
            esp_err_t err = td_usb_hid_gate_submit(&s_gate, s_hid.pend, s_hid.pend_len);
            if (err == ESP_ERR_TIMEOUT) { return; }  /* the queue is full: again once the endpoint has taken one */
            s_hid.pend_len = 0;
            if (err != ESP_OK) {  /* not the gate closing (checked above): the engine failed */
                td_usb_hid_gate_stop(&s_gate, TD_HID_STOP_FAULT);
                return;
            }
        }
        if ((int32_t)(now - s_hid.wake) < 0) { return; }
        td_hid_report_t r;
        td_hid_step_t st = td_hid_run_step(&s_hid.run, now, &r, &s_hid.wake);
        if (st == TD_HID_STEP_DONE) {  /* a FINISHED stop keeps what is queued and appends the releases */
            td_usb_hid_gate_stop(&s_gate, TD_HID_STOP_FINISHED);
            return;
        }
        if (st != TD_HID_STEP_REPORT) { return; }  /* WAIT: the main loop comes back at s_hid.wake */
        if (td_hid_encode(&r, TD_HID_PROTO_REPORT, s_hid.pend, sizeof(s_hid.pend), &s_hid.pend_len) != TD_HID_OK) {
            s_hid.pend_len = 0;
            say("hid run %u: the engine made a report it cannot encode", s_hid.runs);
            td_usb_hid_gate_stop(&s_gate, TD_HID_STOP_FAULT);
            return;
        }
        s_hid.script++;
        s_hid.hash = td_hid_fnv1a(s_hid.hash, s_hid.pend, s_hid.pend_len);
    }
}
/* td_usb_hid_poll(): when the endpoint is free, the gate's next report in the guest's protocol, and sent() once it is
 * on its way. */
static void hid_send(uint64_t now)
{
    if (s_configured && s_hid.polling && now >= s_hid.next_send) {
        uint8_t out[TD_HID_REPORT_MAX];
        uint32_t ms = (uint32_t)((now - s_t0) / 1000U);
        bool boot = s_hid.protocol == TD_HID_PROTO_BOOT;
        size_t n = td_usb_hid_gate_take(&s_gate, boot, out);
        if (!n) { n = td_usb_hid_gate_take_idle(&s_gate, boot, ms, out); }
        if (n) {
            struct usb_redir_interrupt_packet_header h = {.endpoint = EP_HID_IN, .status = usb_redir_success,
                                                          .length = (uint16_t)n};
            usbredirparser_send_interrupt_packet(s_p, 0, &h, out, (int)n);
            td_usb_hid_gate_sent_at(&s_gate, ms);
            memcpy(s_hid.ep_last, out, n);
            s_hid.ep_last_len = n;
            if (s_hid.account) {
                memcpy(s_hid.last, out, n);
                s_hid.last_len = n;
            }
            s_hid.next_send = now + HID_INTERVAL_MS * 1000U;
        }
    }
    if (s_hid.account && !s_gate.open && !s_gate.count) { hid_account(""); }
}
/* The runner's turn, then any buffered HOGP reports, then the endpoint's. */
static void hid_service(void)
{
    hid_runner();
    hogp_drain();
    hid_send(now_us());
}
/* When hid_service() has something to do next, in now_us() time; UINT64_MAX for nothing. */
static uint64_t hid_due(void)
{
    uint64_t due = UINT64_MAX;
    if (s_hid.running && !s_gate.open) { return now_us(); }  /* the runner ends the run at once */
    if (s_hid.running && !s_hid.pend_len) { due = s_t0 + (uint64_t)s_hid.wake * 1000U; }
    if ((s_gate.count || s_hid.pend_len || s_hogp.pend_count) && s_configured && s_hid.polling &&
        s_hid.next_send < due) {
        due = s_hid.next_send;
    }
    return due;
}
/* A bus reset does not stop the output: TinyUSB calls no unmount for it, and the configuration that follows is a new
 * mount (on_set_configuration: td_usb_hid_gate_mount), which does. An unplug is the host leaving (end of main). */

/* The operator's channel (--hid-control): `run FILE`, `stop`, `status`, `medium [FILE]`, `hogp_map`, `hogp_auth`,
 * `hogp_rx`, `hogp_disc`, `hogp_arm`; one reply line each. */
static int s_ctl_listen = -1, s_ctl_fd = -1;
static char s_ctl_line[4096];
static size_t s_ctl_len;
static void ctl_reply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ctl_reply(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) { return; }
    if ((size_t)n > sizeof(line) - 2) { n = (int)sizeof(line) - 2; }
    line[n++] = '\n';
    if (write(s_ctl_fd, line, (size_t)n) != n) { say("hid control: reply not written"); }
}
/* `run FILE`: the firmware's `hid run <name>`, with the script read off this machine instead of the card. The run opens
 * the gate with the phone source. The guests here are a PC firmware, GRUB and an installer: none of them opens the
 * serial console or raises DTR, so a USB-source activation, which the gate binds to the CDC session the host holds
 * (td_usb_hid_gate_cdc), cannot exist in these tests; the phone is what starts a script while a target boots. The
 * USB-source rule is covered by the firmware's host tests. */
static void ctl_run(const char *path)
{
    static char text[TD_HID_SCRIPT_MAX + 1];
    if (s_gate.open) { ctl_reply("busy: run %u holds the gate", s_hid.runs); return; }
    int fd = open(path, O_RDONLY);
    ssize_t len = fd < 0 ? -1 : read(fd, text, sizeof(text));  /* one byte over the limit, so td_hid refuses it */
    if (fd >= 0) { close(fd); }
    if (len < 0) { ctl_reply("refused: %s: %s", path, strerror(errno)); return; }
    size_t count = 0;
    td_hid_error_t err;
    if (td_hid_parse(text, (size_t)len, s_hid_ops, TD_HID_OPS_MAX, &count, &err) != TD_HID_OK) {
        ctl_reply("refused: %s line %u %s", td_hid_err_name(err.code), err.line, err.detail);
        say("hid: %s refused: %s line %u %s", path, td_hid_err_name(err.code), err.line, err.detail);
        return;
    }
    uint32_t reports = 0, ms = 0, hash = td_hid_dry(s_hid_ops, count, NULL, NULL, &reports, &ms);
    if (s_hid.account) { hid_account(" (its releases were still queued when the next run started)"); }
    td_usb_hid_gate_status(&s_gate, &s_hid.start);
    if (td_usb_hid_gate_open(&s_gate, TD_HID_SRC_PHONE) != ESP_OK) { ctl_reply("busy: the gate is open"); return; }
    s_hid.runs++;
    s_hid.account = s_hid.running = true;
    s_hid.pend_len = s_hid.last_len = 0;
    s_hid.script = 0;
    s_hid.hash = TD_HID_FNV_OFFSET;
    s_hid.dry_hash = hash;
    s_hid.dry_reports = reports;
    td_hid_run_start(&s_hid.run, s_hid_ops, count, now_ms(NULL));
    s_hid.wake = now_ms(NULL);
    say("hid run %u: %s, %zu operations, %u reports over %u ms (dry run), protocol %s, guest %s", s_hid.runs, path,
        count, reports, ms, s_hid.protocol == TD_HID_PROTO_BOOT ? "boot" : "report",
        s_hid.polling ? "polling" : "not polling");
    ctl_reply("ok run %u operations=%zu reports=%u ms=%u hash=%08x", s_hid.runs, count, reports, ms, hash);
}
static void ctl_hogp_map(const char *arg)
{
    unsigned slot = 0;
    const char *spec = NULL;
    if (!parse_slot(arg, &slot, &spec) || !spec[0]) { ctl_reply("ERR"); return; }
    if (!strcmp(spec, "boot-kbd")) {
        td_hogp_map_boot_kbd(&s_hogp.map[slot]);
    } else if (!strcmp(spec, "boot-mouse")) {
        td_hogp_map_boot_mouse(&s_hogp.map[slot]);
    } else {
        uint8_t raw[TD_HOGP_MAP_MAX];
        int n = hex_decode(spec, raw, sizeof(raw));
        if (n <= 0 || !td_hogp_parse_map(raw, (size_t)n, &s_hogp.map[slot])) {
            s_hogp.map_valid[slot] = false;
            ctl_reply("ERR");
            return;
        }
    }
    s_hogp.map_valid[slot] = true;
    say("hogp: map slot=%u caps=%02x fields=%u rids=%u", slot, s_hogp.map[slot].caps, s_hogp.map[slot].field_count,
        s_hogp.map[slot].input_report_count);
    ctl_reply("OK caps=%02x", s_hogp.map[slot].caps);
}
static void ctl_hogp_auth(const char *arg)
{
    unsigned slot = 0;
    const char *rest = NULL;
    if (!parse_slot(arg, &slot, &rest) || (strcmp(rest, "0") && strcmp(rest, "1"))) { ctl_reply("ERR"); return; }
    s_hogp.auth[slot] = rest[0] == '1';
    say("hogp: auth slot=%u auth=%d", slot, s_hogp.auth[slot]);
    ctl_reply("OK");
}
static void ctl_hogp_rx(const char *arg)
{
    unsigned slot = 0;
    const char *rest = NULL;
    if (!parse_slot(arg, &slot, &rest) || !rest[0]) { ctl_reply("ERR"); return; }
    char *end = NULL;
    unsigned long rid = strtoul(rest, &end, 0);
    if (end == rest || rid > 255U) { ctl_reply("ERR"); return; }
    while (*end == ' ' || *end == '\t') { end++; }
    if (!*end || !s_hogp.map_valid[slot]) { ctl_reply("ERR"); return; }
    uint8_t payload[64];
    int plen = hex_decode(end, payload, sizeof(payload));
    if (plen <= 0) { ctl_reply("ERR"); return; }
    if (s_hogp.paused) {
        say("hogp: rx dropped (paused)");
        ctl_reply("OK emitted=0 blocked=%u paused=1", s_hogp.mx.kbd_blocked);
        return;
    }
    if (s_gate.open && s_gate.source != TD_HID_SRC_RECEIVER) {
        say("hogp: rx rejected (gate busy by source %d)", (int)s_gate.source);
        ctl_reply("ERR busy");
        return;
    }
    td_hogp_event_t ev;
    if (!td_hogp_decode(&s_hogp.map[slot], (uint8_t)rid, payload, (size_t)plen, &ev)) {
        ctl_reply("OK emitted=0 blocked=%u", s_hogp.mx.kbd_blocked);
        return;
    }
    td_hid_report_t reports[TD_HOGP_MOUSE_OUT_MAX];
    uint32_t blocked_before = s_hogp.mx.kbd_blocked;
    size_t n = td_hogp_mixer_input(&s_hogp.mx, slot, s_hogp.auth[slot], &ev, reports, TD_HOGP_MOUSE_OUT_MAX);
    if (s_hogp.mx.kbd_blocked > blocked_before) {
        say("hogp: kbd blocked slot=%u unauthenticated (total blocked=%u)", slot, s_hogp.mx.kbd_blocked);
    }
    size_t accepted = 0;
    if (n > 0) {
        if (!s_gate.open) {
            esp_err_t oe = td_usb_hid_gate_open(&s_gate, TD_HID_SRC_RECEIVER);
            if (oe != ESP_OK) {
                say("hogp: gate open failed err=%d", (int)oe);
                ctl_reply("ERR gate_open=%d", (int)oe);
                return;
            }
        }
        accepted = hogp_submit_reports(reports, n);
    }
    if (ev.has_mouse) {
        say("hogp: mouse slot=%u btn=%u dx=%d dy=%d wh=%d -> %zu/%zu reports", slot, ev.buttons, ev.dx, ev.dy,
            ev.wheel, accepted, n);
    }
    ctl_reply("OK emitted=%zu blocked=%u", accepted, s_hogp.mx.kbd_blocked);
}
static void ctl_hogp_disc(const char *arg)
{
    unsigned slot = 0;
    const char *rest = NULL;
    if (!parse_slot(arg, &slot, &rest) || rest[0]) { ctl_reply("ERR"); return; }
    td_hid_report_t reports[4];
    size_t n = td_hogp_mixer_release_slot(&s_hogp.mx, slot, reports, sizeof(reports) / sizeof(reports[0]));
    size_t accepted = hogp_submit_reports(reports, n);
    say("hogp: disc slot=%u emitted=%zu/%zu", slot, accepted, n);
    ctl_reply("OK emitted=%zu", accepted);
}
/* `medium FILE`: LUN 0 takes another medium while USB stays connected, as td_usb_change does (td_usb.c change_lun0):
 * only for the same device (an .img for the disk, an .iso for the drive: td_store's names; never the reader, which is
 * the card itself) and only once the host has let go of LUN 0: the disk ejected (START STOP UNIT LoEj), the drive's
 * tray open (with no host configured, or an empty drive, the tray opens here first). The disk takes the new capacity
 * and UNIT ATTENTION 06/28/00 (td_scsi_change_disk); the disc goes into the open tray, which closes (td_scsi_put_disc,
 * td_scsi_tray: 06/28/00 and a new-media event). FILE is the served and checked medium from then on; the disks after
 * LUN 0 are untouched. `medium` alone: LUN 0's state. */
static char s_medium_path[4096];
static unsigned s_medium_changes, s_medium_refused;
static void medium_refuse(const char *path, int fd, const char *why)
{
    if (fd >= 0) { close(fd); }
    s_medium_refused++;
    say("medium: %s refused: %s; LUN 0 keeps %s", path, why, o.reader ? o.reader : o.image);
    ctl_reply("refused: %s", why);
}
static void ctl_medium(const char *path)
{
    const td_lun_state_t *l = &s_scsi.lun[0];
    if (!path[0]) {
        ctl_reply("medium lun0=%s file=%s bytes=%llu present=%d tray_open=%d disc=%s locked=%d configured=%d "
                  "changes=%u refused=%u bus_resets=%llu", o.reader ? "reader" : o.disk ? "disk" : "drive",
                  o.reader ? o.reader : o.image, (unsigned long long)s_img_size, l->present, l->tray_open,
                  l->disc.kind == TD_DISC_DVD ? "dvd" : l->disc.kind == TD_DISC_CD ? "cd" : "none", l->locked,
                  s_configured, s_medium_changes, s_medium_refused, (unsigned long long)s_stat.bus_resets);
        return;
    }
    size_t n = strlen(path);
    bool iso = n > 4 && !strcasecmp(path + n - 4, ".iso"), img = n > 4 && !strcasecmp(path + n - 4, ".img");
    char why[256];
    if (o.reader) { medium_refuse(path, -1, "reader mode: LUN 0 is the card itself"); return; }
    if (!iso && !img) { medium_refuse(path, -1, "not an .img or .iso"); return; }
    if (iso == o.disk) {  /* change_lun0: ESP_ERR_NOT_SUPPORTED */
        snprintf(why, sizeof(why), "another device: LUN 0 is %s, the file %s (a host learns of it only by enumerating it)",
                 o.disk ? "a disk" : "a DVD-ROM drive", iso ? "a disc" : "a disk image");
        medium_refuse(path, -1, why);
        return;
    }
    struct stat st;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st)) { medium_refuse(path, fd, strerror(errno)); return; }
    uint64_t size = (uint64_t)st.st_size;
    td_disc_t disc;
    if (iso && td_disc_make(size, TD_DISC_AUTO, &disc) != TD_DISC_OK) {
        snprintf(why, sizeof(why), "no CD or DVD holds %llu bytes", (unsigned long long)size);
        medium_refuse(path, fd, why);
        return;
    }
    if (!iso && (size < 512U || size / 512U > UINT32_MAX)) {
        snprintf(why, sizeof(why), "not a disk of 1 to %u blocks: %llu bytes", UINT32_MAX, (unsigned long long)size);
        medium_refuse(path, fd, why);
        return;
    }
    /* The host's hold, change_lun0's ESP_ERR_INVALID_STATE: never pulled from under it. */
    if (iso && !l->tray_open) {
        if (s_configured && l->disc.kind != TD_DISC_NONE) {
            medium_refuse(path, fd, "the host holds the disc: tray closed (eject it first)");
            return;
        }
        if (!td_scsi_tray(&s_scsi, 0, true)) {
            medium_refuse(path, fd, "the tray is locked (PREVENT ALLOW MEDIUM REMOVAL)");
            return;
        }
    }
    if (!iso && s_configured && l->present) {
        medium_refuse(path, fd, "the host holds the disk: not ejected (START STOP UNIT LoEj first)");
        return;
    }
    char was[sizeof(s_medium_path)];
    uint64_t was_size = s_img_size;
    snprintf(was, sizeof(was), "%s", o.image);
    if (iso) {
        td_scsi_put_disc(&s_scsi, 0, &disc);
        td_scsi_tray(&s_scsi, 0, false);  /* the tray slides in: medium changed, new-media event */
    } else {
        td_scsi_change_disk(&s_scsi, 0, (uint32_t)(size / 512U), false);
    }
    close(s_img);  /* the new file is the served and checked medium */
    s_img = fd;
    s_img_size = size;
    snprintf(s_medium_path, sizeof(s_medium_path), "%s", path);
    o.image = s_medium_path;
    s_medium_changes++;
    if (iso) {
        snprintf(why, sizeof(why), "%s, %u blocks of 2048", disc.kind == TD_DISC_DVD ? "DVD-ROM" : "CD-ROM",
                 disc.blocks);
    } else {
        snprintf(why, sizeof(why), "disk, %llu blocks of 512", (unsigned long long)(size / 512U));
    }
    say("medium: LUN 0 changed to %s (%llu bytes, %s), was %s (%llu bytes); USB stays connected (bus resets %llu), "
        "UNIT ATTENTION 06/28/00 pending; change %u", path, (unsigned long long)size, why, was,
        (unsigned long long)was_size, (unsigned long long)s_stat.bus_resets, s_medium_changes);
    ctl_reply("ok medium %s bytes=%llu %s", path, (unsigned long long)size, why);
}
static void ctl_command(char *line)
{
    line[strcspn(line, "\r")] = 0;
    if (!strncmp(line, "run ", 4)) { ctl_run(line + 4); }
    else if (!strcmp(line, "stop")) {  /* `hid stop`: td_usb_hid_stop(TD_HID_STOP_COMMAND), open or not */
        bool was = s_gate.open;
        td_usb_hid_gate_stop(&s_gate, TD_HID_STOP_COMMAND);
        td_hogp_mixer_release_all(&s_hogp.mx, NULL, 0);
        hogp_clear_pending();
        s_hogp.paused = true;
        say("hid stop%s", was ? "" : " (no run active)");
        ctl_reply("ok stop");
    } else if (!strcmp(line, "status")) {
        td_usb_hid_status_t st;
        char last[3 * TD_HID_REPORT_MAX + 1];
        td_usb_hid_gate_status(&s_gate, &st);
        hex(s_hid.ep_last, s_hid.ep_last_len, last);
        ctl_reply("hid open=%d run=%u protocol=%s polling=%d configured=%d queued=%u sent=%u nonzero=%u held=%u "
                  "refused=%u dropped=%u last=[%s]", st.open, s_hid.runs,
                  s_hid.protocol == TD_HID_PROTO_BOOT ? "boot" : "report", s_hid.polling, s_configured, s_gate.count,
                  st.sent, st.nonzero, st.held, st.refused, st.dropped, s_hid.ep_last_len ? last : "none");
    } else if (!strncmp(line, "hogp_map ", 9)) { ctl_hogp_map(line + 9); }
    else if (!strncmp(line, "hogp_auth ", 10)) { ctl_hogp_auth(line + 10); }
    else if (!strncmp(line, "hogp_rx ", 8)) { ctl_hogp_rx(line + 8); }
    else if (!strncmp(line, "hogp_disc ", 10)) { ctl_hogp_disc(line + 10); }
    else if (!strcmp(line, "hogp_arm")) {
        s_hogp.paused = false;
        say("hogp: armed");
        ctl_reply("OK");
    } else if (!strcmp(line, "medium")) { ctl_medium(""); }
    else if (!strncmp(line, "medium ", 7)) { ctl_medium(line + 7); }
    else {
        ctl_reply("unknown command (run FILE, stop, status, medium [FILE], hogp_map, hogp_auth, hogp_rx, hogp_disc, "
                  "hogp_arm)");
    }
}
static void ctl_poll(short listen_ev, short client_ev)
{
    if ((listen_ev & POLLIN) && s_ctl_fd < 0) {
        s_ctl_fd = accept(s_ctl_listen, NULL, NULL);
        s_ctl_len = 0;
    }
    if (s_ctl_fd < 0 || !(client_ev & (POLLIN | POLLHUP))) { return; }
    ssize_t n = read(s_ctl_fd, s_ctl_line + s_ctl_len, sizeof(s_ctl_line) - 1 - s_ctl_len);
    if (n <= 0) { close(s_ctl_fd); s_ctl_fd = -1; return; }
    s_ctl_len += (size_t)n;
    char *nl;
    while ((nl = memchr(s_ctl_line, '\n', s_ctl_len))) {
        *nl = 0;
        ctl_command(s_ctl_line);
        if (s_ctl_fd < 0) { return; }
        s_ctl_len -= (size_t)(nl + 1 - s_ctl_line);
        memmove(s_ctl_line, nl + 1, s_ctl_len);
    }
    if (s_ctl_len == sizeof(s_ctl_line) - 1) { ctl_reply("line too long"); s_ctl_len = 0; }
}

/* ---- usbredir callbacks ---- */
static int io_read(void *priv, uint8_t *data, int count)
{
    (void)priv;
    ssize_t n = read(s_fd, data, (size_t)count);
    if (n == 0) { s_eof = true; return -1; }
    if (n < 0) { return errno == EAGAIN || errno == EINTR ? 0 : -1; }
    return (int)n;
}
static int io_write(void *priv, uint8_t *data, int count)
{
    (void)priv;
    ssize_t n = write(s_fd, data, (size_t)count);
    if (n < 0) { return errno == EAGAIN || errno == EINTR ? 0 : -1; }
    return (int)n;
}
static void on_log(void *priv, int level, const char *msg) { (void)priv; if (level <= 2) { say("usbredir: %s", msg); } }
static void on_hello(void *priv, struct usb_redir_hello_header *hello)
{
    (void)priv;
    say("connected: %.64s", hello->version);
    struct usb_redir_interface_info_header ii = {0};
    static const uint8_t ifs[4][3] = {{0x02, 0x02, 0x00}, {0x0A, 0x00, 0x00}, {0x08, 0x06, 0x50}, {0x03, 0x01, 0x01}};
    uint8_t msc_if = o.msc_only ? 0 : 2;
    for (unsigned i = 0; i < 4; i++) {
        if (o.msc_only && i != 2) { continue; }
        unsigned k = ii.interface_count++;
        ii.interface[k] = o.msc_only ? 0 : (uint8_t)i;
        ii.interface_class[k] = ifs[i][0]; ii.interface_subclass[k] = ifs[i][1]; ii.interface_protocol[k] = ifs[i][2];
    }
    usbredirparser_send_interface_info(s_p, &ii);
    struct usb_redir_ep_info_header ep;
    memset(&ep, 0, sizeof(ep));
    memset(ep.type, usb_redir_type_invalid, sizeof(ep.type));
#define EPI(a) (((a) & 0x80 ? 16 : 0) + ((a) & 0x0F))
    ep.type[0] = ep.type[16] = usb_redir_type_control;
    ep.max_packet_size[0] = ep.max_packet_size[16] = 64;
    ep.type[EPI(EP_OUT)] = ep.type[EPI(EP_IN)] = usb_redir_type_bulk;
    ep.max_packet_size[EPI(EP_OUT)] = ep.max_packet_size[EPI(EP_IN)] = 64;
    ep.interface[EPI(EP_OUT)] = ep.interface[EPI(EP_IN)] = msc_if;
    if (!o.msc_only) {
        ep.type[EPI(EP_CDC_NOTIFY)] = usb_redir_type_interrupt;
        ep.max_packet_size[EPI(EP_CDC_NOTIFY)] = 8; ep.interval[EPI(EP_CDC_NOTIFY)] = 16; ep.interface[EPI(EP_CDC_NOTIFY)] = 0;
        ep.type[EPI(EP_CDC_OUT)] = ep.type[EPI(EP_CDC_IN)] = usb_redir_type_bulk;
        ep.max_packet_size[EPI(EP_CDC_OUT)] = ep.max_packet_size[EPI(EP_CDC_IN)] = 64;
        ep.interface[EPI(EP_CDC_OUT)] = ep.interface[EPI(EP_CDC_IN)] = 1;
        ep.type[EPI(EP_HID_IN)] = usb_redir_type_interrupt;
        ep.max_packet_size[EPI(EP_HID_IN)] = TD_HID_REPORT_MAX; ep.interval[EPI(EP_HID_IN)] = HID_INTERVAL_MS;
        ep.interface[EPI(EP_HID_IN)] = 3;
    }
    usbredirparser_send_ep_info(s_p, &ep);
    struct usb_redir_device_connect_header dc = {.speed = usb_redir_speed_full, .vendor_id = 0x303A,
                                                  .product_id = 0x4010, .device_version_bcd = 0x0002};
    if (o.msc_only) { dc.device_class = 0; } else { dc.device_class = 0xEF; dc.device_subclass = 2; dc.device_protocol = 1; }
    usbredirparser_send_device_connect(s_p, &dc);
    s_connected = true;
}
static void drop_requests(void)
{
    for (unsigned i = 0; i < s_idle_n; i++) {
        struct usb_redir_bulk_packet_header hd = {.endpoint = s_idle_eps[i], .status = usb_redir_cancelled};
        usbredirparser_send_bulk_packet(s_p, s_idle_ids[i], &hd, NULL, 0);
    }
    s_idle_n = 0;
    while (s_hin_n) { reply_in(&s_hin[0], usb_redir_cancelled); pop_in(); }
    while (s_hout_n) { reply_out(&s_hout[0], usb_redir_cancelled, 0); pop_out(); }
    s_din.armed = s_dout.armed = false;
    arm(1, T_NONE, 0);
}
static void on_reset(void *priv)
{
    (void)priv;
    s_stat.bus_resets++;
    if (s_trace.since_reset) { say("handoff: bus reset after %u commands", s_trace.since_reset); }
    else { say("bus reset"); }
    drop_requests();
    s_halt_in = s_halt_out = false;
    s_configured = false;
    td_bot_bus_reset(&s_bot);
}
static void on_set_configuration(void *priv, uint64_t id, struct usb_redir_set_configuration_header *h)
{
    (void)priv;
    struct usb_redir_configuration_status_header st = {.status = usb_redir_success, .configuration = h->configuration};
    if (h->configuration == 1 && !s_configured) {  /* TinyUSB acts only on a change of configuration */
        s_configured = true;
        s_halt_in = s_halt_out = false;
        td_bot_open(&s_bot);
        s_hid.protocol = TD_HID_PROTO_REPORT;       /* hidd_open(): "Per Specs: default is report mode" */
        s_hid.idle = 0;
        s_hid.next_send = 0;
        td_usb_hid_gate_mount(&s_gate);             /* tud_mount_cb -> td_usb_hid_mount */
        td_hogp_mixer_release_all(&s_hogp.mx, NULL, 0);
        hogp_clear_pending();
    } else if (h->configuration == 0) {
        bool was = s_configured;
        s_configured = false;
        drop_requests();
        td_bot_bus_reset(&s_bot);
        if (was) {
            td_usb_hid_gate_stop(&s_gate, TD_HID_STOP_USB);  /* tud_umount_cb -> td_usb_hid_umount */
            td_hogp_mixer_release_all(&s_hogp.mx, NULL, 0);
            hogp_clear_pending();
        }
    }
    usbredirparser_send_configuration_status(s_p, id, &st);
}
static void on_get_configuration(void *priv, uint64_t id)
{
    (void)priv;
    struct usb_redir_configuration_status_header st = {.status = usb_redir_success, .configuration = s_configured};
    usbredirparser_send_configuration_status(s_p, id, &st);
}
static void on_set_alt(void *priv, uint64_t id, struct usb_redir_set_alt_setting_header *h)
{
    (void)priv;
    struct usb_redir_alt_setting_status_header st = {.status = h->alt ? usb_redir_inval : usb_redir_success,
                                                     .interface = h->interface, .alt = 0};
    usbredirparser_send_alt_setting_status(s_p, id, &st);
}
static void on_get_alt(void *priv, uint64_t id, struct usb_redir_get_alt_setting_header *h)
{
    (void)priv;
    struct usb_redir_alt_setting_status_header st = {.status = usb_redir_success, .interface = h->interface};
    usbredirparser_send_alt_setting_status(s_p, id, &st);
}
static void on_cancel(void *priv, uint64_t id)
{
    (void)priv;
    for (unsigned i = 0; i < s_hin_n; i++) {
        if (s_hin[i].id != id) { continue; }
        if (i == 0 && s_tm[1].kind == T_IN) { arm(1, T_NONE, 0); }  /* bytes not yet moved stay with the device */
        s_stat.cancels++;
        reply_in(&s_hin[i], usb_redir_cancelled);
        memmove(&s_hin[i], &s_hin[i + 1], (--s_hin_n - i) * sizeof(s_hin[0]));
        pump_in();
        return;
    }
    for (unsigned i = 0; i < s_idle_n; i++) {
        if (s_idle_ids[i] != id) { continue; }
        struct usb_redir_bulk_packet_header hd = {.endpoint = s_idle_eps[i], .status = usb_redir_cancelled};
        usbredirparser_send_bulk_packet(s_p, id, &hd, NULL, 0);
        memmove(&s_idle_ids[i], &s_idle_ids[i + 1], (s_idle_n - i - 1) * sizeof(s_idle_ids[0]));
        memmove(&s_idle_eps[i], &s_idle_eps[i + 1], (s_idle_n - i - 1) * sizeof(s_idle_eps[0]));
        s_idle_n--;
        return;
    }
    for (unsigned i = 0; i < s_hout_n; i++) {
        if (s_hout[i].id != id) { continue; }
        s_stat.cancels++;
        reply_out(&s_hout[i], usb_redir_cancelled, 0);
        memmove(&s_hout[i], &s_hout[i + 1], (--s_hout_n - i) * sizeof(s_hout[0]));
        return;
    }
}
/* Requests to interface 3, answered as TinyUSB's HID driver does (hid_device.c hidd_control_xfer_cb) with the
 * firmware's callbacks. Before SET_CONFIGURATION the interface has no driver and every request stalls (usbd.c: no
 * itf2drv mapping). GET/SET_INTERFACE reach us as usbredir alt-setting messages, not here. */
static uint32_t hid_control(const struct usb_redir_control_packet_header *c, const uint8_t *data, int len, uint8_t *out,
                            uint8_t *status)
{
    uint8_t type = c->requesttype & 0x60, hi = (uint8_t)(c->value >> 8), lo = (uint8_t)c->value;
    *status = usb_redir_stall;
    if (!s_configured) { return 0; }
    if (type == 0x00) {                                   /* standard: GET_DESCRIPTOR HID or REPORT only */
        if (c->request != 6 || !(c->requesttype & 0x80)) { return 0; }
        size_t n = 0;
        if (hi == 0x21) { memcpy(out, &s_cfg_composite[HID_DESC_AT], n = 9); }
        else if (hi == 0x22) { memcpy(out, td_hid_report_descriptor(&n), TD_HID_REPORT_DESC_LEN); }
        else { return 0; }
        *status = usb_redir_success;
        return (uint32_t)n;
    }
    switch (c->request) {
    case 0x01: {                                          /* GET_REPORT: type hi, ID lo; the ID first if asked */
        uint16_t room = c->length < HID_EP_BUFSIZE ? c->length : HID_EP_BUFSIZE;
        uint32_t n = 0;
        if (lo != 0 && room > 1) { out[n++] = lo; room--; }
        if (hi == 1 || hi == 2) {                         /* tud_hid_get_report_cb: input or output, no feature */
            n += td_usb_hid_gate_get(&s_gate, hi == 1, lo, out + n, room);
        }
        if (!n) { return 0; }                             /* TU_ASSERT(xferlen > 0): stall */
        *status = usb_redir_success;
        return n;
    }
    case 0x09: {                                          /* SET_REPORT: the ID dropped when it leads the data */
        if (c->length > HID_EP_BUFSIZE) { return 0; }
        const uint8_t *b = data;
        int n = len < (int)c->length ? len : (int)c->length;
        if (b && lo != 0 && n > 1 && b[0] == lo) { b++; n--; }
        if (hi == 2) { td_usb_hid_gate_set(&s_gate, lo, b, (uint16_t)n); }  /* tud_hid_set_report_cb: output reports only */
        break;
    }
    case 0x0A: s_hid.idle = hi; td_usb_hid_gate_set_idle(&s_gate, hi, now_ms(NULL)); break;  /* SET_IDLE */
    case 0x02: out[0] = s_hid.idle; *status = usb_redir_success; return 1;      /* GET_IDLE */
    case 0x03: out[0] = s_hid.protocol; *status = usb_redir_success; return 1;  /* GET_PROTOCOL */
    case 0x0B:                                            /* SET_PROTOCOL: wValue as is */
        if (s_hid.protocol != lo) { say("hid: guest sets %s protocol", lo == TD_HID_PROTO_BOOT ? "boot" : "report"); }
        s_hid.protocol = lo;
        s_gate.boot = lo == TD_HID_PROTO_BOOT;            /* tud_hid_set_protocol_cb */
        break;
    default: return 0;
    }
    *status = usb_redir_success;
    return 0;
}
static void on_control(void *priv, uint64_t id, struct usb_redir_control_packet_header *c, uint8_t *data, int len)
{
    (void)priv;
    static uint8_t out[256];
    uint32_t n = 0;
    uint8_t status = usb_redir_success;
    bool in = c->requesttype & 0x80;
    uint8_t type = c->requesttype & 0x60, rcpt = c->requesttype & 0x1F;
    if (type == 0x00 && c->request == 6 && in && rcpt == 0) {  /* GET_DESCRIPTOR */
        uint8_t dt = (uint8_t)(c->value >> 8);
        if (dt == 1) { memcpy(out, o.msc_only ? s_dev_msc : s_dev_composite, n = 18); }
        else if (dt == 2 && o.msc_only) { memcpy(out, s_cfg_msc, n = sizeof(s_cfg_msc)); }
        else if (dt == 2) { memcpy(out, s_cfg_composite, n = sizeof(s_cfg_composite)); }
        else if (dt == 3) { if (!(n = string_desc((uint8_t)c->value, out))) { status = usb_redir_stall; } }
        else { status = usb_redir_stall; }
    } else if (rcpt == 1 && (c->index & 0xFF) == 3 && !o.msc_only && (type == 0x00 || type == 0x20)) {
        n = hid_control(c, data, len, out, &status);
    } else if (type == 0x00 && c->request == 0 && in) {     /* GET_STATUS */
        out[0] = rcpt == 2 && ((c->index == EP_IN && s_halt_in) || (c->index == EP_OUT && s_halt_out));
        out[1] = 0;
        n = 2;
    } else if (type == 0x00 && (c->request == 1 || c->request == 3) && rcpt == 2 && c->value == 0) {
        if (c->index != EP_IN && c->index != EP_OUT) {
            /* Other endpoints (e.g. EP_HID_IN, CDC) are never halted here; CLEAR_FEATURE succeeds cleanly. */
            if (c->request == 3) { status = usb_redir_stall; }
        } else {
            bool ep_in = c->index == EP_IN;                       /* CLEAR / SET FEATURE (ENDPOINT_HALT) */
            if (c->request == 1) {
                /* Mirror TinyUSB usbd_edpt_clear_stall(): clear STALLED and BUSY before the class callback.
                 * Preserve an already-armed CBW receive on EP_OUT in ST_CMD (td_bot_clear_halt skips re-arming it). */
                if (ep_in) {
                    s_halt_in = false;
                    if (s_tm[1].kind == T_IN) { arm(1, T_NONE, 0); }
                    s_din.armed = false;
                } else {
                    s_halt_out = false;
                    if (!s_bot.cbw_armed) { s_dout.armed = false; }
                }
                td_bot_clear_halt(&s_bot, ep_in);
                pump_in();
                pump_out();
            } else {
                op_stall(NULL, ep_in);
            }
        }
    } else if (type == 0x20 && c->request == 0xFF && !in) {  /* Bulk-Only Mass Storage Reset */
        s_stat.msr++;
        say("mass storage reset");
        /* BOT 1.0 §3.1: preserve s_halt_in/s_halt_out; abort in-flight IN and non-CBW OUT so a later xfer can arm. */
        if (s_tm[1].kind == T_IN) { arm(1, T_NONE, 0); }
        s_din.armed = false;
        if (!s_bot.cbw_armed) { s_dout.armed = false; }
        td_bot_mass_storage_reset(&s_bot);
        pump_out();
    } else if (type == 0x20 && c->request == 0xFE && in) {   /* GET MAX LUN */
        out[0] = td_bot_max_lun(&s_bot);
        n = 1;
    } else if (type == 0x20 && !o.msc_only && (c->index & 0xFF) < 2) {  /* CDC ACM: idle answers */
        static uint8_t line_coding[7] = {0x00, 0xC2, 0x01, 0x00, 0, 0, 8};  /* 115200 8N1 */
        if (c->request == 0x20 && !in && data && len >= 7) { memcpy(line_coding, data, 7); }
        else if (c->request == 0x21 && in) { memcpy(out, line_coding, n = 7); }
        else if (in) { status = usb_redir_stall; }
        /* SET_CONTROL_LINE_STATE: accepted */
    } else {
        status = usb_redir_stall;
    }
    if (status != usb_redir_success) { n = 0; }
    if (n > c->length) { n = c->length; }
    c->status = status;
    c->length = in ? (uint16_t)n : c->length;
    usbredirparser_send_control_packet(s_p, id, c, in ? out : NULL, in ? (int)n : 0);
    if (data) { usbredirparser_free_packet_data(s_p, data); }
    (void)len;
}
static void on_bulk(void *priv, uint64_t id, struct usb_redir_bulk_packet_header *b, uint8_t *data, int len)
{
    (void)priv;
    uint32_t want = b->length | (uint32_t)b->length_high << 16;
    if (b->endpoint == EP_IN) {
        if (s_halt_in || s_hin_n == QUEUE) {
            hin_t h = {.id = id};
            reply_in(&h, usb_redir_stall);
        } else {
            s_hin[s_hin_n++] = (hin_t){.id = id, .want = want, .data = malloc(want ? want : 1)};
            if (!want) { reply_in(&s_hin[--s_hin_n], usb_redir_success); }
            pump_in();
        }
        if (data) { usbredirparser_free_packet_data(s_p, data); }
    } else if (b->endpoint == EP_OUT) {
        hout_t h = {.id = id, .data = data, .len = (uint32_t)len};
        if (s_halt_out || s_hout_n == QUEUE) { reply_out(&h, usb_redir_stall, 0); }
        else { s_hout[s_hout_n++] = h; pump_out(); }
    } else if (!o.msc_only && b->endpoint == EP_CDC_IN && s_idle_n < QUEUE) {  /* the console has nothing to say */
        s_idle_ids[s_idle_n] = id;
        s_idle_eps[s_idle_n++] = b->endpoint;
        if (data) { usbredirparser_free_packet_data(s_p, data); }
    } else if (!o.msc_only && b->endpoint == EP_CDC_OUT) {  /* typed into the console: accepted, ignored */
        struct usb_redir_bulk_packet_header hd = {.endpoint = b->endpoint, .status = usb_redir_success,
                                                  .length = (uint16_t)len, .length_high = (uint16_t)(len >> 16)};
        usbredirparser_send_bulk_packet(s_p, id, &hd, NULL, 0);
        if (data) { usbredirparser_free_packet_data(s_p, data); }
    } else {
        struct usb_redir_bulk_packet_header hd = {.endpoint = b->endpoint, .status = usb_redir_inval};
        usbredirparser_send_bulk_packet(s_p, id, &hd, NULL, 0);
        if (data) { usbredirparser_free_packet_data(s_p, data); }
    }
}
/* Interrupt IN: the guest starts and stops polling. The serial state notification never has anything to say; the
 * keyboard's reports go out from hid_send() while it is polled. */
static void on_start_int(void *priv, uint64_t id, struct usb_redir_start_interrupt_receiving_header *h)
{
    (void)priv;
    struct usb_redir_interrupt_receiving_status_header st = {.status = usb_redir_success, .endpoint = h->endpoint};
    usbredirparser_send_interrupt_receiving_status(s_p, id, &st);
    if (h->endpoint == EP_HID_IN && !s_hid.polling) {
        s_hid.polling = true;
        if (!s_hid.first_poll) { s_hid.first_poll = now_us() - s_t0 + 1; }
        say("hid: guest polls 0x84 (%s protocol)", s_hid.protocol == TD_HID_PROTO_BOOT ? "boot" : "report");
    }
}
static void on_stop_int(void *priv, uint64_t id, struct usb_redir_stop_interrupt_receiving_header *h)
{
    (void)priv;
    struct usb_redir_interrupt_receiving_status_header st = {.status = usb_redir_success, .endpoint = h->endpoint};
    usbredirparser_send_interrupt_receiving_status(s_p, id, &st);
    if (h->endpoint == EP_HID_IN && s_hid.polling) {
        s_hid.polling = false;
        say("hid: guest stops polling 0x84");
    }
}

/* ---- the flight recorder, written out like `trace live` ---- */
static void dump_trace(void)
{
    FILE *f = o.trace ? fopen(o.trace, "w") : NULL;
    if (!f) { return; }
    const td_trace_counts_t *c = &s_trace.counts;
    fprintf(f, "trace live now_ms=%u reasons=%02x total=%u anomalies=%u saved=0 save=ESP_OK\n", now_ms(NULL),
            s_trace.reasons, s_trace.total, s_trace.anomaly_seq);
    fprintf(f, "trace live cmds=%u failed=%u phase=%u stalls=%u medium=%u msr=%u clears=%u resets=%u bad=%u max_ms=%u\n",
            c->cmds, c->failed, c->phase, c->stalls, c->medium, c->msr, c->clears, c->bus_resets, c->bad_cbw, c->max_ms);
    char line[160];
    for (uint32_t i = 0; i < TD_TRACE_LIVE; i++) {
        const td_trace_rec_t *r = td_trace_latest(&s_trace, TD_TRACE_LIVE, i);
        if (!r) { break; }
        td_trace_format(r, line, sizeof(line));
        fprintf(f, "%s\n", line);
    }
    fclose(f);
}

static void on_signal(int sig) { (void)sig; s_stop = true; }

/* A read-only disk from a file on LUN lun, served from memory; its size is the file's, in 512-byte blocks. */
static void open_ram_lun(uint8_t lun, const char *path, const char *product)
{
    struct stat st;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st)) { perror(path); exit(1); }
    s_lun_fd[lun] = fd;
    s_lun_ram[lun] = true;
    s_lun_name[lun] = product;
    s_lun_file[lun] = path;
    td_scsi_set_disk(&s_scsi, lun, (uint32_t)((uint64_t)st.st_size / 512U), false, product);
}

/* ---- --answer-dir: the set read off this machine, as td_store reads it off the card ---- */
static void usage(void);
static char s_set_dir[1024];
static bool set_path(const char *rel, char *out, size_t n)
{
    int w = rel[0] ? snprintf(out, n, "%s/%s", s_set_dir, rel) : snprintf(out, n, "%s", s_set_dir);
    return w > 0 && (size_t)w < n;
}
static esp_err_t dir_stat(void *ctx, const char *rel, bool *is_dir, uint64_t *size)
{
    (void)ctx;
    char path[2048];
    struct stat st;
    if (!set_path(rel, path, sizeof(path)) || stat(path, &st)) { return ESP_ERR_NOT_FOUND; }
    *is_dir = S_ISDIR(st.st_mode);
    *size = *is_dir ? 0 : (uint64_t)st.st_size;
    return ESP_OK;
}
static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static esp_err_t dir_list(void *ctx, const char *rel, td_answer_each_fn each, void *arg)
{
    (void)ctx;
    char path[2048], item[3072];
    char *names[256];
    unsigned count = 0;
    if (!set_path(rel, path, sizeof(path))) { return ESP_ERR_INVALID_ARG; }
    DIR *d = opendir(path);
    if (!d) { return ESP_ERR_NOT_FOUND; }
    for (struct dirent *e; (e = readdir(d)) && count < 256;) {
        if (e->d_name[0] != '.') { names[count++] = strdup(e->d_name); }  /* hidden names: never listed (td_store) */
    }
    closedir(d);
    qsort(names, count, sizeof(names[0]), by_name);  /* name order, as td_store_list_dir */
    for (unsigned i = 0; i < count; i++) {
        struct stat st;
        snprintf(item, sizeof(item), "%s/%s", path, names[i]);
        if (!stat(item, &st)) { each(arg, names[i], S_ISDIR(st.st_mode), S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size); }
        free(names[i]);
    }
    return ESP_OK;
}
static esp_err_t dir_read(void *ctx, const char *rel, uint64_t offset, uint8_t *buf, uint32_t len)
{
    (void)ctx;
    char path[2048];
    if (!set_path(rel, path, sizeof(path))) { return ESP_ERR_INVALID_ARG; }
    int fd = open(path, O_RDONLY);
    if (fd < 0) { return ESP_ERR_NOT_FOUND; }
    ssize_t got = pread(fd, buf, len, (off_t)offset);
    close(fd);
    return got == (ssize_t)len ? ESP_OK : ESP_FAIL;
}
/* Build the answer disk from --answer-dir/--answer-set and its --answer-value pairs, on LUN lun. */
static void open_answer_dir(uint8_t lun)
{
    static char json[TD_ANSWER_MANIFEST_MAX + 2];
    static td_answer_set_t set;
    char path[2048], why[TD_ANSWER_DETAIL_MAX];
    snprintf(s_set_dir, sizeof(s_set_dir), "%s/%s", o.answer_dir, o.answer_set);
    snprintf(path, sizeof(path), "%s/answer.json", s_set_dir);
    FILE *f = fopen(path, "rb");
    size_t len = f ? fread(json, 1, sizeof(json) - 1, f) : 0;
    if (f) { fclose(f); }
    if (!f || len > TD_ANSWER_MANIFEST_MAX) { fprintf(stderr, "%s: missing or larger than the firmware reads\n", path); exit(1); }
    json[len] = 0;
    if (td_answer_parse(json, &set, why, sizeof(why)) != ESP_OK) { fprintf(stderr, "%s: %s\n", path, why); exit(1); }
    FILE *vf = o.answer_values_file ? fopen(o.answer_values_file, "r") : NULL;
    if (o.answer_values_file && !vf) { perror(o.answer_values_file); exit(1); }
    char line[TD_ANSWER_KEY_MAX + TD_ANSWER_VALUE_MAX + 4];
    while (vf && fgets(line, sizeof(line), vf)) {  /* KEY=VALUE per line; the value may hold spaces */
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) { continue; }
        const char *eq = strchr(line, '=');
        size_t key_len = eq ? (size_t)(eq - line) : 0;
        if (!eq || !key_len || key_len > TD_ANSWER_KEY_MAX || strlen(eq + 1) > TD_ANSWER_VALUE_MAX ||
            s_answer_values.count >= TD_ANSWER_VARS_MAX) {
            fprintf(stderr, "%s: not KEY=VALUE within the limits: %.*s\n", o.answer_values_file, (int)key_len, line);
            exit(1);
        }
        td_answer_pair_t *p = &s_answer_values.pairs[s_answer_values.count++];
        memcpy(p->key, line, key_len);
        snprintf(p->value, sizeof(p->value), "%s", eq + 1);
    }
    if (vf) { fclose(vf); }
    const td_answer_src_t src = {NULL, dir_stat, dir_list, dir_read};  /* td_answer keeps its own copy */
    if (td_answer_build(&src, &set, &s_answer_values, &s_answer_vol, why, sizeof(why)) != ESP_OK) {
        fprintf(stderr, "%s: %s\n", s_set_dir, why);
        exit(1);
    }
    uint64_t bytes = td_answer_bytes(s_answer_vol);
    s_answer_all = malloc(bytes);
    if (!s_answer_all || td_answer_read(s_answer_vol, 0, s_answer_all, (uint32_t)bytes)) {
        fprintf(stderr, "%s: the volume cannot be read whole\n", s_set_dir);
        exit(1);
    }
    s_answer_lun = lun;
    s_lun_name[lun] = "T-Dongle answers";
    s_lun_file[lun] = s_set_dir;
    td_scsi_set_disk(&s_scsi, lun, (uint32_t)(bytes / 512U), false, "T-Dongle answers");
}

static void usage(void)
{
    fprintf(stderr, "usage: sim_dongle --socket PATH (--image FILE [--disk] | --reader FILE (the whole card, rw))\n"
                    "       [--msc-only] [--seconds S] [--trace OUT] [--rate KIBPS] [--card-us US] [--jitter-us US]\n"
                    "       [--pause-ppm N] [--pause-ms MS] [--fail-ppm N] [--no-retry]\n"
                    "       [--answer-image FILE | --answer-dir DIR --answer-set SET\n"
                    "       [--answer-values FILE (KEY=VALUE per line)]] [--tools-image FILE] [--seed N]\n"
                    "       [--hid-control PATH (Unix socket: run FILE | stop | status | medium [FILE])]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--disk")) { o.disk = true; continue; }
        if (!strcmp(a, "--msc-only")) { o.msc_only = true; continue; }
        if (!strcmp(a, "--no-retry")) { o.no_retry = true; continue; }
        if (!v) { usage(); }
        i++;
        if (!strcmp(a, "--socket")) { o.socket = v; }
        else if (!strcmp(a, "--image")) { o.image = v; }
        else if (!strcmp(a, "--reader")) { o.reader = v; }
        else if (!strcmp(a, "--trace")) { o.trace = v; }
        else if (!strcmp(a, "--tools-image")) { o.tools_image = v; }
        else if (!strcmp(a, "--answer-image")) { o.answer_image = v; }
        else if (!strcmp(a, "--answer-dir")) { o.answer_dir = v; }
        else if (!strcmp(a, "--answer-set")) { o.answer_set = v; }
        else if (!strcmp(a, "--answer-values")) { o.answer_values_file = v; }
        else if (!strcmp(a, "--seconds")) { o.seconds = atof(v); }
        else if (!strcmp(a, "--rate")) { o.rate_kibps = atof(v); }
        else if (!strcmp(a, "--card-us")) { o.card_us = atof(v); }
        else if (!strcmp(a, "--jitter-us")) { o.jitter_us = atof(v); }
        else if (!strcmp(a, "--pause-ppm")) { o.pause_ppm = (unsigned)atoi(v); }
        else if (!strcmp(a, "--pause-ms")) { o.pause_ms = atof(v); }
        else if (!strcmp(a, "--fail-ppm")) { o.fail_ppm = (unsigned)atoi(v); }
        else if (!strcmp(a, "--seed")) { o.seed = (unsigned)atoi(v); }
        else if (!strcmp(a, "--hid-control")) { o.hid_control = v; }
        else { usage(); }
    }
    if (!o.socket || !o.image == !o.reader || (o.reader && o.disk) || (o.hid_control && o.msc_only)) { usage(); }
    srand(o.seed);
    const char *medium = o.reader ? o.reader : o.image;
    s_img = open(medium, o.reader ? O_RDWR : O_RDONLY);
    struct stat st;
    if (s_img < 0 || fstat(s_img, &st)) { perror(medium); return 1; }
    s_img_size = (uint64_t)st.st_size;

    /* The SCSI target as td_usb sets it up: a drive with the disc the image fits, a read-only disk, or the reader. */
    td_scsi_init(&s_scsi);
    td_scsi_set_serial(&s_scsi, "SIM000000001");  /* the same serial the emulated iSerialNumber shows */
    if (o.reader) {
        /* The card's map as the firmware builds it; a size it refuses (an empty map) is refused here too. */
        td_extents_whole_card(&s_reader_map, s_img_size % 512U ? 0 : s_img_size / 512U, true);
        if (!s_reader_map.extent_count) {
            fprintf(stderr, "%s: not a card of whole 512-byte sectors, 1 to %u of them\n", medium, UINT32_MAX);
            return 1;
        }
        td_scsi_set_disk(&s_scsi, 0, s_reader_map.total_sectors512, s_reader_map.writable, "TF card reader");
        s_reader.next_report = 16ULL << 20;
    } else if (o.disk) {
        td_scsi_set_disk(&s_scsi, 0, (uint32_t)(s_img_size / 512U), false, "Card image disk");
    } else {
        td_disc_t disc;
        if (td_disc_make(s_img_size, TD_DISC_AUTO, &disc) != TD_DISC_OK) {
            fprintf(stderr, "%s: no CD or DVD holds %llu bytes\n", o.image, (unsigned long long)s_img_size);
            return 1;
        }
        td_scsi_set_drive(&s_scsi, 0, "Virtual DVD-ROM", &disc);
    }
    /* The RAM-served and synthesized disks after the image, contiguous as the layer above keeps them: answers, then
     * tools. */
    uint8_t next_lun = 1;
    if ((o.answer_image && o.answer_dir) || (!o.answer_dir != !o.answer_set)) { usage(); }
    if (o.answer_image) { open_ram_lun(next_lun++, o.answer_image, "T-Dongle answers"); }
    if (o.answer_dir) { open_answer_dir(next_lun++); }
    if (o.tools_image) { open_ram_lun(next_lun++, o.tools_image, "T-Dongle tools"); }
    td_bot_init(&s_bot, &s_scsi, &s_ops, NULL, s_buf[0], s_buf[1]);
    s_t0 = now_us();
    td_trace_clear(&s_trace);
    td_trace_init(&s_trace, 0, 0);
    td_bot_set_trace(&s_bot, &s_trace);

    int ls = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = {.sun_family = AF_UNIX};
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", o.socket);
    unlink(o.socket);
    if (ls < 0 || bind(ls, (struct sockaddr *)&sa, sizeof(sa)) || listen(ls, 1)) { perror(o.socket); return 1; }
    if (o.hid_control) {  /* the operator's channel, read once the host is connected */
        struct sockaddr_un ca = {.sun_family = AF_UNIX};
        snprintf(ca.sun_path, sizeof(ca.sun_path), "%s", o.hid_control);
        unlink(o.hid_control);
        s_ctl_listen = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s_ctl_listen < 0 || bind(s_ctl_listen, (struct sockaddr *)&ca, sizeof(ca)) || listen(s_ctl_listen, 1)) {
            perror(o.hid_control);
            return 1;
        }
    }
    struct sigaction act = {.sa_handler = on_signal};   /* no SA_RESTART: a signal also ends the wait for the host */
    sigemptyset(&act.sa_mask);
    sigaction(SIGTERM, &act, NULL);
    sigaction(SIGINT, &act, NULL);
    say("listening on %s, image %s (%llu bytes, %s), rate %.0f KiB/s, card %.0f+%.0f us/4KiB, pauses %u ppm x %.0f ms",
         o.socket, medium, (unsigned long long)s_img_size,
         o.reader ? "the whole card: reader, read-write" : o.disk ? "disk" : "disc", o.rate_kibps, o.card_us,
         o.jitter_us, o.pause_ppm, o.pause_ms);
    for (unsigned l = 1; l < TD_SCSI_LUNS; l++) {
        if (s_lun_name[l]) { say("LUN %u: %s from %s", l, s_lun_name[l], s_lun_file[l]); }
    }
    struct pollfd lp = {.fd = ls, .events = POLLIN};   /* the host gets --seconds to connect, too */
    int waited = s_stop ? 0 : poll(&lp, 1, (int)(o.seconds * 1000));
    if (waited <= 0) { say("end: no host connected (%s)", waited < 0 || s_stop ? "stopped" : "time"); return 1; }
    s_fd = accept(ls, NULL, NULL);
    if (s_fd < 0) { perror("accept"); return 1; }
    fcntl(s_fd, F_SETFL, fcntl(s_fd, F_GETFL) | O_NONBLOCK);
    s_t0 = now_us();

    s_p = usbredirparser_create();
    s_p->log_func = on_log;
    s_p->read_func = io_read;
    s_p->write_func = io_write;
    s_p->hello_func = on_hello;
    s_p->reset_func = on_reset;
    s_p->set_configuration_func = on_set_configuration;
    s_p->get_configuration_func = on_get_configuration;
    s_p->set_alt_setting_func = on_set_alt;
    s_p->get_alt_setting_func = on_get_alt;
    s_p->cancel_data_packet_func = on_cancel;
    s_p->control_packet_func = on_control;
    s_p->bulk_packet_func = on_bulk;
    s_p->start_interrupt_receiving_func = on_start_int;
    s_p->stop_interrupt_receiving_func = on_stop_int;
    uint32_t caps[USB_REDIR_CAPS_SIZE] = {0};
    usbredirparser_caps_set_cap(caps, usb_redir_cap_connect_device_version);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_ep_info_max_packet_size);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_64bits_ids);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_32bits_bulk_length);
    usbredirparser_init(s_p, "td-sim 1", caps, USB_REDIR_CAPS_SIZE, usbredirparser_fl_usb_host);

    uint64_t end = s_t0 + (uint64_t)(o.seconds * 1e6);
    while (!s_stop && !s_eof && now_us() < end) {
        uint64_t next = end;
        for (int k = 0; k < 2; k++) { if (s_tm[k].kind && s_tm[k].due < next) { next = s_tm[k].due; } }
        if (hid_due() < next) { next = hid_due(); }
        uint64_t now = now_us();
        struct timespec ts = {0, 0};
        if (next > now) { ts.tv_sec = (time_t)((next - now) / 1000000U); ts.tv_nsec = (long)((next - now) % 1000000U) * 1000; }
        struct pollfd pfd[3] = {{.fd = s_fd, .events = POLLIN | (usbredirparser_has_data_to_write(s_p) ? POLLOUT : 0)},
                                {.fd = s_ctl_listen, .events = POLLIN}, {.fd = s_ctl_fd, .events = POLLIN}};
        int pr = ppoll(pfd, 3, &ts, NULL);  /* a negative fd is skipped */
        if (pr > 0 && (pfd[0].revents & (POLLIN | POLLHUP))) {
            if (usbredirparser_do_read(s_p) == usbredirparser_read_io_error && s_eof) { break; }
        }
        if (pr > 0) { ctl_poll(pfd[1].revents, pfd[2].revents); }
        now = now_us();
        if (s_tm[0].kind == T_IO && s_tm[0].due <= now) { arm(0, T_NONE, 0); io_done(); }
        if (s_tm[1].kind == T_IN && s_tm[1].due <= now) { arm(1, T_NONE, 0); in_moved(); }
        pump_out();  /* host data waiting for an OUT transfer td_bot armed since (a card write freed a buffer) */
        hid_service();
        while (usbredirparser_has_data_to_write(s_p)) {
            if (usbredirparser_do_write(s_p) != 0) { break; }
        }
    }
    dump_trace();
    if (s_eof) { td_usb_hid_gate_stop(&s_gate, TD_HID_STOP_USB); }  /* the host left: unplugged (tud_umount_cb) */
    if (s_hid.account) {
        char tail[80];
        snprintf(tail, sizeof(tail), " (%u reports never sent at the end)", s_gate.count);
        hid_account(tail);
    }
    if (!o.msc_only) {
        td_usb_hid_status_t st;
        td_usb_hid_gate_status(&s_gate, &st);
        say("hid: guest polled 0x84: %s; protocol at the end %s; reports sent %u (non-zero %u), held %u; runs %u",
            s_hid.first_poll ? "yes" : "never", s_hid.protocol == TD_HID_PROTO_BOOT ? "boot" : "report", st.sent,
            st.nonzero, st.held, s_hid.runs);
        char ep_last[3 * TD_HID_REPORT_MAX + 1];
        hex(s_hid.ep_last, s_hid.ep_last_len, ep_last);
        say("hogp: emitted=%u blocked=%u dropped=%u last=[%s]", s_hogp.emitted, s_hogp.mx.kbd_blocked, s_hogp.dropped,
            s_hid.ep_last_len ? ep_last : "none");
    }
    say("card failures %llu (attempts that failed)", (unsigned long long)s_stat.card_failures);
    if (s_medium_changes || s_medium_refused) {
        say("medium: changes on LUN 0 %u, refused %u; LUN 0 at the end %s", s_medium_changes, s_medium_refused,
            o.reader ? o.reader : o.image);
    }
    if (o.reader) {
        say("reader: WRITE commands %llu (failed %llu), bytes written %llu, card write requests %llu (sectors %llu), "
            "card read requests %llu, START STOP UNIT %llu, SYNCHRONIZE CACHE %llu; medium %s at the end",
            (unsigned long long)s_reader.write_cmds, (unsigned long long)s_reader.write_failed,
            (unsigned long long)s_reader.write_bytes, (unsigned long long)s_reader.write_reqs,
            (unsigned long long)s_reader.write_sectors, (unsigned long long)s_reader.read_reqs,
            (unsigned long long)s_reader.start_stops, (unsigned long long)s_reader.syncs,
            s_scsi.lun[0].present ? "present" : "ejected by the host");
    }
    say("end: %s; commands %u, bytes in %llu, DATA MISMATCHES %llu, anomalies %u (reasons %02x), stalls in %llu "
         "out %llu, mass storage resets %llu, bus resets %llu, cancels %llu, max command %u ms",
         s_eof ? "host disconnected" : s_stop ? "stopped" : "time", s_trace.counts.cmds,
         (unsigned long long)s_stat.cmds_in_bytes, (unsigned long long)s_stat.mismatches, s_trace.anomaly_seq,
         s_trace.reasons, (unsigned long long)s_stat.stalls_in, (unsigned long long)s_stat.stalls_out,
         (unsigned long long)s_stat.msr, (unsigned long long)s_stat.bus_resets, (unsigned long long)s_stat.cancels,
         s_trace.counts.max_ms);
    return s_stat.mismatches ? 3 : 0;
}
