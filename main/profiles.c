#include "profiles.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "td_media.h"
#include "td_profile.h"
#include "td_readahead.h"
#include "td_sd.h"
#include "td_usb.h"
#include "boot_record.h"
#include "trace_store.h"
#include "tools_image.h"
#include "td_answer.h"
#include "td_hid.h"
#include "answer_store.h"
#include "commands.h"
#include "hid_cmd.h"

/* The single Core-1 storage worker. It owns the SD card, and does three kinds of work, serialised so the one
 * card is never touched by two tasks:
 *   - control jobs (scan/verify/activate/inspect, image scan, mount/umount), driven from the command task;
 *   - the streaming I/O pump: while an .img/.iso is mounted it holds the SD session open and fulfils each
 *     USB READ/WRITE (td_usb_io_wait -> td_media_transfer -> td_usb_io_done) straight off the card.
 * Legacy packaged profiles still load a verified 64/128 KiB FAT12 snapshot into RAM; large images stream and
 * never enter RAM. Only one owned image is ever in RAM at a time (activate frees the old one during detach). */
typedef td_worker_job_t job_t;
#define JOB_SCAN         TD_WJOB_SCAN
#define JOB_VERIFY       TD_WJOB_VERIFY
#define JOB_INSPECT      TD_WJOB_INSPECT
#define JOB_ACTIVATE     TD_WJOB_ACTIVATE
#define JOB_MOUNT        TD_WJOB_MOUNT
#define JOB_UMOUNT       TD_WJOB_UMOUNT
#define JOB_IMAGES       TD_WJOB_IMAGES
#define JOB_BOOT_CLEAR   TD_WJOB_BOOT_CLEAR
#define JOB_BOOT_RELEASE TD_WJOB_BOOT_RELEASE
#define JOB_TOOLS        TD_WJOB_TOOLS
#define JOB_ANSWERS      TD_WJOB_ANSWERS
#define JOB_ANSWER_SHOW  TD_WJOB_ANSWER_SHOW
#define JOB_ANSWER_SET   TD_WJOB_ANSWER_SET
#define JOB_ANSWER_APPLY TD_WJOB_ANSWER_APPLY
#define JOB_SCRIPTS      TD_WJOB_SCRIPTS
#define JOB_SCRIPT_READ  TD_WJOB_SCRIPT_READ
#define JOB_FM           TD_WJOB_FM
#define JOB_FM_SETTLE    TD_WJOB_FM_SETTLE
#define JOB_READER_ON    TD_WJOB_READER_ON
#define JOB_READER_OFF   TD_WJOB_READER_OFF
#ifdef TD_PROFILE_SEED
#define JOB_SEED         TD_WJOB_SEED
#endif

typedef struct {
    job_t job;
    uint32_t queued_ms;
} queued_job_t;

static uint32_t worker_now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static esp_err_t start_job(job_t job);
static SemaphoreHandle_t s_lock;
static QueueHandle_t s_jobs;
static TaskHandle_t s_worker;
static SemaphoreHandle_t s_job_done;  // given by the worker whenever a job ends: wakes profiles_wait
static profiles_status_t s_state;
static bool s_scan_done;            // s_lock: true once at least one JOB_SCAN has finished
static td_store_entry_t s_target;   // s_lock; the selection an accepted activate publishes
static td_store_entry_t s_active;   // worker only after init; the legacy RAM profile USB presents
static char s_inspect_id[32];
static td_store_inspection_t s_inspection;
static td_image_page_t s_images;        // worker writes, command task copies under s_lock
static esp_err_t s_images_result = ESP_ERR_INVALID_STATE;  // s_lock: how listing s_images ended
static char s_images_after[TD_IMAGE_ID_MAX];  // s_lock: the id the next JOB_IMAGES lists after
static char s_mount_request[48];        // s_lock: the image id a mount job presents
static bool s_mount_rw;                // s_lock

/* The card session, worker-owned. The card allows one session at a time; it stays open while a streamed image is
 * mounted (the I/O pump reads its sectors) or the answer disk is presented (its copied files are read through
 * td_store), and closes when neither needs it (card_release). */
static td_sd_t *s_card;
static td_extent_map_t s_map;
static bool s_mounted;
static char s_mounted_id[48];
static bool cd_scratch(bool want);  /* the drive's sector synthesis memory, only while it holds a disc */
static void cd_cache_invalidate(void);

/* Reader mode (profiles.h): LUN 0 is the whole card, served by the same I/O pump through a map of the whole card
 * (td_extents_whole_card) in s_map, with s_mounted set and s_mounted_id READER_ID. The worker writes the mode under
 * s_lock; the worker itself reads it without. */
#define READER_ID "card-reader"
static profiles_reader_mode_t s_reader;          // s_lock (the worker writes it)
#ifndef TD_RECOVERY_ONLY
static bool s_reader_arg_rw;                     // s_lock: what JOB_READER_ON enters
#endif
static esp_err_t s_reader_result = ESP_OK;       // s_lock
static char s_reader_detail[96] = "reader mode off";  // s_lock
static uint32_t s_reader_epoch;                  // s_lock: reader mode ended this many times
/* The file manager (profiles.h): a session keeps the card and its file system (and an upload file) between commands,
 * until it settles. Worker only, except the request and result, which the command task owns while no job runs. */
static bool s_fm_active;                         // worker: a session holds the card
#ifndef TD_RECOVERY_ONLY
static profiles_fm_req_t s_fm_req;
static profiles_fm_res_t s_fm_res;
static uint8_t *s_fm_get_buf;                    // s_lock: the bytes of the last `fm get`, until the command task takes
                                                 // them (profiles_fm_take_data); one not taken is freed by the next
                                                 // file-manager job, the settle or reader mode
static uint32_t s_fm_last_ms;                    // worker: when the last file-manager job ended
static bool s_rescan;                            // worker: read the card's catalogs again (after reader mode)
static uint32_t s_reader_leave_ms;               // worker: when the last automatic leave was tried
/* A download buffer the command task never took (its command gave up waiting): freed. */
static void fm_drop_data(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t *old = s_fm_get_buf;
    s_fm_get_buf = NULL;
    xSemaphoreGive(s_lock);
    free(old);
}
#endif
#define FM_BUDGET_MS 300U                        /* card time one hashing, checking or counting step takes at most */

/* Read-ahead window for read-only streamed LUN 0 transfers (td_readahead.h). Worker only.
 * The 16 KiB DMA buffer is allocated only while a read-only streamed image is mounted and freed on unmount;
 * if allocating it would leave less than RA_HEAP_FLOOR_BYTES free internal heap, streaming runs without it. */
#define RA_WINDOW_BYTES     TD_READAHEAD_DEFAULT_BYTES
#define RA_HEAP_FLOOR_BYTES (60U * 1024U)
static uint8_t *s_ra_buf;
static td_readahead_t s_ra;
static void ra_configure(void);
static void ra_release(void);

/* The answer disk: a set under /tdongle/answers rendered into a volume (td_answer) that the worker serves on its
 * LUN; the values the user chose live in NVS ("tdanswer", main/answer_store.h). Worker-owned unless marked. The
 * recovery image has none. */
#ifndef TD_RECOVERY_ONLY
#define ANSWER_ID_MAX 48U                       /* a set id is a directory name of up to 47 bytes */
typedef struct { char set[ANSWER_ID_MAX]; } answer_src_ctx_t;  /* where a volume reads its copied files */
/* The source a volume reads through, as long as the volume lives (copied files are read while the host reads the
 * disk); it holds the td_answer_src_t itself, so td_answer may keep a pointer to it or a copy. */
typedef struct {
    answer_src_ctx_t where;
    td_answer_src_t src;
} answer_source_t;
static td_answer_vol_t *s_answer_vol;           // the presented volume, or NULL
static answer_source_t *s_answer_src;           // its source, freed with it
static uint32_t s_answer_bytes, s_answer_rendered;  // s_lock: its size and rendered text, for `status`
static char s_answer_shown[ANSWER_ID_MAX];      // s_lock: the set s_answer_vol was built from ("" none)
static char s_answer_want[ANSWER_ID_MAX];       // s_lock: the set `answer on` asked for ("" off)
static bool s_answer_pending;                   // s_lock: want differs from what is presented; applied once nothing is held
static esp_err_t s_answer_result = ESP_OK;      // s_lock: the last answer on/off, or the power-on restore
static char s_answer_detail[96];                // s_lock
static boot_record_t s_answer_record;           // worker: the power-on set as stored ("tdongle"/"answer_set")
static char s_answer_next[ANSWER_ID_MAX];       // s_lock: s_answer_record.id, for `status`
static bool s_answer_next_known;                // s_lock
static char s_answer_arg_set[ANSWER_ID_MAX];    // s_lock: arguments of the answer jobs
static char s_answer_arg_key[TD_ANSWER_KEY_MAX + 1];
static char s_answer_arg_value[TD_ANSWER_VALUE_MAX + 1];
static profiles_listing_t s_listing = {.result = ESP_ERR_INVALID_STATE};  // s_lock: the page JOB_ANSWERS or
                                                // JOB_SCRIPTS listed last
static char s_script_arg[COMMAND_NAME_MAX];     // s_lock: the script JOB_SCRIPT_READ reads
static char *s_script_text;                     // s_lock: what it read, until the command task takes it
static size_t s_script_len;
static esp_err_t s_script_result = ESP_ERR_INVALID_STATE;  // s_lock: how that read ended
static char s_script_detail[96];                // s_lock
#ifdef TD_PROFILE_SEED
static td_store_seed_report_t s_seed_report;    // s_lock: what the last seed job did
static bool s_seed_ran;                         // s_lock: a seed job has ended since power-on
#endif
static td_answer_set_t *s_answer_view;         // s_lock: what JOB_ANSWER_SHOW read, until the command task takes it
static td_answer_values_t *s_answer_view_values;
static char s_answer_view_id[ANSWER_ID_MAX];
#define ANSWER_HOLDS_CARD (s_answer_vol != NULL)
#else
#define ANSWER_HOLDS_CARD false
#endif

/* The power-on image: a read-only streamed image LUN 0 presents is remembered in NVS ("tdongle"/"boot_image"),
 * so a dongle set up on one computer comes up with it on another (a PC's firmware sees it at once). The record
 * follows what LUN 0 actually presents after every change; a failed restore at power-on keeps it (the card may
 * just be missing) and shows the built-in disk with the reason. NVS is never erased, only this key. */
_Static_assert(BOOT_ID_MAX == TD_IMAGE_ID_MAX, "a boot record holds any image id");
static SemaphoreHandle_t s_boot_done;   // given once by the worker when the power-on restore has finished
static bool s_boot_abandoned;           // s_lock: profiles_init stopped waiting; the worker undoes its restore
static bool s_boot_have;                // s_lock: the worker restored s_boot_media
static td_usb_media_t s_boot_media;     // s_lock
static boot_record_t s_record;          // worker only: the record as stored
static profiles_boot_t s_boot;          // s_lock: what `boot` and `status` report
#ifndef TD_RECOVERY_ONLY
static esp_err_t nvs_result(esp_err_t err)
{
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_ERR_NOT_FOUND : err == ESP_ERR_NVS_INVALID_LENGTH ? ESP_ERR_INVALID_SIZE : err;
}
/* A power-on record: one string under "tdongle", the key passed as the store's ctx. */
static esp_err_t record_get(void *ctx, char *out, size_t *len)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("tdongle", NVS_READONLY, &nvs);
    if (err != ESP_OK) { return nvs_result(err); }
    err = nvs_get_str(nvs, (const char *)ctx, out, len);
    nvs_close(nvs);
    return nvs_result(err);
}
static esp_err_t record_write(const char *key, const char *value)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("tdongle", NVS_READWRITE, &nvs);
    if (err != ESP_OK) { return err; }
    err = value ? nvs_set_str(nvs, key, value) : nvs_erase_key(nvs, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) { err = ESP_OK; }  /* nothing to forget */
    if (err == ESP_OK) { err = nvs_commit(nvs); }
    nvs_close(nvs);
    return err;
}
static esp_err_t record_set(void *ctx, const char *value) { return record_write((const char *)ctx, value); }
static esp_err_t record_erase(void *ctx) { return record_write((const char *)ctx, NULL); }
static const boot_store_t s_store = {record_get, record_set, record_erase, (void *)"boot_image"};
static const boot_store_t s_answer_store = {record_get, record_set, record_erase, (void *)"answer_set"};
#endif
/* Worker only, after LUN 0 changed: remember a read-only streamed image, forget anything else (a writable image,
 * a RAM profile, the built-in disk). */
static void remember_presented(void)
{
#ifndef TD_RECOVERY_ONLY
    if (s_reader != PROFILES_READER_OFF) { return; }  /* reader mode is never remembered, nor does it change the record */
    esp_err_t err = boot_record_save(&s_store, &s_record, s_mounted && !s_map.writable ? s_mounted_id : "");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_boot.next, s_record.id, sizeof(s_boot.next));
    s_boot.next_known = s_record.known;
    s_boot.store = err;
    xSemaphoreGive(s_lock);
#endif
}
/* `boot clear`: the next power-on presents the built-in disk; what LUN 0 presents now is left alone. */
static esp_err_t boot_clear_job(char *detail, size_t n)
{
#ifdef TD_RECOVERY_ONLY
    snprintf(detail, n, "recovery image: no power-on image");
    return ESP_ERR_NOT_SUPPORTED;
#else
    esp_err_t err = boot_record_save(&s_store, &s_record, "");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_boot.next, s_record.id, sizeof(s_boot.next));
    s_boot.next_known = s_record.known;
    s_boot.store = err;
    xSemaphoreGive(s_lock);
    snprintf(detail, n, err == ESP_OK ? "boot: power-on shows the built-in disk" : "boot: not forgotten (%s)",
             esp_err_to_name(err));
    return err;
#endif
}
static void boot_release_job(char *detail, size_t n);

static void builtin_entry(td_store_entry_t *e)
{
    memset(e, 0, sizeof(*e));
    strlcpy(e->id, "builtin", sizeof(e->id));
    strlcpy(e->name, "Built-in example", sizeof(e->name));
    e->size = 65536;
}
static bool is_builtin(const td_store_entry_t *e) { return !strcmp(e->id, "builtin"); }
void profiles_status(profiles_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_lock);
}
esp_err_t profiles_images_result(td_image_page_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_images;
    esp_err_t err = s_images_result;
    xSemaphoreGive(s_lock);
    return err;
}
/* Whether something reads the card between jobs: the mounted image (or the reader), the answer disk, or a
 * file-manager session. */
