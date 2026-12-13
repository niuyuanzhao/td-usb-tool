/* The disc in the virtual drive: a pressed CD-ROM (one Mode 1 data track, single session) or a pressed DVD-ROM
 * (one or two layers, opposite track path), chosen from the image size unless a sidecar asks for a medium.
 * The drive itself is a read-only DVD-ROM drive: it reads both. Pure C. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TD_DISC_BLOCK          2048U
#define TD_DISC_CD80_BLOCKS    359849U   /* 80-minute CD: lead-out at 79:59:74 */
#define TD_DISC_CD99_BLOCKS    449849U   /* 99-minute CD, only on request: lead-out at 99:59:74 */
#define TD_DISC_DVD5_BLOCKS    2295104U  /* single layer, 4.7 GB */
#define TD_DISC_DVD9_BLOCKS    4173824U  /* dual layer, 8.5 GB */
#define TD_DISC_LAYER_BLOCKS   2086912U  /* most blocks one DVD layer holds */
#define TD_DISC_DVD_START_PSN  0x30000U  /* physical sector of DVD logical block 0 */

typedef enum { TD_DISC_NONE, TD_DISC_CD, TD_DISC_DVD } td_disc_kind_t;
typedef enum { TD_DISC_AUTO, TD_DISC_WANT_CD, TD_DISC_WANT_DVD } td_disc_want_t;

typedef struct {
    td_disc_kind_t kind;
    uint32_t blocks;  /* 2048-byte logical blocks */
    uint8_t layers;   /* DVD: 1 or 2; CD: 1 */
    uint32_t layer0;  /* DVD: blocks on layer 0 (== blocks with one layer) */
} td_disc_t;

typedef enum {
    TD_DISC_OK,
    TD_DISC_BAD_SIZE,   /* empty or not a whole number of 2048-byte blocks */
    TD_DISC_TOO_BIG,    /* does not fit the requested medium, or any DVD-ROM */
} td_disc_result_t;

/* AUTO: a CD if it fits 80 minutes, else a DVD (one layer if it fits). */
td_disc_result_t td_disc_make(uint64_t bytes, td_disc_want_t want, td_disc_t *out);

/* DVD physical sector numbers of the data area, as READ DVD STRUCTURE format 0 reports them per disc. For
 * opposite track path, layer 1 numbers are the bit complement of layer 0 numbers at the same radius. */
uint32_t td_disc_end_psn(const td_disc_t *d);        /* last physical sector of the data area */
uint32_t td_disc_end_psn_layer0(const td_disc_t *d); /* last physical sector on layer 0 */

#ifdef __cplusplus
}
#endif
