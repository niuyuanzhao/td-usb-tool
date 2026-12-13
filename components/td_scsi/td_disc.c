#include "td_disc.h"
#include <string.h>

td_disc_result_t td_disc_make(uint64_t bytes, td_disc_want_t want, td_disc_t *out)
{
    memset(out, 0, sizeof(*out));
    if (bytes == 0 || bytes % TD_DISC_BLOCK) {
        return TD_DISC_BAD_SIZE;
    }
    uint64_t blocks = bytes / TD_DISC_BLOCK;
    bool cd = want == TD_DISC_WANT_CD || (want == TD_DISC_AUTO && blocks <= TD_DISC_CD80_BLOCKS);
    if (cd) {
        if (blocks > TD_DISC_CD99_BLOCKS) {
            return TD_DISC_TOO_BIG;
        }
        out->kind = TD_DISC_CD;
        out->blocks = (uint32_t)blocks;
        out->layers = 1;
        out->layer0 = (uint32_t)blocks;
        return TD_DISC_OK;
    }
    if (blocks > TD_DISC_DVD9_BLOCKS) {
        return TD_DISC_TOO_BIG;
    }
    out->kind = TD_DISC_DVD;
    out->blocks = (uint32_t)blocks;
    if (blocks <= TD_DISC_DVD5_BLOCKS) {
        out->layers = 1;
        out->layer0 = (uint32_t)blocks;
    } else {
        /* Layer break at half the data rounded up to a 16-block ECC block, so layer 0 is never the shorter. */
        uint32_t half = (uint32_t)((blocks + 1U) / 2U);
        out->layers = 2;
        out->layer0 = (half + 15U) & ~15U;
    }
    return TD_DISC_OK;
}

uint32_t td_disc_end_psn_layer0(const td_disc_t *d)
{
    return TD_DISC_DVD_START_PSN + d->layer0 - 1U;
}

uint32_t td_disc_end_psn(const td_disc_t *d)
{
    if (d->layers < 2) {
        return TD_DISC_DVD_START_PSN + d->blocks - 1U;
    }
    /* Layer 1 runs outward-in from the complement of layer 0's last sector: its first sector is
     * ~end0 (24-bit), and the data area ends (blocks - layer0) sectors later. */
    uint32_t first1 = ~td_disc_end_psn_layer0(d) & 0xFFFFFFU;
    return first1 + (d->blocks - d->layer0) - 1U;
}
