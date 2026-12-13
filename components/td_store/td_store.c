#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "mbedtls/sha256.h"
#include "ff.h"
#include "diskio.h"
#include "td_sd.h"
#include "td_store.h"
#include "td_store_priv.h"
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#else
#include <time.h>
#endif

#define PROFILE_ROOT "0:/tdongle/profiles"
#define IMAGE_ROOT   "0:/tdongle/images"
#define TDONGLE_ROOT "0:/tdongle"
#define MANIFEST_MAX 2048
#define IMAGE_SMALL 65536U
#define IMAGE_LARGE 131072U
#define CATALOG_MAX 16U
#define READ_CHUNK 4096U

#define REL_PATH_BUF 256    /* holds TDONGLE_ROOT "/" and a relative path of at most TD_STORE_REL_MAX bytes */

/* Owned only between td_sd_open and close by the sole SD worker. No USB task
 * may access this component; only completed malloc-owned snapshots cross cores. */
static td_sd_t *s_card;
static td_sd_t *s_borrowed_card;

/* Mounted FatFs reused across store calls while a card is borrowed, plus the
 * file td_store_read_at keeps open on that mount between range reads. */
static FATFS s_borrow_fs;
static bool s_borrow_mounted;
static FIL s_read_file;
static bool s_read_open;
static char s_read_rel[TD_STORE_REL_MAX + 1];

/* The card I/O FatFs goes through (td_store_set_io): NULL means td_sd_cardread / td_sd_cardwrite directly. */
static td_media_io_fn s_io;
static void *s_io_ctx;

#ifndef TD_RECOVERY_ONLY
/* The write window. FatFs may write the card only while it is open: between td_fm_job_begin and td_fm_job_end
 * (td_fm.c, through td_store_fm_open/close) or inside td_store_seed. Outside it disk_status reports STA_PROTECT, so
 * every FatFs write API fails with FR_WRITE_PROTECTED before it touches anything, and disk_write itself refuses with
 * RES_WRPRT. Sole SD worker only, like the rest of this file. */
static bool s_write_window;

/* The session clock for FatFs timestamps (get_fattime): local seconds since 1970-01-01 at the injectable monotonic
 * time s_clock_us; 0 = none (FatFs then stamps 2026-01-01 00:00). */
static int64_t s_clock_local;
static int64_t s_clock_us;
#endif
static int64_t (*s_now_fn)(void);

static void read_close(void)
{
    if (!s_read_open) {
        return;
    }
    s_read_open = false;
    f_close(&s_read_file);
}

static void borrow_unmount(void)
{
    read_close();
    if (s_borrow_mounted) {
        s_borrow_mounted = false;
        f_mount(NULL, "0:", 0);
    }
    s_card = NULL;
}

void td_store_borrow_card(td_sd_t *card)
{
    if (card != s_borrowed_card) {
        borrow_unmount();
    }
    s_borrowed_card = card;
}

static void detail_set(char *detail, size_t n, const char *fmt, ...)
{
    va_list ap;
    if (!n) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(detail, n, fmt, ap);
    va_end(ap);
}

static esp_err_t ff_error(FRESULT fr)
{
    switch (fr) {
    case FR_OK: return ESP_OK;
    case FR_NO_FILE:
    case FR_NO_PATH: return ESP_ERR_NOT_FOUND;
    case FR_NOT_ENOUGH_CORE: return ESP_ERR_NO_MEM;
    case FR_TIMEOUT: return ESP_ERR_TIMEOUT;
    case FR_NO_FILESYSTEM: return ESP_ERR_NOT_SUPPORTED;
    case FR_INVALID_NAME:
    case FR_INVALID_PARAMETER: return ESP_ERR_INVALID_ARG;
    case FR_NOT_READY:
    case FR_INVALID_OBJECT:
    case FR_NOT_ENABLED: return ESP_ERR_INVALID_STATE;
    default: return ESP_FAIL;
    }
}

DSTATUS disk_initialize(BYTE drive)
{
    if (drive != 0 || !s_card || !td_sd_sector_count(s_card)) {
        return STA_NOINIT;
    }
#ifdef TD_RECOVERY_ONLY
    return STA_PROTECT;
#else
    return s_write_window ? 0 : STA_PROTECT;
#endif
}

DSTATUS disk_status(BYTE drive)
{
    return disk_initialize(drive);
}

void td_store_set_io(td_media_io_fn fn, void *ctx)
{
    s_io = fn;
    s_io_ctx = ctx;
}

/* One transfer through the hook, or straight to the card. ctx NULL: the hook gets the card td_store is using. */
static esp_err_t card_io(uint64_t sector, void *buf, UINT count, bool write)
{
    if (s_io) {
        return s_io(s_io_ctx ? s_io_ctx : s_card, sector, buf, count, write);
    }
#ifdef TD_RECOVERY_ONLY
    (void)write;
    return td_sd_cardread(s_card, sector, buf, count);
#elif defined(TD_PROFILE_SEED)
    return write ? td_sd_seedwrite(s_card, sector, buf, count) : td_sd_cardread(s_card, sector, buf, count);
#else
    return write ? td_sd_cardwrite(s_card, sector, buf, count) : td_sd_cardread(s_card, sector, buf, count);
#endif
}

DRESULT disk_read(BYTE drive, BYTE *dst, LBA_t sector, UINT count)
{
    uint64_t capacity;
    if (drive || !s_card) {
        return RES_NOTRDY;
    }
    capacity = td_sd_sector_count(s_card);
    if (!dst || !count || sector >= capacity || count > capacity - sector) {
        return RES_PARERR;
    }
    return card_io(sector, dst, count, false) == ESP_OK ? RES_OK : RES_ERROR;
}

#ifndef TD_RECOVERY_ONLY
/* The only FatFs path to a card write, refused outside the write window (see s_write_window). The recovery build has
 * no disk_write at all (ffconf.h maps it to an undefined symbol). The buffer is FatFs's window or the caller's data;
 * td_sd_cardwrite copies anything that is not internal DMA RAM through a bounce buffer. */
DRESULT disk_write(BYTE drive, const BYTE *src, LBA_t sector, UINT count)
{
    uint64_t capacity;
    if (drive || !s_card) {
        return RES_NOTRDY;
    }
    if (!s_write_window) {
        return RES_WRPRT;
    }
    capacity = td_sd_sector_count(s_card);
    if (!src || !count || sector >= capacity || count > capacity - sector) {
        return RES_PARERR;
    }
    return card_io(sector, (void *)src, count, true) == ESP_OK ? RES_OK : RES_ERROR;
}

/* The FAT timestamp (bits: year-1980 << 25, month << 21, day << 16, hour << 11, minute << 5, sec / 2) of
 * local seconds since 1970-01-01, clamped to FAT's 1980-01-01 .. 2107-12-31 range. Days to civil date: the
 * proleptic Gregorian algorithm of H. Hinnant, "chrono-Compatible Low-Level Date Algorithms" (civil_from_days). */
static DWORD fat_time_of(int64_t local)
{
    if (local < INT64_C(315532800)) {           /* 1980-01-01 00:00:00 */
        local = INT64_C(315532800);
    }
    if (local > INT64_C(4354819199)) {          /* 2107-12-31 23:59:59 */
        local = INT64_C(4354819199);
    }
    int64_t days = local / 86400, sec = local % 86400;
    int64_t z = days + 719468, era = z / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp < 10 ? mp + 3 : mp - 9;
    int64_t y = yoe + era * 400 + (m <= 2);
    return (DWORD)(y - 1980) << 25 | (DWORD)m << 21 | (DWORD)d << 16 | (DWORD)(sec / 3600) << 11 |
           (DWORD)(sec / 60 % 60) << 5 | (DWORD)(sec % 60 / 2);
}

/* The clock is set by the command task (`fm clock`) and read by the worker (any write stamps a time): both 64-bit
 * halves change together, never torn. */
#ifdef ESP_PLATFORM
static portMUX_TYPE s_clock_mux = portMUX_INITIALIZER_UNLOCKED;
#define CLOCK_LOCK() portENTER_CRITICAL(&s_clock_mux)
#define CLOCK_UNLOCK() portEXIT_CRITICAL(&s_clock_mux)
#else
#define CLOCK_LOCK() do { } while (0)
#define CLOCK_UNLOCK() do { } while (0)
#endif
DWORD get_fattime(void)
{
    CLOCK_LOCK();
    int64_t local = s_clock_local, at = s_clock_us;
    CLOCK_UNLOCK();
    if (local <= 0) {
        return (DWORD)(FF_NORTC_YEAR - 1980) << 25 | (DWORD)FF_NORTC_MON << 21 | (DWORD)FF_NORTC_MDAY << 16;
    }
    return fat_time_of(local + (td_store_now_us() - at) / 1000000);
}

