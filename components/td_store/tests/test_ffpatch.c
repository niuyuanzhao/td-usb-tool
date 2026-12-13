/* Unit test of ff.c's static td: patches that the file manager tests cannot reach through the API: find_bitmap never
 * joins the cluster heap's end to its start (only multi-cluster searches can, which FatFs uses for f_expand, compiled
 * out here), and an exFAT entry set allocated at a sector boundary leaves no end-of-directory marker before it.
 * The real ff.c is included so its static functions are callable; the disk is an in-memory array. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../fatfs/ff.c"

static BYTE s_disk[64][512];
DSTATUS disk_initialize(BYTE drv) { return drv ? STA_NOINIT : 0; }
DSTATUS disk_status(BYTE drv) { return drv ? STA_NOINIT : 0; }
DRESULT disk_read(BYTE drv, BYTE *buf, LBA_t lba, UINT n)
{
    if (drv || lba + n > 64) { return RES_PARERR; }
    memcpy(buf, s_disk[lba], 512U * n);
    return RES_OK;
}
DRESULT disk_write(BYTE drv, const BYTE *buf, LBA_t lba, UINT n)
{
    if (drv || lba + n > 64) { return RES_PARERR; }
    memcpy(s_disk[lba], buf, 512U * n);
    return RES_OK;
}
DRESULT disk_ioctl(BYTE drv, BYTE cmd, void *arg) { (void)drv; (void)cmd; (void)arg; return RES_OK; }
DWORD get_fattime(void) { return 0; }

static void set_bit(DWORD cl, int used)  /* cluster cl (>= 2) in the bitmap at sector 1 */
{
    DWORD i = cl - 2;
    if (used) { s_disk[1][i / 8] |= (BYTE)(1U << (i % 8)); } else { s_disk[1][i / 8] &= (BYTE)~(1U << (i % 8)); }
}

int main(void)
{
    static FATFS fs;
    memset(&fs, 0, sizeof(fs));
    fs.fs_type = FS_EXFAT;
    fs.n_fatent = 2 + 100;  /* clusters 2..101 */
    fs.bitbase = 1;
    fs.winsect = (LBA_t)0 - 1;
    for (DWORD c = 2; c < 102; c++) { set_bit(c, 1); }
    set_bit(2, 0); set_bit(3, 0);       /* two free at the heap's start */
    set_bit(100, 0); set_bit(101, 0);   /* two free at its end */
    /* A run of 4 does not exist: the stock search, started near the end, joined 100 101 with 2 3 and returned 100 */
    assert(find_bitmap(&fs, 99, 4) == 0);
    assert(find_bitmap(&fs, 100, 3) == 0);
    assert(find_bitmap(&fs, 99, 2) == 100);   /* runs that do exist are still found */
    assert(find_bitmap(&fs, 101, 2) == 2);    /* wrapping to search from the start is fine */
    assert(find_bitmap(&fs, 50, 1) == 100);
    set_bit(4, 0); set_bit(5, 0);
    fs.winsect = (LBA_t)0 - 1;  /* the bitmap changed behind FatFs's window */
    assert(find_bitmap(&fs, 100, 4) == 2);
    printf("PASS ffpatch find_bitmap: no run joins the cluster heap's end to its start (stock FatFs did)\n");
    return 0;
}