static bool card_held(void)
{
    return s_card && (s_mounted || ANSWER_HOLDS_CARD || s_fm_active);
}
/* After a step of a job: the card stays lent while something presented reads it, and unlent otherwise. The session
 * itself stays open in either case (its owner closes it). */
static void lend_hold(void)
{
    td_store_borrow_card(card_held() ? s_card : NULL);
}
/* The end of a job, or of a switch that failed: the session closes unless something presented reads it. */
static void card_end(void)
{
    if (card_held()) {
        lend_hold();
        return;
    }
#ifndef TD_RECOVERY_ONLY
    td_fm_forget();  /* nothing of the file manager outlives the card session (td_fm.h) */
#endif
    td_store_borrow_card(NULL);
    if (s_card) {
        td_sd_close(s_card);
        s_card = NULL;
    }
}
/* End the streaming mount, if any; the card session stays while the answer disk needs it. Worker only, and only
 * while USB is detached (no I/O can arrive). */
static void release_mount(void)
{
    if (s_mounted) {
        s_mounted = false;
        s_mounted_id[0] = 0;
        memset(&s_map, 0, sizeof(s_map));
    }
    ra_release();
    card_end();
    cd_scratch(false);
}
/* The host is known to hold the media: configured and not ejected. Then nothing is switched (no override). HELD: LUN 0
 * is what a medium change needs let go of; HELD_ALL: every disk, for a switch that re-enumerates USB (profiles.h). */
#define HELD PROFILES_HELD
#define HELD_ALL PROFILES_HELD_ALL
static bool host_holds_media(void)
{
    td_usb_status_t usb;
    td_usb_status(&usb);
    return usb.mounted && !usb.ejected;
}
/* What switching LUN 0 to a streamed image (optical: an .iso) would take from a computer that still holds it: NULL when
 * nothing, else the refusal. The same device on LUN 0 (td_usb_can_change) is a medium change, which needs LUN 0 alone
 * let go of (the disk ejected, the tray open); anything else re-enumerates USB and needs every disk let go of. */
static const char *switch_refusal(const char *id)
{
    td_usb_status_t usb;
    td_usb_status(&usb);
    if (!usb.mounted) { return NULL; }
    bool optical = td_store_image_optical(id);
    td_usb_media_t kind = {.stream = true, .cdrom = optical, .block_size = optical ? 2048 : 512};
    if (td_usb_can_change(&kind)) { return usb.lun[0].ejected ? NULL : HELD; }
    return usb.ejected ? NULL : HELD_ALL;
}
/* Wait for the USB task to finish disconnecting (it does so within ~150 ms). Worker only. */
static void wait_detached(void)
{
    for (int waited = 0; waited < 300; waited++) {
        td_usb_status_t usb;
        td_usb_status(&usb);
        if (usb.detached) { break; }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
/* Stage one legacy RAM profile (verified snapshot or the flash built-in) on LUN 0 and present it. USB must be
 * detached. The malloc buffer is handed to td_usb only on success. */
static esp_err_t attach_entry(const td_store_entry_t *e, char *detail, size_t n)
{
    uint8_t *image = NULL;
    size_t size = 0;
    esp_err_t err = ESP_OK;
    td_usb_media_t m = {.block_size = 512};
    strlcpy(m.id, e->id, sizeof(m.id));
    if (is_builtin(e)) {
        m.builtin = true;
        m.block_count = 65536 / 512;
    } else {
        err = td_store_load(e, &image, &size, detail, n);
        if (err == ESP_OK && td_profile_validate(image, size)) {
            err = ESP_ERR_INVALID_ARG;
            snprintf(detail, n, "%s: not a supported FAT12 configuration disk", e->id);
        }
        if (err == ESP_OK) { m.ram = image; m.block_count = (uint32_t)(size / 512); }
    }
    if (err == ESP_OK) { err = td_usb_stage(0, &m); }
    if (err == ESP_OK) { image = NULL; err = td_usb_attach(); }  /* stage took ownership of image */
    free(image);
    return err;
}
static esp_err_t mount_job(char *detail, size_t n);
#ifndef TD_RECOVERY_ONLY
/* A legacy package is published the way every card image is mounted: checked against its manifest (read in small
 * chunks), then streamed read-only from the card as profile:<id>. No RAM copy: a 128 KiB copy needs a free block the
 * heap no longer has once an optical image has been presented (measured), so packages are only streamed.
 * mount_job maps before it detaches USB, so on any failure the current media stays, as for a mount. */
static esp_err_t publish_streamed(const td_store_entry_t *target, char *detail, size_t n)
{
    if (s_card) { td_store_borrow_card(s_card); }  /* the card allows one session: lend the open one */
    esp_err_t err = td_store_verify(target, detail, n);
    lend_hold();
    if (err != ESP_OK) { return err; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_mount_request, sizeof(s_mount_request), "profile:%s", target->id);
    s_mount_rw = false;
    xSemaphoreGive(s_lock);
    err = mount_job(detail, n);
    if (err == ESP_OK) {
        s_active = *target;
        snprintf(detail, n, "%s: published, streamed from the card", target->id);
    }
    return err;
}
#endif
static esp_err_t activate_job(char *detail, size_t n)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    td_store_entry_t target = s_target;
    xSemaphoreGive(s_lock);
#ifndef TD_RECOVERY_ONLY
    if (!is_builtin(&target)) { return publish_streamed(&target, detail, n); }
#endif
    wait_detached();
    release_mount();  /* presenting the built-in disk (or a recovery RAM snapshot) ends any streaming mount */
    esp_err_t err = attach_entry(&target, detail, n);
    /* Whichever way this ends, LUN 0 now presents a RAM profile or the built-in disk: no power-on image. */
    if (err == ESP_OK) {
        s_active = target;
        remember_presented();
        snprintf(detail, n, "%s: published", target.id);
        return ESP_OK;
    }
    char why[96], scratch[96];
    strlcpy(why, detail, sizeof(why));
    if (strcmp(s_active.id, target.id) && attach_entry(&s_active, scratch, sizeof(scratch)) == ESP_OK) {
        remember_presented();
        snprintf(detail, n, "%.56s; kept %s", why, s_active.id);  // 56 + 7 + 31 fits 96
        return err;
    }
    td_store_entry_t builtin;
    builtin_entry(&builtin);
    attach_entry(&builtin, scratch, sizeof(scratch));  // flash image: cannot fail while detached
    s_active = builtin;
    remember_presented();
    snprintf(detail, n, "%.60s; showing builtin", why);
    return err;
}
/* The streaming LUN 0 media for a mapped image. */
static td_usb_media_t stream_media(const td_extent_map_t *map, const char *id)
{
    td_usb_media_t m = {.stream = true, .cdrom = map->cdrom, .writable = map->writable, .block_size = map->block_size,
                        .disc = map->disc, .block_count = (uint32_t)(map->size_bytes / map->block_size)};
    strlcpy(m.id, id, sizeof(m.id));
    return m;
}
/* What an image is presented as, in the words a mount reports. */
static const char *medium_name(const td_extent_map_t *map)
{
    td_disc_t disc;
    if (!map->cdrom) { return "disk"; }
    return td_disc_make(map->size_bytes, (td_disc_want_t)map->disc, &disc) == TD_DISC_OK && disc.kind == TD_DISC_CD
               ? "cd-rom" : "dvd-rom";
}
/* Open the card, map the requested image's physical extents, then detach USB and present it as a streaming
 * LUN. The SD session stays open for the I/O pump. On any failure the previous media is left in place. */
static esp_err_t mount_job(char *detail, size_t n)
{
    char id[48];
    bool rw;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(id, s_mount_request, sizeof(id));
    rw = s_mount_rw;
    xSemaphoreGive(s_lock);

    /* Checked before the card is touched: a medium change on LUN 0 needs LUN 0 let go of, a re-enumeration every disk
     * (switch_refusal). td_usb_change and td_usb_detach check again, at the moment they act. */
    const char *refusal = switch_refusal(id);
    if (refusal) {
        snprintf(detail, n, "%s", refusal);
        return ESP_ERR_INVALID_STATE;
    }

    /* The card allows one session: while one is open (a mounted stream, the answer disk), map the new image
     * through it. Mapping and the I/O pump run on this same task, so a host read simply waits for the mapping. */
    bool opened = !s_card;  /* this job opens the session, so a failure before the switch closes it again */
    td_sd_t *card = s_card;
    esp_err_t err = opened ? td_sd_open(&card, detail, n) : ESP_OK;
    if (err != ESP_OK) { return err; }
    static td_extent_map_t map;  /* worker only; too large for the stack beside FatFs */
    td_store_borrow_card(card);
    err = td_store_map_image(id, &map, detail, n);
    lend_hold();
    if (err != ESP_OK) {
        if (opened) { td_sd_close(card); }
        return err;  /* the previous media, if any, is still presented and still streams */
    }
    map.writable = rw && map.allow_write;

    td_usb_media_t m = stream_media(&map, id);
    const char *medium = medium_name(&map);
    if (map.cdrom && !cd_scratch(true)) {  /* freed again only once a switch away from the drive succeeds */
        if (opened) { td_sd_close(card); }
        snprintf(detail, n, "%.36s: no memory for the drive", id);
        return ESP_ERR_NO_MEM;
    }

    /* The same device on LUN 0 (the drive and another disc, the card image disk and another image): a medium change,
     * USB stays connected and the computer keeps every other disk (td_usb_change). From the moment LUN 0 holds the new
     * medium the host may read it, but its requests queue behind this job, which switches the map before it returns:
     * no read can reach the old image's sectors for the new medium. */
    if (s_mounted && td_usb_can_change(&m)) {
        err = td_usb_change(&m);
        if (err == ESP_OK) {
            s_map = map;
            strlcpy(s_mounted_id, id, sizeof(s_mounted_id));
            cd_cache_invalidate();
            ra_configure();
            remember_presented();
            if (map.cdrom) { snprintf(detail, n, "%.36s: mounted %s ro, disc changed in the tray", id, medium); }
            else { snprintf(detail, n, "%.36s: mounted disk %s, medium changed", id, map.writable ? "rw" : "ro"); }
            return ESP_OK;
        }
        if (err != ESP_ERR_NOT_SUPPORTED) {  /* the computer took LUN 0 back meanwhile, or USB is switching */
            if (opened) { td_sd_close(card); }
            snprintf(detail, n, err == ESP_ERR_INVALID_STATE ? HELD : "%.36s: medium change %s", id, esp_err_to_name(err));
            return err;
        }
        /* not the same device after all: re-enumerate, which the check below may still refuse */
    }

    err = td_usb_detach();  /* still refused if the host mounted the disk meanwhile */
    if (err != ESP_OK) {
        if (opened) { td_sd_close(card); }
        snprintf(detail, n, host_holds_media() ? HELD_ALL : "USB is busy; try again");
        return err;
    }
    wait_detached();
    /* USB is detached: no request for the old map can arrive any more. The session itself is kept. */
    s_mounted = false;
    ra_release();
    s_card = card;

    err = td_usb_stage(0, &m);
    if (err == ESP_OK) { err = td_usb_stage(1, NULL); }
    if (err == ESP_OK) { err = td_usb_attach(); }
    if (err != ESP_OK) {
        memset(&s_map, 0, sizeof(s_map));
        s_mounted_id[0] = 0;
        ra_release();
        card_end();  /* kept while the answer disk reads from it */
        cd_scratch(false);
        td_store_entry_t builtin;
        builtin_entry(&builtin);
        attach_entry(&builtin, detail, n);  /* never leave USB detached */
        s_active = builtin;
        remember_presented();
        snprintf(detail, n, "mount failed; showing builtin");
        return err;
    }
    s_map = map;
    s_mounted = true;
    strlcpy(s_mounted_id, id, sizeof(s_mounted_id));
    cd_cache_invalidate();
    ra_configure();
    remember_presented();
    if (!map.cdrom) { cd_scratch(false); }
    snprintf(detail, n, "%s: mounted %s%s", id, medium, map.writable ? " rw" : " ro");
    return ESP_OK;
}
static esp_err_t umount_job(char *detail, size_t n)
{
    esp_err_t err = td_usb_detach();
    if (err != ESP_OK) { snprintf(detail, n, host_holds_media() ? HELD_ALL : "USB is busy; try again"); return err; }
    wait_detached();
    release_mount();
    td_store_entry_t builtin;
    builtin_entry(&builtin);
    err = attach_entry(&builtin, detail, n);
    if (err == ESP_OK) { s_active = builtin; snprintf(detail, n, "builtin: published"); }
    remember_presented();
    return err;
}
/* The tools disk (web/control.html + control.js, from flash): shown unless the setting hides it, or for
 * this power-on after a press of the button. td_usb presents it at every attach; a change in between needs a
 * re-attach, which waits while the computer holds a disk (never a hot switch). */
static bool s_tools_setting = true;  // s_lock: NVS "tdongle"/"tools"; the default shows it
static bool s_tools_session;         // s_lock
static bool s_tools_pending;         // s_lock: wanted differs from presented; applied once nothing is held
static void tools_configure(bool *want_out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
#ifdef TD_RECOVERY_ONLY
    bool want = false;  /* the recovery image presents the built-in disk only */
#else
    bool want = s_tools_setting || s_tools_session;
#endif
    xSemaphoreGive(s_lock);
    td_usb_media_t m = {.flash = td_tools_image, .block_size = 512, .block_count = (uint32_t)(td_tools_image_size / 512)};
    strlcpy(m.id, "tools", sizeof(m.id));
    td_usb_set_tools(want ? &m : NULL);
    if (want_out) { *want_out = want; }
}
/* Whether USB presents the tools disk (tools) or the answer disk (!tools) on any LUN: the layout moves them. */
static bool usb_shows(bool tools)
{
    td_usb_status_t usb;
    td_usb_status(&usb);
    for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) {
        if (usb.lun[i].active && (tools ? usb.lun[i].tools : usb.lun[i].answer)) { return true; }
    }
    return false;
}
/* Present LUN 0 again as it is, behind a detach that already happened, so a change of the disks td_usb places after
 * it (the tools disk, the answer disk) takes effect: one re-enumeration. If LUN 0 cannot be presented again the
 * built-in disk is, so USB is never left detached. Worker only. */
