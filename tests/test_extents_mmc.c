/* Host unit tests for td_extents (CLMT physical sector mapping, the whole card for reader mode) and td_media
 * (streaming through extents). The SCSI/MMC command set is tested in test_scsi.c. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "td_extents.h"
#include "td_media.h"

/* A fake 4096-sector card. Each sector's byte pattern encodes its own LBA, so a read proves which physical
 * sectors were used; writes are recorded so a test can prove nothing outside the image was touched. */
#define FAKE_SECTORS 4096U
static uint8_t s_card[FAKE_SECTORS][512];
static uint8_t s_written[FAKE_SECTORS];
static unsigned s_io_calls;
static bool s_io_fail;

static esp_err_t fake_io(void *ctx, uint64_t lba, void *buf, uint32_t count, bool write)
{
    (void)ctx;
    s_io_calls++;
    if (s_io_fail || lba >= FAKE_SECTORS || count > FAKE_SECTORS - lba) {
        return ESP_FAIL;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (write) {
            memcpy(s_card[lba + i], (uint8_t *)buf + (size_t)i * 512U, 512U);
            s_written[lba + i] = 1;
        } else {
            memcpy((uint8_t *)buf + (size_t)i * 512U, s_card[lba + i], 512U);
        }
    }
    return ESP_OK;
}

static void fake_card_reset(void)
{
    for (unsigned s = 0; s < FAKE_SECTORS; ++s) {
        for (unsigned b = 0; b < 512U; ++b) {
            s_card[s][b] = (uint8_t)((s * 31U + b) & 0xFFU);
        }
    }
    memset(s_written, 0, sizeof(s_written));
    s_io_calls = 0;
    s_io_fail = false;
}

static void test_media_transfer(void)
{
    td_extent_map_t map;
    /* Same fragmented layout as above: file sectors 0..15 -> card 1024..1039, 16..20 -> card 1144..1148. */
    uint32_t clmt[8] = {6U, 2U, 5U, 1U, 20U, 0U, 0U, 0U};
    assert(td_extents_from_clmt(&map, clmt, 1000ULL, 8U, 5000U, FAKE_SECTORS,
                                21ULL * 512ULL, 512U, true) == ESP_OK);
    fake_card_reset();

    /* A 4 KiB read straddling the fragment boundary (file sectors 12..19) splits into exactly two runs. */
    static uint8_t buf[4096];
    assert(td_media_transfer(&map, 12ULL * 512ULL, buf, 4096U, false, fake_io, NULL) == 4096);
    assert(s_io_calls == 2);
    for (unsigned i = 0; i < 8; ++i) {
        unsigned card = i < 4 ? 1036U + i : 1144U + (i - 4U);
        for (unsigned b = 0; b < 512U; ++b) {
            assert(buf[i * 512U + b] == (uint8_t)((card * 31U + b) & 0xFFU));
        }
    }

    /* Writes are refused until the slot is explicitly made writable, and leave the card untouched. */
    s_io_calls = 0;
    memset(buf, 0x5A, sizeof(buf));
    assert(td_media_transfer(&map, 0, buf, 512U, true, fake_io, NULL) == -1);
    assert(s_io_calls == 0);
    map.writable = true;
    assert(td_media_transfer(&map, 14ULL * 512ULL, buf, 2048U, true, fake_io, NULL) == 2048);
    /* Exactly the four mapped physical sectors were written: 1038, 1039, 1144, 1145 — nothing else. */
    unsigned writes = 0;
    for (unsigned s = 0; s < FAKE_SECTORS; ++s) { writes += s_written[s]; }
    assert(writes == 4 && s_written[1038] && s_written[1039] && s_written[1144] && s_written[1145]);
    assert(!s_written[1037] && !s_written[1040] && !s_written[1143] && !s_written[1146]);
    assert(s_card[1144][0] == 0x5A);

    /* Rejections: unaligned offset/size, past end of image, and an io() failure propagates. */
    assert(td_media_transfer(&map, 100, buf, 512U, false, fake_io, NULL) == -1);
    assert(td_media_transfer(&map, 0, buf, 100U, false, fake_io, NULL) == -1);
    assert(td_media_transfer(&map, 20ULL * 512ULL, buf, 1024U, false, fake_io, NULL) == -1);
    s_io_fail = true;
    assert(td_media_transfer(&map, 0, buf, 512U, false, fake_io, NULL) == -1);
    s_io_fail = false;
    assert(td_media_transfer(&map, 0, buf, 0U, false, fake_io, NULL) == 0);

    /* Optical image: a 2048-byte block read maps to four contiguous 512-byte card sectors; never writable. */
    uint32_t iso[6] = {4U, 1U, 10U, 0U, 0U, 0U};
    assert(td_extents_from_clmt(&map, iso, 1000ULL, 8U, 5000U, FAKE_SECTORS,
                                4096ULL, 2048U, true) == ESP_OK);
    map.writable = true;
    s_io_calls = 0;
    assert(td_media_transfer(&map, 2048ULL, buf, 2048U, false, fake_io, NULL) == 2048);
    assert(s_io_calls == 1 && buf[0] == (uint8_t)(((1064U + 4U) * 31U) & 0xFFU));
    assert(td_media_transfer(&map, 0, buf, 2048U, true, fake_io, NULL) == -1);
    puts("PASS td_media: fragment-split read, write gate, exact-sector writes, bounds, io failure, optical");
}

