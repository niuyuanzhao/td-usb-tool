/* Pure-C policy decisions for BLE HID central receiver and phone link security.
 * No NimBLE or ESP-IDF headers; host-tested under ASan/UBSan.
 *
 * References:
 *   - Bluetooth Core Specification Vol 3, Part C (GAP) & Part H (SMP LE Secure Connections)
 *   - Bluetooth HID over GATT Profile (HOGP) 1.0
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "td_ble_peers.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Runtime receiver mode. Persisted state in td_ble_peer_table_t is only receiver_on (ON vs OFF);
 * DRY and PAUSED are runtime-only states. */
typedef enum {
    TD_BLE_HID_RX_OFF = 0,
    TD_BLE_HID_RX_ON,
    TD_BLE_HID_RX_DRY,
    TD_BLE_HID_RX_PAUSED,
} td_ble_hid_rx_mode_t;

/* Security enforcement action returned for a phone or HID central link. */
typedef enum {
    TD_BLE_SEC_ACCEPT = 0,
    TD_BLE_SEC_TERMINATE,
    TD_BLE_SEC_DELETE_BOND_AND_TERMINATE,
} td_ble_sec_action_t;

/* Inputs describing a connection's security state at enforcement time. */
typedef struct {
    bool known_bond;        /* peer has a stored bond (and, for central, is in HID peer table) */
    bool pairing_requested; /* user explicitly requested pairing for this central link */
    bool sc;                /* LE Secure Connections bit from stored sec record (or current pairing) */
    bool authenticated;     /* MITM-authenticated link / key */
    bool encrypted;         /* link is encrypted */
    uint8_t key_size;       /* encryption key size in octets (16 = 128-bit) */
} td_ble_sec_check_t;

/* Requested central scan operation, in priority order. */
typedef enum {
    TD_BLE_SCAN_OP_NONE = 0,
    TD_BLE_SCAN_OP_USER,       /* explicit user discovery: active, 10 s, 50/30 ms */
    TD_BLE_SCAN_OP_RECONNECT,  /* background auto-reconnect: passive, 480/30 ms */
} td_ble_scan_op_t;

/* Scan duty-cycle parameters in standard milliseconds (caller converts to 0.625 ms HCI units). */
typedef struct {
    bool active;             /* true = active scan (SCAN_REQ), false = passive */
    bool filter_duplicates;  /* false for user scan so SCAN_RSP names are received */
    uint16_t interval_ms;
    uint16_t window_ms;
    int32_t duration_ms;     /* > 0 finite duration in ms, 0 = indefinite (BLE_HS_FOREVER) */
} td_ble_scan_cfg_t;

/* ---- Receiver mode state machine ---- */

/* Computes the next receiver mode for a requested transition:
 * - OFF is accepted from any mode.
 * - PAUSED is accepted from ON/DRY/PAUSED (an OFF receiver stays OFF).
 * - ON is accepted from any mode and is the ONLY transition that clears PAUSED (other than OFF).
 * - DRY is accepted from OFF, ON, or DRY, and REFUSED from PAUSED.
 * Returns true if the transition is permitted (writing *out when non-NULL); false leaves *out unchanged. */
bool td_ble_hid_policy_rx_transition(td_ble_hid_rx_mode_t cur, td_ble_hid_rx_mode_t req,
                                     td_ble_hid_rx_mode_t *out);

/* Short ASCII name for a receiver mode: "off", "on", "dry", "paused", or "?". */
const char *td_ble_hid_rx_mode_name(td_ble_hid_rx_mode_t mode);

/* ---- Link security decisions ---- */

/* Enforces the phone peripheral link policy on encryption/bonding completion:
 * Accepts ONLY when encrypted, key_size >= 16, sc == true, and authenticated == true.
 * Otherwise: if a bond exists (known_bond == true), DELETE_BOND_AND_TERMINATE; else TERMINATE. */
