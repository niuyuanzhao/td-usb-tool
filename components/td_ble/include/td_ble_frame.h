/* Line framing for the Bluetooth text channel. Pure C, no NimBLE; host-tested.
 * Phone -> dongle: bytes of any write sizes, lines end in '\n' ('\r' ignored), same limits as CDC.
 * Dongle -> phone: each reply line plus '\n', cut into notification-sized pieces. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TD_BLE_LINE_MAX 160  /* bytes including the terminating NUL, as for CDC */

typedef struct {
    char line[TD_BLE_LINE_MAX];
    size_t used;
    bool discard;      /* current line overflowed: drop it up to the next '\n' */
    uint32_t overflow; /* lines dropped for length */
} td_ble_rx_t;

typedef void (*td_ble_line_fn)(const char *line, void *ctx);

void td_ble_rx_reset(td_ble_rx_t *rx);
/* Calls emit once per complete, non-empty, non-overlong line. */
void td_ble_rx_feed(td_ble_rx_t *rx, const uint8_t *data, size_t n, td_ble_line_fn emit, void *ctx);

/* Piece `index` of data[0..len) for notifications of `payload` (>0) bytes.
 * Returns its length and sets *out, or 0 once past the end. */
size_t td_ble_tx_piece(const uint8_t *data, size_t len, size_t payload, size_t index, const uint8_t **out);

/* Notification backpressure against the msys_1 pool (ble_att_clt_tx_notify allocates a second mbuf for the ATT header;
 * a notification the controller cannot take yet waits on bhc_tx_q holding both). pool_blocks is the msys_1 block
 * count, used_blocks the blocks in use from it. A new notification is sent only while at least half the pool
 * (minimum 8 blocks for pools of 12 or more) stays free after its 2 blocks, so a burst cannot starve the ATT, SMP,
 * GATT client or HID links. A pool with nothing in use always has headroom, so no pool can deadlock. */
bool td_ble_tx_has_headroom(int pool_blocks, int used_blocks);