static void test_extents_contiguous_and_fragmented(void)
{
    td_extent_map_t map;
    /* Contiguous 2 MiB .iso: 4096 sectors of 512B, cluster size 64 sectors (32 KiB) -> 64 clusters at cl 10. */
    uint32_t clmt_iso[6] = {4U, 64U, 10U, 0U, 0U, 0U};
    assert(td_extents_from_clmt(&map, clmt_iso, 2048ULL, 64U, 100000U, 10000000ULL,
                                2ULL * 1024ULL * 1024ULL, 2048U, true) == ESP_OK);
    assert(map.cdrom && !map.allow_write && !map.writable && map.extent_count == 1U);
    assert(map.total_sectors512 == 4096U && map.block_size == 2048U);
    assert(map.extents[0].card_lba == 2048ULL + 8ULL * 64ULL && map.extents[0].count == 4096U);

    uint64_t lba = 0;
    uint32_t contig = 0;
    assert(td_extents_step(&map, 0U, 8U, false, &lba, &contig) == ESP_OK);
    assert(lba == 2048ULL + 512ULL && contig == 8U);
    /* Optical media is never writable even if caller passed allow_write=true. */
    map.writable = true;
    assert(td_extents_step(&map, 0U, 8U, true, &lba, &contig) == ESP_ERR_INVALID_STATE);

    /* Fragmented .img: 3 clusters (8 sectors each = 24 sectors max), file size = 21 sectors (10752 bytes).
     * Fragment 1: 2 clusters at cl=5 (sectors 0..15 -> LBA 1000 + 3*8 = 1024..1039).
     * Fragment 2: 1 cluster at cl=20 (sectors 16..20 -> LBA 1000 + 18*8 = 1144..1148, tail 3 sectors unused). */
    uint32_t clmt_img[8] = {6U, 2U, 5U, 1U, 20U, 0U, 0U, 0U};
    assert(td_extents_from_clmt(&map, clmt_img, 1000ULL, 8U, 5000U, 100000ULL,
                                21ULL * 512ULL, 512U, true) == ESP_OK);
    assert(!map.cdrom && map.allow_write && !map.writable && map.extent_count == 2U);
    assert(map.total_sectors512 == 21U);
    assert(map.extents[0].card_lba == 1024ULL && map.extents[0].count == 16U);
    assert(map.extents[1].card_lba == 1144ULL && map.extents[1].file_sector == 16U && map.extents[1].count == 5U);

    /* Straddling read across fragment boundary splits cleanly at sector 16. */
    assert(td_extents_step(&map, 14U, 6U, false, &lba, &contig) == ESP_OK);
    assert(lba == 1038ULL && contig == 2U);
    assert(td_extents_step(&map, 16U, 4U, false, &lba, &contig) == ESP_OK);
    assert(lba == 1144ULL && contig == 4U);

    /* Write blocked until explicitly enabled, then permitted within bounds, rejected past EOF. */
    assert(td_extents_step(&map, 0U, 1U, true, &lba, &contig) == ESP_ERR_INVALID_STATE);
    map.writable = true;
    assert(td_extents_step(&map, 20U, 1U, true, &lba, &contig) == ESP_OK);
    assert(lba == 1148ULL && contig == 1U);
    assert(td_extents_step(&map, 20U, 2U, true, &lba, &contig) == ESP_ERR_INVALID_ARG);
    assert(td_extents_step(&map, 21U, 1U, false, &lba, &contig) == ESP_ERR_INVALID_ARG);

    /* Rejections: unaligned ISO size, cross-linked/overlapping clusters, out-of-card clusters, short chain. */
    assert(td_extents_from_clmt(&map, clmt_img, 1000ULL, 8U, 5000U, 100000ULL,
                                21ULL * 512ULL, 2048U, false) == ESP_ERR_INVALID_ARG);
    uint32_t cross[8] = {6U, 2U, 10U, 1U, 11U, 0U, 0U, 0U}; /* cl 11 overlaps cl 10..11! */
    assert(td_extents_from_clmt(&map, cross, 1000ULL, 8U, 5000U, 100000ULL,
                                24ULL * 512ULL, 512U, false) == ESP_ERR_INVALID_STATE);
    uint32_t past_card[6] = {4U, 10U, 100U, 0U, 0U, 0U};
    assert(td_extents_from_clmt(&map, past_card, 1000ULL, 8U, 5000U, 1500ULL,
                                80ULL * 512ULL, 512U, false) == ESP_ERR_INVALID_STATE);
    assert(td_extents_from_clmt(&map, clmt_img, 1000ULL, 8U, 5000U, 100000ULL,
                                25ULL * 512ULL, 512U, false) == ESP_ERR_INVALID_STATE);
    puts("PASS td_extents: contiguous/fragmented mapping, boundary splits, RW gate and corruption rejections");
}