td_ble_sec_action_t td_ble_hid_policy_check_phone(const td_ble_sec_check_t *in);

/* Enforces the HID central link gate at early security events (PASSKEY_ACTION, REPEAT_PAIRING,
 * or unsolicited encryption):
 * - If pairing_requested or known_bond: ACCEPT (proceed with pairing/encryption).
 * - Otherwise (unknown peripheral trying to initiate security): TERMINATE immediately. */
td_ble_sec_action_t td_ble_hid_policy_central_gate(const td_ble_sec_check_t *in);

/* Enforces the HID central link policy after encryption completes (ENC_CHANGE with status 0):
 * - If !pairing_requested && !known_bond: TERMINATE (or DELETE_BOND_AND_TERMINATE if bonded unexpectedly).
 * - Requires encrypted == true, key_size >= 16, and sc == true (LE Secure Connections only; legacy off).
 *   Just Works (authenticated == false) is permitted here (e.g. BLE mice); keyboard reports from
 *   unauthenticated links are dropped later by td_hogp_mixer_input().
 * - Violations delete any stored bond when known_bond or pairing_requested, and terminate. */
td_ble_sec_action_t td_ble_hid_policy_check_central(const td_ble_sec_check_t *in);

/* ---- Auto-reconnect candidate selection ---- */

/* Selects the next known offline HID peer index in [0, peers->count) to auto-reconnect, starting
 * round-robin from start_idx (inclusive, wrapped modulo peers->count), or -1 if none should connect.
 * Returns -1 when:
 * - receiver mode is not ON and not DRY (i.e. OFF or PAUSED),
 * - free_slots == 0,
 * - peers is NULL or empty,
 * - every peer is online (online[i] == true) or lacks stored bond keys (has_bond[i] == false).
 * Note: phone bonds are never in peers (the HID peer table), so a phone bond is never selected. */
int td_ble_hid_policy_pick_reconnect(const td_ble_peer_table_t *peers,
                                     const bool *online,
                                     const bool *has_bond,
                                     td_ble_hid_rx_mode_t mode,
                                     size_t free_slots,
                                     size_t start_idx);

/* ---- Scan parameter selection ---- */

/* Selects the effective scan operation and fills *out (returns true if scanning should run,
 * false for NONE). Priority: user_connect_pending suppresses all scanning; else user_scan_active
 * selects USER; else need_auto_reconnect selects RECONNECT; else NONE. */
bool td_ble_hid_policy_scan_cfg(bool user_connect_pending,
                                bool user_scan_active,
                                bool need_auto_reconnect,
                                td_ble_scan_op_t *op_out,
                                td_ble_scan_cfg_t *cfg_out);

/* ---- Resolvable private address (RPA) matching: Core Spec Vol 3 Part H §2.2.2 (ah) ---- */

/* AES-128 ECB encryption of one block, big-endian byte order (FIPS-197 order, the spec's e(k, m)):
 * key, in and out are 16 bytes each. Returns 0 on success. The firmware supplies one on top of NimBLE's SM AES. */
typedef int (*td_ble_aes128_fn)(void *ctx, const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);

/* True when val (6 bytes, least significant first, as td_ble_addr_t.val) has the RPA address-type bits 01 in
 * its two most significant bits (Core Spec Vol 6 Part B §1.3.2.2). Static random and public addresses are not. */
bool td_ble_hid_rpa_is_candidate(const uint8_t val[6]);

/* True when the RPA val resolves with irk: prand = val[5..3] (most significant three octets), hash = val[2..0],
 * and hash == ah(irk, prand), the low 24 bits of e(irk, padding || prand) (Core Spec Vol 3 Part H §2.2.2).
 * False for a non-RPA, an all-zero IRK, or an AES failure. */
bool td_ble_hid_rpa_matches_irk(const uint8_t val[6], const uint8_t irk[16],
                                       td_ble_aes128_fn aes, void *ctx);

#ifdef __cplusplus
}
#endif
