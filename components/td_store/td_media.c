#include "td_media.h"

int32_t td_media_transfer(const td_extent_map_t *map, uint64_t byte_off, void *buf, uint32_t size,
                          bool write, td_media_io_fn io, void *ctx)
{
    if (!map || !io || (!buf && size)) {
        return -1;
    }
    if ((byte_off % 512U) != 0 || (size % 512U) != 0) {
        return -1; /* MSC requests whole logical blocks; both block sizes are multiples of 512 */
    }
    if (size == 0) {
        return 0;
    }
    uint64_t start_sector = byte_off / 512U;
    if (start_sector > UINT32_MAX || (size / 512U) > UINT32_MAX - (uint32_t)start_sector) {
        return -1;
    }

    uint8_t *cursor = buf;
    uint32_t want_total = size / 512U;
    uint32_t done = 0;
    while (done < want_total) {
        uint64_t card_lba = 0;
        uint32_t contig = 0;
        esp_err_t err = td_extents_step(map, (uint32_t)start_sector + done, want_total - done,
                                        write, &card_lba, &contig);
        if (err != ESP_OK || contig == 0) {
            return -1;
        }
        if (io(ctx, card_lba, cursor + (size_t)done * 512U, contig, write) != ESP_OK) {
            return -1;
        }
        done += contig;
    }
    return (int32_t)size;
}