/* Records where a transfer went without touching memory: for the largest maps, far beyond the fake card. */
static uint64_t s_probe_lba;
static uint32_t s_probe_count;
static esp_err_t probe_io(void *ctx, uint64_t lba, void *buf, uint32_t count, bool write)
{
    (void)ctx; (void)buf; (void)write;
    s_io_calls++;
    s_probe_lba = lba;
    s_probe_count = count;
    return ESP_OK;
}

/* Reader mode: the whole card as the image. td_media_transfer serves the map unchanged: file sector n is card sector
 * n, the last sector is the last one there is, writes only when the map was built writable. */
static void test_whole_card(void)
{
    static td_extent_map_t map;
    static uint8_t buf[8192];
    fake_card_reset();

    /* Read-only: one extent covering the card exactly, no optical, writes refused before any card access. */
    td_extents_whole_card(&map, FAKE_SECTORS, false);
    assert(map.extent_count == 1U && map.extents[0].card_lba == 0 && map.extents[0].file_sector == 0 &&
           map.extents[0].count == FAKE_SECTORS);
    assert(map.total_sectors512 == FAKE_SECTORS && map.size_bytes == FAKE_SECTORS * 512ULL &&
           map.block_size == 512U && !map.cdrom && map.disc == 0 && !map.allow_write && !map.writable);
    /* What profiles.c does after a mount (map.writable = rw && map.allow_write) cannot make it writable. */
    map.writable = true && map.allow_write;
    assert(!map.writable);
    /* An 8 KiB read across the whole span is one card access at the same sector numbers. */
    assert(td_media_transfer(&map, 2000ULL * 512U, buf, sizeof(buf), false, fake_io, NULL) == (int32_t)sizeof(buf));
    assert(s_io_calls == 1);
    for (unsigned i = 0; i < 16; ++i) {
        assert(buf[i * 512U] == (uint8_t)(((2000U + i) * 31U) & 0xFFU));
        assert(buf[i * 512U + 511U] == (uint8_t)(((2000U + i) * 31U + 511U) & 0xFFU));
    }
    /* Bounds: the last sector reads, one past it does not, nor a run that crosses the end. */
    s_io_calls = 0;
    assert(td_media_transfer(&map, (FAKE_SECTORS - 1U) * 512ULL, buf, 512U, false, fake_io, NULL) == 512);
    assert(s_io_calls == 1 && buf[0] == (uint8_t)(((FAKE_SECTORS - 1U) * 31U) & 0xFFU));
    assert(td_media_transfer(&map, FAKE_SECTORS * 512ULL, buf, 512U, false, fake_io, NULL) == -1);
    assert(td_media_transfer(&map, (FAKE_SECTORS - 1U) * 512ULL, buf, 1024U, false, fake_io, NULL) == -1);
    assert(s_io_calls == 1);
    memset(buf, 0x6B, sizeof(buf));
    assert(td_media_transfer(&map, 0, buf, 512U, true, fake_io, NULL) == -1);
    assert(td_media_transfer(&map, (FAKE_SECTORS - 1U) * 512ULL, buf, 512U, true, fake_io, NULL) == -1);
    uint64_t lba = 0;
    uint32_t contig = 0;
    assert(td_extents_step(&map, 0, 1, true, &lba, &contig) == ESP_ERR_INVALID_STATE);
    assert(s_io_calls == 1);
    for (unsigned s = 0; s < FAKE_SECTORS; ++s) { assert(!s_written[s]); }

    /* Read-write: writes land on exactly the addressed card sectors, including sector 0 (the partition table) and
     * the last one (where a GPT keeps its backup header); nothing past the end, nothing else. */
    td_extents_whole_card(&map, FAKE_SECTORS, true);
    assert(map.allow_write && map.writable && !map.cdrom && map.extent_count == 1U);
    map.writable = true && map.allow_write;  /* the mount step keeps it */
    assert(map.writable);
    s_io_calls = 0;
    assert(td_media_transfer(&map, 0, buf, 512U, true, fake_io, NULL) == 512);
    assert(td_media_transfer(&map, (FAKE_SECTORS - 2U) * 512ULL, buf, 1024U, true, fake_io, NULL) == 1024);
    assert(td_media_transfer(&map, 1000ULL * 512U, buf, 4096U, true, fake_io, NULL) == 4096);
    assert(s_io_calls == 3);
    assert(td_media_transfer(&map, (FAKE_SECTORS - 1U) * 512ULL, buf, 1024U, true, fake_io, NULL) == -1);
    assert(td_media_transfer(&map, FAKE_SECTORS * 512ULL, buf, 512U, true, fake_io, NULL) == -1);
    assert(s_io_calls == 3);
    unsigned writes = 0;
    for (unsigned s = 0; s < FAKE_SECTORS; ++s) { writes += s_written[s]; }
    assert(writes == 1U + 2U + 8U && s_written[0] && s_written[FAKE_SECTORS - 2U] && s_written[FAKE_SECTORS - 1U]);
    assert(s_written[1000] && s_written[1007] && !s_written[999] && !s_written[1008] && !s_written[1]);
    assert(s_card[0][0] == 0x6B && s_card[FAKE_SECTORS - 1U][511] == 0x6B && s_card[1003][17] == 0x6B);
    /* Read back what was written. */
    memset(buf, 0, sizeof(buf));
    assert(td_media_transfer(&map, 999ULL * 512U, buf, 1536U, false, fake_io, NULL) == 1536);
    assert(buf[0] == (uint8_t)((999U * 31U) & 0xFFU) && buf[512] == 0x6B && buf[1535] == 0x6B);
    /* A card error reaches the caller (the worker answers the host with MEDIUM ERROR). */
    s_io_fail = true;
    assert(td_media_transfer(&map, 0, buf, 512U, true, fake_io, NULL) == -1);
    assert(td_media_transfer(&map, 0, buf, 512U, false, fake_io, NULL) == -1);
    s_io_fail = false;

    /* The largest card a map holds: UINT32_MAX sectors (2 TiB - 512 bytes); its last sector is addressed exactly. */
    td_extents_whole_card(&map, UINT32_MAX, true);
    assert(map.extent_count == 1U && map.total_sectors512 == UINT32_MAX && map.extents[0].count == UINT32_MAX &&
           map.size_bytes == (uint64_t)UINT32_MAX * 512U);
    assert(td_extents_step(&map, UINT32_MAX - 1U, 1, true, &lba, &contig) == ESP_OK && lba == UINT32_MAX - 1U &&
           contig == 1U);
    assert(td_extents_step(&map, UINT32_MAX - 8U, 16, false, &lba, &contig) == ESP_ERR_INVALID_ARG);
    s_io_calls = 0;
    assert(td_media_transfer(&map, (uint64_t)(UINT32_MAX - 1U) * 512U, buf, 512U, true, probe_io, NULL) == 512);
    assert(s_io_calls == 1 && s_probe_lba == UINT32_MAX - 1U && s_probe_count == 1U);
    assert(td_media_transfer(&map, (uint64_t)(UINT32_MAX - 4U) * 512U, buf, 4096U, false, probe_io, NULL) == -1);
    assert(td_media_transfer(&map, (uint64_t)UINT32_MAX * 512U, buf, 512U, false, probe_io, NULL) == -1);
    assert(s_io_calls == 1);

    /* Refused, never clamped: no card, or more sectors than the map can address (an SDUC card), leaves it empty. */
    static const uint64_t refused[] = {0, (uint64_t)UINT32_MAX + 1U, 1ULL << 40};
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        memset(&map, 0xA5, sizeof(map));
        td_extents_whole_card(&map, refused[i], true);
        assert(map.extent_count == 0 && map.total_sectors512 == 0 && map.size_bytes == 0 && !map.writable &&
               !map.allow_write && map.block_size == 0);
        assert(td_extents_step(&map, 0, 1, false, &lba, &contig) == ESP_ERR_INVALID_ARG);
        s_io_calls = 0;
        assert(td_media_transfer(&map, 0, buf, 512U, false, probe_io, NULL) == -1 && s_io_calls == 0);
    }
    td_extents_whole_card(NULL, FAKE_SECTORS, true);  /* no map: nothing happens */
    puts("PASS td_extents whole card: one identity extent, read-only/read-write gate, first and last sector, "
         "bounds, card errors, UINT32_MAX sectors, refused sizes leave an empty map");
}

int main(void)
{
    test_extents_contiguous_and_fragmented();
    test_media_transfer();
    test_whole_card();
    return 0;
}
