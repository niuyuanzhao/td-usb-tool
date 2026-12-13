/* The read-only DVD-ROM drive (MMC): every command answered for the disc in the tray, a CD-ROM or a DVD-ROM. */
#include "td_scsi_priv.h"

#define BUFFER_KB 8U  /* two 4 KiB transfer buffers */

static bool is_cd(const td_lun_state_t *l) { return l->disc.kind == TD_DISC_CD; }
static bool loaded(const td_lun_state_t *l) { return !l->tray_open && l->disc.kind != TD_DISC_NONE; }

bool td_scsi_mmc_not_ready(const td_lun_state_t *l, uint8_t *asc, uint8_t *ascq)
{
    *asc = 0x3A;  /* medium not present: 01h tray closed, 02h tray open */
    *ascq = l->tray_open ? 0x02U : 0x01U;
    return !loaded(l);
}

size_t td_scsi_mmc_mode_page(const td_lun_state_t *l, uint8_t page, bool changeable, uint8_t *out)
{
    size_t n;
    switch (page) {
    case 0x01: n = 12; break;  /* read error recovery (MMC-3) */
    case 0x0D: n = 8; break;   /* CD device parameters (MMC-3, SFF-8020i) */
    case 0x1A: n = 12; break;  /* power condition: no timers (SPC-3) */
    case 0x2A: n = 32; break;  /* MM capabilities and mechanical status (MMC-3) */
    default: return 0;
    }
    memset(out, 0, n);
    out[0] = page;
    out[1] = (uint8_t)(n - 2U);
    if (changeable) {  /* nothing can be changed */
        return n;
    }
    if (page == 0x0D) {
        put16(&out[4], 60);  /* S units per M */
        put16(&out[6], 75);  /* F units per S */
    } else if (page == 0x2A) {
        out[2] = 0x08;  /* reads DVD-ROM (and CD-ROM); writes nothing */
        out[5] = 0x7C;  /* UPC, ISRC, C2 pointers, R-W de-interleaved and corrected, R-W */
        out[6] = (uint8_t)(0x29U | (l->locked ? 0x02U : 0x00U));  /* tray, eject, lock, lock state */
        put16(&out[8], 1385U);  /* maximum read speed (constant 1x DVD drive max) */
        put16(&out[12], BUFFER_KB);
        put16(&out[14], l->read_kbps);
    }
    return n;
}

/* ---- GET CONFIGURATION ---- */

typedef struct {
    uint16_t code;
    uint8_t version;
    bool persistent, current;
    uint8_t len;
    uint8_t data[8];
} feature_t;

static size_t features(const td_lun_state_t *l, feature_t *f)
{
    bool cd = loaded(l) && is_cd(l), dvd = loaded(l) && !is_cd(l);
    size_t n = 0;
    f[n++] = (feature_t){0x0000, 0, true, true, 8, {0x00, 0x10, dvd, 0, 0x00, 0x08, cd, 0}};  /* profile list */
    f[n++] = (feature_t){0x0001, 2, true, true, 8, {0, 0, 0, 0x08, 0, 0, 0, 0}};              /* core: USB */
    f[n++] = (feature_t){0x0002, 1, true, true, 4, {0x02, 0, 0, 0}};      /* morphing: operational events */
    f[n++] = (feature_t){0x0003, 0, true, true, 4, {0x39, 0, 0, 0}};      /* removable: tray, load, eject, lock */
    f[n] = (feature_t){0x0010, 0, false, cd || dvd, 8, {0, 0, 0x08, 0x00, 0, (uint8_t)(dvd ? 16 : 1), 0x01, 0}};
    n++;                                                                  /* random readable, 2048-byte blocks */
    f[n++] = (feature_t){0x001E, 2, false, cd, 4, {0x02, 0, 0, 0}};       /* CD read: C2 flags */
    f[n++] = (feature_t){0x001F, 1, false, dvd, 4, {0, 0, 0, 0}};         /* DVD read */
    f[n++] = (feature_t){0x0100, 0, true, true, 0, {0}};                  /* power management */
    f[n++] = (feature_t){0x0107, 3, false, cd || dvd, 4, {0x08, 0, 0, 0}};  /* real-time streaming: v3, SCS */
    return n;
}

