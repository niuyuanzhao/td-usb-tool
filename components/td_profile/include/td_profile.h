#ifndef TD_PROFILE_H
#define TD_PROFILE_H

#include <stddef.h>
#include <stdint.h>

#define TD_PROFILE_SECTOR_SIZE 512

/* USB task only: active immutable raw FAT12 snapshot size (64 or 128 KiB). */
size_t td_profile_size(void);

/*
 * Read size bytes starting at lba * TD_PROFILE_SECTOR_SIZE + offset.
 * offset must be in [0, 511]; reads may span multiple sectors.
 * Return size, or -1 for invalid arguments or an out-of-bounds range.
 * NULL is allowed only for size == 0. A zero-length read is valid at any
 * in-bounds position, including (lba == 128, offset == 0) at the disk end.
 * On failure, buf is not modified. No write interface is provided.
 */
int32_t td_profile_read(uint32_t lba, uint32_t offset, void *buf, uint32_t size);

/* USB task only: read-only view of td_profile_size() bytes, valid until the next publication. */
const void *td_profile_data(void);

/* Small FAT12 configuration disks only, not arbitrary ISO/boot images. */
int td_profile_validate(const void *data, size_t size);
/* USB task owns publication and must quiesce all MSC callbacks first. NULL restores built-in data.
 * Caller owns memory and keeps it alive until the next publication; this function never frees it. */
int td_profile_use(const void *data, size_t size);

#endif
