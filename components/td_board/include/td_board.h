/* Standard LilyGO T-Dongle S3 (ESP32-S3, 16 MiB flash, no PSRAM). */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TD_BOARD_COLUMNS 32
#define TD_BOARD_ROWS 10

/* Call once, before starting worker tasks. Safe to retry after an init error.
 * Configures LCD/APA102, clears the display, leaves the LED off. Does not touch USB or SD. */
esp_err_t td_board_init(void);

/* The BOOT button (GPIO0), read as an input after start. A press is classed when it is released, by how long it was
 * held: under TD_BOARD_PRESS_MIN_MS it is a bounce (no press), under TD_BOARD_PRESS_LONG_MS short, else long. Holding
 * it while plugging in still enters the ROM's download mode before any of this runs. */
#define TD_BOARD_PRESS_MIN_MS 30U
#define TD_BOARD_PRESS_LONG_MS 1500U
typedef enum { TD_BOARD_PRESS_NONE, TD_BOARD_PRESS_SHORT, TD_BOARD_PRESS_LONG } td_board_press_t;
static inline td_board_press_t td_board_press_class(uint32_t held_ms)
{
    return held_ms < TD_BOARD_PRESS_MIN_MS ? TD_BOARD_PRESS_NONE
         : held_ms < TD_BOARD_PRESS_LONG_MS ? TD_BOARD_PRESS_SHORT : TD_BOARD_PRESS_LONG;
}
/* Polled: the class of the press released since the last call (NONE when there was none) and, when ms is not NULL,
 * how long it was held. Single caller (the UI task). */
td_board_press_t td_board_button_event(uint32_t *ms);

/* Single UI task on core 1 only; not reentrant. Row 0 is available for title.
 * RGB565 foreground on black; 32 printable ASCII cells, clipped, not wrapped.
 * NULL/empty text clears a row. Unsupported bytes render as '?'.
 * Invalid row / uninitialized LCD is a no-op. Entire row is replaced before
 * return; only a 320-byte scanline is buffered, no framebuffer or async DMA. */
void td_board_row(int row, const char *text, uint16_t fg);

/* Single caller only. RGB input 0..255, APA102 BGR wire order, brightness 1/31.
 * Can run in a different task from the LCD, after init. */
void td_board_led(uint8_t r, uint8_t g, uint8_t b);

/* Read-only SD metadata probe; call in the non-UI worker task, not an ISR.
 * Initializes/deinitializes SDMMC slot 1 on every call; 4-bit, <=20 MHz.
 * No filesystem mount, sector writes, erase, or persistent card handle.
 * bytes is required; set to zero on any failure. detail is optional when n=0,
 * otherwise it must point to n writable bytes (always NUL terminated).
 * No card-detect pin exists: a missing/unresponsive card returns TIMEOUT.
 * A single command-presence check precedes IDF init; no application retries.
 * Concurrent probes or an already-owned SDMMC host return INVALID_STATE.
 * May block this caller for finite SD command/init timeouts, not the UI. */
esp_err_t td_board_sd_probe(uint64_t *bytes, char *detail, size_t n);

#ifdef __cplusplus
}
#endif
