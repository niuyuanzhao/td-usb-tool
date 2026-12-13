#include "td_cdframe.h"
#include <string.h>

/* ECMA-130 EDC CRC-32 table (256 entries, 1 KiB flash .rodata, 0 B RAM):
 * reflected generator 0xD8018001 (normal form x^32+x^31+x^16+x^15+x^4+x^3+x+1). */
static const uint32_t s_edc_table[256] = {
    0x00000000U, 0x90910101U, 0x91210201U, 0x01B00300U, 0x92410401U, 0x02D00500U, 0x03600600U, 0x93F10701U,
    0x94810801U, 0x04100900U, 0x05A00A00U, 0x95310B01U, 0x06C00C00U, 0x96510D01U, 0x97E10E01U, 0x07700F00U,
    0x99011001U, 0x09901100U, 0x08201200U, 0x98B11301U, 0x0B401400U, 0x9BD11501U, 0x9A611601U, 0x0AF01700U,
    0x0D801800U, 0x9D111901U, 0x9CA11A01U, 0x0C301B00U, 0x9FC11C01U, 0x0F501D00U, 0x0EE01E00U, 0x9E711F01U,
    0x82012001U, 0x12902100U, 0x13202200U, 0x83B12301U, 0x10402400U, 0x80D12501U, 0x81612601U, 0x11F02700U,
    0x16802800U, 0x86112901U, 0x87A12A01U, 0x17302B00U, 0x84C12C01U, 0x14502D00U, 0x15E02E00U, 0x85712F01U,
    0x1B003000U, 0x8B913101U, 0x8A213201U, 0x1AB03300U, 0x89413401U, 0x19D03500U, 0x18603600U, 0x88F13701U,
    0x8F813801U, 0x1F103900U, 0x1EA03A00U, 0x8E313B01U, 0x1DC03C00U, 0x8D513D01U, 0x8CE13E01U, 0x1C703F00U,
    0xB4014001U, 0x24904100U, 0x25204200U, 0xB5B14301U, 0x26404400U, 0xB6D14501U, 0xB7614601U, 0x27F04700U,
    0x20804800U, 0xB0114901U, 0xB1A14A01U, 0x21304B00U, 0xB2C14C01U, 0x22504D00U, 0x23E04E00U, 0xB3714F01U,
    0x2D005000U, 0xBD915101U, 0xBC215201U, 0x2CB05300U, 0xBF415401U, 0x2FD05500U, 0x2E605600U, 0xBEF15701U,
    0xB9815801U, 0x29105900U, 0x28A05A00U, 0xB8315B01U, 0x2BC05C00U, 0xBB515D01U, 0xBAE15E01U, 0x2A705F00U,
    0x36006000U, 0xA6916101U, 0xA7216201U, 0x37B06300U, 0xA4416401U, 0x34D06500U, 0x35606600U, 0xA5F16701U,
    0xA2816801U, 0x32106900U, 0x33A06A00U, 0xA3316B01U, 0x30C06C00U, 0xA0516D01U, 0xA1E16E01U, 0x31706F00U,
    0xAF017001U, 0x3F907100U, 0x3E207200U, 0xAEB17301U, 0x3D407400U, 0xADD17501U, 0xAC617601U, 0x3CF07700U,
    0x3B807800U, 0xAB117901U, 0xAAA17A01U, 0x3A307B00U, 0xA9C17C01U, 0x39507D00U, 0x38E07E00U, 0xA8717F01U,
    0xD8018001U, 0x48908100U, 0x49208200U, 0xD9B18301U, 0x4A408400U, 0xDAD18501U, 0xDB618601U, 0x4BF08700U,
    0x4C808800U, 0xDC118901U, 0xDDA18A01U, 0x4D308B00U, 0xDEC18C01U, 0x4E508D00U, 0x4FE08E00U, 0xDF718F01U,
    0x41009000U, 0xD1919101U, 0xD0219201U, 0x40B09300U, 0xD3419401U, 0x43D09500U, 0x42609600U, 0xD2F19701U,
    0xD5819801U, 0x45109900U, 0x44A09A00U, 0xD4319B01U, 0x47C09C00U, 0xD7519D01U, 0xD6E19E01U, 0x46709F00U,
    0x5A00A000U, 0xCA91A101U, 0xCB21A201U, 0x5BB0A300U, 0xC841A401U, 0x58D0A500U, 0x5960A600U, 0xC9F1A701U,
    0xCE81A801U, 0x5E10A900U, 0x5FA0AA00U, 0xCF31AB01U, 0x5CC0AC00U, 0xCC51AD01U, 0xCDE1AE01U, 0x5D70AF00U,
    0xC301B001U, 0x5390B100U, 0x5220B200U, 0xC2B1B301U, 0x5140B400U, 0xC1D1B501U, 0xC061B601U, 0x50F0B700U,
    0x5780B800U, 0xC711B901U, 0xC6A1BA01U, 0x5630BB00U, 0xC5C1BC01U, 0x5550BD00U, 0x54E0BE00U, 0xC471BF01U,
    0x6C00C000U, 0xFC91C101U, 0xFD21C201U, 0x6DB0C300U, 0xFE41C401U, 0x6ED0C500U, 0x6F60C600U, 0xFFF1C701U,
    0xF881C801U, 0x6810C900U, 0x69A0CA00U, 0xF931CB01U, 0x6AC0CC00U, 0xFA51CD01U, 0xFBE1CE01U, 0x6B70CF00U,
    0xF501D001U, 0x6590D100U, 0x6420D200U, 0xF4B1D301U, 0x6740D400U, 0xF7D1D501U, 0xF661D601U, 0x66F0D700U,
    0x6180D800U, 0xF111D901U, 0xF0A1DA01U, 0x6030DB00U, 0xF3C1DC01U, 0x6350DD00U, 0x62E0DE00U, 0xF271DF01U,
    0xEE01E001U, 0x7E90E100U, 0x7F20E200U, 0xEFB1E301U, 0x7C40E400U, 0xECD1E501U, 0xED61E601U, 0x7DF0E700U,
    0x7A80E800U, 0xEA11E901U, 0xEBA1EA01U, 0x7B30EB00U, 0xE8C1EC01U, 0x7850ED00U, 0x79E0EE00U, 0xE971EF01U,
    0x7700F000U, 0xE791F101U, 0xE621F201U, 0x76B0F300U, 0xE541F401U, 0x75D0F500U, 0x7460F600U, 0xE4F1F701U,
    0xE381F801U, 0x7310F900U, 0x72A0FA00U, 0xE231FB01U, 0x71C0FC00U, 0xE151FD01U, 0xE0E1FE01U, 0x7070FF00U,
};

