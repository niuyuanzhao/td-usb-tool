/* Verified physical-sector extent maps for streaming .img and .iso files directly from SDMMC, and the map of the whole
 * card for reader mode. Pure C; host-tested without ESP-IDF or FatFs headers. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TD_EXTENT_MAX 256U
#define TD_EXTENT_CLTBL_WORDS (2U + 2U * TD_EXTENT_MAX)

typedef struct {
    uint64_t card_lba;    /* Physical 512-byte sector on the SD card */
    uint32_t file_sector; /* Logical 512-byte sector offset within the image */
    uint32_t count;       /* Contiguous 512-byte sectors in this run */
} td_extent_t;

typedef struct {
    uint64_t size_bytes;
    uint32_t total_sectors512;
    uint16_t block_size;  /* 512 for disk (.img), 2048 for optical (.iso) */
    bool cdrom;
    bool allow_write;
    bool writable;
    uint8_t disc;         /* optical: medium from the sidecar, 0 by size, 1 CD-ROM, 2 DVD-ROM (td_disc_want_t) */
    unsigned extent_count;
    td_extent_t extents[TD_EXTENT_MAX];
} td_extent_map_t;

/* Translate a FatFs CREATE_LINKMAP table into validated, non-overlapping physical SD extents.
 * Rejects empty/unaligned images, out-of-heap clusters, truncated/looping chains and overlaps. */
esp_err_t td_extents_from_clmt(td_extent_map_t *map, const uint32_t *cltbl,
                               uint64_t database_lba, uint32_t csize, uint32_t n_fatent,
                               uint64_t card_sectors, uint64_t size_bytes,
                               uint16_t block_size, bool allow_write);

/* Reader mode: the whole card as one extent, so the card itself is the image (file sector n is card sector n):
 * {card_lba 0, file_sector 0, count card_sectors}, block_size 512, never optical, allow_write = writable = `writable`
 * (no later `map.writable = rw && map.allow_write` step is needed, and that step leaves it as it is).
 * td_extents_step and td_media_transfer serve it unchanged. card_sectors must be 1..UINT32_MAX: total_sectors512 and
 * an extent's count are 32-bit, so a map ends at 2 TiB - 512 bytes; every SDSC/SDHC/SDXC card fits (SDXC ends at
 * 2 TB, SD Association capacity classes), SDUC (over 2 TB) does not. Outside that range the map is refused, never
 * clamped: it is left empty (extent_count 0, total_sectors512 0, size_bytes 0), so every transfer through it fails and
 * a medium built from it has block_count 0, which td_usb_media_valid refuses. A clamped disk would be shorter than
 * the card: the host would find the GPT backup header past its end and could "repair" it into the card's data. */
void td_extents_whole_card(td_extent_map_t *map, uint64_t card_sectors, bool writable);

/* Resolve one contiguous physical run starting at 512-byte offset `file_sector`.
 * Rejects writes unless allow_write && writable && !cdrom. */
esp_err_t td_extents_step(const td_extent_map_t *map, uint32_t file_sector, uint32_t want_sectors,
                          bool write, uint64_t *card_lba, uint32_t *contig_sectors);

#ifdef __cplusplus
}
#endif
