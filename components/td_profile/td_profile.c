#include "td_profile.h"
#include "profile_image.h"

#include <limits.h>
#include <stdbool.h>
#include <string.h>

static const uint8_t *s_active;
static size_t s_size;

size_t td_profile_size(void)
{
    return s_active ? s_size : td_profile_image_size;
}

static uint16_t le16(const uint8_t *p) { return p[0] | (uint16_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }

int td_profile_validate(const void *data, size_t size)
{
    const uint8_t *p = data;
    if (!p || (size != 65536 && size != 131072) || p[510] != 0x55 || p[511] != 0xaa ||
        le16(p + 11) != 512 || p[13] != 1 || le16(p + 14) != 1 || p[16] != 2 ||
        le16(p + 17) != 32 || le16(p + 22) != 1 || le32(p + 28) != 0 ||
        le32(p + 32) != 0 || le16(p + 19) != size / 512 ||
        memcmp(p + 54, "FAT12   ", 8) != 0 || memcmp(p + 512, p + 1024, 512) != 0 ||
        p[512] != 0xf8 || p[513] != 0xff || p[514] != 0xff) {
        return -1;
    }
    /* Flat FAT12 snapshots only. Bound each chain and reject loops/cross-links before publication. */
    uint8_t claimed[256] = {0};
    unsigned clusters = (unsigned)(size / 512) - 5;
    if (clusters > 255) { return -1; }
    const uint8_t *fat = p + 512;
    unsigned remaining = 0, checksum = 0;
    bool pending_name = false, ended = false;
    for (unsigned i = 0; i < 32; i++) {
        const uint8_t *entry = p + 1536 + i * 32;
        if (!entry[0]) { ended = true; break; }
        if (entry[0] == 0xe5) { return -1; }
        if (entry[11] == 0x0f) {
            unsigned ordinal = entry[0] & 0x1f;
            if (entry[0] & 0x40) {
                if (pending_name || !ordinal || ordinal > 20) { return -1; }
                pending_name = true;
                remaining = ordinal;
                checksum = entry[13];
            }
            if (!pending_name || !remaining || ordinal != remaining || entry[12] ||
                le16(entry + 26) || entry[13] != checksum) { return -1; }
            remaining--;
            continue;
        }
        if (pending_name) {
            unsigned sum = 0;
            for (unsigned j = 0; j < 11; j++) {
                sum = (((sum & 1) << 7) + (sum >> 1) + entry[j]) & 255;
            }
            if (remaining || sum != checksum) { return -1; }
            pending_name = false;
        }
        if (entry[11] & 0x08) {
            if (entry[11] != 0x08 || le16(entry + 26) || le32(entry + 28)) { return -1; }
            continue;
        }
        if ((entry[11] & (0x10 | 0xc0)) || le16(entry + 20)) { return -1; }
        uint32_t bytes = le32(entry + 28);
        uint32_t needed = bytes / 512 + (bytes % 512 != 0);
        unsigned cluster = le16(entry + 26);
        if (needed > clusters || (!needed && cluster)) { return -1; }
        for (uint32_t j = 0; j < needed; j++) {
            if (cluster < 2 || cluster >= clusters + 2 || claimed[cluster]) { return -1; }
            claimed[cluster] = 1;
            unsigned at = cluster + cluster / 2;
            unsigned next = le16(fat + at);
            next = cluster & 1 ? next >> 4 : next & 0xfff;
            if (j + 1 == needed) {
                if (next < 0xff8 || next > 0xfff) { return -1; }
            } else { cluster = next; }
        }
    }
    if (!ended || pending_name) { return -1; }
    for (unsigned cluster = 2; cluster < clusters + 2; cluster++) {
        unsigned at = cluster + cluster / 2;
        unsigned value = le16(fat + at);
        value = cluster & 1 ? value >> 4 : value & 0xfff;
        if (!claimed[cluster] && value) { return -1; }
    }
    return 0;
}

int td_profile_use(const void *data, size_t size)
{
    if (!data) {
        s_active = NULL;
        s_size = 0;
        return 0;
    }
    if (td_profile_validate(data, size) != 0) { return -1; }
    s_active = data;
    s_size = size;
    return 0;
}

int32_t td_profile_read(uint32_t lba, uint32_t offset, void *buf, uint32_t size)
{
    uint64_t position;
    uint64_t length;

    if (offset >= TD_PROFILE_SECTOR_SIZE || size > INT32_MAX ||
        (buf == NULL && size != 0)) {
        return -1;
    }

    position = (uint64_t)lba * TD_PROFILE_SECTOR_SIZE + offset;
    length = (uint64_t)td_profile_size();
    if (position > length || (uint64_t)size > length - position) {
        return -1;
    }
    if (size == 0) {
        return 0;
    }

    memcpy(buf, (const uint8_t *)td_profile_data() + (size_t)position, (size_t)size);
    return (int32_t)size;
}

const void *td_profile_data(void)
{
    return s_active ? s_active : td_profile_image;
}
