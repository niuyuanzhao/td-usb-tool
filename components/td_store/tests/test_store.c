/* Host-only disk backend. Opens generated fixtures read-only; never writes. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "td_store.h"
#include "td_sd.h"

struct td_sd { FILE *file; uint64_t sectors; };
static struct td_sd card;
static const char *fixture;
static int read_fail;
static unsigned opens, closes, card_reads;

const char *esp_err_to_name(esp_err_t err)
{
    (void)err;
    return "host error";
}

esp_err_t td_sd_open(td_sd_t **out, char *detail, size_t n)
{
    if (n) detail[0] = 0;
    *out = NULL;
    assert(!card.file);
    card.file = fopen(fixture, "rb");
    if (!card.file) return ESP_ERR_NOT_FOUND;
    assert(fseek(card.file, 0, SEEK_END) == 0);
    card.sectors = (uint64_t)ftell(card.file) / 512;
    *out = &card;
    ++opens;
    return ESP_OK;
}

uint64_t td_sd_sector_count(const td_sd_t *sd)
{
    assert(sd == &card && card.file);
    return card.sectors;
}

esp_err_t td_sd_cardread(td_sd_t *sd, uint64_t sector, void *dst, size_t count)
{
    assert(sd == &card && card.file);
    ++card_reads;
    if (read_fail) return ESP_FAIL;
    if (sector >= card.sectors || count > card.sectors - sector)
        return ESP_ERR_INVALID_ARG;
    assert(fseek(card.file, (long)(sector * 512), SEEK_SET) == 0);
    return fread(dst, 512, count, card.file) == count ? ESP_OK : ESP_FAIL;
}

#ifndef TD_RECOVERY_ONLY
/* The read-only paths never write: the default disk_write target exists only to link the normal build. */
static unsigned card_writes;
esp_err_t td_sd_cardwrite(td_sd_t *sd, uint64_t sector, const void *src, size_t count)
{
    (void)sd; (void)sector; (void)src; (void)count;
    ++card_writes;
    return ESP_FAIL;
}
#endif

esp_err_t td_sd_close(td_sd_t *sd)
{
    assert(sd == &card && card.file);
    assert(fclose(card.file) == 0);
    card.file = NULL;
    ++closes;
    return ESP_OK;
}