static td_usb_media_t reader_media(void);
static esp_err_t reattach_lun0(char *detail, size_t n)
{
    esp_err_t err;
    if (s_mounted) {
        td_usb_media_t m = s_reader != PROFILES_READER_OFF ? reader_media() : stream_media(&s_map, s_mounted_id);
        err = td_usb_stage(0, &m);
        if (err == ESP_OK) { err = td_usb_attach(); }
    } else {
        err = attach_entry(&s_active, detail, n);  /* a RAM profile is read and checked again */
    }
    if (err != ESP_OK) {
        release_mount();
        td_store_entry_t builtin;
        builtin_entry(&builtin);
        attach_entry(&builtin, detail, n);
        s_active = builtin;
        remember_presented();
    }
    return err;
}
static esp_err_t tools_job(char *detail, size_t n)
{
    if (s_reader != PROFILES_READER_OFF) {  /* the reader is the only LUN: the setting applies when reader mode ends */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_tools_pending = true;
        xSemaphoreGive(s_lock);
        snprintf(detail, n, "tools disk: applied when reader mode ends");
        return ESP_OK;
    }
    bool want;
    tools_configure(&want);
    if (usb_shows(true) == want) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_tools_pending = false;
        xSemaphoreGive(s_lock);
        snprintf(detail, n, "tools disk %s", want ? "shown" : "hidden");
        return ESP_OK;
    }
    esp_err_t err = host_holds_media() ? ESP_ERR_INVALID_STATE : td_usb_detach();
    if (err != ESP_OK) {  /* applied by itself once the computer ejects its disks, or at the next switch */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_tools_pending = true;
        xSemaphoreGive(s_lock);
        snprintf(detail, n, "tools disk %s after the computer ejects its disks", want ? "shown" : "hidden");
        return ESP_OK;
    }
    wait_detached();
    err = reattach_lun0(detail, n);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_tools_pending = false;
    xSemaphoreGive(s_lock);
    snprintf(detail, n, err == ESP_OK ? "tools disk %s" : "tools disk %s; LUN 0 failed, showing builtin",
             want ? "shown" : "hidden");
    return err;
}

#ifndef TD_RECOVERY_ONLY
/* ---- the answer disk ---- */

#define wipe command_wipe  /* values may be secrets: overwritten before they are freed or left */
static void free_values(td_answer_values_t *v)
{
    if (v) { wipe(v, sizeof(*v)); }
    free(v);
}
/* A set id is one directory name under answers/, by the card's own rules. */
_Static_assert(ANSWER_ID_MAX == COMMAND_NAME_MAX, "a set id is a name under /tdongle");
#define answer_id_ok command_name_ok
/* "answers/<set>[/<rel>]", the path td_store reads; false if it would not fit (td_store refuses longer ones). */
static bool answer_path(const char *set, const char *rel, char *out, size_t n)
{
    int w = rel && rel[0] ? snprintf(out, n, "answers/%s/%s", set, rel) : snprintf(out, n, "answers/%s", set);
    return w > 0 && (size_t)w < n;
}

/* td_answer reads a set through the card, inside the set's directory (answer_source_t). */
static esp_err_t answer_src_stat(void *ctx, const char *rel, bool *is_dir, uint64_t *size)
{
    char path[TD_STORE_REL_MAX + 1];
    if (!answer_path(((answer_src_ctx_t *)ctx)->set, rel, path, sizeof(path))) { return ESP_ERR_INVALID_ARG; }
    return td_store_stat(path, is_dir, size, NULL, 0);
}
static esp_err_t answer_src_list(void *ctx, const char *rel, td_answer_each_fn each, void *arg)
{
    char path[TD_STORE_REL_MAX + 1], after[ANSWER_ID_MAX] = "";
    if (!answer_path(((answer_src_ctx_t *)ctx)->set, rel, path, sizeof(path))) { return ESP_ERR_INVALID_ARG; }
    td_store_item_t items[8];
    td_store_dir_page_t page;
    do {  /* a page at a time: the stack holds eight names, each page reads the directory once */
        esp_err_t err = td_store_list_dir(path, after, items, 8, &page, NULL, 0);
        if (err != ESP_OK) { return err; }
        if (page.invalid) { return ESP_ERR_INVALID_ARG; }  /* a name the card cannot serve: never copy part of it */
        for (unsigned i = 0; i < page.count; i++) { each(arg, items[i].name, items[i].is_dir, items[i].size); }
        if (page.count) { strlcpy(after, items[page.count - 1].name, sizeof(after)); }
    } while (page.more);
    return ESP_OK;
}
static esp_err_t answer_src_read(void *ctx, const char *rel, uint64_t offset, uint8_t *buf, uint32_t len)
{
    char path[TD_STORE_REL_MAX + 1];
    if (!answer_path(((answer_src_ctx_t *)ctx)->set, rel, path, sizeof(path))) { return ESP_ERR_INVALID_ARG; }
    return td_store_read_at(path, offset, buf, len, NULL, 0);
}

/* A set's values in NVS ("tdanswer", main/answer_store.h). Nothing stored is no error: every variable takes its
 * default. Values stored for another set under the same key are not used. */
static esp_err_t answer_values_load(const char *set, td_answer_values_t *v)
{
    memset(v, 0, sizeof(*v));
    char key[16];
    answer_values_key(set, key);
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("tdanswer", NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) { return ESP_OK; }
    if (err != ESP_OK) { return err; }
    size_t len = 0;
    char *blob = NULL;
    err = nvs_get_blob(nvs, key, NULL, &len);
    if (err == ESP_OK && len > ANSWER_VALUES_BLOB_MAX) { err = ESP_ERR_INVALID_SIZE; }
    if (err == ESP_OK && !(blob = malloc(len ? len : 1))) { err = ESP_ERR_NO_MEM; }
    if (err == ESP_OK) { err = nvs_get_blob(nvs, key, blob, &len); }
    nvs_close(nvs);
    if (err == ESP_OK) { answer_values_decode(set, blob, len, v); }
    if (blob) { wipe(blob, len); }
    free(blob);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}
static esp_err_t answer_values_save(const char *set, const td_answer_values_t *v)
{
    char key[16];
    answer_values_key(set, key);
    char *blob = malloc(ANSWER_VALUES_BLOB_MAX);
    if (!blob) { return ESP_ERR_NO_MEM; }
    size_t len = answer_values_encode(set, v, blob, ANSWER_VALUES_BLOB_MAX);
    nvs_handle_t nvs;
    esp_err_t err = len ? nvs_open("tdanswer", NVS_READWRITE, &nvs) : ESP_ERR_INVALID_SIZE;
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, key, blob, len);
        if (err == ESP_OK) { err = nvs_commit(nvs); }
        nvs_close(nvs);
    }
    wipe(blob, ANSWER_VALUES_BLOB_MAX);
    free(blob);
    return err;
}

/* Read and check answers/<set>/answer.json into a new td_answer_set_t (the caller frees it). */
static esp_err_t answer_manifest(const char *set, td_answer_set_t **out, char *detail, size_t n)
{
    char path[TD_STORE_REL_MAX + 1];
    uint8_t *json = NULL;
    size_t len = 0;
    *out = NULL;
    if (!answer_path(set, "answer.json", path, sizeof(path))) { return ESP_ERR_INVALID_ARG; }
    esp_err_t err = td_store_read_text(path, &json, &len, TD_ANSWER_MANIFEST_MAX, detail, n);
    if (err == ESP_ERR_NOT_FOUND) { snprintf(detail, n, "%.40s: no answer set here (answer.json)", set); }
    td_answer_set_t *s = NULL;
    if (err == ESP_OK && !(s = malloc(sizeof(*s)))) {
        err = ESP_ERR_NO_MEM;
        snprintf(detail, n, "no memory for the answer set");
    }
    if (err == ESP_OK) {
        char why[TD_ANSWER_DETAIL_MAX];
        err = td_answer_parse((const char *)json, s, why, sizeof(why));
        if (err != ESP_OK) { snprintf(detail, n, "%.20s/answer.json: %.60s", set, why); }  /* fits 96 bytes */
    }
    free(json);
    if (err != ESP_OK) {
        free(s);
        return err;
    }
    *out = s;
    return ESP_OK;
}

/* Render `set` with its stored values into a new volume, through the card session (opened here when none is held:
 * the volume serves its copied files from it). On failure nothing changes and the session closes again unless
 * something presented still reads it. Worker only. */
static esp_err_t answer_build(const char *set, td_answer_vol_t **vol, answer_source_t **source, char *detail, size_t n)
{
    *vol = NULL;
    *source = NULL;
    esp_err_t err = s_card ? ESP_OK : td_sd_open(&s_card, detail, n);
    if (err != ESP_OK) { return err; }
    td_store_borrow_card(s_card);
    td_answer_set_t *s = NULL;
    td_answer_values_t *values = calloc(1, sizeof(*values));
    answer_source_t *src = calloc(1, sizeof(*src));
    err = values && src ? answer_manifest(set, &s, detail, n) : ESP_ERR_NO_MEM;
    if (err == ESP_OK && (err = answer_values_load(set, values)) != ESP_OK) {
        snprintf(detail, n, "answer values: NVS %s", esp_err_to_name(err));
    }
    if (err == ESP_OK) {
        strlcpy(src->where.set, set, sizeof(src->where.set));
        src->src = (td_answer_src_t){&src->where, answer_src_stat, answer_src_list, answer_src_read};
        char why[TD_ANSWER_DETAIL_MAX];
        err = td_answer_build(&src->src, s, values, vol, why, sizeof(why));
        if (err != ESP_OK) { snprintf(detail, n, "%.28s: %.64s", set, why); }  /* fits 96 bytes */
    }
    free(s);
    free_values(values);
    if (err != ESP_OK) {
        free(src);
        card_end();
        return err;
    }
    *source = src;
    return ESP_OK;
}
static void answer_publish_state(const char *shown, td_answer_vol_t *vol, esp_err_t result, const char *detail)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_answer_shown, shown, sizeof(s_answer_shown));
    s_answer_result = result;
    strlcpy(s_answer_detail, detail, sizeof(s_answer_detail));
    s_answer_bytes = vol ? (uint32_t)(td_answer_bytes(vol) > 0xFFFFFFFFULL ? 0xFFFFFFFFU : td_answer_bytes(vol)) : 0;
    s_answer_rendered = vol ? (uint32_t)td_answer_render_bytes(vol) : 0;
    strlcpy(s_answer_next, s_answer_record.id, sizeof(s_answer_next));
    s_answer_next_known = s_answer_record.known;
    xSemaphoreGive(s_lock);
}
static td_usb_media_t answer_media(const char *set, td_answer_vol_t *vol)
{
    td_usb_media_t m = {.answer = true, .block_size = 512, .block_count = (uint32_t)(td_answer_bytes(vol) / 512U)};
    strlcpy(m.id, set, sizeof(m.id));
    return m;
}

/* `answers` and `scripts`: a page of the names under /tdongle/answers (every entry; sets are directories) or of the
 * *.ds files under /tdongle/scripts, by name, after the name in s_answer_arg_set. */
static esp_err_t listing_job(job_t job, char *detail, size_t n)
{
    static profiles_listing_t list;  /* worker staging; the command task copies s_listing */
    char after[ANSWER_ID_MAX];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(after, s_answer_arg_set, sizeof(after));
    xSemaphoreGive(s_lock);
    memset(&list, 0, sizeof(list));
    unsigned cap = sizeof(list.items) / sizeof(list.items[0]);
    list.result = job == JOB_SCRIPTS
                      ? td_store_list_files(HID_SCRIPT_DIR, HID_SCRIPT_SUFFIX, after, list.items, cap, &list.page,
                                            detail, n)
                      : td_store_list_dir("answers", after, list.items, cap, &list.page, detail, n);
    strlcpy(list.detail, list.result == ESP_OK ? "" : detail, sizeof(list.detail));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_listing = list;
    xSemaphoreGive(s_lock);
    return list.result;
}
/* `hid run` and `hid dry`: one script's text, at most TD_HID_SCRIPT_MAX bytes, for the command task to compile. A
 * script may type a password: its text is wiped before it is freed. */
static void script_free(char *text, size_t len)
{
    if (text) { wipe(text, len); }
    free(text);
}
static esp_err_t script_read_job(char *detail, size_t n)
{
    char name[COMMAND_NAME_MAX], path[TD_STORE_REL_MAX + 1];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(name, s_script_arg, sizeof(name));
    xSemaphoreGive(s_lock);
    uint8_t *text = NULL;
    size_t len = 0;
    snprintf(path, sizeof(path), HID_SCRIPT_DIR "/%s", name);
    esp_err_t err = td_store_read_text(path, &text, &len, TD_HID_SCRIPT_MAX, detail, n);
    if (err == ESP_ERR_NOT_FOUND) { snprintf(detail, n, "%.47s: no such script", name); }
    if (err == ESP_OK) { snprintf(detail, n, "%.47s: %u bytes", name, (unsigned)len); }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    script_free(s_script_text, s_script_len);  /* an earlier text nobody took */
    s_script_text = (char *)text;
    s_script_len = len;
    s_script_result = err;
    strlcpy(s_script_detail, detail, sizeof(s_script_detail));
    xSemaphoreGive(s_lock);
    return err;
}
/* `answer show`: the set as its manifest says, with which values are stored; handed to the command task. */
static esp_err_t answer_show_job(char *detail, size_t n)
{
    char set[ANSWER_ID_MAX];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(set, s_answer_arg_set, sizeof(set));
    xSemaphoreGive(s_lock);
    td_answer_set_t *s = NULL;
    td_answer_values_t *values = calloc(1, sizeof(*values));
    esp_err_t err = values ? answer_manifest(set, &s, detail, n) : ESP_ERR_NO_MEM;
    if (err == ESP_OK && (err = answer_values_load(set, values)) != ESP_OK) {
        snprintf(detail, n, "answer values: NVS %s", esp_err_to_name(err));
    }
    if (err == ESP_OK) { snprintf(detail, n, "%.40s: %u variables, %u files", set, s->var_count, s->file_count); }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    free(s_answer_view);  /* an earlier view nobody took */
    free_values(s_answer_view_values);
    s_answer_view = err == ESP_OK ? s : NULL;
    s_answer_view_values = err == ESP_OK ? values : NULL;
    strlcpy(s_answer_view_id, set, sizeof(s_answer_view_id));
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        free(s);
        free_values(values);
    }
    return err;
}
/* `answer set`: check one value against its variable in the manifest, then store it (an empty value removes it, so
 * the default applies again). The value never appears in detail. A presented set renders it at its next `answer on`. */
