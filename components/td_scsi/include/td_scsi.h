/* SCSI target for the USB mass-storage interface: per-LUN state and the complete command set of the device each
 * LUN emulates — a disk (SBC: built-in, card or answer image, or the whole card as a card reader's disk, 512-byte
 * blocks) or a read-only DVD-ROM drive (MMC: a tray holding a CD-ROM or DVD-ROM, see td_disc.h). Pure C,
 * single-threaded: the USB task owns it; requests from other tasks reach it through td_usb.
 *
 * td_scsi_command never touches the medium. It answers small commands inline into the caller's buffer and
 * describes medium transfers as a plan that the transport (td_bot) carries out in chunks with td_scsi_fill. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "td_cdframe.h"
#include "td_disc.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef TD_SCSI_LUNS
#define TD_SCSI_LUNS 3  /* the image, the answer disk, the tools disk */
#endif

typedef enum { TD_LUN_OFF, TD_LUN_DISK, TD_LUN_OPTICAL } td_lun_type_t;

typedef struct {
    uint8_t key, asc, ascq;
    bool info_valid;
    uint32_t info;  /* e.g. the failing block of a medium error */
} td_sense_t;

/* Pending UNIT ATTENTION conditions, reported one per command (highest first) and then cleared. */
#define TD_UA_POWER_ON       0x01U  /* 29h/00h power on, reset, or bus device reset occurred */
#define TD_UA_MEDIUM_CHANGED 0x02U  /* 28h/00h not ready to ready change, medium may have changed */

/* GET EVENT STATUS NOTIFICATION media event codes. */
#define TD_MEDIA_EVENT_NONE     0U
#define TD_MEDIA_EVENT_EJECT    1U  /* the user asked for an eject (the drive's button) */
#define TD_MEDIA_EVENT_NEW      2U
#define TD_MEDIA_EVENT_REMOVAL  3U

typedef struct {
    td_lun_type_t type;
    /* disk */
    uint32_t blocks;         /* 512-byte blocks */
    bool writable;
    bool present;            /* false after the host ejected it (START STOP UNIT LoEj) */
    /* optical */
    bool tray_open;
    td_disc_t disc;          /* kind NONE: the tray is empty */
    bool locked;             /* PREVENT ALLOW MEDIUM REMOVAL, prevent set */
    uint8_t media_event;     /* pending GESN media event */
    uint8_t power;           /* 1 active, 2 idle, 3 standby */
    uint8_t power_event;     /* pending GESN power event: 1 power change succeeded */
    uint16_t read_kbps;      /* SET CD SPEED / reported read speed */
    /* both */
    td_sense_t sense;        /* the last CHECK CONDITION, returned by REQUEST SENSE */
    uint8_t ua;              /* TD_UA_* */
    uint32_t last_lba;       /* last block accessed (MECHANISM STATUS, READ SUB-CHANNEL) */
    char product[17];        /* INQUIRY product identification, space padded to 16 */
} td_lun_state_t;

typedef struct {
    uint8_t lun_count;       /* LUNs presented: the highest configured one + 1 */
    td_lun_state_t lun[TD_SCSI_LUNS];
    td_lun_state_t absent;   /* stands in for a LUN number beyond lun_count */
    char serial[17];         /* ASCII unit serial base (up to 16 chars, NUL-terminated) */
    uint32_t rejected_writes; /* WRITE refused with DATA PROTECT */
    uint32_t opcodes[256];    /* commands seen, by operation code: what the host actually asks a device */
} td_scsi_t;

typedef enum { TD_DIR_NONE, TD_DIR_IN, TD_DIR_OUT } td_dir_t;

/* What a command moves in its data phase. */
typedef struct {
    td_dir_t dir;
    uint32_t length;      /* bytes the device intends to move */
    bool stream;          /* medium data: IN reads blocks / CD sectors, OUT writes disk blocks */
    bool cd;              /* IN stream of synthesized CD sectors laid out by `layout` */
    uint32_t lba, count;  /* stream: first block and number of blocks */
    uint16_t unit;        /* stream: bytes per block in the transfer (512, 2048 or layout.bytes) */
    td_cd_layout_t layout;
    /* IN, not stream: `length` bytes are already in the command buffer.
     * OUT, not stream: a parameter list of `length` bytes; pass it to td_scsi_data_out. */
} td_plan_t;

