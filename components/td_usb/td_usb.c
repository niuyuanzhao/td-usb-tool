#include "td_usb.h"
#include "td_usb_guard.h"
#include "td_usb_hid.h"
#include "td_usb_hid_priv.h"
#include "td_profile.h"
#include "td_scsi.h"
#include <string.h>
#include <stdlib.h>
#include "esp_private/usb_phy.h"
#include "esp_timer.h"
#ifdef ESP_PLATFORM
#include "esp_mac.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "tusb.h"
#include "class/msc/msc.h"
#include "device/usbd_pvt.h"

typedef struct { uint32_t session; char text[160]; } line_t;
/* One LUN as presented. The live table is touched by the USB task only (the mass-storage driver and
 * media_transitions run there), so it needs no lock; the staging table crosses cores under s_mux. */
typedef struct {
    bool active, stream, answer, cdrom, writable, builtin;
    bool reader;           /* the whole card as a card reader's disk (a stream disk; td_usb_media_t.reader) */
    uint8_t *ram;          /* owned when !builtin && !stream */
    const uint8_t *flash;  /* a read-only image in flash (the tools disk); never owned */
    uint32_t block_count;
    uint16_t block_size;
    uint8_t disc;          /* cdrom: td_disc_want_t */
    char id[TD_USB_ID_MAX];
} lun_t;

static QueueHandle_t s_commands, s_replies;
static TaskHandle_t s_task, s_caller, s_io_task;
static usb_phy_handle_t s_phy, s_serial_phy;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static td_usb_status_t s_status;
static volatile bool s_stop, s_ok, s_reinsert;
static lun_t s_lun[TD_USB_LUN_COUNT];      /* USB task only */
static lun_t s_stage[TD_USB_LUN_COUNT];    /* s_mux: staged by the media worker while detached */
static bool s_staged[TD_USB_LUN_COUNT];    /* s_mux */
static lun_t s_answer;                      /* s_mux: the answer disk, after LUN 0 and any staged LUN */
static bool s_answer_on;                    /* s_mux */
static lun_t s_tools;                       /* s_mux: the tools disk, after the answer disk when that is on */
static bool s_tools_on;                     /* s_mux */
_Static_assert(TD_USB_LUN_COUNT <= TD_SCSI_LUNS, "every presented LUN needs a SCSI LUN");
static volatile bool s_detach_requested, s_attach_requested;  // s_mux
static uint32_t s_cdc_session;  // s_mux, advanced before media transitions and on each USB configuration

/* Mass storage: the SCSI target and its Bulk-Only transport, USB task only. */
static td_scsi_t s_scsi;
static td_bot_t s_bot;
static uint8_t s_ep_in, s_ep_out;
static uint32_t s_rejected_base;  /* write refusals of earlier USB sessions */
/* Three 4-byte-aligned internal DRAM buffers (12 KiB total, same as before). Normal transfers run zero-copy:
 * s_bot owns two buffers and hands one directly to Core 1 (s_worker_held). On a rare reset while Core 1 is still
 * running, drop_requests() swaps that buffer out for s_spare so Core 1 finishes into s_spare while s_bot keeps two
 * clean, unshared buffers for the next command. */
CFG_TUSB_MEM_ALIGN static uint8_t s_pool[3][TD_BOT_CHUNK];
_Static_assert(__alignof__(s_pool) >= 4 && TD_BOT_CHUNK % 4U == 0, "BOT DMA buffers are 4-byte aligned");
static uint8_t *s_spare = s_pool[2];  /* USB task: spare buffer swapped in on reset while worker is busy */
static uint8_t *s_worker_held;        /* USB task: buffer currently held by Core-1 worker, or NULL */
static td_usb_io_t s_queued;     // USB task: the BOT's request, waiting until the worker is free
static bool s_queued_valid;      // USB task
static bool s_worker_busy;       // USB task: the worker holds a request (maybe stale) and has not reported
static bool s_worker_read;       // USB task: direction of the request currently with the worker
static td_usb_io_t s_io;         // s_mux: the request handed to the worker
static bool s_io_pending;        // s_mux: not yet taken by the worker
static uint32_t s_io_current;    // s_mux: its sequence number; 0 once a reset made it stale
/* One request for LUN 0's medium at a time, applied by the USB task: the tray's three steps (td_usb_tray) and a medium
 * change (td_usb_change). */
typedef enum { OP_OPEN = TD_TRAY_OPEN, OP_PUT = TD_TRAY_PUT, OP_CLOSE = TD_TRAY_CLOSE, OP_CHANGE } lun0_op_t;
static volatile bool s_tray_requested;  // s_mux
static lun0_op_t s_tray_op;             // s_mux
static td_usb_media_t s_tray_disc;      // s_mux: the disc (PUT) or the new medium (CHANGE)
static uint32_t s_tray_seq, s_tray_done;  // s_mux
static esp_err_t s_tray_result;         // s_mux
/* USB-task mirror cache for refresh_media_state() to avoid spinlock on idle/unchanged loops. */
typedef struct {
    bool valid, all_ejected;
    bool ejected[TD_USB_LUN_COUNT], tray_open[TD_USB_LUN_COUNT], locked[TD_USB_LUN_COUNT];
    uint8_t disc[TD_USB_LUN_COUNT];
    uint32_t rejected;
    int64_t last_us;
} media_mirror_cache_t;
static media_mirror_cache_t s_media_cache;

static void counter(uint32_t *p)
{
    portENTER_CRITICAL(&s_mux);
    (*p)++;
    portEXIT_CRITICAL(&s_mux);
}
/* The INQUIRY product a LUN presents, which names the device to the host (it reads it once, at enumeration). Every
 * disk is the same SBC disk (td_scsi_set_disk); only its product tells them apart. The reader is the whole card behind
 * a USB card reader's slot, so it reads as one. */
