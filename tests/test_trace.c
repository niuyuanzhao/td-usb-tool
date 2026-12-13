/* The flight recorder's ring, anomaly bookkeeping, snapshot and line format (td_trace.c). Host only. */
#include "td_trace.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static td_trace_t tr;

static void cmd(uint32_t t, uint8_t op, uint8_t status, uint8_t key, uint8_t asc)
{
    td_trace_begin(&tr, t, 0, op, 512, true, 7, 1, 512);
    td_trace_end(&tr, t + 3, status, status ? 0 : 512, key, asc, 0);
}

int main(void)
{
    /* Power-on: garbage is cleared; a valid ring survives a restart and a START record marks the new run. */
    memset(&tr, 0xA5, sizeof(tr));
    td_trace_init(&tr, 0, 1);
    assert(tr.magic == TD_TRACE_MAGIC && tr.total == 1 && tr.rec[0].kind == TD_TRACE_START && tr.rec[0].host_len == 1);
    cmd(10, 0x28, 0, 0, 0);
    td_trace_begin(&tr, 20, 0, 0x28, 4096, true, 0, 8, 4096);  /* open when the dongle restarts */
    td_trace_init(&tr, 0, 12);
    assert(tr.total == 4 && tr.open == 0 && tr.rec[3].kind == TD_TRACE_START && tr.rec[3].host_len == 12);
    assert(tr.rec[1].opcode == 0x28 && tr.rec[1].dur_ms == 3 && tr.rec[1].moved == 512);
    puts("PASS trace start: garbage cleared, a valid ring kept across a restart with a START marker");

    /* The ring keeps the latest TD_TRACE_LIVE records; td_trace_latest lists them oldest first. */
    td_trace_clear(&tr);
    td_trace_init(&tr, 0, 0);
    for (uint32_t i = 0; i < TD_TRACE_LIVE + 40; i++) { cmd(100 + i, (uint8_t)i, 0, 0, 0); }
    assert(tr.total == TD_TRACE_LIVE + 41 && tr.counts.cmds == TD_TRACE_LIVE + 40);
    const td_trace_rec_t *oldest = td_trace_latest(&tr, TD_TRACE_LIVE, 0);
    const td_trace_rec_t *newest = td_trace_latest(&tr, TD_TRACE_LIVE, TD_TRACE_LIVE - 1);
    assert(oldest->t_ms == 100 + 41 - 1 && newest->t_ms == 100 + TD_TRACE_LIVE + 39);
    assert(!td_trace_latest(&tr, TD_TRACE_LIVE, TD_TRACE_LIVE) && td_trace_latest(&tr, 5000, 0) == oldest);
    puts("PASS trace ring: latest records kept, oldest first, bounds");

    /* Anomalies: phase error, medium error, UA 28h, reset recovery, bad CBW; a bus reset counts as one only after
     * commands ran (a handoff), not at enumeration. Ordinary failures (invalid opcode) are not anomalies. */
    td_trace_clear(&tr);
    td_trace_init(&tr, 0, 0);
    td_trace_event(&tr, 1, TD_TRACE_BUS_RESET, 0);
    assert(tr.anomaly_seq == 0 && tr.counts.bus_resets == 1);
    cmd(5, 0x12, 1, 0x05, 0x20);
    assert(tr.anomaly_seq == 0 && tr.counts.failed == 1);
    cmd(6, 0x28, 2, 0, 0);
    assert(tr.anomaly_seq == 1 && (tr.reasons & TD_TRACE_R_PHASE) && tr.counts.phase == 1);
    cmd(7, 0x00, 1, 0x06, 0x28);
    assert(tr.anomaly_seq == 2 && (tr.reasons & TD_TRACE_R_UA));
    cmd(8, 0x00, 1, 0x06, 0x29);  /* power-on UA: normal at every enumeration */
    assert(tr.anomaly_seq == 2);
    td_trace_begin(&tr, 9, 0, 0x28, 8192, true, 100, 16, 8192);
    td_trace_flag(&tr, TD_TRACE_F_MEDIUM);
    td_trace_flag(&tr, TD_TRACE_F_MEDIUM | TD_TRACE_F_STALL_IN);  /* counted once */
    assert(tr.anomaly_seq == 3 && tr.counts.medium == 1 && tr.counts.stalls == 1);
    td_trace_event(&tr, 2000, TD_TRACE_MSR, 0x103);  /* the open command ends, aborted */
    const td_trace_rec_t *aborted = td_trace_latest(&tr, 2, 0), *msr = td_trace_latest(&tr, 2, 1);
    assert(aborted->opcode == 0x28 && (aborted->flags & TD_TRACE_F_ABORTED) && aborted->dur_ms == 1991 && !tr.open);
    assert(msr->kind == TD_TRACE_MSR && msr->host_len == 0x103 && tr.counts.max_ms == 1991);
    assert(tr.anomaly_seq == 4 && (tr.reasons & TD_TRACE_R_MSR));
    td_trace_event(&tr, 2001, TD_TRACE_CLEAR_IN, 0);
    td_trace_event(&tr, 2002, TD_TRACE_CLEAR_OUT, 0);
    assert(tr.anomaly_seq == 4 && tr.counts.clears == 2);
    td_trace_event(&tr, 2003, TD_TRACE_BAD_CBW, 13);
    assert(tr.anomaly_seq == 5 && (tr.reasons & TD_TRACE_R_BAD_CBW));
    td_trace_event(&tr, 3000, TD_TRACE_BUS_RESET, 0);  /* after commands: the firmware hands the device on */
    assert(tr.anomaly_seq == 6 && (tr.reasons & TD_TRACE_R_HANDOFF));
    td_trace_event(&tr, 3001, TD_TRACE_BUS_RESET, 0);
    assert(tr.anomaly_seq == 6);
    puts("PASS trace anomalies: phase, medium, UA 28h, reset recovery, bad CBW, handoff; not ordinary failures");

    /* Due: an unsaved anomaly, a quiet transport, a minimum gap between saves; never mid-command. */
    assert(!td_trace_due(&tr, 6, 0, false, 9000, 1000, 10000));              /* all saved */
    assert(!td_trace_due(&tr, 5, 0, false, 3500, 1000, 10000));              /* not quiet yet */
    assert(td_trace_due(&tr, 5, 0, false, 4001, 1000, 10000));               /* first save */
    assert(!td_trace_due(&tr, 5, 1000, true, 4001, 1000, 10000));            /* too soon after the last */
    assert(td_trace_due(&tr, 5, 1000, true, 11000, 1000, 10000));
    td_trace_begin(&tr, 11000, 0, 0x28, 512, true, 0, 1, 512);
    assert(!td_trace_due(&tr, 5, 1000, true, 30000, 1000, 10000));           /* a command is open */
    td_trace_end(&tr, 11001, 0, 512, 0, 0, 0);
    puts("PASS trace due: unsaved anomaly, quiet, gap, never mid-command");

    /* Snapshot: the latest TD_TRACE_KEEP records oldest first, with counters and reasons. */
    static td_trace_snap_t snap;
    uint32_t seq = td_trace_snapshot(&tr, 50000, &snap);
    assert(seq == tr.anomaly_seq && snap.version == 1 && snap.saved_ms == 50000 && snap.reasons == tr.reasons);
    assert(snap.count == (tr.total < TD_TRACE_KEEP ? tr.total : TD_TRACE_KEEP) && snap.counts.cmds == tr.counts.cmds);
    assert(snap.rec[snap.count - 1].t_ms == 11000 && snap.rec[0].t_ms <= snap.rec[1].t_ms);
    puts("PASS trace snapshot: latest records oldest first with counters");

    /* One line per record, fields as tools/trace_decode.py reads them. */
    char line[160];
    td_trace_format(aborted, line, sizeof(line));
    assert(!strcmp(line, "t 9 cmd l0 28 lba=100 n=16 hi=8192 di=8192 mv=0 st=0 s=0/00/00 ms=1991 f=iS-MA"));
    td_trace_format(msr, line, sizeof(line));
    assert(!strcmp(line, "t 2000 msr d=259"));
    td_trace_rec_t big = {.t_ms = 4294967295U, .lba = 4294967295U, .host_len = 4294967295U, .di = 4294967295U,
                          .moved = 4294967295U, .blocks = 65535, .dur_ms = 65535, .kind = TD_TRACE_CMD, .lun = 1,
                          .opcode = 0xbe, .flags = 0x1f, .status = 2, .key = 0xf, .asc = 0xff, .ascq = 0xff};
    td_trace_format(&big, line, sizeof(line));
    assert(strlen(line) < 159);  /* fits one reply line */
    puts("PASS trace format: one parseable line per record, within a reply line");
    return 0;
}
