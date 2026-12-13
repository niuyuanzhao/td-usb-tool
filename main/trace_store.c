#include "trace_store.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "td_readahead.h"
#include "td_usb.h"

/* RTC slow memory: not part of the heap (the 128 KiB legacy profile needs every byte of the largest block), and
 * kept across a restart. s_snap is worker-only (built under s_lock, written to NVS outside it); `trace` dumps
 * allocate a transient buffer and release s_lock before emitting, so no permanent DRAM is pinned for dumps. */
RTC_NOINIT_ATTR static td_trace_t s_trace;
#ifndef TD_RECOVERY_ONLY
RTC_NOINIT_ATTR static td_trace_snap_t s_snap;  // storage worker only: built under s_lock, written to NVS outside it
#endif
static SemaphoreHandle_t s_lock;
/* All metadata below is guarded by s_lock. */
static uint32_t s_saved_seq;         // anomaly_seq at the last save
#ifndef TD_RECOVERY_ONLY
static uint32_t s_last_save_ms;      // timestamp of the last save
static uint32_t s_saved_total;       // s_trace.total at init/clear/last examination
static uint32_t s_saved_non_handoff; // non-handoff anomaly count at init/clear/last examination
static uint32_t s_saved_reasons;     // reasons bitmask at init/clear/last examination
static uint32_t s_acked_seq;         // anomaly_seq last examined (saved, or found to be handoff only)
#endif
static uint32_t s_clear_gen;         // bumped on trace_store_clear so an in-flight NVS write cannot overwrite clear state
static bool s_saved_before;
static bool s_have_first;            // "first" exists in NVS
static esp_err_t s_save_err;         // last NVS write

/* NVS writes block SPI flash (and therefore cache fetches on both cores). Only flush a snapshot once the
 * USB mass-storage transport has been idle for 10 s, never mid-burst, and at least 10 s after the last save. */
#define IDLE_MS TD_TRACE_SAVE_IDLE_MS
#define MIN_GAP_MS TD_TRACE_SAVE_GAP_MS

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

uint32_t trace_store_last_ms(void) { return s_trace.last_ms; }
bool trace_store_cmd_open(void) { return s_trace.open != 0U; }

#ifndef TD_RECOVERY_ONLY
/* Non-handoff anomaly counters directly tracked by td_trace_t (all anomaly kinds except TD_TRACE_R_HANDOFF and
 * TD_TRACE_R_UA; UA is also checked via s_trace.reasons and the ring tail below). */
static uint32_t non_handoff_counts(const td_trace_t *tr)
{
    return tr->counts.phase + tr->counts.medium + tr->counts.msr + tr->counts.bad_cbw;
}

/* True if any real (non-handoff) anomaly occurred since init/clear/last save.
 * TD_TRACE_R_HANDOFF (a normal UEFI-to-OS bus reset after commands ran) increments anomaly_seq in td_trace.c
 * but must not trigger an NVS flash write by itself. */
static bool has_non_handoff_anomaly(const td_trace_t *tr)
{
    if (non_handoff_counts(tr) != s_saved_non_handoff) {
        return true;
    }
    if (((tr->reasons & ~s_saved_reasons) & ~TD_TRACE_R_HANDOFF) != 0U) {
        return true;
    }
    /* Catch repeated UA 28h (medium changed) after TD_TRACE_R_UA was already set in tr->reasons. */
    uint32_t added = tr->total - s_saved_total;
    if (added > TD_TRACE_LIVE) {
        added = TD_TRACE_LIVE;
    }
    for (uint32_t i = 0; i < added; i++) {
        const td_trace_rec_t *r = td_trace_latest(tr, added, i);
        if (r && r->kind == TD_TRACE_CMD && r->status == 1U && r->key == 0x06U && r->asc == 0x28U) {
            return true;
        }
    }
    return false;
}
#endif

static esp_err_t snap_load(const char *key, td_trace_snap_t *dst)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("tdtrace", NVS_READONLY, &nvs);
    if (err != ESP_OK) { return err; }
    size_t len = sizeof(*dst);
    err = nvs_get_blob(nvs, key, dst, &len);
    nvs_close(nvs);
    if (err == ESP_OK && (len != sizeof(*dst) || dst->version != 1 || dst->count > TD_TRACE_KEEP)) {
        err = ESP_ERR_INVALID_VERSION;
    }
    return err;
}

void trace_store_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    td_trace_init(&s_trace, now_ms(), (uint32_t)esp_reset_reason());
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_saved_seq = s_trace.anomaly_seq;  /* anomalies of a previous run were saved then, or are gone */
#ifndef TD_RECOVERY_ONLY
        s_saved_total = s_trace.total;
        s_saved_non_handoff = non_handoff_counts(&s_trace);
        s_saved_reasons = s_trace.reasons;
        s_acked_seq = s_trace.anomaly_seq;