void td_store_clock_set(int64_t local_seconds, int64_t at_us)
{
    CLOCK_LOCK();
    s_clock_local = local_seconds > 0 ? local_seconds : 0;
    s_clock_us = at_us;
    CLOCK_UNLOCK();
}

DWORD td_store_fat_time(int64_t local_seconds)
{
    return local_seconds > 0 ? fat_time_of(local_seconds) : get_fattime();
}
#endif

static int64_t default_now_us(void)
{
#ifdef ESP_PLATFORM
    return esp_timer_get_time();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
#endif
}

int64_t td_store_now_us(void)
{
    return s_now_fn ? s_now_fn() : default_now_us();
}

void td_store_set_now_fn(int64_t (*now_us)(void))
{
    s_now_fn = now_us;
}

DRESULT disk_ioctl(BYTE drive, BYTE cmd, void *arg)
{
    if (drive || !s_card) {
        return RES_NOTRDY;
    }
    switch (cmd) {
    case CTRL_SYNC: return RES_OK;
    case GET_SECTOR_COUNT:
        if (!arg) return RES_PARERR;
        *(LBA_t *)arg = td_sd_sector_count(s_card);
        return RES_OK;
    case GET_SECTOR_SIZE:
        if (!arg) return RES_PARERR;
        *(WORD *)arg = 512;
        return RES_OK;
#ifdef TD_PROFILE_SEED
    case GET_BLOCK_SIZE:
        if (!arg) return RES_PARERR;
        *(DWORD *)arg = 1;
        return RES_OK;
#endif
    default: return RES_PARERR;
    }
}

#ifndef TD_RECOVERY_ONLY
/* td_fm.c's view of the borrowed mount (td_store_priv.h). */
esp_err_t td_store_fm_open(FATFS **fs_out, FRESULT *fr_out)
{
    FRESULT fr = FR_OK;
    *fs_out = NULL;
    *fr_out = FR_OK;
    if (!s_borrowed_card) {
        return ESP_ERR_INVALID_STATE;
    }
    read_close();  /* a kept read-only file would make the file manager's own operations FR_LOCKED */
    s_card = s_borrowed_card;
    if (!s_borrow_mounted) {
        memset(&s_borrow_fs, 0, sizeof(s_borrow_fs));
        fr = f_mount(&s_borrow_fs, "0:", 1);
        if (fr != FR_OK) {
            f_mount(NULL, "0:", 0);
            s_card = NULL;
            *fr_out = fr;
            return ff_error(fr);
        }
        s_borrow_mounted = true;
    }
    s_write_window = true;
    *fs_out = &s_borrow_fs;
    return ESP_OK;
}

void td_store_fm_close(bool drop_mount)
{
    s_write_window = false;
    if (drop_mount) {
        borrow_unmount();
    }
}

bool td_store_fm_mounted(void)
{
    return s_borrow_mounted && s_borrowed_card;
}

FATFS *td_store_fm_fs(void)
{
    return s_borrow_mounted ? &s_borrow_fs : NULL;
}
#endif

static esp_err_t session_open(FATFS *local_fs, FATFS **fs_out, td_sd_t **card,
                              char *detail, size_t n)
{
    FRESULT fr;
    read_close();
    if (s_borrowed_card) {
        *card = s_borrowed_card;
        s_card = s_borrowed_card;
        if (!s_borrow_mounted) {
            memset(&s_borrow_fs, 0, sizeof(s_borrow_fs));
            fr = f_mount(&s_borrow_fs, "0:", 1);
            if (fr != FR_OK) {
                detail_set(detail, n, "SD mount: FatFs %u", (unsigned)fr);
                f_mount(NULL, "0:", 0);
                s_card = NULL;
                *card = NULL;
                return ff_error(fr);
            }
            s_borrow_mounted = true;
        }
        if (fs_out) {
            *fs_out = &s_borrow_fs;
        }
        return ESP_OK;
    }
    esp_err_t err = td_sd_open(card, detail, n);
    if (err != ESP_OK) {
        return err;
    }
    s_card = *card;
    memset(local_fs, 0, sizeof(*local_fs));
    fr = f_mount(local_fs, "0:", 1);
    if (fr != FR_OK) {
        detail_set(detail, n, "SD mount: FatFs %u", (unsigned)fr);
        f_mount(NULL, "0:", 0);
        s_card = NULL;
        td_sd_close(*card);
        *card = NULL;
        return ff_error(fr);
    }
    if (fs_out) {
        *fs_out = local_fs;
    }
    return ESP_OK;
}

static esp_err_t session_close(td_sd_t *card, esp_err_t err,
                               char *detail, size_t n)
{
    if (card && card == s_borrowed_card) {
        /* Keep s_borrow_fs mounted across borrowed operations unless a card/FS
         * I/O error occurred, in which case drop the mount so the next call
         * remounts cleanly. */
        if (err == ESP_FAIL || err == ESP_ERR_TIMEOUT) {
            borrow_unmount();
        }
        return err;
    }
    FRESULT fr = f_mount(NULL, "0:", 0);
    esp_err_t cleanup = ESP_OK;
    s_card = NULL;
    if (card) {
        cleanup = td_sd_close(card);
    }
    if (err == ESP_OK && fr != FR_OK) {
        err = ff_error(fr);
        detail_set(detail, n, "SD unmount: FatFs %u", (unsigned)fr);
    }
    if (err == ESP_OK && cleanup != ESP_OK) {
        err = cleanup;
        detail_set(detail, n, "SD close: %s", esp_err_to_name(cleanup));
    }
    return err;
}

static bool valid_id(const char *id)
{
    size_t i;
    for (i = 0; i < 32 && id[i]; ++i) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-')) {
            return false;
        }
    }
    return i > 0 && i < 32 && strcmp(id, "builtin") != 0;
}

static bool valid_name(const char *name)
{
    size_t i;
    for (i = 0; i < 64 && name[i]; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c > 0x7e) {
            return false;
        }
    }
    return i > 0 && i < 64;
}

static bool valid_hash(const char *hash)
{
    size_t i;
    for (i = 0; i < 64; ++i) {
        if (!((hash[i] >= '0' && hash[i] <= '9') ||
              (hash[i] >= 'a' && hash[i] <= 'f'))) {
            return false;
        }
    }
    return hash[64] == '\0';
}

static bool valid_entry(const td_store_entry_t *entry)
{
    return entry && valid_id(entry->id) && valid_name(entry->name) &&
           valid_hash(entry->sha256) &&
           (entry->size == IMAGE_SMALL || entry->size == IMAGE_LARGE);
}

static bool same_entry(const td_store_entry_t *a, const td_store_entry_t *b)
{
    return a->size == b->size && !strcmp(a->id, b->id) &&
           !strcmp(a->name, b->name) && !strcmp(a->sha256, b->sha256);
}

/* A flat scalar-only object bounds parser stack use. Reject embedded NUL,
 * including decoded \u0000, before cJSON loses string length information. */
static bool flat_json(const char *text, size_t size)
{
    bool string = false;
    unsigned objects = 0;
    size_t i;
    for (i = 0; i < size; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (!c) return false;
        if (string) {
            if (c == '\\') {
                if (++i >= size) return false;
                if (text[i] == 'u' && i + 4 < size &&
                    !memcmp(text + i + 1, "0000", 4)) return false;
            } else if (c == '"') {
                string = false;
            }
        } else if (c == '"') {
            string = true;
        } else if (c == '[' || c == ']') {
            return false;
        } else if (c == '{' && ++objects > 1) {
            return false;
        }
    }
    return !string && objects == 1;
}

static esp_err_t parse_manifest(const char *text, size_t len, const char *id,
                                 td_store_entry_t *entry)
{
    static const char *const fields[] = {
        "version", "id", "name", "image", "size", "sha256"
    };
    cJSON *root, *item;
    cJSON *values[6] = {0};
    unsigned seen = 0;
    esp_err_t err = ESP_ERR_INVALID_ARG;
    if (!flat_json(text, len)) return err;
    root = cJSON_ParseWithLengthOpts(text, len + 1, NULL, 1);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return err;
    }
    for (item = root->child; item; item = item->next) {
        unsigned i;
        for (i = 0; i < 6; ++i) {
            if (!strcmp(item->string, fields[i])) break;
        }
        if (i == 6 || (seen & (1U << i))) goto done;
        seen |= 1U << i;
        values[i] = item;
    }
    if (seen != 63 || !cJSON_IsNumber(values[0]) ||
        values[0]->valuedouble != 1 || !cJSON_IsString(values[1]) ||
        !cJSON_IsString(values[2]) || !cJSON_IsString(values[3]) ||
        !cJSON_IsNumber(values[4]) || !cJSON_IsString(values[5])) goto done;
    if (!valid_id(values[1]->valuestring) ||
        strcmp(values[1]->valuestring, id) ||
        !valid_name(values[2]->valuestring) ||
        strcmp(values[3]->valuestring, "config.img") ||
        (values[4]->valuedouble != IMAGE_SMALL &&
         values[4]->valuedouble != IMAGE_LARGE) ||
        strlen(values[5]->valuestring) != 64 ||
        !valid_hash(values[5]->valuestring)) goto done;
    memset(entry, 0, sizeof(*entry));
    strcpy(entry->id, values[1]->valuestring);
    strcpy(entry->name, values[2]->valuestring);
    strcpy(entry->sha256, values[5]->valuestring);
    entry->size = (uint32_t)values[4]->valuedouble;
    err = ESP_OK;
