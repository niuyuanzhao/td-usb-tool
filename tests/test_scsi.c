/* SCSI target tests: a disk LUN and the DVD-ROM drive with an empty tray, a CD-ROM and a dual-layer DVD-ROM, and the
 * reader mode's whole-card disk. */
#include "td_scsi.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t buf[4096];
static td_plan_t plan;

static int run(td_scsi_t *t, uint8_t lun, const uint8_t cdb[16])
{
    return td_scsi_command(t, lun, cdb, 16, buf, sizeof(buf), &plan);
}
#define RUN(t, lun, ...) run((t), (lun), (const uint8_t[16]){__VA_ARGS__})

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t be24(const uint8_t *p) { return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

/* REQUEST SENSE must return exactly this, then nothing (or the standing condition). */
static void sense_is(td_scsi_t *t, uint8_t lun, uint8_t key, uint8_t asc, uint8_t ascq)
{
    assert(RUN(t, lun, 0x03, 0, 0, 0, 18) == TD_SCSI_GOOD && plan.dir == TD_DIR_IN && plan.length == 18);
    if (!(buf[0] == 0x70 || buf[0] == 0xF0) || buf[2] != key || buf[12] != asc || buf[13] != ascq) {
        fprintf(stderr, "sense %02x/%02x/%02x, want %02x/%02x/%02x\n", buf[2], buf[12], buf[13], key, asc, ascq);
        assert(0);
    }
}

static void check(td_scsi_t *t, uint8_t lun, uint8_t key, uint8_t asc, uint8_t ascq)
{
    assert(plan.dir == TD_DIR_NONE);
    sense_is(t, lun, key, asc, ascq);
}

static void test_dispatch_and_disk(void)
{
    td_scsi_t t;
    td_scsi_init(&t);
    td_scsi_set_disk(&t, 0, 128, false, "Readonly profile");
    assert(t.lun_count == 1);
    /* Absent LUN: INQUIRY says no device, REPORT LUNS still succeeds (SAM-4 §5.9.4), invalid INQUIRY sense is
     * preserved for REQUEST SENSE, and other commands return LOGICAL UNIT NOT SUPPORTED. */
    assert(RUN(&t, 1, 0x12, 0, 0, 0, 36) == TD_SCSI_GOOD && buf[0] == 0x7F);
    assert(RUN(&t, 1, 0xA0, 0, 0, 0, 0, 0, 0, 0, 0, 16) == TD_SCSI_GOOD && be32(buf) == 8 && plan.length == 16);
    assert(RUN(&t, 1, 0x12, 0x02, 0, 0, 36) == TD_SCSI_CHECK);  /* invalid INQUIRY (CMDDT=1) on absent LUN */
    check(&t, 1, 0x05, 0x24, 0x00);                             /* absent sense preserved for REQUEST SENSE */
    assert(RUN(&t, 1, 0x00) == TD_SCSI_CHECK);
    check(&t, 1, 0x05, 0x25, 0x00);
    assert(RUN(&t, 0, 0xBE) == TD_SCSI_CHECK);  /* MMC opcode on a disk */
    /* SPC-4 §6.4.1: INQUIRY must NOT wipe stored sense on the LUN. */
    assert(RUN(&t, 0, 0x12, 0, 0, 0, 36) == TD_SCSI_GOOD && plan.length == 36);
    sense_is(&t, 0, 0x05, 0x20, 0x00);
    uint8_t short_cdb[6] = {0x28};
    assert(td_scsi_command(&t, 0, short_cdb, 6, buf, sizeof(buf), &plan) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x24, 0x00);
    sense_is(&t, 0, 0, 0, 0);  /* sense is cleared once read */

    assert(RUN(&t, 0, 0x12, 0, 0, 0, 36) == TD_SCSI_GOOD && plan.length == 36);
    assert(buf[0] == 0x00 && buf[1] == 0x80 && buf[2] == 0x02 && !memcmp(&buf[16], "Readonly profile", 16));
    assert(RUN(&t, 0, 0x12, 0, 0, 0, 8) == TD_SCSI_GOOD && plan.length == 8);  /* allocation length caps */
    /* INQUIRY CMDDT=1 (bit 1) and reserved bits 4..2 must fail with 05/24/00; obsolete SCSI-2 LUN bits 7..5
     * (set by UEFI/OVMF ScsiBusDxe for LUN > 0) must be tolerated. */
    assert(RUN(&t, 0, 0x12, 0x02, 0, 0, 36) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x24, 0x00);
    assert(RUN(&t, 0, 0x12, 0x04, 0, 0, 36) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x24, 0x00);
    assert(RUN(&t, 0, 0x12, 0x10, 0, 0, 36) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x24, 0x00);
    assert(RUN(&t, 0, 0x12, 0x20, 0, 0, 36) == TD_SCSI_GOOD && plan.length == 36);
    assert(RUN(&t, 0, 0x12, 0x41, 0x00, 0, 255) == TD_SCSI_GOOD && buf[1] == 0x00 && buf[3] == 3);
    /* EVPD 0x00, 0x80, 0x83 with default serial "TDLOCAL00000" and custom serial via td_scsi_set_serial(). */
    assert(RUN(&t, 0, 0x12, 1, 0x00, 0, 255) == TD_SCSI_GOOD && plan.length == 7 &&
           buf[0] == 0x00 && buf[1] == 0x00 && buf[3] == 3 &&
           buf[4] == 0x00 && buf[5] == 0x80 && buf[6] == 0x83);
    assert(RUN(&t, 0, 0x12, 1, 0x80, 0, 255) == TD_SCSI_GOOD &&
           buf[0] == 0x00 && buf[1] == 0x80 && buf[3] == 15 && plan.length == 19 &&
           !memcmp(&buf[4], "TDLOCAL00000-L0", 15));
    assert(RUN(&t, 0, 0x12, 1, 0x83, 0, 255) == TD_SCSI_GOOD &&
           buf[0] == 0x00 && buf[1] == 0x83 && be16(&buf[2]) == 27 && plan.length == 31 &&
           buf[4] == 0x02 && buf[5] == 0x01 && buf[7] == 23 &&
           !memcmp(&buf[8], "TDLOCAL ", 8) && !memcmp(&buf[16], "TDLOCAL00000-L0", 15));
    td_scsi_set_serial(&t, "SN12345");
    assert(RUN(&t, 0, 0x12, 1, 0x80, 0, 255) == TD_SCSI_GOOD &&
           buf[3] == 10 && plan.length == 14 && !memcmp(&buf[4], "SN12345-L0", 10));
    assert(RUN(&t, 0, 0x12, 1, 0x83, 0, 255) == TD_SCSI_GOOD &&
           buf[7] == 18 && !memcmp(&buf[8], "TDLOCAL SN12345-L0", 18));
    assert(RUN(&t, 0, 0x12, 1, 0x89, 0, 255) == TD_SCSI_CHECK);  /* unsupported VPD page */
    check(&t, 0, 0x05, 0x24, 0x00);
    assert(RUN(&t, 0, 0x00) == TD_SCSI_GOOD && plan.dir == TD_DIR_NONE);
    assert(RUN(&t, 0, 0x25) == TD_SCSI_GOOD && be32(buf) == 127 && be32(&buf[4]) == 512);
    assert(RUN(&t, 0, 0x25, 0, 0, 0, 0, 5) == TD_SCSI_CHECK);  /* PMI 0 with an address */
    assert(RUN(&t, 0, 0x23, 0, 0, 0, 0, 0, 0, 0, 252) == TD_SCSI_GOOD && plan.length == 12 &&
           buf[3] == 8 && be32(&buf[4]) == 128 && buf[8] == 0x02 && be24(&buf[9]) == 512);
    assert(RUN(&t, 0, 0x23, 0, 0, 0, 0, 0, 0, 0, 4) == TD_SCSI_GOOD && plan.length == 4 && buf[3] == 8);
    assert(RUN(&t, 0, 0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32) == TD_SCSI_GOOD &&
           be32(&buf[4]) == 127 && be32(&buf[8]) == 512 && plan.length == 32);
    /* READ CAPACITY(16): PMI=0 with non-zero LBA (low or high word) must fail with 05/24/00; PMI=1 ok. */
    assert(RUN(&t, 0, 0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 32, 0) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x24, 0x00);
    assert(RUN(&t, 0, 0x9E, 0x10, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 32, 0) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x24, 0x00);
    assert(RUN(&t, 0, 0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 32, 1) == TD_SCSI_GOOD);

    assert(RUN(&t, 0, 0x28, 0, 0, 0, 0, 10, 0, 0, 4) == TD_SCSI_GOOD);
    assert(plan.dir == TD_DIR_IN && plan.stream && !plan.cd && plan.lba == 10 && plan.count == 4 &&
           plan.unit == 512 && plan.length == 2048);
    assert(RUN(&t, 0, 0x08, 0, 0, 0, 0) == TD_SCSI_CHECK);  /* READ(6) length 0 means 256: past the end */
    check(&t, 0, 0x05, 0x21, 0x00);
    assert(RUN(&t, 0, 0x08, 0, 0, 100, 28) == TD_SCSI_GOOD && plan.count == 28);
    assert(RUN(&t, 0, 0x88, 0, 0, 0, 0, 0, 0, 0, 0, 127, 0, 0, 0, 1) == TD_SCSI_GOOD && plan.lba == 127);
    assert(RUN(&t, 0, 0xA8, 0, 0, 0, 0, 120, 0, 0, 0, 9) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x21, 0x00);
    assert(RUN(&t, 0, 0x28, 0, 0, 0, 0, 10) == TD_SCSI_GOOD && plan.dir == TD_DIR_NONE);  /* zero blocks in range */
    /* SBC-3 §5.8/§5.22: lba == cap with count == 0 must be rejected with 05/21/00. */
    assert(RUN(&t, 0, 0x28, 0, 0, 0, 0, 128, 0, 0, 0) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x21, 0x00);
    assert(RUN(&t, 0, 0x2F, 0, 0, 0, 0, 128, 0, 0, 0) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x21, 0x00);
    assert(RUN(&t, 0, 0x2A, 0, 0, 0, 0, 0, 0, 0, 1) == TD_SCSI_CHECK);
    check(&t, 0, 0x07, 0x27, 0x00);
    assert(RUN(&t, 0, 0x2F, 0x02, 0, 0, 0, 0, 0, 0, 1) == TD_SCSI_CHECK);  /* BYTCHK */
    assert(RUN(&t, 0, 0x2F, 0, 0, 0, 0, 0, 0, 0, 1) == TD_SCSI_GOOD);
    assert(RUN(&t, 0, 0x35) == TD_SCSI_GOOD && RUN(&t, 0, 0x1D, 0x04) == TD_SCSI_GOOD);

    /* MODE SENSE(6): write protect, block descriptor, error recovery + caching (no caches). */
    assert(RUN(&t, 0, 0x1A, 0, 0x3F, 0, 255) == TD_SCSI_GOOD);
    assert(buf[0] == plan.length - 1 && buf[2] == 0x80 && buf[3] == 8 && be32(&buf[4]) == 128 &&
           be24(&buf[9]) == 512 && buf[12] == 0x01 && buf[24] == 0x08 && buf[26] == 0x01 && plan.length == 44);
    uint8_t cache[20];
    assert(RUN(&t, 0, 0x5A, 0x08, 0x08, 0, 0, 0, 0, 0, 255) == TD_SCSI_GOOD && be16(&buf[6]) == 0);
    memcpy(cache, &buf[8], 20);
    assert(RUN(&t, 0, 0x5A, 0x08, 0x08, 0xFF, 0, 0, 0, 0, 255) == TD_SCSI_GOOD &&
           plan.length == 28 && !memcmp(&buf[8], cache, 20));  /* subpage FFh: all subpages of page 08h */
    assert(RUN(&t, 0, 0x5A, 0, 0xC8, 0, 0, 0, 0, 0, 255) == TD_SCSI_CHECK);  /* saved values */
    check(&t, 0, 0x05, 0x39, 0x00);
    assert(RUN(&t, 0, 0x1A, 0, 0x1C, 0, 255) == TD_SCSI_CHECK);
    /* MODE SELECT: the current page is accepted, any change is not (nothing is changeable). */
    uint8_t sel[24] = {0, 0, 0, 0};
    memcpy(&sel[4], cache, 20);
    uint8_t ms6[16] = {0x15, 0x10, 0, 0, 24};
    assert(run(&t, 0, ms6) == TD_SCSI_GOOD && plan.dir == TD_DIR_OUT && !plan.stream && plan.length == 24);
    assert(td_scsi_data_out(&t, 0, ms6, sel, 24) == TD_SCSI_GOOD);
    sel[6] = 0x04;  /* WCE */
    assert(td_scsi_data_out(&t, 0, ms6, sel, 24) == TD_SCSI_CHECK);
    sense_is(&t, 0, 0x05, 0x26, 0x00);
    /* MODE SELECT SPF=1 (subpage format) must fail with 05/26/00 even if page bytes match. */
    memcpy(&sel[4], cache, 20);
    sel[4] |= 0x40U;
    assert(td_scsi_data_out(&t, 0, ms6, sel, 24) == TD_SCSI_CHECK);
    sense_is(&t, 0, 0x05, 0x26, 0x00);

    assert(RUN(&t, 0, 0xA0, 0, 0, 0, 0, 0, 0, 0, 0, 16) == TD_SCSI_GOOD && be32(buf) == 8 && plan.length == 16);
    /* Eject: refused while the host prevents removal, then the disk is gone until loaded again. */
    assert(RUN(&t, 0, 0x1E, 0, 0, 0, 1) == TD_SCSI_GOOD);
    assert(RUN(&t, 0, 0x1B, 0, 0, 0, 0x02) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x53, 0x02);
    assert(RUN(&t, 0, 0x1E) == TD_SCSI_GOOD && RUN(&t, 0, 0x1B, 0, 0, 0, 0x02) == TD_SCSI_GOOD && !t.lun[0].present);
    /* MODE SENSE on an ejected disk omits the block descriptor (bdlen == 0). */
    assert(RUN(&t, 0, 0x1A, 0, 0x3F, 0, 255) == TD_SCSI_GOOD && buf[3] == 0 && plan.length == 36);
    assert(RUN(&t, 0, 0x5A, 0, 0x3F, 0, 0, 0, 0, 0, 255) == TD_SCSI_GOOD && be16(&buf[6]) == 0 && plan.length == 40);
    assert(RUN(&t, 0, 0x00) == TD_SCSI_CHECK);
    check(&t, 0, 0x02, 0x3A, 0x00);
    assert(RUN(&t, 0, 0x23, 0, 0, 0, 0, 0, 0, 0, 12) == TD_SCSI_GOOD && plan.length == 12 &&
           buf[8] == 0x03 && be32(&buf[4]) == 128 && be24(&buf[9]) == 512);  /* ejected: No Media Present */
    sense_is(&t, 0, 0x02, 0x3A, 0x00);  /* pollable: the standing condition */
    /* Reloading an ejected disk via START STOP UNIT (LoEj=1, Start=1) raises UA MEDIUM_CHANGED (06/28/00). */
    assert(RUN(&t, 0, 0x1B, 0, 0, 0, 0x03) == TD_SCSI_GOOD);
    assert(RUN(&t, 0, 0x00) == TD_SCSI_CHECK);
    check(&t, 0, 0x06, 0x28, 0x00);
    assert(RUN(&t, 0, 0x00) == TD_SCSI_GOOD);
    /* Another medium in the slot (td_scsi_change_disk): the same device, the new capacity and write protection, and
     * UNIT ATTENTION 06/28/00 on the next command but INQUIRY (CMD_NO_UA). Not for an optical or absent LUN. */
    assert(RUN(&t, 0, 0x1B, 0, 0, 0, 0x02) == TD_SCSI_GOOD && !t.lun[0].present);
    assert(RUN(&t, 0, 0x00) == TD_SCSI_CHECK);  /* leaves 02/3A/00 stored: the new medium clears it */
    assert(td_scsi_change_disk(&t, 0, 300, true) && t.lun[0].present && t.lun[0].sense.key == 0);
    assert(RUN(&t, 0, 0x12, 0, 0, 0, 36, 0) == TD_SCSI_GOOD && !memcmp(&buf[16], "Readonly profile", 16));
    assert(RUN(&t, 0, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0) == TD_SCSI_CHECK);
    check(&t, 0, 0x06, 0x28, 0x00);
    assert(RUN(&t, 0, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0) == TD_SCSI_GOOD && be32(buf) == 299);
    assert(RUN(&t, 0, 0x1A, 0, 0x3F, 0, 255) == TD_SCSI_GOOD && buf[2] == 0x00 && be32(&buf[4]) == 300);
    assert(td_scsi_change_disk(&t, 0, 128, false) && RUN(&t, 0, 0x00) == TD_SCSI_CHECK);
    check(&t, 0, 0x06, 0x28, 0x00);
    assert(RUN(&t, 0, 0x1A, 0, 0x3F, 0, 255) == TD_SCSI_GOOD && buf[2] == 0x80);
    {
        td_scsi_t o;
        td_scsi_init(&o);
        td_scsi_set_drive(&o, 0, "Virtual DVD-ROM", NULL);
        assert(!td_scsi_change_disk(&o, 0, 100, false) && !td_scsi_change_disk(&o, 1, 100, false) &&
               !td_scsi_change_disk(&o, TD_SCSI_LUNS, 100, false));
    }

    td_scsi_set_disk(&t, 0, 16384, true, "Card image disk");
    assert(RUN(&t, 0, 0x2A, 0, 0, 0, 0, 8, 0, 0, 16) == TD_SCSI_GOOD && plan.dir == TD_DIR_OUT && plan.stream &&
           plan.lba == 8 && plan.length == 8192);
    assert(RUN(&t, 0, 0x1A, 0, 0x3F, 0, 255) == TD_SCSI_GOOD && buf[2] == 0x00);
    puts("PASS td_scsi disk: dispatch, absent LUN, INQUIRY/VPD, capacity 10/16, READ/WRITE 6-16, ranges, "
         "mode pages, MODE SELECT, REPORT LUNS, prevent/eject, pollable sense, another medium in the slot");
}

static const uint8_t *user_block(void *ctx, uint32_t k)
{
    static uint8_t blocks[8][TD_CD_USER_BYTES];
    uint32_t base = *(const uint32_t *)ctx;
    memset(blocks[k % 8], (int)(base + k), TD_CD_USER_BYTES);
    blocks[k % 8][0] = (uint8_t)(k * 3U);
    return blocks[k % 8];
}

static void test_drive_cd(void)
{
    td_scsi_t t;
    td_scsi_init(&t);
    td_scsi_set_disk(&t, 0, 128, false, "Answers");
    td_scsi_set_drive(&t, 1, "Virtual DVD-ROM", NULL);
    assert(t.lun_count == 2);
    assert(RUN(&t, 1, 0x12, 0, 0, 0, 36) == TD_SCSI_GOOD && buf[0] == 0x05 && buf[1] == 0x80 && buf[2] == 0x00);
    assert(RUN(&t, 1, 0x00) == TD_SCSI_CHECK);
    check(&t, 1, 0x02, 0x3A, 0x01);  /* tray closed, no disc */
    assert(RUN(&t, 1, 0x23, 0, 0, 0, 0, 0, 0, 0, 12) == TD_SCSI_GOOD && plan.length == 12 &&
           buf[3] == 8 && be32(&buf[4]) == TD_DISC_DVD9_BLOCKS && buf[8] == 0x03 && be24(&buf[9]) == 2048);
    assert(RUN(&t, 1, 0x46, 0, 0, 0, 0, 0, 0, 1, 0) == TD_SCSI_GOOD && be16(&buf[6]) == 0x0000);
    /* Empty drive: Feature 0x0107 (Real-Time Streaming) must be non-persistent and non-current when no disc is loaded. */
    assert(RUN(&t, 1, 0x46, 2, 0x01, 0x07, 0, 0, 0, 1, 0) == TD_SCSI_GOOD && be16(&buf[8]) == 0x0107 &&
           (buf[10] >> 2) == 3 && (buf[10] & 0x03U) == 0x00U);

    td_disc_t cd;
    assert(td_disc_make(151U * 2048U, TD_DISC_AUTO, &cd) == TD_DISC_OK && cd.kind == TD_DISC_CD);
    assert(!td_scsi_put_disc(&t, 1, &cd));  /* the tray is closed */
    assert(RUN(&t, 1, 0x1B, 0, 0, 0, 0x02) == TD_SCSI_GOOD && t.lun[1].tray_open);  /* host opens it */
    assert(RUN(&t, 1, 0x00) == TD_SCSI_CHECK);
    check(&t, 1, 0x02, 0x3A, 0x02);
    assert(td_scsi_put_disc(&t, 1, &cd) && td_scsi_tray(&t, 1, false));
    /* GESN 4-byte header probe (alloc < 5) must NOT clear the pending media event. */
    assert(RUN(&t, 1, 0x4A, 1, 0, 0, 0x10, 0, 0, 0, 4) == TD_SCSI_GOOD && plan.length == 4 && buf[2] == 4);
    assert(t.lun[1].media_event == TD_MEDIA_EVENT_NEW);
    /* GESN and GET CONFIGURATION run through a pending UNIT ATTENTION and do not clear it. */
    assert(RUN(&t, 1, 0x4A, 1, 0, 0, 0x10, 0, 0, 0, 8) == TD_SCSI_GOOD);
    assert(buf[2] == 4 && buf[4] == 2 && buf[5] == 0x02);  /* media class: new media, present, tray shut */
    assert(RUN(&t, 1, 0x4A, 1, 0, 0, 0x10, 0, 0, 0, 8) == TD_SCSI_GOOD && buf[4] == 0);  /* reported once */
    assert(RUN(&t, 1, 0x4A, 0, 0, 0, 0x10, 0, 0, 0, 8) == TD_SCSI_CHECK);              /* async: no */
    /* GET CONFIGURATION and GESN must preserve stored sense (MMC-5 §6.5). */
    assert(RUN(&t, 1, 0x46, 0, 0, 0, 0, 0, 0, 1, 0) == TD_SCSI_GOOD);
    assert(RUN(&t, 1, 0x4A, 1, 0, 0, 0x10, 0, 0, 0, 8) == TD_SCSI_GOOD);
    sense_is(&t, 1, 0x05, 0x24, 0x00);
    assert(RUN(&t, 1, 0x00) == TD_SCSI_CHECK);
    check(&t, 1, 0x06, 0x28, 0x00);
    assert(RUN(&t, 1, 0x00) == TD_SCSI_GOOD);

    /* GET CONFIGURATION: CD-ROM current; random readable, CD read, real-time streaming current; no 0x001D. */
    assert(RUN(&t, 1, 0x46, 0, 0, 0, 0, 0, 0, 1, 0) == TD_SCSI_GOOD && be16(&buf[6]) == 0x0008);
    unsigned seen = 0;
    for (uint32_t at = 8; at < 4 + be32(buf); at += 4U + buf[at + 3]) {
        uint16_t code = be16(&buf[at]);
        bool current = buf[at + 2] & 1;
        assert(code != 0x001D);  /* Multi-Read omitted for ROM-only drive */
        if (code == 0x0000) { assert(be16(&buf[at + 4]) == 0x0010 && !(buf[at + 6] & 1) && (buf[at + 10] & 1)); }
        if (code == 0x0001) { assert(be32(&buf[at + 4]) == 8); }  /* USB */
        if (code == 0x0003) { assert(current && buf[at + 4] == 0x39); }  /* tray, Load, Eject, Lock */
        if (code == 0x0010) { assert(current && be32(&buf[at + 4]) == 2048 && be16(&buf[at + 8]) == 1); }
        if (code == 0x001E) { assert(current && (buf[at + 4] & 0x02)); }
        if (code == 0x001F) { assert(!current); }
        if (code == 0x0107) { assert(current && (buf[at + 2] >> 2) == 3 && !(buf[at + 2] & 0x02U)); }
        seen++;
    }
    assert(seen == 9);
    assert(RUN(&t, 1, 0x46, 1, 0, 0, 0, 0, 0, 1, 0) == TD_SCSI_GOOD);  /* current only: DVD read left out */
    for (uint32_t at = 8; at < 4 + be32(buf); at += 4U + buf[at + 3]) { assert(be16(&buf[at]) != 0x001F); }
    assert(RUN(&t, 1, 0x46, 2, 0, 0x1E, 0, 0, 0, 1, 0) == TD_SCSI_GOOD && be32(buf) == 4 + 8 && be16(&buf[8]) == 0x1E);

    assert(RUN(&t, 1, 0x25) == TD_SCSI_GOOD && be32(buf) == 150 && be32(&buf[4]) == 2048);
    assert(RUN(&t, 1, 0x23, 0, 0, 0, 0, 0, 0, 0, 252) == TD_SCSI_GOOD && plan.length == 12 &&
           buf[3] == 8 && be32(&buf[4]) == 151 && buf[8] == 0x02 && be24(&buf[9]) == 2048);
    /* TOC format 0 in LBA and MSF: lead-out at block 151 = 00:04:01. */
    assert(RUN(&t, 1, 0x43, 0, 0, 0, 0, 0, 0, 0, 100) == TD_SCSI_GOOD && be16(buf) == 18 && buf[2] == 1 &&
           buf[5] == 0x14 && buf[6] == 1 && be32(&buf[8]) == 0 && buf[14] == 0xAA && be32(&buf[16]) == 151);
    assert(RUN(&t, 1, 0x43, 2, 0, 0, 0, 0, 0, 0, 100) == TD_SCSI_GOOD && buf[9] == 0 && buf[10] == 2 &&
           buf[11] == 0 && buf[17] == 0 && buf[18] == 4 && buf[19] == 1);
    assert(RUN(&t, 1, 0x43, 0, 0, 0, 0, 0, 0xAA, 0, 100) == TD_SCSI_GOOD && be16(buf) == 10);
    assert(RUN(&t, 1, 0x43, 0, 0, 0, 0, 0, 2, 0, 100) == TD_SCSI_CHECK);
    assert(RUN(&t, 1, 0x43, 0, 1, 0, 0, 0, 0, 0, 100) == TD_SCSI_GOOD && be16(buf) == 10 && buf[6] == 1);
    /* Full TOC: A0 (first track 1, CD-ROM), A1 (last track 1), A2 (lead-out 00:04:01), track 1 at 00:02:00. */
    assert(RUN(&t, 1, 0x43, 2, 2, 0, 0, 0, 0, 0, 100) == TD_SCSI_GOOD && be16(buf) == 46 && plan.length == 48);
    const uint8_t *d = &buf[4];
    assert(d[0] == 1 && d[1] == 0x14 && d[3] == 0xA0 && d[8] == 1 && d[9] == 0x00);
    assert(d[14] == 0xA1 && d[19] == 1 && d[25] == 0xA2 && d[30] == 0 && d[31] == 4 && d[32] == 1);
    assert(d[36] == 0x01 && d[41] == 0 && d[42] == 2 && d[43] == 0);
    for (uint8_t f = 3; f <= 6; f++) { assert(RUN(&t, 1, 0x43, 0, f, 0, 0, 0, 0, 0, 100) == TD_SCSI_CHECK); }
    assert(RUN(&t, 1, 0x43, 0, 0, 0, 0, 0, 0, 0, 100, 0x80) == TD_SCSI_GOOD && be16(buf) == 46);  /* SFF-8020i */

    assert(RUN(&t, 1, 0x51, 0, 0, 0, 0, 0, 0, 0, 34) == TD_SCSI_GOOD && plan.length == 34 && buf[2] == 0x0E &&
           buf[4] == 1 && buf[8] == 0x00 && be32(&buf[16]) == 0xFFFFFFFFU);
    assert(RUN(&t, 1, 0x52, 1, 0, 0, 0, 1, 0, 0, 36) == TD_SCSI_GOOD && buf[5] == 0x04 && buf[6] == 0x01 &&
           be32(&buf[24]) == 151 && be32(&buf[20]) == 0);
    assert(RUN(&t, 1, 0x52, 0, 0, 0, 0, 150, 0, 0, 36) == TD_SCSI_GOOD);
    assert(RUN(&t, 1, 0x52, 0, 0, 0, 0, 151, 0, 0, 36) == TD_SCSI_CHECK);
    assert(RUN(&t, 1, 0x52, 1, 0, 0, 0, 2, 0, 0, 36) == TD_SCSI_CHECK);
    assert(RUN(&t, 1, 0xAD, 0, 0, 0, 0, 0, 0, 0, 0x08, 0x04) == TD_SCSI_CHECK);
    check(&t, 1, 0x05, 0x30, 0x02);
    assert(RUN(&t, 1, 0x44, 2, 0, 0, 0, 16, 0, 0, 8) == TD_SCSI_GOOD && buf[0] == 1 && buf[5] == 0 &&
           buf[6] == 2 && buf[7] == 16);

    /* READ CD: whole raw sectors, synthesized across chunk boundaries exactly as the codec makes them. */
    assert(RUN(&t, 1, 0xBE, 0, 0, 0, 0, 16, 0, 0, 3, 0xF8, 0x01) == TD_SCSI_GOOD);
    assert(plan.dir == TD_DIR_IN && plan.stream && plan.cd && plan.lba == 16 && plan.count == 3 &&
           plan.unit == 2448 && plan.length == 3U * 2448U);
    static uint8_t stream[3 * 2448], want[3 * 2448], frame[TD_CD_FRAME_BYTES], sector[2448 + 296];
    uint32_t base = 40;
    for (uint32_t k = 0; k < 3; k++) {
        uint8_t raw[TD_CD_FRAME_BYTES], q[TD_CD_SUBQ_BYTES];
        td_cd_mode1(16 + k, user_block(&base, k), raw);
        memcpy(&want[k * 2448], raw, sizeof(raw));
        td_cd_track_t tr = {1, 4, 0};
        td_cd_subq(&tr, 16 + k, q);
        td_cd_sub_raw(q, false, &want[k * 2448 + 2352]);
    }
    static const uint32_t cuts[] = {0, 1000, 2448, 4000, 7344};
    for (size_t i = 0; i + 1 < sizeof(cuts) / sizeof(cuts[0]); i++) {
        td_span_t s = td_scsi_stream_span(&plan, cuts[i], cuts[i + 1] - cuts[i]);
        assert(s.first == cuts[i] / 2448 && s.last <= 3 && s.last > s.first);
        assert(td_scsi_fill_cd(&plan, cuts[i], &stream[cuts[i]], cuts[i + 1] - cuts[i], user_block, &base,
                               frame, sector));
    }
    assert(memcmp(stream, want, sizeof(want)) == 0);
    /* Single multi-sector fill_cd: interior sectors emit directly into out, final sector still lands in sector[]. */
    memset(stream, 0, sizeof(stream));
    memset(sector, 0xA5, sizeof(sector));
    assert(td_scsi_fill_cd(&plan, 0, stream, sizeof(stream), user_block, &base, frame, sector));
    assert(memcmp(stream, want, sizeof(want)) == 0);
    assert(memcmp(sector, &want[2 * 2448], 2448) == 0);
    assert(RUN(&t, 1, 0xBE, 0x04, 0, 0, 0, 16, 0, 0, 1, 0x10) == TD_SCSI_CHECK);  /* expects CD-DA */
    check(&t, 1, 0x05, 0x64, 0x00);
    assert(RUN(&t, 1, 0xBE, 0, 0, 0, 0, 16, 0, 0, 1, 0x88) == TD_SCSI_CHECK);  /* sync without header */
    check(&t, 1, 0x05, 0x24, 0x00);
    assert(RUN(&t, 1, 0xBE, 0, 0, 0, 0, 150, 0, 0, 2, 0x10) == TD_SCSI_CHECK);
    check(&t, 1, 0x05, 0x21, 0x00);
    assert(RUN(&t, 1, 0xBE, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 1, 0x10) == TD_SCSI_CHECK);  /* LBA -1: pre-gap */
    assert(RUN(&t, 1, 0xB9, 0, 0, 0, 2, 16, 0, 2, 18, 0x10) == TD_SCSI_GOOD && plan.lba == 16 && plan.count == 2 &&
           plan.unit == 2048);
    assert(RUN(&t, 1, 0xB9, 0, 0, 0, 2, 18, 0, 2, 16, 0x10) == TD_SCSI_CHECK);
    /* READ CD MSF: S >= 60 or F >= 75 must fail with 05/24/00. */
    assert(RUN(&t, 1, 0xB9, 0, 0, 0, 60, 0, 0, 60, 1, 0x10) == TD_SCSI_CHECK);
    check(&t, 1, 0x05, 0x24, 0x00);
    assert(RUN(&t, 1, 0xB9, 0, 0, 0, 2, 75, 0, 3, 0, 0x10) == TD_SCSI_CHECK);
    check(&t, 1, 0x05, 0x24, 0x00);
    assert(RUN(&t, 1, 0xB9, 0, 0, 0, 2, 0, 0, 60, 0, 0x10) == TD_SCSI_CHECK);
    check(&t, 1, 0x05, 0x24, 0x00);
    assert(RUN(&t, 1, 0xB9, 0, 0, 0, 2, 0, 0, 2, 75, 0x10) == TD_SCSI_CHECK);
    check(&t, 1, 0x05, 0x24, 0x00);
    assert(RUN(&t, 1, 0xBE, 0, 0, 0, 0, 16, 0, 0, 1, 0x00) == TD_SCSI_GOOD && plan.dir == TD_DIR_NONE);

    /* READ SUB-CHANNEL: current position is the last block read (block 17 of READ CD MSF above). */
    assert(RUN(&t, 1, 0x42, 0, 0x40, 1, 0, 0, 0, 0, 16) == TD_SCSI_GOOD && buf[1] == 0x15 && be16(&buf[2]) == 12 &&
           buf[4] == 1 && buf[5] == 0x14 && buf[6] == 1 && be32(&buf[8]) == 17 && be32(&buf[12]) == 17);
    assert(RUN(&t, 1, 0x42, 0, 0x00, 1, 0, 0, 0, 0, 16) == TD_SCSI_GOOD && be16(&buf[2]) == 0);
    assert(RUN(&t, 1, 0x42, 0, 0x40, 2, 0, 0, 0, 0, 24) == TD_SCSI_GOOD && be16(&buf[2]) == 20 && buf[8] == 0);
    assert(RUN(&t, 1, 0x42, 0, 0x40, 3, 0, 0, 2, 0, 24) == TD_SCSI_CHECK);

    /* Page 1Dh is not offered (no layout is claimed for it): refused. Page 3Fh lists the pages offered, in order. */
    assert(RUN(&t, 1, 0x5A, 0x08, 0x1D, 0, 0, 0, 0, 0, 255) == TD_SCSI_CHECK);
    check(&t, 1, 0x05, 0x24, 0x00);
    assert(RUN(&t, 1, 0x5A, 0x08, 0x3F, 0, 0, 0, 0, 0, 255) == TD_SCSI_GOOD && plan.length == 8 + 12 + 8 + 12 + 32 &&
           buf[8] == 0x01 && buf[20] == 0x0D && buf[28] == 0x1A && buf[40] == 0x2A);
    /* Mode page 2A, lock: the host locks the tray; the drive will not open it; eject request instead. */
    assert(RUN(&t, 1, 0x5A, 0x08, 0x2A, 0, 0, 0, 0, 0, 255) == TD_SCSI_GOOD && buf[8] == 0x2A && buf[9] == 30 &&
           buf[10] == 0x08 && buf[14] == 0x29 && buf[3] == 0);
    assert(RUN(&t, 1, 0x1A, 0x08, 0x2A, 0, 255) == TD_SCSI_GOOD && buf[2] == 0);
    assert(RUN(&t, 1, 0x1E, 0, 0, 0, 1) == TD_SCSI_GOOD);
    assert(RUN(&t, 1, 0x5A, 0x08, 0x2A, 0, 0, 0, 0, 0, 255) == TD_SCSI_GOOD && buf[14] == 0x2B);
    assert(!td_scsi_tray(&t, 1, true) && !t.lun[1].tray_open);
    td_scsi_eject_request(&t, 1);
    assert(RUN(&t, 1, 0x4A, 1, 0, 0, 0x16, 0, 0, 0, 8) == TD_SCSI_GOOD && buf[2] == 4 && buf[4] == 1);
    assert(RUN(&t, 1, 0x1B, 0, 0, 0, 0x02) == TD_SCSI_CHECK);
    check(&t, 1, 0x05, 0x53, 0x02);
    assert(RUN(&t, 1, 0x1E) == TD_SCSI_GOOD && RUN(&t, 1, 0x1B, 1, 0, 0, 0x02) == TD_SCSI_GOOD);
    assert(t.lun[1].tray_open && RUN(&t, 1, 0x4A, 1, 0, 0, 0x10, 0, 0, 0, 8) == TD_SCSI_GOOD &&
           buf[4] == 3 && buf[5] == 0x01);  /* media removal, tray open */
    assert(RUN(&t, 1, 0xBD, 0, 0, 0, 0, 0, 0, 0, 0, 8) == TD_SCSI_GOOD && buf[1] == 0x10);
    assert(RUN(&t, 1, 0x1B, 0, 0, 0, 0x03) == TD_SCSI_GOOD && !t.lun[1].tray_open);  /* host closes: same CD */
    assert(RUN(&t, 1, 0x28, 0, 0, 0, 0, 0, 0, 0, 1) == TD_SCSI_CHECK);
    check(&t, 1, 0x06, 0x28, 0x00);

    /* Power, speed, performance, region state, streaming. */
    assert(RUN(&t, 1, 0x1B, 0, 0, 0, 0x30) == TD_SCSI_GOOD);
    /* GESN 4-byte probe does not clear pending power event. */
    assert(RUN(&t, 1, 0x4A, 1, 0, 0, 0x14, 0, 0, 0, 4) == TD_SCSI_GOOD && plan.length == 4 && buf[2] == 2);
    assert(t.lun[1].power_event == 1);
    assert(RUN(&t, 1, 0x4A, 1, 0, 0, 0x14, 0, 0, 0, 8) == TD_SCSI_GOOD && buf[2] == 2 && buf[4] == 1 && buf[5] == 3);
    assert(RUN(&t, 1, 0xBB, 0, 0, 176) == TD_SCSI_GOOD && t.lun[1].read_kbps == 176);
    /* Mode Page 0x2A: Maximum Read Speed stays fixed at 1385 while Current Read Speed tracks read_kbps (176). */
    assert(RUN(&t, 1, 0x5A, 0x08, 0x2A, 0, 0, 0, 0, 0, 255) == TD_SCSI_GOOD &&
           be16(&buf[16]) == 1385 && be16(&buf[22]) == 176);
    assert(RUN(&t, 1, 0xBB, 0, 0xFF, 0xFF) == TD_SCSI_GOOD && t.lun[1].read_kbps == 1385);
    assert(RUN(&t, 1, 0xAC, 0x10, 0, 0, 0, 0, 0, 0, 0, 1, 0x00) == TD_SCSI_GOOD && be32(buf) == 20 &&
           be32(&buf[12]) == 1385 && be32(&buf[16]) == 150);
    assert(RUN(&t, 1, 0xAC, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0x03) == TD_SCSI_GOOD && be32(buf) == 4);
    assert(RUN(&t, 1, 0xA4, 0, 0, 0, 0, 0, 0, 0, 0, 8, 0x08) == TD_SCSI_GOOD && buf[4] == 0x25 && buf[5] == 0xFF);
    assert(RUN(&t, 1, 0xA4, 0, 0, 0, 0, 0, 0, 0, 0, 8, 0x00) == TD_SCSI_CHECK);
    uint8_t ss[16] = {0xB6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 28};
    assert(run(&t, 1, ss) == TD_SCSI_GOOD && plan.dir == TD_DIR_OUT && plan.length == 28);
    assert(td_scsi_data_out(&t, 1, ss, buf, 28) == TD_SCSI_GOOD);
    assert(RUN(&t, 1, 0x2A, 0, 0, 0, 0, 0, 0, 0, 1) == TD_SCSI_CHECK);  /* WRITE refused with DATA PROTECT */
    check(&t, 1, 0x07, 0x27, 0x00);
    assert(RUN(&t, 1, 0x0A, 0, 0, 0, 1) == TD_SCSI_CHECK);
    check(&t, 1, 0x07, 0x27, 0x00);
    assert(RUN(&t, 1, 0xAA, 0, 0, 0, 0, 0, 0, 0, 0, 1) == TD_SCSI_CHECK);
    check(&t, 1, 0x07, 0x27, 0x00);
    assert(RUN(&t, 1, 0x8A, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1) == TD_SCSI_CHECK);
    check(&t, 1, 0x07, 0x27, 0x00);
    assert(t.rejected_writes == 4);
    assert(RUN(&t, 1, 0x00) == TD_SCSI_GOOD);
    assert(RUN(&t, 1, 0x28, 0, 0, 0, 0, 0, 0, 0, 1) == TD_SCSI_GOOD);
    assert(plan.dir == TD_DIR_IN && plan.length == 2048);

    /* Bus reset: power-on attention once (not for INQUIRY), locks released. */
    assert(RUN(&t, 1, 0x1E, 0, 0, 0, 1) == TD_SCSI_GOOD);
    td_scsi_bus_reset(&t);
    assert(!t.lun[1].locked && RUN(&t, 1, 0x12, 0, 0, 0, 36) == TD_SCSI_GOOD);
    assert(RUN(&t, 1, 0x00) == TD_SCSI_CHECK);
    check(&t, 1, 0x06, 0x29, 0x00);
    assert(RUN(&t, 1, 0x00) == TD_SCSI_GOOD && RUN(&t, 0, 0x00) == TD_SCSI_GOOD);  /* the disk: no attention */
    td_scsi_bus_reset(&t);
    sense_is(&t, 1, 0x06, 0x29, 0x00);  /* REQUEST SENSE reports and clears it */
    assert(RUN(&t, 1, 0x00) == TD_SCSI_GOOD);
    puts("PASS td_scsi CD-ROM: tray, attention, GESN media/power, GET CONFIGURATION, TOC 0/1/2, disc/track info, "
         "READ HEADER, READ CD/MSF raw frames, sub-channel, lock + eject request, speed/performance/RPC");
}

static void test_drive_dvd(void)
{
    td_scsi_t t;
    td_scsi_init(&t);
    td_scsi_set_drive(&t, 0, "Virtual DVD-ROM", NULL);
    td_disc_t dvd;
    assert(td_disc_make(2500000ULL * 2048U, TD_DISC_AUTO, &dvd) == TD_DISC_OK && dvd.kind == TD_DISC_DVD &&
           dvd.layers == 2 && dvd.layer0 == 1250000 && dvd.layer0 % 16 == 0);
    assert(td_scsi_tray(&t, 0, true) && td_scsi_put_disc(&t, 0, &dvd) && td_scsi_tray(&t, 0, false));
    assert(RUN(&t, 0, 0x00) == TD_SCSI_CHECK && RUN(&t, 0, 0x00) == TD_SCSI_GOOD);
    assert(RUN(&t, 0, 0x46, 0, 0, 0x10, 0, 0, 0, 1, 0) == TD_SCSI_GOOD && be16(&buf[6]) == 0x0010 &&
           be16(&buf[8]) == 0x0010 && be16(&buf[16]) == 16);  /* random readable from 0010: blocking 16 */
    assert(RUN(&t, 0, 0x25) == TD_SCSI_GOOD && be32(buf) == 2499999);
    assert(RUN(&t, 0, 0x23, 0, 0, 0, 0, 0, 0, 0, 12) == TD_SCSI_GOOD && plan.length == 12 &&
           be32(&buf[4]) == 2500000 && buf[8] == 0x02 && be24(&buf[9]) == 2048);
    assert(RUN(&t, 0, 0xAD, 0, 0, 0, 0, 0, 0, 0, 0x08, 0x04) == TD_SCSI_GOOD && plan.length == 2052);
    assert(be16(buf) == 2050 && buf[4] == 0x01 && buf[6] == 0x31 && buf[7] == 0x10);
    uint32_t start = be24(&buf[9]), end = be24(&buf[13]), end0 = be24(&buf[17]);
    assert(start == 0x30000 && end0 == 0x30000 + 1250000 - 1);
    assert(end == (~end0 & 0xFFFFFFU) + (2500000 - 1250000) - 1);
    assert((end0 - start + 1) + (end - (~end0 & 0xFFFFFFU) + 1) == 2500000);  /* both layers = capacity */
    assert(RUN(&t, 0, 0xAD, 0, 0, 0, 0, 0, 1, 0, 0x08, 0x04) == TD_SCSI_GOOD);  /* layer 1 */
    assert(RUN(&t, 0, 0xAD, 0, 0, 0, 0, 0, 2, 0, 0x08, 0x04) == TD_SCSI_CHECK);
    assert(RUN(&t, 0, 0xAD, 0, 0, 0, 0, 0, 0, 0x01, 0, 8) == TD_SCSI_GOOD && buf[4] == 0 && buf[5] == 0);
    assert(RUN(&t, 0, 0xAD, 0, 0, 0, 0, 0, 0, 0xFF, 0, 255) == TD_SCSI_GOOD && be16(buf) == 22 && buf[4] == 0 &&
           buf[5] == 0x40 && be16(&buf[6]) == 2052 &&
           buf[8] == 0x01 && be16(&buf[10]) == 8 &&
           buf[12] == 0x04 && be16(&buf[14]) == 2052 &&
           buf[16] == 0x05 && be16(&buf[18]) == 8 &&
           buf[20] == 0xFF && be16(&buf[22]) == 24);
    assert(RUN(&t, 0, 0xAD, 0, 0, 0, 0, 0, 0, 0x02, 0, 255) == TD_SCSI_CHECK);  /* disc key: no CSS */
    assert(RUN(&t, 0, 0xAD, 0x01, 0, 0, 0, 0, 0, 0, 0, 255) == TD_SCSI_CHECK);  /* BD */
    assert(RUN(&t, 0, 0xBE, 0, 0, 0, 0, 0, 0, 0, 1, 0x10) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x30, 0x02);
    assert(RUN(&t, 0, 0x43, 2, 2, 0, 0, 0, 0, 0, 100) == TD_SCSI_CHECK);  /* no full TOC on a DVD */
    assert(RUN(&t, 0, 0x43, 0, 0, 0, 0, 0, 0, 0, 100) == TD_SCSI_GOOD && be32(&buf[16]) == 2500000);
    /* READ TOC MSF on DVD clamps lead-out at FF:3B:4A (255:59:74) per MMC-5 §6.26.2.2. */
    assert(RUN(&t, 0, 0x43, 2, 0, 0, 0, 0, 0, 0, 100) == TD_SCSI_GOOD &&
           buf[16] == 0 && buf[17] == 0xFF && buf[18] == 59 && buf[19] == 74);
    assert(RUN(&t, 0, 0x52, 1, 0, 0, 0, 1, 0, 0, 36) == TD_SCSI_GOOD && be32(&buf[20]) == 16);
    assert(RUN(&t, 0, 0xA8, 0, 0, 0x26, 0x25, 0x9F, 0, 0, 0, 1) == TD_SCSI_GOOD && plan.lba == 2499999 &&
           plan.unit == 2048);

    /* Single-layer DVD-5: Format 0x00 leaves End PSN of Layer 0 (bytes 16..19) zero (ECMA-267 §29.2.1),
     * and READ TOC MSF with ~200 min (900000 blocks) encodes minute 200 directly without capping at 99. */
    td_disc_t dvd5;
    assert(td_disc_make(900000ULL * 2048U, TD_DISC_AUTO, &dvd5) == TD_DISC_OK && dvd5.kind == TD_DISC_DVD &&
           dvd5.layers == 1);
    assert(td_scsi_tray(&t, 0, true) && td_scsi_put_disc(&t, 0, &dvd5) && td_scsi_tray(&t, 0, false));
    assert(RUN(&t, 0, 0x00) == TD_SCSI_CHECK && RUN(&t, 0, 0x00) == TD_SCSI_GOOD);
    assert(RUN(&t, 0, 0xAD, 0, 0, 0, 0, 0, 0, 0, 0x08, 0x04) == TD_SCSI_GOOD && plan.length == 2052);
    assert(buf[6] == 0x01 && buf[7] == 0x00 &&
           be24(&buf[9]) == 0x30000 && be24(&buf[13]) == 0x30000 + 900000 - 1 &&
           buf[16] == 0 && buf[17] == 0 && buf[18] == 0 && buf[19] == 0);
    assert(RUN(&t, 0, 0x43, 2, 0, 0, 0, 0, 0, 0, 100) == TD_SCSI_GOOD &&
           buf[16] == 0 && buf[17] == 200 && buf[18] == 2 && buf[19] == 0);

    td_disc_t d;
    assert(td_disc_make(1000, TD_DISC_AUTO, &d) == TD_DISC_BAD_SIZE);
    assert(td_disc_make(4000000ULL * 2048U, TD_DISC_AUTO, &d) == TD_DISC_OK && d.layers == 2);
    assert(td_disc_make(4173825ULL * 2048U, TD_DISC_AUTO, &d) == TD_DISC_TOO_BIG);
    assert(td_disc_make(2295104ULL * 2048U, TD_DISC_AUTO, &d) == TD_DISC_OK && d.layers == 1);
    assert(td_disc_make(359849ULL * 2048U, TD_DISC_AUTO, &d) == TD_DISC_OK && d.kind == TD_DISC_CD);
    assert(td_disc_make(359850ULL * 2048U, TD_DISC_AUTO, &d) == TD_DISC_OK && d.kind == TD_DISC_DVD);
    assert(td_disc_make(400000ULL * 2048U, TD_DISC_WANT_CD, &d) == TD_DISC_OK && d.kind == TD_DISC_CD);
    assert(td_disc_make(449850ULL * 2048U, TD_DISC_WANT_CD, &d) == TD_DISC_TOO_BIG);
    assert(td_disc_make(151U * 2048U, TD_DISC_WANT_DVD, &d) == TD_DISC_OK && d.kind == TD_DISC_DVD);
    puts("PASS td_scsi DVD-ROM: dual layer OTP physical format, copyright, structure list, profile 0010, "
         "CD-only commands refused, disc sizes and medium choice");
}

/* The image, the answer disk and the tools disk: REPORT LUNS lists all three in order, and the count follows the
 * highest LUN configured. */
static void test_three_luns(void)
{
    td_scsi_t t;
    td_scsi_init(&t);
    td_scsi_set_disk(&t, 0, 128, false, "Readonly profile");
    td_scsi_set_disk(&t, 1, 96, false, "T-Dongle answers");
    td_scsi_set_disk(&t, 2, 64, false, "T-Dongle tools");
    assert(t.lun_count == 3 && TD_SCSI_LUNS >= 3);
    assert(RUN(&t, 0, 0xA0, 0, 0, 0, 0, 0, 0, 0, 0, 64) == TD_SCSI_GOOD && be32(buf) == 24 && plan.length == 32);
    for (unsigned i = 0; i < 3; i++) { assert(buf[8 + 8 * i + 1] == i); }
    assert(RUN(&t, 2, 0x12, 0, 0, 0, 36) == TD_SCSI_GOOD && buf[0] == 0x00 && (buf[1] & 0x80));
    assert(!memcmp(&buf[16], "T-Dongle tools  ", 16));
    assert(RUN(&t, 2, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0) == TD_SCSI_GOOD && be32(buf) == 63 && be32(&buf[4]) == 512);
    /* Each LUN has a distinct VPD 0x80 serial and VPD 0x83 T10 designator. */
    assert(RUN(&t, 0, 0x12, 1, 0x80, 0, 255) == TD_SCSI_GOOD && !memcmp(&buf[4], "TDLOCAL00000-L0", 15));
    assert(RUN(&t, 1, 0x12, 1, 0x80, 0, 255) == TD_SCSI_GOOD && !memcmp(&buf[4], "TDLOCAL00000-L1", 15));
    assert(RUN(&t, 2, 0x12, 1, 0x83, 0, 255) == TD_SCSI_GOOD && !memcmp(&buf[16], "TDLOCAL00000-L2", 15));
    td_scsi_set_off(&t, 2);
    assert(t.lun_count == 2);
    assert(RUN(&t, 0, 0xA0, 0, 0, 0, 0, 0, 0, 0, 0, 64) == TD_SCSI_GOOD && be32(buf) == 16);
    assert(RUN(&t, 2, 0xA0, 0, 0, 0, 0, 0, 0, 0, 0, 64) == TD_SCSI_GOOD && be32(buf) == 16);
    assert(RUN(&t, 2, 0x00) == TD_SCSI_CHECK);  /* gone: past the count */
    puts("PASS td_scsi three LUNs: REPORT LUNS lists them in order, the count follows the highest configured LUN");
}

/* CDBs with addresses the RUN macro cannot spell: a 10-byte one with a 32-bit LBA and a 16-bit count, a 16-byte one
 * with a 64-bit LBA and a 32-bit count (READ/WRITE/VERIFY/SYNCHRONIZE CACHE share the layout). */
static int run10(td_scsi_t *t, uint8_t op, uint32_t lba, uint16_t count)
{
    uint8_t c[16] = {op};
    for (int i = 0; i < 4; i++) { c[2 + i] = (uint8_t)(lba >> (24 - 8 * i)); }
    c[7] = (uint8_t)(count >> 8);
    c[8] = (uint8_t)count;
    return run(t, 0, c);
}
static int run16(td_scsi_t *t, uint8_t op, uint64_t lba, uint32_t count)
{
    uint8_t c[16] = {op};
    for (int i = 0; i < 8; i++) { c[2 + i] = (uint8_t)(lba >> (56 - 8 * i)); }
    for (int i = 0; i < 4; i++) { c[10 + i] = (uint8_t)(count >> (24 - 8 * i)); }
    return run(t, 0, c);
}

/* Reader mode: the whole TF card as the disk of a USB card reader, with the product td_usb gives it. It is the same SBC
 * disk as every image: removable, direct access, writable unless staged read-only (then WP and DATA PROTECT), the
 * capacity of real cards up to UINT32_MAX blocks (READ CAPACITY (10) exact, (16) the same in 64 bits, LBPME 0), no
 * cache (WCE 0, SYNCHRONIZE CACHE GOOD), no FORMAT UNIT / UNMAP / WRITE SAME, and the host's eject empties the slot
 * (02/3A/00) until it loads it again (06/28/00); refused while the host prevents removal (05/53/02). */
static void test_reader_disk(void)
{
    td_scsi_t t;
    td_scsi_init(&t);
    /* A "32 GB" SDHC card, a 2 TB SDXC card (2,000,000,000,000 bytes), and the largest map (2 TiB - 512 bytes). */
    static const uint32_t cards[] = {62333952U, 3906250000U, UINT32_MAX};
    for (size_t k = 0; k < sizeof(cards) / sizeof(cards[0]); k++) {
        uint32_t n = cards[k], last = n - 1U;
        td_scsi_set_disk(&t, 0, n, true, "TF card reader");
        assert(RUN(&t, 0, 0x12, 0, 0, 0, 36) == TD_SCSI_GOOD && plan.length == 36);
        assert(buf[0] == 0x00 && buf[1] == 0x80 && !memcmp(&buf[8], "TDLOCAL ", 8) &&
               !memcmp(&buf[16], "TF card reader  ", 16));
        assert(RUN(&t, 0, 0x00) == TD_SCSI_GOOD);  /* ready at once: no attention for a disk */
        assert(RUN(&t, 0, 0x25) == TD_SCSI_GOOD && plan.length == 8 && be32(buf) == last && be32(&buf[4]) == 512);
        assert(RUN(&t, 0, 0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32) == TD_SCSI_GOOD && plan.length == 32);
        assert(be32(buf) == 0 && be32(&buf[4]) == last && be32(&buf[8]) == 512 && buf[12] == 0 && buf[13] == 0 &&
               (buf[14] & 0x80) == 0);  /* no protection, 1 logical per physical block, LBPME 0 */
        assert(RUN(&t, 0, 0x23, 0, 0, 0, 0, 0, 0, 0, 12) == TD_SCSI_GOOD && be32(&buf[4]) == n && buf[8] == 0x02 &&
               be24(&buf[9]) == 512);
        assert(RUN(&t, 0, 0x1A, 0, 0x3F, 0, 255) == TD_SCSI_GOOD && buf[2] == 0x00 && buf[3] == 8 &&
               be32(&buf[4]) == n && be24(&buf[9]) == 512);  /* WP 0, block descriptor: the card's sectors */
        /* The last sector reads and writes with the 16- and 10-byte CDBs; one past it, or an LBA past 32 bits, is out
         * of range. */
        assert(run16(&t, 0x88, last, 1) == TD_SCSI_GOOD && plan.dir == TD_DIR_IN && plan.stream && plan.lba == last &&
               plan.count == 1 && plan.unit == 512 && plan.length == 512);
        assert(run10(&t, 0x28, last, 1) == TD_SCSI_GOOD && plan.lba == last && plan.count == 1);
        assert(run16(&t, 0x8A, last, 1) == TD_SCSI_GOOD && plan.dir == TD_DIR_OUT && plan.stream &&
               plan.lba == last && plan.length == 512);
        assert(run10(&t, 0x2A, last - 7U, 8) == TD_SCSI_GOOD && plan.dir == TD_DIR_OUT && plan.lba == last - 7U &&
               plan.length == 4096);
        assert(run16(&t, 0x88, last, 2) == TD_SCSI_CHECK);
        check(&t, 0, 0x05, 0x21, 0x00);
        assert(run16(&t, 0x8A, (uint64_t)n, 1) == TD_SCSI_CHECK);
        check(&t, 0, 0x05, 0x21, 0x00);
        assert(run16(&t, 0x88, 1ULL << 32, 1) == TD_SCSI_CHECK);
        check(&t, 0, 0x05, 0x21, 0x00);
        /* SYNCHRONIZE CACHE (10) and (16): GOOD for the whole medium (0, 0) and the last block; out of range 05/21. */
        assert(run10(&t, 0x35, 0, 0) == TD_SCSI_GOOD && plan.dir == TD_DIR_NONE);
        assert(run16(&t, 0x91, 0, 0) == TD_SCSI_GOOD && run16(&t, 0x91, last, 1) == TD_SCSI_GOOD);
        assert(run16(&t, 0x91, 1ULL << 32, 1) == TD_SCSI_CHECK);
        check(&t, 0, 0x05, 0x21, 0x00);
    }
    assert(t.rejected_writes == 0);

    /* No FORMAT UNIT (also with a parameter list announced), UNMAP or WRITE SAME: invalid operation code. */
    assert(RUN(&t, 0, 0x04) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x20, 0x00);
    assert(RUN(&t, 0, 0x04, 0x10) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x20, 0x00);
    assert(RUN(&t, 0, 0x42, 0, 0, 0, 0, 0, 0, 0, 24) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x20, 0x00);
    assert(RUN(&t, 0, 0x41, 0, 0, 0, 0, 0, 0, 0, 1) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x20, 0x00);
    assert(run16(&t, 0x93, 0, 1) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x20, 0x00);
    /* Caching page: WCE 0 and RCD 1, and nothing changeable (PC 1 returns a zero mask), so a host cannot turn a
     * write cache on. */
    assert(RUN(&t, 0, 0x5A, 0x08, 0x08, 0, 0, 0, 0, 0, 255) == TD_SCSI_GOOD && buf[8] == 0x08 && buf[9] == 0x12 &&
           (buf[10] & 0x04) == 0 && (buf[10] & 0x01) == 1);
    assert(RUN(&t, 0, 0x5A, 0x08, 0x48, 0, 0, 0, 0, 0, 255) == TD_SCSI_GOOD && buf[8] == 0x08 && buf[10] == 0);

    /* Eject as macOS does: the host locks the medium while it is mounted, so an eject is refused until it allows
     * removal; then PREVENT ALLOW (Prevent 0) and START STOP UNIT LoEj 1 Start 0. */
    td_scsi_set_disk(&t, 0, 62333952U, true, "TF card reader");
    assert(RUN(&t, 0, 0x1E, 0, 0, 0, 1) == TD_SCSI_GOOD && t.lun[0].locked);
    assert(RUN(&t, 0, 0x1B, 0, 0, 0, 0x02) == TD_SCSI_CHECK);
    check(&t, 0, 0x05, 0x53, 0x02);
    assert(t.lun[0].present && RUN(&t, 0, 0x00) == TD_SCSI_GOOD);
    assert(RUN(&t, 0, 0x1E, 0, 0, 0, 0) == TD_SCSI_GOOD && !t.lun[0].locked);
    assert(RUN(&t, 0, 0x1B, 0, 0, 0, 0x02) == TD_SCSI_GOOD && !t.lun[0].present);
    /* The slot is empty: every medium command is NOT READY, MEDIUM NOT PRESENT, a WRITE too (not DATA PROTECT, not
     * counted as refused), while INQUIRY still answers and REQUEST SENSE reports the standing condition. */
    assert(RUN(&t, 0, 0x00) == TD_SCSI_CHECK);
    check(&t, 0, 0x02, 0x3A, 0x00);
    assert(run10(&t, 0x28, 0, 1) == TD_SCSI_CHECK);
    check(&t, 0, 0x02, 0x3A, 0x00);
    assert(run10(&t, 0x2A, 0, 1) == TD_SCSI_CHECK);
    check(&t, 0, 0x02, 0x3A, 0x00);
    assert(run10(&t, 0x35, 0, 0) == TD_SCSI_CHECK);
    check(&t, 0, 0x02, 0x3A, 0x00);
    assert(RUN(&t, 0, 0x25) == TD_SCSI_CHECK);
    check(&t, 0, 0x02, 0x3A, 0x00);
    assert(t.rejected_writes == 0);
    assert(RUN(&t, 0, 0x12, 0, 0, 0, 36) == TD_SCSI_GOOD && buf[1] == 0x80 &&
           !memcmp(&buf[16], "TF card reader  ", 16));
    sense_is(&t, 0, 0x02, 0x3A, 0x00);
    /* Loaded again (LoEj 1 Start 1): medium may have changed, once, then ready. */
    assert(RUN(&t, 0, 0x1B, 0, 0, 0, 0x03) == TD_SCSI_GOOD && t.lun[0].present);
    assert(RUN(&t, 0, 0x00) == TD_SCSI_CHECK);
    check(&t, 0, 0x06, 0x28, 0x00);
    assert(RUN(&t, 0, 0x00) == TD_SCSI_GOOD);
    /* Eject as Linux's eject does: ALLOW, START STOP UNIT Start 1, then LoEj 1 Start 0, each GOOD. */
    assert(RUN(&t, 0, 0x1E, 0, 0, 0, 0) == TD_SCSI_GOOD && RUN(&t, 0, 0x1B, 0, 0, 0, 0x01) == TD_SCSI_GOOD &&
           t.lun[0].present && RUN(&t, 0, 0x1B, 0, 0, 0, 0x02) == TD_SCSI_GOOD && !t.lun[0].present);
    assert(RUN(&t, 0, 0x1B, 0, 0, 0, 0x03) == TD_SCSI_GOOD && RUN(&t, 0, 0x00) == TD_SCSI_CHECK);
    check(&t, 0, 0x06, 0x28, 0x00);
    /* A stop (Start 0, LoEj 0, as udisks2's power-off sends) and a power condition are no eject. */
    assert(RUN(&t, 0, 0x1B, 0, 0, 0, 0x00) == TD_SCSI_GOOD && RUN(&t, 0, 0x1B, 0, 0, 0, 0x30) == TD_SCSI_GOOD);
    assert(t.lun[0].present && RUN(&t, 0, 0x00) == TD_SCSI_GOOD);

    /* Read-only (the reader staged ro): WP in both MODE SENSE headers, every WRITE form DATA PROTECT, WRITE
     * PROTECTED and counted; reads and SYNCHRONIZE CACHE still GOOD. */
    td_scsi_set_disk(&t, 0, 62333952U, false, "TF card reader");
    assert(RUN(&t, 0, 0x1A, 0, 0x3F, 0, 255) == TD_SCSI_GOOD && buf[2] == 0x80);
    assert(RUN(&t, 0, 0x5A, 0, 0x3F, 0, 0, 0, 0, 0, 255) == TD_SCSI_GOOD && buf[3] == 0x80);
    assert(run10(&t, 0x2A, 0, 1) == TD_SCSI_CHECK);
    check(&t, 0, 0x07, 0x27, 0x00);
    assert(run16(&t, 0x8A, 62333951U, 1) == TD_SCSI_CHECK);
    check(&t, 0, 0x07, 0x27, 0x00);
    assert(RUN(&t, 0, 0x0A, 0, 0, 0, 1) == TD_SCSI_CHECK);
    check(&t, 0, 0x07, 0x27, 0x00);
    assert(RUN(&t, 0, 0xAA, 0, 0, 0, 0, 0, 0, 0, 0, 1) == TD_SCSI_CHECK);
    check(&t, 0, 0x07, 0x27, 0x00);
    assert(t.rejected_writes == 4);
    assert(run16(&t, 0x88, 62333951U, 1) == TD_SCSI_GOOD && plan.dir == TD_DIR_IN && plan.lba == 62333951U);
    assert(run10(&t, 0x35, 0, 0) == TD_SCSI_GOOD && run16(&t, 0x91, 0, 0) == TD_SCSI_GOOD);
    assert(RUN(&t, 0, 0x1B, 0, 0, 0, 0x02) == TD_SCSI_GOOD && RUN(&t, 0, 0x00) == TD_SCSI_CHECK);
    check(&t, 0, 0x02, 0x3A, 0x00);
    puts("PASS td_scsi reader disk: INQUIRY TF card reader RMB 1, capacity 10/16 to UINT32_MAX blocks, last-LBA "
         "READ/WRITE 10/16, SYNCHRONIZE CACHE, no FORMAT UNIT/UNMAP/WRITE SAME, WCE 0, macOS and Linux eject, "
         "reload attention, stop is no eject, read-only WP and DATA PROTECT");
}

int main(void)
{
    test_dispatch_and_disk();
    test_drive_cd();
    test_drive_dvd();
    test_three_luns();
    test_reader_disk();
    return 0;
}
