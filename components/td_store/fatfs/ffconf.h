/* Project-local FatFs R0.15 w/patch2 configuration (revision 80286).
 * ffunicode.c and diskio.h are unchanged ESP-IDF v5.5.5 originals; ff.h and ff.c carry the `td:` patches that
 * ../README.md lists. Single SD worker only; no VFS, no formatter, no OS hooks.
 *
 * Variants (CMake defines, see ../CMakeLists.txt):
 *   normal (no define)   read-write FatFs, used only by the file manager (td_fm.c) inside td_store's write window;
 *   TD_PROFILE_SEED      the separate provisioning build: the same read-write FatFs, used by td_store_seed;
 *   TD_RECOVERY_ONLY     read-only FatFs: every write function is compiled out, and disk_write is mapped to a symbol
 *                        nobody defines, so a call that slipped in fails the link. */
#ifndef TD_STORE_FFCONF_H
#define TD_STORE_FFCONF_H

#define FFCONF_DEF 80286
#ifdef TD_RECOVERY_ONLY
#define FF_FS_READONLY 1
#else
#define FF_FS_READONLY 0
#endif
#define FF_FS_MINIMIZE 0
#define FF_USE_FIND 0
#define FF_USE_MKFS 0       /* never a formatter in a device build (the host tests enable it in a copy) */
#define FF_USE_FASTSEEK 1
#define FF_USE_EXPAND 0     /* no pre-allocation: f_expand would hand out clusters before they hold data */
#define FF_USE_CHMOD 1      /* f_utime (a commit's mtime) and f_chmod (AM_RDO cleared before a confirmed rm) */
#define FF_USE_LABEL 0
#define FF_USE_FORWARD 0
#define FF_USE_STRFUNC 0
#define FF_PRINT_LLI 0
#define FF_PRINT_FLOAT 0
#define FF_STRF_ENCODE 3
#define FF_CODE_PAGE 437
#define FF_USE_LFN 2
#define FF_MAX_LFN 255
#define FF_LFN_UNICODE 2
#define FF_LFN_BUF 765
#define FF_SFN_BUF 36
#define FF_FS_RPATH 0
#define FF_VOLUMES 1
#define FF_STR_VOLUME_ID 0
#define FF_MULTI_PARTITION 0
#define FF_MIN_SS 512
#define FF_MAX_SS 512
/* GPT is independent of media size. Bounds are checked before size_t casts. */
#define FF_LBA64 1
#define FF_MIN_GPT 0x10000000
#define FF_USE_TRIM 0       /* no erase/trim of freed clusters */
#define FF_FS_TINY 1
#define FF_FS_EXFAT 1
#ifdef TD_RECOVERY_ONLY
#define FF_FS_NORTC 1       /* nothing is ever written: no clock */
#else
#define FF_FS_NORTC 0       /* get_fattime (td_store.c): the session clock, else 2026-01-01 00:00 */
#endif
#define FF_NORTC_MON 1
#define FF_NORTC_MDAY 1
#define FF_NORTC_YEAR 2026
/* bit 0 set: FSI_Free_Count is never trusted (td: it is written as 0xFFFFFFFF, "unknown", Microsoft FAT32 File
 * System Specification, FSInfo Sector Structure); bit 1 clear: FSI_Nxt_Free stays the allocation hint. */
#define FF_FS_NOFSINFO 1
#ifdef TD_RECOVERY_ONLY
#define FF_FS_LOCK 0        /* FatFs requires 0 in a read-only configuration */
#else
#define FF_FS_LOCK 4        /* open-object table: an open file is never removed or renamed (FR_LOCKED -> busy) */
#endif
#define FF_FS_REENTRANT 0
#define FF_FS_TIMEOUT 0
/* ESP-IDF extension in this revision. Keep the sector window inline. */
#define FF_USE_DYN_BUFFER 0

/* Private linkage namespace: stock IDF FatFs must never satisfy these calls. Public wrapper headers expose none of
 * the FatFs types. td_ro_: the read API every variant has; td_rw_: the write API, one namespace shared by the normal
 * and seed builds and absent from the recovery build (tools/check_symbols.py checks this per variant). */
#define f_open td_ro_f_open
#define f_close td_ro_f_close
#define f_read td_ro_f_read
#define f_lseek td_ro_f_lseek
#define f_opendir td_ro_f_opendir
#define f_closedir td_ro_f_closedir
#define f_readdir td_ro_f_readdir
#define f_stat td_ro_f_stat
#define f_mount td_ro_f_mount
#define ff_oem2uni td_ro_ff_oem2uni
#define ff_uni2oem td_ro_ff_uni2oem
#define ff_wtoupper td_ro_ff_wtoupper
#define disk_initialize td_ro_disk_initialize
#define disk_status td_ro_disk_status
#define disk_read td_ro_disk_read
#define disk_ioctl td_ro_disk_ioctl
#ifdef TD_RECOVERY_ONLY
/* Deliberately no disk_write implementation. READONLY must remove all calls. */
#define disk_write td_ro_forbidden_disk_write
#else
#define disk_write td_rw_disk_write
#define get_fattime td_rw_get_fattime
#define f_write td_rw_f_write
#define f_sync td_rw_f_sync
#define f_truncate td_rw_f_truncate
#define f_mkdir td_rw_f_mkdir
#define f_unlink td_rw_f_unlink
#define f_rename td_rw_f_rename
#define f_chmod td_rw_f_chmod
#define f_utime td_rw_f_utime
#define f_getfree td_rw_f_getfree
#define f_hold td_rw_f_hold
#define f_rename_finish td_rw_f_rename_finish
#define f_mkfs td_rw_f_mkfs
#define f_fdisk td_rw_f_fdisk
#define f_expand td_rw_f_expand
#endif

#endif
