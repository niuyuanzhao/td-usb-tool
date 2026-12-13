/* Exclusive, read-only SDMMC sessions. No write/erase interface exists. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct td_sd td_sd_t;

/* Worker task only. Concurrent open/probe calls fail immediately. A successful
 * open must be paired with close in the same task. No filesystem is mounted.
 * detail may be NULL only when n=0. *out is NULL on failure. */
esp_err_t td_sd_open(td_sd_t **out, char *detail, size_t n);
bool td_sd_is_up(const td_sd_t *sd);
uint64_t td_sd_sector_count(const td_sd_t *sd);
/* Fixed 512-byte logical sectors; validates range before any size_t narrowing.
 * Destination need not be DMA aligned: a non-DMA or unaligned destination is
 * read through an internal DMA bounce buffer (at most 4 KiB). Each failed
 * transfer runs CMD12/CMD13 recovery (bounded, at most ~250 ms) before returning.
 * This is a synchronous read; the caller retains exclusive ownership. */
esp_err_t td_sd_cardread(td_sd_t *sd, uint64_t sector, void *dst, size_t count);
#ifndef TD_RECOVERY_ONLY
/* Bounded sector write through internal DMA RAM. In normal runtime, callers MUST
 * translate through a writable td_extent_map_t first; FatFs stays read-only. */
esp_err_t td_sd_cardwrite(td_sd_t *sd, uint64_t sector, const void *src, size_t count);
#endif
#ifdef TD_PROFILE_SEED
/* Separate provisioning build only. */
esp_err_t td_sd_seedwrite(td_sd_t *sd, uint64_t sector, const void *src, size_t count);
#endif
/* Re-initializes the SDMMC slot and card in place after a persistent transfer
 * error that CMD12/CMD13 recovery did not clear. Worker task only; the session
 * must be open. The card must come back as the same 4-bit/512-byte device
 * (sector count, CID); otherwise the call fails and the host stays down, and
 * the caller must still td_sd_close(). On failure the old geometry is kept.
 * Timing: typical well under 100 ms. A card that answers but never reports
 * ready is bounded only by ESP-IDF's own loops (ACMD41 retries ~3 s, ready
 * wait ~5 s), so this is not a fixed 1.5 s bound. */
esp_err_t td_sd_recover(td_sd_t *sd);
/* Closes the host and invalidates the session even if host cleanup fails. */
esp_err_t td_sd_close(td_sd_t *sd);

#ifdef __cplusplus
}
#endif
