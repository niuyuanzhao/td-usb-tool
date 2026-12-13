/* Host unit test: borrowed-card FatFs mount reuse and 43-char stem readonly sidecar. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "td_sd.h"
#include "td_store.h"

struct td_sd {
    FILE *file;
    uint64_t sectors;
};

static struct td_sd s_disk_a;
static struct td_sd s_disk_b;
static const char *s_fixture;
static int s_read_fail;
static unsigned s_mount_calls;
static unsigned s_unmount_calls;

const char *esp_err_to_name(esp_err_t err)
{
    (void)err;
    return "host error";
}

static FRESULT counted_f_mount(FATFS *fs, const TCHAR *path, BYTE opt)
{
    if (fs) {
        ++s_mount_calls;
    } else {
        ++s_unmount_calls;
    }
    return f_mount(fs, path, opt);
}

esp_err_t td_sd_open(td_sd_t **out, char *detail, size_t n)
{
    if (n) {
        detail[0] = '\0';
    }
    *out = NULL;
    assert(!s_disk_a.file);
    s_disk_a.file = fopen(s_fixture, "rb");
    if (!s_disk_a.file) {
        return ESP_ERR_NOT_FOUND;
    }
    assert(fseek(s_disk_a.file, 0, SEEK_END) == 0);
    s_disk_a.sectors = (uint64_t)ftell(s_disk_a.file) / 512U;
    *out = &s_disk_a;
    return ESP_OK;
}

uint64_t td_sd_sector_count(const td_sd_t *sd)
{
    assert((sd == &s_disk_a || sd == &s_disk_b) && sd->file);
    return sd->sectors;
}

esp_err_t td_sd_cardread(td_sd_t *sd, uint64_t sector, void *dst, size_t count)
{
    assert((sd == &s_disk_a || sd == &s_disk_b) && sd->file);
    if (s_read_fail) {
        return ESP_FAIL;
    }
    if (sector >= sd->sectors || count > sd->sectors - sector) {
        return ESP_ERR_INVALID_ARG;
    }
    assert(fseek(sd->file, (long)(sector * 512U), SEEK_SET) == 0);
    return fread(dst, 512U, count, sd->file) == count ? ESP_OK : ESP_FAIL;
}

#ifndef TD_RECOVERY_ONLY
/* Never called: the borrowed mount is used read-only here (disk_write refuses outside the write window anyway). */
esp_err_t td_sd_cardwrite(td_sd_t *sd, uint64_t sector, const void *src, size_t count)
{
    (void)sd; (void)sector; (void)src; (void)count;
    assert(!"card write");
    return ESP_FAIL;
}
#endif

esp_err_t td_sd_close(td_sd_t *sd)
{
    assert((sd == &s_disk_a || sd == &s_disk_b) && sd->file);
    assert(fclose(sd->file) == 0);
    sd->file = NULL;
    return ESP_OK;
}

#undef f_mount
#define f_mount counted_f_mount
#include "../td_store.c"
#undef f_mount

