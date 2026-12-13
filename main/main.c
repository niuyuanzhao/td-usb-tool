#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/soc.h"
#include "td_board.h"
#include "td_profile.h"
#include "td_usb.h"
#include "td_usb_hid.h"
#include "commands.h"
#include "hid_cmd.h"
#include "hid_runner.h"
#include "buttons.h"
#include "profiles.h"
#include "answer_store.h"
#include "trace_store.h"
#if CONFIG_BT_NIMBLE_ENABLED
#include "td_ble.h"
#include "td_ble_hid.h"
#include "bt_cmd.h"
#include "page_data.h"
#endif
#define WHITE 0xFFFF
#define CYAN 0x07FF
#define DIM 0x8410
#define WARN 0xFFE0

typedef enum { SOURCE_USB, SOURCE_BLE } source_t;
static esp_err_t s_sd_err = ESP_ERR_INVALID_STATE;
static uint64_t s_sd_bytes;
static char s_sd_detail[64] = "not probed";
static bool s_sd_busy;
static uint32_t s_sd_session;
static TaskHandle_t s_sd_worker;
static portMUX_TYPE s_sd_mux = portMUX_INITIALIZER_UNLOCKED;
static source_t s_source;            // command task only
static uint32_t s_command_session;   // command task only; USB session or BLE connection session
static td_image_page_t s_images_view;  // command task only (the `images` reply and the screen); ~2 KiB
static esp_err_t s_nvs_error = ESP_ERR_INVALID_STATE;  // nvs_flash_init at start
static profiles_status_t s_profiles;   // command task only: one copy for every reader (the catalog is about 3 KB)
#ifndef TD_RECOVERY_ONLY
static buttons_ui_t s_buttons;         // main loop only: the page shown and the key check's last press (buttons.h)
#endif
#if CONFIG_BT_NIMBLE_ENABLED
static esp_err_t s_ble_error = ESP_ERR_NOT_SUPPORTED;
#endif

static uint32_t s_usb_tx_dropped;     // command task: reply lines the USB console never got (`stats`; Bluetooth counts its own)
static esp_err_t emit(uint32_t wait_ms, const char *text)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (s_source == SOURCE_BLE) { return td_ble_reply(text, wait_ms, s_command_session); }
#endif
    esp_err_t err = td_usb_reply_session(text, wait_ms, s_command_session);
    if (err != ESP_OK) { s_usb_tx_dropped++; }
    return err;
}
/* A line of bulk data (a file's bytes): sent with the patience `page` has, since the next line depends on it. */
#define DATA_WAIT_MS 5000U
static bool s_patient;  // command task: this command sends bulk data, so its other lines wait as long as the data does
static void reply(const char *fmt, ...)
{
    char text[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    (void)emit(s_source == SOURCE_BLE || s_patient ? 5000 : 100, text);
}
static void sd_snapshot(esp_err_t *err, uint64_t *bytes, char *detail, size_t n, bool *busy)
{
    portENTER_CRITICAL(&s_sd_mux);
    *err = s_sd_err;
    *bytes = s_sd_bytes;
    strlcpy(detail, s_sd_detail, n);
    *busy = s_sd_busy;
    portEXIT_CRITICAL(&s_sd_mux);
}
static void sd_worker(void *unused)
{
    (void)unused;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        portENTER_CRITICAL(&s_sd_mux);
        uint32_t session = s_sd_session;
        portEXIT_CRITICAL(&s_sd_mux);
        char detail[64];
        uint64_t bytes;
        esp_err_t err = td_board_sd_probe(&bytes, detail, sizeof(detail));
        portENTER_CRITICAL(&s_sd_mux);
        s_sd_bytes = bytes;
        s_sd_err = err;
        strlcpy(s_sd_detail, detail, sizeof(s_sd_detail));
        s_sd_busy = false;
        portEXIT_CRITICAL(&s_sd_mux);
        char event[160];
        snprintf(event, sizeof(event), "sd result=%s bytes=%llu detail=%s readonly_probe=1", esp_err_to_name(err),
                 (unsigned long long)bytes, detail);
        td_usb_reply_session(event, 100, session);  // "sd" is a USB-only command
    }
}
/* A restart is maintenance, not a media switch: `force` restarts with a read-only disk still mounted (the
 * host sees a surprise removal, and the BOOT button is the other way back). Never with a writable image the
 * host holds, which could lose its unwritten data, and never during a media change or card job. */
static bool safe_to_reset(const char *arg)
{
    bool force = !strcmp(arg, "force");
    if (arg[0] && !force) { reply("error expected nothing or force"); return false; }
    td_usb_status_t s;
    td_usb_status(&s);
    profiles_status(&s_profiles);
    if (s.publishing || s_profiles.busy) { reply("error operation in progress"); return false; }
    bool held = !s.ejected && s.mounted;
    bool writable = false;
    for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) { writable |= s.lun[i].active && s.lun[i].writable; }
    if (held && writable) { reply("error a writable image is mounted: eject it first"); return false; }
    if (held && !force) { reply("error eject the disk first (or add force)"); return false; }
#ifndef TD_RECOVERY_ONLY
    /* A file-manager session settles first: its upload file closed, the card's dirty flags cleared. */
    if (profiles_fm_quiesce(5000) != ESP_OK) { reply("error the card is busy: try again"); return false; }
#endif
    return true;
}
static void restart(bool download)
{
    reply("ok %s", download ? "download" : "reboot");
    vTaskDelay(pdMS_TO_TICKS(250));
    td_usb_stop();
    if (download) { REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT); }
    esp_restart();
}

/* The command came over Bluetooth from a phone that paired with this dongle: an encrypted, MITM-authenticated link
 * (the GATT permissions already require that much) whose keys are bonded. */
static bool phone_trusted(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    td_ble_status_t b;
    td_ble_status(&b);
    return s_source == SOURCE_BLE && b.connected && b.encrypted && b.authenticated && b.bonded;
#else
    return false;
#endif
}
/* ---- commands: one table for every channel; its permission column says what a phone may run ---- */
static void cmd_ping(const char *arg) { (void)arg; reply("pong td-usb-tool/0.7"); }
static const char *lun_type(const td_usb_lun_status_t *l)
{
    return l->cdrom ? "cdrom" : l->reader ? "reader" : l->tools ? "tools" : l->answer ? "answers" : l->stream ? "image"
                                                                                                    : "ram";
}
/* Reader mode and the file manager, for `status` (RAM only: the card is not touched). */
#ifndef TD_RECOVERY_ONLY
static const char *reader_mode_name(profiles_reader_mode_t m)
{
    return m == PROFILES_READER_RW ? "rw" : m == PROFILES_READER_RO ? "ro" : "off";
}
static const char *fm_write_state(const profiles_reader_t *r, const td_fm_state_t *f)
{
    return r->mode != PROFILES_READER_OFF ? "reader" : !f->mounted ? "off" : f->dirty_found ? "dirty" : "ok";
}
#endif
static void card_lines(void)
{
#ifndef TD_RECOVERY_ONLY
    profiles_reader_t r;
    td_fm_state_t f;
    profiles_reader(&r);
    td_fm_state(&f);
    reply("reader mode=%s", reader_mode_name(r.mode));
    if (f.upload_active) { reply("fm write=%s up=%lu", fm_write_state(&r, &f), (unsigned long)f.upload_handle); }
    else { reply("fm write=%s up=-", fm_write_state(&r, &f)); }
#endif
}
static const char *disc_name(uint8_t disc) { return disc == 1 ? "cd" : disc == 2 ? "dvd" : "none"; }
static const char *id_word(const char *id, char out[TD_USB_ID_MAX]);
static void tools_line(void)
{
    profiles_tools_t t;
    profiles_tools_state(&t);
    reply("tools setting=%s session=%d shown=%d pending=%d", t.setting ? "on" : "off", t.session, t.shown, t.pending);
}
static void boot_lines(void)
{
    profiles_boot_t b;
    profiles_boot(&b);
    char next[TD_USB_ID_MAX], restored[TD_USB_ID_MAX];
    reply("boot next=%s restored=%s", !b.next_known ? "unknown" : b.next[0] ? id_word(b.next, next) : "none",
          b.restored[0] ? id_word(b.restored, restored) : "none");
    reply("boot result=%s store=%s nvs=%s", esp_err_to_name(b.result), esp_err_to_name(b.store),
          esp_err_to_name(s_nvs_error));
    reply("boot detail=%s", b.detail);
}
/* An id as every reply carries it: one word, spaces written as '|' (see command_id_encode). */
static const char *id_word(const char *id, char out[TD_USB_ID_MAX])
{
    return command_id_encode(id, out, TD_USB_ID_MAX) ? out : "?";
}
/* The answer disk, for `status`: the set presented and on which LUN, what the next power-on presents, why not. */
static void answer_lines(void)
{
#ifndef TD_RECOVERY_ONLY
    profiles_answer_t a;
    profiles_answer_state(&a);
    char shown[TD_USB_ID_MAX], next[TD_USB_ID_MAX];
    reply("answer set=%s shown=%d lun=%d pending=%d result=%s", a.shown[0] ? id_word(a.shown, shown) : "none",
          a.lun >= 0, a.lun, a.pending, esp_err_to_name(a.result));
    reply("answer next=%s rendered=%lu bytes=%lu",
          !a.next_known ? "unknown" : a.next[0] ? id_word(a.next, next) : "none", (unsigned long)a.rendered,
          (unsigned long)a.bytes);
    reply("answer detail=%s", a.detail);
#endif
}
/* `hid` and a line of `status`: the gate, the script, how the last activation ended (hid_cmd.h). */
static void hid_line(void)
{
#ifndef TD_RECOVERY_ONLY
    hid_status_t h;
    char line[COMMAND_REPLY_MAX + 1U];
    hid_runner_status(&h);
    hid_status_line(&h, line, sizeof(line));
    reply("%s", line);
#endif
}
static void cmd_status(const char *arg)
{
    (void)arg;
    td_usb_status_t s;
    td_usb_status(&s);
    reply("status usb=%d suspended=%d cdc=%d media=%d ejected=%d sessions=%lu",
          s.mounted, s.suspended, s.cdc_connected, s.media_present, s.ejected, (unsigned long)s.sessions);
    reply("stats reads=%lu writes_rejected=%lu rx_overflow=%lu tx_dropped=%lu", (unsigned long)s.msc_reads,
          (unsigned long)s.msc_rejected_writes, (unsigned long)s.cdc_overflow, (unsigned long)s_usb_tx_dropped);
    char id[TD_USB_ID_MAX];
    reply("active profile=%s bytes=%lu publishing=%d", id_word(s.profile_id, id), (unsigned long)s.profile_size,
          s.publishing);
    uint32_t retries, failures;
    profiles_card_counts(&retries, &failures);
    reply("luns count=%u writes=%lu io_errors=%lu card_retries=%lu card_failures=%lu", s.lun_count,
          (unsigned long)s.msc_writes, (unsigned long)s.msc_io_errors, (unsigned long)retries, (unsigned long)failures);
    for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) {
        const td_usb_lun_status_t *l = &s.lun[i];
        if (!l->active) { continue; }
        if (l->cdrom) {  /* the drive: what is in it and whether the computer holds it */
            reply("lun %u id=%s type=cdrom blocks=%lu block=%u rw=0 disc=%s tray=%s locked=%d", i, id_word(l->id, id),
                  (unsigned long)l->block_count, l->block_size, disc_name(l->disc), l->tray_open ? "open" : "closed",
                  l->locked);
        } else {
            reply("lun %u id=%s type=%s blocks=%lu block=%u rw=%d ejected=%d", i, id_word(l->id, id), lun_type(l),
                  (unsigned long)l->block_count, l->block_size, l->writable, l->ejected);
        }
    }
    boot_lines();
    tools_line();
    answer_lines();
    card_lines();
    hid_line();