static const char *product_of(bool cdrom, bool reader, bool tools, bool answer, bool stream)
{
    return cdrom ? "Virtual DVD-ROM" : reader ? "TF card reader" : tools ? "T-Dongle tools" :
           answer ? "T-Dongle answers" : stream ? "Card image disk" : "Readonly profile";
}
static const char *lun_product(const lun_t *l)
{
    return product_of(l->cdrom, l->reader, l->flash != NULL, l->answer, l->stream);
}
/* The live or staged form of a medium (td_usb_media_valid has accepted it). */
static void to_lun(lun_t *d, const td_usb_media_t *m)
{
    *d = (lun_t){.active = true, .stream = m->stream, .answer = m->answer, .reader = m->reader, .cdrom = m->cdrom,
                 .writable = m->writable, .builtin = m->builtin, .ram = m->ram, .flash = m->flash,
                 .block_count = m->block_count, .block_size = m->block_size, .disc = m->cdrom ? m->disc : 0};
    strlcpy(d->id, m->id, sizeof(d->id));
}
/* The host no longer holds a LUN: an ejected disk, an open tray or an empty drive. USB task only. */
static bool lun_ejected(unsigned i)
{
    const td_lun_state_t *l = &s_scsi.lun[i];
    if (l->type == TD_LUN_OPTICAL) { return l->tray_open || l->disc.kind == TD_DISC_NONE; }
    return l->type != TD_LUN_DISK || !l->present;
}
/* Refresh the status mirror from the live LUN table. Call inside the critical section. */
static void mirror_luns(void)
{
    s_status.lun_count = 1;
    for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) {
        td_usb_lun_status_t *d = &s_status.lun[i];
        const lun_t *l = &s_lun[i];
        if (i && l->active) { s_status.lun_count = (uint8_t)(i + 1U); }
        d->active = l->active;
        d->stream = l->stream;
        d->cdrom = l->cdrom;
        d->writable = l->writable;
        d->block_count = l->block_count;
        d->block_size = l->block_size;
        d->tools = l->flash != NULL;
        d->answer = l->answer;
        d->reader = l->reader;
        strlcpy(d->id, l->active ? l->id : "none", sizeof(d->id));
    }
    uint64_t bytes = (uint64_t)s_lun[0].block_count * s_lun[0].block_size;
    s_status.profile_size = bytes > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (uint32_t)bytes;
    strlcpy(s_status.profile_id, s_lun[0].active ? s_lun[0].id : "none", sizeof(s_status.profile_id));
}
/* What the host's commands changed: eject and tray state, write refusals. USB task, every loop.
 * Skips the spinlock unless SCSI state changed or 20 ms have elapsed since the last mirror write. */
