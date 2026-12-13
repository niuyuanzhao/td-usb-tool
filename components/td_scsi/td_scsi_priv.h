/* Shared between the SCSI core (td_scsi.c: dispatch, common and SBC disk commands) and the MMC drive
 * commands (td_scsi_mmc.c). */
#pragma once

#include "td_scsi.h"
#include <string.h>

#define SK_NOT_READY       0x02U
#define SK_MEDIUM_ERROR    0x03U
#define SK_ILLEGAL_REQUEST 0x05U
#define SK_UNIT_ATTENTION  0x06U
#define SK_DATA_PROTECT    0x07U

/* One command being executed. cdb is zero-padded to 16 bytes. */
typedef struct {
    td_scsi_t *t;
    uint8_t n;
    td_lun_state_t *l;
    const uint8_t *cdb;
    uint8_t *buf;
    uint32_t bufsize;
    td_plan_t *plan;
} td_cmd_t;

#define CMD_MEDIUM 0x01U  /* needs a ready medium */
#define CMD_NO_UA  0x02U  /* runs without reporting (or clearing) a pending UNIT ATTENTION */

typedef int (*td_handler_t)(td_cmd_t *c);
typedef struct {
    uint8_t opcode;
    uint8_t flags;
    td_handler_t fn;
} td_cmd_entry_t;

extern const td_cmd_entry_t td_scsi_mmc_table[];
extern const size_t td_scsi_mmc_table_len;

static inline uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t be24(const uint8_t *p) { return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2]; }
static inline uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void put24(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 16); put16(p + 1, v); }
static inline void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v); }

int td_scsi_fail(td_cmd_t *c, uint8_t key, uint8_t asc, uint8_t ascq);
/* buf holds `len` response bytes: transfer min(len, alloc). */
int td_scsi_reply(td_cmd_t *c, uint32_t len, uint32_t alloc);
/* A medium read stream of count blocks of unit bytes from lba (range checked by the caller). */
int td_scsi_read_plan(td_cmd_t *c, uint32_t lba, uint32_t count, uint16_t unit);
/* A parameter list the host sends (MODE SELECT, SET STREAMING). */
int td_scsi_param_out(td_cmd_t *c, uint32_t len);

/* Handlers both device types share, implemented in td_scsi.c. */
int td_scsi_test_unit_ready(td_cmd_t *c);
int td_scsi_request_sense(td_cmd_t *c);
int td_scsi_inquiry(td_cmd_t *c);
int td_scsi_mode_sense(td_cmd_t *c);
int td_scsi_mode_select(td_cmd_t *c);
int td_scsi_start_stop(td_cmd_t *c);
int td_scsi_prevent_allow(td_cmd_t *c);
int td_scsi_read_format_capacities(td_cmd_t *c);
int td_scsi_read_capacity10(td_cmd_t *c);
int td_scsi_read(td_cmd_t *c);
int td_scsi_write_protected(td_cmd_t *c);
int td_scsi_verify(td_cmd_t *c);
int td_scsi_sync_cache(td_cmd_t *c);
int td_scsi_report_luns(td_cmd_t *c);
int td_scsi_send_diagnostic(td_cmd_t *c);

/* Mode pages of the MMC drive (td_scsi_mmc.c): returns the page length written to out (0: unsupported). */
size_t td_scsi_mmc_mode_page(const td_lun_state_t *l, uint8_t page, bool changeable, uint8_t *out);
/* The sense of an optical LUN that is not ready (tray open / empty), or false if a disc is ready. */
bool td_scsi_mmc_not_ready(const td_lun_state_t *l, uint8_t *asc, uint8_t *ascq);
