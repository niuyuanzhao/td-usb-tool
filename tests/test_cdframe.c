/* ECMA-130 sector codec tests. Every check is an independent decoder-side computation, not the generator:
 * RSPC syndromes with general GF(2^8) multiplication and explicit powers, a bitwise EDC whose generator is
 * rebuilt from its exponents, and CRC-16 by polynomial long division over a bit array. */
#include "td_cdframe.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint8_t gmul(uint8_t a, uint8_t b)
{
    unsigned r = 0, x = a;
    while (b) {
        if (b & 1U) { r ^= x; }
        x <<= 1;
        if (x & 0x100U) { x ^= 0x11DU; }
        b >>= 1;
    }
    return (uint8_t)r;
}

static uint8_t gpow(unsigned k)
{
    uint8_t r = 1;
    while (k--) { r = gmul(r, 2); }
    return r;
}

static uint8_t word_byte(const uint8_t *sector, unsigned word, unsigned plane)
{
    return sector[12U + 2U * word + plane];
}

/* Number of nonzero syndromes over every P and Q codeword (0 for a valid sector). */
static unsigned rspc_bad(const uint8_t *sector)
{
    unsigned bad = 0;
    for (unsigned plane = 0; plane < 2; plane++) {
        for (unsigned col = 0; col < 43; col++) {
            uint8_t s0 = 0, s1 = 0;
            for (unsigned i = 0; i < 26; i++) {
                uint8_t v = word_byte(sector, 43U * i + col, plane);
                s0 ^= v;
                s1 ^= gmul(gpow(25U - i), v);
            }
            bad += (s0 != 0) + (s1 != 0);
        }
        for (unsigned diag = 0; diag < 26; diag++) {
            uint8_t s0 = 0, s1 = 0;
            for (unsigned i = 0; i < 45; i++) {
                unsigned word = i < 43 ? (44U * i + 43U * diag) % 1118U : (i == 43 ? 1118U : 1144U) + diag;
                uint8_t v = word_byte(sector, word, plane);
                s0 ^= v;
                s1 ^= gmul(gpow(44U - i), v);
            }
            bad += (s0 != 0) + (s1 != 0);
        }
    }
    return bad;
}

static uint32_t edc_bitwise(const uint8_t *p, size_t n)
{
    static const unsigned exps[] = {31, 16, 15, 4, 3, 1, 0};  /* x^32 implied */
    uint32_t normal = 0, refl = 0;
    for (size_t i = 0; i < sizeof(exps) / sizeof(exps[0]); i++) { normal |= 1U << exps[i]; }
    for (unsigned b = 0; b < 32; b++) { if (normal & (1U << b)) { refl |= 1U << (31U - b); } }
    uint32_t c = 0;
    while (n--) {
        c ^= *p++;
        for (unsigned k = 0; k < 8; k++) { c = (c & 1U) ? (c >> 1) ^ refl : c >> 1; }
    }
    return c;
}