#endif
        td_trace_snap_t *probe = malloc(sizeof(*probe));
        if (probe) {
            s_have_first = snap_load("first", probe) == ESP_OK;
            free(probe);
        } else {
            s_have_first = false;
        }
        xSemaphoreGive(s_lock);
    }
    td_usb_set_trace(&s_trace, now_ms);
}

void trace_store_poll(const char *image)
{
#ifdef TD_RECOVERY_ONLY
    (void)image;  /* the recovery image writes nothing anywhere: the ring stays in RTC memory only */
#else
    if (!s_lock) { return; }
    /* Non-blocking lock so the Core-1 storage worker never stalls if the command task holds s_lock. */
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) { return; }
    uint32_t now = now_ms();
    if (!td_trace_due(&s_trace, s_acked_seq, s_last_save_ms, s_saved_before, now, IDLE_MS, MIN_GAP_MS)) {
        xSemaphoreGive(s_lock);
        return;
    }
    if (!td_trace_save_due(true, has_non_handoff_anomaly(&s_trace))) {
        /* Only TD_TRACE_R_HANDOFF arrived since the last look (a normal OS handoff): no NVS write. Acknowledge it
         * so this quiet check does not repeat for it; s_saved_seq (what `trace` prints as saved=) is unchanged. */
        s_acked_seq = s_trace.anomaly_seq;
        s_saved_total = s_trace.total;
        s_saved_non_handoff = non_handoff_counts(&s_trace);
        s_saved_reasons = s_trace.reasons;
        xSemaphoreGive(s_lock);
        return;
    }
    uint32_t seq = td_trace_snapshot(&s_trace, now, &s_snap);
    strlcpy(s_snap.image, image, sizeof(s_snap.image));
    bool need_first = !s_have_first;
    uint32_t gen = s_clear_gen;
    xSemaphoreGive(s_lock);

    /* NVS writes run outside s_lock so readers never block on SPI flash writes. Re-check s_clear_gen afterwards
     * before publishing metadata (and erase if trace_store_clear ran while this write was in flight). */
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("tdtrace", NVS_READWRITE, &nvs);
    bool wrote_first = false;
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, "last", &s_snap, sizeof(s_snap));
        if (err == ESP_OK && need_first && (err = nvs_set_blob(nvs, "first", &s_snap, sizeof(s_snap))) == ESP_OK) {
            wrote_first = true;
        }
        if (err == ESP_OK) { err = nvs_commit(nvs); }
        nvs_close(nvs);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_clear_gen == gen) {
        if (wrote_first) { s_have_first = true; }
        s_save_err = err;
        s_saved_seq = seq;  /* also on failure: retrying every second would only wear the flash */
        s_acked_seq = seq;
        s_saved_total = s_snap.total;
        s_saved_non_handoff = s_snap.counts.phase + s_snap.counts.medium +
                              s_snap.counts.msr + s_snap.counts.bad_cbw;
        s_saved_reasons = s_snap.reasons;
        s_last_save_ms = now;
        s_saved_before = true;
        xSemaphoreGive(s_lock);
    } else {
        /* trace_store_clear() ran while the NVS write was in flight: drop the stale keys and keep cleared state. */
        xSemaphoreGive(s_lock);
        if (nvs_open("tdtrace", NVS_READWRITE, &nvs) == ESP_OK) {
            (void)nvs_erase_key(nvs, "first");
            (void)nvs_erase_key(nvs, "last");
            (void)nvs_commit(nvs);
            nvs_close(nvs);
        }
    }
#endif
}

static void emit_counts(const char *what, const td_trace_counts_t *c, trace_emit_t emit)
{
    char line[160];
    snprintf(line, sizeof(line), "trace %s cmds=%lu failed=%lu phase=%lu stalls=%lu medium=%lu msr=%lu clears=%lu "
             "resets=%lu bad=%lu max_ms=%lu", what, (unsigned long)c->cmds, (unsigned long)c->failed,
             (unsigned long)c->phase, (unsigned long)c->stalls, (unsigned long)c->medium, (unsigned long)c->msr,
             (unsigned long)c->clears, (unsigned long)c->bus_resets, (unsigned long)c->bad_cbw, (unsigned long)c->max_ms);
    emit(line);
}

static void emit_records(const td_trace_rec_t *rec, uint32_t count, trace_emit_t emit)
{
    char line[160];
    for (uint32_t i = 0; i < count; i++) {
        td_trace_format(&rec[i], line, sizeof(line));
        emit(line);
    }
}

