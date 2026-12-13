#include "td_extents.h"
#include <string.h>

esp_err_t td_extents_from_clmt(td_extent_map_t *map, const uint32_t *cltbl,
                               uint64_t database_lba, uint32_t csize, uint32_t n_fatent,
                               uint64_t card_sectors, uint64_t size_bytes,
                               uint16_t block_size, bool allow_write)
{
    if (!map) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(map, 0, sizeof(*map));
    if (!cltbl || (block_size != 512U && block_size != 2048U) ||
        size_bytes == 0 || (size_bytes % block_size) != 0 ||
        (size_bytes / 512U) > UINT32_MAX ||
        csize == 0 || n_fatent <= 2U || database_lba >= card_sectors) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t ulen = cltbl[0];
    if (ulen < 4U || (ulen & 1U) != 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ulen > TD_EXTENT_CLTBL_WORDS) {
        return ESP_ERR_NO_MEM;
    }

    uint32_t total = (uint32_t)(size_bytes / 512U);
    uint32_t covered = 0;
    uint32_t data_clusters = n_fatent - 2U;
    unsigned out = 0;

    for (uint32_t idx = 1U; idx + 1U < ulen && cltbl[idx] != 0; idx += 2U) {
        uint32_t ncl = cltbl[idx];
        uint32_t tcl = cltbl[idx + 1U];
        if (covered >= total || ncl == 0 || tcl < 2U) {
            return ESP_ERR_INVALID_STATE;
        }
        uint32_t cl_off = tcl - 2U;
        if (cl_off >= data_clusters || ncl > data_clusters - cl_off) {
            return ESP_ERR_INVALID_STATE;
        }
        uint64_t run64 = (uint64_t)ncl * (uint64_t)csize;
        uint64_t start = database_lba + (uint64_t)cl_off * (uint64_t)csize;
        if (start < database_lba || start >= card_sectors || run64 > card_sectors - start) {
            return ESP_ERR_INVALID_STATE;
        }
        uint32_t rem = total - covered;
        /* Only the final fragment may have unused tail sectors inside its last cluster. */
        if (run64 > rem) {
            if (run64 - rem >= csize || (idx + 3U < ulen && cltbl[idx + 2U] != 0)) {
                return ESP_ERR_INVALID_STATE;
            }
            run64 = rem;
        }
        uint32_t run = (uint32_t)run64;
        for (unsigned j = 0; j < out; ++j) {
            uint64_t a0 = map->extents[j].card_lba;
            uint64_t a1 = a0 + map->extents[j].count;
            if (start < a1 && a0 < start + run) {
                return ESP_ERR_INVALID_STATE;
            }
        }
        if (out > 0 &&
            map->extents[out - 1U].card_lba + map->extents[out - 1U].count == start &&
            map->extents[out - 1U].count <= UINT32_MAX - run) {
            map->extents[out - 1U].count += run;
        } else {
            if (out >= TD_EXTENT_MAX) {
                return ESP_ERR_NO_MEM;
            }
            map->extents[out].card_lba = start;
            map->extents[out].file_sector = covered;
            map->extents[out].count = run;
            ++out;
        }
        covered += run;
    }

    if (covered != total || out == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    map->size_bytes = size_bytes;
    map->total_sectors512 = total;
    map->block_size = block_size;
    map->cdrom = (block_size == 2048U);
    map->allow_write = allow_write && !map->cdrom;
    map->writable = false;
    map->extent_count = out;
    return ESP_OK;
}

void td_extents_whole_card(td_extent_map_t *map, uint64_t card_sectors, bool writable)
{
    if (!map) {
        return;
    }
    memset(map, 0, sizeof(*map));
    if (card_sectors == 0 || card_sectors > UINT32_MAX) {
        return;  /* refused: an empty map (see td_extents.h), never a clamped one */
    }
    map->size_bytes = card_sectors * 512U;
    map->total_sectors512 = (uint32_t)card_sectors;
    map->block_size = 512U;
    map->cdrom = false;
    map->allow_write = writable;
    map->writable = writable;
    map->extent_count = 1U;
    map->extents[0].card_lba = 0;
    map->extents[0].file_sector = 0;
    map->extents[0].count = (uint32_t)card_sectors;
}

esp_err_t td_extents_step(const td_extent_map_t *map, uint32_t file_sector, uint32_t want_sectors,
                          bool write, uint64_t *card_lba, uint32_t *contig_sectors)
{
    if (!map || !card_lba || !contig_sectors || want_sectors == 0 || map->extent_count == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (file_sector >= map->total_sectors512 || want_sectors > map->total_sectors512 - file_sector) {
        return ESP_ERR_INVALID_ARG;
    }
    if (write && (!map->writable || !map->allow_write || map->cdrom)) {
        return ESP_ERR_INVALID_STATE;
    }

    unsigned lo = 0, hi = map->extent_count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2U;
        const td_extent_t *e = &map->extents[mid];
        if (file_sector < e->file_sector) {
            hi = mid;
        } else if (file_sector >= e->file_sector + e->count) {
            lo = mid + 1U;
        } else {
            uint32_t off = file_sector - e->file_sector;
            uint32_t avail = e->count - off;
            *card_lba = e->card_lba + off;
            *contig_sectors = want_sectors < avail ? want_sectors : avail;
            return ESP_OK;
        }
    }
    return ESP_ERR_INVALID_STATE;
}
