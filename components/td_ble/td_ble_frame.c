#include "td_ble_frame.h"
#include <string.h>

void td_ble_rx_reset(td_ble_rx_t *rx)
{
    rx->used = 0;
    rx->discard = false;
}

void td_ble_rx_feed(td_ble_rx_t *rx, const uint8_t *data, size_t n, td_ble_line_fn emit, void *ctx)
{
    for (size_t i = 0; i < n; i++) {
        char ch = (char)data[i];
        if (ch == '\r') { continue; }
        if (ch == '\n') {
            if (!rx->discard && rx->used) {
                rx->line[rx->used] = 0;
                emit(rx->line, ctx);
            }
            td_ble_rx_reset(rx);
        } else if (!rx->discard) {
            if (rx->used + 1 < sizeof(rx->line)) { rx->line[rx->used++] = ch; }
            else { rx->discard = true; rx->overflow++; }
        }
    }
}

size_t td_ble_tx_piece(const uint8_t *data, size_t len, size_t payload, size_t index, const uint8_t **out)
{
    if (!payload || index >= (len + payload - 1) / payload) { return 0; }
    size_t at = index * payload;
    *out = data + at;
    return len - at < payload ? len - at : payload;
}

bool td_ble_tx_has_headroom(int pool_blocks, int used_blocks)
{
    if (pool_blocks <= 0) { return true; }
    if (used_blocks < 0) { used_blocks = 0; }
    if (used_blocks > pool_blocks) { used_blocks = pool_blocks; }
    int reserve = pool_blocks / 2;
    if (pool_blocks >= 12 && reserve < 8) { reserve = 8; }
    int need = reserve + 2;
    if (need > pool_blocks) { need = pool_blocks; }
    return pool_blocks - used_blocks >= need;
}
