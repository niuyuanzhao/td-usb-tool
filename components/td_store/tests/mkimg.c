/* Host-only test image maker: a regular file, never a device. FatFs's own formatter (f_mkfs, enabled only in the copy
 * of the configuration under build.nosync that run_fm.sh compiles this with) makes a FAT12/FAT16/FAT32/exFAT volume,
 * either as the whole image (superfloppy) or as the only partition of an MBR or GPT disk (start LBA 2048, as the
 * tools do; the GPT with its backup header and entry array at the end, UEFI 2.10 section 5.3).
 *
 *   mkimg OUT fat12|fat16|fat32|exfat sfd|mbr|gpt VOLUME_MIB */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "ff.h"
#include "diskio.h"

static FILE *s_img;
static uint64_t s_base, s_sectors;  /* the volume: s_sectors sectors from LBA s_base */

DSTATUS disk_initialize(BYTE drv) { return drv ? STA_NOINIT : 0; }
DSTATUS disk_status(BYTE drv) { return drv ? STA_NOINIT : 0; }
DRESULT disk_read(BYTE drv, BYTE *buf, LBA_t lba, UINT n)
{
    if (drv || lba + n > s_sectors || fseeko(s_img, (off_t)((s_base + lba) * 512), SEEK_SET)) { return RES_PARERR; }
    return fread(buf, 512, n, s_img) == n ? RES_OK : RES_ERROR;
}
DRESULT disk_write(BYTE drv, const BYTE *buf, LBA_t lba, UINT n)
{
    if (drv || lba + n > s_sectors || fseeko(s_img, (off_t)((s_base + lba) * 512), SEEK_SET)) { return RES_PARERR; }
    return fwrite(buf, 512, n, s_img) == n ? RES_OK : RES_ERROR;
}
DRESULT disk_ioctl(BYTE drv, BYTE cmd, void *arg)
{
    if (drv) { return RES_NOTRDY; }
    switch (cmd) {
    case CTRL_SYNC: return RES_OK;
    case GET_SECTOR_COUNT: *(LBA_t *)arg = s_sectors; return RES_OK;
    case GET_SECTOR_SIZE: *(WORD *)arg = 512; return RES_OK;
    case GET_BLOCK_SIZE: *(DWORD *)arg = 1; return RES_OK;
    default: return RES_PARERR;
    }
}
DWORD get_fattime(void) { return (DWORD)(2026 - 1980) << 25 | 1U << 21 | 1U << 16; }

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

static uint32_t crc32(const uint8_t *p, size_t n)  /* CRC-32/ISO-HDLC, as the GPT uses */
{
    uint32_t c = 0xffffffffU;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) { c = (c >> 1) ^ (0xedb88320U & (0U - (c & 1U))); }
    }
    return ~c;
}

static void write_at(uint64_t lba, const void *buf, size_t sectors)
{
    assert(fseeko(s_img, (off_t)(lba * 512), SEEK_SET) == 0 && fwrite(buf, 512, sectors, s_img) == sectors);
}

/* GUID bytes as stored (mixed endian), from the text form's fields. */
static void guid(uint8_t *p, uint32_t a, uint16_t b, uint16_t c, uint64_t d)
{
    put32(p, a);
    put16(p + 4, b);
    put16(p + 6, c);
    for (int i = 0; i < 8; i++) { p[8 + i] = (uint8_t)(d >> (56 - 8 * i)); }
}

static void gpt_header(uint64_t self, uint64_t alt, uint64_t entries, uint64_t last_usable, uint32_t entries_crc,
                       uint64_t total)
{
    uint8_t h[512] = {0};
    (void)total;
    memcpy(h, "EFI PART", 8);
    put32(h + 8, 0x00010000);
    put32(h + 12, 92);
    put64(h + 24, self);
    put64(h + 32, alt);
    put64(h + 40, 34);
    put64(h + 48, last_usable);
    guid(h + 56, 0x7d4e8a3bU, 0x1c2d, 0x4e5f, 0x8a9b0c1d2e3f4051ULL);  /* disk GUID: fixed, test images only */
    put64(h + 72, entries);
    put32(h + 80, 128);
    put32(h + 84, 128);
    put32(h + 88, entries_crc);
    put32(h + 16, crc32(h, 92));
    write_at(self, h, 1);
}