/* Precomputed GF(2^8) division by (1 + alpha), i.e. x * 0xF4 mod x^8+x^4+x^3+x^2+1 (ECMA-130 RSPC). */
static const uint8_t s_div_one_alpha[256] = {
    0x00U, 0xF4U, 0xF5U, 0x01U, 0xF7U, 0x03U, 0x02U, 0xF6U, 0xF3U, 0x07U, 0x06U, 0xF2U, 0x04U, 0xF0U, 0xF1U, 0x05U,
    0xFBU, 0x0FU, 0x0EU, 0xFAU, 0x0CU, 0xF8U, 0xF9U, 0x0DU, 0x08U, 0xFCU, 0xFDU, 0x09U, 0xFFU, 0x0BU, 0x0AU, 0xFEU,
    0xEBU, 0x1FU, 0x1EU, 0xEAU, 0x1CU, 0xE8U, 0xE9U, 0x1DU, 0x18U, 0xECU, 0xEDU, 0x19U, 0xEFU, 0x1BU, 0x1AU, 0xEEU,
    0x10U, 0xE4U, 0xE5U, 0x11U, 0xE7U, 0x13U, 0x12U, 0xE6U, 0xE3U, 0x17U, 0x16U, 0xE2U, 0x14U, 0xE0U, 0xE1U, 0x15U,
    0xCBU, 0x3FU, 0x3EU, 0xCAU, 0x3CU, 0xC8U, 0xC9U, 0x3DU, 0x38U, 0xCCU, 0xCDU, 0x39U, 0xCFU, 0x3BU, 0x3AU, 0xCEU,
    0x30U, 0xC4U, 0xC5U, 0x31U, 0xC7U, 0x33U, 0x32U, 0xC6U, 0xC3U, 0x37U, 0x36U, 0xC2U, 0x34U, 0xC0U, 0xC1U, 0x35U,
    0x20U, 0xD4U, 0xD5U, 0x21U, 0xD7U, 0x23U, 0x22U, 0xD6U, 0xD3U, 0x27U, 0x26U, 0xD2U, 0x24U, 0xD0U, 0xD1U, 0x25U,
    0xDBU, 0x2FU, 0x2EU, 0xDAU, 0x2CU, 0xD8U, 0xD9U, 0x2DU, 0x28U, 0xDCU, 0xDDU, 0x29U, 0xDFU, 0x2BU, 0x2AU, 0xDEU,
    0x8BU, 0x7FU, 0x7EU, 0x8AU, 0x7CU, 0x88U, 0x89U, 0x7DU, 0x78U, 0x8CU, 0x8DU, 0x79U, 0x8FU, 0x7BU, 0x7AU, 0x8EU,
    0x70U, 0x84U, 0x85U, 0x71U, 0x87U, 0x73U, 0x72U, 0x86U, 0x83U, 0x77U, 0x76U, 0x82U, 0x74U, 0x80U, 0x81U, 0x75U,
    0x60U, 0x94U, 0x95U, 0x61U, 0x97U, 0x63U, 0x62U, 0x96U, 0x93U, 0x67U, 0x66U, 0x92U, 0x64U, 0x90U, 0x91U, 0x65U,
    0x9BU, 0x6FU, 0x6EU, 0x9AU, 0x6CU, 0x98U, 0x99U, 0x6DU, 0x68U, 0x9CU, 0x9DU, 0x69U, 0x9FU, 0x6BU, 0x6AU, 0x9EU,
    0x40U, 0xB4U, 0xB5U, 0x41U, 0xB7U, 0x43U, 0x42U, 0xB6U, 0xB3U, 0x47U, 0x46U, 0xB2U, 0x44U, 0xB0U, 0xB1U, 0x45U,
    0xBBU, 0x4FU, 0x4EU, 0xBAU, 0x4CU, 0xB8U, 0xB9U, 0x4DU, 0x48U, 0xBCU, 0xBDU, 0x49U, 0xBFU, 0x4BU, 0x4AU, 0xBEU,
    0xABU, 0x5FU, 0x5EU, 0xAAU, 0x5CU, 0xA8U, 0xA9U, 0x5DU, 0x58U, 0xACU, 0xADU, 0x59U, 0xAFU, 0x5BU, 0x5AU, 0xAEU,
    0x50U, 0xA4U, 0xA5U, 0x51U, 0xA7U, 0x53U, 0x52U, 0xA6U, 0xA3U, 0x57U, 0x56U, 0xA2U, 0x54U, 0xA0U, 0xA1U, 0x55U,
};

