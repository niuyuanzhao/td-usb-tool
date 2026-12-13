#include "td_scsi_priv.h"

static const td_cd_track_t s_track1 = {.number = 1, .control = 4, .start = 0};  /* the one data track */
static const uint8_t s_zero_user[TD_CD_USER_BYTES];

static void set_product(td_lun_state_t *l, const char *product)
{
    memset(l->product, ' ', 16);
    l->product[16] = 0;
    size_t n = product ? strlen(product) : 0;
    memcpy(l->product, product, n > 16 ? 16 : n);
}

/* LUNs presented: up to the highest one in use (the layer above keeps them contiguous), at least LUN 0. */
static void recount(td_scsi_t *t)
{
    t->lun_count = 1;
    for (uint8_t i = 1; i < TD_SCSI_LUNS; i++) {
        if (t->lun[i].type != TD_LUN_OFF) {
            t->lun_count = (uint8_t)(i + 1U);
        }
    }
}

void td_scsi_init(td_scsi_t *t)
{
    memset(t, 0, sizeof(*t));
    t->lun_count = 1;
    td_scsi_set_serial(t, "TDLOCAL00000");
}

void td_scsi_set_serial(td_scsi_t *t, const char *serial)
{
    memset(t->serial, 0, sizeof(t->serial));
    if (!serial) {
        return;
    }
    size_t n = strlen(serial);
    if (n > 16U) {
        n = 16U;
    }
    memcpy(t->serial, serial, n);
}

void td_scsi_set_disk(td_scsi_t *t, uint8_t lun, uint32_t blocks, bool writable, const char *product)
{
    td_lun_state_t *l = &t->lun[lun];
    memset(l, 0, sizeof(*l));
    l->type = TD_LUN_DISK;
    l->blocks = blocks;
    l->writable = writable;
    l->present = true;
    set_product(l, product);
    recount(t);
}

void td_scsi_set_drive(td_scsi_t *t, uint8_t lun, const char *product, const td_disc_t *disc)
{
    td_lun_state_t *l = &t->lun[lun];
    memset(l, 0, sizeof(*l));
    l->type = TD_LUN_OPTICAL;
    if (disc) {
        l->disc = *disc;
    }
    l->power = 1;
    l->read_kbps = 1385;  /* DVD 1x; full-speed USB carries about that much */
    set_product(l, product);
    recount(t);
}

void td_scsi_set_off(td_scsi_t *t, uint8_t lun)
{
    memset(&t->lun[lun], 0, sizeof(t->lun[lun]));
    recount(t);
}

void td_scsi_bus_reset(td_scsi_t *t)
{
    memset(&t->absent.sense, 0, sizeof(t->absent.sense));
    for (unsigned i = 0; i < TD_SCSI_LUNS; i++) {
        td_lun_state_t *l = &t->lun[i];
        l->locked = false;  /* a reset ends any prevention of medium removal */
        memset(&l->sense, 0, sizeof(l->sense));
        if (l->type == TD_LUN_OPTICAL) {
            l->ua |= TD_UA_POWER_ON;
            l->power = 1;
        }
    }
}

bool td_scsi_tray(td_scsi_t *t, uint8_t lun, bool open)
{
    td_lun_state_t *l = &t->lun[lun];
    if (lun >= TD_SCSI_LUNS || l->type != TD_LUN_OPTICAL || (open && l->locked)) {
        return false;
    }
    if (open && !l->tray_open) {
        l->tray_open = true;
        l->ua &= (uint8_t)~TD_UA_MEDIUM_CHANGED;
        if (l->disc.kind != TD_DISC_NONE) {
            l->media_event = TD_MEDIA_EVENT_REMOVAL;
        }
    } else if (!open && l->tray_open) {
        l->tray_open = false;
        if (l->disc.kind != TD_DISC_NONE) {
            l->ua |= TD_UA_MEDIUM_CHANGED;
            l->media_event = TD_MEDIA_EVENT_NEW;
            l->last_lba = 0;
        }
    }
    return true;
}

bool td_scsi_put_disc(td_scsi_t *t, uint8_t lun, const td_disc_t *disc)
{
    td_lun_state_t *l = &t->lun[lun];
    if (lun >= TD_SCSI_LUNS || l->type != TD_LUN_OPTICAL || !l->tray_open) {
        return false;
    }
    if (disc) {
        l->disc = *disc;
    } else {
        memset(&l->disc, 0, sizeof(l->disc));
    }
    return true;
}

void td_scsi_eject_request(td_scsi_t *t, uint8_t lun)
{
    if (lun < TD_SCSI_LUNS && t->lun[lun].type == TD_LUN_OPTICAL) {
        t->lun[lun].media_event = TD_MEDIA_EVENT_EJECT;
    }
}