static int get_configuration(td_cmd_t *c)
{
    uint8_t rt = c->cdb[1] & 0x03U;
    if (rt == 3U) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    uint16_t start = be16(&c->cdb[2]);
    const td_lun_state_t *l = c->l;
    feature_t f[12];
    size_t count = features(l, f);
    uint8_t *b = c->buf;
    memset(b, 0, 8);
    put16(&b[6], !loaded(l) ? 0x0000U : is_cd(l) ? 0x0008U : 0x0010U);  /* current profile */
    size_t len = 8;
    for (size_t i = 0; i < count; i++) {
        if ((rt == 2U && f[i].code != start) || f[i].code < start || (rt == 1U && !f[i].current)) {
            continue;
        }
        put16(&b[len], f[i].code);
        b[len + 2] = (uint8_t)((f[i].version << 2) | (f[i].persistent ? 0x02U : 0) | (f[i].current ? 0x01U : 0));
        b[len + 3] = f[i].len;
        memcpy(&b[len + 4], f[i].data, f[i].len);
        len += 4U + f[i].len;
    }
    put32(b, (uint32_t)(len - 4U));
    return td_scsi_reply(c, (uint32_t)len, be16(&c->cdb[7]));
}

/* ---- GET EVENT STATUS NOTIFICATION (polled) ---- */

#define CLASS_OPERATIONAL 1U
#define CLASS_POWER       2U
#define CLASS_MEDIA       4U

