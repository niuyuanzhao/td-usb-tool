#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "td_bot.h"

#define TD_USB_LUN_COUNT 3   /* the image, the answer disk, the tools disk */
#define TD_USB_ID_MAX 48

/* Which backend the Core-1 media worker reads for a request (td_usb_io_t.source). */
#define TD_USB_SOURCE_CARD 0    /* a streamed image: card sectors through its extent map */
#define TD_USB_SOURCE_ANSWER 1  /* the answer disk: synthesized on demand (td_answer) */

/* What one LUN presents. RAM is served inline by the USB task (small FAT12: built-in, legacy profile, the tools
 * disk in flash). STREAM is served asynchronously by the Core-1 media worker straight off the SD card (.img /
 * .iso), so no large image is ever copied into RAM; so is the answer disk, synthesized there (its copied files
 * are on the card). cdrom implies 2048-byte blocks and is never writable.
 *
 * reader: the whole TF card as the disk of a standard USB card reader (reader mode). It is a stream disk like a
 * card .img, served the same way (source TD_USB_SOURCE_CARD, the worker's map from td_extents_whole_card), so its
 * WRITEs reach the worker exactly as a writable image's do. A microSD slot has no write-protect switch, so the disk is
 * writable unless it was staged read-only (writable false): then MODE SENSE sets WP and WRITE gets DATA PROTECT,
 * WRITE PROTECTED (07/27/00), as every read-only disk here. INQUIRY: removable (RMB 1), direct access (PDT 0), vendor
 * "TDLOCAL ", product "TF card reader". block_count is the card's 512-byte sectors (at most UINT32_MAX: 2 TiB - 512
 * bytes, every SDSC/SDHC/SDXC card; SDUC cards over 2 TB do not fit). */
typedef struct {
    bool stream;          /* true: the Core-1 media worker fulfils READ/WRITE; false: inline RAM */
    bool answer;          /* the answer disk: read-only, 512-byte blocks, no RAM: the Core-1 worker serves it (source
                           * TD_USB_SOURCE_ANSWER); stream is false */
    bool reader;          /* the whole card as a card reader's disk (above): stream, !cdrom, 512-byte blocks */
    bool cdrom;           /* optical device (SCSI PDT 0x05, 2048-byte blocks) */
    bool writable;        /* disk only; must be false for cdrom */
    bool builtin;         /* RAM from flash via td_profile (stream=false; ram must be NULL) */
    uint8_t *ram;         /* owned image for stream=false && !builtin; td_usb frees it */
    const uint8_t *flash; /* or a read-only image in flash (stream=false, ram NULL, !builtin); never freed */
    uint32_t block_count; /* logical blocks of block_size bytes */
    uint16_t block_size;  /* 512, or 2048 for cdrom */
    uint8_t disc;         /* cdrom: the medium, td_disc_want_t (0 by size, 1 CD-ROM, 2 DVD-ROM) */
    char id[TD_USB_ID_MAX];
} td_usb_media_t;

/* One presented LUN as the host left it. ejected (a disk): the host sent START STOP UNIT with LoEj=1, Start=0 (SBC-3
 * START STOP UNIT; macOS and Linux's eject send it after PREVENT ALLOW MEDIUM REMOVAL with Prevent=0, Windows' class
 * driver for IOCTL_STORAGE_EJECT_MEDIA) and every medium command now gets NOT READY, MEDIUM NOT PRESENT (02/3A/00),
 * until LoEj=1 Start=1 loads it again or the LUNs are presented anew. A LUN that is not presented counts as ejected. */
typedef struct {
    bool active, ejected, stream, cdrom, writable;
    bool tray_open, locked;  /* cdrom: the drive's tray; the host prevents medium removal */
    bool tools;              /* the tools disk (a flash image) */
    bool answer;             /* the answer disk */
    bool reader;             /* the whole card as a card reader's disk (td_usb_media_t.reader) */
    uint8_t disc;            /* cdrom: td_disc_kind_t of the disc in the drive (0 none) */
    uint32_t block_count;
    uint16_t block_size;
    char id[TD_USB_ID_MAX];
} td_usb_lun_status_t;