bool td_scsi_change_disk(td_scsi_t *t, uint8_t lun, uint32_t blocks, bool writable)
{
    if (lun >= TD_SCSI_LUNS || t->lun[lun].type != TD_LUN_DISK) {
        return false;
    }
    td_lun_state_t *l = &t->lun[lun];
    l->blocks = blocks;
    l->writable = writable;
    l->present = true;
    l->ua |= TD_UA_MEDIUM_CHANGED;
    l->last_lba = 0;
    memset(&l->sense, 0, sizeof(l->sense));  /* a stored condition was the old medium's */
    return true;
}

int td_scsi_fail(td_cmd_t *c, uint8_t key, uint8_t asc, uint8_t ascq)
{
    memset(&c->l->sense, 0, sizeof(c->l->sense));
    c->l->sense.key = key;
    c->l->sense.asc = asc;
    c->l->sense.ascq = ascq;
    memset(c->plan, 0, sizeof(*c->plan));
    return TD_SCSI_CHECK;
}

int td_scsi_reply(td_cmd_t *c, uint32_t len, uint32_t alloc)
{
    uint32_t n = len < alloc ? len : alloc;
    if (n > c->bufsize) {
        n = c->bufsize;
    }
    c->plan->dir = n ? TD_DIR_IN : TD_DIR_NONE;
    c->plan->length = n;
    return TD_SCSI_GOOD;
}