static esp_err_t answer_set_job(char *detail, size_t n)
{
    char set[ANSWER_ID_MAX], key[TD_ANSWER_KEY_MAX + 1], value[TD_ANSWER_VALUE_MAX + 1];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(set, s_answer_arg_set, sizeof(set));
    strlcpy(key, s_answer_arg_key, sizeof(key));
    strlcpy(value, s_answer_arg_value, sizeof(value));
    wipe(s_answer_arg_value, sizeof(s_answer_arg_value));
    xSemaphoreGive(s_lock);
    td_answer_set_t *s = NULL;
    td_answer_values_t *values = calloc(1, sizeof(*values));
    esp_err_t err = values ? answer_manifest(set, &s, detail, n) : ESP_ERR_NO_MEM;
    const td_answer_var_t *var = NULL;
    for (unsigned i = 0; err == ESP_OK && i < s->var_count; i++) {
        if (!strcmp(s->vars[i].key, key)) { var = &s->vars[i]; }
    }
    if (err == ESP_OK && !var) {
        err = ESP_ERR_NOT_FOUND;
        snprintf(detail, n, "%.30s: no variable %.24s", set, key);
    }
    if (err == ESP_OK && value[0]) {
        char why[TD_ANSWER_DETAIL_MAX];
        err = td_answer_check_value(var, value, why, sizeof(why));
        if (err != ESP_OK) { strlcpy(detail, why, n); }  /* why begins with the key */
    }
    if (err == ESP_OK && (err = answer_values_load(set, values)) != ESP_OK) {
        snprintf(detail, n, "answer values: NVS %s", esp_err_to_name(err));
    }
    if (err == ESP_OK && !answer_values_put(values, key, value)) {
        err = ESP_ERR_NO_MEM;
        snprintf(detail, n, "%.30s: no room for another value", set);
    }
    if (err == ESP_OK && (err = answer_values_save(set, values)) != ESP_OK) {
        snprintf(detail, n, "answer values: NVS %s", esp_err_to_name(err));
    }
    if (err == ESP_OK) {
        snprintf(detail, n, value[0] ? "%.30s: %.24s stored" : "%.30s: %.24s back to its default", set, key);
    }
    wipe(value, sizeof(value));
    free(s);
    free_values(values);
    return err;
}
/* `answer on <set>` / `answer off`: build first, so a set that fails changes nothing; then, unless the computer holds
 * a disk (then it waits, and is applied once the computer ejects them), re-enumerate with LUN 0 as it is and the new
 * volume, and remember the set for the next power-on. Worker only. */