static void refresh_media_state(void)
{
    bool ejected[TD_USB_LUN_COUNT], tray_open[TD_USB_LUN_COUNT], locked[TD_USB_LUN_COUNT];
    uint8_t disc[TD_USB_LUN_COUNT];
    bool all = true;
    for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) {
        const td_lun_state_t *l = &s_scsi.lun[i];
        ejected[i] = lun_ejected(i);  /* a LUN not presented counts as ejected */
        tray_open[i] = l->type == TD_LUN_OPTICAL && l->tray_open;
        locked[i] = l->locked;
        disc[i] = l->type == TD_LUN_OPTICAL ? (uint8_t)l->disc.kind : 0;
        all = all && ejected[i];
    }
    uint32_t rejected = s_rejected_base + s_scsi.rejected_writes;
    bool changed = !s_media_cache.valid || s_media_cache.all_ejected != all || s_media_cache.rejected != rejected;
    for (unsigned i = 0; !changed && i < TD_USB_LUN_COUNT; i++) {
        if (s_media_cache.ejected[i] != ejected[i] || s_media_cache.tray_open[i] != tray_open[i] ||
            s_media_cache.locked[i] != locked[i] || s_media_cache.disc[i] != disc[i]) {
            changed = true;
        }
    }
    int64_t now_us = esp_timer_get_time();
    if (!changed && (now_us - s_media_cache.last_us) < 20000) { return; }
    s_media_cache.valid = true;
    s_media_cache.all_ejected = all;
    s_media_cache.rejected = rejected;
    s_media_cache.last_us = now_us;
    for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) {
        s_media_cache.ejected[i] = ejected[i];
        s_media_cache.tray_open[i] = tray_open[i];
        s_media_cache.locked[i] = locked[i];
        s_media_cache.disc[i] = disc[i];
    }
    portENTER_CRITICAL(&s_mux);
    if (!s_status.publishing) {
        /* A switch replaces every LUN together: the host holds the media while it holds any of them. */
        s_status.ejected = all;
        s_status.media_present = !s_status.ejected;
    }
    for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) {
        s_status.lun[i].ejected = ejected[i];
        s_status.lun[i].tray_open = tray_open[i];
        s_status.lun[i].locked = locked[i];
        s_status.lun[i].disc = disc[i];
    }
    s_status.msc_rejected_writes = rejected;
    portEXIT_CRITICAL(&s_mux);
}
/* A medium change on LUN 0 (td_usb_change), from the live table and the SCSI state. USB task only. */
static esp_err_t change_lun0(const td_usb_media_t *m, bool configured)
{
    lun_t want;
    to_lun(&want, m);
    lun_t *cur = &s_lun[0];
    const td_lun_state_t *l = &s_scsi.lun[0];
    if (!cur->active || !cur->stream || !want.stream || cur->cdrom != want.cdrom ||
        strcmp(lun_product(cur), lun_product(&want))) {
        return ESP_ERR_NOT_SUPPORTED;  /* another device: a host learns of it only by enumerating it */
    }
    if (want.cdrom) {
        td_disc_t d;
        if (l->type != TD_LUN_OPTICAL ||
            td_disc_make((uint64_t)want.block_count * TD_DISC_BLOCK, (td_disc_want_t)want.disc, &d) != TD_DISC_OK) {
            return ESP_ERR_INVALID_ARG;
        }
        /* The host holds a disc in a closed tray: never pulled. With no host, or an empty drive, the tray opens. */
        if (!l->tray_open && ((configured && l->disc.kind != TD_DISC_NONE) || !td_scsi_tray(&s_scsi, 0, true))) {
            return ESP_ERR_INVALID_STATE;
        }
        td_scsi_put_disc(&s_scsi, 0, &d);
        td_scsi_tray(&s_scsi, 0, false);  /* the tray slides in: medium changed, new-media event */
    } else {
        /* The host holds the disk until it ejects it; with no host configured nobody does. */
        if (l->type != TD_LUN_DISK || (configured && l->present)) { return ESP_ERR_INVALID_STATE; }
        td_scsi_change_disk(&s_scsi, 0, want.block_count, want.writable);
    }
    cur->block_count = want.block_count;
    cur->writable = want.writable;
    cur->disc = want.disc;
    strlcpy(cur->id, want.id, sizeof(cur->id));
    return ESP_OK;
}
/* Apply a request for LUN 0's medium (td_usb_tray, td_usb_change). USB task, every loop. */
static void tray_step(void)
{
    if (!s_tray_requested) { return; }
    portENTER_CRITICAL(&s_mux);
    bool requested = s_tray_requested;
    lun0_op_t op = s_tray_op;
    td_usb_media_t disc = s_tray_disc;
    uint32_t seq = s_tray_seq;
    bool configured = s_status.mounted;
    s_tray_requested = false;
    portEXIT_CRITICAL(&s_mux);
    if (!requested) { return; }
    const td_lun_state_t *l = &s_scsi.lun[0];
    esp_err_t r = ESP_OK;
    if (op == OP_CHANGE) {
        r = change_lun0(&disc, configured);
    } else if (!s_lun[0].active || !s_lun[0].cdrom || l->type != TD_LUN_OPTICAL) {
        r = ESP_ERR_NOT_SUPPORTED;
    } else if (op == OP_OPEN) {
        /* The host holds a disc in a closed tray: never pulled, only asked for, as a locked tray. */
        bool held = configured && !l->tray_open && l->disc.kind != TD_DISC_NONE;
        if (held || !td_scsi_tray(&s_scsi, 0, true)) {
            td_scsi_eject_request(&s_scsi, 0);
            r = ESP_ERR_INVALID_STATE;
        }
    } else if (op == OP_PUT) {
        td_disc_t d;
        if (!l->tray_open) {
            r = ESP_ERR_INVALID_STATE;
        } else if (td_disc_make((uint64_t)disc.block_count * TD_DISC_BLOCK, (td_disc_want_t)disc.disc, &d) !=
                   TD_DISC_OK) {
            r = ESP_ERR_INVALID_ARG;
        } else {
            td_scsi_put_disc(&s_scsi, 0, &d);
            lun_t *dst = &s_lun[0];
            dst->block_count = disc.block_count;
            dst->disc = disc.disc;
            strlcpy(dst->id, disc.id, sizeof(dst->id));
        }
    } else {
        td_scsi_tray(&s_scsi, 0, false);
    }
    s_media_cache.valid = false;
    portENTER_CRITICAL(&s_mux);
    mirror_luns();
    s_tray_result = r;
    s_tray_done = seq;
    portEXIT_CRITICAL(&s_mux);
}
/* Configure the SCSI target from the live table, as a freshly powered device. USB task, behind a disconnect. */
static void apply_luns(void)
{
    s_media_cache.valid = false;
    s_rejected_base += s_scsi.rejected_writes;
    td_scsi_init(&s_scsi);
#ifdef ESP_PLATFORM
    uint8_t mac[6];
    if (esp_efuse_mac_get_default(mac) == ESP_OK) {
        static const char hex[] = "0123456789ABCDEF";
        char serial[13];
        for (int i = 0; i < 6; i++) {
            serial[2 * i] = hex[mac[i] >> 4];
            serial[2 * i + 1] = hex[mac[i] & 15];
        }
        serial[12] = 0;
        td_scsi_set_serial(&s_scsi, serial);
    }
#endif
    for (uint8_t i = 0; i < TD_USB_LUN_COUNT; i++) {
        const lun_t *l = &s_lun[i];
        if (!l->active) { continue; }
        if (l->cdrom) {
            td_disc_t disc;  /* the medium asked for, else the one the image fits (CD-ROM up to 80 minutes) */
            if (td_disc_make((uint64_t)l->block_count * TD_DISC_BLOCK, (td_disc_want_t)l->disc, &disc) ==
                TD_DISC_OK) {
                td_scsi_set_drive(&s_scsi, i, lun_product(l), &disc);
            }
        } else {
            /* Removable, writable unless staged read-only (a microSD slot has no write-protect switch), no cache
             * (WCE 0), no FORMAT UNIT or UNMAP; named by its product (lun_product). */
            td_scsi_set_disk(&s_scsi, i, l->block_count, l->writable, lun_product(l));
        }
    }
}
/* The standing disks after LUN 0 and the LUNs staged after it, from LUN `next` on, contiguous: the answer disk,
 * then the tools disk; one that finds no free LUN is not presented. With s_mux held, or before the USB task. */