static int event_status(td_cmd_t *c)
{
    if (!(c->cdb[1] & 0x01U)) {  /* asynchronous notification is not offered */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    td_lun_state_t *l = c->l;
    const uint8_t supported = (1U << CLASS_OPERATIONAL) | (1U << CLASS_POWER) | (1U << CLASS_MEDIA);
    uint8_t requested = c->cdb[4] & supported;
    uint8_t *b = c->buf;
    memset(b, 0, 8);
    b[3] = supported;
    uint16_t alloc = be16(&c->cdb[7]);
    if (!requested) {
        put16(b, 2);
        b[2] = 0x80U;  /* no event available */
        return td_scsi_reply(c, 4, alloc);
    }
    bool pending[8] = {false};
    pending[CLASS_POWER] = l->power_event != 0;
    pending[CLASS_MEDIA] = l->media_event != 0;
    uint8_t cls = 0;
    for (uint8_t k = 1; k < 8 && !cls; k++) {  /* the lowest class with an event, else the lowest asked for */
        if ((requested & (1U << k)) && pending[k]) { cls = k; }
    }
    for (uint8_t k = 1; k < 8 && !cls; k++) {
        if (requested & (1U << k)) { cls = k; }
    }
    put16(b, 6);
    b[2] = cls;
    if (cls == CLASS_POWER) {
        b[4] = l->power_event;
        b[5] = l->power;
        if (alloc >= 5U) {
            l->power_event = 0;
        }
    } else if (cls == CLASS_MEDIA) {
        b[4] = l->media_event;
        b[5] = (uint8_t)((loaded(l) ? 0x02U : 0x00U) | (l->tray_open ? 0x01U : 0x00U));
        if (alloc >= 5U) {
            l->media_event = 0;
        }
    }  /* operational change: no change, the drive is available */
    return td_scsi_reply(c, 8, alloc);
}

static int mechanism_status(td_cmd_t *c)
{
    uint8_t *b = c->buf;
    memset(b, 0, 8);
    b[1] = c->l->tray_open ? 0x10U : 0x00U;  /* mechanism idle, door open */
    put24(&b[2], c->l->last_lba);
    return td_scsi_reply(c, 8, be16(&c->cdb[8]));
}

/* ---- READ TOC/PMA/ATIP ---- */

static void put_addr(uint8_t out[4], uint32_t lba, bool msf)
{
    if (!msf) {
        put32(out, lba);
        return;
    }
    out[0] = 0;
    /* MMC-5 §6.26.2.2: binary MSF in READ TOC clamps at FF:3B:4A (255:59:74). */
    if ((uint64_t)lba + TD_CD_PREGAP >= 256ULL * 60U * 75U) {
        out[1] = 0xFFU;
        out[2] = 59U;
        out[3] = 74U;
        return;
    }
    uint32_t a = lba + TD_CD_PREGAP;
    out[1] = (uint8_t)(a / (60U * 75U));
    out[2] = (uint8_t)((a / 75U) % 60U);
    out[3] = (uint8_t)(a % 75U);
}

static int read_toc(td_cmd_t *c)
{
    const td_lun_state_t *l = c->l;
    bool msf = (c->cdb[1] & 0x02U) != 0;
    uint8_t format = c->cdb[2] & 0x0FU, track = c->cdb[6];
    if (format == 0 && (c->cdb[9] & 0xC0U)) {
        format = (uint8_t)(c->cdb[9] >> 6);  /* SFF-8020i format field in the control byte */
    }
    uint8_t *b = c->buf;
    size_t len = 4;
    memset(b, 0, 64);
    if (format == 0U) {  /* track descriptors from `track`, then the lead-out */
        if (track > 1U && track != 0xAAU) {
            return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
        }
        b[2] = 1;
        b[3] = 1;
        if (track <= 1U) {
            b[len + 1] = 0x14;  /* ADR 1, CONTROL 4: data track */
            b[len + 2] = 1;
            put_addr(&b[len + 4], 0, msf);
            len += 8;
        }
        b[len + 1] = 0x14;
        b[len + 2] = 0xAA;
        put_addr(&b[len + 4], l->disc.blocks, msf);
        len += 8;
    } else if (format == 1U) {  /* session information: one complete session */
        b[2] = 1;
        b[3] = 1;
        b[len + 1] = 0x14;
        b[len + 2] = 1;
        put_addr(&b[len + 4], 0, msf);
        len += 8;
    } else if (format == 2U && is_cd(l) && track <= 1U) {
        /* Full TOC of session 1 as the lead-in Q codes carry it: A0 first track and disc type (CD-ROM),
         * A1 last track, A2 lead-out start, then track 1. Addresses are binary MSF. */
        uint8_t lead_out[3];
        td_cd_lba_to_msf(l->disc.blocks, &lead_out[0], &lead_out[1], &lead_out[2]);
        const uint8_t points[4][4] = {
            {0xA0, 1, 0x00, 0}, {0xA1, 1, 0, 0}, {0xA2, lead_out[0], lead_out[1], lead_out[2]}, {0x01, 0, 2, 0},
        };
        b[2] = 1;
        b[3] = 1;
        for (unsigned i = 0; i < 4; i++) {
            uint8_t *d = &b[len];
            d[0] = 1;     /* session */
            d[1] = 0x14;  /* ADR 1, CONTROL 4 */
            d[3] = points[i][0];
            d[8] = points[i][1];
            d[9] = points[i][2];
            d[10] = points[i][3];
            len += 11;
        }
    } else {  /* PMA and ATIP exist only on recordable CDs; this drive reports no CD-TEXT */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    put16(b, (uint32_t)(len - 2U));
    return td_scsi_reply(c, (uint32_t)len, be16(&c->cdb[7]));
}

/* ---- disc and track information: a pressed, finalized single-session disc with one data track ---- */

static int read_disc_information(td_cmd_t *c)
{
    if (c->cdb[1] & 0x07U) {  /* track / POW resources describe recordable media only */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    uint8_t *b = c->buf;
    memset(b, 0, 34);
    put16(b, 32);
    b[2] = 0x0E;  /* not erasable, last session complete, disc complete */
    b[3] = 1;     /* first track */
    b[4] = 1;     /* sessions */
    b[5] = 1;     /* first track in last session */
    b[6] = 1;     /* last track in last session */
    b[8] = 0x00;  /* disc type: CD-DA or CD-ROM (00h for other media too) */
    put32(&b[16], 0xFFFFFFFFU);  /* complete disc: no next lead-in */
    put32(&b[20], 0xFFFFFFFFU);  /* and no possible lead-out */
    return td_scsi_reply(c, 34, be16(&c->cdb[7]));
}

static int read_track_information(td_cmd_t *c)
{
    const td_lun_state_t *l = c->l;
    uint8_t type = c->cdb[1] & 0x03U;
    uint32_t number = be32(&c->cdb[2]);
    bool ok = (type == 0U && number < l->disc.blocks) || (type == 1U && number == 1U) || (type == 2U && number == 1U);
    if (!ok) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    uint8_t *b = c->buf;
    memset(b, 0, 36);
    put16(b, 34);
    b[2] = 1;     /* track */
    b[3] = 1;     /* session */
    b[5] = 0x04;  /* track mode: data, recorded uninterrupted */
    b[6] = 0x01;  /* data mode 1 */
    put32(&b[20], is_cd(l) ? 0U : 16U);  /* blocking factor: one DVD ECC block */
    put32(&b[24], l->disc.blocks);       /* track size */
    return td_scsi_reply(c, 36, be16(&c->cdb[7]));
}

/* ---- READ DVD STRUCTURE ---- */

static int read_dvd_structure(td_cmd_t *c)
{
    const td_lun_state_t *l = c->l;
    if ((c->cdb[1] & 0x0FU) != 0) {  /* media type BD: this is a DVD-ROM drive */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    if (is_cd(l)) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x30, 0x02);  /* cannot read medium: incompatible format */
    }
    uint8_t format = c->cdb[7], layer = c->cdb[6];
    uint32_t alloc = be16(&c->cdb[8]);
    uint8_t *b = c->buf;
    if (format != 0xFFU && format != 0x04U && format != 0x05U && layer >= l->disc.layers) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    if (format == 0x00U || format == 0x04U) {  /* physical format / disc manufacturing information */
        if (c->bufsize < 2052U) {
            return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
        }
        memset(b, 0, 2052);
        put16(b, 2050);
        if (format == 0x00U) {
            bool dual = l->disc.layers == 2;
            b[4] = 0x01;  /* DVD-ROM, part version 1 */
            b[5] = 0x02;  /* 120 mm, maximum rate 10.08 Mbit/s */
            b[6] = (uint8_t)((dual ? 0x20U : 0x00U) | (dual ? 0x10U : 0x00U) | 0x01U);  /* layers, OTP, embossed */
            b[7] = dual ? 0x10U : 0x00U;  /* linear density 0.293 / 0.267 um per bit, 0.74 um track pitch */
            put24(&b[9], TD_DISC_DVD_START_PSN);
            put24(&b[13], td_disc_end_psn(&l->disc));
            if (dual) {  /* ECMA-267 §29.2.1 / MMC-5 Table 384: zero for single-layer DVD-5 */
                put24(&b[17], td_disc_end_psn_layer0(&l->disc));
            }
        }
        return td_scsi_reply(c, 2052, alloc);
    }
    if (format == 0x01U || format == 0x05U) {  /* copyright: no protection, every region / sector not protected */
        if (format == 0x05U && be32(&c->cdb[2]) >= l->disc.blocks) {
            return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x21, 0x00);
        }
        memset(b, 0, 8);
        put16(b, 6);
        return td_scsi_reply(c, 8, alloc);
    }
    if (format == 0xFFU) {  /* the structures this disc offers (MMC-5 Table 422: total length incl. 4-byte header) */
        static const uint8_t formats[] = {0x00U, 0x01U, 0x04U, 0x05U, 0xFFU};
        static const uint16_t lens[] = {2052U, 8U, 2052U, 8U, 24U};
        size_t n = sizeof(lens) / sizeof(lens[0]);
        memset(b, 0, 4 + 4 * n);
        put16(b, (uint32_t)(2 + 4 * n));
        for (size_t i = 0; i < n; i++) {
            b[4 + 4 * i] = formats[i];
            b[5 + 4 * i] = 0x40;  /* readable (RDS), not sendable */
            put16(&b[6 + 4 * i], lens[i]);
        }
        return td_scsi_reply(c, (uint32_t)(4 + 4 * n), alloc);
    }
    return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);  /* disc key, BCA, ...: not on this disc */
}

