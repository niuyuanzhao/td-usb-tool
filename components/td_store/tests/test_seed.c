/* Offline provisioning regression; disposable regular-file backend only. */
#include <assert.h>
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "td_sd.h"
#include "td_store.h"
struct td_sd { FILE *file; uint64_t sectors; };
static struct td_sd hostdisk;
static const char *fixture;
static unsigned writes;
const char *esp_err_to_name(esp_err_t e) { (void)e; return "host error"; }
esp_err_t td_sd_open(td_sd_t **out, char *detail, size_t n)
{
    assert(!hostdisk.file);
    hostdisk.file = fopen(fixture, "r+b");
    assert(hostdisk.file && fseek(hostdisk.file, 0, SEEK_END) == 0);
    hostdisk.sectors = (uint64_t)ftell(hostdisk.file) / 512;
    if (n) detail[0] = 0;
    *out = &hostdisk;
    return ESP_OK;
}
uint64_t td_sd_sector_count(const td_sd_t *sd) { assert(sd == &hostdisk); return sd->sectors; }
esp_err_t td_sd_cardread(td_sd_t *sd, uint64_t lba, void *buf, size_t n)
{
    assert(sd == &hostdisk && lba < sd->sectors && n <= sd->sectors - lba);
    assert(fseek(sd->file, (long)(lba * 512), SEEK_SET) == 0);
    return fread(buf, 512, n, sd->file) == n ? ESP_OK : ESP_FAIL;
}
esp_err_t td_sd_seedwrite(td_sd_t *sd, uint64_t lba, const void *buf, size_t n)
{
    assert(sd == &hostdisk && lba < sd->sectors && n <= sd->sectors - lba);
    ++writes;
    assert(fseek(sd->file, (long)(lba * 512), SEEK_SET) == 0);
    return fwrite(buf, 512, n, sd->file) == n && fflush(sd->file) == 0 ? ESP_OK : ESP_FAIL;
}
esp_err_t td_sd_close(td_sd_t *sd)
{
    assert(sd == &hostdisk && fclose(sd->file) == 0);
    sd->file = NULL;
    return ESP_OK;
}
#include "../td_store.c"
/* A zero-filled file, as the failed on-device attempt left demo-a/config.img. */
static void plant_zeros(const char *path, size_t size)
{
    static const uint8_t zeros[4096];
    const char *dirs[] = {"0:/tdongle", "0:/tdongle/profiles", "0:/tdongle/profiles/demo-a",
                          "0:/tdongle/profiles/demo-b"};
    td_sd_t *sd;
    FATFS fs;
    FIL file;
    UINT wrote;
    assert(td_sd_open(&sd, NULL, 0) == ESP_OK);
    s_card = sd;
    s_write_window = true;  /* the test plants files through FatFs directly: open td_store's window */
    assert(f_mount(&fs, "0:", 1) == FR_OK);
    for (unsigned i = 0; i < 4; i++) {
        FRESULT fr = f_mkdir(dirs[i]);
        assert(fr == FR_OK || fr == FR_EXIST);
    }
    assert(f_open(&file, path, FA_WRITE | FA_CREATE_NEW) == FR_OK);
    for (size_t at = 0; at < size; at += wrote) {
        UINT want = (UINT)(size - at < sizeof(zeros) ? size - at : sizeof(zeros));
        assert(f_write(&file, zeros, want, &wrote) == FR_OK && wrote == want);
    }
    assert(f_close(&file) == FR_OK && f_hold("0:", 0) == FR_OK && f_mount(NULL, "0:", 0) == FR_OK);
    s_card = NULL;
    s_write_window = false;
    assert(td_sd_close(sd) == ESP_OK);
}
static void remove_file(const char *path)
{
    td_sd_t *sd;
    FATFS fs;
    assert(td_sd_open(&sd, NULL, 0) == ESP_OK);
    s_card = sd;
    s_write_window = true;  /* the test plants files through FatFs directly: open td_store's window */
    assert(f_mount(&fs, "0:", 1) == FR_OK && f_unlink(path) == FR_OK && f_hold("0:", 0) == FR_OK &&
           f_mount(NULL, "0:", 0) == FR_OK);
    s_card = NULL;
    s_write_window = false;
    assert(td_sd_close(sd) == ESP_OK);
}
/* A file of the given bytes at path; its directories must exist. */
static void plant_bytes(const char *path, const void *data, size_t size)
{
    td_sd_t *sd;
    FATFS fs;
    FIL file;
    UINT wrote;
    assert(td_sd_open(&sd, NULL, 0) == ESP_OK);
    s_card = sd;
    s_write_window = true;  /* the test plants files through FatFs directly: open td_store's window */
    assert(f_mount(&fs, "0:", 1) == FR_OK && f_open(&file, path, FA_WRITE | FA_CREATE_NEW) == FR_OK);
    assert(f_write(&file, data, (UINT)size, &wrote) == FR_OK && wrote == size);
    assert(f_close(&file) == FR_OK && f_hold("0:", 0) == FR_OK && f_mount(NULL, "0:", 0) == FR_OK);
    s_card = NULL;
    s_write_window = false;
    assert(td_sd_close(sd) == ESP_OK);
}
static void plant_file(const char *path, const char *text) { plant_bytes(path, text, strlen(text)); }
/* The whole of a seed content (its zero tail included), malloc'd. */
static uint8_t *content_bytes(const td_seed_content_t *c)
{
    uint8_t *out = calloc(1, c->size);
    assert(out);
    memcpy(out, c->data, c->stored);
    return out;
}
/* The file at path replaced by content c, with the byte at flip (when below c->size) changed. */
static void plant_content(const char *path, const td_seed_content_t *c, size_t flip)
{
    uint8_t *data = content_bytes(c);
    if (flip < c->size) { data[flip] ^= 0x20; }
    remove_file(path);
    plant_bytes(path, data, c->size);
    free(data);
}
/* Whether the file at path holds content c byte for byte, read independently of the store's seed code. */
static bool file_equals(const char *path, const td_seed_content_t *c)
{
    td_sd_t *sd;
    FATFS fs;
    FIL file;
    UINT got;
    uint8_t *want = content_bytes(c), *have = malloc(c->size + 1);
    assert(have && td_sd_open(&sd, NULL, 0) == ESP_OK);
    s_card = sd;
    s_write_window = true;  /* the test plants files through FatFs directly: open td_store's window */
    assert(f_mount(&fs, "0:", 1) == FR_OK && f_open(&file, path, FA_READ) == FR_OK);
    bool same = f_size(&file) == c->size && f_read(&file, have, (UINT)c->size + 1, &got) == FR_OK &&
                got == c->size && !memcmp(want, have, c->size);
    assert(f_close(&file) == FR_OK && f_hold("0:", 0) == FR_OK && f_mount(NULL, "0:", 0) == FR_OK);
    s_card = NULL;
    s_write_window = false;
    assert(td_sd_close(sd) == ESP_OK);
    free(want);
    free(have);
    return same;
}
/* Whether the image's dirty marks are clear and the write window is closed again: FAT32 FAT[1] ClnShutBitMask set
 * (Microsoft FAT32 File System Specification), exFAT VolumeFlags VolumeDirty clear (exFAT specification 3.1.13).
 * Read from the image file itself, not through FatFs. */
