/* Flight recorder for the mass-storage transport: the last TD_TRACE_LIVE commands and transport events, so a
 * failure on a machine nobody watches (a PC's firmware loading an installer) can be read afterwards.
 *
 * Pure C. One writer, the USB task (through td_bot); a second task may take snapshots. Every field has a single
 * writer and is at most 32 bits, so neither side locks: the USB task counts anomalies (anomaly_seq) and the
 * snapshot side remembers how many it has saved. The firmware keeps td_trace_t in RTC memory, which survives a
 * restart but not power loss; snapshots are what it writes to NVS. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef TD_TRACE_LIVE
#define TD_TRACE_LIVE 128U  /* records kept live (a ring); the host simulator keeps a whole run */
#endif
#define TD_TRACE_KEEP 64U   /* records in a snapshot: the latest ones */
#define TD_TRACE_MAGIC 0x54445452U

typedef enum {
    TD_TRACE_CMD = 1,    /* one command, CBW to CSW */
    TD_TRACE_MSR,        /* Bulk-Only Mass Storage Reset (the host's reset recovery); detail: state */
    TD_TRACE_CLEAR_IN,   /* the host cleared a halt on bulk IN */
    TD_TRACE_CLEAR_OUT,
    TD_TRACE_BUS_RESET,  /* USB bus reset or deconfiguration */
    TD_TRACE_BAD_CBW,    /* not a valid CBW: both endpoints halt until reset; detail: its length */
    TD_TRACE_START,      /* the dongle started (after a restart, the earlier records are the previous run's) */
} td_trace_kind_t;

/* Record flags. */
#define TD_TRACE_F_IN        0x01U  /* the CBW asked for data in (to the host) */
#define TD_TRACE_F_STALL_IN  0x02U  /* the device halted bulk IN during the command */
#define TD_TRACE_F_STALL_OUT 0x04U
#define TD_TRACE_F_MEDIUM    0x08U  /* a medium (card) read or write failed */
#define TD_TRACE_F_ABORTED   0x10U  /* a reset ended the command before its CSW */

/* Anomalies, the reasons a snapshot is due. */
#define TD_TRACE_R_PHASE   0x01U  /* a CSW reported phase error */
#define TD_TRACE_R_MEDIUM  0x02U
#define TD_TRACE_R_BAD_CBW 0x04U
#define TD_TRACE_R_MSR     0x08U  /* the host started reset recovery */
#define TD_TRACE_R_UA      0x10U  /* a command failed with UNIT ATTENTION medium changed (28h) */
#define TD_TRACE_R_HANDOFF 0x20U  /* a bus reset after commands ran: e.g. firmware handing the device to an OS */

typedef struct {
    uint32_t t_ms;      /* since the dongle started */
    uint32_t lba;       /* stream commands: first block */
    uint32_t host_len;  /* commands: dCBWDataTransferLength; events: detail */
    uint32_t di;        /* bytes the device meant to move */
    uint32_t moved;     /* bytes the data phase moved */
    uint16_t blocks;    /* stream commands: blocks (saturating) */
    uint16_t dur_ms;    /* CBW to CSW (saturating) */
    uint8_t kind, lun, opcode, flags;
    uint8_t status;     /* CSW: 0 passed, 1 failed, 2 phase error */
    uint8_t key, asc, ascq;  /* the sense a failed command left */
} td_trace_rec_t;

typedef struct {
    uint32_t cmds, failed, phase, stalls, medium, msr, clears, bus_resets, bad_cbw, max_ms;
} td_trace_counts_t;

typedef struct {
    uint32_t magic;
    uint32_t total;         /* records ever written; the next goes to rec[total % TD_TRACE_LIVE] */
    uint32_t open;          /* 1 + total index of the command awaiting its CSW, 0 if none */
    uint32_t last_ms;       /* time of the last record or record change */
    uint32_t anomaly_seq;   /* anomalies so far */
    uint32_t reasons;       /* TD_TRACE_R_* seen since the last clear */
    uint32_t since_reset;   /* commands since the last bus reset */
    td_trace_counts_t counts;
    td_trace_rec_t rec[TD_TRACE_LIVE];
} td_trace_t;

typedef struct {
    uint32_t version;       /* 1 */
    uint32_t saved_ms;
    uint32_t reasons;
    uint32_t total;
    td_trace_counts_t counts;
    char image[48];         /* what LUN 0 presented (filled in by the saver) */
    uint32_t count;         /* records in rec, oldest first */
    td_trace_rec_t rec[TD_TRACE_KEEP];
} td_trace_snap_t;

/* At start. A ring still valid from before a restart is kept and a START record marks the new run (detail:
 * reset reason); otherwise it is cleared. */
void td_trace_init(td_trace_t *tr, uint32_t now_ms, uint32_t detail);
void td_trace_clear(td_trace_t *tr);

/* USB task, through td_bot. */
void td_trace_begin(td_trace_t *tr, uint32_t now_ms, uint8_t lun, uint8_t opcode, uint32_t host_len, bool in,
                    uint32_t lba, uint32_t blocks, uint32_t di);
void td_trace_flag(td_trace_t *tr, uint8_t flags);  /* on the open command, if any */
void td_trace_end(td_trace_t *tr, uint32_t now_ms, uint8_t status, uint32_t moved, uint8_t key, uint8_t asc,
                  uint8_t ascq);
void td_trace_event(td_trace_t *tr, uint32_t now_ms, td_trace_kind_t kind, uint32_t detail);

/* Snapshot side. Due once an anomaly arrived that is not saved yet, the transport has been quiet for idle_ms
 * (so nothing is torn and the burst that went wrong is complete), and min_gap_ms passed since the last save. */
bool td_trace_due(const td_trace_t *tr, uint32_t saved_seq, uint32_t last_save_ms, bool saved_before,
                  uint32_t now_ms, uint32_t idle_ms, uint32_t min_gap_ms);
/* The latest records, oldest first, with the counters; returns anomaly_seq as it was copied. */
uint32_t td_trace_snapshot(const td_trace_t *tr, uint32_t now_ms, td_trace_snap_t *out);
/* The i-th of the latest n records, oldest first; NULL past the end. */
const td_trace_rec_t *td_trace_latest(const td_trace_t *tr, uint32_t n, uint32_t i);

/* One line describing a record, as `trace` prints it (and tools/trace_decode.py reads it). */
void td_trace_format(const td_trace_rec_t *r, char *out, unsigned size);

#ifdef __cplusplus
}
#endif