#if CONFIG_BT_NIMBLE_ENABLED && !defined(TD_RECOVERY_ONLY)
    td_ble_hid_status_t bt_st;
    td_ble_peer_table_t bt_peers;
    char bt_line[BT_CMD_LINE_MAX + 1U];
    td_ble_hid_status(&bt_st);
    td_ble_hid_peers(&bt_peers, NULL);
    bt_cmd_format_status(&bt_st, bt_peers.count, bt_line, sizeof(bt_line));
    reply("%s", bt_line);
#endif
    char trace[160];
    trace_store_summary(trace, sizeof(trace));
    reply("%s", trace);
    reply("heap free=%u largest=%u min=%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
}
/* `trace`: the flight recorder — the saved snapshots (the first anomaly since `trace clear`, and the latest), then
 * the newest live records (`trace live`: all of them). A failure on a machine nobody watched is read here. */
static void trace_line(const char *line) { reply("%s", line); }
static void cmd_trace(const char *arg)
{
    if (!strcmp(arg, "clear")) { reply("trace clear %s", esp_err_to_name(trace_store_clear())); return; }
    if (arg[0] && strcmp(arg, "live")) { reply("error expected nothing, live or clear"); return; }
    trace_store_dump(arg[0] ? TD_TRACE_LIVE : 32, trace_line);
}
/* `tools [on|off]`: the tools disk (the control page), after the answer disk when that is presented (td_usb.h).
 * off hides it from the next computer (kept); it changes at once if the computer holds no disk, else once it ejects
 * them. The button shows it for this power-on. */
static void cmd_tools(const char *arg)
{
    if (arg[0] && strcmp(arg, "on") && strcmp(arg, "off")) { reply("error expected nothing, on or off"); return; }
    if (arg[0]) { reply("tools %s %s", arg, esp_err_to_name(profiles_tools(!strcmp(arg, "on")))); }
    tools_line();
}
/* `boot`: the power-on image (what the next power-on presents) and how this power-on's restore went.
 * `boot clear`: the next power-on presents the built-in disk. */
static void cmd_boot(const char *arg)
{
    if (!strcmp(arg, "clear")) { reply("boot clear %s", esp_err_to_name(profiles_boot_clear())); return; }
    if (arg[0]) { reply("error expected nothing or clear"); return; }
    boot_lines();
}
static void cmd_info(const char *arg)
{
    (void)arg;
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    reply("info board=T-Dongle-S3 cpu=ESP32-S3 cores=%u flash=16MiB psram=disabled idf=%s",
          chip.cores, esp_get_idf_version());
    td_usb_status_t usb;
    td_usb_status(&usb);
    char id[TD_USB_ID_MAX];
    reply("profile id=%s bytes=%lu readonly=%d hid=gated", id_word(usb.profile_id, id),
          (unsigned long)usb.profile_size, !usb.lun[0].writable);
}
static void sd_reply(void)
{
    esp_err_t err;
    uint64_t bytes;
    bool busy;
    char detail[64];
    sd_snapshot(&err, &bytes, detail, sizeof(detail), &busy);
    reply("sd busy=%d result=%s bytes=%llu detail=%s readonly_probe=1", busy, esp_err_to_name(err),
          (unsigned long long)bytes, detail);
}
static void cmd_sd(const char *arg)
{
    (void)arg;
    portENTER_CRITICAL(&s_sd_mux);
    bool busy = s_sd_busy;
    s_sd_busy = true;
    if (!busy) { s_sd_session = s_command_session; }
    portEXIT_CRITICAL(&s_sd_mux);
    if (!busy) { xTaskNotifyGive(s_sd_worker); }
    sd_reply();
}
static void cmd_sdstatus(const char *arg) { (void)arg; sd_reply(); }
/* The gate's self-test: with the gate closed, a keyboard report pressing 'a' is refused and an empty one is queued.
 * Never while the gate is open (the report would be typed); only this task opens it, so the check cannot go stale. */
static void cmd_hidtest(const char *arg)
{
    (void)arg;
    if (td_usb_hid_is_open()) {
        reply("hidtest %s HID output is running", esp_err_to_name(ESP_ERR_INVALID_STATE));
        return;
    }
    uint8_t report[TD_HID_KEYBOARD_LEN] = {TD_HID_ID_KEYBOARD};
    report[3] = 0x04;  /* the first keycode: 'a' */
    esp_err_t rejected = td_usb_hid_submit(report, sizeof(report));
    memset(report + 1, 0, sizeof(report) - 1U);
    esp_err_t empty = td_usb_hid_submit(report, sizeof(report));
    reply("hidtest nonzero=%s empty=%s real_keys=0", esp_err_to_name(rejected), esp_err_to_name(empty));
}
#ifdef TD_PROFILE_SEED
static void cmd_seed(const char *arg)
{
    (void)arg;
    td_usb_status_t usb;
    td_usb_status(&usb);
    reply("seed %s", esp_err_to_name(usb.ejected ? profiles_seed() : ESP_ERR_INVALID_STATE));
}
/* The last seed run, its files counted by what was done, then one line per file it updated (a known previous
 * version replaced; tools/make_seed.py keeps those paths short enough for one line). */
static void cmd_seed_report(const char *arg)
{
    (void)arg;
    td_store_seed_report_t r;
    bool ran = profiles_seed_report(&r);
    reply("seed-report ran=%d files=%u created=%u identical=%u kept=%u updated=%u remnants=%u", ran, r.files,
          r.created, r.identical, r.kept, r.updated, r.remnants);
    for (unsigned i = 0; ran && i < r.updated; i++) { reply("seed-report updated=%s", r.updated_path[i]); }
}
#endif
static void cmd_inspect(const char *arg) { reply("inspect %s", esp_err_to_name(profiles_inspect(arg))); }
static void cmd_inspection(const char *arg)
{
    (void)arg;
    td_store_inspection_t inspected;
    char id[32];
    profiles_inspection(&inspected, id);
    reply("inspection id=%s fs=%u card_bytes=%llu", id, inspected.filesystem, (unsigned long long)inspected.card_bytes);
    for (unsigned i = 0; i < 2; i++) {
        const td_store_file_status_t *f = &inspected.files[i];
        reply("file name=%s present=%u bytes=%llu result=%s", f->name, f->present,
              (unsigned long long)f->size, esp_err_to_name(f->result));
        reply("sha256 name=%s value=%s", f->name, f->sha256);
    }
    reply("inspection detail=%s", inspected.detail);
}
static void cmd_profiles(const char *arg)
{
    (void)arg;
    profiles_status(&s_profiles);
    reply("profiles count=%u invalid=%u overflow=%u busy=%d", s_profiles.catalog.count,
          s_profiles.catalog.invalid, s_profiles.catalog.overflow, s_profiles.busy);
    reply("entry id=builtin name=Built-in example size=65536");
    for (unsigned i = 0; i < s_profiles.catalog.count; i++) {
        const td_store_entry_t *e = &s_profiles.catalog.entries[i];
        reply("entry id=%s name=%s size=%lu", e->id, e->name, (unsigned long)e->size);
    }
    reply("catalog detail=%s", s_profiles.catalog.detail);
}
static void cmd_profile(const char *arg)
{
    (void)arg;
    td_usb_status_t usb;
    profiles_status(&s_profiles);
    td_usb_status(&usb);
    char id[TD_USB_ID_MAX];
    reply("profile active=%s bytes=%lu selected=%s prepared=%d busy=%d result=%s",
          id_word(usb.profile_id, id), (unsigned long)usb.profile_size, s_profiles.selected.id, s_profiles.prepared, s_profiles.busy,
          esp_err_to_name(s_profiles.result));
    reply("profile detail=%s", s_profiles.detail);
}
static void cmd_scan(const char *arg) { (void)arg; reply("scan %s", esp_err_to_name(profiles_scan())); }
static void cmd_select(const char *arg) { reply("select %s", esp_err_to_name(profiles_select(arg))); }
static void cmd_activate(const char *arg)
{
    char id[32];
    esp_err_t err = command_activate_args(arg, id, sizeof(id)) ? profiles_activate(id) : ESP_ERR_INVALID_ARG;
    reply("activate %s", esp_err_to_name(err));
}
#ifndef TD_RECOVERY_ONLY
/* Card images, a page at a time and read fresh from the card: `images` lists the first page, `images
 * after=<id>` the page after that id (`images next=` names it). The reply waits for the listing, a bounded
 * directory read. The name goes last because it may contain spaces, and is cut to what is left of the line;
 * the id never is (at most 47 characters, so the line before the name always fits). */