#define TD_SCSI_GOOD  0
#define TD_SCSI_CHECK 2  /* CHECK CONDITION: sense set, plan.dir == TD_DIR_NONE */

/* Every LUN off; default unit serial set to "TDLOCAL00000". */
void td_scsi_init(td_scsi_t *t);
/* Set the unit serial base string (up to 16 ASCII chars) used by EVPD pages 0x80 and 0x83. */
void td_scsi_set_serial(td_scsi_t *t, const char *serial);
/* Configure a LUN (while no host can see it, i.e. behind a USB reconnect). */
void td_scsi_set_disk(td_scsi_t *t, uint8_t lun, uint32_t blocks, bool writable, const char *product);
/* Optical, tray closed, holding disc (NULL: empty) as at power-on: no media change is reported for it. */
void td_scsi_set_drive(td_scsi_t *t, uint8_t lun, const char *product, const td_disc_t *disc);
void td_scsi_set_off(td_scsi_t *t, uint8_t lun);
/* A USB bus reset or new configuration: optical LUNs report a power-on reset once. */
void td_scsi_bus_reset(td_scsi_t *t);

/* Tray, from the drive's side (the dongle). open: the tray slides out; a disc in it is removed from the
 * host's view (media removal event). close: the tray goes in; a disc in it becomes ready (UNIT ATTENTION
 * medium changed, new media event). put: place a disc in the open tray (NULL takes it out). eject_request:
 * the drive's eject button while the host keeps the disc: only an eject request event for the host. */
bool td_scsi_tray(td_scsi_t *t, uint8_t lun, bool open);
bool td_scsi_put_disc(td_scsi_t *t, uint8_t lun, const td_disc_t *disc);
void td_scsi_eject_request(td_scsi_t *t, uint8_t lun);

/* A new medium in a disk's slot, from the device's side, as a card reader takes another card: the LUN stays the same
 * device (type and INQUIRY product, which a host reads once at enumeration); capacity and write protection are the new
 * medium's; it is present, and the host's next command (but INQUIRY, REQUEST SENSE, REPORT LUNS) gets UNIT ATTENTION,
 * NOT READY TO READY CHANGE, MEDIUM MAY HAVE CHANGED (06/28/00), after which a host reads the capacity again (SBC-3
 * §4.6, SAM-5 §5.14). Whether the host has let go of the old medium (ejected it) is the caller's rule. False: not a
 * disk. */
bool td_scsi_change_disk(td_scsi_t *t, uint8_t lun, uint32_t blocks, bool writable);

/* One command block. buf receives an inline IN response (bufsize >= 4096 is enough for every command).
 * Returns TD_SCSI_GOOD or TD_SCSI_CHECK. */
int td_scsi_command(td_scsi_t *t, uint8_t lun, const uint8_t *cdb, uint8_t cdb_len,
                    uint8_t *buf, uint32_t bufsize, td_plan_t *plan);
/* The parameter list of a non-stream OUT plan has arrived. */
int td_scsi_data_out(td_scsi_t *t, uint8_t lun, const uint8_t *cdb, const uint8_t *data, uint32_t len);
/* A stream could not be completed: MEDIUM ERROR at block lba (read or write). */
int td_scsi_medium_error(td_scsi_t *t, uint8_t lun, uint32_t lba, bool write);

/* Stream helpers for the producer (the media worker). The transfer of a plan is a byte stream of
 * count * unit bytes; td_scsi_stream_span says which blocks cover bytes [offset, offset + len). */
typedef struct { uint32_t first, last; } td_span_t;  /* blocks [first, last) relative to plan.lba */
td_span_t td_scsi_stream_span(const td_plan_t *p, uint64_t offset, uint32_t len);

/* Fill bytes [offset, offset + len) of a CD stream from the user data of the covered blocks.
 * user(k) returns the 2048 bytes of block plan.lba + k (k from td_scsi_stream_span), or NULL on error.
 * frame and sector are 2352- and layout.bytes-byte scratch buffers. Returns false if user() failed. */
typedef const uint8_t *(*td_user_fn)(void *ctx, uint32_t k);
bool td_scsi_fill_cd(const td_plan_t *p, uint64_t offset, uint8_t *out, uint32_t len,
                     td_user_fn user, void *ctx, uint8_t *frame, uint8_t *sector);

#ifdef __cplusplus
}
#endif