/* REPORT KEY: only the region playback state; the drive has no CSS and enforces no region (RPC Phase I). */
static int report_key(td_cmd_t *c)
{
    if (c->cdb[7] != 0 || (c->cdb[10] & 0x3FU) != 0x08U) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    uint8_t *b = c->buf;
    memset(b, 0, 8);
    put16(b, 6);
    b[4] = (4U << 3) | 5U;  /* no region set, 4 vendor resets, 5 user changes left */
    b[5] = 0xFF;            /* region mask */
    b[6] = 0x00;            /* RPC scheme: none enforced */
    return td_scsi_reply(c, 8, be16(&c->cdb[8]));
}

static int get_performance(td_cmd_t *c)
{
    const td_lun_state_t *l = c->l;
    uint8_t type = c->cdb[10];
    bool write = (c->cdb[1] & 0x04U) != 0;
    uint16_t most = be16(&c->cdb[8]);
    if (type != 0x00U && type != 0x03U) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    uint8_t *b = c->buf;
    memset(b, 0, 24);
    size_t len = 8;
    if (type == 0x00U && !write && most) {  /* one nominal read descriptor over the whole disc */
        put32(&b[8], 0);
        put32(&b[12], l->read_kbps);
        put32(&b[16], l->disc.blocks - 1U);
        put32(&b[20], l->read_kbps);
        len += 16;
    }  /* write performance and write speeds: none, this drive does not write */
    if (write) {
        b[4] = 0x02;
    }
    put32(b, (uint32_t)(len - 4U));
    return td_scsi_reply(c, (uint32_t)len, (uint32_t)8 + 16U * most);
}