static void cmd_images(const char *arg)
{
    char after[TD_IMAGE_ID_MAX] = "";
    if (arg[0] && (strncmp(arg, "after=", 6) || !arg[6] || !command_id_decode(arg + 6, after, sizeof(after)))) {
        reply("error expected nothing or after=<image-id>");
        return;
    }
    esp_err_t err = profiles_images(after);
    if (err == ESP_OK) { err = profiles_wait(5000); }
    profiles_status(&s_profiles);
    if (err != ESP_OK) { reply("images %s", esp_err_to_name(err)); return; }
    const td_image_page_t *c = &s_images_view;
    err = profiles_images_result(&s_images_view);
    reply("images result=%s count=%u total=%u invalid=%u more=%d", esp_err_to_name(err), c->count, c->total,
          c->invalid, c->more);
    char id[TD_USB_ID_MAX], line[160];
    for (unsigned i = 0; i < c->count; i++) {
        const td_image_entry_t *e = &c->entries[i];
        int head = snprintf(line, sizeof(line), "image id=%s type=%s bytes=%llu rw=%d disc=%s name=",
                            id_word(e->id, id), e->cdrom ? "cdrom" : "disk", (unsigned long long)e->size_bytes,
                            e->allow_write, !e->cdrom ? "-" : e->disc == 1 ? "cd" : e->disc == 2 ? "dvd" : "auto");
        size_t room = sizeof(line) - 1 - (size_t)head, len = strlen(e->name);
        if (len > room) {  /* cut at a UTF-8 character boundary */
            for (len = room; len && ((unsigned char)e->name[len] & 0xC0) == 0x80; len--) {}
        }
        reply("%s%.*s", line, (int)len, e->name);
    }
    if (c->more) { reply("images next=%s", id_word(c->entries[c->count - 1].id, id)); }
    reply("images detail=%s", c->detail);
}
static void cmd_mount(const char *arg)
{
    char id[48];
    bool rw;
    esp_err_t err = command_mount_args(arg, id, sizeof(id), &rw) ? profiles_mount(id, rw) : ESP_ERR_INVALID_ARG;
    reply("mount %s", esp_err_to_name(err));
}
static void cmd_umount(const char *arg) { (void)arg; reply("umount %s", esp_err_to_name(profiles_umount())); }
/* The drive's eject button: the tray opens, or, while the computer holds the disc, the computer is asked. */
static void cmd_eject(const char *arg)
{
    (void)arg;
    esp_err_t err = td_usb_tray(TD_TRAY_OPEN, NULL);
    reply("eject %s%s", esp_err_to_name(err),
          err == ESP_OK ? " tray open" : err == ESP_ERR_INVALID_STATE ? " asked the computer to eject the disc" : "");
}
static void cmd_close(const char *arg) { (void)arg; reply("close %s", esp_err_to_name(td_usb_tray(TD_TRAY_CLOSE, NULL))); }

/* ---- the answer disk: sets under /tdongle/answers (profiles.c; reply forms in answer_store.h) ---- */
/* Wait for the worker's job (bounded, as `images` does); s_profiles then holds its result and detail. */
static esp_err_t worker_done(void)
{
    esp_err_t err = profiles_wait(15000);
    profiles_status(&s_profiles);
    return err;
}
/* "answer <what> <result>" and its detail, once the job queued by `started` is done. */
static void answer_job_reply(const char *what, esp_err_t started)
{
    esp_err_t err = started == ESP_OK ? worker_done() : started;
    if (err != ESP_OK) {
        reply("answer %s %s", what, esp_err_to_name(err));
        return;
    }
    reply("answer %s %s", what, esp_err_to_name(s_profiles.result));
    reply("answer detail=%s", s_profiles.detail);
}
/* `answers [after=<set>]`: the sets under /tdongle/answers, 16 at a time, by name; files there are no sets (dir=0). */
static void cmd_answers(const char *arg)
{
    char after[TD_USB_ID_MAX] = "";
    if (arg[0] && (strncmp(arg, "after=", 6) || !arg[6] || !command_id_decode(arg + 6, after, sizeof(after)))) {
        reply("error expected nothing or after=<set>");
        return;
    }
    esp_err_t err = profiles_answers(after);
    if (err == ESP_OK) { err = worker_done(); }
    if (err != ESP_OK) {
        reply("answers %s", esp_err_to_name(err));
        return;
    }
    static profiles_listing_t list;  // command task only
    profiles_listing_result(&list);
    reply("answers result=%s count=%u total=%u invalid=%u more=%d", esp_err_to_name(list.result), list.page.count,
          list.page.total, list.page.invalid, list.page.more);
    if (list.result != ESP_OK) { reply("answers detail=%s", list.detail); }
    char id[TD_USB_ID_MAX];
    for (unsigned i = 0; i < list.page.count; i++) {
        reply("answers id=%s dir=%d", id_word(list.items[i].name, id), list.items[i].is_dir);
    }
    if (list.page.more && list.page.count) { reply("answers next=%s", id_word(list.items[list.page.count - 1].name, id)); }
}
/* The next space-separated word of *s into word (cut to fit); returns its full length. */
static size_t next_word(const char **s, char *word, size_t n)
{
    const char *start = *s;
    size_t len = strcspn(start, " ");
    size_t keep = len < n ? len : n - 1;
    memcpy(word, start, keep);
    word[keep] = 0;
    *s = start + len;
    while (**s == ' ') { (*s)++; }
    return len;
}
static void answer_line(void *ctx, const char *text) { (void)ctx; reply("%s", text); }
/* `answer show <set>` | `answer set <set> <key>=<value>` | `answer on <set>` | `answer off`, dispatched by the
 * subcommand rows of main/commands.def. A value is written with each space as '|' and any byte as %XX
 * (answer_text_decode). A secret is never shown (only as set=1), no value is logged or written to the card, and the
 * "#done" line echoes the command only up to its first '=' (command_done_echo). */
#define ANSWER_USAGE "error expected show <set>, set <set> <key>=<value>, on <set> or off"
static void run_sub(const char *command, const char *arg, const char *usage);
static void cmd_answer(const char *arg) { run_sub("answer", arg, ANSWER_USAGE); }
/* The set a subcommand names, its first word; false (after the usage) when there is none or it is too long. */
static bool answer_set_word(const char **rest, char set[TD_USB_ID_MAX])
{
    if (next_word(rest, set, TD_USB_ID_MAX) >= TD_USB_ID_MAX || !set[0]) {
        reply(ANSWER_USAGE);
        return false;
    }
    return true;
}
static void answer_off(const char *sub, const char *arg)
{
    (void)sub;
    (void)arg;
    answer_job_reply("off", profiles_answer_off());
}
static void answer_on(const char *sub, const char *arg)
{
    (void)sub;
    char set[TD_USB_ID_MAX];
    if (!answer_set_word(&arg, set)) { return; }
    if (*arg) { reply(ANSWER_USAGE); return; }
    answer_job_reply("on", profiles_answer_on(set));
}
static void answer_show(const char *sub, const char *arg)
{
    (void)sub;
    char set[TD_USB_ID_MAX];
    if (!answer_set_word(&arg, set)) { return; }
    if (*arg) { reply(ANSWER_USAGE); return; }
    esp_err_t err = profiles_answer_show(set);
    if (err == ESP_OK) { err = worker_done(); }
    if (err == ESP_OK) { err = s_profiles.result; }
    td_answer_set_t *s = NULL;
    td_answer_values_t *v = NULL;
    char id[TD_USB_ID_MAX];
    if (err != ESP_OK || !profiles_answer_view_take(&s, &v, id)) {
        reply("answer show %s", esp_err_to_name(err != ESP_OK ? err : ESP_ERR_NOT_FOUND));
        reply("answer detail=%s", s_profiles.detail);
        return;
    }
    answer_show_lines(id, s, v, answer_line, NULL);
    profiles_answer_view_free(s, v);
}
static void answer_set(const char *sub, const char *arg)
{
    (void)sub;
    char set[TD_USB_ID_MAX], pair[160];
    if (!answer_set_word(&arg, set)) { return; }
    if (next_word(&arg, pair, sizeof(pair)) >= sizeof(pair) || *arg) { reply(ANSWER_USAGE); return; }
    char *eq = strchr(pair, '=');
    char value[TD_ANSWER_VALUE_MAX + 1];
    if (!eq || eq == pair || !answer_text_decode(eq + 1, value, sizeof(value))) {
        reply("error expected <key>=<value>, the value at most %u bytes", (unsigned)TD_ANSWER_VALUE_MAX);
        command_wipe(pair, sizeof(pair));
        return;
    }
    *eq = 0;
    answer_job_reply("set", profiles_answer_set(set, pair, value));
    command_wipe(value, sizeof(value));
    command_wipe(pair, sizeof(pair));
}

/* ---- HID: scripts under /tdongle/scripts and the live keyboard and mouse (hid_cmd.h, hid_runner.h) ---- */
/* `scripts [after=<name.ds>]`: the *.ds files under /tdongle/scripts, 16 at a time, by name. */
static void cmd_scripts(const char *arg)
{
    const char *after = "";
    if (arg[0] && (strncmp(arg, "after=", 6) || !hid_script_name_ok(arg + 6))) {
        reply("error expected nothing or after=<name.ds>");
        return;
    }
    if (arg[0]) { after = arg + 6; }
    esp_err_t err = profiles_scripts(after);
    if (err == ESP_OK) { err = worker_done(); }
    if (err != ESP_OK) {
        reply("scripts %s", esp_err_to_name(err));
        return;
    }
    static profiles_listing_t list;  // command task only
    profiles_listing_result(&list);
    reply("scripts result=%s count=%u total=%u invalid=%u more=%d", esp_err_to_name(list.result), list.page.count,
          list.page.total, list.page.invalid, list.page.more);
    if (list.result != ESP_OK) { reply("scripts detail=%s", list.detail); }
    for (unsigned i = 0; i < list.page.count; i++) {
        reply("scripts id=%s bytes=%llu", list.items[i].name, (unsigned long long)list.items[i].size);
    }
    if (list.page.more && list.page.count) { reply("scripts next=%s", list.items[list.page.count - 1].name); }
}
/* Read a script on the worker and compile it whole: *ops (malloc, *count operations) or, in *why, why not (result,
 * line, detail). The text is wiped and freed right after compiling; the operations' unused room is given back. */
