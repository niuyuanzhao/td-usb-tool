/* Streaming MSC transfer: fill or drain a host buffer from an extent-mapped image on the SD card, one
 * contiguous physical run at a time. Pure logic; the SD access is injected so it is host-testable. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "td_extents.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Synchronous access to `count` 512-byte sectors at physical card LBA. write selects read vs write.
 * Runs only on the Core-1 media worker that owns the SD session. */
typedef esp_err_t (*td_media_io_fn)(void *ctx, uint64_t card_lba, void *buf, uint32_t count, bool write);

/* Transfer `size` bytes at `byte_off` within the image. byte_off and size must be 512-aligned (MSC always
 * requests whole logical blocks of 512 or 2048 bytes). Returns size on success, or -1 on a bad range,
 * a write to a read-only/optical slot, or an io() error. The buffer is only touched for the exact run. */
int32_t td_media_transfer(const td_extent_map_t *map, uint64_t byte_off, void *buf, uint32_t size,
                          bool write, td_media_io_fn io, void *ctx);

#ifdef __cplusplus
}
#endif