static int set_streaming(td_cmd_t *c)
{
    if (c->cdb[8] != 0x00U) {  /* only a performance descriptor */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    return td_scsi_param_out(c, be16(&c->cdb[9]));
}

static int set_cd_speed(td_cmd_t *c)
{
    uint16_t want = be16(&c->cdb[2]);
    c->l->read_kbps = want == 0xFFFFU || want > 1385U ? 1385U : want < 176U ? 176U : want;  /* 1x CD .. 1x DVD */
    return TD_SCSI_GOOD;
}

/* ---- CD-only commands ---- */

static int read_header(td_cmd_t *c)
{
    uint32_t lba = be32(&c->cdb[2]);
    if (!is_cd(c->l)) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x30, 0x02);
    }
    if (lba >= c->l->disc.blocks) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x21, 0x00);
    }
    uint8_t *b = c->buf;
    memset(b, 0, 8);
    b[0] = 0x01;  /* Mode 1 */
    put_addr(&b[4], lba, (c->cdb[1] & 0x02U) != 0);
    return td_scsi_reply(c, 8, be16(&c->cdb[7]));
}

static int read_sub_channel(td_cmd_t *c)
{
    const td_lun_state_t *l = c->l;
    if (!is_cd(l)) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x30, 0x02);
    }
    bool msf = (c->cdb[1] & 0x02U) != 0, subq = (c->cdb[2] & 0x40U) != 0;
    uint8_t format = c->cdb[3], track = c->cdb[6];
    if (subq && (format < 1U || format > 3U || (format == 3U && track != 1U))) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    uint8_t *b = c->buf;
    memset(b, 0, 24);
    b[1] = 0x15;  /* audio status: no current audio status to return */
    size_t len = 4;
    if (subq) {
        uint8_t *d = &b[4];
        d[0] = format;
        if (format == 1U) {  /* current position: the last block read */
            d[1] = 0x14;
            d[2] = 1;
            d[3] = 1;
            put_addr(&d[4], l->last_lba, msf);
            if (msf) {  /* track-relative time has no pre-gap offset */
                uint32_t rel = l->last_lba;
                d[8] = 0;
                d[9] = (uint8_t)(rel / 4500U);
                d[10] = (uint8_t)((rel / 75U) % 60U);
                d[11] = (uint8_t)(rel % 75U);
            } else {
                put32(&d[8], l->last_lba);
            }
            len += 12;
        } else {  /* media catalogue number / ISRC: none recorded (MCVal / TCVal 0) */
            if (format == 3U) {
                d[1] = 0x14;
                d[2] = 1;
            }
            len += 20;
        }
    }
    put16(&b[2], (uint32_t)(len - 4U));
    return td_scsi_reply(c, (uint32_t)len, be16(&c->cdb[7]));
}