int td_scsi_read_plan(td_cmd_t *c, uint32_t lba, uint32_t count, uint16_t unit)
{
    if ((uint64_t)count * unit > 0xFFFFFFFFULL) {  /* larger than one Bulk-Only transfer can carry */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    td_plan_t *p = c->plan;
    if (count) {
        p->dir = TD_DIR_IN;
        p->stream = true;
        p->lba = lba;
        p->count = count;
        p->unit = unit;
        p->length = count * unit;
        c->l->last_lba = lba + count - 1U;
    }
    return TD_SCSI_GOOD;
}

int td_scsi_param_out(td_cmd_t *c, uint32_t len)
{
    if (len > c->bufsize) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    c->plan->dir = len ? TD_DIR_OUT : TD_DIR_NONE;
    c->plan->length = len;
    return TD_SCSI_GOOD;
}

/* ---- commands both device types share ---- */

int td_scsi_test_unit_ready(td_cmd_t *c)
{
    (void)c;
    return TD_SCSI_GOOD;  /* the dispatcher already reported attention and readiness */
}

static bool not_ready(const td_lun_state_t *l, uint8_t *asc, uint8_t *ascq)
{
    if (l->type == TD_LUN_OPTICAL) {
        return td_scsi_mmc_not_ready(l, asc, ascq);
    }
    *asc = 0x3A;
    *ascq = 0x00;
    return !l->present || l->blocks == 0;
}

int td_scsi_request_sense(td_cmd_t *c)
{
    if (c->cdb[1] & 0x01U) {  /* descriptor format: only fixed format sense is offered */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    td_lun_state_t *l = c->l;
    td_sense_t s = l->sense;
    if (s.key == 0) {  /* nothing stored: report the current condition (pollable sense) */
        uint8_t asc, ascq;
        if (l->ua & TD_UA_POWER_ON) {
            l->ua &= (uint8_t)~TD_UA_POWER_ON;
            s = (td_sense_t){.key = SK_UNIT_ATTENTION, .asc = 0x29};
        } else if (l->ua & TD_UA_MEDIUM_CHANGED) {
            l->ua &= (uint8_t)~TD_UA_MEDIUM_CHANGED;
            s = (td_sense_t){.key = SK_UNIT_ATTENTION, .asc = 0x28};
        } else if (l->type != TD_LUN_OFF && not_ready(l, &asc, &ascq)) {
            s = (td_sense_t){.key = SK_NOT_READY, .asc = asc, .ascq = ascq};
        } else if (l->type == TD_LUN_OFF) {
            s = (td_sense_t){.key = SK_ILLEGAL_REQUEST, .asc = 0x25};
        }
    }
    memset(&l->sense, 0, sizeof(l->sense));
    uint8_t *b = c->buf;
    memset(b, 0, 18);
    b[0] = (uint8_t)(0x70U | (s.info_valid ? 0x80U : 0x00U));
    b[2] = s.key;
    put32(&b[3], s.info);
    b[7] = 10;
    b[12] = s.asc;
    b[13] = s.ascq;
    return td_scsi_reply(c, 18, c->cdb[4]);
}

static size_t format_lun_serial(const td_scsi_t *t, uint8_t lun, char out[24])
{
    size_t slen = strlen(t->serial);
    if (slen > 16U) {
        slen = 16U;
    }
    memcpy(out, t->serial, slen);
    out[slen++] = '-';
    out[slen++] = 'L';
    if (lun >= 100U) {
        out[slen++] = (char)('0' + (lun / 100U));
    }
    if (lun >= 10U) {
        out[slen++] = (char)('0' + ((lun / 10U) % 10U));
    }
    out[slen++] = (char)('0' + (lun % 10U));
    return slen;
}

int td_scsi_inquiry(td_cmd_t *c)
{
    const td_lun_state_t *l = c->l;
    uint8_t pdt = l->type == TD_LUN_OPTICAL ? 0x05U : l->type == TD_LUN_DISK ? 0x00U : 0x7FU;
    uint8_t *b = c->buf;
    uint16_t alloc = be16(&c->cdb[3]);
    /* SPC-4 §6.4.1: reject CMDDT=1 (bit 1, obsolete) and reserved bits 4..2 with 05/24/00. Bits 7..5 are the
     * obsolete SCSI-2 LUN field and are tolerated (the e2d R1 emulator run failed on LUN 1/2 INQUIRY before this). */
    if ((c->cdb[1] & 0x1EU) != 0) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    if (c->cdb[1] & 0x01U) {  /* EVPD */
        uint8_t page = c->cdb[2];
        if (page == 0x00U) {  /* Supported VPD Pages: 00h, 80h, 83h */
            static const uint8_t pages[] = {0x00U, 0x80U, 0x83U};
            memset(b, 0, 4U + sizeof(pages));
            b[0] = pdt;
            b[1] = 0x00U;
            b[3] = (uint8_t)sizeof(pages);
            memcpy(&b[4], pages, sizeof(pages));
            return td_scsi_reply(c, (uint32_t)(4U + sizeof(pages)), alloc);
        }
        if (page == 0x80U) {  /* Unit Serial Number (SPC-4 §7.8.15) */
            char sn[24];
            size_t snlen = format_lun_serial(c->t, c->n, sn);
            memset(b, 0, 4U + snlen);
            b[0] = pdt;
            b[1] = 0x80U;
            b[3] = (uint8_t)snlen;
            memcpy(&b[4], sn, snlen);
            return td_scsi_reply(c, (uint32_t)(4U + snlen), alloc);
        }
        if (page == 0x83U) {  /* Device Identification: T10 Vendor ID-based designator (SPC-4 §7.8.6) */
            char sn[24];
            size_t snlen = format_lun_serial(c->t, c->n, sn);
            size_t idlen = 8U + snlen;
            size_t dlen = 4U + idlen;
            memset(b, 0, 4U + dlen);
            b[0] = pdt;
            b[1] = 0x83U;
            put16(&b[2], (uint32_t)dlen);
            b[4] = 0x02U;  /* protocol id 0, code set 2 (ASCII) */
            b[5] = 0x01U;  /* PIV 0, association 0 (logical unit), designator type 1 (T10 vendor ID) */
            b[7] = (uint8_t)idlen;
            memcpy(&b[8], "TDLOCAL ", 8U);
            memcpy(&b[16], sn, snlen);
            return td_scsi_reply(c, (uint32_t)(4U + dlen), alloc);
        }
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    if (c->cdb[2] != 0x00U) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    memset(b, 0, 36);
    b[0] = pdt;
    b[1] = l->type == TD_LUN_OFF ? 0x00U : 0x80U;   /* removable */
    b[2] = l->type == TD_LUN_OPTICAL ? 0x00U : 0x02U; /* optical: no ANSI version claimed, as ATAPI drives */
    b[3] = 0x02U;                                     /* response data format */
    b[4] = 31;
    memcpy(&b[8], "TDLOCAL ", 8);
    memcpy(&b[16], l->type == TD_LUN_OFF ? "                " : l->product, 16);
    memcpy(&b[32], "1.0 ", 4);
    return td_scsi_reply(c, 36, alloc);
}

static size_t disk_mode_page(const td_lun_state_t *l, uint8_t page, bool changeable, uint8_t *out)
{
    (void)l;
    if (page == 0x01U) {  /* read-write error recovery: no recovery features */
        memset(out, 0, 12);
        out[0] = 0x01;
        out[1] = 0x0A;
        return 12;
    }
    if (page == 0x08U) {
        /* Caching (SBC-3 r0 §6.3.3, Table 101): none. WCE 0: "GOOD status for a WRITE command only after successfully
         * writing all of the data to the medium" (the worker reports a write once the card has it); RCD 1: reads come
         * from the medium. Nothing is changeable (MODE SELECT accepts only the current page). */
        memset(out, 0, 20);
        out[0] = 0x08;
        out[1] = 0x12;
        out[2] = changeable ? 0x00U : 0x01U;  /* RCD */
        return 20;
    }
    return 0;
}

static size_t mode_page(const td_lun_state_t *l, uint8_t page, bool changeable, uint8_t *out)
{
    return l->type == TD_LUN_OPTICAL ? td_scsi_mmc_mode_page(l, page, changeable, out)
                                     : disk_mode_page(l, page, changeable, out);
}

int td_scsi_mode_sense(td_cmd_t *c)
{
    const td_lun_state_t *l = c->l;
    bool ten = c->cdb[0] == 0x5AU, dbd = (c->cdb[1] & 0x08U) != 0;
    uint8_t pc = (uint8_t)(c->cdb[2] >> 6), page = c->cdb[2] & 0x3FU, subpage = c->cdb[3];
    uint32_t alloc = ten ? be16(&c->cdb[7]) : c->cdb[4];
    if (pc == 3U) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x39, 0x00);  /* saving parameters not supported */
    }
    /* Subpage 00h: the page itself. Subpage FFh: every subpage of the page (only the page itself is offered);
     * page 3Fh with FFh returns all pages. Other subpages are not offered. */
    if (subpage != 0 && subpage != 0xFFU) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    uint8_t *b = c->buf;
    size_t hdr = ten ? 8U : 4U, len = hdr, bdlen = 0;
    memset(b, 0, hdr);
    if (l->type == TD_LUN_DISK && l->present && !dbd) {  /* short block descriptor when present; optical has none */
        put32(&b[len], l->blocks);
        b[len + 4] = 0;
        put24(&b[len + 5], 512);
        bdlen = 8;
        len += 8;
    }
    bool changeable = pc == 1U;
    if (page == 0x3FU) {
        for (uint8_t p = 0x01; p < 0x3F; p++) {
            len += mode_page(l, p, changeable, &b[len]);
        }
    } else {
        size_t n = mode_page(l, page, changeable, &b[len]);
        if (!n) {
            return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
        }
        len += n;
    }
    /* MMC reserves the device-specific parameter byte; only SBC disks define WP here. */
    uint8_t wp = (l->type == TD_LUN_DISK && !l->writable) ? 0x80U : 0x00U;
    if (ten) {
        put16(b, (uint32_t)(len - 2U));
        b[3] = wp;
        put16(&b[6], (uint32_t)bdlen);
    } else {
        b[0] = (uint8_t)(len - 1U);
        b[2] = wp;
        b[3] = (uint8_t)bdlen;
    }
    return td_scsi_reply(c, (uint32_t)len, alloc);
}

int td_scsi_mode_select(td_cmd_t *c)
{
    bool ten = c->cdb[0] == 0x55U;
    if (c->cdb[1] & 0x01U) {  /* SP: the device cannot save pages */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    return td_scsi_param_out(c, ten ? be16(&c->cdb[7]) : c->cdb[4]);
}

/* MODE SELECT parameter list: nothing is changeable, so every page sent must equal the current page. */
static int mode_select_data(td_cmd_t *c, const uint8_t *d, uint32_t len)
{
    bool ten = c->cdb[0] == 0x55U;
    uint32_t hdr = ten ? 8U : 4U;
    if (len < hdr) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x1A, 0x00);  /* parameter list length error */
    }
    uint32_t bdlen = ten ? be16(&d[6]) : d[3];
    if (hdr + bdlen > len || (bdlen && (c->l->type != TD_LUN_DISK || bdlen != 8 || be24(&d[hdr + 5]) != 512))) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x26, 0x00);  /* invalid field in parameter list */
    }
    uint8_t cur[64];
    for (uint32_t at = hdr + bdlen; at < len;) {
        if (at + 2U > len) {
            return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x1A, 0x00);
        }
        if ((d[at] & 0x40U) != 0) {  /* SPF == 1 subpage format: no subpages are changeable */
            return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x26, 0x00);
        }
        size_t n = mode_page(c->l, d[at] & 0x3FU, false, cur);
        if (!n || (uint32_t)d[at + 1] + 2U != n || at + n > len || memcmp(&d[at + 1], &cur[1], n - 1U)) {
            return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x26, 0x00);
        }
        at += (uint32_t)n;
    }
    return TD_SCSI_GOOD;
}