done:
    cJSON_Delete(root);
    return err;
}

static esp_err_t read_manifest(const char *id, td_store_entry_t *entry,
                               char *detail, size_t n)
{
    char path[96];
    char *text = NULL;
    FIL file;
    FILINFO info;
    UINT got;
    FRESULT fr;
    esp_err_t err;
    snprintf(path, sizeof(path), PROFILE_ROOT "/%s/profile.json", id);
    fr = f_open(&file, path, FA_READ);
    if (fr != FR_OK) {
        detail_set(detail, n, "%s: manifest open FatFs %u", id, (unsigned)fr);
        return ff_error(fr);
    }
    if (!f_size(&file) || f_size(&file) > MANIFEST_MAX) {
        err = ESP_ERR_INVALID_SIZE;
        detail_set(detail, n, "%s: manifest must be 1..2048 bytes", id);
        goto close;
    }
    text = malloc((size_t)f_size(&file) + 1);
    if (!text) {
        err = ESP_ERR_NO_MEM;
        detail_set(detail, n, "%s: manifest allocation failed", id);
        goto close;
    }
    fr = f_read(&file, text, (UINT)f_size(&file), &got);
    if (fr != FR_OK || got != f_size(&file)) {
        err = fr == FR_OK ? ESP_FAIL : ff_error(fr);
        detail_set(detail, n, "%s: manifest read FatFs %u", id, (unsigned)fr);
        goto close;
    }
    text[got] = '\0';
    err = parse_manifest(text, got, id, entry);
    if (err != ESP_OK) {
        detail_set(detail, n, "%s: invalid manifest schema", id);
    }
close:
    free(text);
    fr = f_close(&file);
    if (err == ESP_OK && fr != FR_OK) {
        err = ff_error(fr);
        detail_set(detail, n, "%s: manifest close FatFs %u", id, (unsigned)fr);
    }
    if (err != ESP_OK) return err;
    snprintf(path, sizeof(path), PROFILE_ROOT "/%s/config.img", id);
    fr = f_stat(path, &info);
    if (fr != FR_OK) {
        detail_set(detail, n, "%s: image stat FatFs %u", id, (unsigned)fr);
        return ff_error(fr);
    }
    if ((info.fattrib & AM_DIR) || info.fsize != entry->size) {
        detail_set(detail, n, "%s: image size/type mismatch", id);
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

static bool profile_invalid(esp_err_t err)
{
    return err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_SIZE ||
           err == ESP_ERR_NOT_FOUND;
}

static void catalog_insert(td_store_catalog_t *catalog,
                           const td_store_entry_t *entry)
{
    unsigned pos = 0, end;
    while (pos < catalog->count &&
           strcmp(catalog->entries[pos].id, entry->id) < 0) ++pos;
    if (pos < catalog->count &&
        !strcmp(catalog->entries[pos].id, entry->id)) {
        ++catalog->invalid;
        if (!catalog->detail[0]) {
            detail_set(catalog->detail, sizeof(catalog->detail),
                       "%s: duplicate profile id", entry->id);
        }
        return;
    }
    if (catalog->count == CATALOG_MAX) {
        ++catalog->overflow;
        if (pos == CATALOG_MAX) return;
    } else {
        ++catalog->count;
    }
    end = catalog->count - 1;
    while (end > pos) {
        catalog->entries[end] = catalog->entries[end - 1];
        --end;
    }
    catalog->entries[pos] = *entry;
}

esp_err_t td_store_scan(td_store_catalog_t *catalog)
{
    FATFS fs;
    td_sd_t *card = NULL;
    FF_DIR directory;
    FILINFO info;
    td_store_entry_t entry;
    FRESULT fr;
    esp_err_t err;
    char reason[96];
    if (!catalog) return ESP_ERR_INVALID_ARG;
    memset(catalog, 0, sizeof(*catalog));
    err = session_open(&fs, NULL, &card, catalog->detail, sizeof(catalog->detail));
    if (err != ESP_OK) return err;
    fr = f_opendir(&directory, PROFILE_ROOT);
    if (fr != FR_OK) {
        err = ff_error(fr);
        detail_set(catalog->detail, sizeof(catalog->detail),
                   "Profile root: FatFs %u", (unsigned)fr);
        goto done;
    }
    for (;;) {
        fr = f_readdir(&directory, &info);
        if (fr != FR_OK) {
            err = ff_error(fr);
            detail_set(catalog->detail, sizeof(catalog->detail),
                       "Profile directory read: FatFs %u", (unsigned)fr);
            break;
        }
        if (!info.fname[0]) break;
        /* This is not a recursive file scan. Ignore files and dot entries. */
        if (!(info.fattrib & AM_DIR) || !strcmp(info.fname, ".") ||
            !strcmp(info.fname, "..")) continue;
        if (!valid_id(info.fname)) {
            ++catalog->invalid;
            if (!catalog->detail[0]) {
                detail_set(catalog->detail, sizeof(catalog->detail),
                           "Rejected directory: invalid/reserved profile id");
            }
            continue;
        }
        reason[0] = '\0';
        err = read_manifest(info.fname, &entry, reason, sizeof(reason));
        if (err != ESP_OK) {
            if (!profile_invalid(err)) {
                detail_set(catalog->detail, sizeof(catalog->detail), "%s", reason);
                break;
            }
            ++catalog->invalid;
            if (!catalog->detail[0]) {
                detail_set(catalog->detail, sizeof(catalog->detail), "%s", reason);
            }
            err = ESP_OK;
            continue;
        }
        catalog_insert(catalog, &entry);
    }
    fr = f_closedir(&directory);
    if (err == ESP_OK && fr != FR_OK) {
        err = ff_error(fr);
        detail_set(catalog->detail, sizeof(catalog->detail),
                   "Profile directory close: FatFs %u", (unsigned)fr);
    }
done:
    err = session_close(card, err, catalog->detail, sizeof(catalog->detail));
    if (err != ESP_OK) {
        memset(catalog->entries, 0, sizeof(catalog->entries));
        catalog->count = 0;
    } else if (!catalog->detail[0]) {
        detail_set(catalog->detail, sizeof(catalog->detail),
                   "%u profiles, %u invalid, %u overflow", catalog->count,
                   catalog->invalid, catalog->overflow);
    }
    return err;
}

/* One read path for both uses: stream the image through SHA-256, either into a full snapshot (keep != NULL)
 * or through a 4 KiB chunk that is discarded (verify only, so a check never needs a second image in RAM). */
static esp_err_t read_image(const td_store_entry_t *entry, uint8_t **keep, char *detail, size_t n)
{
    FATFS fs;
    td_sd_t *card = NULL;
    td_store_entry_t current;
    FIL file;
    bool opened = false;
    uint8_t *image = NULL;
    uint8_t digest[32];
    char hash[65], path[96];
    static const char hex[] = "0123456789abcdef";
    size_t offset;
    FRESULT fr;
    esp_err_t err;
    mbedtls_sha256_context sha;
    err = session_open(&fs, NULL, &card, detail, n);
    if (err != ESP_OK) return err;
    mbedtls_sha256_init(&sha);
    err = read_manifest(entry->id, &current, detail, n);
    if (err != ESP_OK) goto done;
    if (!same_entry(entry, &current)) {
        err = ESP_ERR_INVALID_STATE;
        detail_set(detail, n, "%s: manifest changed; scan again", entry->id);
        goto done;
    }
    snprintf(path, sizeof(path), PROFILE_ROOT "/%s/config.img", entry->id);
    fr = f_open(&file, path, FA_READ);
    if (fr != FR_OK) {
        err = ff_error(fr);
        detail_set(detail, n, "%s: image open FatFs %u", entry->id, (unsigned)fr);
        goto done;
    }
    opened = true;
    if (f_size(&file) != entry->size) {
        err = ESP_ERR_INVALID_SIZE;
        detail_set(detail, n, "%s: image size changed", entry->id);
        goto done;
    }
    image = malloc(keep ? entry->size : READ_CHUNK);
    if (!image) {
        err = ESP_ERR_NO_MEM;
        detail_set(detail, n, "%s: snapshot allocation failed", entry->id);
        goto done;
    }
    if (mbedtls_sha256_starts(&sha, 0) != 0) {
        err = ESP_FAIL;
        detail_set(detail, n, "%s: SHA-256 failed", entry->id);
        goto done;
    }
    for (offset = 0; offset < entry->size; offset += READ_CHUNK) {
        UINT got = 0;
        uint8_t *chunk = keep ? image + offset : image;
        fr = f_read(&file, chunk, READ_CHUNK, &got);
        if (fr != FR_OK || got != READ_CHUNK) {
            err = fr == FR_OK ? ESP_FAIL : ff_error(fr);
            detail_set(detail, n, "%s: image read FatFs %u", entry->id, (unsigned)fr);
            goto done;
        }
        if (mbedtls_sha256_update(&sha, chunk, READ_CHUNK) != 0) {
            err = ESP_FAIL;
            detail_set(detail, n, "%s: SHA-256 failed", entry->id);
            goto done;
        }
    }
    if (mbedtls_sha256_finish(&sha, digest) != 0) {
        err = ESP_FAIL;
        detail_set(detail, n, "%s: SHA-256 failed", entry->id);
        goto done;
    }
    for (offset = 0; offset < sizeof(digest); ++offset) {
        hash[offset * 2] = hex[digest[offset] >> 4];
        hash[offset * 2 + 1] = hex[digest[offset] & 15];
    }
    hash[64] = '\0';
    if (strcmp(hash, entry->sha256)) {
        err = ESP_ERR_INVALID_CRC;
        detail_set(detail, n, "%s: image SHA-256 mismatch", entry->id);
        goto done;
    }
    detail_set(detail, n, "%s: verified %lu bytes", entry->id,
               (unsigned long)entry->size);
done:
    if (opened) {
        fr = f_close(&file);
        if (err == ESP_OK && fr != FR_OK) {
            err = ff_error(fr);
            detail_set(detail, n, "%s: image close FatFs %u", entry->id, (unsigned)fr);
        }
    }
    mbedtls_sha256_free(&sha);
    err = session_close(card, err, detail, n);
    if (err == ESP_OK && keep) {
        *keep = image;
    } else {
        free(image);
    }
    return err;
}

esp_err_t td_store_load(const td_store_entry_t *entry, uint8_t **out,
                        size_t *size, char *detail, size_t n)
{
    if (out) *out = NULL;
    if (size) *size = 0;
    if (n && detail) detail[0] = '\0';
    if (!out || !size || (n && !detail) || !valid_entry(entry)) {
        if (detail) detail_set(detail, n, "Invalid profile load arguments");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = read_image(entry, out, detail, n);
    if (err == ESP_OK) *size = entry->size;
    return err;
}

esp_err_t td_store_verify(const td_store_entry_t *entry, char *detail, size_t n)
{
    if (n && detail) detail[0] = '\0';
    if ((n && !detail) || !valid_entry(entry)) {
        if (detail) detail_set(detail, n, "Invalid profile verify arguments");
        return ESP_ERR_INVALID_ARG;
    }
    return read_image(entry, NULL, detail, n);
}

esp_err_t td_store_inspect(const char *id, td_store_inspection_t *out)
{
    FATFS local_fs;
    FATFS *fs = NULL;
    td_sd_t *card = NULL;
    char path[96];
    const char *names[] = {"profile.json", "config.img"};
    bool io_err = false;
    if (!out || !valid_id(id)) { return ESP_ERR_INVALID_ARG; }
    memset(out, 0, sizeof(*out));
    esp_err_t err = session_open(&local_fs, &fs, &card, out->detail, sizeof(out->detail));
    if (err != ESP_OK) { return err; }
    out->card_bytes = td_sd_sector_count(card) * UINT64_C(512);
    out->filesystem = (unsigned)fs->fs_type;
    for (unsigned i = 0; i < 2; i++) {
        FIL file;
        snprintf(out->files[i].name, sizeof(out->files[i].name), "%s", names[i]);
        snprintf(path, sizeof(path), PROFILE_ROOT "/%s/%s", id, names[i]);
        FRESULT fr = f_open(&file, path, FA_READ);
        if (fr != FR_OK) {
            out->files[i].result = ff_error(fr);
            if (out->files[i].result == ESP_FAIL || out->files[i].result == ESP_ERR_TIMEOUT) {
                io_err = true;
            }
            continue;
        }
        out->files[i].present = 1;
        out->files[i].size = f_size(&file);
        out->files[i].result = ESP_ERR_INVALID_SIZE;
        if (f_size(&file) <= IMAGE_LARGE) {
            size_t bytes = (size_t)f_size(&file), at = 0;
            uint8_t *contents = malloc(bytes ? bytes : 1);
            out->files[i].result = contents ? ESP_OK : ESP_ERR_NO_MEM;
            while (contents && at < bytes) {
                UINT got, want = (UINT)(bytes - at < READ_CHUNK ? bytes - at : READ_CHUNK);
                fr = f_read(&file, contents + at, want, &got);
                if (fr != FR_OK || got != want) {
                    out->files[i].result = fr == FR_OK ? ESP_FAIL : ff_error(fr);
                    break;
                }
                at += got;
            }
            if (contents && out->files[i].result == ESP_OK) {
                uint8_t digest[32];
                static const char hex[] = "0123456789abcdef";
                if (mbedtls_sha256(contents, bytes, digest, 0)) { out->files[i].result = ESP_FAIL; }
                else {
                    for (unsigned j = 0; j < sizeof(digest); j++) {
                        out->files[i].sha256[j * 2] = hex[digest[j] >> 4];
                        out->files[i].sha256[j * 2 + 1] = hex[digest[j] & 15];
                    }
                    out->files[i].sha256[64] = '\0';
                }
            }
            free(contents);
        }
        fr = f_close(&file);
        if (out->files[i].result == ESP_OK && fr != FR_OK) { out->files[i].result = ff_error(fr); }
        if (out->files[i].result == ESP_FAIL || out->files[i].result == ESP_ERR_TIMEOUT) {
            io_err = true;
        }
    }
    if (io_err && card == s_borrowed_card) {
        borrow_unmount();
    }
    return session_close(card, ESP_OK, out->detail, sizeof(out->detail));
}

static bool valid_segment(const char *s, size_t len, size_t max_len)
{
    if (len == 0 || len >= max_len || s[0] == '.') {
        return false; /* Reject '.', '..', and hidden/AppleDouble '._*' files */
    }
    for (size_t i = 0; i < len; ++i) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    return true;
}

static bool valid_rel_path(const char *rel)
{
    if (!rel) return false;
    if (rel[0] == '\0') return true; /* root of 0:/tdongle */
    size_t total = strlen(rel);
    if (total > TD_STORE_REL_MAX || rel[0] == '/' || rel[total - 1U] == '/') return false;
    const char *p = rel;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (!valid_segment(p, len, 48U)) return false;
        if (!slash) break;
        p = slash + 1;
    }
    return true;
}

static char lower_ascii(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool ends_ci(const char *s, size_t len, const char *ext)
{
    size_t elen = strlen(ext);
    if (len <= elen) return false;
    for (size_t i = 0; i < elen; ++i) {
        if (lower_ascii(s[len - elen + i]) != ext[i]) return false;
    }
    return true;
}

/* Image ids are the filenames people give them (spaces, UTF-8): anything a FAT/exFAT name may hold except a
 * leading '.' (hidden, AppleDouble '._*'). Ids also come from commands, so this is what keeps a path separator,
 * a drive prefix or a control byte out of the path built from one. The length is checked separately. */
static bool image_name_ok(const char *s, size_t len)
{
    if (len == 0 || s[0] == '.') return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f || strchr("\"*/:<>?\\|", c)) return false;
    }
    return true;
}

static bool image_ext(const char *fname, bool *cdrom, size_t *stem_len)
{
    size_t len = strlen(fname);
    if (!image_name_ok(fname, len)) return false;
    if (ends_ci(fname, len, ".iso")) {
        *cdrom = true;
        *stem_len = len - 4U;
        return true;
    }
    if (ends_ci(fname, len, ".img")) {
        *cdrom = false;
        *stem_len = len - 4U;
        return true;
    }
    return false;
}

/* Optional <stem>.json: "name" (display), "readonly": true (forbid rw), and for .iso "disc": "cd" or "dvd" to
 * put the image in the drive as that medium instead of choosing by size. */
static void read_image_sidecar(const char *fname, size_t stem_len,
                               char *name, size_t name_sz, bool *allow_write, uint8_t *disc)
{
    *disc = 0;
    char path[96];
    char buf[MANIFEST_MAX + 1] __attribute__((aligned(4)));
    FIL file;
    UINT got = 0;
    size_t copy = stem_len < name_sz - 1U ? stem_len : name_sz - 1U;
    memcpy(name, fname, copy);
    name[copy] = '\0';
    if (stem_len >= TD_IMAGE_ID_MAX - 4U) return;
    snprintf(path, sizeof(path), IMAGE_ROOT "/%.*s.json", (int)stem_len, fname);
    if (f_open(&file, path, FA_READ) != FR_OK) return;
    FSIZE_t sz = f_size(&file);
    if (sz > 0 && sz <= MANIFEST_MAX && f_read(&file, buf, (UINT)sz, &got) == FR_OK && got == sz) {
        buf[got] = '\0';
        cJSON *root = cJSON_ParseWithLength(buf, got);
        if (cJSON_IsObject(root)) {
            const cJSON *jname = cJSON_GetObjectItemCaseSensitive(root, "name");
            const cJSON *jro = cJSON_GetObjectItemCaseSensitive(root, "readonly");
            const cJSON *jdisc = cJSON_GetObjectItemCaseSensitive(root, "disc");
            if (cJSON_IsString(jname) && valid_name(jname->valuestring)) {
                snprintf(name, name_sz, "%s", jname->valuestring);
            }
            if (cJSON_IsBool(jro) && cJSON_IsTrue(jro)) {
                *allow_write = false;
            }
            if (cJSON_IsString(jdisc)) {
                *disc = !strcmp(jdisc->valuestring, "cd") ? 1U : !strcmp(jdisc->valuestring, "dvd") ? 2U : 0U;
            }
        }
        cJSON_Delete(root);
    }
    f_close(&file);
}

/* Offer one image to the page: it keeps the TD_IMAGE_PAGE smallest ids offered, in order. */
static void image_page_offer(td_image_page_t *page, const td_image_entry_t *item)
{
    unsigned pos = 0;
    while (pos < page->count && strcmp(page->entries[pos].id, item->id) < 0) ++pos;
    if (pos < page->count && !strcmp(page->entries[pos].id, item->id)) return;
    if (page->count == TD_IMAGE_PAGE) {
        page->more = true;               /* this one or the current last falls to a later page */
        if (pos == TD_IMAGE_PAGE) return;
    } else {
        ++page->count;
    }
    for (unsigned end = page->count - 1U; end > pos; --end) {
        page->entries[end] = page->entries[end - 1U];
    }
    page->entries[pos] = *item;
}

static void image_invalid(td_image_page_t *page, const char *fmt, const char *fname, unsigned arg)
{
    ++page->invalid;
    if (!page->detail[0]) {
        detail_set(page->detail, sizeof(page->detail), fmt, fname, arg);
    }
}

esp_err_t td_store_list_images(const char *after, td_image_page_t *page)
{
    FATFS fs;
    td_sd_t *card = NULL;
    FF_DIR dir;
    FILINFO info;
    if (!page) return ESP_ERR_INVALID_ARG;
    memset(page, 0, sizeof(*page));
    if (!after) after = "";
    esp_err_t err = session_open(&fs, NULL, &card, page->detail, sizeof(page->detail));
    if (err != ESP_OK) return err;

    FRESULT fr = f_opendir(&dir, IMAGE_ROOT);
    if (fr == FR_OK) {
        for (;;) {
            fr = f_readdir(&dir, &info);
            if (fr != FR_OK) {
                err = ff_error(fr);
                detail_set(page->detail, sizeof(page->detail), "Images read: FatFs %u", (unsigned)fr);
                break;
            }
            if (!info.fname[0]) break;
            if ((info.fattrib & AM_DIR) || info.fname[0] == '.') continue;
            size_t len = strlen(info.fname), stem_len = 0;
            if (ends_ci(info.fname, len, ".json")) continue; /* Optional sidecar metadata */
            bool cdrom = false;
            if (!image_ext(info.fname, &cdrom, &stem_len)) {
                image_invalid(page, "Skipped unsupported file: %.48s", info.fname, 0);
                continue;
            }
            uint16_t bsz = cdrom ? 2048U : 512U;
            if (info.fsize == 0 || (info.fsize % bsz) != 0 || (info.fsize / 512U) > UINT32_MAX) {
                image_invalid(page, "%.40s: size must align to %u B", info.fname, bsz);
                continue;
            }
            if (len >= TD_IMAGE_ID_MAX) {
                image_invalid(page, "%.40s...: name longer than %u bytes", info.fname, TD_IMAGE_ID_MAX - 1U);
                continue;
            }
            ++page->total;
            if (strcmp(info.fname, after) <= 0) continue;
            td_image_entry_t item;
            memset(&item, 0, sizeof(item));
            memcpy(item.id, info.fname, len + 1U);
            item.size_bytes = info.fsize;
            item.block_size = bsz;
            item.cdrom = cdrom;
            item.allow_write = !cdrom;  /* the sidecar is read below, for the listed entries only */
            image_page_offer(page, &item);
        }
        FRESULT cfr = f_closedir(&dir);
        if (err == ESP_OK && cfr != FR_OK) err = ff_error(cfr);
    } else if (fr != FR_NO_PATH && fr != FR_NO_FILE) {
        err = ff_error(fr);
        detail_set(page->detail, sizeof(page->detail), "Images root: FatFs %u", (unsigned)fr);
    }

    /* Also expose valid legacy /tdongle/profiles/<id> packages as read-only 512B slots. */
    if (err == ESP_OK && f_opendir(&dir, PROFILE_ROOT) == FR_OK) {
        while (f_readdir(&dir, &info) == FR_OK && info.fname[0]) {
            if (!(info.fattrib & AM_DIR) || info.fname[0] == '.' || !valid_id(info.fname)) continue;
            td_store_entry_t legacy;
            char reason[96];
            if (read_manifest(info.fname, &legacy, reason, sizeof(reason)) == ESP_OK) {
                td_image_entry_t item;
                memset(&item, 0, sizeof(item));
                snprintf(item.id, sizeof(item.id), "profile:%s", legacy.id);
                ++page->total;
                if (strcmp(item.id, after) <= 0) continue;
                snprintf(item.name, sizeof(item.name), "%s", legacy.name);
                item.size_bytes = legacy.size;
                item.block_size = 512U;
                image_page_offer(page, &item);
            }
        }
        f_closedir(&dir);
    }

    for (unsigned i = 0; err == ESP_OK && i < page->count; i++) {
        td_image_entry_t *e = &page->entries[i];
        size_t stem_len = 0;
        bool cdrom = false;
        if (strncmp(e->id, "profile:", 8U) && image_ext(e->id, &cdrom, &stem_len)) {
            read_image_sidecar(e->id, stem_len, e->name, sizeof(e->name), &e->allow_write, &e->disc);
            if (!cdrom) { e->disc = 0; }
        }
    }

    err = session_close(card, err, page->detail, sizeof(page->detail));
    if (err != ESP_OK) {
        memset(page->entries, 0, sizeof(page->entries));
        page->count = 0;
        page->more = false;
    } else if (!page->detail[0]) {
        detail_set(page->detail, sizeof(page->detail), "%u images, %u invalid", page->total, page->invalid);
    }
    return err;
}

bool td_store_image_optical(const char *id)
{
    bool cdrom = false;
    size_t stem_len;
    return id && image_ext(id, &cdrom, &stem_len) && cdrom;
}

esp_err_t td_store_map_image(const char *id, td_extent_map_t *map, char *detail, size_t n)
{
    FATFS local_fs;
    FATFS *fs = NULL;
    td_sd_t *card = NULL;
    FIL file;
    bool opened = false, cdrom = false, allow_write = false;
    uint8_t disc = 0;
    uint16_t block_size = 512U;
    char path[96], name[64];
    static uint32_t cltbl[TD_EXTENT_CLTBL_WORDS]; /* Sole SD worker only */

    if (n && detail) detail[0] = '\0';
    if (!id || !map || (n && !detail)) return ESP_ERR_INVALID_ARG;
    memset(map, 0, sizeof(*map));

    esp_err_t err = session_open(&local_fs, &fs, &card, detail, n);
    if (err != ESP_OK) return err;

    if (!strncmp(id, "profile:", 8U)) {
        const char *pid = id + 8U;
        td_store_entry_t legacy;
        if (!valid_id(pid)) {
            err = ESP_ERR_INVALID_ARG;
            detail_set(detail, n, "Invalid profile id");
            goto done;
        }
        err = read_manifest(pid, &legacy, detail, n);
        if (err != ESP_OK) goto done;
        snprintf(path, sizeof(path), PROFILE_ROOT "/%s/config.img", pid);
        allow_write = false;
    } else {
        size_t stem_len = 0;
        if (strlen(id) >= TD_IMAGE_ID_MAX || !image_ext(id, &cdrom, &stem_len)) {
            err = ESP_ERR_INVALID_ARG;
            detail_set(detail, n, "Invalid image name");
            goto done;
        }
        block_size = cdrom ? 2048U : 512U;
        allow_write = !cdrom;
        read_image_sidecar(id, stem_len, name, sizeof(name), &allow_write, &disc);
        if (!cdrom) { disc = 0; }
        snprintf(path, sizeof(path), IMAGE_ROOT "/%s", id);
    }

    FRESULT fr = f_open(&file, path, FA_READ);
    if (fr != FR_OK) {
        err = ff_error(fr);
        detail_set(detail, n, "%.36s: open FatFs %u", id, (unsigned)fr);
        goto done;
    }
    opened = true;
    memset(cltbl, 0, sizeof(cltbl));
    cltbl[0] = TD_EXTENT_CLTBL_WORDS;
    file.cltbl = cltbl;
    fr = f_lseek(&file, CREATE_LINKMAP);
    if (fr != FR_OK) {
        err = ff_error(fr);
        detail_set(detail, n, "%.36s: linkmap FatFs %u", id, (unsigned)fr);
        goto done;
    }
    err = td_extents_from_clmt(map, cltbl, fs->database, fs->csize, fs->n_fatent,
                               td_sd_sector_count(card), f_size(&file), block_size, allow_write);
    if (err != ESP_OK) {
        detail_set(detail, n, "%.36s: invalid/fragmented extents (%s)", id, esp_err_to_name(err));
        goto done;
    }
    map->disc = disc;
    detail_set(detail, n, "%.36s: %u extent(s), %llu bytes", id,
               map->extent_count, (unsigned long long)map->size_bytes);
done:
    if (opened) {
        FRESULT cfr = f_close(&file);
        if (err == ESP_OK && cfr != FR_OK) err = ff_error(cfr);
    }
    return session_close(card, err, detail, n);
}

/* Whether an entry belongs to a listing: everything, or (suffix given) files whose name ends in suffix. */
static bool listed(const FILINFO *info, const char *suffix)
{
    if (!suffix) return true;
    size_t len = strlen(info->fname), k = strlen(suffix);
    return !(info->fattrib & AM_DIR) && len > k && !strcmp(info->fname + len - k, suffix);
}

static esp_err_t list_page(const char *rel_dir, const char *suffix, const char *after, td_store_item_t *items,
                           unsigned cap, td_store_dir_page_t *page, char *detail, size_t n)
{
    FATFS fs;
    td_sd_t *card = NULL;
    FF_DIR dir;
    FILINFO info;
    char path[REL_PATH_BUF];
    if (page) memset(page, 0, sizeof(*page));
    if (n && detail) detail[0] = '\0';
    if (!page || (!items && cap > 0) || (n && !detail) || !valid_rel_path(rel_dir)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!after) after = "";
    unsigned *count = &page->count;
    snprintf(path, sizeof(path), rel_dir[0] ? TDONGLE_ROOT "/%s" : TDONGLE_ROOT, rel_dir);
    esp_err_t err = session_open(&fs, NULL, &card, detail, n);
    if (err != ESP_OK) return err;
    FRESULT fr = f_opendir(&dir, path);
    if (fr == FR_NO_PATH || fr == FR_NO_FILE) {
        return session_close(card, ESP_OK, detail, n);
    }
    if (fr != FR_OK) {
        detail_set(detail, n, "Dir open: FatFs %u", (unsigned)fr);
        return session_close(card, ff_error(fr), detail, n);
    }
    for (;;) {
        fr = f_readdir(&dir, &info);
        if (fr != FR_OK) {
            err = ff_error(fr);
            break;
        }
        if (!info.fname[0]) break;
        if (info.fname[0] == '.') continue;   /* hidden (AppleDouble, dot files): neither listed nor counted */
        if (!listed(&info, suffix)) continue; /* another kind of entry: neither listed nor counted */
        if (!valid_segment(info.fname, strlen(info.fname), 48U)) {
            ++page->invalid;
            continue;
        }
        ++page->total;
        if (strcmp(info.fname, after) <= 0) continue;  /* on an earlier page */
        td_store_item_t item;
        memset(&item, 0, sizeof(item));
        snprintf(item.name, sizeof(item.name), "%s", info.fname);
        item.size = info.fsize;
        item.is_dir = (info.fattrib & AM_DIR) != 0;
        unsigned pos = 0;
        while (pos < *count && strcmp(items[pos].name, item.name) < 0) ++pos;
        if (*count < cap) {
            ++(*count);
        } else {
            page->more = true;  /* this item, or the one it pushes out, is on a later page */
            if (pos == cap) continue;
        }
        for (unsigned end = *count - 1U; end > pos; --end) {
            items[end] = items[end - 1U];
        }
        items[pos] = item;
    }
    FRESULT cfr = f_closedir(&dir);
    if (err == ESP_OK && cfr != FR_OK) err = ff_error(cfr);
    return session_close(card, err, detail, n);
}

esp_err_t td_store_list_dir(const char *rel_dir, const char *after, td_store_item_t *items, unsigned cap,
                            td_store_dir_page_t *page, char *detail, size_t n)
{
    return list_page(rel_dir, NULL, after, items, cap, page, detail, n);
}

esp_err_t td_store_list_files(const char *rel_dir, const char *suffix, const char *after, td_store_item_t *items,
                              unsigned cap, td_store_dir_page_t *page, char *detail, size_t n)
{
    if (!suffix || !suffix[0]) {
        if (page) memset(page, 0, sizeof(*page));
        return ESP_ERR_INVALID_ARG;
    }
    return list_page(rel_dir, suffix, after, items, cap, page, detail, n);
}

esp_err_t td_store_read_text(const char *rel_path, uint8_t **out, size_t *size,
                             size_t max_bytes, char *detail, size_t n)
{
    FATFS fs;
    td_sd_t *card = NULL;
    FIL file;
    bool opened = false;
    uint8_t *buf = NULL;
    size_t len = 0;
    char path[REL_PATH_BUF];
    if (out) *out = NULL;
    if (size) *size = 0;
    if (n && detail) detail[0] = '\0';
    if (!out || !size || max_bytes == 0 || (n && !detail) ||
        !rel_path || !rel_path[0] || !valid_rel_path(rel_path)) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(path, sizeof(path), TDONGLE_ROOT "/%s", rel_path);
    esp_err_t err = session_open(&fs, NULL, &card, detail, n);
    if (err != ESP_OK) return err;
    FRESULT fr = f_open(&file, path, FA_READ);
    if (fr != FR_OK) {
        err = ff_error(fr);
        detail_set(detail, n, "Open %.40s: FatFs %u", rel_path, (unsigned)fr);
        goto done;
    }
    opened = true;
    if (f_size(&file) > max_bytes) {
        err = ESP_ERR_INVALID_SIZE;
        detail_set(detail, n, "%.40s exceeds %u bytes", rel_path, (unsigned)max_bytes);
        goto done;
    }
    len = (size_t)f_size(&file);
    size_t at = 0;
    buf = malloc(len + 1U);
    if (!buf) {
        err = ESP_ERR_NO_MEM;
        goto done;
    }
    while (at < len) {
        UINT got = 0, want = (UINT)(len - at < READ_CHUNK ? len - at : READ_CHUNK);
        fr = f_read(&file, buf + at, want, &got);
        if (fr != FR_OK || got != want) {
            err = fr == FR_OK ? ESP_FAIL : ff_error(fr);
            goto done;
        }
        at += got;
    }
    buf[len] = '\0';
done:
    if (opened) {
        FRESULT cfr = f_close(&file);
        if (err == ESP_OK && cfr != FR_OK) err = ff_error(cfr);
    }
    err = session_close(card, err, detail, n);
    if (err == ESP_OK) {
        *out = buf;
        *size = len;
    } else {
        free(buf);
    }
    return err;
}

esp_err_t td_store_stat(const char *rel_path, bool *is_dir, uint64_t *size, char *detail, size_t n)
{
    FATFS fs;
    td_sd_t *card = NULL;
    FILINFO info;
    char path[REL_PATH_BUF];
    if (is_dir) *is_dir = false;
    if (size) *size = 0;
    if (n && detail) detail[0] = '\0';
    if (!is_dir || !size || (n && !detail) || !valid_rel_path(rel_path)) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(path, sizeof(path), rel_path[0] ? TDONGLE_ROOT "/%s" : TDONGLE_ROOT, rel_path);
    esp_err_t err = session_open(&fs, NULL, &card, detail, n);
    if (err != ESP_OK) return err;
    FRESULT fr = f_stat(path, &info);
    if (fr == FR_OK) {
        *is_dir = (info.fattrib & AM_DIR) != 0;
        *size = info.fsize;
    } else {
        err = ff_error(fr);
        if (err != ESP_ERR_NOT_FOUND) detail_set(detail, n, "Stat %.40s: FatFs %u", rel_path, (unsigned)fr);
    }
    return session_close(card, err, detail, n);
}

/* Bytes [offset, offset + len) of an open file; the range must lie inside it. */
static esp_err_t file_range(FIL *file, uint64_t offset, uint8_t *buf, uint32_t len, const char *rel_path,
                            char *detail, size_t n)
{
    uint64_t size = f_size(file);
    if (offset > size || len > size - offset) {
        detail_set(detail, n, "%.40s: %u bytes at %llu lie outside the file", rel_path, (unsigned)len,
                   (unsigned long long)offset);
        return ESP_ERR_INVALID_SIZE;
    }
    FRESULT fr = f_lseek(file, (FSIZE_t)offset);
    UINT got = 0;
    if (fr == FR_OK) fr = f_read(file, buf, (UINT)len, &got);
    if (fr != FR_OK) {
        detail_set(detail, n, "Read %.40s: FatFs %u", rel_path, (unsigned)fr);
        return ff_error(fr);
    }
    if (got != len) {
        detail_set(detail, n, "Read %.40s: %u of %u bytes", rel_path, (unsigned)got, (unsigned)len);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t td_store_read_at(const char *rel_path, uint64_t offset, uint8_t *buf, uint32_t len,
                           char *detail, size_t n)
{
    FATFS fs;
    td_sd_t *card = NULL;
    FIL file;
    char path[REL_PATH_BUF];
    if (n && detail) detail[0] = '\0';
    if (!buf || !len || (n && !detail) || !rel_path || !rel_path[0] || !valid_rel_path(rel_path)) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(path, sizeof(path), TDONGLE_ROOT "/%s", rel_path);
    if (s_borrowed_card) {
        if (!s_read_open || !s_borrow_mounted || strcmp(s_read_rel, rel_path) != 0) {
            esp_err_t err = session_open(&fs, NULL, &card, detail, n);
            if (err != ESP_OK) return err;
            FRESULT fr = f_open(&s_read_file, path, FA_READ);
            if (fr != FR_OK) {
                detail_set(detail, n, "Open %.40s: FatFs %u", rel_path, (unsigned)fr);
                return session_close(card, ff_error(fr), detail, n);
            }
            s_read_open = true;
            snprintf(s_read_rel, sizeof(s_read_rel), "%s", rel_path);
        }
        esp_err_t err = file_range(&s_read_file, offset, buf, len, rel_path, detail, n);
        if (err != ESP_OK) {
            /* The file's position is unknown now: close it (and drop the mount
             * on card/FS I/O errors so the next call remounts cleanly). */
            read_close();
            if (err == ESP_FAIL || err == ESP_ERR_TIMEOUT) {
                borrow_unmount();
            }
        }
        return err;
    }
    esp_err_t err = session_open(&fs, NULL, &card, detail, n);
    if (err != ESP_OK) return err;
    FRESULT fr = f_open(&file, path, FA_READ);
    if (fr != FR_OK) {
        err = ff_error(fr);
        detail_set(detail, n, "Open %.40s: FatFs %u", rel_path, (unsigned)fr);
    } else {
        err = file_range(&file, offset, buf, len, rel_path, detail, n);
        FRESULT cfr = f_close(&file);
        if (err == ESP_OK && cfr != FR_OK) err = ff_error(cfr);
    }
    return session_close(card, err, detail, n);
}

#ifdef TD_PROFILE_SEED
#include "seed_blobs.h"

/* What a target holds, found before anything is written (seed_existing). */
typedef enum { SEED_MISSING, SEED_IDENTICAL, SEED_KEPT, SEED_PREVIOUS, SEED_REMNANT } seed_state_t;

/* Every file with previous versions can be named in the report. */
_Static_assert(SEED_PREVIOUS_BLOBS <= TD_STORE_SEED_UPDATED_MAX, "more files with previous versions than the "
               "seed report holds: raise TD_STORE_SEED_UPDATED_MAX");

static esp_err_t seed_mkdir_parents(const char *path, char *detail, size_t n)
{
    if (strncmp(path, "0:/tdongle/", 11U) != 0) {
        detail_set(detail, n, "refused path outside /tdongle: %s", path);
        return ESP_ERR_INVALID_ARG;
    }
    char dir[REL_PATH_BUF];
    for (const char *p = path + 3U; (p = strchr(p, '/')) != NULL; ++p) {
        size_t len = (size_t)(p - path);
        if (len >= sizeof(dir)) return ESP_ERR_INVALID_ARG;
        memcpy(dir, path, len);
        dir[len] = '\0';
        /* Only a missing directory is created: any write-mode FatFs call writes the volume's dirty marks first
         * (ff.c vol_mark), and a run that has nothing to do must write nothing at all. */
        FILINFO info;
        FRESULT fr = f_stat(dir, &info);
        if (fr == FR_NO_FILE) fr = f_mkdir(dir);
        if (fr != FR_OK && fr != FR_EXIST) {
            detail_set(detail, n, "mkdir refused: %s (%u)", dir, (unsigned)fr);
            return ff_error(fr);
        }
    }
    return ESP_OK;
}

/* Every directory on the way to path (0:/tdongle included) must be a directory or missing, and path itself must
 * not be a directory: a file where a directory belongs, or the reverse, is a conflict found before any write,
 * never halfway through. Checking stops at the first missing directory (all below it are missing too). */
static esp_err_t seed_kinds(const char *path)
{
    char dir[REL_PATH_BUF];
    FILINFO info;
    FRESULT fr;
    if (strlen(path) >= sizeof(dir)) { return ESP_ERR_INVALID_ARG; }
    for (const char *p = path + 3U; (p = strchr(p, '/')) != NULL; ++p) {
        size_t len = (size_t)(p - path);
        memcpy(dir, path, len);
        dir[len] = '\0';  /* "0:/tdongle" first: the search starts past "0:/" */
        fr = f_stat(dir, &info);
        if (fr == FR_NO_FILE || fr == FR_NO_PATH) { return ESP_OK; }
        if (fr != FR_OK) { return ff_error(fr); }
        if (!(info.fattrib & AM_DIR)) { return ESP_ERR_INVALID_STATE; }
    }
    fr = f_stat(path, &info);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) { return ESP_OK; }
    if (fr != FR_OK) { return ff_error(fr); }
    return (info.fattrib & AM_DIR) ? ESP_ERR_INVALID_STATE : ESP_OK;
}

/* The zero tail of a blob (bytes past `stored`). Not const, so it lives in internal RAM (.bss) rather than
 * flash: the card write then goes straight from it by DMA. */
static uint8_t s_seed_zeros[4096] __attribute__((aligned(4)));

/* Whether buf holds bytes [at, at + len) of content c (bytes past c->stored are zero). */
static bool seed_chunk_equal(const td_seed_content_t *c, size_t at, const uint8_t *buf, size_t len)
{
    size_t head = at < c->stored ? (c->stored - at < len ? c->stored - at : len) : 0;
    if (head && memcmp(buf, c->data + at, head) != 0) { return false; }
    for (size_t i = head; i < len; i++) {
        if (buf[i]) { return false; }
    }
    return true;
}

/* Compare the open file with count contents in one pass: match[i] says whether it equals cand[i] byte for byte
 * (same size, same bytes). Reading stops as soon as no content matches any more. */
static esp_err_t seed_compare(FIL *file, const td_seed_content_t *cand, unsigned count, bool *match)
{
    FSIZE_t size = f_size(file);
    bool any = false;
    for (unsigned i = 0; i < count; i++) {
        match[i] = cand[i].size == size;
        any = any || match[i];
    }
    uint8_t buf[512] __attribute__((aligned(4)));
    for (FSIZE_t at = 0; any && at < size; at += sizeof(buf)) {
        UINT got, chunk = (UINT)(size - at < sizeof(buf) ? size - at : sizeof(buf));
        FRESULT fr = f_read(file, buf, chunk, &got);
        if (fr != FR_OK) { return ff_error(fr); }
        if (got != chunk) { return ESP_ERR_INVALID_SIZE; }
        any = false;
        for (unsigned i = 0; i < count; i++) {
            match[i] = match[i] && seed_chunk_equal(&cand[i], (size_t)at, buf, chunk);
            any = any || match[i];
        }
    }
    return ESP_OK;
}

/* Classify one existing target; td_store_seed classifies every target before it writes anything. Bytes are
 * compared, never hashes:
 *   identical  the current content;
 *   kept       a kept blob (the scratch disk the device tests write into) present with its size, whatever its bytes
 *              now are: left exactly as it is;
 *   previous   one of the blob's previous versions (tools/seed_previous): unmodified since an earlier seed wrote
 *              it, so it is replaced with the current content, as dpkg replaces an unmodified conffile (Debian
 *              Policy Manual 10.7; deb-conffiles(5));
 *   remnant    the blob's size and only zero bytes: what a failed write leaves when the SD DMA is fed a
 *              flash pointer (no content is ever all zero, tools/make_seed.py): replaced;
 *   anything else is a conflict, ESP_ERR_INVALID_STATE: a file the user may have changed is never touched. */
static esp_err_t seed_existing(const td_seed_blob_t *blob, seed_state_t *state)
{
    FIL file;
    FRESULT fr = f_open(&file, blob->path, FA_READ);
    *state = SEED_MISSING;
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) { return ESP_OK; }
    if (fr != FR_OK) { return ff_error(fr); }
    esp_err_t err = ESP_OK;
    if (blob->keep && f_size(&file) == blob->current.size) {
        *state = SEED_KEPT;
    } else {
        /* [0] the current content, [1] a zero remnant (no stored bytes), [2 + k] previous version k */
        td_seed_content_t cand[2 + SEED_PREVIOUS_MAX];
        bool match[2 + SEED_PREVIOUS_MAX];
        cand[0] = blob->current;
        cand[1] = (td_seed_content_t){.data = NULL, .size = blob->current.size, .stored = 0};
        for (unsigned k = 0; k < blob->previous_count; k++) { cand[2 + k] = blob->previous[k]; }
        err = seed_compare(&file, cand, 2U + blob->previous_count, match);
        if (err == ESP_OK) {
            err = ESP_ERR_INVALID_STATE;
            for (unsigned k = 0; k < blob->previous_count; k++) {
                if (match[2 + k]) { *state = SEED_PREVIOUS; err = ESP_OK; }
            }
            if (match[1]) { *state = SEED_REMNANT; err = ESP_OK; }
            if (match[0]) { *state = SEED_IDENTICAL; err = ESP_OK; }
        }
    }
    fr = f_close(&file);
    return err == ESP_OK ? ff_error(fr) : err;
}

/* The readback after a write: the file must hold the current content byte for byte (kept blobs too). */
static esp_err_t seed_verify(const td_seed_blob_t *blob)
{
    FIL file;
    bool same = false;
    FRESULT fr = f_open(&file, blob->path, FA_READ);
    if (fr != FR_OK) { return ff_error(fr); }
    esp_err_t err = seed_compare(&file, &blob->current, 1, &same);
    fr = f_close(&file);
    if (err == ESP_OK) { err = ff_error(fr); }
    return err == ESP_OK && !same ? ESP_ERR_INVALID_STATE : err;
}

#define SEED_BLOB_COUNT (sizeof(td_seed_blobs) / sizeof(td_seed_blobs[0]))

/* The end of a seed run: settle (ff.c f_hold(path, 0): every change flushed, then the dirty marks this run wrote
 * cleared, never one found set at mount), close the write window, close the session. */
static esp_err_t seed_close(td_sd_t *card, esp_err_t err, char *detail, size_t n)
{
    FRESULT fr = f_hold("0:", 0);
    s_write_window = false;
    if (err == ESP_OK && fr != FR_OK) {
        err = ff_error(fr);
        detail_set(detail, n, "settle FatFs %u", (unsigned)fr);
    }
    return session_close(card, err, detail, n);
}

/* All or nothing: every target is classified (seed_kinds, seed_existing) before the first write, and one conflict
 * refuses the whole run with nothing written. Then each missing file is created and each previous version or zero
 * remnant replaced (unlinked, created again), every one through the same write and byte readback. */
esp_err_t td_store_seed(td_store_seed_report_t *report, char *detail, size_t n)
{
    FATFS fs;
    td_sd_t *card = NULL;
    memset(report, 0, sizeof(*report));
    report->files = (unsigned)SEED_BLOB_COUNT;
    esp_err_t err = session_open(&fs, NULL, &card, detail, n);
    if (err != ESP_OK) { return err; }
    s_write_window = true;  /* the one other place FatFs may write: this run, closed again by seed_close */
    seed_state_t state[SEED_BLOB_COUNT];
    for (unsigned i = 0; i < SEED_BLOB_COUNT; i++) {
        if (strncmp(td_seed_blobs[i].path, "0:/tdongle/", 11U) != 0) {
            detail_set(detail, n, "refused path outside /tdongle: %s", td_seed_blobs[i].path);
            return seed_close(card, ESP_ERR_INVALID_ARG, detail, n);
        }
        err = seed_kinds(td_seed_blobs[i].path);
        if (err == ESP_OK) {
            err = seed_existing(&td_seed_blobs[i], &state[i]);
        }
        if (err != ESP_OK) {
            detail_set(detail, n, "conflict/refused: %s", td_seed_blobs[i].path);
            return seed_close(card, err, detail, n);
        }
    }
    for (unsigned i = 0; i < SEED_BLOB_COUNT; i++) {
        err = seed_mkdir_parents(td_seed_blobs[i].path, detail, n);
        if (err != ESP_OK) {
            return seed_close(card, err, detail, n);
        }
    }
    for (unsigned i = 0; i < SEED_BLOB_COUNT; i++) {
        const td_seed_blob_t *b = &td_seed_blobs[i];
        if (state[i] == SEED_IDENTICAL) { report->identical++; continue; }
        if (state[i] == SEED_KEPT) { report->kept++; continue; }
        FRESULT fr;
        if (state[i] == SEED_PREVIOUS || state[i] == SEED_REMNANT) {
            fr = f_unlink(b->path);
            if (fr != FR_OK) {
                err = ff_error(fr);
                detail_set(detail, n, "remove %s %s FatFs=%u",
                           state[i] == SEED_PREVIOUS ? "previous version" : "zero remnant", b->path, (unsigned)fr);
                break;
            }
        }
        FIL file;
        fr = f_open(&file, b->path, FA_WRITE | FA_CREATE_NEW);
        if (fr != FR_OK) {
            err = ff_error(fr);
            detail_set(detail, n, "create %s FatFs=%u", b->path, (unsigned)fr);
            break;
        }
        size_t done = 0;
        UINT written = 0;
        fr = f_write(&file, b->current.data, (UINT)b->current.stored, &written);
        done = written;
        bool short_write = written != b->current.stored;  /* e.g. card full: stop, never leave a gap of zeros */
        while (fr == FR_OK && !short_write && done < b->current.size) {  /* the zero tail, in bounded chunks */
            size_t left = b->current.size - done, chunk = left < sizeof(s_seed_zeros) ? left : sizeof(s_seed_zeros);
            fr = f_write(&file, s_seed_zeros, (UINT)chunk, &written);
            done += written;
            short_write = written != chunk;
        }
        err = fr == FR_OK && done == b->current.size ? ESP_OK : ESP_FAIL;
        if (err != ESP_OK) {
            detail_set(detail, n, "write %s FatFs=%u bytes=%u/%u", b->path, (unsigned)fr, (unsigned)done,
                       (unsigned)b->current.size);
        }
        FRESULT closed = f_close(&file);
        if (err == ESP_OK && closed != FR_OK) {
            err = ff_error(closed);
            detail_set(detail, n, "close %s FatFs=%u", b->path, (unsigned)closed);
        }
        if (err != ESP_OK) { break; }
        if (seed_verify(b) != ESP_OK) {
            err = ESP_FAIL;
            detail_set(detail, n, "readback %s failed; file left as written", b->path);
            break;
        }
        if (state[i] == SEED_PREVIOUS) {
            report->updated_path[report->updated++] = b->path;  /* bounded: the _Static_assert above */
        } else if (state[i] == SEED_REMNANT) {
            report->remnants++;
        } else {
            report->created++;
        }
    }
    if (err == ESP_OK) {
        detail_set(detail, n, "%u files: created=%u identical=%u kept=%u updated=%u zero remnants replaced=%u",
                   report->files, report->created, report->identical, report->kept, report->updated,
                   report->remnants);
    }
    return seed_close(card, err, detail, n);
}
#endif