typedef struct {
    bool mounted, suspended, cdc_connected, media_present, ejected, publishing, detached;
    uint32_t profile_size;          /* LUN 0 size in bytes (saturates at 4 GiB - 1) */
    char profile_id[TD_USB_ID_MAX]; /* LUN 0 id */
    uint8_t lun_count;              /* LUNs presented in this USB session, 1 to TD_USB_LUN_COUNT, always contiguous */
    uint32_t cdc_overflow, msc_reads, msc_writes, msc_rejected_writes, msc_io_errors;
    uint32_t sessions;
    uint8_t keyboard_leds;
    td_usb_lun_status_t lun[TD_USB_LUN_COUNT];
} td_usb_status_t;

/* One medium request the Core-1 media worker must fulfil: bytes [offset, offset + len) of the command's stream
 * (plan.count * plan.unit bytes from plan.lba). Block streams map to image bytes plan.lba * plan.unit + offset;
 * a CD stream (plan.cd) is synthesized from the covered 2048-byte blocks with td_scsi_fill_cd. buf is the
 * worker's own buffer: a read fills it, a write finds the host data already copied into it. */
typedef td_bot_io_t td_usb_io_t;

esp_err_t td_usb_start(void);
// Start presenting boot_lun0 (NULL = the built-in disk). ESP_ERR_INVALID_ARG if td_usb_media_valid refuses it.
esp_err_t td_usb_start_with(const td_usb_media_t *boot_lun0);
// The check start_with, stage and the tray apply: block size, id, and for an optical image a disc it fits; a reader
// medium is a stream disk of 512-byte blocks and nothing else (not cdrom, answer, flash, builtin or RAM).
bool td_usb_media_valid(const td_usb_media_t *m);
// Before start: record every mass-storage command and transport event into tr (td_trace.h, written by the USB
// task only), timed by now_ms (milliseconds since start).
void td_usb_set_trace(td_trace_t *tr, uint32_t (*now_ms)(void));
void td_usb_stop(void);
void td_usb_status(td_usb_status_t *out);
bool td_usb_command(char *out, size_t n, uint32_t wait_ms, uint32_t *session);
// Nonzero session binds a command reply to that CDC connection; stale replies are rejected.
esp_err_t td_usb_reply_session(const char *line, uint32_t wait_ms, uint32_t session);
esp_err_t td_usb_reply(const char *line, uint32_t wait_ms);
// Only after host eject: change back to present and force host re-enumeration.
esp_err_t td_usb_reinsert(void);
// A media change in three steps, the USB-facing halves carried out by the USB task on core 0 behind a
// disconnect. detach: refused while a host holds the media (configured and not ejected) — there is no
// override: a disk the host is known to use is never pulled. The device disconnects, frees every owned RAM
// image, and reports `detached` (publishing stays set): at most one owned image per LUN is ever in RAM.
esp_err_t td_usb_detach(void);
// stage: only while detached, before attach. Declares what LUN `lun` will present; NULL disables it (LUN 0
// cannot be disabled). On success td_usb owns media->ram; on any error the caller still owns it.
// The LUNs a host sees are always contiguous: LUN 0, then the LUNs staged after it (in LUN order), then the
// answer disk, then the tools disk; a disk that finds no free LUN is not presented.
esp_err_t td_usb_stage(uint8_t lun, const td_usb_media_t *media);
// The answer disk (media->answer): served by the worker with source TD_USB_SOURCE_ANSWER, presented by every attach,
// and start, in the layout above: right after LUN 0 when nothing was staged after it. NULL stops presenting it.
// Takes effect at the next attach or start, never on a live link.
esp_err_t td_usb_set_answer(const td_usb_media_t *media);
// The tools disk: a read-only flash image (media->flash), the same way, after the answer disk while that is
// presented and in its place while it is not. NULL stops presenting it.
esp_err_t td_usb_set_tools(const td_usb_media_t *media);
// attach: commit the staged LUNs, present them and reconnect. Only while detached, once LUN 0 is staged.
esp_err_t td_usb_attach(void);