/* SBC-3 r0 §5.17 (MMC-5 for the drive's tray): a POWER CONDITION other than 0h overrides START and LOEJ. LOEJ 1 with
 * START 0 unloads the medium, LOEJ 1 with START 1 loads it; while PREVENT ALLOW MEDIUM REMOVAL prevents removal the
 * eject is rejected (§4.3.1) with ILLEGAL REQUEST, MEDIUM REMOVAL PREVENTED (05/53/02). An ejected disk (an image, the
 * reader's card) reports NOT READY, MEDIUM NOT PRESENT (02/3A/00) to every medium command, as a card reader with its
 * slot empty, and loading it again raises UNIT ATTENTION, NOT READY TO READY CHANGE, MEDIUM MAY HAVE CHANGED
 * (06/28/00). What hosts send to eject a removable disk: macOS (IOSCSIBlockCommandsDevice::EjectTheMedium) PREVENT
 * ALLOW with Prevent 0, then LOEJ 1 START 0; Linux util-linux eject (eject_scsi) ALLOW, START 1, then LOEJ 1 START 0;
 * Windows classpnp turns IOCTL_STORAGE_EJECT_MEDIA into LOEJ 1 START 0. LOEJ 0 START 0 (stop, e.g. udisks2's power-off)
 * is no eject: a disk has no stopped state here and stays ready. */
