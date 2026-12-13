/* Pure-C parser and reply formatter for the `bt` BLE HID central receiver command family
 * (Bluetooth HOGP 1.0 / HIDS 1.0 / USB HID 1.11). Host-tested under ASan/UBSan.
 *
 * Security & privacy:
 *   - Every reply line stays <= BT_CMD_LINE_MAX (158 bytes, strictly under 159 bytes).
 *   - Peer and scan device names are sanitized with td_ble_peer_clean_name(), placed LAST on the
 *     line, and truncated to fit.
 *   - The HID pairing passkey (td_ble_hid_status_t.hid_passkey_*) is screen-only and NEVER read
 *     or formatted by any function here.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "td_ble_hid.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BT_CMD_LINE_MAX 158U  /* max reply text bytes (excluding NUL); strictly under 159 */

typedef enum {
    BT_CMD_STATUS = 0,  /* bt */
    BT_CMD_SCAN,        /* bt scan */
    BT_CMD_FOUND,       /* bt found */
    BT_CMD_PAIR,        /* bt pair <addr> [pub|rnd] */
    BT_CMD_CONNECT,     /* bt connect <addr> */
    BT_CMD_DISCONNECT,  /* bt disconnect <addr>|all */
    BT_CMD_FORGET,      /* bt forget <addr> */
    BT_CMD_PEERS,       /* bt peers */
    BT_CMD_RECEIVER,    /* bt receiver on|off|dry */
} bt_cmd_kind_t;

typedef struct {
    bt_cmd_kind_t kind;
    td_ble_addr_t addr;            /* PAIR: type=PUBLIC|RANDOM|INVALID; CONNECT/DISCONNECT/FORGET: INVALID */
    bool all;                      /* DISCONNECT: true for "all" */
    td_ble_hid_rx_mode_t rx_mode;  /* RECEIVER: TD_BLE_HID_RX_{ON,OFF,DRY} */
} bt_cmd_t;

typedef enum {
    BT_PARSE_OK = 0,
    BT_PARSE_UNKNOWN,  /* unknown subcommand */
    BT_PARSE_USAGE,    /* known subcommand with missing, extra, or invalid arguments */
} bt_parse_err_t;

/* Callback receiving each formatted reply line (at most BT_CMD_LINE_MAX bytes). */
typedef void (*bt_cmd_emit_fn)(void *ctx, const char *line);

/* Side-effect table injected by firmware (real td_ble_hid_* functions) or host tests (fakes). */
typedef struct {
    void (*status)(td_ble_hid_status_t *out);
    void (*peers)(td_ble_peer_table_t *out, bool online[TD_BLE_HID_PEERS_MAX]);
    void (*scan_results)(td_ble_scan_list_t *out);
    esp_err_t (*scan_start)(void);
    esp_err_t (*pair)(const td_ble_addr_t *addr);
    esp_err_t (*pair_cancel)(void);
    esp_err_t (*forget)(const td_ble_addr_t *addr);
    esp_err_t (*set_receiver)(td_ble_hid_rx_mode_t mode);
    esp_err_t (*connect)(const td_ble_addr_t *addr);  /* a known, bonded HID peer (td_ble_hid_connect) */
    /* Terminates connected HID peers (NULL addr = all); NULL when unavailable (td_ble_hid_disconnect). */
    esp_err_t (*disconnect)(const td_ble_addr_t *addr);
} bt_cmd_ops_t;

/* ---- Pure argument parsers ---- */

/* General usage text for `bt` (without the leading "error expected "). */
const char *bt_cmd_usage(void);

/* Parses everything after "bt" ("" for bare `bt`, or "<sub> [args]").
 * On error, *usage (when non-NULL) receives the expected usage string (without "error expected "). */
bt_parse_err_t bt_cmd_parse(const char *arg, bt_cmd_t *out, const char **usage);

/* Parses a pre-split subcommand and its trailing argument string (for main.c run_sub). */
bt_parse_err_t bt_cmd_parse_sub(const char *sub, const char *arg, bt_cmd_t *out, const char **usage);

/* ---- Pure reply formatters (each output <= BT_CMD_LINE_MAX bytes) ---- */

void bt_cmd_format_status(const td_ble_hid_status_t *st, uint8_t peer_count, char *out, size_t n);
void bt_cmd_format_counters(const td_ble_hid_status_t *st, char *out, size_t n);
void bt_cmd_format_found_head(const td_ble_hid_status_t *st, const td_ble_scan_list_t *scan, char *out, size_t n);
void bt_cmd_format_dev(const td_ble_scan_dev_t *dev, const td_ble_peer_table_t *peers, char *out, size_t n);
void bt_cmd_format_peers_head(const td_ble_peer_table_t *peers, char *out, size_t n);

/* Resolves a known peer's state string ("ready", "discovering", "securing", "connecting", or "offline")
 * from the runtime status snapshot; sets *slot_out to the matching connected slot or NULL. */
const char *bt_cmd_peer_state(const td_ble_hid_status_t *st, const td_ble_addr_t *addr,
                              const td_ble_hid_slot_status_t **slot_out);

void bt_cmd_format_peer(const td_ble_peer_t *peer, const td_ble_hid_status_t *st, char *out, size_t n);
void bt_cmd_format_reply(const char *prefix, esp_err_t err, const char *detail, char *out, size_t n);

/* ---- Command execution ---- */

/* Runs a parsed `bt` command against `ops`, emitting reply lines through `emit`. */
void bt_cmd_exec_with(const bt_cmd_ops_t *ops, const char *arg, bt_cmd_emit_fn emit, void *ctx);
void bt_cmd_exec_sub_with(const bt_cmd_ops_t *ops, const char *sub, const char *arg,
                          bt_cmd_emit_fn emit, void *ctx);

/* Firmware entry points bound to td_ble_hid_* (available when CONFIG_BT_NIMBLE_ENABLED). */
void bt_cmd_exec(const char *arg, bt_cmd_emit_fn emit, void *ctx);
void bt_cmd_exec_sub(const char *sub, const char *arg, bt_cmd_emit_fn emit, void *ctx);

#ifdef __cplusplus
}
#endif