int main(int argc, char **argv)
{
    if (argc != 5) {
        fprintf(stderr, "usage: mkimg OUT fat12|fat16|fat32|exfat sfd|mbr|gpt VOLUME_MIB\n");
        return 2;
    }
    const char *fmt = argv[2], *layout = argv[3];
    uint64_t vol = strtoull(argv[4], NULL, 10) * 2048U;
    bool part = strcmp(layout, "sfd") != 0, gpt = !strcmp(layout, "gpt");
    uint64_t total = part ? 2048U + vol + (gpt ? 33U : 0U) : vol;
    s_img = fopen(argv[1], "w+b");
    assert(s_img && ftruncate(fileno(s_img), (off_t)(total * 512)) == 0);
    s_base = part ? 2048U : 0U;
    s_sectors = vol;
    MKFS_PARM opt = {.fmt = FM_SFD, .n_fat = 2, .align = 1, .n_root = 512};
    if (!strcmp(fmt, "fat12")) { opt.fmt |= FM_FAT; opt.au_size = 2048; }
    else if (!strcmp(fmt, "fat16")) { opt.fmt |= FM_FAT; opt.au_size = 2048; }
    else if (!strcmp(fmt, "fat32")) { opt.fmt |= FM_FAT32; opt.au_size = 512; }
    else if (!strcmp(fmt, "exfat")) { opt.fmt |= FM_EXFAT; opt.au_size = 4096; opt.n_fat = 1; }
    else { return 2; }
    static uint8_t work[32768];
    FRESULT fr = f_mkfs("0:", &opt, work, sizeof(work));
    if (fr != FR_OK) {
        fprintf(stderr, "f_mkfs %s: %d\n", fmt, fr);
        return 1;
    }
    FATFS fs;
    unsigned want = !strcmp(fmt, "fat12") ? FS_FAT12 : !strcmp(fmt, "fat16") ? FS_FAT16
                    : !strcmp(fmt, "fat32") ? FS_FAT32 : FS_EXFAT;
    assert(f_mount(&fs, "0:", 1) == FR_OK);
    if (fs.fs_type != want) {
        fprintf(stderr, "%s: FatFs made type %u\n", fmt, fs.fs_type);
        return 1;
    }
    assert(f_mount(NULL, "0:", 0) == FR_OK);
    if (part) {
        uint8_t mbr[512] = {0};
        mbr[510] = 0x55;
        mbr[511] = 0xaa;
        uint8_t *e = mbr + 446;
        if (gpt) {  /* protective MBR, then the primary and backup GPT */
            e[4] = 0xee;
            put32(e + 8, 1);
            put32(e + 12, (uint32_t)(total - 1));
            static uint8_t entries[128 * 128];
            guid(entries, 0xebd0a0a2U, 0xb9e5, 0x4433, 0x87c068b6b72699c7ULL);  /* Microsoft basic data */
            guid(entries + 16, 0x1271af60U, 0x34b1, 0x46aa, 0xb11791ec17865842ULL);
            put64(entries + 32, 2048);
            put64(entries + 40, 2048 + vol - 1);
            uint32_t ecrc = crc32(entries, sizeof(entries));
            write_at(2, entries, 32);
            write_at(total - 33, entries, 32);
            gpt_header(1, total - 1, 2, total - 34, ecrc, total);
            gpt_header(total - 1, 1, total - 33, total - 34, ecrc, total);
        } else {
            e[4] = !strcmp(fmt, "exfat") ? 0x07 : !strcmp(fmt, "fat32") ? 0x0c : !strcmp(fmt, "fat16") ? 0x0e : 0x01;
            put32(e + 8, 2048);
            put32(e + 12, (uint32_t)vol);
        }
        write_at(0, mbr, 1);
    }
    assert(fclose(s_img) == 0);
    return 0;
}