static esp_err_t script_compile(const char *name, td_hid_op_t **ops, size_t *count, hid_status_t *why)
{
    *ops = NULL;
    *count = 0;
    memset(why, 0, sizeof(*why));
    char *text = NULL;
    size_t len = 0;
    esp_err_t err = profiles_script_read(name);
    if (err == ESP_ERR_INVALID_STATE) { strlcpy(why->detail, "the card is busy with another job", sizeof(why->detail)); }
    if (err == ESP_OK) { err = worker_done(); }
    if (err == ESP_OK) { err = profiles_script_take(&text, &len, why->detail, sizeof(why->detail)); }
    td_hid_error_t e = {0};
    if (err == ESP_ERR_INVALID_SIZE) {  /* longer than TD_HID_SCRIPT_MAX: refused as td_hid refuses it */
        hid_script_refused(hid_script_too_long(&e), &e, why);
        return ESP_ERR_INVALID_ARG;
    }
    if (err != ESP_OK) {
        strlcpy(why->result, "unreadable", sizeof(why->result));
        return err;
    }
    td_hid_op_t *buf = malloc(TD_HID_OPS_MAX * sizeof(*buf));  /* about 20 KiB, only for a run */
    td_hid_err_t rc = buf ? td_hid_parse(text, len, buf, TD_HID_OPS_MAX, count, &e) : TD_HID_OK;
    profiles_script_free(text, len);
    if (!buf) {
        strlcpy(why->result, "nomem", sizeof(why->result));
        snprintf(why->detail, sizeof(why->detail), "no %u bytes for the operations",
                 (unsigned)(TD_HID_OPS_MAX * sizeof(*buf)));
        return ESP_ERR_NO_MEM;
    }
    if (rc != TD_HID_OK) {
        command_wipe(buf, TD_HID_OPS_MAX * sizeof(*buf));
        free(buf);
        hid_script_refused(rc, &e, why);
        return ESP_ERR_INVALID_ARG;
    }
    td_hid_op_t *fit = *count ? realloc(buf, *count * sizeof(*buf)) : NULL;
    if (fit) { buf = fit; }
    *ops = buf;
    return ESP_OK;
}
/* `hid run <name.ds>`: compile the whole script, then open the gate for this channel and run it. */
static void hid_run(const char *sub, const char *name)
{
    if (!hid_script_name_ok(name)) {
        reply("error expected hid %s <name.ds>", sub);
        return;
    }
    td_hid_source_t source = s_source == SOURCE_USB ? TD_HID_SRC_USB : phone_trusted() ? TD_HID_SRC_PHONE
                                                                                       : TD_HID_SRC_NONE;
    if (source == TD_HID_SRC_NONE) {
        reply("hid run %s detail=only from a paired phone or the USB console", esp_err_to_name(ESP_ERR_NOT_ALLOWED));
        return;
    }
    hid_status_t now;
    hid_runner_status(&now);
    if (now.state != HID_STATE_IDLE) {  /* one activation at a time; its status is not overwritten */
        reply("hid run %s detail=HID output is %s", esp_err_to_name(ESP_ERR_INVALID_STATE), hid_state_name(now.state));
        return;
    }
    td_hid_op_t *ops;
    size_t count;
    hid_status_t why;
    esp_err_t err = script_compile(name, &ops, &count, &why);
    if (err == ESP_OK && (err = hid_runner_run(name, ops, count, source)) != ESP_OK) {
        strlcpy(why.result, "busy", sizeof(why.result));
        strlcpy(why.detail, "the output is held by another activation", sizeof(why.detail));
    }
    if (err != ESP_OK) { hid_runner_refused(name, why.result, why.line, why.detail); }
    reply("hid run %s", esp_err_to_name(err));
    hid_line();
}
/* `hid dry <name.ds>`: compile and run on an ideal clock; nothing is sent. Only the count, the end time and the
 * FNV-1a hash come back, as the host trace tool prints them (components/td_hid/tests/trace.c): the reports themselves
 * would spell out what a script types, and a script may type a password. */
static void hid_dry(const char *sub, const char *name)
{
    if (!hid_script_name_ok(name)) {
        reply("error expected hid %s <name.ds>", sub);
        return;
    }
    td_hid_op_t *ops;
    size_t count;
    hid_status_t why;
    esp_err_t err = script_compile(name, &ops, &count, &why);
    if (err != ESP_OK) {
        reply("hid dry %s line=%lu result=%s detail=%s", esp_err_to_name(err), (unsigned long)why.line, why.result,
              why.detail);
        return;
    }
    uint32_t reports = 0, ms = 0;
    uint32_t hash = td_hid_dry(ops, count, NULL, NULL, &reports, &ms);
    command_wipe(ops, count * sizeof(*ops));
    free(ops);
    reply("hid dry reports=%lu ms=%lu hash=%08lx", (unsigned long)reports, (unsigned long)ms, (unsigned long)hash);
}
/* `hid stop`: from any channel, at any time; the releases are sent even when nothing runs. */
static void hid_stop(const char *sub, const char *arg)
{
    (void)sub;
    (void)arg;
    hid_runner_stop();
    reply("hid stop %s", esp_err_to_name(ESP_OK));
    hid_line();
}
/* A live command (hid_cmd.h): only from the paired phone. Over USB it is refused: the keys would land on the computer
 * that runs the page, and automated tests talk to the development computer over USB. Typed text and keys never
 * appear in a reply (a refusal names only td_hid's reason). */
static void hid_live(const char *sub, const char *arg)
{
    if (!phone_trusted()) {
        reply("hid %s %s detail=live input only from a paired phone", sub, esp_err_to_name(ESP_ERR_NOT_ALLOWED));
        return;
    }
    hid_action_t a;
    td_hid_err_t code = TD_HID_OK;
    hid_live_result_t r = !strcmp(sub, "type") && strchr(arg, ' ') ? HID_LIVE_USAGE  /* a space is written | */
                                                                    : hid_live_build(sub, arg, &a, &code);
    if (r == HID_LIVE_USAGE) {
        reply("error expected %s", hid_live_usage(sub));
    } else if (r == HID_LIVE_REFUSED) {
        reply("hid %s %s detail=%s", sub, esp_err_to_name(ESP_ERR_INVALID_ARG), td_hid_err_name(code));
    } else if (r != HID_LIVE_OK) {
        reply("hid %s %s", sub, esp_err_to_name(ESP_ERR_NO_MEM));
    } else {
        esp_err_t err = hid_runner_live(&a);
        if (err == ESP_ERR_INVALID_STATE) {
            hid_status_t cur;
            hid_runner_status(&cur);
            if (cur.state == HID_STATE_RECEIVER) {
                reply("hid %s %s detail=HID output is %s", sub, esp_err_to_name(err), hid_state_name(cur.state));
            } else {
                reply("hid %s %s detail=a script is running, or the session is closing", sub, esp_err_to_name(err));
            }
        } else {
            reply("hid %s %s%s", sub, esp_err_to_name(err),
                  err == ESP_ERR_TIMEOUT ? " detail=earlier input is still being sent" : "");
        }
    }
}
/* `hid [<sub> <arg>]`: the status and td_usb_hid's counters (nonzero stays 0 on a device that never typed: the
 * releases every mount sends are all zero), or a subcommand row of main/commands.def (a script, stop, live input). */
static void cmd_hid(const char *arg)
{
    if (!arg[0]) {
        td_usb_hid_status_t h;
        td_usb_hid_status(&h);
        hid_line();
        reply("hid counters sent=%lu nonzero=%lu held=%lu refused=%lu dropped=%lu", (unsigned long)h.sent,
              (unsigned long)h.nonzero, (unsigned long)h.held, (unsigned long)h.refused, (unsigned long)h.dropped);
        return;
    }
    run_sub("hid", arg, "error expected hid, hid run|dry <name.ds>, hid stop, or hid key|type|move|click|wheel <args>");
}

/* ---- the card's files below /tdongle (main/fm_cmd.h) and reader mode (profiles.h) ---- */
/* Each link's current directory, bound to that link's session: a new session (a re-enumeration, another connection)
 * starts without one, so a page that lost its place is refused (why=no-cwd) rather than acting somewhere else. */