static bool volume_clean(void)
{
    uint8_t vbr[512], fat[512];
    FILE *f = fopen(fixture, "rb");
    assert(f && fread(vbr, 1, 512, f) == 512);
    bool clean;
    if (!memcmp(vbr + 3, "EXFAT   ", 8)) {
        clean = !(vbr[106] & 2);
    } else {
        unsigned rsvd = vbr[14] | vbr[15] << 8;
        assert(fseek(f, (long)rsvd * 512, SEEK_SET) == 0 && fread(fat, 1, 512, f) == 512);
        clean = (fat[7] & 0x08) != 0;
    }
    assert(fclose(f) == 0);
    return clean && !s_write_window;
}
/* A successful run's report: every file counted exactly once. */
static void check_report(const td_store_seed_report_t *r)
{
    assert(r->files == SEED_BLOB_COUNT &&
           r->created + r->identical + r->kept + r->updated + r->remnants == r->files);
    assert(volume_clean());  /* every run settles: its dirty marks are cleared again, the window closed */
}
/* Overwrite bytes of an existing file in place, as a write test inside a disk image does; size unchanged. */
static void poke_file(const char *path, FSIZE_t at, const char *text)
{
    td_sd_t *sd;
    FATFS fs;
    FIL file;
    UINT wrote;
    assert(td_sd_open(&sd, NULL, 0) == ESP_OK);
    s_card = sd;
    s_write_window = true;  /* the test plants files through FatFs directly: open td_store's window */
    assert(f_mount(&fs, "0:", 1) == FR_OK && f_open(&file, path, FA_WRITE | FA_OPEN_EXISTING) == FR_OK);
    assert(f_lseek(&file, at) == FR_OK && f_write(&file, text, (UINT)strlen(text), &wrote) == FR_OK &&
           wrote == strlen(text));
    assert(f_close(&file) == FR_OK && f_hold("0:", 0) == FR_OK && f_mount(NULL, "0:", 0) == FR_OK);
    s_card = NULL;
    s_write_window = false;
    assert(td_sd_close(sd) == ESP_OK);
}
/* Whether the file holds text at offset at. */
static bool file_has(const char *path, FSIZE_t at, const char *text)
{
    td_sd_t *sd;
    FATFS fs;
    FIL file;
    UINT got;
    char buf[64] = {0};
    assert(strlen(text) < sizeof(buf));
    assert(td_sd_open(&sd, NULL, 0) == ESP_OK);
    s_card = sd;
    s_write_window = true;  /* the test plants files through FatFs directly: open td_store's window */
    assert(f_mount(&fs, "0:", 1) == FR_OK && f_open(&file, path, FA_READ) == FR_OK);
    assert(f_lseek(&file, at) == FR_OK && f_read(&file, buf, (UINT)strlen(text), &got) == FR_OK);
    assert(f_close(&file) == FR_OK && f_hold("0:", 0) == FR_OK && f_mount(NULL, "0:", 0) == FR_OK);
    s_card = NULL;
    s_write_window = false;
    assert(td_sd_close(sd) == ESP_OK);
    return got == strlen(text) && !memcmp(buf, text, got);
}
/* Every file of the answer-set samples (src = examples/answers, walked independently of the generated blobs) must
 * be on the card under answers/ byte for byte, read back through the store's own reader. Returns the file count. */