static void place_standing(unsigned next)
{
    if (s_answer_on && next < TD_USB_LUN_COUNT) { s_lun[next++] = s_answer; }
    if (s_tools_on && next < TD_USB_LUN_COUNT) { s_lun[next++] = s_tools; }
    for (; next < TD_USB_LUN_COUNT; next++) { memset(&s_lun[next], 0, sizeof(s_lun[next])); }
}
static void set_lun0_builtin(void)
{
    lun_t *l = &s_lun[0];
    memset(l, 0, sizeof(*l));
    l->active = true;
    l->builtin = true;
    l->block_size = 512;
    l->block_count = (uint32_t)(td_profile_size() / 512);
    strlcpy(l->id, "builtin", sizeof(l->id));
}
void td_usb_status(td_usb_status_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_status;
    portEXIT_CRITICAL(&s_mux);
    td_usb_hid_usb_status(out);
}
void tud_mount_cb(void)
{
    portENTER_CRITICAL(&s_mux);
    s_status.mounted = true;
    s_status.suspended = false;
    s_status.sessions++;
    if (!++s_cdc_session) { ++s_cdc_session; }
    portEXIT_CRITICAL(&s_mux);
    xQueueReset(s_commands);
    xQueueReset(s_replies);
    td_usb_hid_mount();  /* a new configuration: stop, and the releases go first */
}
void tud_umount_cb(void)
{
    portENTER_CRITICAL(&s_mux);
    s_status.mounted = s_status.cdc_connected = false;
    if (!++s_cdc_session) { ++s_cdc_session; }
    portEXIT_CRITICAL(&s_mux);
    xQueueReset(s_commands);
    xQueueReset(s_replies);
    td_usb_hid_umount();
}
void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
    portENTER_CRITICAL(&s_mux);
    s_status.suspended = true;
    portEXIT_CRITICAL(&s_mux);
}
void tud_resume_cb(void)
{
    portENTER_CRITICAL(&s_mux);
    s_status.suspended = false;
    portEXIT_CRITICAL(&s_mux);
}
void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts)
{
    (void)itf; (void)rts;
    portENTER_CRITICAL(&s_mux);
    s_status.cdc_connected = dtr;
    portEXIT_CRITICAL(&s_mux);
}
/* The HID callbacks are td_usb_hid.c's. */

/* ---- mass storage: medium requests ---- */

/* A RAM LUN, served inline by the USB task: the built-in flash image or an owned FAT image (read-only). */
static bool ram_read(const lun_t *l, const td_bot_io_t *req)
{
    uint64_t total = (uint64_t)l->block_count * l->block_size;
    uint64_t at = (uint64_t)req->plan.lba * req->plan.unit + req->offset;
    if (req->write || req->plan.cd || at > total || req->len > total - at) { return false; }
    if (l->builtin) {
        return td_profile_read((uint32_t)(at / 512), (uint32_t)(at % 512), req->buf, req->len) == (int32_t)req->len;
    }
    if (l->flash) {
        memcpy(req->buf, l->flash + at, req->len);
        return true;
    }
    if (!l->ram) { return false; }
    memcpy(req->buf, l->ram + at, req->len);
    return true;
}
static void drop_requests(void)
{
    s_queued_valid = false;
    if (s_worker_busy && s_worker_held != NULL) {
        /* Swap the buffer still held by Core 1 out for s_spare so Core 1 finishes into s_spare
         * while s_bot immediately owns two clean, unshared buffers for the next command. */
        for (unsigned k = 0; k < 2; k++) {
            if (s_bot.buf[k] == s_worker_held) {
                uint8_t *tmp = s_bot.buf[k];
                s_bot.buf[k] = s_spare;
                s_spare = tmp;
                break;
            }
        }
    }
    portENTER_CRITICAL(&s_mux);
    s_io_current = 0;  /* the worker may skip what it holds; it still reports, which frees it */
    portEXIT_CRITICAL(&s_mux);
}
/* Give the waiting request to the worker once it has reported its previous one. USB task. */
static void handoff(void)
{
    if (!s_queued_valid || s_worker_busy) { return; }
    s_queued_valid = false;
    if (!s_io_task) {
        td_bot_io_done(&s_bot, s_queued.seq, false);
        return;
    }
    s_worker_busy = true;
    s_worker_held = s_queued.buf;
    s_worker_read = !s_queued.write;
    td_usb_io_t req = s_queued;
    portENTER_CRITICAL(&s_mux);
    s_io = req;
    s_io_pending = true;
    s_io_current = req.seq;
    portEXIT_CRITICAL(&s_mux);
    xTaskNotifyGive(s_io_task);
}
/* The worker reported (through usbd_defer_func, so this runs in the USB task). */
static void io_complete(void *param)
{
    uint32_t word = (uint32_t)(uintptr_t)param;
    uint32_t seq = word >> 1;
    bool ok = (word & 1U) != 0;
    s_worker_busy = false;
    s_worker_held = NULL;
    if (s_bot.io_busy && s_bot.io_seq == seq) {
        counter(!ok ? &s_status.msc_io_errors : s_worker_read ? &s_status.msc_reads : &s_status.msc_writes);
        td_bot_io_done(&s_bot, seq, ok);
    }
    handoff();
}
static void bot_io(void *ctx, const td_bot_io_t *req)
{
    (void)ctx;
    const lun_t *l = req->lun < TD_USB_LUN_COUNT ? &s_lun[req->lun] : NULL;
    if (!l || !l->active || !(l->stream || l->answer)) {
        bool ok = l && l->active && ram_read(l, req);
        counter(ok ? &s_status.msc_reads : &s_status.msc_io_errors);
        td_bot_io_done(&s_bot, req->seq, ok);
        return;
    }
    s_queued = *req;
    /* Decided by the live table: a card image and the reader (the whole card) alike are TD_USB_SOURCE_CARD, so a
     * reader's WRITE reaches the worker exactly as a writable image's does. */
    s_queued.source = l->answer ? TD_USB_SOURCE_ANSWER : TD_USB_SOURCE_CARD;
    s_queued_valid = true;
    handoff();
}
static bool bot_xfer(void *ctx, bool in, uint8_t *buf, uint32_t len)
{
    (void)ctx;
    return usbd_edpt_xfer(0, in ? s_ep_in : s_ep_out, buf, (uint16_t)len, false);
}
static void bot_stall(void *ctx, bool in)
{
    (void)ctx;
    usbd_edpt_stall(0, in ? s_ep_in : s_ep_out);
}
static td_trace_t *s_trace;           /* flight recorder, set before start */
static uint32_t (*s_trace_now)(void);
static uint32_t bot_now(void *ctx) { (void)ctx; return s_trace_now ? s_trace_now() : 0; }
static const td_bot_ops_t s_bot_ops = {bot_xfer, bot_stall, bot_io, bot_now};
void td_usb_set_trace(td_trace_t *tr, uint32_t (*now_ms)(void))
{
    s_trace = tr;
    s_trace_now = now_ms;
}