static esp_err_t answer_apply_job(char *detail, size_t n)
{
    char want[ANSWER_ID_MAX], shown[ANSWER_ID_MAX];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(want, s_answer_want, sizeof(want));
    strlcpy(shown, s_answer_shown, sizeof(shown));
    xSemaphoreGive(s_lock);
    td_answer_vol_t *vol = NULL;
    answer_source_t *src = NULL;
    esp_err_t err = want[0] ? answer_build(want, &vol, &src, detail, n) : ESP_OK;
    if (err != ESP_OK) {  /* the request ends here; what USB presents stays */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_answer_want, shown, sizeof(s_answer_want));
        s_answer_pending = false;
        s_answer_result = err;
        strlcpy(s_answer_detail, detail, sizeof(s_answer_detail));
        xSemaphoreGive(s_lock);
        return err;
    }
    if (host_holds_media() || td_usb_detach() != ESP_OK) {
        td_answer_free(vol);
        free(src);
        card_end();
        if (want[0]) { snprintf(detail, n, "%.40s: shown after the computer ejects its disks", want); }
        else { snprintf(detail, n, "answer disk: removed after the computer ejects its disks"); }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_answer_pending = true;
        s_answer_result = ESP_OK;
        strlcpy(s_answer_detail, detail, sizeof(s_answer_detail));
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    wait_detached();
    /* Detached: no request for the old volume can arrive any more. */
    td_answer_free(s_answer_vol);
    free(s_answer_src);
    s_answer_vol = vol;
    s_answer_src = src;
    td_usb_media_t m = vol ? answer_media(want, vol) : (td_usb_media_t){0};
    err = td_usb_set_answer(vol ? &m : NULL);
    if (err != ESP_OK) {  /* a volume USB cannot present (cannot happen for a built one): show none */
        td_usb_set_answer(NULL);
        td_answer_free(s_answer_vol);
        free(s_answer_src);
        s_answer_vol = NULL;
        s_answer_src = NULL;
        vol = NULL;
        want[0] = 0;
    }
    card_end();
    esp_err_t attached = reattach_lun0(detail, n);
    esp_err_t stored = boot_record_save(&s_answer_store, &s_answer_record, want);
    if (attached != ESP_OK) {
        snprintf(detail, n, "answer disk %s; LUN 0 failed, showing builtin", vol ? "shown" : "removed");
    } else if (vol) {
        snprintf(detail, n, "%.40s: shown, %lu bytes%s", want, (unsigned long)td_answer_bytes(vol),
                 stored == ESP_OK ? "" : "; not remembered");
    } else {
        snprintf(detail, n, err == ESP_OK ? "answer disk removed" : "answer disk: USB refused the volume");
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_answer_pending = false;
    strlcpy(s_answer_want, want, sizeof(s_answer_want));
    xSemaphoreGive(s_lock);
    answer_publish_state(want, vol, err != ESP_OK ? err : attached, detail);
    return err != ESP_OK ? err : attached;
}
/* Power-on, after the image: render the remembered set and give it to USB before it starts. A failure keeps the
 * record (the card may be out) and says why. Worker only, before USB starts; skipped once profiles_init gave up
 * waiting, so USB is never touched from the worker after it has started. */
/* Render the remembered set (s_answer_record, as loaded) and give it to USB for its next attach or start, as a power-on
 * does. On success s_answer_vol holds it; on failure nothing is presented, the record is kept and detail says why
 * (err is the reason; ESP_ERR_NOT_FOUND when no set is remembered). Worker only, while USB is detached or not
 * started. */
static esp_err_t answer_present_record(const char *when, char *detail, size_t n)
{
    const char *set = s_answer_record.id;
    td_answer_vol_t *vol = NULL;
    answer_source_t *src = NULL;
    esp_err_t err;
    if (!s_answer_record.known) {
        err = ESP_ERR_INVALID_STATE;
        snprintf(detail, n, "answer record unreadable");
    } else if (!set[0]) {
        err = ESP_ERR_NOT_FOUND;
        snprintf(detail, n, "no answer disk at %s", when);
    } else if (!answer_id_ok(set)) {
        err = ESP_ERR_INVALID_ARG;
        snprintf(detail, n, "answer record: not a set name; kept");
    } else {
        err = answer_build(set, &vol, &src, detail, n);
        if (err == ESP_OK) {
            td_usb_media_t m = answer_media(set, vol);
            err = td_usb_set_answer(&m);
            if (err != ESP_OK) { snprintf(detail, n, "%.40s: USB refused the volume", set); }
        }
        if (err == ESP_OK) {
            s_answer_vol = vol;
            s_answer_src = src;
            snprintf(detail, n, "%.40s: shown at %s", set, when);
        } else {
            td_answer_free(vol);
            free(src);
            card_end();
            char why[96];
            strlcpy(why, detail, sizeof(why));
            snprintf(detail, n, "%.80s; kept", why);
        }
    }
    return err;
}
static void answer_restore(void)
{
    char detail[96] = "";
    esp_err_t err = boot_record_load(&s_answer_store, &s_answer_record);
    const char *set = s_answer_record.id;
    td_answer_vol_t *vol = NULL;
    if (err != ESP_OK) {
        snprintf(detail, sizeof(detail), "answer record unreadable: %s", esp_err_to_name(err));
    } else {
        err = answer_present_record("power-on", detail, sizeof(detail));
        vol = err == ESP_OK ? s_answer_vol : NULL;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool publish = !s_boot_abandoned;
    xSemaphoreGive(s_lock);
    if (!publish) {  /* profiles_init gave up on the worker: undo what this restore presented */
        td_usb_set_answer(NULL);
        td_answer_free(s_answer_vol);
        free(s_answer_src);
        s_answer_vol = NULL;
        s_answer_src = NULL;
        vol = NULL;
        set = "";
        card_end();
        err = ESP_ERR_TIMEOUT;
        strlcpy(detail, "restore took too long; no answer disk, kept", sizeof(detail));
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_answer_want, vol ? set : "", sizeof(s_answer_want));
    xSemaphoreGive(s_lock);
    answer_publish_state(vol ? set : "", vol, err, detail);
}

/* One request for the answer LUN: the volume's bytes, copied files read off the card (td_store keeps the file open
 * between requests while the card stays lent). */
static bool serve_answer(const td_usb_io_t *req)
{
    if (!s_answer_vol || req->write) { return false; }
    uint64_t at = (uint64_t)req->plan.lba * req->plan.unit + req->offset;
    td_store_borrow_card(s_card);
    return td_answer_read(s_answer_vol, at, req->buf, req->len) == 0;
}
#endif
/* The streaming I/O pump: fulfil one USB request straight off the card. Worker only. */
/* As a real drive does, a failed card transfer is tried again before the host hears of it: a transient SD error
 * (a CRC error, a timeout) must not depend on the PC firmware's retry policy. Total retry time is bounded to
 * TD_SD_RETRY_BUDGET_MS (~2 s) with a short fixed backoff and in-place card recovery (td_sd_recover) on the
 * second failure so a stuck card cannot silence the USB host for 5-10 s. Worker only. */
static uint32_t s_card_retries, s_card_failures;  // worker writes; read for `status` (32-bit, single writer)
static uint32_t s_last_down_recover_ms;            // worker: rate-limits re-open after a failed td_sd_recover
static bool s_have_down_recover;
static esp_err_t sd_io(void *ctx, uint64_t lba, void *buf, uint32_t count, bool write)
{
    td_sd_t *card = ctx;
    esp_err_t err = ESP_FAIL;
    uint32_t start_ms = worker_now_ms();
    uint32_t failures = 0;
    /* If an earlier td_sd_recover() left the host down (host_up == false), allow one rate-limited recovery
     * attempt on a new I/O burst instead of permanently wedging the mounted LUN on ESP_ERR_INVALID_STATE.
     * sd_same_card() inside td_sd_recover() still refuses any swapped card. */
    if (card && !td_sd_is_up(card) && (!s_have_down_recover || (uint32_t)(start_ms - s_last_down_recover_ms) >= 1000U)) {
        s_last_down_recover_ms = start_ms;
        s_have_down_recover = true;
        s_card_retries++;
        esp_err_t rec = td_sd_recover(card);
        if (rec != ESP_OK) {
            s_card_failures++;
            return rec;
        }
    }
    for (;;) {
#ifdef TD_RECOVERY_ONLY
        (void)write;  /* the recovery image never mounts, and contains no card write code at all */
        err = td_sd_cardread(card, lba, buf, count);
#else
        err = write ? td_sd_cardwrite(card, lba, buf, count) : td_sd_cardread(card, lba, buf, count);
#endif
        if (err == ESP_OK || err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_STATE) { break; }
        failures++;
        uint32_t elapsed = worker_now_ms() - start_ms;
        td_sd_retry_action_t act = td_sd_retry_decide(failures, elapsed, TD_SD_RETRY_BUDGET_MS, TD_SD_RETRY_ATTEMPTS);
        if (act == TD_SD_RETRY_STOP) { break; }
        s_card_retries++;
        if (act == TD_SD_RETRY_RECOVER) {
            esp_err_t rec = td_sd_recover(card);
            if (rec != ESP_OK) {
                err = rec;
                break;
            }
            if ((uint32_t)(worker_now_ms() - start_ms) >= TD_SD_RETRY_BUDGET_MS) { break; }
        } else {
            vTaskDelay(pdMS_TO_TICKS(TD_SD_RETRY_BACKOFF_MS));
        }
    }
    if (err != ESP_OK) { s_card_failures++; }
    return err;
}
void profiles_card_counts(uint32_t *retries, uint32_t *failures)
{
    *retries = s_card_retries;
    *failures = s_card_failures;
}
static void ra_release(void)
{
    td_readahead_invalidate(&s_ra);
    free(s_ra_buf);
    s_ra_buf = NULL;
    memset(&s_ra, 0, sizeof(s_ra));
}
/* Configure the read-ahead window for the currently mounted read-only streamed LUN 0 image.
 * Allocated only while a read-only streamed image is mounted, and only when at least RA_HEAP_FLOOR_BYTES
 * free internal heap remains after the allocation. Writable images release the buffer. */
static void ra_configure(void)
{
    if (!s_mounted || s_map.writable || s_map.block_size == 0U || s_map.size_bytes == 0U) {
        ra_release();
        return;
    }
    if (!s_ra_buf) {
        size_t free_bytes = heap_caps_get_free_size(MALLOC_CAP_8BIT);
        if (free_bytes >= RA_HEAP_FLOOR_BYTES + RA_WINDOW_BYTES) {
            s_ra_buf = heap_caps_malloc(RA_WINDOW_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        }
    }
    uint32_t blocks = (uint32_t)(s_map.size_bytes / s_map.block_size);
    td_readahead_init(&s_ra, s_ra_buf, s_ra_buf ? RA_WINDOW_BYTES : 0U, 0U, s_map.block_size, blocks);
}
static int32_t ra_medium_read(void *ctx, uint64_t byte_off, void *dst, uint32_t size)
{
    (void)ctx;
    return td_media_transfer(&s_map, byte_off, dst, size, false, sd_io, s_card);
}
/* CD sector synthesis, worker only: the user blocks a chunk covers (with user data in the layout a sector is at
 * least 2048 bytes, so a 4 KiB chunk spans at most three), one encoded sector and its laid-out form, plus a
 * 1-sector cache (last_valid, last_lba, last_layout) in the existing sector buffer so a boundary sector spanning
 * two 4 KiB chunks is read and synthesized once. Allocated only while the drive holds a disc. */
typedef struct {
    uint8_t user[3][TD_CD_USER_BYTES];
    uint8_t frame[TD_CD_FRAME_BYTES];
    uint8_t sector[TD_CD_FRAME_BYTES + 296 + TD_CD_SUB_BYTES];
    bool last_valid;
    uint32_t last_lba;
    td_cd_layout_t last_layout;
} cd_scratch_t;
static cd_scratch_t *s_cd;
static bool cd_scratch(bool want)
{
    if (want && !s_cd) {
        s_cd = heap_caps_malloc(sizeof(*s_cd), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (s_cd) { s_cd->last_valid = false; }
    }
    if (!want) { free(s_cd); s_cd = NULL; }
    return !want || s_cd;
}
static void cd_cache_invalidate(void)
{
    if (s_cd) { s_cd->last_valid = false; }
}
static bool cd_layout_equal(const td_cd_layout_t *a, const td_cd_layout_t *b)
{
    return a->first == b->first && a->last == b->last && a->edc_ecc == b->edc_ecc &&
           a->c2_bytes == b->c2_bytes && a->sub == b->sub && a->bytes == b->bytes;
}
typedef struct { td_span_t span; const uint8_t *direct; } cd_ctx_t;
static const uint8_t *cd_user(void *ctx, uint32_t k)
{
    const cd_ctx_t *c = ctx;
    if (k < c->span.first || k >= c->span.last) { return NULL; }
    size_t idx = (size_t)(k - c->span.first);
    return c->direct ? c->direct + idx * TD_CD_USER_BYTES : s_cd->user[idx];
}
static bool serve_cd(const td_usb_io_t *req)
{
    if (!s_cd || req->plan.unit == 0U || req->plan.unit != req->plan.layout.bytes) { return false; }
    uint64_t off = req->offset;
    uint8_t *out = req->buf;
    uint32_t rem = req->len;

    /* Fast path for a boundary sector spanning the end of the previous chunk and the start of this one:
     * s_cd->sector still holds that synthesized sector for (last_lba, last_layout). */
    if (rem > 0U && s_cd->last_valid && cd_layout_equal(&s_cd->last_layout, &req->plan.layout)) {
        uint32_t first_k = (uint32_t)(off / req->plan.unit);
        if (req->plan.lba + first_k == s_cd->last_lba) {
            uint32_t within = (uint32_t)(off % req->plan.unit);
            uint32_t take = req->plan.unit - within;
            if (take > rem) { take = rem; }
            memcpy(out, s_cd->sector + within, take);
            out += take;
            off += take;
            rem -= take;
        }
    }
    if (rem == 0U) { return true; }

    cd_ctx_t ctx = {.span = td_scsi_stream_span(&req->plan, off, rem), .direct = NULL};
    uint32_t blocks = ctx.span.last - ctx.span.first;
    if (blocks == 0U) { return false; }
    if (req->plan.layout.last > 16U) {  /* the layout carries user data: read it through the read-ahead window */
        if (blocks > 3U) { return false; }
        uint64_t at = (uint64_t)(req->plan.lba + ctx.span.first) * TD_CD_USER_BYTES;
        uint32_t bytes = blocks * TD_CD_USER_BYTES;
        /* Zero-copy fast path: if all needed user sectors already sit inside one cached slot, point straight at it. */
        const uint8_t *peek = td_readahead_peek(&s_ra, 0U, at, bytes);
        if (peek) {
            ctx.direct = peek;
        } else if (td_readahead_read(&s_ra, 0U, at, s_cd->user, bytes, ra_medium_read, NULL) != (int32_t)bytes) {
            s_cd->last_valid = false;
            return false;
        }
    }
    if (!td_scsi_fill_cd(&req->plan, off, out, rem, cd_user, &ctx, s_cd->frame, s_cd->sector)) {
        s_cd->last_valid = false;
        return false;
    }
    /* td_scsi_fill_cd leaves the last synthesized sector (plan.lba + span.last - 1) in s_cd->sector. */
    s_cd->last_lba = req->plan.lba + ctx.span.last - 1U;
    s_cd->last_layout = req->plan.layout;
    s_cd->last_valid = true;
    return true;
}
static bool s_have_stream_io;
static uint32_t s_last_stream_io_ms;
static void serve_io(const td_usb_io_t *req)
{
    /* A request a reset made stale is skipped; it is still reported, which frees the worker's slot. New media
     * are only presented by this same task, so none can start mid-transfer. */
    bool ok = false;
    bool current = td_usb_io_current(req);
    if (current) {
        s_have_stream_io = true;
        s_last_stream_io_ms = worker_now_ms();
    }
#ifndef TD_RECOVERY_ONLY
    if (current && req->source == TD_USB_SOURCE_ANSWER) {
        ok = serve_answer(req);
    } else
#endif
    if (current && s_mounted && req->lun == 0) {
        if (req->plan.cd) {
            ok = serve_cd(req);
        } else if (req->write) {
            /* Writable image: invalidate read-ahead for this LUN (defensive; writable images have no buffer). */
            td_readahead_on_write(&s_ra, req->lun);
            uint64_t at = (uint64_t)req->plan.lba * req->plan.unit + req->offset;
            ok = td_media_transfer(&s_map, at, req->buf, req->len, true, sd_io, s_card) == (int32_t)req->len;
        } else if (s_map.writable) {
            /* Writable image reads bypass the read-only read-ahead window. */
            td_readahead_invalidate(&s_ra);
            uint64_t at = (uint64_t)req->plan.lba * req->plan.unit + req->offset;
            ok = td_media_transfer(&s_map, at, req->buf, req->len, false, sd_io, s_card) == (int32_t)req->len;
        } else {
            uint64_t at = (uint64_t)req->plan.lba * req->plan.unit + req->offset;
            ok = td_readahead_read(&s_ra, req->lun, at, req->buf, req->len, ra_medium_read, NULL) ==
                 (int32_t)req->len;
        }
    }
    if (current) { s_last_stream_io_ms = worker_now_ms(); }
    td_usb_io_done(req, ok);
}
/* Whether a job's end is the last operation's result and detail (`profile`, the screen). A listing or a view is a read,
 * and a file-manager operation answers its own command: those leave what the page shows for a switch as it was. */
static bool job_reports(job_t job)
{
    return job != JOB_IMAGES && job != JOB_ANSWERS && job != JOB_ANSWER_SHOW && job != JOB_SCRIPTS &&
           job != JOB_SCRIPT_READ && job != JOB_FM && job != JOB_FM_SETTLE;
}
#ifndef TD_RECOVERY_ONLY
static esp_err_t reader_on_job(char *detail, size_t n);
static esp_err_t reader_off_job(char *detail, size_t n);
static esp_err_t fm_job(char *detail, size_t n);
static esp_err_t fm_settle_job(char *detail, size_t n);
#endif
static void run_job(job_t job)
{
    esp_err_t err, images_err = ESP_OK;
    char detail[96] = "";
    static td_store_catalog_t catalog;   // worker owns this staging catalog
    static td_image_page_t images;       // worker owns this staging image page
    /* The card allows one session: while one is held (a mounted stream, the answer disk), every job reads through it.
     * A job that switches what it holds manages the session itself (mount_job, answer_apply_job). */
    if (s_card) { td_store_borrow_card(s_card); }
#ifdef TD_PROFILE_SEED
    if (job == JOB_SEED) {
        static td_store_seed_report_t report;  // worker-owned staging; published under s_lock before busy=0
        err = td_store_seed(&report, detail, sizeof(detail));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_seed_report = report;
        s_seed_ran = true;
        xSemaphoreGive(s_lock);
    } else
#endif
    if (job == JOB_INSPECT) {
        char id[32];
        td_store_inspection_t inspected;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        memcpy(id, s_inspect_id, sizeof(id));
        xSemaphoreGive(s_lock);
        err = td_store_inspect(id, &inspected);
        strlcpy(detail, inspected.detail, sizeof(detail));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_inspection = inspected;
        xSemaphoreGive(s_lock);
    } else if (job == JOB_SCAN) {
        /* One scan refreshes both catalogs using a single SDMMC + FatFs mount when no session is open.
         * A card with only images/ (no legacy profiles/) is normal. */
        td_sd_t *temp_card = NULL;
        if (!s_card && td_sd_open(&temp_card, detail, sizeof(detail)) == ESP_OK) {
            td_store_borrow_card(temp_card);
        }
        err = td_store_scan(&catalog);
        images_err = td_store_list_images(NULL, &images);
        if (temp_card) {
            td_store_borrow_card(NULL);
            (void)td_sd_close(temp_card);
        }
        if (err == ESP_ERR_NOT_FOUND) { err = images_err; }
        else if (err == ESP_OK) { err = images_err; }
        snprintf(detail, sizeof(detail), "%.40s; %.48s", catalog.detail, images.detail);
    } else if (job == JOB_IMAGES) {
        char after[TD_IMAGE_ID_MAX];
        xSemaphoreTake(s_lock, portMAX_DELAY);
        memcpy(after, s_images_after, sizeof(after));
        xSemaphoreGive(s_lock);
        err = images_err = td_store_list_images(after, &images);
    } else if (job == JOB_MOUNT) {
        err = mount_job(detail, sizeof(detail));
    } else if (job == JOB_UMOUNT) {
        err = umount_job(detail, sizeof(detail));
    } else if (job == JOB_ACTIVATE) {
        err = activate_job(detail, sizeof(detail));
    } else if (job == JOB_BOOT_CLEAR) {
        err = boot_clear_job(detail, sizeof(detail));
    } else if (job == JOB_BOOT_RELEASE) {
        boot_release_job(detail, sizeof(detail));
        err = ESP_OK;
    } else if (job == JOB_TOOLS) {
        err = tools_job(detail, sizeof(detail));
#ifndef TD_RECOVERY_ONLY
    } else if (job == JOB_ANSWERS || job == JOB_SCRIPTS) {
        err = listing_job(job, detail, sizeof(detail));
    } else if (job == JOB_SCRIPT_READ) {
        err = script_read_job(detail, sizeof(detail));
    } else if (job == JOB_ANSWER_SHOW) {
        err = answer_show_job(detail, sizeof(detail));
    } else if (job == JOB_ANSWER_SET) {
        err = answer_set_job(detail, sizeof(detail));
    } else if (job == JOB_ANSWER_APPLY) {
        err = answer_apply_job(detail, sizeof(detail));
    } else if (job == JOB_READER_ON) {
        err = reader_on_job(detail, sizeof(detail));
    } else if (job == JOB_READER_OFF) {
        err = reader_off_job(detail, sizeof(detail));
    } else if (job == JOB_FM) {
        err = fm_job(detail, sizeof(detail));
    } else if (job == JOB_FM_SETTLE) {
        err = fm_settle_job(detail, sizeof(detail));
#endif
    } else {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        td_store_entry_t entry = s_state.selected;
        xSemaphoreGive(s_lock);
        err = td_store_verify(&entry, detail, sizeof(detail));
    }
    card_end();  /* the session stays (lent) only while something presented reads it */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (job == JOB_SCAN || job == JOB_IMAGES) {
        if (job == JOB_SCAN) {
            s_state.catalog = catalog;
            s_scan_done = true;
        }
        s_images = images;
        s_images_result = images_err;
    } else if (job == JOB_VERIFY && err == ESP_OK) {
        s_state.prepared = true;
    }
    if (job_reports(job)) {
        s_state.result = err;
        strlcpy(s_state.detail, detail, sizeof(s_state.detail));
    }
    s_state.busy = false;
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_job_done);
}
/* Power-on: restore the remembered image before USB starts, so a PC's firmware finds it at once. Worker only;
 * USB is not running yet, so no request can arrive. Everything it decides goes to s_boot* under s_lock; it never
 * writes into its caller's memory, so a caller that stopped waiting is safe (the restore is undone instead). */
#ifndef TD_RECOVERY_ONLY
/* Map the remembered power-on image (s_record, as loaded, with an id) for LUN 0, as a power-on does: on success s_map,
 * s_mounted, s_mounted_id and s_card hold it and *m is its media; on failure whatever this opened is closed again,
 * nothing is mounted and detail says why. Nothing may be mounted when it runs (power-on, or the end of reader mode
 * behind a detach); a card session already open is used. Worker only. */
static esp_err_t map_remembered(td_usb_media_t *m, char *detail, size_t n)
{
    const char *id = s_record.id;
    bool opened = !s_card;
    td_sd_t *card = s_card;
    td_extent_map_t *map = &s_map;  /* nothing is mounted: map straight into it (no second static map) */
    esp_err_t err = opened ? td_sd_open(&card, detail, n) : ESP_OK;
    if (err == ESP_OK) {
        td_store_borrow_card(card);
        err = td_store_map_image(id, map, detail, n);
        td_store_borrow_card(NULL);
    }
    if (err == ESP_OK) {
        map->writable = false;  /* only read-only images are remembered; never writable at power-on */
        *m = (td_usb_media_t){.stream = true, .cdrom = map->cdrom, .block_size = map->block_size,
                              .disc = map->disc, .block_count = (uint32_t)(map->size_bytes / map->block_size)};
        strlcpy(m->id, id, sizeof(m->id));
        if (!td_usb_media_valid(m)) {  /* e.g. a sidecar asks for a CD the image no longer fits */
            err = ESP_ERR_INVALID_SIZE;
            snprintf(detail, n, "%.40s: not a disc or disk USB can present", id);
        } else if (map->cdrom && !cd_scratch(true)) {
            err = ESP_ERR_NO_MEM;
            snprintf(detail, n, "%.40s: no memory for the drive", id);
        }
    }
    if (err == ESP_OK) {
        s_card = card;
        s_mounted = true;
        strlcpy(s_mounted_id, id, sizeof(s_mounted_id));
        cd_cache_invalidate();
        ra_configure();
    } else {
        if (opened && card) { td_sd_close(card); }
        memset(&s_map, 0, sizeof(s_map));
        cd_scratch(false);
    }
    return err;
}
#endif
static void boot_restore(void)
{
    esp_err_t err = ESP_ERR_NOT_SUPPORTED, read = ESP_OK;  /* the recovery image never restores one */
    char detail[96] = "recovery image: the built-in disk only";
    td_usb_media_t m = {0};
#ifndef TD_RECOVERY_ONLY
    err = read = boot_record_load(&s_store, &s_record);
    const char *id = s_record.id;
    if (err != ESP_OK) {
        snprintf(detail, sizeof(detail), "boot record unreadable: %s", esp_err_to_name(err));
    } else if (!id[0]) {
        err = ESP_ERR_NOT_FOUND;
        strlcpy(detail, "no power-on image: the built-in disk", sizeof(detail));
    } else if ((err = map_remembered(&m, detail, sizeof(detail))) == ESP_OK) {
        snprintf(detail, sizeof(detail), "%.40s: mounted %s ro at power-on", id, medium_name(&s_map));
    } else {
        char why[96];
        strlcpy(why, detail, sizeof(why));
        snprintf(detail, sizeof(detail), "%.70s; built-in disk, kept", why);  /* the card may just be out */
    }
    answer_restore();  /* then the answer disk, through the image's session if there is one */
    card_end();
#endif
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool publish = !s_boot_abandoned;
    s_boot_have = publish && err == ESP_OK;
    s_boot_media = m;
    strlcpy(s_boot.next, s_record.id, sizeof(s_boot.next));
    s_boot.next_known = s_record.known;
    if (s_boot_have) { strlcpy(s_boot.restored, m.id, sizeof(s_boot.restored)); }
    s_boot.result = publish ? err : ESP_ERR_TIMEOUT;
    s_boot.store = read;
    strlcpy(s_boot.detail, publish ? detail : "restore took too long; built-in disk", sizeof(s_boot.detail));
    xSemaphoreGive(s_lock);
    if (!publish && err == ESP_OK) { release_mount(); }
    xSemaphoreGive(s_boot_done);
}
/* USB refused the restored image after all (main.c starts the built-in disk instead): end that session. */
static void boot_release_job(char *detail, size_t n)
{
    release_mount();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_boot.restored[0] = 0;
    snprintf(s_boot.detail, sizeof(s_boot.detail), "USB refused %.40s (%s); built-in disk, kept", s_boot.next,
             esp_err_to_name(s_boot.result));
    strlcpy(detail, s_boot.detail, n);
    xSemaphoreGive(s_lock);
}
/* LUN 0 in reader mode: the whole card through s_map (a map of the whole card, td_extents_whole_card). */
static td_usb_media_t reader_media(void)
{
    td_usb_media_t m = {.stream = true, .reader = true, .writable = s_map.writable, .block_size = 512,
                        .block_count = (uint32_t)(s_map.size_bytes / 512U)};
    strlcpy(m.id, READER_ID, sizeof(m.id));
    return m;
}
#ifndef TD_RECOVERY_ONLY
static void reader_publish(profiles_reader_mode_t mode, esp_err_t result, const char *detail)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (mode != s_reader) { s_reader_epoch++; }  /* what any link knew of the card's folders is stale from here */
    s_reader = mode;
    s_reader_result = result;
    strlcpy(s_reader_detail, detail, sizeof(s_reader_detail));
    xSemaphoreGive(s_lock);
}
/* Behind a detach: present what a power-on presents (the remembered image on LUN 0, else the built-in disk; the
 * remembered answer set; the tools disk as set) and attach, so USB is never left detached. Nothing may be mounted. The
 * power-on record is neither read again nor changed. Returns how LUN 0 went. Worker only. */
static esp_err_t restore_presentation(char *detail, size_t n)
{
    td_usb_media_t m = {0};
    char why[96] = "";
    esp_err_t err = s_record.known && s_record.id[0] ? map_remembered(&m, why, sizeof(why)) : ESP_ERR_NOT_FOUND;
    char answer_detail[96];
    td_answer_free(s_answer_vol);  /* none is left by the callers; whatever there is gives way to the remembered set */
    free(s_answer_src);
    s_answer_vol = NULL;
    s_answer_src = NULL;
    td_usb_set_answer(NULL);
    esp_err_t answered = answer_present_record("the end of reader mode", answer_detail, sizeof(answer_detail));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_answer_pending) {  /* a request still waiting stays: it is applied once the computer holds nothing */
        strlcpy(s_answer_want, answered == ESP_OK ? s_answer_record.id : "", sizeof(s_answer_want));
    }
    s_tools_pending = false;  /* tools_configure presents the setting as it is now */
    xSemaphoreGive(s_lock);
    answer_publish_state(answered == ESP_OK ? s_answer_record.id : "", s_answer_vol, answered, answer_detail);
    tools_configure(NULL);
    if (err == ESP_OK) {
        err = td_usb_stage(0, &m);
        if (err == ESP_OK) { err = td_usb_stage(1, NULL); }
        if (err == ESP_OK) { err = td_usb_attach(); }
        if (err == ESP_OK) {
            snprintf(detail, n, "%.40s: mounted %s ro, as at power-on", s_mounted_id, medium_name(&s_map));
            return ESP_OK;
        }
        snprintf(why, sizeof(why), "%.40s: USB refused it (%s)", s_record.id, esp_err_to_name(err));
    }
    release_mount();
    td_store_entry_t builtin;
    builtin_entry(&builtin);
    char scratch[96];
    attach_entry(&builtin, scratch, sizeof(scratch));  /* flash image: cannot fail while detached */
    s_active = builtin;
    if (err == ESP_ERR_NOT_FOUND) { snprintf(detail, n, "the built-in disk, as at power-on"); return ESP_OK; }
    snprintf(detail, n, "%.70s; built-in disk", why);
    return err;
}
/* Enter reader mode (profiles.h). */
static esp_err_t reader_on_job(char *detail, size_t n)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool rw = s_reader_arg_rw;
    xSemaphoreGive(s_lock);
    if (s_reader != PROFILES_READER_OFF) {
        snprintf(detail, n, "reader mode is on already: eject the card on the computer first");
        return ESP_ERR_INVALID_STATE;
    }
    if (host_holds_media()) {
        snprintf(detail, n, HELD_ALL);
        return ESP_ERR_INVALID_STATE;
    }
    bool opened = !s_card;
    td_sd_t *card = s_card;
    esp_err_t err = opened ? td_sd_open(&card, detail, n) : ESP_OK;
    if (err != ESP_OK) { return err; }
    uint64_t sectors = td_sd_sector_count(card);
    if (!sectors || sectors > UINT32_MAX) {  /* READ CAPACITY(10) counts blocks in 32 bits (SBC-3) */
        if (opened) { td_sd_close(card); }
        snprintf(detail, n, "a card of %llu sectors cannot be presented", (unsigned long long)sectors);
        return ESP_ERR_NOT_SUPPORTED;
    }
    err = td_usb_detach();  /* still refused if the computer mounted a disk meanwhile */
    if (err != ESP_OK) {
        if (opened) { td_sd_close(card); }
        snprintf(detail, n, host_holds_media() ? HELD_ALL : "USB is busy; try again");
        return err;
    }
    wait_detached();
    /* Detached: nothing presented can ask for the card any more. From here the computer is to own it, so nothing of the
     * dongle's stays on it: the file manager's session ends, the file system is unmounted, the image and the answer disk
     * are let go (their records stay: the end of reader mode presents them again). */
    td_fm_forget();
    s_fm_active = false;
    fm_drop_data();
    td_store_borrow_card(NULL);
    s_mounted = false;
    s_mounted_id[0] = 0;
    ra_release();
    cd_scratch(false);
    td_usb_set_answer(NULL);
    td_answer_free(s_answer_vol);
    free(s_answer_src);
    s_answer_vol = NULL;
    s_answer_src = NULL;
    answer_publish_state("", NULL, ESP_OK, "answer disk: not shown while the card is a reader");
    td_usb_set_tools(NULL);  /* for this session only: the setting stays */
    s_card = card;
    td_extents_whole_card(&s_map, sectors, rw);
    s_map.writable = rw;  /* writes reach the card only through a writable map (td_extents_step) */
    td_usb_media_t m = reader_media();
    err = td_usb_stage(0, &m);
    if (err == ESP_OK) { err = td_usb_stage(1, NULL); }
    if (err == ESP_OK) { err = td_usb_attach(); }
    if (err != ESP_OK) {
        memset(&s_map, 0, sizeof(s_map));
        char why[96];
        restore_presentation(why, sizeof(why));
        card_end();
        snprintf(detail, n, "USB refused the reader (%s); %.48s", esp_err_to_name(err), why);
        reader_publish(PROFILES_READER_OFF, err, detail);
        return err;
    }
    s_mounted = true;  /* the I/O pump serves LUN 0 through s_map */
    strlcpy(s_mounted_id, READER_ID, sizeof(s_mounted_id));
    ra_configure();    /* a read-only reader reads ahead as a read-only image does */
    snprintf(detail, n, "reader mode %s: the card is the computer's until it ejects it", rw ? "rw" : "ro");
    reader_publish(rw ? PROFILES_READER_RW : PROFILES_READER_RO, ESP_OK, detail);
    return ESP_OK;
}
/* Leave reader mode: by itself once the computer ejected the card, or asked for while it holds nothing. */
static esp_err_t reader_off_job(char *detail, size_t n)
{
    if (s_reader == PROFILES_READER_OFF) {
        snprintf(detail, n, "reader mode is off");
        return ESP_OK;
    }
    esp_err_t err = host_holds_media() ? ESP_ERR_INVALID_STATE : td_usb_detach();
    if (err != ESP_OK) {
        snprintf(detail, n, host_holds_media() ? HELD_ALL : "USB is busy; try again");
        return err;
    }
    wait_detached();
    s_mounted = false;
    s_mounted_id[0] = 0;
    memset(&s_map, 0, sizeof(s_map));
    ra_release();
    reader_publish(PROFILES_READER_OFF, ESP_OK, "reader mode off");  /* before restoring: the record may change again */
    td_store_borrow_card(NULL);  /* the computer may have changed anything: no file-system state survives */
    err = restore_presentation(detail, n);
    card_end();
    /* Read the card afresh: the catalogs the dongle listed before may be stale. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_scan_done = false;
    memset(&s_images, 0, sizeof(s_images));
    s_images_result = ESP_ERR_INVALID_STATE;
    xSemaphoreGive(s_lock);
    s_rescan = true;  /* the worker scans once it is free, image presented or not (a background job: it yields) */
    char text[96];
    snprintf(text, sizeof(text), "reader mode off; %.70s", detail);
    reader_publish(PROFILES_READER_OFF, err, text);
    strlcpy(detail, text, n);
    return err;
}