static unsigned check_answer_tree(const char *src, const char *rel)
{
    unsigned files = 0;
    DIR *d = opendir(src);
    assert(d);
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        if (e->d_name[0] == '.') continue;  /* hidden: make_seed.py skips them as the card listing does */
        char s[512], r[256];
        struct stat st;
        assert(snprintf(s, sizeof(s), "%s/%s", src, e->d_name) < (int)sizeof(s));
        assert(snprintf(r, sizeof(r), "%s/%s", rel, e->d_name) < (int)sizeof(r) && strlen(r) <= TD_STORE_REL_MAX);
        assert(stat(s, &st) == 0);
        bool is_dir;
        uint64_t size;
        char detail[96];
        assert(td_store_stat(r, &is_dir, &size, detail, sizeof(detail)) == ESP_OK);
        assert(is_dir == S_ISDIR(st.st_mode));
        if (is_dir) {
            files += check_answer_tree(s, r);
            continue;
        }
        assert(size == (uint64_t)st.st_size && size > 0 && size <= 65536);
        uint8_t *want = malloc((size_t)size), *got = malloc((size_t)size);
        FILE *f = fopen(s, "rb");
        assert(want && got && f && fread(want, 1, (size_t)size, f) == size && fclose(f) == 0);
        assert(td_store_read_at(r, 0, got, (uint32_t)size, detail, sizeof(detail)) == ESP_OK);
        if (memcmp(want, got, (size_t)size)) { printf("answer file differs: %s\n", r); }
        assert(!memcmp(want, got, (size_t)size));
        free(want);
        free(got);
        files++;
    }
    closedir(d);
    return files;
}
/* Visible set directories directly under src. */
static unsigned count_sets(const char *src)
{
    unsigned sets = 0;
    DIR *d = opendir(src);
    assert(d);
    for (struct dirent *e; (e = readdir(d)) != NULL;) {
        char s[512];
        struct stat st;
        if (e->d_name[0] == '.') continue;
        assert(snprintf(s, sizeof(s), "%s/%s", src, e->d_name) < (int)sizeof(s) && stat(s, &st) == 0);
        sets += S_ISDIR(st.st_mode);
    }
    closedir(d);
    return sets;
}
/* Every answer source tree (the samples, the test sets) seeded side by side under answers/. */
static void check_answers(char **srcs, int nsrc)
{
    unsigned blobs = 0, files = 0, sets = 0;
    for (unsigned i = 0; i < SEED_BLOB_COUNT; i++) {
        blobs += !strncmp(td_seed_blobs[i].path, "0:/tdongle/answers/", 19);
    }
    for (int i = 0; i < nsrc; i++) {
        files += check_answer_tree(srcs[i], "answers");
        sets += count_sets(srcs[i]);
    }
    assert(blobs && files == blobs && sets <= 16);
    td_store_item_t items[16];
    td_store_dir_page_t page;
    char detail[96];
    assert(td_store_list_dir("answers", NULL, items, 16, &page, detail, sizeof(detail)) == ESP_OK);
    assert(page.count == sets && page.total == sets && !page.invalid && !page.more);
    for (unsigned i = 0; i < page.count; i++) { assert(items[i].is_dir); }
}
/* Known previous versions (tools/seed_previous), on a card the seed has completed. Each version alone is replaced with
 * the current content, counted and named as updated; all of them in one run too. A previous version with one byte
 * changed is the user's file: refused. All or nothing: a previous version is not replaced while a file after it
 * in the table conflicts, and that run writes nothing. */