/* ---- mass storage: the class driver, in place of TinyUSB's MSC (CFG_TUD_MSC 0) ---- */

static void msc_init(void) {}
static bool msc_deinit(void) { return true; }
static void msc_reset(uint8_t rhport)
{
    (void)rhport;
    td_bot_bus_reset(&s_bot);
    drop_requests();
}
static uint16_t msc_open(uint8_t rhport, tusb_desc_interface_t const *itf, uint16_t max_len)
{
    uint16_t len = sizeof(tusb_desc_interface_t) + 2 * sizeof(tusb_desc_endpoint_t);
    if (itf->bInterfaceClass != TUSB_CLASS_MSC || itf->bInterfaceSubClass != MSC_SUBCLASS_SCSI ||
        itf->bInterfaceProtocol != MSC_PROTOCOL_BOT || max_len < len ||
        !usbd_open_edpt_pair(rhport, tu_desc_next(itf), 2, TUSB_XFER_BULK, &s_ep_out, &s_ep_in)) {
        return 0;
    }
    td_bot_open(&s_bot);
    return len;
}
static bool msc_control(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req)
{
    if (stage != CONTROL_STAGE_SETUP) { return true; }
    if (req->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD &&
        req->bmRequestType_bit.recipient == TUSB_REQ_RCPT_ENDPOINT) {
        if (req->bRequest == TUSB_REQ_CLEAR_FEATURE && req->wValue == TUSB_REQ_FEATURE_EDPT_HALT) {
            bool was_io = s_bot.io_busy;
            td_bot_clear_halt(&s_bot, tu_u16_low(req->wIndex) == s_ep_in);  /* usbd has already cleared it */
            if (was_io && !s_bot.io_busy) {
                drop_requests();
            }
        }
        return true;
    }
    if (req->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS ||
        req->bmRequestType_bit.recipient != TUSB_REQ_RCPT_INTERFACE ||
        req->wIndex != TD_USB_IF_MSC) {
        return false;
    }
    if (req->bRequest == MSC_REQ_RESET && req->bmRequestType_bit.direction == TUSB_DIR_OUT &&
        req->wValue == 0 && req->wLength == 0) {
        drop_requests();
        td_bot_mass_storage_reset(&s_bot);
        return tud_control_status(rhport, req);
    }
    if (req->bRequest == MSC_REQ_GET_MAX_LUN && req->bmRequestType_bit.direction == TUSB_DIR_IN &&
        req->wValue == 0 && req->wLength == 1) {
        static uint8_t max_lun;  /* the control transfer reads it after this returns */
        max_lun = td_bot_max_lun(&s_bot);
        return tud_control_xfer(rhport, req, &max_lun, 1);
    }
    return false;
}
static bool msc_xfer(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred)
{
    (void)rhport;
    bool in = ep_addr == s_ep_in;
    if (result == XFER_RESULT_SUCCESS) {
        td_bot_xfer_done(&s_bot, in, xferred);
    } else {
        /* An aborted bulk transfer: BOT enters Reset Recovery (both endpoints stalled until a Mass Storage Reset),
         * and any Core-1 request still in flight is invalidated first. */
        drop_requests();
        td_bot_xfer_failed(&s_bot, in);
    }
    return true;
}
static const usbd_class_driver_t s_msc_driver = {
    .name = "TD-MSC",
    .init = msc_init,
    .deinit = msc_deinit,
    .reset = msc_reset,
    .open = msc_open,
    .control_xfer_cb = msc_control,
    .xfer_cb = msc_xfer,
    .xfer_isr = NULL,
    .sof = NULL,
};
usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *driver_count)
{
    *driver_count = 1;
    return &s_msc_driver;
}

static void serial_step(void)
{
    static line_t input;
    static size_t used;
    static bool discard;
    static uint32_t receive_session;
    if (!tud_cdc_available() && uxQueueMessagesWaiting(s_replies) == 0) { return; }
    portENTER_CRITICAL(&s_mux);
    uint32_t session = s_cdc_session;
    bool transitioning = s_status.publishing;
    portEXIT_CRITICAL(&s_mux);
    if (transitioning) { return; }
    if (receive_session != session) {
        receive_session = session;
        used = 0;
        discard = false;
    }
    while (tud_cdc_available()) {
        char ch;
        if (tud_cdc_read(&ch, 1) != 1) { break; }
        if (ch == '\r') { continue; }
        if (ch == '\n') {
            if (!discard && used) {
                input.text[used] = 0;
                input.session = session;
                if (xQueueSend(s_commands, &input, 0) != pdTRUE) { counter(&s_status.cdc_overflow); }
            }
            used = 0;
            discard = false;
        } else if (!discard) {
            if (used + 1 < sizeof(input.text)) { input.text[used++] = ch; }
            else { discard = true; counter(&s_status.cdc_overflow); }
        }
    }
    if (tud_cdc_connected()) {
        line_t reply;
        while (tud_cdc_write_available() >= sizeof(reply.text) + 2 &&
               xQueueReceive(s_replies, &reply, 0) == pdTRUE) {
            if (reply.session != session) { continue; }
            tud_cdc_write_str(reply.text);
            tud_cdc_write_str("\r\n");
        }
        tud_cdc_write_flush();
    }
}
static void release(lun_t *l)
{
    if (!l->builtin && !l->stream) { free(l->ram); }
    memset(l, 0, sizeof(*l));
}
/* USB task only. Every media change happens here, behind a disconnect that quiesces the mass-storage driver.
 * detach: release every owned RAM image while disconnected, so the next media never needs a second copy
 * beside Bluetooth. attach: move the staged table into place and reconnect. reinsert: present again. */