void trace_store_dump(unsigned live, trace_emit_t emit)
{
    char line[160];
    if (!s_lock) { emit("trace unavailable"); return; }
    static const char *const slots[] = {"first", "last"};
    td_trace_snap_t *dump = malloc(sizeof(*dump));
    for (unsigned k = 0; k < 2; k++) {
        if (!dump) {
            snprintf(line, sizeof(line), "trace %s none (ESP_ERR_NO_MEM)", slots[k]);
            emit(line);
            continue;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        esp_err_t err = snap_load(slots[k], dump);
        xSemaphoreGive(s_lock);
        if (err != ESP_OK) {
            snprintf(line, sizeof(line), "trace %s none (%s)", slots[k], esp_err_to_name(err));
            emit(line);
            continue;
        }
        char id[TD_USB_ID_MAX];
        strlcpy(id, dump->image, sizeof(id));
        for (char *p = id; *p; p++) { if (*p == ' ') { *p = '|'; } }
        snprintf(line, sizeof(line), "trace %s saved_ms=%lu reasons=%02lx total=%lu records=%lu image=%s", slots[k],
                 (unsigned long)dump->saved_ms, (unsigned long)dump->reasons, (unsigned long)dump->total,
                 (unsigned long)dump->count, id[0] ? id : "-");
        emit(line);
        emit_counts(slots[k], &dump->counts, emit);
        emit_records(dump->rec, dump->count, emit);
    }
    free(dump);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t saved_seq = s_saved_seq;
    esp_err_t save_err = s_save_err;
    xSemaphoreGive(s_lock);
    /* The live ring changes while it is printed (the USB task writes it); records are copied one at a time. */
    snprintf(line, sizeof(line), "trace live now_ms=%lu reasons=%02lx total=%lu anomalies=%lu saved=%lu save=%s",
             (unsigned long)now_ms(), (unsigned long)s_trace.reasons, (unsigned long)s_trace.total,
             (unsigned long)s_trace.anomaly_seq, (unsigned long)saved_seq, esp_err_to_name(save_err));
    emit(line);
    td_trace_counts_t counts = s_trace.counts;
    emit_counts("live", &counts, emit);
    for (unsigned i = 0; i < live; i++) {
        const td_trace_rec_t *r = td_trace_latest(&s_trace, live, i);
        if (!r) { break; }
        td_trace_rec_t copy = *r;
        emit_records(&copy, 1, emit);
    }
}

void trace_store_summary(char *out, unsigned size)
{
    uint32_t saved_seq = 0;
    esp_err_t save_err = ESP_OK;
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        saved_seq = s_saved_seq;
        save_err = s_save_err;
        xSemaphoreGive(s_lock);
    }
    snprintf(out, size, "trace total=%lu anomalies=%lu saved=%lu reasons=%02lx max_ms=%lu save=%s",
             (unsigned long)s_trace.total, (unsigned long)s_trace.anomaly_seq, (unsigned long)saved_seq,
             (unsigned long)s_trace.reasons, (unsigned long)s_trace.counts.max_ms, esp_err_to_name(save_err));
}

esp_err_t trace_store_clear(void)
{
    if (!s_lock) { return ESP_ERR_INVALID_STATE; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
#ifndef TD_RECOVERY_ONLY
    nvs_handle_t nvs;
    err = nvs_open("tdtrace", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        esp_err_t a = nvs_erase_key(nvs, "first"), b = nvs_erase_key(nvs, "last");
        err = a != ESP_OK && a != ESP_ERR_NVS_NOT_FOUND ? a : b != ESP_OK && b != ESP_ERR_NVS_NOT_FOUND ? b : ESP_OK;
        if (err == ESP_OK) { err = nvs_commit(nvs); }
        nvs_close(nvs);
    }
#endif
    if (err == ESP_OK) {
        s_clear_gen++;
        s_have_first = false;
        s_save_err = ESP_OK;
        /* A record the USB task writes at this very moment may be torn; harmless for a fresh ring. */
        td_trace_clear(&s_trace);
        td_trace_init(&s_trace, now_ms(), 0);
        s_saved_seq = s_trace.anomaly_seq;
#ifndef TD_RECOVERY_ONLY
        s_acked_seq = s_trace.anomaly_seq;
        s_saved_total = s_trace.total;
        s_saved_non_handoff = non_handoff_counts(&s_trace);
        s_saved_reasons = s_trace.reasons;
#endif
        s_saved_before = false;
    }
    xSemaphoreGive(s_lock);
    return err;
}
