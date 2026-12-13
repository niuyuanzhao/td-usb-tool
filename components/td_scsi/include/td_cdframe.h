/* ECMA-130 CD-ROM sectors synthesized from 2048 bytes of user data, for READ CD / READ CD MSF. Pure C.
 *
 * A Mode 1 sector is 2352 bytes: sync (12), header (4: BCD minute/second/frame of the absolute address, then
 * the mode byte 01), user data (2048), EDC (4, CRC-32 over bytes 0..2063, least significant byte first), zero (8),
 * P parity (172) and Q parity (104) of the RSPC code over bytes 12..2351. This is the sector as a drive returns
 * it, after descrambling. Each sector also carries 96 sub-channel bytes; only Q has content here: the current
 * position (ADR 1) with its CRC-16. Logical block 0 is absolute address 00:02:00 (a 150-frame pre-gap). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TD_CD_FRAME_BYTES 2352U
#define TD_CD_USER_BYTES  2048U
#define TD_CD_SUB_BYTES   96U
#define TD_CD_SUBQ_BYTES  12U   /* 10 data bytes + CRC-16 */
#define TD_CD_PREGAP      150U  /* frames between absolute 00:00:00 and LBA 0 */

/* Binary (not BCD) absolute minute/second/frame of logical block lba. */
void td_cd_lba_to_msf(uint32_t lba, uint8_t *m, uint8_t *s, uint8_t *f);
/* Absolute binary MSF to a logical block; negative inside the pre-gap. */
int32_t td_cd_msf_to_lba(uint8_t m, uint8_t s, uint8_t f);
uint8_t td_cd_bcd(uint8_t v);

/* EDC: CRC-32 with generator x^32+x^31+x^16+x^15+x^4+x^3+x+1, least significant bit first, initial 0. */
uint32_t td_cd_edc(const uint8_t *p, size_t n);
/* A complete Mode 1 sector for lba. */
void td_cd_mode1(uint32_t lba, const uint8_t user[TD_CD_USER_BYTES], uint8_t out[TD_CD_FRAME_BYTES]);

/* One track of a disc as the Q sub-channel describes it. control: the 4-bit CONTROL field (4 = data track). */
typedef struct {
    uint8_t number;
    uint8_t control;
    uint32_t start;  /* first logical block of the track (index 1) */
} td_cd_track_t;

/* Q sub-channel of block lba inside track t, ADR 1: CONTROL/ADR, track, index 1, track-relative and absolute
 * MSF (BCD), then the CRC-16 (x^16+x^12+x^5+1, inverted, most significant byte first). */
void td_cd_subq(const td_cd_track_t *t, uint32_t lba, uint8_t q[TD_CD_SUBQ_BYTES]);
/* Raw interleaved P-W sub-channel: byte i holds bit i of each channel, P in bit 7, Q in bit 6, R..W zero. */
void td_cd_sub_raw(const uint8_t q[TD_CD_SUBQ_BYTES], bool p, uint8_t out[TD_CD_SUB_BYTES]);

/* What one READ CD sector looks like in the transfer, in this order: the selected contiguous part of the
 * 2352-byte sector, then C2 error information, then sub-channel data. */
typedef struct {
    uint16_t first, last;  /* byte range [first, last) of the 2352-byte sector; first == last: none */
    bool edc_ecc;          /* the range includes EDC/ECC: the sector must be fully encoded */
    uint16_t c2_bytes;     /* 0, 294 (C2 error bits) or 296 (with block error byte and pad); all zero */
    uint8_t sub;           /* 0 none, 1 raw P-W (96 bytes), 2 formatted Q (16), 4 R-W (96, zero) */
    uint16_t bytes;        /* total bytes per sector */
} td_cd_layout_t;

typedef enum {
    TD_CD_LAYOUT_OK,
    TD_CD_LAYOUT_BAD_FIELD,  /* reserved or invalid field combination: INVALID FIELD IN CDB */
    TD_CD_LAYOUT_WRONG_MODE, /* expected sector type is not Mode 1: ILLEGAL MODE FOR THIS TRACK */
} td_cd_layout_result_t;

/* Parse READ CD CDB byte 1 (expected sector type), byte 9 (sync, header codes, user data, EDC/ECC, C2) and
 * byte 10 (sub-channel selection) for a Mode 1 data track. Mode 1 has no sub-header, so header code 10b
 * contributes nothing; sync needs header and user data, and EDC/ECC needs user data (MMC-5 Table 359). */
td_cd_layout_result_t td_cd_layout(uint8_t cdb1, uint8_t cdb9, uint8_t cdb10, td_cd_layout_t *out);

/* Emit one sector of block lba in track t as laid out. frame: 2352-byte scratch. Returns layout->bytes. */
size_t td_cd_emit(const td_cd_layout_t *l, const td_cd_track_t *t, uint32_t lba,
                  const uint8_t user[TD_CD_USER_BYTES], uint8_t frame[TD_CD_FRAME_BYTES], uint8_t *out);

#ifdef __cplusplus
}
#endif
