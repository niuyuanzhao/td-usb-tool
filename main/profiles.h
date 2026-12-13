#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "td_answer.h"
#include "td_store.h"
#include "td_usb.h"

typedef struct {
    td_store_catalog_t catalog;
    td_store_entry_t selected;
    bool busy, prepared;
    esp_err_t result;
    char detail[96];
} profiles_status_t;

/* Starts the Core-1 storage worker, which first restores the power-on image (see profiles_boot). On return
 * *have_boot_lun0 says whether *boot_lun0 holds it for td_usb_start_with; otherwise start the built-in disk. */
esp_err_t profiles_init(td_usb_media_t *boot_lun0, bool *have_boot_lun0);

/* The power-on image: a read-only streamed image on LUN 0 is remembered in NVS and presented at the next
 * power-on before USB starts. Every LUN 0 change updates the record (a writable image, a RAM profile or the
 * built-in disk forget it); a failed restore keeps it and shows the built-in disk with the reason. */
typedef struct {
    char next[TD_IMAGE_ID_MAX];      /* what the next power-on presents ("" = the built-in disk) */
    bool next_known;                 /* false: the record could not be read */
    char restored[TD_IMAGE_ID_MAX];  /* restored at this power-on ("" none) */
    esp_err_t result;                /* this power-on: ESP_OK restored, ESP_ERR_NOT_FOUND none remembered, else why not */
    esp_err_t store;                 /* the last NVS read or write of the record */
    char detail[96];
} profiles_boot_t;
void profiles_boot(profiles_boot_t *out);
/* Queue a job forgetting the record: the next power-on presents the built-in disk. LUN 0 is left alone. */
esp_err_t profiles_boot_clear(void);
/* main.c: td_usb_start_with refused the restored image and started the built-in disk; end the restore. */
void profiles_boot_refused(esp_err_t why);

/* The tools disk (the control page, from flash), after the answer disk when that is presented (td_usb.h). Shown
 * unless hidden by `tools off` (kept in NVS, meant for handing the dongle to another computer);
 * profiles_tools_session shows it for this power-on (the button).
 * A change re-enumerates USB at once if the computer holds no disk, otherwise once it ejects them. */
typedef struct { bool setting, session, shown, pending; } profiles_tools_t;
esp_err_t profiles_tools(bool on);
void profiles_tools_session(void);
void profiles_tools_state(profiles_tools_t *out);

/* Streamed card transfers tried again after a card error (each is tried up to 4 times), and those that still
 * failed and reached the host as a medium error. */
void profiles_card_counts(uint32_t *retries, uint32_t *failures);

/* Wait (command task) until the worker has finished the job a call above queued: ESP_OK once profiles_status reports
 * busy=0, ESP_ERR_TIMEOUT after timeout_ms. The worker wakes the waiter when a job ends; nothing polls. */
esp_err_t profiles_wait(uint32_t timeout_ms);

esp_err_t profiles_scan(void);
esp_err_t profiles_select(const char *id);
/* Publish the prepared selection. expect_id (NULL or "" = any) guards against a selection changed by another
 * channel since the caller chose it. Refused while the host holds the disk (see td_usb_detach). */
esp_err_t profiles_activate(const char *expect_id);
void profiles_status(profiles_status_t *out);
esp_err_t profiles_inspect(const char *id);
void profiles_inspection(td_store_inspection_t *out, char id[32]);

/* Streaming images under /tdongle/images (and legacy profiles as profile:<id>), listed a page at a time:
 * profiles_images queues the page after `after` ("" = the first page; profiles_scan lists the first page too)
 * and profiles_images_result copies the page listed last and returns how that listing ended, once
 * profiles_status reports busy=0. mount presents one image straight off the card on LUN 0 (rw only if its
 * sidecar allows it and rw is asked for); umount returns to the built-in disk. Both are refused while the host
 * holds the disk. */
esp_err_t profiles_images(const char *after);
esp_err_t profiles_images_result(td_image_page_t *out);
esp_err_t profiles_mount(const char *id, bool rw);
esp_err_t profiles_umount(void);

#ifdef TD_PROFILE_SEED
esp_err_t profiles_seed(void);
/* What the last seed job did (td_store_seed); false while none has ended since power-on. Read it once
 * profiles_status reports busy=0: until then it is the run before. */
