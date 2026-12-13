/* Read-only SD profile catalog and verified immutable RAM snapshots. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "td_extents.h"
#include "td_media.h"
#include "td_sd.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char id[32];
    char name[64];
    char sha256[65];
    uint32_t size;
} td_store_entry_t;

typedef struct {
    td_store_entry_t entries[16];
    unsigned count;
    unsigned invalid;
    unsigned overflow;
    char detail[96];
} td_store_catalog_t;

/* Worker task only, never USB/UI callbacks or ISR. Each call exclusively opens
 * SD, mounts FAT/exFAT read-only, and closes every resource before returning.
 * scan sorts by id. invalid counts rejected profiles; overflow counts valid
 * profiles beyond capacity. detail records the first rejection/error.
 * A missing profile root returns ESP_ERR_NOT_FOUND; partial catalogs are not
 * returned on an I/O/mount/cleanup error. */
esp_err_t td_store_scan(td_store_catalog_t *catalog);

/* Re-read and compare the manifest, then verify the exact-size image SHA-256.
 * Success transfers a malloc-owned 64/128 KiB snapshot to the caller (free it).
 * On failure *out is NULL and *size is zero. detail is optional only when n=0.
 * This never changes the currently published USB snapshot. */
esp_err_t td_store_load(const td_store_entry_t *entry, uint8_t **out,
                        size_t *size, char *detail, size_t n);

/* The same checks as td_store_load (manifest unchanged, exact size, SHA-256), streamed through a 4 KiB
 * buffer: nothing is kept, so a profile can be verified while another snapshot occupies the RAM. */
esp_err_t td_store_verify(const td_store_entry_t *entry, char *detail, size_t n);

typedef struct {
    char name[16];
    esp_err_t result;
    uint64_t size;
    uint8_t present;
    char sha256[65];
} td_store_file_status_t;

typedef struct {
    td_store_file_status_t files[2];  // profile.json and config.img; no file contents are returned
    uint64_t card_bytes;
    unsigned filesystem;             // FatFs type: 1 FAT12, 2 FAT16, 3 FAT32, 4 exFAT
    char detail[96];
} td_store_inspection_t;

/* Read-only recovery/diagnostics: inspect only the two package paths for a validated id.
 * Reports partial files without parsing the manifest, creating directories, or changing card data. */
esp_err_t td_store_inspect(const char *id, td_store_inspection_t *out);

/* The card I/O FatFs goes through (disk_read, and disk_write in the builds that have it): fn(ctx, lba, buf, count,
 * write), e.g. main/profiles.c's retrying sd_io. ctx NULL: fn receives the td_sd_t * td_store is using. fn NULL
 * restores the default, td_sd_cardread / td_sd_cardwrite directly. Sole SD worker; set it before any card session. */
void td_store_set_io(td_media_io_fn fn, void *ctx);

/* Sole SD worker: borrow an already-open card handle while streaming extents so catalog/template/script
 * reads reuse one read-only FatFs mount without closing SDMMC. Pass NULL when releasing the card (this
 * closes the file td_store_read_at keeps open and unmounts FatFs). */
void td_store_borrow_card(td_sd_t *card);

#define TD_IMAGE_PAGE 16U    /* entries per listed page; the card may hold any number of images */
#define TD_IMAGE_ID_MAX 48U  /* ids are filenames: a longer name is reported as invalid, never truncated */

typedef struct {
    char id[TD_IMAGE_ID_MAX]; /* Filename under /tdongle/images, or "profile:<id>" */
    char name[64];
    uint64_t size_bytes;
    uint16_t block_size; /* 512 (.img) or 2048 (.iso) */
    bool cdrom;
    bool allow_write;
    uint8_t disc;        /* .iso sidecar "disc": 0 by size, 1 "cd", 2 "dvd" */
} td_image_entry_t;

/* One page of the image list, in id order (strcmp). */
typedef struct {
    td_image_entry_t entries[TD_IMAGE_PAGE];
    unsigned count;      /* entries on this page */
    unsigned total;      /* valid images on the card, all pages */
    unsigned invalid;    /* files skipped: unsupported, misaligned size, name too long */
    bool more;           /* images follow the last entry of this page */
    char detail[96];
} td_image_page_t;

/* List /tdongle/images (*.img, *.iso, optional <stem>.json) plus legacy /tdongle/profiles as profile:<id>: the
 * first TD_IMAGE_PAGE ids after `after` (NULL or "" = from the start). Each page reads the whole directory once
 * and keeps only one page, so memory does not grow with the card; sidecars are read for the listed entries
 * only. Paging by id rather than by offset stays consistent when files are added or removed between pages. */