uint8_t td_cd_bcd(uint8_t v)
{
    return (uint8_t)(((v / 10U) << 4) | (v % 10U));
}

/* Valid for every CD address (below 99:59:74); DVD media never use MSF sector addresses. */
void td_cd_lba_to_msf(uint32_t lba, uint8_t *m, uint8_t *s, uint8_t *f)
{
    uint32_t a = lba + TD_CD_PREGAP;
    *m = (uint8_t)(a / (60U * 75U));
    *s = (uint8_t)((a / 75U) % 60U);
    *f = (uint8_t)(a % 75U);
}

int32_t td_cd_msf_to_lba(uint8_t m, uint8_t s, uint8_t f)
{
    return ((int32_t)m * 60 + (int32_t)s) * 75 + (int32_t)f - (int32_t)TD_CD_PREGAP;
}

uint32_t td_cd_edc(const uint8_t *p, size_t n)
{
    uint32_t edc = 0;
    while (n--) {
        edc = (edc >> 8) ^ s_edc_table[(edc ^ *p++) & 0xFFU];
    }
    return edc;
}

/* GF(2^8) with the field polynomial x^8+x^4+x^3+x^2+1 (0x11D); alpha = x. */
static inline uint8_t mul_alpha(uint8_t x)
{
    return (uint8_t)((x << 1) ^ ((x & 0x80U) ? 0x1DU : 0x00U));
}