int td_scsi_start_stop(td_cmd_t *c)
{
    td_lun_state_t *l = c->l;
    uint8_t power = (uint8_t)(c->cdb[4] >> 4);
    bool loej = (c->cdb[4] & 0x02U) != 0, start = (c->cdb[4] & 0x01U) != 0;
    if (power) {  /* a power condition overrides START and LOEJ */
        if (power != 1U && power != 2U && power != 3U && power != 5U) {
            return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
        }
        if (l->type == TD_LUN_OPTICAL) {
            l->power = power == 5U ? 3U : power;
            l->power_event = 1;
        }
        return TD_SCSI_GOOD;
    }
    if (loej) {
        if (!start && l->locked) {
            return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x53, 0x02);  /* medium removal prevented */
        }
        if (l->type == TD_LUN_OPTICAL) {
            td_scsi_tray(c->t, c->n, !start);
        } else {
            if (!l->present && start) {
                l->ua |= TD_UA_MEDIUM_CHANGED;
            }
            l->present = start;
        }
    } else if (l->type == TD_LUN_OPTICAL) {
        l->power = start ? 1U : 3U;
        l->power_event = 1;
    }
    return TD_SCSI_GOOD;
}

int td_scsi_prevent_allow(td_cmd_t *c)
{
    c->l->locked = (c->cdb[4] & 0x03U) != 0;  /* prevent, or persistent prevent */
    return TD_SCSI_GOOD;
}

static uint32_t capacity(const td_lun_state_t *l)
{
    return l->type == TD_LUN_OPTICAL ? l->disc.blocks : l->blocks;
}

/* READ FORMAT CAPACITIES (MMC-3; the USB MSC UFI command set): a 4-byte capacity list header and one 8-byte
 * current/maximum capacity descriptor. */
int td_scsi_read_format_capacities(td_cmd_t *c)
{
    const td_lun_state_t *l = c->l;
    uint8_t asc, ascq;
    bool ready = !not_ready(l, &asc, &ascq);
    uint32_t blocks;
    uint32_t unit;
    if (l->type == TD_LUN_OPTICAL) {
        blocks = ready ? l->disc.blocks : TD_DISC_DVD9_BLOCKS;
        unit = TD_DISC_BLOCK;
    } else {
        blocks = l->blocks;
        unit = 512U;
    }
    uint8_t *b = c->buf;
    memset(b, 0, 12);
    b[3] = 8;                      /* capacity list length: one 8-byte descriptor */
    put32(&b[4], blocks);
    b[8] = ready ? 0x02U : 0x03U;  /* 02h Formatted Media, 03h No Media Present */
    put24(&b[9], unit);
    return td_scsi_reply(c, 12, be16(&c->cdb[7]));
}

/* SBC-3 r0 §5.10.2: the RETURNED LOGICAL BLOCK ADDRESS is the last LBA, or FFFFFFFFh when that does not fit (the host
 * then asks READ CAPACITY (16)). Capacities here are 32-bit block counts (at most UINT32_MAX blocks: a whole SDXC card
 * of up to 2 TB fits), so the last LBA is at most FFFFFFFEh and always fits: the FFFFFFFFh case cannot arise. */