bool profiles_seed_report(td_store_seed_report_t *out);
#endif

/* Reader mode: the whole card as a USB card reader on LUN 0 (read-write, or read-only on request), the only LUN while
 * it lasts (no answer or tools disk). Entering is a media switch like a mount: refused while the computer holds a
 * disk, and it re-enumerates USB. It ends by itself once the computer ejects the card, or with profiles_reader_off
 * while the computer holds nothing; then the dongle presents what a power-on presents (the remembered image and
 * answer set) and reads the card afresh. Never remembered: a power-on never comes up in reader mode. While it lasts
 * every job that reads the card through its file system, or switches LUN 0, is refused: the computer owns the card. */
typedef enum { PROFILES_READER_OFF, PROFILES_READER_RW, PROFILES_READER_RO } profiles_reader_mode_t;
typedef struct {
    profiles_reader_mode_t mode;
    esp_err_t result;      /* the last enter or leave */
    uint32_t epoch;        /* how many times reader mode has ended: what was known about the card's files before is
                            * stale once it changes (the computer may have changed anything) */
    char detail[96];
} profiles_reader_t;
void profiles_reader(profiles_reader_t *out);
#ifndef TD_RECOVERY_ONLY  /* the recovery image has no card write code, so no reader mode */
esp_err_t profiles_reader_on(bool rw);
esp_err_t profiles_reader_off(void);
#endif
/* The detail every refused job reports while reader mode lasts. */
#define PROFILES_READER_REFUSAL "reader mode: the computer has the card; eject it there first"
/* The refusals while the computer holds what a switch would take from it (never overridden, no force). A medium change on
 * LUN 0 alone (td_usb_can_change: the drive takes another disc, the card image disk another image) needs LUN 0 let go of;
 * a switch that re-enumerates USB (another device on LUN 0, the tools or answer disk shown or hidden, reader mode) needs
 * every disk let go of. Both begin alike, so a client that only knows "the computer holds a disk" matches either. */
#define PROFILES_HELD "host has the disk mounted: eject it on the computer first"
#define PROFILES_HELD_ALL "host has the disk mounted: eject every disk of the dongle on the computer first"

#ifndef TD_RECOVERY_ONLY
/* The answer disk: a set under /tdongle/answers (answer.json, its templates and copied files), rendered and
 * presented on its own LUN after LUN 0 and any staged LUN, before the tools disk (td_usb.h). Its values are stored in NVS and the set presented at the next power-on. `answer on` and `answer off` re-enumerate USB, so
 * they wait while the computer holds a disk. The reply forms are in main/answer_store.h. */
typedef struct {
    char shown[48];        /* the set presented now ("" none) */
    char want[48];         /* the set asked for: presented, or waiting until the computer ejects its disks */
    char next[48];         /* the set the next power-on presents ("" none) */
    bool next_known;       /* false: the record could not be read */
    bool pending;          /* the request waits for the computer to eject its disks */
    int lun;               /* the LUN it is presented on, -1 when none */
    uint32_t bytes;        /* its size, bytes */
    uint32_t rendered;     /* RAM held by its rendered text, bytes */
    esp_err_t result;      /* the last on/off or set, or the power-on presentation */
    char detail[96];
} profiles_answer_t;
void profiles_answer_state(profiles_answer_t *out);

typedef struct {
    td_store_item_t items[16];  /* one page of names, by name */
    td_store_dir_page_t page;
    esp_err_t result;
    char detail[96];            /* why, when result is not ESP_OK */
} profiles_listing_t;
/* `answers [after]`: one page of the entries under /tdongle/answers (sets are its directories). Queued like the image
 * listing; read it with profiles_listing_result once the worker reports busy=0. */
esp_err_t profiles_answers(const char *after);
/* The page the last `answers` or `scripts` job listed. */
esp_err_t profiles_listing_result(profiles_listing_t *out);

/* `scripts [after]`: one page of the *.ds files under /tdongle/scripts (hid_cmd.h), read like `answers`. */
esp_err_t profiles_scripts(const char *after);
/* `hid run` and `hid dry`: read one script (at most TD_HID_SCRIPT_MAX bytes) on the worker; a read, so the last
 * operation's result and detail (`profile`, the screen) stay. Once the worker reports busy=0, profiles_script_take
 * hands over the text (NUL-terminated, malloc) and its length, or says why not; detail gets the read's detail either
 * way. The caller frees the text with profiles_script_free, which wipes it (a script may type a password). */