/* The presented files the file manager may not change (td_fm.h): the mounted image (a legacy package: its directory),
 * the presented answer set and one that waits to be presented. paths holds the strings items point into. */
static unsigned fm_locks(td_fm_lock_t *items, char (*paths)[FM_PATH_MAX])
{
    unsigned n = 0;
    if (s_mounted && s_reader == PROFILES_READER_OFF) {
        bool package = !strncmp(s_mounted_id, "profile:", 8);
        snprintf(paths[n], FM_PATH_MAX, package ? "profiles/%s" : "images/%s", s_mounted_id + (package ? 8 : 0));
        items[n] = (td_fm_lock_t){paths[n], package, TD_FM_WHY_MOUNTED, s_map.writable};
        n++;
    }
    char shown[ANSWER_ID_MAX], want[ANSWER_ID_MAX];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(shown, s_answer_shown, sizeof(shown));
    strlcpy(want, s_answer_want, sizeof(want));
    xSemaphoreGive(s_lock);
    if (shown[0]) {
        snprintf(paths[n], FM_PATH_MAX, "answers/%s", shown);
        items[n] = (td_fm_lock_t){paths[n], true, TD_FM_WHY_ANSWER, false};
        n++;
    }
    if (want[0] && strcmp(want, shown)) {
        snprintf(paths[n], FM_PATH_MAX, "answers/%s", want);
        items[n] = (td_fm_lock_t){paths[n], true, TD_FM_WHY_ANSWER, false};
        n++;
    }
    return n;
}
/* One file-manager operation (s_fm_req into s_fm_res), inside the write window of td_fm_job_begin/end. The card stays
 * open after it (card_held) until the session settles. */
static esp_err_t fm_job(char *detail, size_t n)
{
    const profiles_fm_req_t *q = &s_fm_req;
    profiles_fm_res_t *r = &s_fm_res;
    fm_drop_data();
    memset(r, 0, sizeof(*r));
    s_fm_last_ms = worker_now_ms();
    esp_err_t err = ESP_OK;
    if (s_reader != PROFILES_READER_OFF) {
        r->why = TD_FM_WHY_READER;
        err = td_fm_why_err(r->why);
    } else if (!s_card && (err = td_sd_open(&s_card, detail, n)) != ESP_OK) {
        s_card = NULL;
        r->why = TD_FM_WHY_NOCARD;
    }
    if (err == ESP_OK) {
        td_store_borrow_card(s_card);
        s_fm_active = true;
        err = td_fm_job_begin(&r->why);
    }
    if (err == ESP_OK) {
        td_fm_lock_t items[3];
        char paths[3][FM_PATH_MAX];
        td_fm_locks_t locks = {items, fm_locks(items, paths)};
        switch (q->op) {
        case PROFILES_FM_CD:
            err = td_fm_stat(q->path, &r->entry, &r->why);
            if (err == ESP_OK && r->entry.kind != TD_FM_KIND_DIR) {
                r->why = TD_FM_WHY_PATH;
                err = td_fm_why_err(r->why);
            }
            break;
        case PROFILES_FM_LS: err = td_fm_list(q->path, q->after, q->all, &locks, &r->page, &r->why); break;
        case PROFILES_FM_STAT: err = td_fm_stat(q->path, &r->entry, &r->why); break;
        case PROFILES_FM_MKDIR: err = td_fm_mkdir(q->path, &locks, &r->why); break;
        case PROFILES_FM_RM: err = td_fm_remove(q->path, &locks, &r->why, &r->hidden_left); break;
        case PROFILES_FM_MV: err = td_fm_rename(q->path, q->path2, &locks, &r->why); break;
        case PROFILES_FM_UP:
            r->size = q->size;
            err = td_fm_up_begin(q->path, q->size, q->id8, q->replace, &locks, &r->handle, &r->have, &r->verified,
                                 &r->why);
            break;
        case PROFILES_FM_PUT: err = td_fm_up_put(q->handle, q->off, q->data, q->data_len, &r->have, &r->why); break;
        case PROFILES_FM_COMMIT:
            err = td_fm_up_commit(q->handle, q->sha256, q->mtime, FM_BUDGET_MS, &locks, &r->hashed, &r->size, &r->done,
                                  &r->why);
            break;
        case PROFILES_FM_ABORT: err = td_fm_up_abort(q->path, &r->removed, &r->why); break;
        case PROFILES_FM_GET: {
            uint8_t *buf = malloc(q->len);
            if (!buf) {
                r->why = TD_FM_WHY_BUSY;
                err = ESP_ERR_NO_MEM;
                break;
            }
            err = td_fm_read(q->path, q->off, buf, q->len, &r->got, &r->size, &r->id, &locks, &r->why);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_fm_get_buf = buf;  /* the command task takes it with profiles_fm_take_data */
            xSemaphoreGive(s_lock);
            break;
        }
        case PROFILES_FM_SUM:
            err = td_fm_sum(q->path, FM_BUDGET_MS, &locks, &r->hashed, &r->size, &r->done, r->sha256, &r->id, &r->why);
            break;
        case PROFILES_FM_DF:
            err = td_fm_df(FM_BUDGET_MS, &r->free_bytes, &r->total_bytes, &r->pct, &r->done, &r->why);
            break;
        case PROFILES_FM_CLOSE: err = td_fm_settle(); break;
        }
        td_fm_job_end();
        if (q->op == PROFILES_FM_CLOSE) { s_fm_active = false; }
    }
    if (err != ESP_OK && r->why == TD_FM_WHY_NONE) { r->why = TD_FM_WHY_IO; }
    if (err == ESP_OK) { r->why = TD_FM_WHY_NONE; }
    r->err = err;
    s_fm_last_ms = worker_now_ms();  /* the idle settle counts from the end of the last command's card work */
    snprintf(detail, n, "fm: %s", err == ESP_OK ? "ok" : td_fm_why_key(r->why));
    return err;
}
/* The session settles: the upload file is closed (kept for a resume), the dirty flags this session set are cleared,
 * and the card is let go unless something presented reads it. */