typedef struct {
    bool set;
    uint32_t session;
    uint32_t epoch;        /* profiles_reader_t.epoch when it was set: reader mode ending makes it stale too */
    char rel[FM_PATH_MAX];
} fm_cwd_t;
static fm_cwd_t s_cwd[2];  // indexed by source_t; command task only
static uint32_t reader_epoch(void)
{
    profiles_reader_t r;
    profiles_reader(&r);
    return r.epoch;
}
static fm_cwd_t *fm_cwd(void)
{
    fm_cwd_t *c = &s_cwd[s_source];
    if (c->set && (c->session != s_command_session || c->epoch != reader_epoch())) {
        c->set = false;
        c->rel[0] = 0;  /* never used again: a command needing it is refused (why=no-cwd) */
    }
    return c;
}
static void fm_cwd_line(void)
{
    fm_cwd_t *c = fm_cwd();
    char wire[FM_CWD_MAX];
    if (c->set && fm_rel_to_wire(c->rel, wire, sizeof(wire))) { reply("fm cwd=%s", wire); }
    else { reply("fm cwd=-"); }
}
static const char *fs_name(unsigned type)
{
    static const char *const names[] = {"-", "fat12", "fat16", "fat32", "exfat"};
    return type < sizeof(names) / sizeof(names[0]) ? names[type] : "-";
}
/* The head of a result line: "fm <sub> <result>", with " why=<key>" unless it is ESP_OK. */
static void fm_head(char *out, size_t n, const char *sub, esp_err_t err, td_fm_why_t why)
{
    if (err == ESP_OK) { snprintf(out, n, "fm %s %s", sub, esp_err_to_name(err)); }
    else { snprintf(out, n, "fm %s %s why=%s", sub, esp_err_to_name(err), td_fm_why_key(why)); }
}
/* A refusal decided here (not by td_fm): the result code is the one td_fm gives the same reason. */
static void fm_refused_why(const char *sub, td_fm_why_t why);
static void fm_refused(const char *sub, esp_err_t err, td_fm_why_t why)
{
    char head[96];
    fm_head(head, sizeof(head), sub, err, why);
    reply("%s", head);
}
static void fm_refused_why(const char *sub, td_fm_why_t why) { fm_refused(sub, td_fm_why_err(why), why); }
/* The request to fill for sub, or NULL (after the refusal) when the link has no current directory and sub needs one. */
static profiles_fm_req_t *fm_request(const char *sub, profiles_fm_op_t op, bool needs_cwd)
{
    if (needs_cwd && !fm_cwd()->set) {
        fm_refused_why(sub, TD_FM_WHY_NO_CWD);
        return NULL;
    }
    profiles_fm_req_t *q = profiles_fm_request(5000);
    if (!q) {
        fm_refused_why(sub, TD_FM_WHY_BUSY);
        return NULL;
    }
    if (needs_cwd && !fm_cwd()->set) {  /* again, now that no job runs: reader mode may have ended while it waited */
        fm_refused_why(sub, TD_FM_WHY_NO_CWD);
        return NULL;
    }
    memset(q, 0, sizeof(*q));
    q->op = op;
    return q;
}
/* Run the filled request on the worker; NULL (after the refusal) when it could not run at all. */
static const profiles_fm_res_t *fm_run(const char *sub)
{
    esp_err_t err = profiles_fm_run(15000);
    if (err == ESP_OK) { return profiles_fm_result(); }
    profiles_reader_t r;
    profiles_reader(&r);
    (void)err;
    fm_refused_why(sub, r.mode != PROFILES_READER_OFF ? TD_FM_WHY_READER : TD_FM_WHY_BUSY);
    return NULL;
}
/* The path of a name in this link's directory, or false (after the usage) when it does not fit. */
static bool fm_here(const char *name, char *out, size_t n, const char *usage)
{
    if (fm_join(fm_cwd()->rel, name, out, n)) { return true; }
    reply("%s", usage);
    return false;
}
#define FM_USAGE "error expected fm, or fm cd|ls|stat|mkdir|rm|mv|up|put|commit|abort|get|sum|df|close|clock <args>"
static void cmd_fm(const char *arg)
{
    if (arg[0]) { run_sub("fm", arg, FM_USAGE); return; }
    profiles_reader_t r;
    td_fm_state_t f;
    profiles_reader(&r);
    td_fm_state(&f);
    if (f.upload_active) {
        reply("fm state fs=%s write=%s session=%d up=%lu have=%llu size=%llu", fs_name(f.fs_type), fm_write_state(&r, &f),
              f.mounted, (unsigned long)f.upload_handle, (unsigned long long)f.upload_have,
              (unsigned long long)f.upload_size);
    } else {
        reply("fm state fs=%s write=%s session=%d up=- have=0 size=0", fs_name(f.fs_type), fm_write_state(&r, &f),
              f.mounted);
    }
    fm_cwd_line();
}
static void fm_cd(const char *sub, const char *arg)
{
    char wire[FM_CWD_MAX], abs[FM_PATH_MAX];
    profiles_fm_req_t *q;
    if (strlen(arg) >= sizeof(wire) || !fm_decode(arg, abs, sizeof(abs))) {
        reply("error expected fm cd /<path> (| for a space)");
        return;
    }
    if (!(q = fm_request(sub, PROFILES_FM_CD, false))) {
        fm_cwd_line();
        return;
    }
    if (!fm_abs_to_rel(abs, q->path, sizeof(q->path))) {
        fm_refused_why(sub, TD_FM_WHY_PATH);
        fm_cwd_line();
        return;
    }
    const profiles_fm_res_t *r = fm_run(sub);
    if (r) {
        fm_refused(sub, r->err, r->why);
        if (r->err == ESP_OK) {
            fm_cwd_t *c = fm_cwd();
            strlcpy(c->rel, q->path, sizeof(c->rel));
            c->session = s_command_session;
            c->epoch = reader_epoch();
            c->set = true;
        }
    }
    fm_cwd_line();
}
static void fm_ls(const char *sub, const char *arg)
{
    bool all;
    char after[FM_NAME_MAX];
    if (!fm_ls_args(arg, &all, after, sizeof(after))) { reply("error expected fm ls [all] [after=<name>]"); return; }
    profiles_fm_req_t *q = fm_request(sub, PROFILES_FM_LS, true);
    if (!q) { return; }
    strlcpy(q->path, fm_cwd()->rel, sizeof(q->path));
    strlcpy(q->after, after, sizeof(q->after));
    q->all = all;
    const profiles_fm_res_t *r = fm_run(sub);
    if (!r) { return; }
    char head[96];
    fm_head(head, sizeof(head), sub, r->err, r->why);
    const td_fm_page_t *p = &r->page;
    reply("%s count=%u total=%u dirs=%u hidden=%u long=%u more=%d", head, p->count, p->total, p->dirs, p->hidden,
          p->long_names, p->more);
    char line[COMMAND_REPLY_MAX + 1U];
    for (unsigned i = 0; r->err == ESP_OK && i < p->count; i++) {
        const td_fm_entry_t *e = &p->e[i];
        char kind = e->kind == TD_FM_KIND_DIR ? 'd' : e->kind == TD_FM_KIND_UPLOAD ? 'u' : 'f';
        if (fm_entry_line(line, sizeof(line), kind, e->id8, e->verified, e->size, e->fdate, e->ftime, e->name)) {
            reply("%s", line);
        }
    }
    char enc[FM_NAME_MAX];
    if (r->err == ESP_OK && p->more && p->count && fm_encode(p->e[p->count - 1].name, enc, sizeof(enc))) {
        reply("fm ls next=%s", enc);
    }
}
static void fm_stat(const char *sub, const char *arg)
{
    char name[FM_NAME_MAX];
    if (!fm_name_arg(arg, name, sizeof(name))) { reply("error expected fm stat <name>"); return; }
    profiles_fm_req_t *q = fm_request(sub, PROFILES_FM_STAT, true);
    if (!q || !fm_here(name, q->path, sizeof(q->path), "error expected fm stat <name>")) { return; }
    const profiles_fm_res_t *r = fm_run(sub);
    if (!r) { return; }
    if (r->err != ESP_OK) { fm_refused(sub, r->err, r->why); return; }
    const td_fm_entry_t *e = &r->entry;
    reply("fm stat %s id=%08lx", esp_err_to_name(ESP_OK), (unsigned long)e->fclust);
    char line[COMMAND_REPLY_MAX + 1U];
    char kind = e->kind == TD_FM_KIND_DIR ? 'd' : e->kind == TD_FM_KIND_UPLOAD ? 'u' : 'f';
    if (fm_entry_line(line, sizeof(line), kind, e->id8, e->verified, e->size, e->fdate, e->ftime, e->name)) {
        reply("%s", line);
    }
}
/* mkdir, rm and abort: a name in the current directory. */
static void fm_named(const char *sub, const char *arg, profiles_fm_op_t op)
{
    char name[FM_NAME_MAX], usage[48];
    snprintf(usage, sizeof(usage), "error expected fm %s <name>", sub);
    if (!fm_name_arg(arg, name, sizeof(name))) { reply("%s", usage); return; }
    profiles_fm_req_t *q = fm_request(sub, op, true);
    if (!q || !fm_here(name, q->path, sizeof(q->path), usage)) { return; }
    const profiles_fm_res_t *r = fm_run(sub);
    if (!r) { return; }
    char head[96];
    fm_head(head, sizeof(head), sub, r->err, r->why);
    if (op == PROFILES_FM_ABORT) { reply("%s removed=%u", head, r->removed); }
    else if (op == PROFILES_FM_RM && r->why == TD_FM_WHY_NOT_EMPTY) { reply("%s hidden=%u", head, r->hidden_left); }
    else { reply("%s", head); }
}
static void fm_mkdir(const char *sub, const char *arg) { fm_named(sub, arg, PROFILES_FM_MKDIR); }
static void fm_rm(const char *sub, const char *arg) { fm_named(sub, arg, PROFILES_FM_RM); }
static void fm_abort(const char *sub, const char *arg) { fm_named(sub, arg, PROFILES_FM_ABORT); }
static void fm_mv(const char *sub, const char *arg)
{
    char name[FM_NAME_MAX], dst[FM_PATH_MAX];
    bool abs;
    const char *usage = "error expected fm mv <name> <new name>|/<path>";
    if (!fm_mv_args(arg, name, sizeof(name), dst, sizeof(dst), &abs)) { reply("%s", usage); return; }
    profiles_fm_req_t *q = fm_request(sub, PROFILES_FM_MV, true);
    if (!q || !fm_here(name, q->path, sizeof(q->path), usage)) { return; }
    if (abs) { strlcpy(q->path2, dst, sizeof(q->path2)); }
    else if (!fm_here(dst, q->path2, sizeof(q->path2), usage)) { return; }
    const profiles_fm_res_t *r = fm_run(sub);
    if (r) { fm_refused(sub, r->err, r->why); }
}
static void fm_up(const char *sub, const char *arg)
{
    char name[FM_NAME_MAX], id8[FM_ID8_LEN + 1];
    uint64_t size;
    bool replace;
    const char *usage = "error expected fm up <name> <size> <id8> [replace]";
    if (!fm_up_args(arg, name, sizeof(name), &size, id8, &replace)) { reply("%s", usage); return; }
    profiles_fm_req_t *q = fm_request(sub, PROFILES_FM_UP, true);
    if (!q || !fm_here(name, q->path, sizeof(q->path), usage)) { return; }
    q->size = size;
    q->replace = replace;
    memcpy(q->id8, id8, sizeof(q->id8));
    const profiles_fm_res_t *r = fm_run(sub);
    if (!r) { return; }
    if (r->err == ESP_OK) {
        reply("fm up %s h=%lu have=%llu st=%c", esp_err_to_name(ESP_OK), (unsigned long)r->handle,
              (unsigned long long)r->have, r->verified ? 'k' : 'p');
        return;
    }
    char head[96], enc[FM_NAME_MAX];
    fm_head(head, sizeof(head), sub, r->err, r->why);
    td_fm_state_t f;
    td_fm_state(&f);
    if (r->why == TD_FM_WHY_BUSY && f.upload_active && fm_encode(f.upload_name, enc, sizeof(enc))) {
        reply("%s detail=%s", head, enc);  /* the upload under way, so the page can say which */
    } else {
        reply("%s", head);
    }
}
static void fm_put(const char *sub, const char *arg)
{
    uint32_t handle;
    uint64_t off;
    const char *b64;
    if (!fm_put_args(arg, &handle, &off, &b64)) { reply("error expected fm put <h> <offset> <base64>"); return; }
    profiles_fm_req_t *q = fm_request(sub, PROFILES_FM_PUT, false);
    if (!q) { return; }
    if (!fm_b64_decode(b64, strlen(b64), q->data, sizeof(q->data), &q->data_len) || !q->data_len) {
        reply("error expected fm put <h> <offset> <base64> (RFC 4648, padded)");
        return;
    }
    q->handle = handle;
    q->off = off;
    const profiles_fm_res_t *r = fm_run(sub);
    if (!r) { return; }
    char head[96];
    fm_head(head, sizeof(head), sub, r->err, r->why);
    reply("%s have=%llu", head, (unsigned long long)r->have);
}
static void fm_commit(const char *sub, const char *arg)
{
    uint32_t handle;
    int64_t t;
    bool have_t;
    profiles_fm_req_t *q = fm_request(sub, PROFILES_FM_COMMIT, false);
    if (!q) { return; }
    if (!fm_commit_args(arg, &handle, q->sha256, &t, &have_t)) {
        reply("error expected fm commit <h> <sha256> [t=<seconds>]");
        return;
    }
    q->handle = handle;
    q->mtime = have_t ? t : 0;
    const profiles_fm_res_t *r = fm_run(sub);
    if (!r) { return; }
    char head[96];
    fm_head(head, sizeof(head), sub, r->err, r->why);
    reply("%s done=%d hashed=%llu size=%llu", head, r->done, (unsigned long long)r->hashed,
          (unsigned long long)r->size);
}
/* `fm get <name> <off> <len>`: the bytes as `fm d` lines, about a second's worth at most, then the line that says how
 * many were sent and their CRC-32, so the page can check each piece and ask for the rest. */