int main(int argc, char **argv)
{
    td_store_catalog_t catalog;
    td_store_entry_t selected;
    uint8_t *image;
    size_t size;
    char detail[96];
    unsigned i;
    assert(argc == 2);
    fixture = argv[1];
    assert(td_store_scan(&catalog) == ESP_OK);
    assert(catalog.count == 16 && catalog.invalid == 5 && catalog.overflow == 2);
    assert(catalog.detail[0]);
    for (i = 0; i < catalog.count; ++i) {
        char id[32];
        snprintf(id, sizeof(id), "p%02u", i);
        assert(!strcmp(id, catalog.entries[i].id));
        if (i) assert(strcmp(catalog.entries[i-1].id, catalog.entries[i].id) < 0);
    }
    selected = catalog.entries[0];
    assert(td_store_load(&selected, &image, &size, detail, sizeof(detail)) == ESP_OK);
    assert(image && size == 65536);
    for (i = 0; i < size; ++i) assert(image[i] == (uint8_t)i);
    free(image);
    selected = catalog.entries[1];
    assert(td_store_load(&selected, &image, &size, detail, sizeof(detail)) == ESP_OK);
    assert(image && size == 131072);
    free(image);
    /* Verify streams the same checks without keeping a snapshot. */
    assert(td_store_verify(&catalog.entries[0], detail, sizeof(detail)) == ESP_OK);
    assert(strstr(detail, "verified 65536 bytes"));
    assert(td_store_verify(&catalog.entries[1], detail, sizeof(detail)) == ESP_OK);
    assert(td_store_verify(&catalog.entries[2], detail, sizeof(detail)) == ESP_ERR_INVALID_CRC);
    selected.name[0] = 'X';
    assert(td_store_verify(&selected, detail, sizeof(detail)) == ESP_ERR_INVALID_STATE);
    image = (void *)1; size = 1;
    assert(td_store_load(&selected, &image, &size, detail, sizeof(detail)) == ESP_ERR_INVALID_STATE);
    assert(!image && !size);
    td_store_inspection_t inspection;
    assert(td_store_inspect("p02", &inspection) == ESP_OK);
    assert(inspection.card_bytes > 0 && (inspection.filesystem == 3 || inspection.filesystem == 4));
    assert(inspection.files[0].present && inspection.files[0].result == ESP_OK);
    assert(inspection.files[1].present && inspection.files[1].size == 65536);
    assert(inspection.files[1].result == ESP_OK && strlen(inspection.files[1].sha256) == 64);
    assert(strcmp(inspection.files[1].sha256, catalog.entries[2].sha256));
    assert(td_store_inspect("no-such-profile", &inspection) == ESP_OK);
    assert(!inspection.files[0].present && !inspection.files[1].present);
    assert(inspection.files[0].result == ESP_ERR_NOT_FOUND && inspection.files[1].result == ESP_ERR_NOT_FOUND);
    assert(td_store_inspect("../escape", &inspection) == ESP_ERR_INVALID_ARG);
    selected = catalog.entries[2];
    image = (void *)1; size = 1;
    assert(td_store_load(&selected, &image, &size, detail, sizeof(detail)) == ESP_ERR_INVALID_CRC);
    assert(!image && !size);
    memset(&selected, 'x', sizeof(selected));
    image = (void *)1; size = 1;
    assert(td_store_load(&selected, &image, &size, detail, sizeof(detail)) == ESP_ERR_INVALID_ARG);
    assert(!image && !size);

    /* Unified image list: ignores AppleDouble ._boot.iso, flags badalign.iso and a 49-character name, applies
     * the locked.json sidecar. */
    td_image_page_t images;
    assert(td_store_list_images(NULL, &images) == ESP_OK);
    assert(images.invalid == 2 && images.count == TD_IMAGE_PAGE && images.more);
    assert(!strcmp(images.entries[0].id, "boot.iso") && images.entries[0].cdrom && !images.entries[0].allow_write);
    assert(images.entries[0].block_size == 2048 && images.entries[0].size_bytes == 2048 * 4);
    assert(!strcmp(images.entries[1].id, "locked.img") && !images.entries[1].cdrom && !images.entries[1].allow_write);
    assert(!strcmp(images.entries[1].name, "Locked Disk"));
    assert(images.entries[0].disc == 2 && images.entries[1].disc == 0);  /* "disc" counts for .iso only */
    assert(!strcmp(images.entries[2].id, "my disc.iso") && images.entries[2].cdrom &&
           !strcmp(images.entries[2].name, "my disc"));

    /* Paging: 5 images + 40 pg*.img + 18 legacy profiles = 63, written out of order. Walking the pages by the
     * last id yields every image exactly once, in id order, with the whole-card counts on every page. */
    static const char long_ro_id[] = "z0123456789012345678901234567890123456789ab.img";
    assert(strlen(long_ro_id) == TD_IMAGE_ID_MAX - 1U);
    unsigned pages = 0, seen = 0, pg = 0, legacy = 0;
    char last[TD_IMAGE_ID_MAX] = "";
    for (;;) {
        assert(td_store_list_images(last, &images) == ESP_OK);
        assert(images.total == 63 && images.invalid == 2 && images.count <= TD_IMAGE_PAGE);
        ++pages;
        for (i = 0; i < images.count; ++i) {
            assert(strcmp(last, images.entries[i].id) < 0);
            memcpy(last, images.entries[i].id, sizeof(last));
            pg += !strncmp(last, "pg", 2);
            legacy += !strncmp(last, "profile:", 8);
        }
        seen += images.count;
        if (!images.more) break;
        assert(images.count == TD_IMAGE_PAGE);
    }
    assert(pages == 4 && seen == 63 && pg == 40 && legacy == 18 && !strcmp(last, long_ro_id));
    assert(td_store_list_images("m", &images) == ESP_OK && !strcmp(images.entries[0].id, "my disc.iso"));
    /* 43-char stem (47-char filename) must still read its .json sidecar and enforce readonly. */
    assert(td_store_list_images("scratch.img", &images) == ESP_OK && images.count == 1 && !images.more &&
           images.total == 63);
    assert(!strcmp(images.entries[0].id, long_ro_id) && !images.entries[0].cdrom &&
           !images.entries[0].allow_write && !strcmp(images.entries[0].name, "Long Stem RO"));
    assert(td_store_list_images(long_ro_id, &images) == ESP_OK && !images.count && !images.more &&
           images.total == 63);

    /* A failed listing keeps no partial page. */
    read_fail = 1;
    assert(td_store_list_images(NULL, &images) != ESP_OK && !images.count && !images.more);
    read_fail = 0;

    /* Extent mapping + borrowed card session: physical sector reads match exact file bytes. */
    td_sd_t *held = NULL;
    assert(td_sd_open(&held, detail, sizeof(detail)) == ESP_OK);
    td_store_borrow_card(held);
    unsigned opens_before = opens;
    td_extent_map_t map;
    assert(td_store_map_image("boot.iso", &map, detail, sizeof(detail)) == ESP_OK);
    assert(opens == opens_before && map.cdrom && !map.allow_write && map.total_sectors512 == 16 && map.disc == 2);
    uint8_t sec[512];
    uint64_t lba = 0;
    uint32_t contig = 0;
    assert(td_extents_step(&map, 0, 1, false, &lba, &contig) == ESP_OK && contig >= 1);
    assert(td_sd_cardread(held, lba, sec, 1) == ESP_OK);
    for (i = 0; i < 512; ++i) assert(sec[i] == ((i * 7 + 3) & 0xff));

    assert(td_store_map_image("scratch.img", &map, detail, sizeof(detail)) == ESP_OK);
    assert(!map.cdrom && map.allow_write && map.total_sectors512 == 12);
    assert(td_store_map_image("locked.img", &map, detail, sizeof(detail)) == ESP_OK);
    assert(!map.cdrom && !map.allow_write && map.disc == 0);
    assert(td_store_map_image(long_ro_id, &map, detail, sizeof(detail)) == ESP_OK);
    assert(!map.cdrom && !map.allow_write && map.disc == 0);
    assert(td_store_map_image("my disc.iso", &map, detail, sizeof(detail)) == ESP_OK);  /* mount by a spaced id */
    assert(map.cdrom && map.total_sectors512 == 4);
    assert(td_store_map_image("pg39.img", &map, detail, sizeof(detail)) == ESP_OK);
    assert(td_extents_step(&map, 0, 1, false, &lba, &contig) == ESP_OK && td_sd_cardread(held, lba, sec, 1) == ESP_OK);
    for (i = 0; i < 512; ++i) assert(sec[i] == 39);
    /* Ids come from commands too: nothing that leaves images/ or is not a name there gets mapped. */
    static const char *const refused[] = {"../profiles/p00/config.img", "a/b.img", "a\\b.img", "0:boot.iso",
                                          ".hidden.img", "boot.iso\n", "too-long-too-long-too-long-too-long-too-long-.img"};
    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i) {
        assert(td_store_map_image(refused[i], &map, detail, sizeof(detail)) == ESP_ERR_INVALID_ARG);
    }

    /* Jailed directory/text helpers for scripts and answer templates. */
    td_store_item_t dir_items[8];
    td_store_dir_page_t dir_page;
    /* "bad name.ds" breaks the name rules and is counted; ".hidden.ds" is hidden and is not. */
    assert(td_store_list_dir("scripts", NULL, dir_items, 8, &dir_page, detail, sizeof(detail)) == ESP_OK);
    assert(dir_page.count == 3 && dir_page.total == 3 && dir_page.invalid == 1 && !dir_page.more &&
           !strcmp(dir_items[0].name, "demo.ds") && !dir_items[0].is_dir && !strcmp(dir_items[1].name, "notes.txt") &&
           !strcmp(dir_items[2].name, "old.ds") && dir_items[2].is_dir);
    /* Only files ending ".ds": the directory old.ds and notes.txt are neither listed nor counted. */
    assert(td_store_list_files("scripts", ".ds", NULL, dir_items, 8, &dir_page, detail, sizeof(detail)) == ESP_OK);
    assert(dir_page.count == 1 && dir_page.total == 1 && dir_page.invalid == 1 && !dir_page.more &&
           !strcmp(dir_items[0].name, "demo.ds") && dir_items[0].size == 22 && !dir_items[0].is_dir);
    assert(td_store_list_files("scripts", ".ds", "demo.ds", dir_items, 8, &dir_page, detail, sizeof(detail)) ==
           ESP_OK && dir_page.count == 0 && dir_page.total == 1 && !dir_page.more);
    assert(td_store_list_files("scripts", ".txt", NULL, dir_items, 8, &dir_page, detail, sizeof(detail)) == ESP_OK &&
           dir_page.count == 1 && !strcmp(dir_items[0].name, "notes.txt"));
    assert(td_store_list_files("scripts", "", NULL, dir_items, 8, &dir_page, detail, sizeof(detail)) ==
           ESP_ERR_INVALID_ARG);
    assert(td_store_list_files("scripts/missing", ".ds", NULL, dir_items, 8, &dir_page, detail, sizeof(detail)) ==
           ESP_OK && dir_page.count == 0 && dir_page.total == 0);
    assert(td_store_list_dir("../escape", NULL, dir_items, 8, &dir_page, detail, sizeof(detail)) ==
           ESP_ERR_INVALID_ARG);
    /* A page of two: the first two names, total counts every valid item, more says the rest follow; the page after
     * the last name holds the rest. */
    assert(td_store_list_dir("answers/demo", "", dir_items, 2, &dir_page, detail, sizeof(detail)) == ESP_OK);
    assert(dir_page.count == 2 && dir_page.total == 3 && dir_page.invalid == 0 && dir_page.more &&
           !strcmp(dir_items[0].name, "answer.json") && !strcmp(dir_items[1].name, "data.bin") &&
           dir_items[1].size == 10000 && !dir_items[1].is_dir);
    assert(td_store_list_dir("answers/demo", "data.bin", dir_items, 2, &dir_page, detail, sizeof(detail)) == ESP_OK);
    assert(dir_page.count == 1 && dir_page.total == 3 && !dir_page.more && !strcmp(dir_items[0].name, "drivers") &&
           dir_items[0].is_dir);
    assert(td_store_list_dir("answers/missing", NULL, dir_items, 2, &dir_page, detail, sizeof(detail)) == ESP_OK &&
           dir_page.count == 0 && dir_page.total == 0);

    /* Kind and size of one entry. */
    bool is_dir = false;
    uint64_t fsize = 0;
    assert(td_store_stat("answers/demo/data.bin", &is_dir, &fsize, detail, sizeof(detail)) == ESP_OK &&
           !is_dir && fsize == 10000);
    assert(td_store_stat("answers/demo/drivers/net", &is_dir, &fsize, detail, sizeof(detail)) == ESP_OK && is_dir);
    assert(td_store_stat("", &is_dir, &fsize, detail, sizeof(detail)) == ESP_OK && is_dir);
    assert(td_store_stat("answers/missing", &is_dir, &fsize, detail, sizeof(detail)) == ESP_ERR_NOT_FOUND);
    assert(td_store_stat("answers/../images", &is_dir, &fsize, detail, sizeof(detail)) == ESP_ERR_INVALID_ARG);

    /* Byte ranges of a file. With the borrowed card the file stays open between calls: the next range costs
     * only its own data sectors, not a mount and a directory walk. */
    uint8_t chunk[4096];
    static const struct { uint64_t at; uint32_t len; } ranges[] = {
        {0, 512}, {512, 4096}, {4608, 4096}, {9000, 1000}, {9999, 1}, {100, 7}, {8191, 2}};
    for (i = 0; i < sizeof(ranges) / sizeof(ranges[0]); ++i) {
        assert(td_store_read_at("answers/demo/data.bin", ranges[i].at, chunk, ranges[i].len, detail,
                                sizeof(detail)) == ESP_OK);
        for (uint32_t k = 0; k < ranges[i].len; ++k) {
            assert(chunk[k] == (uint8_t)(((ranges[i].at + k) * 11U + 5U) & 0xffU));
        }
    }
    assert(opens == opens_before);
    unsigned reads_before = card_reads;
    assert(td_store_read_at("answers/demo/data.bin", 4096, chunk, 512, detail, sizeof(detail)) == ESP_OK);
    unsigned kept_cost = card_reads - reads_before, whole_cost = 0;
    /* Another file, a session of another kind in between, and the file opened again: still the right bytes. */
    assert(td_store_read_at("answers/demo/drivers/net/e1000.inf", 0, chunk, 11, detail, sizeof(detail)) == ESP_OK &&
           !memcmp(chunk, "[Version]\r\n", 11));
    assert(td_store_list_dir("answers/demo", NULL, dir_items, 8, &dir_page, detail, sizeof(detail)) == ESP_OK &&
           dir_page.count == 3);
    assert(td_store_read_at("answers/demo/data.bin", 9990, chunk, 10, detail, sizeof(detail)) == ESP_OK);
    for (uint32_t k = 0; k < 10; ++k) assert(chunk[k] == (uint8_t)(((9990U + k) * 11U + 5U) & 0xffU));
    /* Ranges outside the file, missing files and refused paths. */
    assert(td_store_read_at("answers/demo/data.bin", 9999, chunk, 2, detail, sizeof(detail)) == ESP_ERR_INVALID_SIZE);
    assert(td_store_read_at("answers/demo/data.bin", 10001, chunk, 1, detail, sizeof(detail)) == ESP_ERR_INVALID_SIZE);
    assert(td_store_read_at("answers/demo/none.bin", 0, chunk, 1, detail, sizeof(detail)) == ESP_ERR_NOT_FOUND);
    static const char *const bad_paths[] = {"../profiles/p00/config.img", "answers/demo/._data.bin", "/answers",
                                            "answers/demo/", "answers//demo", ""};
    for (i = 0; i < sizeof(bad_paths) / sizeof(bad_paths[0]); ++i) {
        assert(td_store_read_at(bad_paths[i], 0, chunk, 1, detail, sizeof(detail)) == ESP_ERR_INVALID_ARG);
    }
    assert(td_store_read_at("answers/demo/data.bin", 0, chunk, 0, detail, sizeof(detail)) == ESP_ERR_INVALID_ARG);
    /* A card error while the file is kept: reported, and the next call opens the file afresh. */
    assert(td_store_read_at("answers/demo/data.bin", 0, chunk, 512, detail, sizeof(detail)) == ESP_OK);
    read_fail = 1;
    assert(td_store_read_at("answers/demo/data.bin", 8192, chunk, 512, detail, sizeof(detail)) != ESP_OK);
    read_fail = 0;
    assert(td_store_read_at("answers/demo/data.bin", 8192, chunk, 512, detail, sizeof(detail)) == ESP_OK);
    for (uint32_t k = 0; k < 512; ++k) assert(chunk[k] == (uint8_t)(((8192U + k) * 11U + 5U) & 0xffU));
    uint8_t *script_buf = NULL;
    size_t script_len = 0;
    assert(td_store_read_text("scripts/demo.ds", &script_buf, &script_len, 4096, detail, sizeof(detail)) == ESP_OK);
    assert(script_len == strlen("DELAY 50\nSTRING hello\n") &&
           !strcmp((char *)script_buf, "DELAY 50\nSTRING hello\n"));
    free(script_buf);
    assert(td_store_read_text("scripts/.hidden.ds", &script_buf, &script_len, 4096, detail, sizeof(detail)) == ESP_ERR_INVALID_ARG);

    td_store_borrow_card(NULL);
    assert(td_sd_close(held) == ESP_OK);

    /* Without a borrowed card every range is a whole session: the card is opened and closed again. */
    unsigned opens_at = opens, closes_at = closes;
    reads_before = card_reads;
    assert(td_store_read_at("answers/demo/data.bin", 4096, chunk, 512, detail, sizeof(detail)) == ESP_OK);
    for (uint32_t k = 0; k < 512; ++k) assert(chunk[k] == (uint8_t)(((4096U + k) * 11U + 5U) & 0xffU));
    assert(opens == opens_at + 1 && closes == closes_at + 1 && !card.file);
    whole_cost = card_reads - reads_before;
    assert(kept_cost < whole_cost);

    read_fail = 1;
    assert(td_store_scan(&catalog) != ESP_OK);
    assert(!catalog.count);
    assert(!card.file && opens == closes);
#ifndef TD_RECOVERY_ONLY
    assert(card_writes == 0);
#endif
    printf("PASS readonly storage%s %s (18 profiles, invalid schema, overflow, snapshots, hash, I/O cleanup, "
           "63 images in 4 pages incl. 47-char readonly sidecar, list counts, stat, read_at %u card reads kept, "
           "%u whole session)\n",
#ifdef TD_RECOVERY_ONLY
           " (recovery config)",
#else
           "",
#endif
           fixture, kept_cost, whole_cost);
    return 0;
}