/* RSPC over the 2340 bytes from sector offset 12: 1170 16-bit words, word n = bytes 2n and 2n+1, the two
 * bytes coded separately. P: 43 columns of 26 words (24 data rows, 2 parity rows), word 43*row + column.
 * Q: 26 diagonals of 45 words, data word (44*m + 43*diagonal) mod 1118, parity words 1118 + diagonal and
 * 1144 + diagonal; Q covers the P parity. A codeword c_0..c_{N+1} (N data symbols) satisfies sum c_i = 0 and
 * sum alpha^(N+1-i) c_i = 0. With A = sum d_i and B = sum alpha^(N+1-i) d_i that gives the parity
 * p = (A + B) / (1 + alpha) and q = A + p. h is Horner's sum d_i alpha^(N-1-i), so B = alpha^2 h. */
static inline void parity_pair(uint8_t a, uint8_t h, uint8_t *p, uint8_t *q)
{
    uint8_t b = mul_alpha(mul_alpha(h));
    *p = s_div_one_alpha[(uint8_t)(a ^ b)];
    *q = (uint8_t)(a ^ *p);
}

static void ecc_p(uint8_t *w)
{
    /* Row-major sweep: the 86 byte lanes of a row (43 columns x 2 planes) are independent, so their XOR and Horner
     * chains run in parallel; each lane still takes rows 0..23 in order. Lane 2*col + plane is byte 2*col + plane
     * of a row. */
    uint8_t a[86], h[86];
    memset(a, 0, sizeof(a));
    memset(h, 0, sizeof(h));
    for (unsigned row = 0; row < 24U; row++) {
        const uint8_t *r = &w[86U * row];
        for (unsigned j = 0; j < 86U; j++) {
            uint8_t d = r[j];
            a[j] ^= d;
            h[j] = (uint8_t)(mul_alpha(h[j]) ^ d);
        }
    }
    for (unsigned col = 0; col < 43U; col++) {
        for (unsigned plane = 0; plane < 2U; plane++) {
            parity_pair(a[2U * col + plane], h[2U * col + plane], &w[2U * (43U * 24U + col) + plane],
                        &w[2U * (43U * 25U + col) + plane]);
        }
    }
}

static void ecc_q(uint8_t *w)
{
    /* Word (44*m + 43*diag) mod 1118 for m = 0..42: the 52 lanes (26 diagonals x 2 planes) run in parallel, each
     * taking its 43 words in m order. The index is stepped incrementally: no division, one wrap per step. */
    uint8_t a[52], h[52];
    memset(a, 0, sizeof(a));
    memset(h, 0, sizeof(h));
    unsigned start = 0;  /* 44 * m mod 1118 */
    for (unsigned m = 0; m < 43U; m++) {
        unsigned idx = start;
        for (unsigned diag = 0; diag < 26U; diag++) {
            uint8_t d0 = w[2U * idx];
            uint8_t d1 = w[2U * idx + 1U];
            a[2U * diag] ^= d0;
            h[2U * diag] = (uint8_t)(mul_alpha(h[2U * diag]) ^ d0);
            a[2U * diag + 1U] ^= d1;
            h[2U * diag + 1U] = (uint8_t)(mul_alpha(h[2U * diag + 1U]) ^ d1);
            idx += 43U;
            if (idx >= 1118U) {
                idx -= 1118U;
            }
        }
        start += 44U;
        if (start >= 1118U) {
            start -= 1118U;
        }
    }
    for (unsigned diag = 0; diag < 26U; diag++) {
        for (unsigned plane = 0; plane < 2U; plane++) {
            parity_pair(a[2U * diag + plane], h[2U * diag + plane], &w[2U * (1118U + diag) + plane],
                        &w[2U * (1144U + diag) + plane]);
        }
    }
}

static void sync_header(uint32_t lba, uint8_t out[16])
{
    uint8_t m, s, f;
    out[0] = 0x00U;
    memset(&out[1], 0xFF, 10);
    out[11] = 0x00U;
    td_cd_lba_to_msf(lba, &m, &s, &f);
    out[12] = td_cd_bcd(m);
    out[13] = td_cd_bcd(s);
    out[14] = td_cd_bcd(f);
    out[15] = 0x01U;  /* Mode 1 */
}