static void fm_get(const char *sub, const char *arg)
{
    char name[FM_NAME_MAX];
    uint64_t off;
    uint32_t len;
    const char *usage = "error expected fm get <name> <offset> <length 1-16384>";
    if (!fm_get_args(arg, name, sizeof(name), &off, &len)) { reply("%s", usage); return; }
    profiles_fm_req_t *q = fm_request(sub, PROFILES_FM_GET, true);
    if (!q || !fm_here(name, q->path, sizeof(q->path), usage)) { return; }
    q->off = off;
    q->len = len;
    s_patient = true;  /* data lines, then the summary and #done: all wait as long as a data line may */
    const profiles_fm_res_t *r = fm_run(sub);
    if (!r) { return; }
    uint8_t *buf = profiles_fm_take_data();  /* now this task's: nothing on the worker frees it */
    if (!buf && r->err == ESP_OK && r->got) { fm_refused_why(sub, TD_FM_WHY_BUSY); return; }
    size_t sent = 0;
    uint32_t crc = 0;
    int64_t start = esp_timer_get_time();
    char line[COMMAND_REPLY_MAX + 1U];
    while (r->err == ESP_OK && sent < r->got) {
        size_t take = r->got - sent < FM_B64_LINE / 4U * 3U ? r->got - sent : FM_B64_LINE / 4U * 3U;
        memcpy(line, "fm d ", 5);
        if (!fm_b64_encode(buf + sent, take, line + 5, sizeof(line) - 5) || emit(DATA_WAIT_MS, line) != ESP_OK) { break; }
        crc = fm_crc32(crc, buf + sent, take);
        sent += take;
        if (esp_timer_get_time() - start >= 1000000) { break; }  /* the rest in the next command: hid stop waits */
    }
    free(buf);
    char head[96];
    fm_head(head, sizeof(head), sub, r->err, r->why);
    reply("%s off=%llu n=%u size=%llu id=%08lx crc=%08lx", head, (unsigned long long)off, (unsigned)sent,
          (unsigned long long)r->size, (unsigned long)r->id, (unsigned long)crc);
}
static void fm_sum(const char *sub, const char *arg)
{
    char name[FM_NAME_MAX];
    if (!fm_name_arg(arg, name, sizeof(name))) { reply("error expected fm sum <name>"); return; }
    profiles_fm_req_t *q = fm_request(sub, PROFILES_FM_SUM, true);
    if (!q || !fm_here(name, q->path, sizeof(q->path), "error expected fm sum <name>")) { return; }
    const profiles_fm_res_t *r = fm_run(sub);
    if (!r) { return; }
    char head[96];
    fm_head(head, sizeof(head), sub, r->err, r->why);
    if (r->err == ESP_OK && r->done) {
        char hex[65];
        fm_hex(r->sha256, sizeof(r->sha256), hex);
        reply("%s done=1 sha256=%s size=%llu id=%08lx", head, hex, (unsigned long long)r->size, (unsigned long)r->id);
    } else {
        reply("%s done=0 hashed=%llu size=%llu", head, (unsigned long long)r->hashed, (unsigned long long)r->size);
    }
}
static void fm_df(const char *sub, const char *arg)
{
    (void)arg;
    profiles_fm_req_t *q = fm_request(sub, PROFILES_FM_DF, false);
    if (!q) { return; }
    const profiles_fm_res_t *r = fm_run(sub);
    if (!r) { return; }
    char head[96], free_text[24] = "-";
    fm_head(head, sizeof(head), sub, r->err, r->why);
    if (r->done) { snprintf(free_text, sizeof(free_text), "%llu", (unsigned long long)r->free_bytes); }
    td_fm_state_t f;
    td_fm_state(&f);
    reply("%s done=%d pct=%u free=%s total=%llu fs=%s", head, r->done, r->pct, free_text,
          (unsigned long long)r->total_bytes, fs_name(f.fs_type));
}
static void fm_close(const char *sub, const char *arg)
{
    (void)arg;
    profiles_fm_req_t *q = fm_request(sub, PROFILES_FM_CLOSE, false);
    if (!q) { return; }
    const profiles_fm_res_t *r = fm_run(sub);
    if (r) { fm_refused(sub, r->err, r->why); }
}
static void fm_clock(const char *sub, const char *arg)
{
    int64_t t;
    if (!fm_clock_args(arg, &t)) { reply("error expected fm clock <local seconds since 1970>"); return; }
    td_fm_set_clock(t, esp_timer_get_time());
    reply("fm %s %s", sub, esp_err_to_name(ESP_OK));
}
#define READER_USAGE "error expected reader, or reader on|ro|off"
static void cmd_reader(const char *arg)
{
    if (arg[0]) { run_sub("reader", arg, READER_USAGE); return; }
    profiles_reader_t r;
    profiles_reader(&r);
    reply("reader mode=%s result=%s detail=%s", reader_mode_name(r.mode), esp_err_to_name(r.result), r.detail);
}
/* `reader on|ro|off`: queued like a mount; the switch re-enumerates USB, and the page reads `profile` until it is done.
 * A disk the computer holds is never switched (the reader included): every disk is ejected there first. */
static void reader_set(const char *sub, const char *arg)
{
    (void)arg;
    td_usb_status_t s;
    td_usb_status(&s);
    if (s.mounted && !s.ejected) {
        reply("reader %s %s detail=%s", sub, esp_err_to_name(ESP_ERR_INVALID_STATE), PROFILES_HELD_ALL);
        return;
    }
    esp_err_t err = !strcmp(sub, "off") ? profiles_reader_off() : profiles_reader_on(!strcmp(sub, "on"));
    reply("reader %s %s", sub, esp_err_to_name(err));
}
#endif
/* Which SCSI commands the computer sent since the disk or disc was presented: how a host really drives it. */
static void cmd_scsi(const char *arg)
{
    (void)arg;
    static uint32_t counts[256];  // command task only
    td_usb_scsi_counts(counts);
    char line[160] = "scsi";
    for (unsigned op = 0; op < 256; op++) {
        if (!counts[op]) { continue; }
        char word[24];
        snprintf(word, sizeof(word), " %02x=%lu", op, (unsigned long)counts[op]);
        if (strlen(line) + strlen(word) >= 100) { reply("%s", line); strlcpy(line, "scsi", sizeof(line)); }
        strlcat(line, word, sizeof(line));
    }
    reply("%s", line);
}
static void cmd_reinsert(const char *arg) { (void)arg; reply("reinsert %s", esp_err_to_name(td_usb_reinsert())); }
static void cmd_reboot(const char *arg) { if (safe_to_reset(arg)) { restart(false); } }
static void cmd_download(const char *arg) { if (safe_to_reset(arg)) { restart(true); } }
#if CONFIG_BT_NIMBLE_ENABLED
/* The phone's loader asks for the control page: gzip, base64, in lines that fit a reply. */
static void cmd_page(const char *arg)
{
    (void)arg;
    size_t total = strlen(td_page_b64);
    reply("page gzip=%u b64=%u", (unsigned)TD_PAGE_GZIP_BYTES, (unsigned)total);
    for (size_t at = 0; at < total; at += 150) {
        char line[160];
        snprintf(line, sizeof(line), "p %.150s", td_page_b64 + at);
        if (emit(5000, line) != ESP_OK) { break; }
    }
}
static void cmd_ble(const char *arg)
{
    (void)arg;
    td_ble_status_t b;
    td_ble_status(&b);
    reply("ble started=%d error=%s name=%s persistent=%d bonds=%d", b.started, esp_err_to_name(s_ble_error),
          b.name, b.persistent, b.bonds);
    reply("ble advertising=%d connected=%d subscribed=%d encrypted=%d authenticated=%d bonded=%d pairing=%d mtu=%u",
          b.advertising, b.connected, b.subscribed, b.encrypted, b.authenticated, b.bonded, b.passkey_active, b.mtu);
    reply("ble commands=%lu rx_overflow=%lu tx_dropped=%lu", (unsigned long)b.commands,
          (unsigned long)b.rx_overflow, (unsigned long)b.tx_dropped);
    reply("ble links connects=%lu disconnects=%lu last_disconnect=%d enc_changes=%lu last_enc=%d",
          (unsigned long)b.connects, (unsigned long)b.disconnects, b.last_disconnect_reason,
          (unsigned long)b.enc_changes, b.last_enc_status);
    reply("ble subscribe_events=%lu last_reason=%u last_cur=%u drops stale=%lu link=%lu unsubscribed=%lu",
          (unsigned long)b.subscribe_events, b.last_subscribe_reason, b.last_subscribe_cur,
          (unsigned long)b.drop_stale, (unsigned long)b.drop_link, (unsigned long)b.drop_unsubscribed);
    reply("ble tx waits=%lu max_wait=%lu giveups=%lu timeouts=%lu errors=%lu last_rc=%d itvl=%u lat=%u tmo=%u",
          (unsigned long)b.tx_waits, (unsigned long)b.tx_wait_max, (unsigned long)b.tx_giveups,
          (unsigned long)b.tx_timeouts, (unsigned long)b.tx_errors, b.tx_last_rc,
          b.conn_itvl, b.conn_latency, b.conn_timeout);
}
#ifndef TD_RECOVERY_ONLY
static void bt_reply_line(void *ctx, const char *line) { (void)ctx; reply("%s", line); }
static void cmd_bt(const char *arg) { bt_cmd_exec(arg, bt_reply_line, NULL); }
static void bt_sub(const char *sub, const char *arg) { bt_cmd_exec_sub(sub, arg, bt_reply_line, NULL); }
#endif
#endif
static void cmd_help(const char *arg);
static const command_t s_commands[] = {
#define COMMAND(name, arg, perm, handler, echo, subs) {name, arg, perm, handler, echo, subs},
#define SUB(command, name, arg, perm, echo, handler)
#include "commands.def"
#undef COMMAND
#undef SUB
};
/* Whether the command being run may use a row of perm (the table's permission column, commands.h); otherwise the
 * refusal is the reply. */
