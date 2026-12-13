/* Internal interface between td_store.c and td_fm.c (one component, one storage worker). Not a public header: it
 * exposes FatFs types, which the public headers never do. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "ff.h"

/* The injectable monotonic clock (microseconds) for timestamps and the per-call time budgets; NULL = the default
 * (esp_timer_get_time on the device, CLOCK_MONOTONIC on a host). */
int64_t td_store_now_us(void);
void td_store_set_now_fn(int64_t (*now_us)(void));

#ifndef TD_RECOVERY_ONLY
/* The session clock FatFs stamps with (get_fattime): local seconds since 1970-01-01 at the clock's at_us; <= 0 = none
 * (2026-01-01 00:00). */
void td_store_clock_set(int64_t local_seconds, int64_t at_us);
/* The FAT date/time (date << 16 | time) of local seconds, or of the session clock now when local_seconds <= 0. */
DWORD td_store_fat_time(int64_t local_seconds);

/* Mount FatFs on the borrowed card if it is not yet mounted (reusing the borrowed mount td_store's own calls use) and
 * open the write window. ESP_ERR_INVALID_STATE: no borrowed card (td_store_borrow_card). On a mount failure *fr says
 * why and the window stays closed. Closes the file td_store_read_at keeps open. */
esp_err_t td_store_fm_open(FATFS **fs, FRESULT *fr);
/* Close the write window; drop_mount also unmounts (after an I/O error: the next open mounts afresh and FatFs's open
 * object table starts empty). */
void td_store_fm_close(bool drop_mount);
/* Whether FatFs is mounted on a borrowed card, and the mount itself (NULL when not mounted); RAM only. */
bool td_store_fm_mounted(void);
FATFS *td_store_fm_fs(void);
#endif