esp_err_t profiles_script_read(const char *name);
esp_err_t profiles_script_take(char **text, size_t *len, char *detail, size_t n);
void profiles_script_free(char *text, size_t len);

/* `answer show <set>`: the set's manifest and the values stored for it. The view is handed over once the job is done
 * (profiles_answer_view_take); the caller frees it with profiles_answer_view_free. */
esp_err_t profiles_answer_show(const char *set);
bool profiles_answer_view_take(td_answer_set_t **set, td_answer_values_t **values, char id[48]);
void profiles_answer_view_free(td_answer_set_t *set, td_answer_values_t *values);

/* `answer set <set> <key> <value>`: one value, checked against its variable; an empty value takes the default again.
 * The value is never logged, shown or written to the card. */
esp_err_t profiles_answer_set(const char *set, const char *key, const char *value);
/* `answer on <set>` and `answer off`. */
esp_err_t profiles_answer_on(const char *set);
esp_err_t profiles_answer_off(void);

/* The file manager (main/fm_cmd.h, components/td_store/include/td_fm.h): one card operation per command, run on the
 * worker with the presented files locked (the mounted image, the presented answer set). The command task fills the
 * request (profiles_fm_request) while no job runs, then profiles_fm_run queues it and waits; the result is read with
 * profiles_fm_result once that returned ESP_OK, until the next request. The session (the file system kept mounted, an
 * upload file kept open) settles by itself PROFILES_FM_SETTLE_MS after the last file-manager command. */
#include "td_fm.h"
#include "fm_cmd.h"
#define PROFILES_FM_SETTLE_MS 3000U
#define PROFILES_FM_PUT_MAX 120U   /* bytes one `fm put` line carries at most */
typedef enum {
    PROFILES_FM_CD, PROFILES_FM_LS, PROFILES_FM_STAT, PROFILES_FM_MKDIR, PROFILES_FM_RM, PROFILES_FM_MV,
    PROFILES_FM_UP, PROFILES_FM_PUT, PROFILES_FM_COMMIT, PROFILES_FM_ABORT, PROFILES_FM_GET, PROFILES_FM_SUM,
    PROFILES_FM_DF, PROFILES_FM_CLOSE,
} profiles_fm_op_t;
typedef struct {
    profiles_fm_op_t op;
    char path[FM_PATH_MAX];        /* the object (cd: the directory; mv: the source; up/abort: the target) */
    char path2[FM_PATH_MAX];       /* mv: the destination */
    char after[FM_NAME_MAX];       /* ls */
    bool all, replace;
    uint64_t size, off;            /* up: the file's size; put/get: the offset */
    uint32_t handle, len;          /* put/commit: the upload; get: the bytes wanted */
    char id8[FM_ID8_LEN + 1];
    uint8_t sha256[32];
    int64_t mtime;                 /* commit: the file's modification time (local seconds), 0 = the session clock */
    uint8_t data[PROFILES_FM_PUT_MAX];
    size_t data_len;
} profiles_fm_req_t;
typedef struct {
    esp_err_t err;
    td_fm_why_t why;
    td_fm_page_t page;             /* ls */
    td_fm_entry_t entry;           /* stat, cd */
    uint32_t handle, id;
    uint64_t have, size, hashed, free_bytes, total_bytes;
    bool verified, done;
    unsigned pct, removed, hidden_left;
    size_t got;                    /* get: the bytes read (profiles_fm_take_data) */
    uint8_t sha256[32];            /* sum */
} profiles_fm_res_t;
/* The request, once no job runs (a job that outlived its caller's wait may still read the last one): NULL while the
 * worker stays busy for longer than timeout_ms. */
profiles_fm_req_t *profiles_fm_request(uint32_t timeout_ms);
esp_err_t profiles_fm_run(uint32_t timeout_ms);
const profiles_fm_res_t *profiles_fm_result(void);
/* `fm get`: the bytes the job read (malloc, res->got of them), now the caller's to free; NULL if none. */
uint8_t *profiles_fm_take_data(void);
/* Settle the session now and wait for it (before a restart). */
esp_err_t profiles_fm_quiesce(uint32_t timeout_ms);
#endif