int td_scsi_read_capacity10(td_cmd_t *c)
{
    if (!(c->cdb[8] & 0x01U) && be32(&c->cdb[2]) != 0) {  /* PMI 0 needs logical block address 0 */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    put32(c->buf, capacity(c->l) - 1U);
    put32(&c->buf[4], c->l->type == TD_LUN_OPTICAL ? TD_DISC_BLOCK : 512U);
    return td_scsi_reply(c, 8, 8);
}

/* SBC-3 r0 §5.11: the same last LBA in 64 bits (the upper word is 0, see READ CAPACITY (10) above), 512-byte blocks, no
 * protection information, one logical block per physical block. Byte 14 stays 0, so LBPME (defined there by later
 * SBC-3 revisions with logical block provisioning) is 0: a host sends no UNMAP (which is not offered). */
static int read_capacity16(td_cmd_t *c)
{
    if ((c->cdb[1] & 0x1FU) != 0x10U) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    if (!(c->cdb[14] & 0x01U) && (be32(&c->cdb[2]) != 0 || be32(&c->cdb[6]) != 0)) {  /* SBC-3 §5.16.1: PMI 0 needs LBA 0 */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    memset(c->buf, 0, 32);
    put32(&c->buf[4], c->l->blocks - 1U);
    put32(&c->buf[8], 512);
    return td_scsi_reply(c, 32, be32(&c->cdb[10]));
}

/* READ / WRITE / VERIFY / SYNCHRONIZE CACHE address and length, for the 6-, 10-, 12- and 16-byte forms. */
static void lba_count(const uint8_t *cdb, uint64_t *lba, uint32_t *count)
{
    switch (cdb[0] >> 5) {
    case 0:  *lba = be24(&cdb[1]) & 0x1FFFFFU; *count = cdb[4] ? cdb[4] : 256U; break;
    case 1:  *lba = be32(&cdb[2]); *count = be16(&cdb[7]); break;
    case 5:  *lba = be32(&cdb[2]); *count = be32(&cdb[6]); break;
    default: *lba = ((uint64_t)be32(&cdb[2]) << 32) | be32(&cdb[6]); *count = be32(&cdb[10]); break;
    }
}

static bool in_range(const td_lun_state_t *l, uint64_t lba, uint32_t count)
{
    uint64_t cap = capacity(l);
    return cap > 0 && lba < cap && count <= cap - lba;
}

int td_scsi_read(td_cmd_t *c)
{
    uint64_t lba;
    uint32_t count;
    lba_count(c->cdb, &lba, &count);
    if (!in_range(c->l, lba, count)) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x21, 0x00);
    }
    return td_scsi_read_plan(c, (uint32_t)lba, count, c->l->type == TD_LUN_OPTICAL ? TD_DISC_BLOCK : 512U);
}

int td_scsi_write_protected(td_cmd_t *c)
{
    c->t->rejected_writes++;
    return td_scsi_fail(c, SK_DATA_PROTECT, 0x27, 0x00);
}

static int disk_write(td_cmd_t *c)
{
    uint64_t lba;
    uint32_t count;
    lba_count(c->cdb, &lba, &count);
    if (!c->l->writable) {
        return td_scsi_write_protected(c);
    }
    if (!in_range(c->l, lba, count)) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x21, 0x00);
    }
    if ((uint64_t)count * 512U > 0xFFFFFFFFULL) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    if (count) {
        td_plan_t *p = c->plan;
        p->dir = TD_DIR_OUT;
        p->stream = true;
        p->lba = (uint32_t)lba;
        p->count = count;
        p->unit = 512;
        p->length = count * 512U;
        c->l->last_lba = (uint32_t)lba + count - 1U;
    }
    return TD_SCSI_GOOD;
}

int td_scsi_verify(td_cmd_t *c)
{
    uint64_t lba;
    uint32_t count;
    if (c->cdb[1] & 0x06U) {  /* BYTCHK: no byte-by-byte comparison against host data */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    lba_count(c->cdb, &lba, &count);
    if (!in_range(c->l, lba, count)) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x21, 0x00);
    }
    return TD_SCSI_GOOD;
}

int td_scsi_sync_cache(td_cmd_t *c)
{
    uint64_t lba;
    uint32_t count;
    lba_count(c->cdb, &lba, &count);
    if (!in_range(c->l, lba, count)) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x21, 0x00);
    }
    return TD_SCSI_GOOD;  /* nothing is cached (WCE 0): every write is on the card before its status (SBC-3 r0 §5.18) */
}

