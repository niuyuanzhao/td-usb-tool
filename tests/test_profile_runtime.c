/* Host-only validation and snapshot replacement tests against generated files. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "td_profile.h"

static uint8_t *load(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    assert(f && fseek(f, 0, SEEK_END) == 0);
    long bytes = ftell(f);
    assert(bytes > 0 && fseek(f, 0, SEEK_SET) == 0);
    *n = (size_t)bytes;
    uint8_t *p = malloc(*n);
    assert(p && fread(p, 1, *n, f) == *n && fclose(f) == 0);
    return p;
}
static void fat_set(uint8_t *p, unsigned cluster, unsigned value)
{
    for (unsigned copy = 1; copy <= 2; copy++) {
        uint8_t *fat = p + copy * 512;
        unsigned at = cluster + cluster / 2;
        if (cluster & 1) {
            fat[at] = (fat[at] & 15) | (value << 4);
            fat[at + 1] = value >> 4;
        } else {
            fat[at] = value;
            fat[at + 1] = (fat[at + 1] & 0xf0) | (value >> 8);
        }
    }
}
int main(int argc, char **argv)
{
    assert(argc == 3);
    const void *builtin = td_profile_data();
    assert(td_profile_validate(builtin, td_profile_size()) == 0);
    size_t a_size, b_size;
    uint8_t *a = load(argv[1], &a_size), *b = load(argv[2], &b_size);
    assert(a_size == 65536 && b_size == 131072);
    assert(td_profile_validate(a, a_size) == 0 && td_profile_validate(b, b_size) == 0);
    assert(td_profile_use(a, a_size) == 0 && td_profile_data() == a && td_profile_size() == a_size);
    uint8_t *bad = malloc(a_size);
    assert(bad);
    for (unsigned at = 0; at < 512; at++) {
        memcpy(bad, a, a_size);
        if (at == 11 || at == 13 || at == 14 || at == 16 || at == 17 || at == 19 || at == 22 ||
            at == 28 || at == 32 || at == 54 || at == 510 || at == 511) {
            bad[at] ^= 0xff;
            assert(td_profile_validate(bad, a_size) < 0);
            assert(td_profile_use(bad, a_size) < 0 && td_profile_data() == a);
        }
    }
    memcpy(bad, a, a_size); bad[1024] ^= 1;
    assert(td_profile_validate(bad, a_size) < 0);
    memcpy(bad, a, a_size); fat_set(bad, 2, 2);
    assert(td_profile_validate(bad, a_size) < 0);  // chain loop
    memcpy(bad, a, a_size); fat_set(bad, 100, 0xfff);
    assert(td_profile_validate(bad, a_size) < 0);  // unclaimed allocation
    memcpy(bad, a, a_size); bad[1536 + 32 + 11] |= 0x10;
    assert(td_profile_validate(bad, a_size) < 0);  // non-flat directory
    assert(td_profile_use(b, b_size) == 0 && td_profile_size() == b_size);
    uint8_t tail[513];
    assert(td_profile_read(255, 0, tail, 512) == 512 && memcmp(tail, b + b_size - 512, 512) == 0);
    assert(td_profile_read(255, 0, tail, 513) < 0);
    assert(td_profile_read(256, 0, NULL, 0) == 0);
    assert(td_profile_read(UINT32_MAX, 0, tail, 1) < 0);
    assert(td_profile_use(NULL, 0) == 0 && td_profile_data() == builtin && td_profile_size() == 65536);
    free(a); free(b); free(bad);
    puts("PASS runtime FAT12 validation, malformed images, failed replacement keeps old image, 64/128 KiB snapshots");
    return 0;
}