esp_err_t td_store_list_images(const char *after, td_image_page_t *page);

/* Resolve an image id into a verified physical-sector extent map; FatFs is unmounted before return. */
esp_err_t td_store_map_image(const char *id, td_extent_map_t *map, char *detail, size_t n);
/* Whether td_store_map_image would map id as an optical image (an .iso): by its name alone, without the card. A
 * legacy profile:<id> and an .img are disks. */
bool td_store_image_optical(const char *id);

typedef struct {
    char name[48];
    uint64_t size;
    bool is_dir;
} td_store_item_t;

/* Paths below 0:/tdongle are '/' separated; each component [A-Za-z0-9_.-], 1-47 bytes, not starting with '.'
 * (so no '..' and no hidden names); the whole path at most TD_STORE_REL_MAX bytes. */
#define TD_STORE_REL_MAX 191U

typedef struct {
    unsigned count;    /* items returned, sorted by name (strcmp) */
    unsigned total;    /* valid items in the whole directory, every page */
    unsigned invalid;  /* names skipped because they break the rules above; hidden names (a leading '.', such as
                        * macOS's ._ files) are skipped without being counted */
    bool more;         /* valid items follow the last one returned */
} td_store_dir_page_t;

/* One page of the items under 0:/tdongle/<rel_dir>: the first cap names after `after` (NULL or "" = from the
 * start), sorted by name. The directory is read once and only one page is kept, so memory does not grow with
 * it; paging by name stays consistent when entries come and go between pages. A missing directory is empty. */
esp_err_t td_store_list_dir(const char *rel_dir, const char *after, td_store_item_t *items, unsigned cap,
                            td_store_dir_page_t *page, char *detail, size_t n);
/* The same, for the files whose name ends in suffix (non-empty, e.g. ".ds"; a name that is only the suffix does not
 * count): directories and other names are neither listed nor counted in total or invalid. */
esp_err_t td_store_list_files(const char *rel_dir, const char *suffix, const char *after, td_store_item_t *items,
                              unsigned cap, td_store_dir_page_t *page, char *detail, size_t n);

/* Read a bounded file under 0:/tdongle/<rel_path>; allocates *size + 1 bytes with a trailing NUL. A file longer than
 * max_bytes is not read: ESP_ERR_INVALID_SIZE (no other outcome gives that code). */
esp_err_t td_store_read_text(const char *rel_path, uint8_t **out, size_t *size,
                             size_t max_bytes, char *detail, size_t n);

/* Kind and size of 0:/tdongle/<rel_path> ("" is 0:/tdongle itself). ESP_ERR_NOT_FOUND when it does not exist. */
esp_err_t td_store_stat(const char *rel_path, bool *is_dir, uint64_t *size, char *detail, size_t n);

/* Bytes [offset, offset + len) of the file 0:/tdongle/<rel_path>; the range must lie inside the file
 * (ESP_ERR_INVALID_SIZE otherwise). With a borrowed card the file stays open between calls, so a reader going
 * through one file (the answer disk's copied files, a request at a time) seeks instead of opening it again;
 * the next call for another file, any other card session or returning the borrowed card closes it. Without a
 * borrowed card every call is a whole session of its own. */
esp_err_t td_store_read_at(const char *rel_path, uint64_t offset, uint8_t *buf, uint32_t len,
                           char *detail, size_t n);

#ifdef __cplusplus
}
#endif

#ifdef TD_PROFILE_SEED
/* At most this many seeded files may have previous versions (tools/seed_previous; td_store.c checks it at build
 * time), so updated_path always names every file a run updated. */
#define TD_STORE_SEED_UPDATED_MAX 16U
/* What td_store_seed did. Each seeded file counts once: created (missing), identical (left alone), kept (a file the
 * device tests write into, present with its size: left alone), updated (held a known previous version byte for
 * byte: replaced), remnants (only zero bytes, left by a failed write: replaced). updated_path names the updated
 * ones in table order (strings of the seed's constant table). A refused run writes nothing and counts nothing; a
 * run that fails while writing counts the files done before the failure. */
typedef struct {
    unsigned files, created, identical, kept, updated, remnants;
    const char *updated_path[TD_STORE_SEED_UPDATED_MAX];
} td_store_seed_report_t;
esp_err_t td_store_seed(td_store_seed_report_t *report, char *detail, size_t n);
#endif