static void check_previous(char **srcs, int nsrc)
{
    td_store_seed_report_t r;
    char detail[96];  /* the device job's buffer (main/profiles.c run_job) */
    unsigned before, versions = 0, first = SEED_BLOB_COUNT, after = SEED_BLOB_COUNT;
    assert(SEED_PREVIOUS_BLOBS > 0);  /* the table has entries to test with (tools/seed_previous) */
    for (unsigned i = 0; i < SEED_BLOB_COUNT; i++) {
        const td_seed_blob_t *b = &td_seed_blobs[i];
        for (unsigned k = 0; k < b->previous_count; k++) {
            plant_content(b->path, &b->previous[k], SIZE_MAX);
            before = writes;
            assert(td_store_seed(&r, detail, sizeof(detail)) == ESP_OK && writes > before);
            check_report(&r);
            assert(r.updated == 1 && !strcmp(r.updated_path[0], b->path) && !r.created && !r.remnants);
            assert(strstr(detail, " updated=1 "));
            assert(file_equals(b->path, &b->current));
            versions++;
        }
        if (b->previous_count && first == SEED_BLOB_COUNT) { first = i; }
    }
    assert(versions >= SEED_PREVIOUS_BLOBS);
    unsigned listed = 0;
    for (unsigned i = 0; i < SEED_BLOB_COUNT; i++) {
        const td_seed_blob_t *b = &td_seed_blobs[i];
        if (b->previous_count) { plant_content(b->path, &b->previous[0], SIZE_MAX); }
    }
    before = writes;
    assert(td_store_seed(&r, detail, sizeof(detail)) == ESP_OK && writes > before);
    printf("seed previous versions: %s\n", detail);
    check_report(&r);
    assert(r.updated == SEED_PREVIOUS_BLOBS && !r.created && !r.remnants);
    for (unsigned i = 0; i < SEED_BLOB_COUNT; i++) {
        if (!td_seed_blobs[i].previous_count) { continue; }
        assert(!strcmp(r.updated_path[listed++], td_seed_blobs[i].path));
        assert(file_equals(td_seed_blobs[i].path, &td_seed_blobs[i].current));
    }
    check_answers(srcs, nsrc);
    /* One byte off a previous version: refused, nothing written, the file as it was. */
    const td_seed_blob_t *p = &td_seed_blobs[first];
    size_t flip = p->previous[0].size / 2;
    plant_content(p->path, &p->previous[0], flip);
    before = writes;
    assert(td_store_seed(&r, detail, sizeof(detail)) != ESP_OK && writes == before && !r.updated);
    assert(strstr(detail, "conflict/refused: ") && !strcmp(strstr(detail, "0:/"), p->path));
    /* An exact previous version, and a conflict later in the table: refused before the first write. */
    for (unsigned i = first + 1; i < SEED_BLOB_COUNT && after == SEED_BLOB_COUNT; i++) {
        if (!td_seed_blobs[i].keep) { after = i; }
    }
    assert(after < SEED_BLOB_COUNT);
    const td_seed_blob_t *q = &td_seed_blobs[after];
    plant_content(p->path, &p->previous[0], SIZE_MAX);
    plant_content(q->path, &q->current, q->current.size / 2);
    before = writes;
    assert(td_store_seed(&r, detail, sizeof(detail)) != ESP_OK && writes == before && !r.updated && !r.created);
    assert(!strcmp(strstr(detail, "0:/"), q->path));
    assert(file_equals(p->path, &p->previous[0]));
    /* The user's file removed: the previous version is updated and the missing file created. */
    remove_file(q->path);
    before = writes;
    assert(td_store_seed(&r, detail, sizeof(detail)) == ESP_OK && writes > before);
    check_report(&r);
    assert(r.updated == 1 && r.created == 1 && !strcmp(r.updated_path[0], p->path));
    assert(file_equals(p->path, &p->current) && file_equals(q->path, &q->current));
    before = writes;
    assert(td_store_seed(&r, detail, sizeof(detail)) == ESP_OK && writes == before);
    check_report(&r);
    assert(!r.created && !r.updated && !r.remnants && r.identical + r.kept == r.files);
}
int main(int argc, char **argv)
{
    assert(argc >= 4);  /* image, fat32|exfat, then every answer source tree the seed takes */
    fixture = argv[1];
    FILE *f = fopen(fixture, "w+b");
    assert(f && ftruncate(fileno(f), 64 * 1024 * 1024) == 0 && fclose(f) == 0);
    td_sd_t *sd;
    assert(td_sd_open(&sd, NULL, 0) == ESP_OK);
    s_card = sd;
    s_write_window = true;  /* the test plants files through FatFs directly: open td_store's window */
    MKFS_PARM opts = {.fmt = (!strcmp(argv[2], "exfat") ? FM_EXFAT : FM_FAT32) | FM_SFD,
                     .n_fat = 1, .align = 1, .n_root = 128};
    uint8_t work[4096];
    assert(f_mkfs("0:", &opts, work, sizeof(work)) == FR_OK);
    s_card = NULL;
    s_write_window = false;
    assert(td_sd_close(sd) == ESP_OK);
    /* Zero bytes of the wrong length are not a remnant of ours: refused before any write. */
    plant_zeros("0:/tdongle/profiles/demo-a/config.img", 65536);
    plant_zeros("0:/tdongle/profiles/demo-b/profile.json", 4096);
    unsigned before = writes;
    char detail[96];  /* the device job's buffer (main/profiles.c run_job) */
    td_store_seed_report_t report;
    assert(td_store_seed(&report, detail, sizeof(detail)) != ESP_OK && writes == before);
    assert(strstr(detail, "conflict/refused: 0:/tdongle/profiles/demo-b/profile.json"));
    remove_file("0:/tdongle/profiles/demo-b/profile.json");
    before = writes;
    esp_err_t err = td_store_seed(&report, detail, sizeof(detail));
    printf("seed %s: %d %s\n", argv[2], err, detail);
    assert(err == ESP_OK && writes > before && strstr(detail, "zero remnants replaced=1"));
    check_report(&report);
    assert(report.remnants == 1 && report.created == report.files - 1 && !report.updated && !report.kept);
    before = writes;
    assert(td_store_seed(&report, detail, sizeof(detail)) == ESP_OK && writes == before);
    check_report(&report);
    assert(report.identical == report.files - 1 && report.kept == 1);  /* the scratch disk: KEEP_IF_PRESENT */
    /* The answer-set samples: every file under /tdongle/answers/<set>/, byte-exact; a second run wrote nothing
     * (just above). Someone else's file in their place aborts the whole run before its first write. */
    check_answers(argv + 3, argc - 3);
    remove_file("0:/tdongle/answers/debian-preseed/README.txt");
    plant_file("0:/tdongle/answers/debian-preseed/README.txt", "someone else's notes\r\n");
    before = writes;
    assert(td_store_seed(&report, detail, sizeof(detail)) != ESP_OK && writes == before);
    assert(strstr(detail, "conflict/refused: 0:/tdongle/answers/debian-preseed/README.txt"));
    remove_file("0:/tdongle/answers/debian-preseed/README.txt");
    /* A file where the seed needs a directory ($WinpeDriver$'s source) is a conflict too, found before writing. */
    remove_file("0:/tdongle/answers/windows-autounattend/drivers/README.txt");
    remove_file("0:/tdongle/answers/windows-autounattend/drivers");
    plant_file("0:/tdongle/answers/windows-autounattend/drivers", "not a directory\n");
    before = writes;
    assert(td_store_seed(&report, detail, sizeof(detail)) != ESP_OK && writes == before);
    assert(strstr(detail, "conflict/refused: 0:/tdongle/answers/windows-autounattend/drivers/README.txt"));
    remove_file("0:/tdongle/answers/windows-autounattend/drivers");
    before = writes;
    assert(td_store_seed(&report, detail, sizeof(detail)) == ESP_OK && writes > before);
    check_report(&report);
    assert(report.created == 2 && !report.updated);
    check_answers(argv + 3, argc - 3);
    before = writes;
    assert(td_store_seed(&report, detail, sizeof(detail)) == ESP_OK && writes == before);
    check_previous(argv + 3, argc - 3);
    /* The card-image samples: catalogued with their sidecar names, then read back sector by sector through
     * their physical extents — the path USB streaming uses — including the zero tail past `stored`. */
    td_image_page_t images;
    assert(td_store_list_images(NULL, &images) == ESP_OK && images.count == 4 && images.total == 4 &&
           !images.invalid && !images.more);
    assert(!strcmp(images.entries[2].id, "td-sample.iso") && images.entries[2].cdrom &&
           !images.entries[2].allow_write && !strcmp(images.entries[2].name, "T-Dongle sample CD"));
    assert(!strcmp(images.entries[3].id, "td-scratch.img") && !images.entries[3].cdrom &&
           images.entries[3].allow_write && !strcmp(images.entries[3].name, "T-Dongle scratch disk"));
    unsigned streamed = 0;
    for (unsigned i = 0; i < SEED_BLOB_COUNT; i++) {
        const td_seed_blob_t *b = &td_seed_blobs[i];
        size_t len = strlen(b->path);
        if (strncmp(b->path, "0:/tdongle/images/", 18) ||
            (strcmp(b->path + len - 4, ".iso") && strcmp(b->path + len - 4, ".img"))) { continue; }
        td_sd_t *held;
        assert(td_sd_open(&held, NULL, 0) == ESP_OK);
        td_store_borrow_card(held);
        static td_extent_map_t map;
        esp_err_t mapped = td_store_map_image(b->path + strlen("0:/tdongle/images/"), &map, detail, sizeof(detail));
        if (mapped != ESP_OK) { printf("map %s: %d %s\n", b->path, mapped, detail); }
        assert(mapped == ESP_OK);
        assert((uint64_t)map.total_sectors512 * 512 == b->current.size);
        static uint8_t sector[512];
        for (uint32_t s = 0; s < map.total_sectors512; s++) {
            uint64_t lba;
            uint32_t run;
            assert(td_extents_step(&map, s, 1, false, &lba, &run) == ESP_OK && run == 1);
            assert(td_sd_cardread(held, lba, sector, 1) == ESP_OK);
            for (size_t j = 0; j < 512; j++) {
                size_t at = (size_t)s * 512 + j;
                assert(sector[j] == (at < b->current.stored ? b->current.data[at] : 0));
            }
        }
        td_store_borrow_card(NULL);
        assert(td_sd_close(held) == ESP_OK);
        streamed++;
    }
    assert(streamed == 2);
    td_store_catalog_t catalog;
    assert(td_store_scan(&catalog) == ESP_OK && catalog.count == 2 && !catalog.invalid);
    for (unsigned i = 0; i < 2; i++) {
        uint8_t *image;
        size_t n;
        assert(td_store_load(&catalog.entries[i], &image, &n, detail, sizeof(detail)) == ESP_OK);
        assert(n == (i ? 131072 : 65536));
        free(image);
    }
    /* The scratch disk after a device write test: other bytes, same size. It is kept as it is, no conflict, and the
     * run writes nothing; any other sample that differs is still refused (above and below). */
    poke_file("0:/tdongle/images/td-scratch.img", 600000, "written by a write test");
    before = writes;
    assert(td_store_seed(&report, detail, sizeof(detail)) == ESP_OK && writes == before);
    check_report(&report);
    assert(report.kept == 1 && report.identical == report.files - 1);
    assert(file_has("0:/tdongle/images/td-scratch.img", 600000, "written by a write test"));
    /* A conflicting existing file aborts before even the first disk write. */
    assert(td_sd_open(&sd, NULL, 0) == ESP_OK);
    assert(fseek(hostdisk.file, 0, SEEK_SET) == 0);
    uint8_t needle[32];
    long position = -1;
    while (fread(needle, 1, sizeof(needle), hostdisk.file) == sizeof(needle)) {
        if (needle[0] == 0xeb && needle[1] == 0x3c && needle[2] == 0x90 &&
            !memcmp(needle + 3, "TDPROFIL", 8)) { position = ftell(hostdisk.file) - 32; break; }
    }
    assert(position >= 0 && fseek(hostdisk.file, position + 3, SEEK_SET) == 0);
    assert(fputc('X', hostdisk.file) != EOF);
    assert(td_sd_close(sd) == ESP_OK);
    before = writes;
    assert(td_store_seed(&report, detail, sizeof(detail)) != ESP_OK && writes == before);
    assert(strstr(detail, "conflict/refused"));
    before = writes;
    td_store_inspection_t inspected;
    assert(td_store_inspect("demo-a", &inspected) == ESP_OK);
    assert(inspected.files[0].present && inspected.files[1].present);
    assert(inspected.files[1].size == 65536 && inspected.files[1].result == ESP_OK);
    assert(strcmp(inspected.files[1].sha256, catalog.entries[0].sha256));
    assert(writes == before);
    printf("PASS seed %s: create/readback/idempotence (answer sets byte-exact), conflict aborts with zero writes, "
           "a written scratch disk kept as it is, %u known previous version(s) replaced and reported as updated "
           "(one byte off refused, all or nothing), readonly inspection/reload\n", argv[2],
           (unsigned)SEED_PREVIOUS_BLOBS);
    return 0;
}