// The optical drive's tray (LUN 0 presenting a disc): a disc change without USB re-enumeration, applied by the
// USB task; waits for the result (at most 0.5 s). OPEN is the drive's eject button: the tray opens unless a
// host holds the disc (configured, tray closed with a disc) — then only an eject request event goes to the
// host and the result is ESP_ERR_INVALID_STATE, as with a tray the computer has locked. PUT places `disc` (an
// optical stream image) in the open tray (ESP_ERR_INVALID_STATE if closed). CLOSE slides the tray in; a disc
// in it becomes ready for the host (medium changed). ESP_ERR_NOT_SUPPORTED: LUN 0 is not the optical drive.
typedef enum { TD_TRAY_OPEN, TD_TRAY_PUT, TD_TRAY_CLOSE } td_usb_tray_op_t;
esp_err_t td_usb_tray(td_usb_tray_op_t op, const td_usb_media_t *disc);

// A switch of LUN 0 comes in two kinds, as with real devices. A host reads each LUN's device type and INQUIRY product
// once, when it enumerates the device, and caches them; so does the number of LUNs. Media that LUN 0 can present as the
// same device (the same type and product: the optical drive takes another disc, the card image disk another streamed
// image) is a medium change on LUN 0 alone, the way a drive's tray or a card reader's slot changes it: USB stays
// connected and the host keeps every other LUN and what it mounted there. Anything else is another device, which a
// host learns of only by enumerating it again (detach, stage, attach: every LUN goes and comes back).
//
// can_change: whether m (only its kind is looked at: stream, cdrom, reader, flash, answer) is the same device as LUN 0
// now, both streamed off the card. A RAM disk (the built-in disk, a legacy RAM snapshot) changes only by re-enumeration.
bool td_usb_can_change(const td_usb_media_t *m);
// change: put m into LUN 0 without re-enumeration. Only after the host has let go of LUN 0 (an ejected disk, an open
// tray, an empty drive), or while no host is configured. The drive: the disc goes into the tray and the tray closes; a
// disk: the new medium goes into the slot. Either way the host's next command gets UNIT ATTENTION, MEDIUM MAY HAVE
// CHANGED (06/28/00), a host polling the empty LUN finds the new medium ready, reads its capacity and mounts it.
// Applied by the USB task; waits for the result (at most 0.5 s). ESP_ERR_NOT_SUPPORTED: not the same device (above).
// ESP_ERR_INVALID_STATE: a host holds LUN 0, or a switch is under way. On success LUN 0's id is m->id; a host's
// request for LUN 0 arriving after it may reach the media worker at once, so the worker switches its map before it
// serves its next request.
esp_err_t td_usb_change(const td_usb_media_t *m);
// SCSI commands the host sent since the LUNs were last presented, by operation code (diagnostics).
void td_usb_scsi_counts(uint32_t out[256]);

// Core-1 media worker handshake for STREAM LUNs and the answer disk. The worker registers itself, then loops on
// io_wait; for each request it may skip the work if !io_current (a reset made it stale), moves req.len bytes
// between its backend (req.source) and req.buf, and always reports through io_done. At most one request is with
// the worker; req.buf is the worker's own buffer and is never touched by the USB task while the worker holds it.
void td_usb_set_io_task(TaskHandle_t task);
bool td_usb_io_pending(void);
bool td_usb_io_wait(td_usb_io_t *req, uint32_t wait_ms);
bool td_usb_io_current(const td_usb_io_t *req);
void td_usb_io_done(const td_usb_io_t *req, bool ok);
