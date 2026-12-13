/* USB Mass Storage Bulk-Only Transport, device side: CBW -> data -> CSW over one bulk IN and one bulk OUT
 * endpoint, with the thirteen host/device length cases, stall and reset recovery. Pure C, single-threaded (the
 * USB task); the USB stack and the medium are reached through td_bot_ops_t, so it is host-testable.
 *
 * Commands run through td_scsi. Small responses go out of buffer 0 in one transfer. Medium transfers stream
 * in TD_BOT_CHUNK pieces through two buffers: while one is on the bus, the producer (the Core-1 media worker)
 * fills or drains the other. At most one bus transfer and one producer request are outstanding. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "td_scsi.h"
#include "td_trace.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TD_BOT_CHUNK 4096U  /* a multiple of the 64-byte packet and of 512; below the DWC2 127-packet limit */

typedef struct {
    uint32_t seq;      /* identifies the request; completions of older requests are ignored */
    uint8_t lun;
    uint8_t source;    /* td_bot leaves it 0; the USB stack names the backend its media worker reads (td_usb) */
    bool write;        /* true: write buf to the medium (disk); false: fill buf from the medium */
    td_plan_t plan;    /* the command's stream: lba, count, unit, CD layout */
    uint64_t offset;   /* byte offset of buf within the stream (count * unit bytes) */
    uint8_t *buf;
    uint32_t len;
} td_bot_io_t;

typedef struct {
    /* Queue a transfer on bulk IN (in) or OUT. Completion: td_bot_xfer_done. */
    bool (*xfer)(void *ctx, bool in, uint8_t *buf, uint32_t len);
    void (*stall)(void *ctx, bool in);
    /* Start a medium request; complete it (now or later, from the USB task) with td_bot_io_done. */
    void (*io)(void *ctx, const td_bot_io_t *req);
    /* Milliseconds since start, for the flight recorder (optional). */
    uint32_t (*now_ms)(void *ctx);
} td_bot_ops_t;

typedef struct {
    td_scsi_t *scsi;
    const td_bot_ops_t *ops;
    void *ctx;
    uint8_t *buf[2];  /* TD_BOT_CHUNK bytes each, DMA capable */
    uint8_t cbw_buf[64] __attribute__((aligned(4)));  /* dedicated Bulk-OUT CBW buffer (1 full-speed packet) */
    uint8_t csw_buf[16] __attribute__((aligned(4)));  /* dedicated Bulk-IN CSW buffer (13 bytes, 4-byte aligned) */

    uint8_t state;
    uint32_t tag, host_len;
    bool host_in;
    uint8_t lun, cdb[16];
    td_plan_t plan;
    uint8_t status;              /* CSW status: 0 passed, 1 failed, 2 phase error */
    uint32_t total, moved, queued, done;  /* data phase: bytes to move, on the bus, handed out, finished */
    bool stall_after, failed, in_stalled, out_stalled, in_busy, out_busy, cbw_armed, io_busy, pumping;
    uint8_t *out_buf;            /* where the queued OUT transfer lands (cbw_buf or a data buffer) */
    uint8_t bstate[2];
    uint32_t blen[2];
    uint64_t boff[2];
    uint8_t next_bus, next_io;
    uint32_t seq, io_seq;
    uint32_t phase_errors, medium_errors, resets;  /* counters for status displays */
    td_trace_t *trace;           /* flight recorder, or NULL */
} td_bot_t;

void td_bot_init(td_bot_t *b, td_scsi_t *scsi, const td_bot_ops_t *ops, void *ctx, uint8_t *buf0, uint8_t *buf1);
/* Record every command and transport event into tr (NULL stops recording). */
void td_bot_set_trace(td_bot_t *b, td_trace_t *tr);
/* The endpoints are open (configuration set): wait for a CBW. */
void td_bot_open(td_bot_t *b);
/* USB bus reset or deconfiguration: drop everything in flight. */
void td_bot_bus_reset(td_bot_t *b);
/* Class requests. Returns false to stall the control request. */
bool td_bot_mass_storage_reset(td_bot_t *b);
uint8_t td_bot_max_lun(const td_bot_t *b);
/* The host cleared a halt on an endpoint (part of stall and reset recovery). */
void td_bot_clear_halt(td_bot_t *b, bool in);
void td_bot_xfer_done(td_bot_t *b, bool in, uint32_t len);
/* A bulk transfer ended with a transport error (e.g. XFER_RESULT_FAILED / STALLED): clear its busy flag, drop the
 * in-flight command, and enter BOT Reset Recovery (USB MSC BOT 1.0 §5.3.4). Each endpoint is stalled now if it is
 * idle, else as soon as its transfer completes; only a Mass Storage Reset ends the state. */
void td_bot_xfer_failed(td_bot_t *b, bool in);
void td_bot_io_done(td_bot_t *b, uint32_t seq, bool ok);

#ifdef __cplusplus
}
#endif
