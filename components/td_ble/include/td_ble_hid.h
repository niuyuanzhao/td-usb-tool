/* Bluetooth LE HID central receiver (HOGP 1.0 / HIDS 1.0 / HID 1.11 over NimBLE).
 * Runs alongside the existing phone peripheral service in td_ble.c on the same NimBLE host task
 * (core 1). Public control functions are safe to call from the command task (core 1 main): they
 * enqueue work onto NimBLE's default event queue so all GAP/GATT calls execute on the host task.
 *
 * Security & privacy:
 *   - LE Secure Connections only (CONFIG_BT_NIMBLE_SM_LEGACY=n); legacy-only peers are refused.
 *   - Passkey display for HID keyboard pairing is exposed ONLY via hid_passkey_* status fields
 *     for the on-device screen, NEVER in command replies, status lines, or logs.
 *   - Unauthenticated central links (Just Works mice) are allowed to bond; keyboard reports from
 *     unauthenticated links are dropped by td_hogp_mixer_input().
 *   - Unknown peripherals cannot initiate pairing or encryption; only user-requested pair/connect
 *     or known bonded HID peers (auto-reconnect) are accepted.
 *   - Bond slot eviction never evicts a phone bond for a HID peer and never evicts a HID peer for
 *     a phone bond (delegated via td_ble_hid_store_status_cb).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "td_ble_hid_policy.h"
#include "td_ble_peers.h"
#include "td_hid.h"
#include "td_hogp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TD_BLE_HID_REASON_MAX 64U

/* Sink callback invoked from the NimBLE host task for each USB HID report produced by the
 * multi-slot HOGP mixer (when receiver mode is ON, and for release reports on disconnect /
 * mode transitions out of ON). MUST NOT BLOCK: the consumer queues the report. */
typedef void (*td_ble_hid_sink_fn)(const td_hid_report_t *report, void *ctx);

/* Per-slot runtime state for up to TD_HOGP_SLOTS concurrent BLE HID connections. */
typedef struct {
    bool connected;
    bool ready;          /* GATT discovery, Report Map parse, and CCCD subscribe succeeded */
    bool encrypted;
    bool authenticated;  /* MITM-authenticated link (required for keyboard reports) */
    bool boot_mode;      /* true if fallback to Boot protocol was used */
    uint8_t kind;        /* td_ble_peer_kind_t */
    td_ble_addr_t addr;  /* canonical identity address */
    char name[TD_BLE_PEER_NAME_MAX];
    uint32_t reports_rx;
} td_ble_hid_slot_status_t;

/* Snapshot of BLE HID central receiver state (safe to read from any task). */
typedef struct {
    bool started;
    bool persistent;               /* NVS peer table usable */
    bool receiver_on_saved;        /* persisted flag in NVS peer table */
    td_ble_hid_rx_mode_t rx_mode;  /* runtime mode: OFF, ON, DRY, PAUSED */
    bool scanning;                 /* explicit user scan active */
    bool auto_scanning;            /* background passive auto-reconnect scan active */
    bool pairing_active;           /* user pair/connect procedure in flight */
    td_ble_addr_t pairing_addr;
    /* On-device screen only: NEVER print hid_passkey in replies, status lines, or logs. */
    bool hid_passkey_active;
    uint32_t hid_passkey;
    char hid_passkey_peer[TD_BLE_PEER_NAME_MAX];
    uint8_t connected_count;
    uint8_t ready_count;
    td_ble_hid_slot_status_t slots[TD_HOGP_SLOTS];
    uint32_t reports_decoded;      /* total HOGP events decoded (ON + DRY) */
    uint32_t reports_forwarded;    /* reports delivered to sink (ON only) */
    uint32_t reports_dry;          /* reports decoded while in DRY (not sent to sink) */
    uint32_t kbd_blocked;          /* keyboard reports dropped due to !authenticated */
    uint32_t parse_failures;
    uint8_t last_leds;             /* last LED bitmask written to READY keyboards */
    char last_reason[TD_BLE_HID_REASON_MAX];  /* human-readable last pair/connect/error reason */
} td_ble_hid_status_t;

/* ---- Public API (called from command task / main / consumer) ---- */

/* Registers the non-blocking report sink (NULL to clear). Set before enabling receiver. */
void td_ble_hid_set_sink(td_ble_hid_sink_fn fn, void *ctx);

/* Copies the current receiver status snapshot into *out. */
void td_ble_hid_status(td_ble_hid_status_t *out);

/* Copies the persistent known HID peer table into *out (and optional online[i] flags). */
void td_ble_hid_peers(td_ble_peer_table_t *out, bool online[TD_BLE_HID_PEERS_MAX]);

/* Copies the most recent user scan result list into *out. */
void td_ble_hid_scan_results(td_ble_scan_list_t *out);

