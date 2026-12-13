/* Bluetooth LE text channel: the same line commands as USB CDC, from one paired phone at a time.
 * Phone peripheral service (BLE HID central receiver lives in td_ble_hid.h). Writes and the phone
 * link policy require an encrypted, MITM-authenticated LE Secure Connections link (128-bit key)
 * with a passkey shown on the dongle screen. Bonds persist in NVS when NVS is usable (never erased here). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    bool started, advertising, connected, subscribed, encrypted, authenticated, persistent;
    bool bonded;           /* the link's keys are stored: the phone paired with this dongle and keeps the bond */
    bool passkey_active;   /* a pairing waits for this passkey to be typed on the phone */
    uint32_t passkey;
    uint16_t mtu;
    int bonds;             /* stored peers, -1 if unknown */
    char name[20];
    uint32_t commands, rx_overflow, tx_dropped;
    /* Notification send path, per reason (a drop of one piece ends its line): msys_1 waits, retries used, the
     * NimBLE error that ended a piece. Printed by `ble`, so a rare stall can be classed without a rebuild. */
    uint32_t tx_waits, tx_wait_max, tx_giveups, tx_timeouts, tx_errors;
    int tx_last_rc;
    uint16_t conn_itvl, conn_latency, conn_timeout;  /* last negotiated LE units (1.25 ms, events, 10 ms) */
    /* Link history for diagnosing a reply that never arrives: each drop is counted by its reason. */
    uint32_t connects, disconnects, subscribe_events, enc_changes;
    uint32_t drop_stale, drop_link, drop_unsubscribed;
    int last_disconnect_reason, last_enc_status;
    uint8_t last_subscribe_reason, last_subscribe_cur;
} td_ble_status_t;

/* Initialise NVS (no erase on failure), NimBLE and advertising. Host task on CONFIG_BT_NIMBLE_PINNED_TO_CORE. */
esp_err_t td_ble_start(void);
void td_ble_status(td_ble_status_t *out);
/* Next command line from the current connection; *session ties replies to it. */
bool td_ble_command(char *out, size_t n, uint32_t wait_ms, uint32_t *session);
/* Queue one reply line (< 160 bytes) for that session; dropped once the connection is gone. */
esp_err_t td_ble_reply(const char *line, uint32_t wait_ms, uint32_t session);
/* Called on the NimBLE host task each time the phone's connection ends (after the status shows it gone); NULL for none.
 * Set before td_ble_start. It must not block: main stops HID output the phone started (hid_runner_link_lost). */
void td_ble_set_disconnect_hook(void (*hook)(void));