static int read_cd_blocks(td_cmd_t *c, int64_t lba, int64_t count)
{
    const td_lun_state_t *l = c->l;
    if (!is_cd(l)) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x30, 0x02);
    }
    td_cd_layout_t layout;
    td_cd_layout_result_t r = td_cd_layout(c->cdb[1], c->cdb[9], c->cdb[10], &layout);
    if (r == TD_CD_LAYOUT_WRONG_MODE) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x64, 0x00);  /* illegal mode for this track */
    }
    if (r != TD_CD_LAYOUT_OK) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    if (lba < 0 || count < 0 || lba + count > (int64_t)l->disc.blocks) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x21, 0x00);
    }
    if (count == 0 || layout.bytes == 0) {
        return TD_SCSI_GOOD;
    }
    int status = td_scsi_read_plan(c, (uint32_t)lba, (uint32_t)count, layout.bytes);
    if (status == TD_SCSI_GOOD) {
        c->plan->cd = true;
        c->plan->layout = layout;
    }
    return status;
}

static int read_cd(td_cmd_t *c)
{
    return read_cd_blocks(c, (int32_t)be32(&c->cdb[2]), be24(&c->cdb[6]));
}

static int read_cd_msf(td_cmd_t *c)
{
    if (c->cdb[4] >= 60U || c->cdb[5] >= 75U || c->cdb[7] >= 60U || c->cdb[8] >= 75U) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    int32_t start = td_cd_msf_to_lba(c->cdb[3], c->cdb[4], c->cdb[5]);
    int32_t end = td_cd_msf_to_lba(c->cdb[6], c->cdb[7], c->cdb[8]);  /* first block not transferred */
    if (end < start) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    return read_cd_blocks(c, start, (int64_t)end - start);
}

static int seek10(td_cmd_t *c)
{
    uint32_t lba = be32(&c->cdb[2]);
    if (lba >= c->l->disc.blocks) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x21, 0x00);
    }
    c->l->last_lba = lba;
    return TD_SCSI_GOOD;
}

/* Hot opcodes first to minimize linear scan cost on the data path. */
const td_cmd_entry_t td_scsi_mmc_table[] = {
    {0x28, CMD_MEDIUM, td_scsi_read},
    {0x2A, CMD_MEDIUM, td_scsi_write_protected},
    {0x00, CMD_MEDIUM, td_scsi_test_unit_ready},
    {0x03, CMD_NO_UA, td_scsi_request_sense},
    {0xA8, CMD_MEDIUM, td_scsi_read},
    {0x08, CMD_MEDIUM, td_scsi_read},
    {0x0A, CMD_MEDIUM, td_scsi_write_protected},
    {0x12, CMD_NO_UA, td_scsi_inquiry},
    {0x15, 0, td_scsi_mode_select},
    {0x1A, 0, td_scsi_mode_sense},
    {0x1B, 0, td_scsi_start_stop},
    {0x1D, 0, td_scsi_send_diagnostic},
    {0x1E, 0, td_scsi_prevent_allow},
    {0x23, 0, td_scsi_read_format_capacities},
    {0x25, CMD_MEDIUM, td_scsi_read_capacity10},
    {0x2B, CMD_MEDIUM, seek10},
    {0x2F, CMD_MEDIUM, td_scsi_verify},
    {0x35, CMD_MEDIUM, td_scsi_sync_cache},
    {0x42, CMD_MEDIUM, read_sub_channel},
    {0x43, CMD_MEDIUM, read_toc},
    {0x44, CMD_MEDIUM, read_header},
    {0x46, CMD_NO_UA, get_configuration},
    {0x4A, CMD_NO_UA, event_status},
    {0x51, CMD_MEDIUM, read_disc_information},
    {0x52, CMD_MEDIUM, read_track_information},
    {0x55, 0, td_scsi_mode_select},
    {0x5A, 0, td_scsi_mode_sense},
    {0x8A, CMD_MEDIUM, td_scsi_write_protected},
    {0xA0, CMD_NO_UA, td_scsi_report_luns},
    {0xA4, 0, report_key},
    {0xAA, CMD_MEDIUM, td_scsi_write_protected},
    {0xAC, CMD_MEDIUM, get_performance},
    {0xAD, CMD_MEDIUM, read_dvd_structure},
    {0xB6, 0, set_streaming},
    {0xB9, CMD_MEDIUM, read_cd_msf},
    {0xBB, 0, set_cd_speed},
    {0xBD, 0, mechanism_status},
    {0xBE, CMD_MEDIUM, read_cd},
};
const size_t td_scsi_mmc_table_len = sizeof(td_scsi_mmc_table) / sizeof(td_scsi_mmc_table[0]);