void td_cd_mode1(uint32_t lba, const uint8_t user[TD_CD_USER_BYTES], uint8_t out[TD_CD_FRAME_BYTES])
{
    sync_header(lba, out);
    memcpy(&out[16], user, TD_CD_USER_BYTES);
    uint32_t edc = td_cd_edc(out, 2064U);
    out[2064] = (uint8_t)edc;
    out[2065] = (uint8_t)(edc >> 8);
    out[2066] = (uint8_t)(edc >> 16);
    out[2067] = (uint8_t)(edc >> 24);
    memset(&out[2068], 0, 8);
    ecc_p(&out[12]);
    ecc_q(&out[12]);
}

/* CRC-16, generator x^16+x^12+x^5+1, most significant bit first, initial 0. */
static uint16_t crc16(const uint8_t *p, size_t n)
{
    uint16_t c = 0;
    while (n--) {
        c ^= (uint16_t)(*p++ << 8);
        for (unsigned k = 0; k < 8U; k++) {
            c = (c & 0x8000U) ? (uint16_t)((c << 1) ^ 0x1021U) : (uint16_t)(c << 1);
        }
    }
    return c;
}

void td_cd_subq(const td_cd_track_t *t, uint32_t lba, uint8_t q[TD_CD_SUBQ_BYTES])
{
    uint32_t rel = lba - t->start;  /* frames since index 1 of the track */
    uint8_t m, s, f;
    q[0] = (uint8_t)((t->control << 4) | 0x01U);  /* CONTROL, ADR 1 (current position) */
    q[1] = td_cd_bcd(t->number);
    q[2] = 0x01U;                                 /* index 1 */
    q[3] = td_cd_bcd((uint8_t)(rel / (60U * 75U)));
    q[4] = td_cd_bcd((uint8_t)((rel / 75U) % 60U));
    q[5] = td_cd_bcd((uint8_t)(rel % 75U));
    q[6] = 0x00U;
    td_cd_lba_to_msf(lba, &m, &s, &f);
    q[7] = td_cd_bcd(m);
    q[8] = td_cd_bcd(s);
    q[9] = td_cd_bcd(f);
    uint16_t crc = (uint16_t)~crc16(q, 10U);
    q[10] = (uint8_t)(crc >> 8);
    q[11] = (uint8_t)crc;
}

void td_cd_sub_raw(const uint8_t q[TD_CD_SUBQ_BYTES], bool p, uint8_t out[TD_CD_SUB_BYTES])
{
    for (unsigned i = 0; i < TD_CD_SUB_BYTES; i++) {
        uint8_t bit = (uint8_t)((q[i >> 3] >> (7U - (i & 7U))) & 1U);
        out[i] = (uint8_t)((p ? 0x80U : 0x00U) | (bit << 6));
    }
}

static void subq_formatted(const td_cd_track_t *t, uint32_t lba, uint8_t q[TD_CD_SUBQ_BYTES])
{
    /* MMC-5 Table 363: Formatted Q uses binary (not BCD) Track, Index, Min, Sec, Frame, AMin, ASec, AFrame. */
    uint32_t rel = lba - t->start;
    uint8_t m, s, f;
    q[0] = (uint8_t)((t->control << 4) | 0x01U);  /* CONTROL, ADR 1 (current position) */
    q[1] = t->number;
    q[2] = 0x01U;                                 /* index 1 */
    q[3] = (uint8_t)(rel / (60U * 75U));
    q[4] = (uint8_t)((rel / 75U) % 60U);
    q[5] = (uint8_t)(rel % 75U);
    q[6] = 0x00U;
    td_cd_lba_to_msf(lba, &m, &s, &f);
    q[7] = m;
    q[8] = s;
    q[9] = f;
    uint16_t crc = (uint16_t)~crc16(q, 10U);
    q[10] = (uint8_t)(crc >> 8);
    q[11] = (uint8_t)crc;
}

