/* Where the flight recorder (td_trace) lives and how it survives: the live ring in RTC memory (kept across a
 * restart, lost when power goes), snapshots in NVS ("tdtrace": "first" = the first anomaly since the last clear,
 * "last" = the latest), written by the Core-1 storage worker once the transport has been quiet after an anomaly. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "td_trace.h"

/* At start, before USB: prepare the ring (a START record marks this run) and hand it to td_usb. */
void trace_store_init(void);
/* Storage worker, every wake: write a snapshot if one is due. image is what LUN 0 presents. */
void trace_store_poll(const char *image);
/* Timestamp (ms) of the latest USB transport record (or START), and whether a SCSI command is open. */
uint32_t trace_store_last_ms(void);
bool trace_store_cmd_open(void);

typedef void (*trace_emit_t)(const char *line);
/* `trace`: the saved snapshots, then the latest `live` records of the running ring. */
void trace_store_dump(unsigned live, trace_emit_t emit);
/* One line for `status`. */
void trace_store_summary(char *out, unsigned size);
/* Forget the saved snapshots and restart the ring. Only the "tdtrace" keys are removed; NVS is never erased. */
esp_err_t trace_store_clear(void);