int main(int argc, char **argv)
{
    char detail[96];
    assert(argc == 2);
    s_fixture = argv[1];

    td_sd_t *held = NULL;
    assert(td_sd_open(&held, detail, sizeof(detail)) == ESP_OK);

    s_mount_calls = 0;
    s_unmount_calls = 0;
    td_store_borrow_card(held);
    assert(s_mount_calls == 0 && s_unmount_calls == 0 && !s_borrow_mounted);

    /* Multiple metadata, listing, text, scan, map, and range reads reuse ONE f_mount. */
    bool is_dir = false;
    uint64_t fsize = 0;
    assert(td_store_stat("answers/demo/data.bin", &is_dir, &fsize, detail, sizeof(detail)) == ESP_OK);
    assert(!is_dir && fsize == 10000);
    assert(s_mount_calls == 1 && s_unmount_calls == 0 && s_borrow_mounted);

    td_store_item_t items[8];
    td_store_dir_page_t dir_page;
    assert(td_store_list_dir("answers/demo", NULL, items, 8, &dir_page, detail, sizeof(detail)) == ESP_OK);
    assert(dir_page.count == 3);
    assert(td_store_list_files("scripts", ".ds", NULL, items, 8, &dir_page, detail, sizeof(detail)) == ESP_OK);
    assert(dir_page.count == 1);

    uint8_t *text = NULL;
    size_t text_len = 0;
    assert(td_store_read_text("scripts/demo.ds", &text, &text_len, 4096, detail, sizeof(detail)) == ESP_OK);
    assert(text && text_len > 0);
    free(text);

    td_store_catalog_t catalog;
    assert(td_store_scan(&catalog) == ESP_OK && catalog.count == 16);

    /* 43-char stem (47-char filename) sidecar must be read and enforce readonly:true. */
    static const char long_ro_id[] = "z0123456789012345678901234567890123456789ab.img";
    td_image_page_t images;
    assert(td_store_list_images("scratch.img", &images) == ESP_OK);
    assert(images.count == 1 && !strcmp(images.entries[0].id, long_ro_id));
    assert(!images.entries[0].cdrom && !images.entries[0].allow_write);
    assert(!strcmp(images.entries[0].name, "Long Stem RO"));

    td_extent_map_t map;
    assert(td_store_map_image(long_ro_id, &map, detail, sizeof(detail)) == ESP_OK);
    assert(!map.cdrom && !map.allow_write);

    uint8_t chunk[64];
    assert(td_store_read_at("answers/demo/data.bin", 0, chunk, sizeof(chunk), detail, sizeof(detail)) == ESP_OK);
    assert(td_store_read_at("answers/demo/data.bin", 128, chunk, sizeof(chunk), detail, sizeof(detail)) == ESP_OK);
    assert(td_store_read_at("answers/demo/drivers/net/e1000.inf", 0, chunk, 11, detail, sizeof(detail)) == ESP_OK);
    /* Missing file does not drop the borrowed mount. */
    assert(td_store_stat("answers/no-such-file", &is_dir, &fsize, detail, sizeof(detail)) == ESP_ERR_NOT_FOUND);

    assert(s_mount_calls == 1 && s_unmount_calls == 0 && s_borrow_mounted);

    /* A card I/O error drops the borrowed mount so the next call remounts cleanly. */
    s_read_fail = 1;
    assert(td_store_stat("answers/demo/data.bin", &is_dir, &fsize, detail, sizeof(detail)) != ESP_OK);
    assert(s_unmount_calls == 1 && !s_borrow_mounted);
    s_read_fail = 0;
    assert(td_store_stat("answers/demo/data.bin", &is_dir, &fsize, detail, sizeof(detail)) == ESP_OK);
    assert(s_mount_calls == 2 && s_unmount_calls == 1 && s_borrow_mounted);

    /* Switching borrowed card handle unmounts the old card cleanly. */
    s_disk_b.file = fopen(s_fixture, "rb");
    assert(s_disk_b.file);
    assert(fseek(s_disk_b.file, 0, SEEK_END) == 0);
    s_disk_b.sectors = (uint64_t)ftell(s_disk_b.file) / 512U;
    td_store_borrow_card(&s_disk_b);
    assert(s_unmount_calls == 2 && !s_borrow_mounted);
    assert(td_store_stat("answers/demo/data.bin", &is_dir, &fsize, detail, sizeof(detail)) == ESP_OK);
    assert(s_mount_calls == 3 && s_unmount_calls == 2 && s_borrow_mounted);

    /* Releasing borrowed card unmounts cleanly and is idempotent. */
    td_store_borrow_card(NULL);
    assert(s_unmount_calls == 3 && !s_borrow_mounted && s_card == NULL && !s_read_open);
    td_store_borrow_card(NULL);
    assert(s_unmount_calls == 3);

    assert(td_sd_close(&s_disk_b) == ESP_OK);
    assert(td_sd_close(held) == ESP_OK);

    printf("PASS borrow mount reuse + 47-char readonly sidecar %s (1 f_mount across 11 calls, clean unmount)\n",
           s_fixture);
    return 0;
}