td_cd_layout_result_t td_cd_layout(uint8_t cdb1, uint8_t cdb9, uint8_t cdb10, td_cd_layout_t *out)
{
    if ((cdb1 & 0xE1U) != 0 || (cdb9 & 0x01U) != 0 || (cdb10 & 0xF8U) != 0) {
        return TD_CD_LAYOUT_BAD_FIELD;
    }
    uint8_t expected = (uint8_t)((cdb1 >> 2) & 7U);
    if (expected > 5U) {
        return TD_CD_LAYOUT_BAD_FIELD;
    }
    if (expected != 0U && expected != 2U) {  /* CD-DA, Mode 2 formless, Mode 2 Form 1/2 */
        return TD_CD_LAYOUT_WRONG_MODE;
    }
    bool sync = (cdb9 & 0x80U) != 0, user = (cdb9 & 0x10U) != 0, edc = (cdb9 & 0x08U) != 0;
    bool header = ((cdb9 >> 5) & 1U) != 0;  /* codes 01b and 11b carry the header; 10b only a sub-header */
    uint8_t c2 = (uint8_t)((cdb9 >> 1) & 3U), sub = (uint8_t)(cdb10 & 7U);
    /* MMC-5 Table 359: sync requires header and user data (0xA0/0xE0 reserved); EDC/ECC requires user data. */
    if ((sync && (!header || !user)) || (edc && !user) || c2 == 3U ||
        (sub != 0U && sub != 1U && sub != 2U && sub != 4U)) {
        return TD_CD_LAYOUT_BAD_FIELD;
    }
    memset(out, 0, sizeof(*out));
    if (sync || header || user) {
        out->first = sync ? 0U : header ? 12U : 16U;
        out->last = edc ? 2352U : user ? 2064U : 16U;
    }
    out->edc_ecc = edc;
    out->c2_bytes = c2 == 1U ? 294U : c2 == 2U ? 296U : 0U;
    out->sub = sub;
    out->bytes = (uint16_t)(out->last - out->first + out->c2_bytes + (sub == 2U ? 16U : sub ? 96U : 0U));
    return TD_CD_LAYOUT_OK;
}

size_t td_cd_emit(const td_cd_layout_t *l, const td_cd_track_t *t, uint32_t lba,
                  const uint8_t user[TD_CD_USER_BYTES], uint8_t frame[TD_CD_FRAME_BYTES], uint8_t *out)
{
    uint8_t *o = out;
    if (l->last > l->first) {
        if (l->edc_ecc) {
            if (l->first == 0U && l->last == TD_CD_FRAME_BYTES) {
                td_cd_mode1(lba, user, o);
            } else {
                td_cd_mode1(lba, user, frame);
                memcpy(o, &frame[l->first], l->last - l->first);
            }
        } else {
            /* No EDC/ECC: only the 16 sync/header bytes are synthesized, the rest is the user data itself. */
            sync_header(lba, frame);
            uint16_t head_end = l->last < 16U ? l->last : 16U;
            if (l->first < head_end) {
                memcpy(o, &frame[l->first], head_end - l->first);
            }
            uint16_t user_from = l->first > 16U ? l->first : 16U;
            if (l->last > user_from) {
                memcpy(o + (user_from - l->first), &user[user_from - 16U], l->last - user_from);
            }
        }
        o += l->last - l->first;
    }
    memset(o, 0, l->c2_bytes);  /* no C2 errors: every error bit and the block error byte are zero */
    o += l->c2_bytes;
    if (l->sub) {
        if (l->sub == 1U) {
            uint8_t q[TD_CD_SUBQ_BYTES];
            td_cd_subq(t, lba, q);       /* ECMA-130 raw P-W uses BCD Q sub-channel */
            td_cd_sub_raw(q, false, o);  /* P is 0 inside a track after index 1 */
            o += TD_CD_SUB_BYTES;
        } else if (l->sub == 2U) {
            subq_formatted(t, lba, o);   /* MMC-5 Table 363: binary formatted Q + 4 zero bytes */
            memset(o + TD_CD_SUBQ_BYTES, 0, 16U - TD_CD_SUBQ_BYTES);
            o += 16U;
        } else {
            memset(o, 0, TD_CD_SUB_BYTES);  /* no R-W data on this disc */
            o += TD_CD_SUB_BYTES;
        }
    }
    return (size_t)(o - out);
}
