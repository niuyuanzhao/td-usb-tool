/* Bluetooth line framing (components/td_ble/td_ble_frame.c), host only. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "td_ble_frame.h"

static char got[8][TD_BLE_LINE_MAX];
static unsigned count;
static void collect(const char *line, void *ctx)
{
    assert(ctx == got && count < 8);
    strcpy(got[count++], line);
}
static void feed(td_ble_rx_t *rx, const char *text, size_t chunk)
{
    size_t n = strlen(text);
    for (size_t at = 0; at < n; at += chunk) {
        td_ble_rx_feed(rx, (const uint8_t *)text + at, n - at < chunk ? n - at : chunk, collect, got);
    }
}

int main(void)
{
    /* The same command stream gives the same lines whatever the write sizes (MTU-independent). */
    const char *stream = "ping\r\nselect demo-a\n\n\nactivate force id=demo-a\n";
    for (size_t chunk = 1; chunk <= strlen(stream); chunk++) {
        td_ble_rx_t rx = {0};
        count = 0;
        feed(&rx, stream, chunk);
        assert(count == 3 && !strcmp(got[0], "ping") && !strcmp(got[1], "select demo-a") &&
               !strcmp(got[2], "activate force id=demo-a") && rx.used == 0 && !rx.overflow);
    }
    /* A partial line waits for its '\n'; reset drops it (new connection). */
    td_ble_rx_t rx = {0};
    count = 0;
    feed(&rx, "scan", 4);
    assert(count == 0 && rx.used == 4);
    td_ble_rx_reset(&rx);
    feed(&rx, "status\n", 7);
    assert(count == 1 && !strcmp(got[0], "status"));
    /* 159 characters fit; 160 is dropped whole, and the next line is clean. */
    char longest[TD_BLE_LINE_MAX + 2];
    memset(longest, 'a', TD_BLE_LINE_MAX - 1);
    strcpy(longest + TD_BLE_LINE_MAX - 1, "\n");
    count = 0;
    feed(&rx, longest, 7);
    assert(count == 1 && strlen(got[0]) == TD_BLE_LINE_MAX - 1 && !rx.overflow);
    memset(longest, 'b', TD_BLE_LINE_MAX);
    strcpy(longest + TD_BLE_LINE_MAX, "\n");
    count = 0;
    feed(&rx, longest, 13);
    feed(&rx, "ping\n", 5);
    assert(count == 1 && !strcmp(got[0], "ping") && rx.overflow == 1);
    puts("PASS rx framing: any write split, CR ignored, empty lines skipped, overlong line dropped whole");

    const uint8_t data[] = "0123456789\n";
    size_t len = sizeof(data) - 1;
    for (size_t payload = 1; payload <= len + 2; payload++) {
        uint8_t joined[sizeof(data)] = {0};
        size_t at = 0, index = 0, n;
        const uint8_t *piece;
        while ((n = td_ble_tx_piece(data, len, payload, index++, &piece))) {
            assert(n <= payload && at + n <= len);
            memcpy(joined + at, piece, n);
            at += n;
        }
        assert(at == len && !memcmp(joined, data, len) && index - 1 == (len + payload - 1) / payload);
    }
    const uint8_t *piece;
    assert(!td_ble_tx_piece(data, len, 0, 0, &piece) && !td_ble_tx_piece(data, 0, 20, 0, &piece));
    puts("PASS tx pieces: every payload size reassembles exactly, no empty pieces");

    /* msys_1 headroom: used blocks may grow only while half the pool stays free after this notification's 2 blocks. */
    assert(td_ble_tx_has_headroom(24, 0) && td_ble_tx_has_headroom(24, 10));
    assert(!td_ble_tx_has_headroom(24, 11) && !td_ble_tx_has_headroom(24, 24));
    /* 12-block pool: reserve clamps to 8, so 2 used blocks at most. Tiny pools only send with nothing in use. */
    assert(td_ble_tx_has_headroom(12, 2) && !td_ble_tx_has_headroom(12, 3));
    assert(td_ble_tx_has_headroom(4, 0) && !td_ble_tx_has_headroom(4, 1));
    assert(td_ble_tx_has_headroom(2, 0) && !td_ble_tx_has_headroom(2, 1));
    /* Out-of-range inputs are clamped; no pool (0) never blocks. */
    assert(td_ble_tx_has_headroom(24, -5) && !td_ble_tx_has_headroom(24, 99));
    assert(td_ble_tx_has_headroom(0, 5));
    puts("PASS tx headroom: msys_1 keeps half free for stack and HID links, small pools never deadlock");
    return 0;
}