/* Starts an active user discovery scan (10 s, 50/30 ms, filter_duplicates=0), cancelling any
 * background auto-reconnect scan. Returns ESP_ERR_INVALID_STATE if BLE not started or pairing
 * is already in progress. */
esp_err_t td_ble_hid_scan_start(void);

/* Stops an active user scan (no-op if not scanning). */
esp_err_t td_ble_hid_scan_stop(void);

/* Explicitly connects and pairs/bonds with a BLE HID peripheral (by canonical address, or using
 * the address type from the scan cache if addr->type == TD_BLE_ADDR_INVALID). Refuses if HID peer
 * table is full for a new peer, or no HID connection slot is free, or BLE is not started. */
esp_err_t td_ble_hid_pair(const td_ble_addr_t *addr);

/* Cancels an in-progress user pair/connect attempt (no-op if none active). */
esp_err_t td_ble_hid_pair_cancel(void);

/* Manually reconnects a known, bonded HID peer (resolving type from the peer table when
 * addr->type == TD_BLE_ADDR_INVALID). Refuses with ESP_ERR_NOT_FOUND if addr is not in the HID
 * peer table, or ESP_ERR_INVALID_STATE if BLE is not started, the peer is already connected,
 * pairing is active, or no HID connection slot is free. Never initiates pairing to an unknown peer. */
esp_err_t td_ble_hid_connect(const td_ble_addr_t *addr);

/* Disconnects the matching connected HID peer (resolving type from connected slots when
 * addr->type == TD_BLE_ADDR_INVALID), or ALL connected HID peers when addr == NULL, releasing
 * held keys/buttons through the mixer/sink on disconnect. Returns ESP_ERR_NOT_FOUND if a specific
 * addr is not currently connected, ESP_OK for NULL even when zero peers are connected. */
esp_err_t td_ble_hid_disconnect(const td_ble_addr_t *addr);

/* Forgets a known HID peer: disconnects if online, stops adv/scan, removes its NimBLE bond and
 * resolving-list entry, deletes it from the persistent HID peer table, and restarts adv/scan.
 * Refuses (ESP_ERR_NOT_FOUND) if addr is not in the HID peer table (never deletes a phone bond). */
esp_err_t td_ble_hid_forget(const td_ble_addr_t *addr);

/* Changes runtime receiver mode (OFF, ON, DRY, PAUSED) per td_ble_hid_policy_rx_transition():
 * - Persists receiver_on in NVS on ON <-> OFF transitions (not on DRY or PAUSED).
 * - PAUSED is cleared only by explicit ON or OFF; DRY is refused while PAUSED (ESP_ERR_INVALID_STATE).
 * - Leaving ON releases any held mixer keys/buttons through the sink before silencing output. */
esp_err_t td_ble_hid_set_receiver(td_ble_hid_rx_mode_t mode);

/* Convenience helper for the consumer when an emergency stop occurs: transitions ON/DRY -> PAUSED,
 * releasing held keys/buttons locally (leaving OFF unchanged). Safe to call from any task. */
void td_ble_hid_pause(void);

/* Updates keyboard LED state (5-bit USB HID bitmask: Num, Caps, Scroll, Compose, Kana) on all
 * READY connected keyboards with an Output report handle. No-op if unchanged since last write. */
esp_err_t td_ble_hid_set_leds(uint8_t leds);

/* ---- Internal hooks shared with td_ble.c (not for callers outside td_ble) ---- */

/* Called from td_ble_start() before nimble_port_freertos_init(). Loads NVS peer table. */
esp_err_t td_ble_hid_init(bool nvs_persistent);

/* Called from td_ble.c on_sync() on the NimBLE host task after own address is configured. */
void td_ble_hid_on_sync(uint8_t own_addr_type);

/* Returns true if addr is registered as a known HID peer (for phone/store checks). */
bool td_ble_hid_is_known_peer(const td_ble_addr_t *addr);

/* Returns true if a HID central connection or pairing attempt is targeting addr or conn_handle. */
bool td_ble_hid_owns_conn(uint16_t conn_handle);

/* Custom ble_hs_cfg.store_status_cb shared by phone peripheral and HID central. */
struct ble_store_status_event;
int td_ble_hid_store_status_cb(struct ble_store_status_event *event, void *arg);

/* Safe unpair helper for td_ble.c (stops adv/disc, unpairs peer, deletes residual store records,
 * schedules async adv/scan resume). Host task only. */
void td_ble_hid_unpair_raw(uint8_t addr_type, const uint8_t addr_val[6]);

/* Helper exposed by td_ble.c so td_ble_hid.c can pause/resume phone advertising around unpair.
 * hold=true keeps the phone from re-advertising (ADV_COMPLETE/DISCONNECT) until hold=false. Host task only. */
void td_ble_phone_adv_resume(void);
void td_ble_phone_adv_hold(bool hold);
bool td_ble_phone_is_connected(void);

#ifdef __cplusplus
}
#endif