static void media_transitions(void)
{
    if (!s_detach_requested && !s_attach_requested && !s_reinsert) { return; }
    portENTER_CRITICAL(&s_mux);
    bool detach = s_detach_requested, attach = s_attach_requested, reinsert = s_reinsert;
    s_detach_requested = s_attach_requested = s_reinsert = false;
    portEXIT_CRITICAL(&s_mux);
    if (detach || reinsert) {
        xQueueReset(s_commands);
        xQueueReset(s_replies);
        tud_cdc_read_flush();
        tud_cdc_write_clear();
        tud_disconnect();
        /* Nothing in flight survives the disconnect: any medium request is now stale. */
        td_bot_bus_reset(&s_bot);
        drop_requests();
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    if (detach) {
        for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) { release(&s_lun[i]); }
        portENTER_CRITICAL(&s_mux);
        s_status.detached = true;
        mirror_luns();
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    if (attach) {
        portENTER_CRITICAL(&s_mux);
        /* The live table is empty after detach; ownership moves from staging without a copy of the data. The
         * staged LUNs keep their order, never a gap; at most TD_USB_LUN_COUNT - 1 follow LUN 0, so all fit. */
        unsigned next = 1;
        s_lun[0] = s_stage[0];
        for (unsigned i = 1; i < TD_USB_LUN_COUNT; i++) {
            if (s_staged[i]) { s_lun[next++] = s_stage[i]; }
        }
        place_standing(next);
        memset(s_stage, 0, sizeof(s_stage));
        memset(s_staged, 0, sizeof(s_staged));
        portEXIT_CRITICAL(&s_mux);
    }
    if (attach || reinsert) {
        apply_luns();  /* a reconnect is a power-on for the host: every disk present, every tray closed */
        portENTER_CRITICAL(&s_mux);
        s_status.media_present = true;
        s_status.ejected = false;
        s_status.publishing = false;
        s_status.detached = false;
        mirror_luns();
        portEXIT_CRITICAL(&s_mux);
        tud_connect();
    }
}
/* The CDC session as the HID gate needs it: a script the computer page started ends with its session. */
static void hid_cdc_step(void)
{
    portENTER_CRITICAL(&s_mux);
    uint32_t session = s_cdc_session;
    bool connected = s_status.cdc_connected;
    portEXIT_CRITICAL(&s_mux);
    td_usb_hid_cdc(session, connected);
}
static void usb_task(void *unused)
{
    (void)unused;
    /* The emergency stop's interrupt, on this core (core 0). Without it the phone and the commands still stop the
     * output; the button is the backup. */
    (void)td_usb_hid_install_button();
    /* Double-buffer the MSC Bulk-IN TX FIFO (128 B = 2 FS packets) using spare DWC2 SPRAM. */
    tud_configure_param_t dwc2_cfg = {
        .dwc2 = {.bm_double_buffered = (uint16_t)(1u << (TD_EP_MSC_IN & 0x0Fu)), .vbus_sensing = false},
    };
    (void)tud_configure(0, TUD_CFGID_DWC2, &dwc2_cfg);
    tusb_rhport_init_t init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_FULL};
    s_ok = tusb_rhport_init(0, &init);
    xTaskNotifyGive(s_caller);
    while (s_ok && !s_stop) {
        tud_task_ext(5, false);
        tray_step();
        refresh_media_state();
        serial_step();
        media_transitions();
        hid_cdc_step();
        td_usb_hid_poll();
    }
    if (s_ok) { tud_disconnect(); vTaskDelay(pdMS_TO_TICKS(30)); tusb_deinit(0); }
    xTaskNotifyGive(s_caller);
    s_task = NULL;
    vTaskDelete(NULL);
}
esp_err_t td_usb_start_with(const td_usb_media_t *boot_lun0)
{
    if (s_task) { return ESP_ERR_INVALID_STATE; }
    if (boot_lun0 && !td_usb_media_valid(boot_lun0)) { return ESP_ERR_INVALID_ARG; }
    s_commands = xQueueCreate(8, sizeof(line_t));
    s_replies = xQueueCreate(12, sizeof(line_t));
    if (!s_commands || !s_replies) { return ESP_ERR_NO_MEM; }
    memset(&s_status, 0, sizeof(s_status));
    memset(s_lun, 0, sizeof(s_lun));
    memset(s_stage, 0, sizeof(s_stage));
    memset(s_staged, 0, sizeof(s_staged));
    if (boot_lun0) {
        to_lun(&s_lun[0], boot_lun0);
    } else {
        set_lun0_builtin();
    }
    place_standing(1);
    memset(&s_scsi, 0, sizeof(s_scsi));
    s_rejected_base = 0;
    memset(&s_media_cache, 0, sizeof(s_media_cache));
    apply_luns();
    s_spare = s_pool[2];
    s_worker_held = NULL;
    s_worker_read = false;
    td_bot_init(&s_bot, &s_scsi, &s_bot_ops, NULL, s_pool[0], s_pool[1]);
    td_bot_set_trace(&s_bot, s_trace);
    s_queued_valid = s_worker_busy = false;
    s_status.media_present = true;
    mirror_luns();
    s_stop = s_ok = s_reinsert = false;
    usb_phy_config_t phy = {.controller = USB_PHY_CTRL_OTG, .target = USB_PHY_TARGET_INT,
                           .otg_mode = USB_OTG_MODE_DEVICE, .otg_speed = USB_PHY_SPEED_FULL};
    esp_err_t err = usb_new_phy(&phy, &s_phy);
    if (err != ESP_OK) { return err; }
    s_caller = xTaskGetCurrentTaskHandle();
    ulTaskNotifyTake(pdTRUE, 0);
    if (xTaskCreatePinnedToCore(usb_task, "td_usb", 6144, NULL, 6, &s_task, 0) != pdPASS) { return ESP_ERR_NO_MEM; }
    if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2500)) || !s_ok) { return ESP_FAIL; }
    return ESP_OK;
}
esp_err_t td_usb_start(void) { return td_usb_start_with(NULL); }
void td_usb_stop(void)
{
    if (!s_task) { return; }
    s_caller = xTaskGetCurrentTaskHandle();
    ulTaskNotifyTake(pdTRUE, 0);
    s_stop = true;
    if (!ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2500))) { return; }
    if (s_phy) { usb_del_phy(s_phy); s_phy = NULL; }
    usb_phy_config_t serial = {.controller = USB_PHY_CTRL_SERIAL_JTAG, .target = USB_PHY_TARGET_INT};
    usb_new_phy(&serial, &s_serial_phy);
}
bool td_usb_command(char *out, size_t n, uint32_t wait_ms, uint32_t *session)
{
    line_t line;
    if (!s_commands || !out || !n || !session ||
        xQueueReceive(s_commands, &line, pdMS_TO_TICKS(wait_ms)) != pdTRUE) { return false; }
    portENTER_CRITICAL(&s_mux);
    bool current = line.session == s_cdc_session && !s_status.publishing;
    portEXIT_CRITICAL(&s_mux);
    if (!current) { return false; }
    strlcpy(out, line.text, n);
    *session = line.session;
    return true;
}
esp_err_t td_usb_reply_session(const char *line, uint32_t wait_ms, uint32_t session)
{
    if (!line || strlen(line) >= sizeof(((line_t *)0)->text)) { return ESP_ERR_INVALID_ARG; }
    line_t reply;
    portENTER_CRITICAL(&s_mux);
    bool current = !s_status.publishing && s_status.mounted && (!session || session == s_cdc_session);
    reply.session = s_cdc_session;
    portEXIT_CRITICAL(&s_mux);
    if (!current) { return ESP_ERR_INVALID_STATE; }
    strlcpy(reply.text, line, sizeof(reply.text));
    return xQueueSend(s_replies, &reply, pdMS_TO_TICKS(wait_ms)) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}