static bool perm_allows(command_perm_t perm, const char *name, const char *sub)
{
    if (command_perm_ok(perm, s_source == SOURCE_USB, phone_trusted())) { return true; }
    if (perm == CMD_PERM_USB) {
        reply("error USB only");
    } else {
        char line[COMMAND_REPLY_MAX + 1U];
        command_perm_refusal(name, sub, line, sizeof(line));
        reply("%s", line);
    }
    return false;
}
#ifndef TD_RECOVERY_ONLY
static const command_sub_t s_subs[] = {
#define COMMAND(name, arg, perm, handler, echo, subs)
#define SUB(command, name, arg, perm, echo, handler) {command, name, arg, perm, echo, handler},
#include "commands.def"
#undef COMMAND
#undef SUB
};
/* A command with subcommands: its first word picks the row, the words after it (any spaces skipped) are the row's
 * argument. Anything else gets the command's usage; a row the link may not run gets the table's refusal. */
static void run_sub(const char *command, const char *arg, const char *usage)
{
    size_t len = strcspn(arg, " ");
    const char *rest = arg + len;
    while (*rest == ' ') { rest++; }
    const command_sub_t *s = len ? command_sub_find(s_subs, sizeof(s_subs) / sizeof(s_subs[0]), command, arg, len)
                                 : NULL;
    if (!s || (s->arg == COMMAND_ARG_NONE && *rest) || (s->arg == COMMAND_ARG_REQUIRED && !*rest)) {
        reply("%s", usage);
        return;
    }
    if (!perm_allows(s->perm, command, s->name)) { return; }
    s->run(s->name, rest);
}
#endif
#define COMMAND_COUNT (sizeof(s_commands) / sizeof(s_commands[0]))
static void cmd_help(const char *arg)
{
    (void)arg;
    char line[160] = "commands";
    for (size_t i = 0; i < COMMAND_COUNT; i++) {
        const command_t *c = &s_commands[i];
        char word[48];
        snprintf(word, sizeof(word), " %s%s%s", c->name,
                 c->arg == COMMAND_ARG_REQUIRED ? " <arg>" : c->arg == COMMAND_ARG_OPTIONAL ? " [arg]" : "",
                 c->perm != CMD_PERM_USB ? "*" : "");
        if (strlen(line) + strlen(word) >= 100) { reply("%s", line); strlcpy(line, "commands", sizeof(line)); }
        strlcat(line, word, sizeof(line));
    }
    reply("%s", line);
    reply("commands * = also over Bluetooth; activate [id=<id>]; reboot|download [force]");
#ifndef TD_RECOVERY_ONLY
    reply("commands images [after=<image-id>] lists 16 at a time; ids write each space as |");
    reply("commands mount <image-id> [rw]; umount; scan refreshes profiles and images");
    reply("commands a read-only image is presented again at power-on; boot shows it, boot clear forgets it");
    reply("commands trace [live|clear]: what the computer's USB storage driver did, kept for after a failure");
    reply("commands tools [on|off]: the tools disk (control page), after any answer disk; the button shows it for this power-on");
    reply("commands drive: eject opens the tray (or asks the computer); mount <iso> into the open tray; close");
    reply("commands answers [after=<set>]; answer show <set>; answer on <set>|off: the answer disk, before the tools disk");
    reply("commands answer set <set> <key>=<value>: stored in the dongle, | for a space, %%XX any byte; never shown");
    reply("commands scripts [after=<name.ds>]: /tdongle/scripts; hid: status; hid run <name.ds>; hid stop, or BOOT while it runs");
    reply("commands hid dry <name.ds>: the reports a script makes, sent nowhere (reports, end ms, FNV-1a hash)");
    reply("commands paired phone only: hid key <keys>; hid type <text> (| a space, %%XX any byte); hid wheel <n>");
    reply("commands paired phone only: hid move <dx> <dy> [left+right+middle]; hid click left|right|middle");
#if CONFIG_BT_NIMBLE_ENABLED
    reply("commands bt: receiver status; bt scan|found|peers; bt pair <addr> [pub|rnd]; bt connect|forget <addr>");
    reply("commands bt disconnect <addr>|all; bt receiver on|off|dry");
#endif
    reply("commands fm: the card's files below /tdongle; fm cd /<path>; fm ls [all] [after=<name>]; fm stat|mkdir|rm <name>");
    reply("commands fm mv <name> <new>|/<path>; fm up/put/commit/abort: uploads; fm get|sum: downloads; fm df|close");
    reply("commands reader [on|ro|off]: the whole card as a USB card reader until the computer ejects it");
    reply("commands * = also from a phone; changing the card, fm get|sum and reader on|ro|off only from a paired one");
    reply("commands a command is at most %u bytes, so that its #done line fits", (unsigned)COMMAND_LINE_MAX);
#endif
    reply("commands a disk the computer has mounted is never switched: eject it there first");
}
static void run_command(const char *text, source_t source, uint32_t session)
{
    s_source = source;
    s_command_session = session;
    const char *arg = "";
    const command_t *c = NULL;
    if (!command_fits(text)) { reply("error command longer than %u bytes", (unsigned)COMMAND_LINE_MAX); }
    else if (!(c = command_find(s_commands, COMMAND_COUNT, text, &arg))) { reply("error unknown command"); }
    else if (perm_allows(c->perm, c->name, NULL)) { c->run(arg); }
    char done[COMMAND_REPLY_MAX + 1U];
    command_done_echo(text, done, sizeof(done));  /* whole for every command that ran, except an answer value */
    reply("%s", done);
    s_patient = false;
    s_source = SOURCE_USB;
    s_command_session = 0;
}