/* CRC-16 x^16+x^12+x^5+1 of n bytes, MSB first, as the remainder of (message * x^16) / G. */
static uint16_t crc16_division(const uint8_t *p, size_t n)
{
    unsigned char bits[256];
    size_t len = n * 8U + 16U;
    assert(len <= sizeof(bits));
    for (size_t i = 0; i < len; i++) { bits[i] = i < n * 8U ? (p[i / 8U] >> (7U - i % 8U)) & 1U : 0; }
    static const unsigned char g[17] = {1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (size_t i = 0; i + 16U < len; i++) {
        if (bits[i]) { for (unsigned k = 0; k < 17; k++) { bits[i + k] ^= g[k]; } }
    }
    uint16_t r = 0;
    for (size_t i = len - 16U; i < len; i++) { r = (uint16_t)((r << 1) | bits[i]); }
    return r;
}

static void fill(uint8_t *user, uint32_t seed)
{
    for (unsigned i = 0; i < TD_CD_USER_BYTES; i++) {
        seed = seed * 1103515245U + 12345U;
        user[i] = (uint8_t)(seed >> 16);
    }
}

static unsigned bcd_val(uint8_t b) { return (b >> 4) * 10U + (b & 15U); }

static void test_msf(void)
{
    uint8_t m, s, f;
    td_cd_lba_to_msf(0, &m, &s, &f);
    assert(m == 0 && s == 2 && f == 0);
    td_cd_lba_to_msf(359849, &m, &s, &f);  /* last block of an 80-minute disc: 79:59:74 */
    assert(m == 79 && s == 59 && f == 74);
    assert(td_cd_msf_to_lba(0, 0, 0) == -150 && td_cd_msf_to_lba(0, 2, 0) == 0);
    for (uint32_t lba = 0; lba < 449850; lba += 997) {
        td_cd_lba_to_msf(lba, &m, &s, &f);
        assert(s < 60 && f < 75 && td_cd_msf_to_lba(m, s, f) == (int32_t)lba);
    }
    assert(td_cd_bcd(0) == 0x00 && td_cd_bcd(59) == 0x59 && td_cd_bcd(74) == 0x74 && td_cd_bcd(99) == 0x99);
    puts("PASS td_cdframe: MSF/LBA round trip, pre-gap, BCD");
}

/* Independent brute-force Mode 1 encoder oracle (bitwise EDC, explicit GF(2^8) mul and % 1118)
 * to verify bit-for-bit identity of the table-driven td_cd_mode1(). */
static void mode1_oracle(uint32_t lba, const uint8_t user[TD_CD_USER_BYTES], uint8_t out[TD_CD_FRAME_BYTES])
{
    uint32_t a = lba + TD_CD_PREGAP;
    uint8_t m = (uint8_t)(a / 4500U), s = (uint8_t)((a / 75U) % 60U), f = (uint8_t)(a % 75U);
    out[0] = 0x00;
    memset(&out[1], 0xFF, 10);
    out[11] = 0x00;
    out[12] = (uint8_t)(((m / 10U) << 4) | (m % 10U));
    out[13] = (uint8_t)(((s / 10U) << 4) | (s % 10U));
    out[14] = (uint8_t)(((f / 10U) << 4) | (f % 10U));
    out[15] = 0x01;
    memcpy(&out[16], user, TD_CD_USER_BYTES);
    uint32_t edc = edc_bitwise(out, 2064U);
    for (unsigned i = 0; i < 4U; i++) { out[2064U + i] = (uint8_t)(edc >> (8U * i)); }
    memset(&out[2068], 0, 8);
    uint8_t *w = &out[12];
    for (unsigned col = 0; col < 43U; col++) {
        for (unsigned plane = 0; plane < 2U; plane++) {
            uint8_t s0 = 0, s1 = 0;
            for (unsigned row = 0; row < 24U; row++) {
                uint8_t d = w[2U * (43U * row + col) + plane];
                s0 ^= d;
                s1 ^= gmul(gpow(25U - row), d);
            }
            uint8_t p = gmul((uint8_t)(s0 ^ s1), 0xF4U);
            w[2U * (43U * 24U + col) + plane] = p;
            w[2U * (43U * 25U + col) + plane] = (uint8_t)(s0 ^ p);
        }
    }
    for (unsigned diag = 0; diag < 26U; diag++) {
        for (unsigned plane = 0; plane < 2U; plane++) {
            uint8_t s0 = 0, s1 = 0;
            for (unsigned k = 0; k < 43U; k++) {
                uint8_t d = w[2U * ((44U * k + 43U * diag) % 1118U) + plane];
                s0 ^= d;
                s1 ^= gmul(gpow(44U - k), d);
            }
            uint8_t p = gmul((uint8_t)(s0 ^ s1), 0xF4U);
            w[2U * (1118U + diag) + plane] = p;
            w[2U * (1144U + diag) + plane] = (uint8_t)(s0 ^ p);
        }
    }
}

static void test_mode1(void)
{
    static uint8_t user[TD_CD_USER_BYTES], sector[TD_CD_FRAME_BYTES], ref[TD_CD_FRAME_BYTES];
    static const uint32_t lbas[] = {0, 1, 16, 74, 75, 4499, 150000, 359849};
    /* Exhaustive single-byte EDC table check against bitwise oracle for all 256 byte values. */
    for (unsigned v = 0; v < 256U; v++) {
        uint8_t b = (uint8_t)v;
        assert(td_cd_edc(&b, 1U) == edc_bitwise(&b, 1U));
    }
    for (size_t k = 0; k < sizeof(lbas) / sizeof(lbas[0]); k++) {
        for (unsigned pattern = 0; pattern < 3; pattern++) {
            if (pattern == 0) { memset(user, 0, sizeof(user)); }
            else if (pattern == 1) { memset(user, 0xFF, sizeof(user)); }
            else { fill(user, lbas[k] * 7U + 3U); }
            td_cd_mode1(lbas[k], user, sector);
            mode1_oracle(lbas[k], user, ref);
            assert(memcmp(sector, ref, sizeof(sector)) == 0);
            static const uint8_t sync[12] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
            assert(memcmp(sector, sync, 12) == 0 && sector[15] == 0x01);
            uint32_t abs_frames = lbas[k] + 150U;
            assert(bcd_val(sector[12]) == abs_frames / 4500U && bcd_val(sector[13]) == (abs_frames / 75U) % 60U &&
                   bcd_val(sector[14]) == abs_frames % 75U);
            assert(memcmp(&sector[16], user, sizeof(user)) == 0);
            uint32_t edc = (uint32_t)sector[2064] | ((uint32_t)sector[2065] << 8) |
                           ((uint32_t)sector[2066] << 16) | ((uint32_t)sector[2067] << 24);
            assert(edc == edc_bitwise(sector, 2064) && edc == td_cd_edc(sector, 2064));
            assert(edc_bitwise(sector, 2068) == 0);  /* data followed by its EDC leaves no remainder */
            static const uint8_t zero8[8];
            assert(memcmp(&sector[2068], zero8, 8) == 0);
            assert(rspc_bad(sector) == 0);
        }
    }
    /* The checker is not vacuous: one flipped bit anywhere in the coded area shows up. */
    fill(user, 99);
    td_cd_mode1(16, user, sector);
    static const unsigned flips[] = {12, 16, 1000, 2063, 2066, 2070, 2076, 2247, 2248, 2351};
    for (size_t i = 0; i < sizeof(flips) / sizeof(flips[0]); i++) {
        sector[flips[i]] ^= 0x10;
        assert(rspc_bad(sector) > 0);
        if (flips[i] < 2068) { assert(edc_bitwise(sector, 2068) != 0); }
        sector[flips[i]] ^= 0x10;
    }
    assert(rspc_bad(sector) == 0);
    puts("PASS td_cdframe: Mode 1 sync/header/data/EDC/zero/P-Q parity; bit-exact vs oracle, every P/Q syndrome zero, flips caught");
}

static void test_subchannel(void)
{
    td_cd_track_t t = {.number = 1, .control = 4, .start = 0};
    uint8_t q[TD_CD_SUBQ_BYTES], raw[TD_CD_SUB_BYTES];
    for (uint32_t lba = 0; lba < 400000; lba += 12347) {
        td_cd_subq(&t, lba, q);
        assert(q[0] == 0x41 && q[1] == 0x01 && q[2] == 0x01 && q[6] == 0);
        assert(bcd_val(q[3]) * 4500U + bcd_val(q[4]) * 75U + bcd_val(q[5]) == lba);
        assert(bcd_val(q[7]) * 4500U + bcd_val(q[8]) * 75U + bcd_val(q[9]) == lba + 150U);
        uint16_t crc = (uint16_t)((q[10] << 8) | q[11]);
        assert(crc == (uint16_t)~crc16_division(q, 10));
        td_cd_sub_raw(q, false, raw);
        uint8_t back[TD_CD_SUBQ_BYTES] = {0};
        for (unsigned i = 0; i < TD_CD_SUB_BYTES; i++) {
            assert((raw[i] & 0xBFU) == 0);  /* P and R..W are zero */
            back[i / 8U] |= (uint8_t)(((raw[i] >> 6) & 1U) << (7U - i % 8U));
        }
        assert(memcmp(back, q, sizeof(q)) == 0);
    }
    td_cd_track_t t2 = {.number = 12, .control = 0, .start = 1000};
    td_cd_subq(&t2, 1075, q);
    assert(q[0] == 0x01 && q[1] == 0x12 && q[3] == 0 && q[4] == 0x01 && q[5] == 0 && bcd_val(q[8]) == 16);
    td_cd_sub_raw(q, true, raw);
    for (unsigned i = 0; i < TD_CD_SUB_BYTES; i++) { assert(raw[i] & 0x80U); }
    puts("PASS td_cdframe: Q sub-channel position + CRC-16 (long division), raw P-W interleave");
}

static void test_layout_and_emit(void)
{
    /* The Mode 1 field combinations MMC-5 Table 359 allows (C2 and sub-channel off), with their sector sizes.
     * Note: 0xA0 and 0xE0 (sync without user data) are reserved in MMC-5 Table 359. */
    static const struct { uint8_t b9; uint16_t bytes; } valid[] = {
        {0x00, 0}, {0x10, 2048}, {0x18, 2336}, {0x20, 4}, {0x30, 2052}, {0x38, 2340}, {0x40, 0},
        {0x50, 2048}, {0x58, 2336}, {0x60, 4}, {0x70, 2052}, {0x78, 2340}, {0xB0, 2064},
        {0xB8, 2352}, {0xF0, 2064}, {0xF8, 2352},
    };
    td_cd_layout_t l;
    for (unsigned b9 = 0; b9 < 256; b9 += 8) {  /* bits 2..0 (C2, reserved) checked separately */
        int want = -1;
        for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) { if (valid[i].b9 == b9) { want = (int)i; } }
        td_cd_layout_result_t r = td_cd_layout(0x00, (uint8_t)b9, 0, &l);
        assert((want >= 0) == (r == TD_CD_LAYOUT_OK));
        if (want >= 0) { assert(l.bytes == valid[want].bytes); }
    }
    /* Explicitly check sync-without-user (0xA0/0xE0) and reserved bits in CDB bytes 1, 9, 10. */
    assert(td_cd_layout(0x00, 0xA0, 0x00, &l) == TD_CD_LAYOUT_BAD_FIELD);
    assert(td_cd_layout(0x00, 0xE0, 0x00, &l) == TD_CD_LAYOUT_BAD_FIELD);
    assert(td_cd_layout(0x01, 0x10, 0x00, &l) == TD_CD_LAYOUT_BAD_FIELD);
    assert(td_cd_layout(0x20, 0x10, 0x00, &l) == TD_CD_LAYOUT_BAD_FIELD);
    assert(td_cd_layout(0x80, 0x10, 0x00, &l) == TD_CD_LAYOUT_BAD_FIELD);
    assert(td_cd_layout(0x00, 0x11, 0x00, &l) == TD_CD_LAYOUT_BAD_FIELD);
    assert(td_cd_layout(0x00, 0x10, 0x08, &l) == TD_CD_LAYOUT_BAD_FIELD);
    assert(td_cd_layout(0x00, 0x10, 0x80, &l) == TD_CD_LAYOUT_BAD_FIELD);
    assert(td_cd_layout(0x08, 0xF8, 0, &l) == TD_CD_LAYOUT_OK);         /* expected type 2: Mode 1 */
    for (uint8_t type = 1; type < 8; type++) {
        if (type == 2) { continue; }
        assert(td_cd_layout((uint8_t)(type << 2), 0x10, 0, &l) ==
               (type > 5 ? TD_CD_LAYOUT_BAD_FIELD : TD_CD_LAYOUT_WRONG_MODE));
    }
    assert(td_cd_layout(0, 0xF8 | 0x02, 0, &l) == TD_CD_LAYOUT_OK && l.bytes == 2352 + 294);
    assert(td_cd_layout(0, 0xF8 | 0x04, 0, &l) == TD_CD_LAYOUT_OK && l.bytes == 2352 + 296);
    assert(td_cd_layout(0, 0xF8 | 0x06, 0, &l) == TD_CD_LAYOUT_BAD_FIELD);
    static const uint16_t sub_bytes[8] = {0, 96, 16, 0xFFFF, 96, 0xFFFF, 0xFFFF, 0xFFFF};
    for (uint8_t sub = 0; sub < 8; sub++) {
        td_cd_layout_result_t r = td_cd_layout(0, 0x10, sub, &l);
        assert((sub_bytes[sub] != 0xFFFF) == (r == TD_CD_LAYOUT_OK));
        if (r == TD_CD_LAYOUT_OK) { assert(l.bytes == 2048 + sub_bytes[sub]); }
    }

    static uint8_t user[TD_CD_USER_BYTES], frame[TD_CD_FRAME_BYTES], full[TD_CD_FRAME_BYTES], out[3000];
    td_cd_track_t t = {.number = 1, .control = 4, .start = 0};
    fill(user, 5);
    td_cd_mode1(300, user, full);
    for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
        assert(td_cd_layout(0, valid[i].b9, 0, &l) == TD_CD_LAYOUT_OK);
        memset(frame, 0xA5, sizeof(frame));
        memset(out, 0xA5, sizeof(out));
        assert(td_cd_emit(&l, &t, 300, user, frame, out) == valid[i].bytes);
        assert(memcmp(out, &full[l.first], (size_t)(l.last - l.first)) == 0);  /* the same bytes as the sector */
        assert(out[valid[i].bytes] == 0xA5);
        if (l.edc_ecc && l.first == 0U && l.last == TD_CD_FRAME_BYTES) {
            /* Direct Mode 1 emit into out bypasses scratch frame buffer. */
            assert(frame[0] == 0xA5 && frame[2351] == 0xA5);
        }
    }
    assert(td_cd_layout(0, 0xF8 | 0x04, 1, &l) == TD_CD_LAYOUT_OK);
    memset(out, 0xA5, sizeof(out));
    assert(td_cd_emit(&l, &t, 300, user, frame, out) == 2352 + 296 + 96);
    assert(memcmp(out, full, 2352) == 0);
    for (unsigned i = 0; i < 296; i++) { assert(out[2352 + i] == 0); }
    uint8_t q[TD_CD_SUBQ_BYTES], raw[TD_CD_SUB_BYTES];
    td_cd_subq(&t, 300, q);
    td_cd_sub_raw(q, false, raw);
    assert(memcmp(&out[2352 + 296], raw, 96) == 0 && out[2352 + 296 + 96] == 0xA5);
    /* Formatted Q (sub == 2, MMC-5 Table 363) uses binary (not BCD) track/MSF; test values >= 10 so
     * binary and BCD differ, while Raw P-W (sub == 1, ECMA-130) remains BCD. */
    td_cd_track_t t12 = {.number = 12, .control = 4, .start = 1000};
    uint32_t lba_bin = 1000U + 11U * 4500U + 23U * 75U + 45U;  /* rel 11:23:45; abs 11:38:70 (lba+150=52420) */
    assert(td_cd_layout(0, 0x10, 2, &l) == TD_CD_LAYOUT_OK);
    assert(td_cd_emit(&l, &t12, lba_bin, user, frame, out) == 2048 + 16);
    assert(memcmp(out, user, 2048) == 0);
    const uint8_t *fq = &out[2048];
    assert(fq[0] == 0x41 && fq[1] == 12 && fq[2] == 1);
    assert(fq[3] == 11 && fq[4] == 23 && fq[5] == 45 && fq[6] == 0);
    uint8_t am, as, af;
    td_cd_lba_to_msf(lba_bin, &am, &as, &af);
    assert(fq[7] == am && fq[8] == as && fq[9] == af);
    uint16_t fqcrc = (uint16_t)((fq[10] << 8) | fq[11]);
    assert(fqcrc == (uint16_t)~crc16_division(fq, 10));
    assert(fq[12] == 0 && fq[13] == 0 && fq[14] == 0 && fq[15] == 0);
    /* Confirm Raw P-W (sub == 1) for the exact same LBA still emits BCD Q. */
    assert(td_cd_layout(0, 0x10, 1, &l) == TD_CD_LAYOUT_OK);
    assert(td_cd_emit(&l, &t12, lba_bin, user, frame, out) == 2048 + 96);
    td_cd_subq(&t12, lba_bin, q);
    assert(q[1] == 0x12 && q[3] == 0x11 && q[4] == 0x23 && q[5] == 0x45);
    td_cd_sub_raw(q, false, raw);
    assert(memcmp(&out[2048], raw, 96) == 0);
    puts("PASS td_cdframe: READ CD field combinations (MMC-5 Table 359), reserved bits, expected sector type, "
         "C2, sub-channel (BCD raw P-W vs binary formatted Q)");
}

static void bench(void)
{
    static uint8_t user[TD_CD_USER_BYTES], sector[TD_CD_FRAME_BYTES];
    fill(user, 1);
    clock_t t0 = clock();
    for (uint32_t lba = 0; lba < 20000; lba++) { td_cd_mode1(lba, user, sector); }
    double us = (double)(clock() - t0) * 1e6 / CLOCKS_PER_SEC / 20000.0;
    printf("     host: %.1f us per encoded sector\n", us);
}

int main(void)
{
    test_msf();
    test_mode1();
    test_subchannel();
    test_layout_and_emit();
    bench();
    return 0;
}