esp_err_t td_usb_reply(const char *line, uint32_t wait_ms)
{
    return td_usb_reply_session(line, wait_ms, 0);
}
esp_err_t td_usb_reinsert(void)
{
    portENTER_CRITICAL(&s_mux);
    if (!s_status.ejected || s_status.publishing) {
        portEXIT_CRITICAL(&s_mux);
        return ESP_ERR_INVALID_STATE;
    }
    s_status.publishing = true;
    if (!++s_cdc_session) { ++s_cdc_session; }
    s_reinsert = true;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}
esp_err_t td_usb_detach(void)
{
    portENTER_CRITICAL(&s_mux);
    /* A host that is known to hold the media (configured, not ejected) never gets it pulled away: it may
     * have cached or unwritten data. Only after eject, or with no host configured, may the media change. */
    bool host_holds_media = s_status.mounted && !s_status.ejected;
    if (host_holds_media || s_status.publishing || !s_task) {
        portEXIT_CRITICAL(&s_mux);
        return ESP_ERR_INVALID_STATE;
    }
    s_status.publishing = true;
    if (!++s_cdc_session) { ++s_cdc_session; }
    s_detach_requested = true;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}
/* Shape checks only: content checks (FAT12 structure, image hashes, extents) belong to whoever built it. */
bool td_usb_media_valid(const td_usb_media_t *m)
{
    if (m->block_count == 0 || !m->id[0] || strnlen(m->id, TD_USB_ID_MAX) >= TD_USB_ID_MAX) { return false; }
    if (m->reader) {  /* the whole card: a stream disk of 512-byte sectors, read-write or read-only, nothing else */
        return m->stream && !m->cdrom && m->block_size == 512 && !m->answer && !m->flash && !m->builtin && !m->ram;
    }
    if (m->cdrom) {
        td_disc_t disc;  /* an optical image must fit the medium asked for, or a CD-ROM or DVD-ROM */
        return m->block_size == TD_DISC_BLOCK && !m->writable && m->stream && !m->ram && m->disc <= TD_DISC_WANT_DVD &&
               td_disc_make((uint64_t)m->block_count * TD_DISC_BLOCK, (td_disc_want_t)m->disc, &disc) == TD_DISC_OK;
    }
    if (m->block_size != 512) { return false; }
    if (m->answer) { return !m->stream && !m->ram && !m->flash && !m->builtin && !m->writable; }
    if (m->flash) { return !m->stream && !m->ram && !m->builtin && !m->writable; }
    if (m->builtin) { return !m->stream && !m->ram && !m->writable; }
    if (m->stream) { return !m->ram; }
    return m->ram && !m->writable;  /* owned RAM images are always read-only */
}
esp_err_t td_usb_stage(uint8_t lun, const td_usb_media_t *m)
{
    if (lun >= TD_USB_LUN_COUNT || (!m && lun == 0) || (m && !td_usb_media_valid(m))) { return ESP_ERR_INVALID_ARG; }
    portENTER_CRITICAL(&s_mux);
    if (!s_status.detached || s_attach_requested || !s_task) {
        portEXIT_CRITICAL(&s_mux);
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t *replaced = s_staged[lun] && !s_stage[lun].builtin && !s_stage[lun].stream ? s_stage[lun].ram : NULL;
    memset(&s_stage[lun], 0, sizeof(s_stage[lun]));
    s_staged[lun] = m != NULL;
    if (m) { to_lun(&s_stage[lun], m); }
    portEXIT_CRITICAL(&s_mux);
    free(replaced);  /* restaging a LUN releases the image staged before it */
    return ESP_OK;
}
esp_err_t td_usb_set_tools(const td_usb_media_t *m)
{
    if (m && (!m->flash || !td_usb_media_valid(m))) { return ESP_ERR_INVALID_ARG; }
    portENTER_CRITICAL(&s_mux);
    s_tools_on = m != NULL;
    memset(&s_tools, 0, sizeof(s_tools));
    if (m) {
        s_tools = (lun_t){.active = true, .flash = m->flash, .block_count = m->block_count, .block_size = 512};
        strlcpy(s_tools.id, m->id, sizeof(s_tools.id));
    }
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}
esp_err_t td_usb_set_answer(const td_usb_media_t *m)
{
    if (m && (!m->answer || !td_usb_media_valid(m))) { return ESP_ERR_INVALID_ARG; }
    portENTER_CRITICAL(&s_mux);
    s_answer_on = m != NULL;
    memset(&s_answer, 0, sizeof(s_answer));
    if (m) {
        s_answer = (lun_t){.active = true, .answer = true, .block_count = m->block_count, .block_size = 512};
        strlcpy(s_answer.id, m->id, sizeof(s_answer.id));
    }
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}
esp_err_t td_usb_attach(void)
{
    portENTER_CRITICAL(&s_mux);
    if (!s_status.detached || s_attach_requested || !s_task || !s_staged[0]) {
        portEXIT_CRITICAL(&s_mux);
        return ESP_ERR_INVALID_STATE;
    }
    s_attach_requested = true;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}
/* Hand a request for LUN 0's medium to the USB task and wait for its result (at most 0.5 s). */
static esp_err_t lun0_request(lun0_op_t op, const td_usb_media_t *disc)
{
    portENTER_CRITICAL(&s_mux);
    if (!s_task || s_tray_requested || s_status.publishing) {
        portEXIT_CRITICAL(&s_mux);
        return ESP_ERR_INVALID_STATE;
    }
    s_tray_op = op;
    if (disc) { s_tray_disc = *disc; }
    s_tray_requested = true;
    uint32_t seq = ++s_tray_seq;
    portEXIT_CRITICAL(&s_mux);
    for (int waited = 0; waited < 100; waited++) {
        portENTER_CRITICAL(&s_mux);
        bool done = s_tray_done == seq;
        esp_err_t r = s_tray_result;
        portEXIT_CRITICAL(&s_mux);
        if (done) { return r; }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return ESP_ERR_TIMEOUT;
}
esp_err_t td_usb_tray(td_usb_tray_op_t op, const td_usb_media_t *disc)
{
    if (op > TD_TRAY_CLOSE || (op == TD_TRAY_PUT && (!disc || !disc->cdrom || !td_usb_media_valid(disc)))) {
        return ESP_ERR_INVALID_ARG;
    }
    return lun0_request((lun0_op_t)op, disc);
}
bool td_usb_can_change(const td_usb_media_t *m)
{
    portENTER_CRITICAL(&s_mux);
    const td_usb_lun_status_t *l = &s_status.lun[0];
    bool same = l->active && l->stream && m->stream && l->cdrom == m->cdrom &&
                !strcmp(product_of(l->cdrom, l->reader, l->tools, l->answer, l->stream),
                        product_of(m->cdrom, m->reader, m->flash != NULL, m->answer, m->stream));
    portEXIT_CRITICAL(&s_mux);
    return same;
}
esp_err_t td_usb_change(const td_usb_media_t *m)
{
    if (!m || !td_usb_media_valid(m)) { return ESP_ERR_INVALID_ARG; }
    return lun0_request(OP_CHANGE, m);
}
void td_usb_scsi_counts(uint32_t out[256])
{
    /* Written by the USB task without the lock; each aligned word is read whole, which is enough here. */
    portENTER_CRITICAL(&s_mux);
    memcpy(out, s_scsi.opcodes, sizeof(s_scsi.opcodes));
    portEXIT_CRITICAL(&s_mux);
}
void td_usb_set_io_task(TaskHandle_t task) { s_io_task = task; }
bool td_usb_io_pending(void)
{
    portENTER_CRITICAL(&s_mux);
    bool pending = s_io_pending;
    portEXIT_CRITICAL(&s_mux);
    return pending;
}
bool td_usb_io_wait(td_usb_io_t *req, uint32_t wait_ms)
{
    portENTER_CRITICAL(&s_mux);
    bool got = s_io_pending;
    if (got) { *req = s_io; s_io_pending = false; }
    portEXIT_CRITICAL(&s_mux);
    if (got) { return true; }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    portENTER_CRITICAL(&s_mux);
    got = s_io_pending;
    if (got) { *req = s_io; s_io_pending = false; }
    portEXIT_CRITICAL(&s_mux);
    return got;
}
bool td_usb_io_current(const td_usb_io_t *req)
{
    portENTER_CRITICAL(&s_mux);
    bool current = req->seq && req->seq == s_io_current;
    portEXIT_CRITICAL(&s_mux);
    return current;
}
void td_usb_io_done(const td_usb_io_t *req, bool ok)
{
    portENTER_CRITICAL(&s_mux);
    if (req->seq == s_io_current) { s_io_current = 0; }
    portEXIT_CRITICAL(&s_mux);
    /* Finish in the USB task: it owns the transport and decides whether the data is still wanted. */
    usbd_defer_func(io_complete, (void *)(uintptr_t)((req->seq << 1) | (ok ? 1U : 0U)), false);
}