static esp_err_t fm_settle_job(char *detail, size_t n)
{
    fm_drop_data();
    if (!s_fm_active || !s_card) {
        s_fm_active = false;
        snprintf(detail, n, "fm: settled");
        return ESP_OK;
    }
    td_store_borrow_card(s_card);
    td_fm_why_t why = TD_FM_WHY_NONE;
    esp_err_t err = td_fm_job_begin(&why);
    if (err == ESP_OK) {
        err = td_fm_settle();
        td_fm_job_end();
    }
    s_fm_active = false;
    snprintf(detail, n, "fm: settled (%s)", esp_err_to_name(err));
    return err;
}
#endif
static void worker(void *unused)
{
    (void)unused;
    td_usb_set_io_task(xTaskGetCurrentTaskHandle());
    boot_restore();
    uint32_t boot_ms = worker_now_ms();
    uint32_t last_housekeep_ms = boot_ms;
    bool deferred_valid = false;
    queued_job_t deferred = {0};
    for (;;) {
        uint32_t now = worker_now_ms();
        uint32_t wait_ms = s_mounted ? 50U : 1000U;
        if (deferred_valid) {
            uint32_t rem = td_worker_job_wait_ms(td_worker_job_urgency(deferred.job), s_have_stream_io,
                                                 s_last_stream_io_ms, deferred.queued_ms, now,
                                                 TD_WORKER_QUIET_MS, TD_WORKER_MAX_DEFER_MS);
            if (rem < wait_ms) { wait_ms = rem; }
        }
        td_usb_io_t req;
        /* Block on the task notification: a streaming request or a freshly queued job wakes us at once; the
         * timeout bounds an idle wait or a deferred background job's quiet/starvation deadline. One request is
         * served per pass, and the queue is checked on every pass, so a continuous host read stream can never
         * hold a deferred job past its TD_WORKER_MAX_DEFER_MS bound. */
        bool did_io = td_usb_io_wait(&req, wait_ms);
        if (did_io) {
            serve_io(&req);
            /* While Core 0 transmits the chunk we just handed back, fill the idle 8 KiB read-ahead slot if
             * sequential reads are active and no next USB request is already queued. */
            if (s_mounted && !s_map.writable && !req.write && req.lun == 0U &&
                req.source == TD_USB_SOURCE_CARD && !td_usb_io_pending()) {
                uint64_t fill_off = 0U;
                uint32_t fill_len = 0U;
                uint8_t *slot_buf = NULL;
                uint8_t slot_idx = 0U;
                if (td_readahead_prefetch_plan(&s_ra, 0U, &fill_off, &fill_len, &slot_buf, &slot_idx)) {
                    td_readahead_prefetch_abort(&s_ra, slot_idx);
                    if (ra_medium_read(NULL, fill_off, slot_buf, fill_len) == (int32_t)fill_len) {
                        td_readahead_prefetch_commit(&s_ra, slot_idx, fill_off, fill_len);
                    }
                }
            }
        }
        /* Check the queue on every wake: urgent jobs run immediately; background jobs wait for a 200 ms quiet
         * window after streamed reads (bounded at 2 s) so listings/scans do not stall an active 64-128 KiB READ. */
        if (!deferred_valid) {
            queued_job_t incoming;
            if (xQueueReceive(s_jobs, &incoming, 0) == pdTRUE) {
                deferred = incoming;
                deferred_valid = true;
            }
        }
        if (deferred_valid) {
            now = worker_now_ms();
            if (td_worker_job_ready(td_worker_job_urgency(deferred.job), s_have_stream_io,
                                    s_last_stream_io_ms, deferred.queued_ms, now,
                                    TD_WORKER_QUIET_MS, TD_WORKER_MAX_DEFER_MS)) {
                job_t run = deferred.job;
                deferred_valid = false;
                run_job(run);
            }
        }
        /* During continuous back-to-back streaming, throttle non-urgent housekeeping (USB status mirror copy,
         * trace-save timer check, pending tools/answer/lazy-scan flags) to once per 25 ms; run immediately on
         * any idle wake. */
        now = worker_now_ms();
        if (did_io && (uint32_t)(now - last_housekeep_ms) < 25U) {
            continue;
        }
        last_housekeep_ms = now;
        /* Track host eject / tray open on LUN 0 to invalidate any cached read-ahead or CD boundary sector. */
        if (s_mounted) {
            td_usb_status_t usb;
            td_usb_status(&usb);
            if (usb.lun[0].ejected || (usb.lun[0].cdrom && usb.lun[0].tray_open)) {
                td_readahead_on_eject(&s_ra, 0U);
                cd_cache_invalidate();
            }
        }
        trace_store_poll(s_mounted ? s_mounted_id : s_active.id);  /* a snapshot, once quiet after an anomaly */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool reader = s_reader != PROFILES_READER_OFF;
        bool apply = s_tools_pending && !s_state.busy && !reader;  /* reader mode: applied when it ends */
#ifndef TD_RECOVERY_ONLY
        bool apply_answer = !apply && s_answer_pending && !s_state.busy && !reader;
        bool scan_done = s_scan_done || reader;  /* the computer owns the card: no scan */
#else
        bool apply_answer = false;
        bool scan_done = true;
#endif
        bool busy = s_state.busy;
        xSemaphoreGive(s_lock);
#ifndef TD_RECOVERY_ONLY
        if (reader && !busy && !deferred_valid) {
            /* The computer ejected the card (START STOP UNIT with LoEj; the reader is the only LUN): reader mode ends by
             * itself, and the dongle presents what it presents at power-on. Only once USB really presents the reader
             * (the attach is done: no stale state of the disks before it), and a failed try waits a second. */
            td_usb_status_t usb;
            td_usb_status(&usb);
            uint32_t now_leave = worker_now_ms();
            if (!usb.publishing && usb.lun[0].active && usb.lun[0].reader && usb.mounted && usb.ejected &&
                (uint32_t)(now_leave - s_reader_leave_ms) >= 1000U) {
                s_reader_leave_ms = now_leave;
                start_job(JOB_READER_OFF);
            }
        } else if (s_rescan && !busy && !deferred_valid) {
            s_rescan = false;  /* after reader mode: the computer may have changed anything on the card */
            start_job(JOB_SCAN);
        } else if (s_fm_active && !busy && !deferred_valid &&
                   (uint32_t)(worker_now_ms() - s_fm_last_ms) >= PROFILES_FM_SETTLE_MS) {
            start_job(JOB_FM_SETTLE);  /* no file-manager command for a while: settle the session */
        } else
#endif
        if ((apply || apply_answer) && !host_holds_media()) {
            start_job(apply ? JOB_TOOLS : JOB_ANSWER_APPLY);
        }
#ifndef TD_RECOVERY_ONLY
        /* Lazy boot scan rule: instead of scanning unconditionally at boot (which mounts FatFs twice and walks
         * /tdongle/profiles and /tdongle/images on Core 1 while UEFI/OS may already be reading LUN 0), run the
         * initial scan once when no streamed image is mounted, the worker is idle, and the USB bus has been quiet
         * for TD_LAZY_SCAN_IDLE_MS (3 s); explicit commands (`scan`, `images`, `answers`, `scripts`, `select`)
         * read fresh or trigger a scan directly when needed. */
        else if (!deferred_valid && !trace_store_cmd_open()) {
            uint32_t now_scan = worker_now_ms();
            uint32_t last_bus_ms = trace_store_last_ms();
            bool have_bus = s_have_stream_io || (last_bus_ms != 0U);
            uint32_t ref_io_ms = last_bus_ms;
            if (s_have_stream_io &&
                (last_bus_ms == 0U || (uint32_t)(now_scan - s_last_stream_io_ms) < (uint32_t)(now_scan - last_bus_ms))) {
                ref_io_ms = s_last_stream_io_ms;
            }
            if (td_worker_lazy_scan_due(scan_done, s_mounted, busy, have_bus,
                                        boot_ms, ref_io_ms, now_scan, TD_LAZY_SCAN_IDLE_MS)) {
                start_job(JOB_SCAN);
            }
        }
#else
        (void)scan_done;
        (void)busy;
        (void)boot_ms;
#endif
    }
}
esp_err_t profiles_init(td_usb_media_t *boot_lun0, bool *have_boot_lun0)
{
    *have_boot_lun0 = false;
    s_lock = xSemaphoreCreateMutex();
    s_jobs = xQueueCreate(1, sizeof(queued_job_t));
    s_boot_done = xSemaphoreCreateBinary();
    s_job_done = xSemaphoreCreateBinary();
    if (!s_lock || !s_jobs || !s_boot_done || !s_job_done) { return ESP_ERR_NO_MEM; }
    builtin_entry(&s_state.selected);
    builtin_entry(&s_active);
    s_state.prepared = true;
    s_state.result = ESP_OK;
#ifndef TD_RECOVERY_ONLY
    nvs_handle_t nvs;
    uint8_t shown = 1;
    if (nvs_open("tdongle", NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "tools", &shown);
        nvs_close(nvs);
    }
    s_tools_setting = shown != 0;
#endif
    tools_configure(NULL);  /* before USB starts: the first enumeration already shows it or not */
    /* FatFs's own card reads and writes (catalogs, the file manager) go through the same retrying sd_io as streamed
     * transfers: a transient card error is tried again before it fails an operation (td_store passes its card). */
    td_store_set_io(sd_io, NULL);
    /* Priority 5 on Core 1: above td_ble_tx (4), td_hid (4), td_sd (3) and app_main (1), while staying below
     * td_usb (6, Core 0) and NimBLE host/controller (configMAX_PRIORITIES - 4 = 21). That keeps USB mass-storage
     * streaming reads responsive even while BLE reply traffic or HID typing runs on Core 1, without delaying
     * Bluetooth radio timing. */
    if (xTaskCreatePinnedToCore(worker, "td_profiles", 16384, NULL, 5, &s_worker, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    /* Card open and mapping run under the SD driver's own timeouts, so this normally ends well within a
     * second; the bound is a backstop. Past it the worker undoes the restore and USB starts with the built-in
     * disk rather than waiting on. */
    bool finished = xSemaphoreTake(s_boot_done, pdMS_TO_TICKS(15000)) == pdTRUE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (finished && s_boot_have) {
        *boot_lun0 = s_boot_media;
        *have_boot_lun0 = true;
    } else if (!finished) {
        s_boot_abandoned = true;
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}
void profiles_reader(profiles_reader_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->mode = s_reader;
    out->result = s_reader_result;
    out->epoch = s_reader_epoch;
    strlcpy(out->detail, s_reader_detail, sizeof(out->detail));
    xSemaphoreGive(s_lock);
}
void profiles_boot(profiles_boot_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_boot;
    xSemaphoreGive(s_lock);
}
/* While reader mode lasts the computer owns the card: no job may read it through its file system (the attribute
 * table of td_readahead.h) or switch LUN 0. Called with s_lock held. */
static bool reader_refuses(job_t job)
{
    /* The settle touches the card only while a session is open, and entering reader mode ends any session. */
    if (s_reader == PROFILES_READER_OFF || job == JOB_READER_OFF || job == JOB_FM_SETTLE) { return false; }
    return td_worker_job_uses_card_fs(job) || job == JOB_READER_ON || job == JOB_ACTIVATE || job == JOB_MOUNT ||
           job == JOB_UMOUNT;
}
/* Enqueue a job and wake the worker (which is blocked on its task notification). busy was already set. */
static esp_err_t queue_job(job_t job)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool refused = reader_refuses(job);
    if (refused) {
        s_state.busy = false;
        if (job_reports(job)) {  /* a read answers its own command: the page's switch result stays */
            s_state.result = ESP_ERR_INVALID_STATE;
            strlcpy(s_state.detail, PROFILES_READER_REFUSAL, sizeof(s_state.detail));
        }
    }
    xSemaphoreGive(s_lock);
    if (refused) {
        xSemaphoreGive(s_job_done);
        return ESP_ERR_INVALID_STATE;
    }
    queued_job_t item = {.job = job, .queued_ms = worker_now_ms()};
    if (xQueueSend(s_jobs, &item, 0) == pdTRUE) {
        xTaskNotifyGive(s_worker);
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_state.busy = false;
    s_state.result = ESP_ERR_TIMEOUT;
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_job_done);
    return ESP_ERR_TIMEOUT;
}
esp_err_t profiles_wait(uint32_t timeout_ms)
{
    TickType_t start = xTaskGetTickCount(), limit = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool busy = s_state.busy;
        xSemaphoreGive(s_lock);
        if (!busy) { return ESP_OK; }
        TickType_t gone = xTaskGetTickCount() - start;
        if (gone >= limit) { return ESP_ERR_TIMEOUT; }
        /* A give left over from an earlier job only wakes this loop once more: busy decides. */
        xSemaphoreTake(s_job_done, limit - gone);
    }
}
static esp_err_t start_job(job_t job)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    s_state.busy = true;
    s_state.detail[0] = 0;
    xSemaphoreGive(s_lock);
    return queue_job(job);
}
esp_err_t profiles_scan(void) { return start_job(JOB_SCAN); }
esp_err_t profiles_boot_clear(void) { return start_job(JOB_BOOT_CLEAR); }
esp_err_t profiles_tools(bool on)
{
#ifdef TD_RECOVERY_ONLY
    (void)on;
    return ESP_ERR_NOT_SUPPORTED;
#else
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("tdongle", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, "tools", on ? 1 : 0);
        if (err == ESP_OK) { err = nvs_commit(nvs); }
        nvs_close(nvs);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_tools_setting = on;
    if (!on) { s_tools_session = false; }  /* hiding it is meant for the next computer */
    s_tools_pending = true;
    xSemaphoreGive(s_lock);
    start_job(JOB_TOOLS);  /* if the worker is busy, it applies the change when it is free */
    return err;
#endif
}
void profiles_tools_session(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool change = !s_tools_session && !s_tools_setting;
    s_tools_session = true;
    if (change) { s_tools_pending = true; }
    xSemaphoreGive(s_lock);
    if (change) { start_job(JOB_TOOLS); }
}
void profiles_tools_state(profiles_tools_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->setting = s_tools_setting;
    out->session = s_tools_session;
    out->pending = s_tools_pending;
    xSemaphoreGive(s_lock);
    out->shown = usb_shows(true);
}
void profiles_boot_refused(esp_err_t why)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_boot.result = why;
    xSemaphoreGive(s_lock);
    start_job(JOB_BOOT_RELEASE);
}
esp_err_t profiles_images(const char *after)
{
    if (!after || strlen(after) >= sizeof(s_images_after)) { return ESP_ERR_INVALID_ARG; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    s_state.busy = true;
    strlcpy(s_images_after, after, sizeof(s_images_after));
    xSemaphoreGive(s_lock);
    return queue_job(JOB_IMAGES);
}
esp_err_t profiles_select(const char *id)
{
    if (!id || !id[0]) { return ESP_ERR_INVALID_ARG; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    if (!s_scan_done && strcmp(id, "builtin")) {
        /* The catalog is read on first need (no boot scan): read it now and let the caller select again. */
        xSemaphoreGive(s_lock);
        start_job(JOB_SCAN);
        return ESP_ERR_INVALID_STATE;
    }
    td_store_entry_t *found = NULL;
    for (unsigned i = 0; i < s_state.catalog.count; i++) {
        if (!strcmp(id, s_state.catalog.entries[i].id)) { found = &s_state.catalog.entries[i]; break; }
    }
    bool builtin = !strcmp(id, "builtin");
    if (!found && !builtin) { xSemaphoreGive(s_lock); return ESP_ERR_NOT_FOUND; }
    if (found) { s_state.selected = *found; }
    else { builtin_entry(&s_state.selected); }
    s_state.prepared = builtin;
    s_state.busy = !builtin;
    s_state.result = ESP_OK;
    s_state.detail[0] = 0;
    xSemaphoreGive(s_lock);
    return builtin ? ESP_OK : queue_job(JOB_VERIFY);
}
esp_err_t profiles_activate(const char *expect_id)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy || !s_state.prepared) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    if (reader_refuses(JOB_ACTIVATE)) {  /* before the detach below: reader mode keeps its LUN */
        s_state.result = ESP_ERR_INVALID_STATE;
        strlcpy(s_state.detail, PROFILES_READER_REFUSAL, sizeof(s_state.detail));
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (expect_id && expect_id[0] && strcmp(expect_id, s_state.selected.id)) {
        s_state.result = ESP_ERR_INVALID_STATE;
        strlcpy(s_state.detail, "selection changed; select again", sizeof(s_state.detail));
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    /* A legacy package streams from the card (publish_streamed): the worker maps it before USB detaches, so USB stays
     * as it is here and a failure changes nothing. The built-in disk (and, in the recovery image, a RAM snapshot) is
     * attached after a detach. Either way nothing switches while the computer holds a disk. */
#ifdef TD_RECOVERY_ONLY
    const bool streamed = false;  /* the recovery image publishes RAM snapshots */
#else
    const bool streamed = !is_builtin(&s_state.selected);
#endif
    /* A streamed package is mounted as profile:<id>, a card image disk (switch_refusal: LUN 0 alone when it is one
     * already); the built-in disk re-enumerates USB. */
    char stream_id[sizeof(s_mount_request)];
    snprintf(stream_id, sizeof(stream_id), "profile:%s", s_state.selected.id);
    const char *refusal = streamed ? switch_refusal(stream_id) : NULL;
    esp_err_t err = refusal ? ESP_ERR_INVALID_STATE : streamed ? ESP_OK : td_usb_detach();
    s_state.result = err;
    if (err != ESP_OK) {
        strlcpy(s_state.detail, refusal ? refusal : host_holds_media() ? HELD_ALL : "USB is busy; try again",
                sizeof(s_state.detail));
        xSemaphoreGive(s_lock);
        return err;
    }
    /* For a detach, USB is now on its way to detached: from here the worker must attach something, whatever happens. */
    s_target = s_state.selected;
    s_state.busy = true;
    s_state.prepared = false;  // select again before another publication
    snprintf(s_state.detail, sizeof(s_state.detail), "%s: switching", s_target.id);
    xSemaphoreGive(s_lock);
    return queue_job(JOB_ACTIVATE);
}
esp_err_t profiles_mount(const char *id, bool rw)
{
#ifdef TD_RECOVERY_ONLY
    (void)id; (void)rw;
    return ESP_ERR_NOT_SUPPORTED;  /* recovery presents only the built-in disk */
#endif
    if (!id || !id[0] || strlen(id) >= sizeof(s_mount_request)) { return ESP_ERR_INVALID_ARG; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    s_state.busy = true;
    s_state.result = ESP_OK;
    strlcpy(s_mount_request, id, sizeof(s_mount_request));
    s_mount_rw = rw;
    snprintf(s_state.detail, sizeof(s_state.detail), "%s: mounting", id);
    xSemaphoreGive(s_lock);
    return queue_job(JOB_MOUNT);
}
esp_err_t profiles_umount(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    s_state.busy = true;
    s_state.result = ESP_OK;
    strlcpy(s_state.detail, "unmounting", sizeof(s_state.detail));
    xSemaphoreGive(s_lock);
    return queue_job(JOB_UMOUNT);
}
esp_err_t profiles_inspect(const char *id)
{
    if (!id || !id[0] || strlen(id) > 31 || !strcmp(id, "builtin")) { return ESP_ERR_INVALID_ARG; }
    for (size_t i = 0; id[i]; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    s_state.busy = true;
    strlcpy(s_inspect_id, id, sizeof(s_inspect_id));
    memset(&s_inspection, 0, sizeof(s_inspection));
    xSemaphoreGive(s_lock);
    return queue_job(JOB_INSPECT);
}
void profiles_inspection(td_store_inspection_t *out, char id[32])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_inspection;
    memcpy(id, s_inspect_id, 32);
    xSemaphoreGive(s_lock);
}

#ifndef TD_RECOVERY_ONLY
/* ---- the answer disk, for the command task ---- */

/* Queue one answer job with its arguments. Refused while another job runs, as every job is. */
static esp_err_t answer_job(job_t job, const char *set, const char *key, const char *value)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy || reader_refuses(job)) {  /* nothing changes for a request reader mode refuses */
        if (!s_state.busy && job_reports(job)) {
            s_state.result = ESP_ERR_INVALID_STATE;
            strlcpy(s_state.detail, PROFILES_READER_REFUSAL, sizeof(s_state.detail));
        }
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_state.busy = true;
    s_state.detail[0] = 0;
    strlcpy(s_answer_arg_set, set, sizeof(s_answer_arg_set));
    strlcpy(s_answer_arg_key, key, sizeof(s_answer_arg_key));
    strlcpy(s_answer_arg_value, value, sizeof(s_answer_arg_value));
    if (job == JOB_ANSWER_APPLY) {
        strlcpy(s_answer_want, set, sizeof(s_answer_want));
        s_answer_pending = true;  /* until the job presents it, or finds it cannot */
    }
    xSemaphoreGive(s_lock);
    return queue_job(job);
}
esp_err_t profiles_answers(const char *after)
{
    if (!after || (after[0] && !answer_id_ok(after))) { return ESP_ERR_INVALID_ARG; }
    return answer_job(JOB_ANSWERS, after, "", "");
}
esp_err_t profiles_listing_result(profiles_listing_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_listing;
    xSemaphoreGive(s_lock);
    return out->result;
}
esp_err_t profiles_scripts(const char *after)
{
    if (!after || (after[0] && !hid_script_name_ok(after))) { return ESP_ERR_INVALID_ARG; }
    return answer_job(JOB_SCRIPTS, after, "", "");
}
esp_err_t profiles_script_read(const char *name)
{
    if (!hid_script_name_ok(name)) { return ESP_ERR_INVALID_ARG; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_state.busy = true;
    strlcpy(s_script_arg, name, sizeof(s_script_arg));
    s_script_result = ESP_ERR_INVALID_STATE;
    strlcpy(s_script_detail, "not read", sizeof(s_script_detail));
    xSemaphoreGive(s_lock);
    return queue_job(JOB_SCRIPT_READ);
}
esp_err_t profiles_script_take(char **text, size_t *len, char *detail, size_t n)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = s_script_text ? ESP_OK : s_script_result != ESP_OK ? s_script_result : ESP_ERR_NOT_FOUND;
    *text = s_script_text;
    *len = s_script_len;
    strlcpy(detail, s_script_detail, n);
    s_script_text = NULL;
    s_script_len = 0;
    xSemaphoreGive(s_lock);
    return err;
}
void profiles_script_free(char *text, size_t len) { script_free(text, len); }
esp_err_t profiles_answer_show(const char *set)
{
    if (!answer_id_ok(set)) { return ESP_ERR_INVALID_ARG; }
    return answer_job(JOB_ANSWER_SHOW, set, "", "");
}
bool profiles_answer_view_take(td_answer_set_t **set, td_answer_values_t **values, char id[48])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *set = s_answer_view;
    *values = s_answer_view_values;
    strlcpy(id, s_answer_view_id, 48);
    s_answer_view = NULL;
    s_answer_view_values = NULL;
    xSemaphoreGive(s_lock);
    return *set != NULL;
}
void profiles_answer_view_free(td_answer_set_t *set, td_answer_values_t *values)
{
    free(set);
    free_values(values);
}
esp_err_t profiles_answer_set(const char *set, const char *key, const char *value)
{
    if (!answer_id_ok(set) || !key || !key[0] || strlen(key) > TD_ANSWER_KEY_MAX || !value ||
        strlen(value) > TD_ANSWER_VALUE_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    return answer_job(JOB_ANSWER_SET, set, key, value);
}
esp_err_t profiles_answer_on(const char *set)
{
    if (!answer_id_ok(set)) { return ESP_ERR_INVALID_ARG; }
    return answer_job(JOB_ANSWER_APPLY, set, "", "");
}
esp_err_t profiles_answer_off(void) { return answer_job(JOB_ANSWER_APPLY, "", "", ""); }
/* ---- reader mode and the file manager, for the command task ---- */

esp_err_t profiles_reader_on(bool rw)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    if (s_reader != PROFILES_READER_OFF) {
        xSemaphoreGive(s_lock);
        return (s_reader == PROFILES_READER_RW) == rw ? ESP_OK : ESP_ERR_INVALID_STATE;  /* the same mode: nothing to do */
    }
    s_state.busy = true;
    s_reader_arg_rw = rw;
    snprintf(s_state.detail, sizeof(s_state.detail), "reader mode %s: switching", rw ? "rw" : "ro");
    xSemaphoreGive(s_lock);
    return queue_job(JOB_READER_ON);
}
esp_err_t profiles_reader_off(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_state.busy) { xSemaphoreGive(s_lock); return ESP_ERR_INVALID_STATE; }
    if (s_reader == PROFILES_READER_OFF) { xSemaphoreGive(s_lock); return ESP_OK; }
    s_state.busy = true;
    strlcpy(s_state.detail, "reader mode: leaving", sizeof(s_state.detail));
    xSemaphoreGive(s_lock);
    return queue_job(JOB_READER_OFF);
}
uint8_t *profiles_fm_take_data(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t *buf = s_fm_get_buf;
    s_fm_get_buf = NULL;
    xSemaphoreGive(s_lock);
    return buf;
}
profiles_fm_req_t *profiles_fm_request(uint32_t timeout_ms)
{
    /* Only JOB_FM reads the request, and only this task queues it: once no job runs, none reads it. */
    return profiles_wait(timeout_ms) == ESP_OK ? &s_fm_req : NULL;
}
const profiles_fm_res_t *profiles_fm_result(void) { return &s_fm_res; }
esp_err_t profiles_fm_run(uint32_t timeout_ms)
{
    /* Another job (a listing, the session settling, the lazy scan) may hold the worker for a moment: wait for it
     * once, within the same bound, rather than refusing a transfer that is under way. */
    esp_err_t err = start_job(JOB_FM);
    if (err == ESP_ERR_INVALID_STATE && profiles_wait(timeout_ms) == ESP_OK) { err = start_job(JOB_FM); }
    if (err == ESP_OK) { err = profiles_wait(timeout_ms); }
    return err;
}
esp_err_t profiles_fm_quiesce(uint32_t timeout_ms)
{
    esp_err_t err = start_job(JOB_FM_SETTLE);
    if (err == ESP_ERR_INVALID_STATE && profiles_wait(timeout_ms) == ESP_OK) { err = start_job(JOB_FM_SETTLE); }
    if (err == ESP_OK) { err = profiles_wait(timeout_ms); }
    return err;
}
void profiles_answer_state(profiles_answer_t *out)
{
    memset(out, 0, sizeof(*out));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(out->shown, s_answer_shown, sizeof(out->shown));
    strlcpy(out->want, s_answer_want, sizeof(out->want));
    strlcpy(out->next, s_answer_next, sizeof(out->next));
    out->next_known = s_answer_next_known;
    out->pending = s_answer_pending;
    out->bytes = s_answer_bytes;
    out->rendered = s_answer_rendered;
    out->result = s_answer_result;
    strlcpy(out->detail, s_answer_detail, sizeof(out->detail));
    xSemaphoreGive(s_lock);
    td_usb_status_t usb;
    td_usb_status(&usb);
    out->lun = -1;
    for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) {
        if (usb.lun[i].active && usb.lun[i].answer) { out->lun = (int)i; }
    }
}
#endif

#ifdef TD_PROFILE_SEED
esp_err_t profiles_seed(void) { return start_job(JOB_SEED); }
bool profiles_seed_report(td_store_seed_report_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_seed_report;
    bool ran = s_seed_ran;
    xSemaphoreGive(s_lock);
    return ran;
}
#endif