/* ---- screen: one status page; the phone page and CDC are the controls ---- */
static void display(void)
{
    td_usb_status_t s;
    td_usb_status(&s);
    profiles_status(&s_profiles);
    char line[64];  // rows show 32 columns; room for the longest id + suffix
#ifdef TD_RECOVERY_ONLY
    td_board_row(0, "T-Dongle READ-ONLY RECOVERY", CYAN);
#else
    td_board_row(0, "T-Dongle USB Tool v0.7", CYAN);
#endif
#if CONFIG_BT_NIMBLE_ENABLED
    td_ble_status_t b;
    td_ble_status(&b);
    if (b.passkey_active) {
        td_board_row(1, "", DIM);
        td_board_row(2, "Bluetooth pairing", WHITE);
        td_board_row(3, "Type this code on the phone:", DIM);
        td_board_row(4, "", DIM);
        snprintf(line, sizeof(line), "          %06lu", (unsigned long)b.passkey);
        td_board_row(5, line, WARN);
        for (int row = 6; row < 10; row++) { td_board_row(row, "", DIM); }
        return;
    }
#ifndef TD_RECOVERY_ONLY
    td_ble_hid_status_t bh;
    td_ble_hid_status(&bh);
    if (bh.hid_passkey_active) {
        td_board_row(1, "", DIM);
        td_board_row(2, "Pair BLE keyboard", WHITE);
        snprintf(line, sizeof(line), "Type on %.23s:", bh.hid_passkey_peer[0] ? bh.hid_passkey_peer : "the device");
        td_board_row(3, line, DIM);
        td_board_row(4, "", DIM);
        snprintf(line, sizeof(line), "          %06lu", (unsigned long)bh.hid_passkey);
        td_board_row(5, line, WARN);
        td_board_row(6, "then press Enter", DIM);
        for (int row = 7; row < 10; row++) { td_board_row(row, "", DIM); }
        return;
    }
#endif
#endif
#ifndef TD_RECOVERY_ONLY
    if (s_buttons.page != BUTTONS_STATUS) {  /* the key page or the key check, rendered from main/buttons.def */
        buttons_line_t lines[TD_BOARD_ROWS];
        if (s_buttons.page == BUTTONS_KEYS) { buttons_key_page(lines); }
        else { buttons_check_page(&s_buttons, lines); }
        for (int row = 0; row < TD_BOARD_ROWS; row++) { td_board_row(row, lines[row], row ? WHITE : CYAN); }
        td_board_led(s.ejected ? 2 : 0, s.mounted ? 2 : 0, s.mounted ? 0 : 2);
        return;
    }
#endif
#if CONFIG_BT_NIMBLE_ENABLED
    if (b.started) { snprintf(line, sizeof(line), "BT %s", b.name); }
    else { snprintf(line, sizeof(line), "BT off: %s", esp_err_to_name(s_ble_error)); }
    td_board_row(1, line, b.started ? WHITE : WARN);
    td_board_row(2, b.connected && b.authenticated ? "Phone: connected" : b.connected ? "Phone: connecting"
                                                                                       : "Phone: not connected",
                 b.connected ? WHITE : DIM);
#else
    td_board_row(1, "Control: USB serial only", DIM);
    td_board_row(2, "", DIM);
#endif
    const td_usb_lun_status_t *d = &s.lun[0];
    if (d->reader) {  /* the whole card is the computer's: say so plainly */
        snprintf(line, sizeof(line), "Card reader%s%s", d->writable ? " rw" : " ro", s.publishing ? " (switching)" : "");
    } else {
        snprintf(line, sizeof(line), "%s: %.40s%s%s",
                 !d->cdrom ? "Disk" : d->disc == 1 ? "CD" : d->disc == 2 ? "DVD" : "Drive", s.profile_id,
                 d->writable ? " rw" : "", s.publishing ? " (switching)" : "");
    }
    td_board_row(3, line, d->writable ? WARN : WHITE);  /* a writable image: the computer can change the card */
    td_board_row(4, !s.mounted ? "PC: not connected" : d->cdrom && d->tray_open ? "PC: tray open"
                    : d->ejected ? "PC: disk ejected" : d->cdrom ? "PC: using the disc" : "PC: using the disk", WHITE);
    const td_image_page_t *images = &s_images_view;
    profiles_images_result(&s_images_view);  /* any page: total and invalid count the whole card */
    if (s_profiles.busy) { snprintf(line, sizeof(line), "TF: reading..."); }
    else if (s_profiles.catalog.invalid || images->invalid) {
        snprintf(line, sizeof(line), "TF: %u images, %u bad", images->total, s_profiles.catalog.invalid + images->invalid);
    } else { snprintf(line, sizeof(line), "TF: %u images", images->total); }
    td_board_row(5, line, WHITE);
    td_board_row(6, s_profiles.detail, DIM);
    profiles_boot_t boot;
    profiles_boot(&boot);
    bool boot_failed = boot.result != ESP_OK && boot.result != ESP_ERR_NOT_FOUND && boot.result != ESP_ERR_NOT_SUPPORTED;
    if (!boot.next_known) { snprintf(line, sizeof(line), "Boot: record unreadable"); }
    else { snprintf(line, sizeof(line), "Boot: %.40s%s", boot.next[0] ? boot.next : "built-in", boot_failed ? " (not found)" : ""); }
    td_board_row(7, line, boot_failed || !boot.next_known ? WARN : DIM);
#ifndef TD_RECOVERY_ONLY
    /* The last row always names what the button does now, from main/buttons.def: each gesture in turn, every 2 s.
     * While HID output runs, row 8 shows it and any press stops it (and does nothing else). Compute row 8 once so
     * it is never drawn twice on the LCD. */
    bool output = td_usb_hid_is_open();
    if (output) {
        hid_status_t hid;
        hid_runner_status(&hid);
        if (hid.state == HID_STATE_RUNNING) {
            snprintf(line, sizeof(line), "HID: %.18s line %lu", hid.script, (unsigned long)hid.line);
        } else if (hid.state == HID_STATE_RECEIVER) {
#if CONFIG_BT_NIMBLE_ENABLED
            snprintf(line, sizeof(line), "HID: BLE receiver (%u)", (unsigned)bh.connected_count);
#else
            snprintf(line, sizeof(line), "HID: BLE receiver");
#endif
        } else {
            snprintf(line, sizeof(line), "HID: phone keyboard+mouse");
        }
        td_board_row(8, line, WARN);
    } else {
#if CONFIG_BT_NIMBLE_ENABLED
        profiles_tools_t tools;
        profiles_tools_state(&tools);
        const char *tools_text = tools.pending ? "Tools disk: eject disks to apply" : tools.shown ? "Tools disk: shown"
                                 : "Tools disk: hidden";
        td_board_row(8, b.started && !b.persistent ? "Pairing is not saved (NVS)" : tools_text,
                     b.started && !b.persistent ? WARN : DIM);
#else
        td_board_row(8, "Recovery: hold BOOT + plug in", DIM);
#endif
    }
    buttons_line_t keys;
    buttons_status_line(output, (unsigned)(esp_timer_get_time() / 2000000), keys);
    td_board_row(9, keys, output ? WARN : DIM);
#else
#if CONFIG_BT_NIMBLE_ENABLED
    profiles_tools_t tools;
    profiles_tools_state(&tools);
    const char *tools_text = tools.pending ? "Tools disk: eject disks to apply" : tools.shown ? "Tools disk: shown"
                             : "Tools disk: hidden";
    td_board_row(8, b.started && !b.persistent ? "Pairing is not saved (NVS)" : tools_text,
                 b.started && !b.persistent ? WARN : DIM);
#else
    td_board_row(8, "Recovery: hold BOOT + plug in", DIM);
#endif
    td_board_row(9, "HID off - TF read-only", DIM);
#endif
    td_board_led(s.ejected ? 2 : 0, s.mounted ? 2 : 0, s.mounted ? 0 : 2);
}

void app_main(void)
{
    ESP_ERROR_CHECK(td_board_init());
    td_board_row(0, "Starting USB...", CYAN);
    td_board_row(1, "HID silent until asked", DIM);
    /* Bluetooth bonds and the power-on image live in NVS. It is never erased here, whatever init says: a
     * failure only means nothing is remembered (`boot` and the screen say so). */
    s_nvs_error = nvs_flash_init();
    if (xTaskCreatePinnedToCore(sd_worker, "td_sd", 4096, NULL, 3, &s_sd_worker, 1) != pdPASS) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }
    trace_store_init();  /* the flight recorder, before USB presents anything */
    td_usb_media_t boot = {0};
    bool have_boot = false;
    ESP_ERROR_CHECK(profiles_init(&boot, &have_boot));
    esp_err_t usb = td_usb_start_with(have_boot ? &boot : NULL);
    if (usb != ESP_OK && have_boot) {  /* never stop for the remembered image: the built-in disk instead */
        profiles_boot_refused(usb);
        usb = td_usb_start_with(NULL);
    }
    ESP_ERROR_CHECK(usb);
    /* No unconditional profiles_scan() here: a boot-time scan mounts FatFs twice and walks the card on the
     * single Core-1 worker while UEFI/OS may already be reading LUN 0. The worker runs one lazy scan once
     * the USB bus has been idle for 3 s with no streamed image mounted, and commands (`scan`, `images`,
     * `answers`, `scripts`, `select`) read or scan on demand. */
#ifndef TD_RECOVERY_ONLY
    ESP_ERROR_CHECK(hid_runner_init());
#endif
#if CONFIG_BT_NIMBLE_ENABLED
#ifndef TD_RECOVERY_ONLY
    td_ble_set_disconnect_hook(hid_runner_link_lost);  /* the phone's link going down stops output it started */
    td_ble_hid_set_sink(hid_runner_rx_sink, NULL);     /* non-blocking BLE HID receiver -> USB HID gate */
#endif
    s_ble_error = td_ble_start();  // USB keeps working without Bluetooth; the screen shows the error
#endif
    int64_t next_draw = 0;
#if CONFIG_BT_NIMBLE_ENABLED
    bool pairing = false;
#ifndef TD_RECOVERY_ONLY
    bool hid_pairing = false;
#endif
#endif
#ifndef TD_RECOVERY_ONLY
    bool hid_open = false;
#endif
    for (;;) {
        char text[160];
        uint32_t session;
        bool ran = false;
        if (td_usb_command(text, sizeof(text), 0, &session)) {
            run_command(text, SOURCE_USB, session);
            ran = true;
        }
#if CONFIG_BT_NIMBLE_ENABLED
        if (td_ble_command(text, sizeof(text), 0, &session)) {
            run_command(text, SOURCE_BLE, session);
            ran = true;
        }
        td_ble_status_t b;
        td_ble_status(&b);
        if (b.passkey_active != pairing) { pairing = b.passkey_active; next_draw = 0; }  // show the code at once
#ifndef TD_RECOVERY_ONLY
        td_ble_hid_status_t bh;
        td_ble_hid_status(&bh);
        if (bh.hid_passkey_active != hid_pairing) { hid_pairing = bh.hid_passkey_active; next_draw = 0; }
#endif
#endif
#ifndef TD_RECOVERY_ONLY
        uint32_t held_ms;
        td_board_press_t press = td_board_button_event(&held_ms);
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        bool output = td_usb_hid_is_open();
        /* A press that stopped HID output (td_usb_hid's GPIO0 interrupt) is only that: no tools disk, no page change.
         * Any other press does what its row of main/buttons.def says for the page shown (buttons.h). */
        if (press != TD_BOARD_PRESS_NONE && !td_usb_hid_press_consumed()) {
            buttons_action_t action = buttons_press(&s_buttons, output, press, held_ms, now_ms);
            if (action == BUTTONS_TOOLS) { profiles_tools_session(); }
            else if (action == BUTTONS_STOP_HID) { td_usb_hid_stop(TD_HID_STOP_BUTTON); }
        }
        bool moved = buttons_tick(&s_buttons, output, now_ms);  /* every loop: the idle return and output's status page */
        if (press != TD_BOARD_PRESS_NONE || moved) { next_draw = 0; }
        if (output != hid_open) { hid_open = output; next_draw = 0; }  /* the button's role changed */
#endif
        int64_t now = esp_timer_get_time();
        if (now >= next_draw) { display(); next_draw = now + 500000; }
        if (!ran) { vTaskDelay(pdMS_TO_TICKS(5)); }
    }
}