int td_scsi_report_luns(td_cmd_t *c)
{
    uint32_t alloc = be32(&c->cdb[6]);
    if (c->cdb[2] > 2U || alloc < 16U) {
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    uint8_t *b = c->buf;
    uint32_t len = 8U + 8U * c->t->lun_count;
    memset(b, 0, len);
    put32(b, 8U * c->t->lun_count);
    for (uint8_t i = 0; i < c->t->lun_count; i++) {
        b[8U + 8U * i + 1U] = i;
    }
    return td_scsi_reply(c, len, alloc);
}

int td_scsi_send_diagnostic(td_cmd_t *c)
{
    if (!(c->cdb[1] & 0x04U) || be16(&c->cdb[3]) != 0) {  /* only the default self-test */
        return td_scsi_fail(c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    return TD_SCSI_GOOD;
}

/* Hot opcodes first to minimize linear scan cost on the data path. Every disk (an image, the answer and tools disks,
 * the reader's whole card) runs this one table. An operation code that is not here gets ILLEGAL REQUEST, INVALID
 * COMMAND OPERATION CODE (05/20/00), among them FORMAT UNIT (04h; SBC-3 r0 Table 10 lists it as mandatory, but
 * formatting a card here is the host writing its file system with WRITE), UNMAP (42h; LBPME 0 in READ CAPACITY (16))
 * and WRITE SAME (41h, 93h). */
static const td_cmd_entry_t s_disk_table[] = {
    {0x28, CMD_MEDIUM, td_scsi_read},
    {0x2A, CMD_MEDIUM, disk_write},
    {0x00, CMD_MEDIUM, td_scsi_test_unit_ready},
    {0x03, CMD_NO_UA, td_scsi_request_sense},
    {0xA8, CMD_MEDIUM, td_scsi_read},
    {0x08, CMD_MEDIUM, td_scsi_read},
    {0x0A, CMD_MEDIUM, disk_write},
    {0x12, CMD_NO_UA, td_scsi_inquiry},
    {0x15, 0, td_scsi_mode_select},
    {0x1A, 0, td_scsi_mode_sense},
    {0x1B, 0, td_scsi_start_stop},
    {0x1D, 0, td_scsi_send_diagnostic},
    {0x1E, 0, td_scsi_prevent_allow},
    {0x23, 0, td_scsi_read_format_capacities},
    {0x25, CMD_MEDIUM, td_scsi_read_capacity10},
    {0x2F, CMD_MEDIUM, td_scsi_verify},
    {0x35, CMD_MEDIUM, td_scsi_sync_cache},
    {0x55, 0, td_scsi_mode_select},
    {0x5A, 0, td_scsi_mode_sense},
    {0x88, CMD_MEDIUM, td_scsi_read},
    {0x8A, CMD_MEDIUM, disk_write},
    {0x8F, CMD_MEDIUM, td_scsi_verify},
    {0x91, CMD_MEDIUM, td_scsi_sync_cache},
    {0x9E, CMD_MEDIUM, read_capacity16},
    {0xA0, CMD_NO_UA, td_scsi_report_luns},
    {0xAA, CMD_MEDIUM, disk_write},
    {0xAF, CMD_MEDIUM, td_scsi_verify},
};

static uint8_t cdb_length(uint8_t opcode)
{
    switch (opcode >> 5) {
    case 0:  return 6;
    case 4:  return 16;
    case 5:  return 12;
    default: return 10;
    }
}

int td_scsi_command(td_scsi_t *t, uint8_t lun, const uint8_t *cdb_in, uint8_t cdb_len,
                    uint8_t *buf, uint32_t bufsize, td_plan_t *plan)
{
    uint8_t cdb[16] = {0};
    memcpy(cdb, cdb_in, cdb_len > 16 ? 16 : cdb_len);
    memset(plan, 0, sizeof(*plan));
    t->opcodes[cdb[0]]++;
    td_lun_state_t *l = lun < t->lun_count ? &t->lun[lun] : &t->absent;
    td_cmd_t c = {.t = t, .n = lun, .l = l, .cdb = cdb, .buf = buf, .bufsize = bufsize, .plan = plan};
    if (l->type == TD_LUN_OFF) {  /* LOGICAL UNIT NOT SUPPORTED; INQUIRY, REQUEST SENSE, REPORT LUNS still answer */
        if (cdb[0] == 0x12U) { return td_scsi_inquiry(&c); }
        if (cdb[0] == 0x03U) { return td_scsi_request_sense(&c); }
        if (cdb[0] == 0xA0U) {
            int r = td_scsi_report_luns(&c);
            if (r == TD_SCSI_GOOD) {
                memset(&l->sense, 0, sizeof(l->sense));
            }
            return r;
        }
        return td_scsi_fail(&c, SK_ILLEGAL_REQUEST, 0x25, 0x00);
    }
    const td_cmd_entry_t *table = l->type == TD_LUN_DISK ? s_disk_table : td_scsi_mmc_table;
    size_t count = l->type == TD_LUN_DISK ? sizeof(s_disk_table) / sizeof(s_disk_table[0]) : td_scsi_mmc_table_len;
    const td_cmd_entry_t *e = NULL;
    for (size_t i = 0; i < count && !e; i++) {
        if (table[i].opcode == cdb[0]) { e = &table[i]; }
    }
    if (!e) {
        return td_scsi_fail(&c, SK_ILLEGAL_REQUEST, 0x20, 0x00);  /* invalid command operation code */
    }
    if (cdb_len < cdb_length(cdb[0])) {
        return td_scsi_fail(&c, SK_ILLEGAL_REQUEST, 0x24, 0x00);
    }
    if (!(e->flags & CMD_NO_UA) && l->ua) {
        uint8_t asc = (l->ua & TD_UA_POWER_ON) ? 0x29U : 0x28U;
        l->ua &= (uint8_t)~((l->ua & TD_UA_POWER_ON) ? TD_UA_POWER_ON : TD_UA_MEDIUM_CHANGED);
        return td_scsi_fail(&c, SK_UNIT_ATTENTION, asc, 0x00);
    }
    uint8_t asc, ascq;
    if ((e->flags & CMD_MEDIUM) && not_ready(l, &asc, &ascq)) {
        return td_scsi_fail(&c, SK_NOT_READY, asc, ascq);
    }
    int r = e->fn(&c);
    /* SPC-4 §6.4.1 / MMC-5 §6.5: preserve stored sense across REQUEST SENSE, INQUIRY, GET CONFIGURATION, GESN. */
    if (r == TD_SCSI_GOOD && cdb[0] != 0x03U && cdb[0] != 0x12U && cdb[0] != 0x46U && cdb[0] != 0x4AU) {
        memset(&l->sense, 0, sizeof(l->sense));
    }
    return r;
}

int td_scsi_data_out(td_scsi_t *t, uint8_t lun, const uint8_t *cdb_in, const uint8_t *data, uint32_t len)
{
    if (lun >= t->lun_count) {
        return TD_SCSI_CHECK;
    }
    uint8_t cdb[16] = {0};
    memcpy(cdb, cdb_in, 16);
    td_plan_t plan;
    td_cmd_t c = {.t = t, .n = lun, .l = &t->lun[lun], .cdb = cdb, .plan = &plan};
    if (cdb[0] == 0x15U || cdb[0] == 0x55U) {
        return mode_select_data(&c, data, len);
    }
    return TD_SCSI_GOOD;  /* SET STREAMING: the performance request is accepted as is */
}

int td_scsi_medium_error(td_scsi_t *t, uint8_t lun, uint32_t lba, bool write)
{
    td_plan_t plan;
    td_cmd_t c = {.t = t, .n = lun, .l = &t->lun[lun], .plan = &plan};
    td_scsi_fail(&c, SK_MEDIUM_ERROR, write ? 0x0CU : 0x11U, 0x00);  /* write error / unrecovered read error */
    c.l->sense.info_valid = true;
    c.l->sense.info = lba;
    return TD_SCSI_CHECK;
}

td_span_t td_scsi_stream_span(const td_plan_t *p, uint64_t offset, uint32_t len)
{
    td_span_t s = {(uint32_t)(offset / p->unit), (uint32_t)((offset + len + p->unit - 1U) / p->unit)};
    if (s.last > p->count) { s.last = p->count; }
    return s;
}

bool td_scsi_fill_cd(const td_plan_t *p, uint64_t offset, uint8_t *out, uint32_t len,
                     td_user_fn user, void *ctx, uint8_t *frame, uint8_t *sector)
{
    bool needs_user = p->layout.last > 16U;  /* EDC/ECC always comes with the user data */
    uint32_t k = (uint32_t)(offset / p->unit);
    uint32_t within = (uint32_t)(offset % p->unit);
    for (uint32_t done = 0; done < len;) {
        const uint8_t *u = needs_user ? user(ctx, k) : s_zero_user;
        if (!u) {
            return false;
        }
        if (within == 0 && len - done >= p->unit && done + p->unit < len) {
            /* Full interior sector: emit straight into out; the final sector still lands in `sector`
             * so a caller's boundary cache retains the last emitted sector. */
            td_cd_emit(&p->layout, &s_track1, p->lba + k, u, frame, out + done);
            done += p->unit;
        } else {
            td_cd_emit(&p->layout, &s_track1, p->lba + k, u, frame, sector);
            uint32_t n = p->unit - within < len - done ? p->unit - within : len - done;
            memcpy(out + done, sector + within, n);
            done += n;
        }
        k++;
        within = 0;
    }
    return true;
}
