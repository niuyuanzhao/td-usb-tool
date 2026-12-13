#include "hid_runner.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "commands.h"
#if CONFIG_BT_NIMBLE_ENABLED
#include "td_ble_hid.h"
#endif

#define RETRY_MS 1U      /* a full queue: submit the same report again after this long */
#define WATCH_MS 50U     /* the longest sleep while the gate is open, so a stop from elsewhere (the button, USB) is seen */
#define LED_POLL_MS 100U /* host keyboard LED polling cadence for BLE HID keyboards (USB HID 1.11 §7.2.2) */

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_live;        /* hid_action_t: the live actions waiting, in order */
static QueueHandle_t s_rx_q;        /* td_hid_report_t: non-blocking queue from BLE HID receiver sink */
static TaskHandle_t s_task;
static hid_status_t s_status = {.state = HID_STATE_IDLE};  /* s_lock */
static uint32_t s_live_last;        /* s_lock: the last live command, or the end of the last action (ms) */
static td_hid_op_t *s_start_ops;    /* s_lock: a run handed over and not yet taken by the task */
static size_t s_start_count;

/* Lock-free spinlock mirror for the non-blocking NimBLE sink callback (never takes s_lock). */
static portMUX_TYPE s_rx_mux = portMUX_INITIALIZER_UNLOCKED;
static hid_state_t s_rx_state = HID_STATE_IDLE;
static hid_rx_sink_stats_t s_rx_stats;

/* The task's own: the action or run in progress, the report not yet queued, and LED polling state. */
static hid_action_t s_cur;          /* count 0: none */
static td_hid_run_t s_run;          /* KEYS */
static size_t s_next;               /* MOUSE: the next report */
static uint32_t s_due;              /* MOUSE: when it may go */
static uint8_t s_pend[TD_HID_REPORT_MAX];
static size_t s_pend_len;           /* 0: none */
#if CONFIG_BT_NIMBLE_ENABLED
static uint32_t s_led_last_ms;
static bool s_led_polled;
static bool s_leds_known;
static uint8_t s_last_leds;
static td_ble_hid_status_t s_ble_st;  /* task-only snapshot buffer */
#endif

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static bool reached(uint32_t now, uint32_t when) { return (int32_t)(now - when) >= 0; }
static uint32_t until(uint32_t now, uint32_t when) { return reached(now, when) ? 0 : when - now; }
static uint32_t at_most(uint32_t ms, uint32_t cap) { return ms < cap ? ms : cap; }

static void set_rx_state(hid_state_t state)
{
    portENTER_CRITICAL(&s_rx_mux);
    s_rx_state = state;
    portEXIT_CRITICAL(&s_rx_mux);
}

static void rx_drain(bool count_busy)
{
    if (!s_rx_q) { return; }
    td_hid_report_t drop;
    uint32_t n = 0;
    while (xQueueReceive(s_rx_q, &drop, 0) == pdTRUE) {
        command_wipe(&drop, sizeof(drop));
        n++;
    }
    if (count_busy && n) {
        portENTER_CRITICAL(&s_rx_mux);
        s_rx_stats.dropped_busy += n;
        portEXIT_CRITICAL(&s_rx_mux);
    }
}

static bool rx_report_is_zero(const td_hid_report_t *r)
{
    if (r->kind == TD_HID_KEYBOARD) {
        uint8_t any = r->u.kbd.mods;
        for (size_t i = 0; i < TD_HID_KEYS; i++) { any |= r->u.kbd.keys[i]; }
        return any == 0U;
    }
    if (r->kind == TD_HID_MOUSE) {
        return r->u.mouse.buttons == 0U && r->u.mouse.dx == 0 && r->u.mouse.dy == 0 && r->u.mouse.wheel == 0;
    }
    return true;
}

static void drop_pending(void)
{
    command_wipe(s_pend, sizeof(s_pend));
    s_pend_len = 0;
}

/* Apply the pause-policy table for stop reason `why` and wait briefly for NimBLE to leave ON, so an in-flight
 * BLE notification cannot re-open the USB gate right after a button/command/USB/link/fault stop. */
static void pause_receiver_for_stop(int why)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (!hid_stop_pauses_receiver(why)) { return; }
    td_ble_hid_pause();
    for (int waited = 0; waited < 10; waited++) {
        td_ble_hid_status_t st;
        td_ble_hid_status(&st);
        if (!st.started || st.rx_mode != TD_BLE_HID_RX_ON) { return; }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
#else
    (void)why;
#endif
}

/* Poll the 5-bit USB host keyboard LED mask (HID 1.11 §7.2.2) about every 100 ms and forward changes to BLE keyboards. */
static void poll_leds(uint32_t now)
{
#if CONFIG_BT_NIMBLE_ENABLED
    if (s_led_polled && (uint32_t)(now - s_led_last_ms) < LED_POLL_MS) { return; }
    s_led_last_ms = now;
    s_led_polled = true;
    uint8_t leds = td_usb_hid_leds();
    if (!s_leds_known || leds != s_last_leds) {
        if (td_ble_hid_set_leds(leds) == ESP_OK) {
            s_last_leds = leds;
            s_leds_known = true;
        }
    }
#else
    (void)now;
#endif
}

/* Queue the pending report. A full queue keeps it for the next attempt; anything else discards it, and a refusal
 * that is not the gate closing is the engine failing (the gate then closes with TD_HID_STOP_FAULT). */
static esp_err_t submit(void)
{
    esp_err_t err = td_usb_hid_is_open() ? td_usb_hid_submit(s_pend, s_pend_len) : ESP_ERR_INVALID_STATE;
    if (err == ESP_ERR_TIMEOUT) { return err; }
    drop_pending();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) { td_usb_hid_stop(TD_HID_STOP_FAULT); }
    return err;
}

/* Encode r in report protocol (the queue's form) as the pending report and try to queue it. */
static esp_err_t send(const td_hid_report_t *r)
{
    if (td_hid_encode(r, TD_HID_PROTO_REPORT, s_pend, sizeof(s_pend), &s_pend_len) != TD_HID_OK) {
        drop_pending();
        td_usb_hid_stop(TD_HID_STOP_FAULT);
        return ESP_FAIL;
    }
    return submit();
}

/* A new activation's status: nothing has ended yet. Under s_lock. */
static void activation(hid_state_t state, const char *name)
{
    s_status.state = state;
    strlcpy(s_status.script, name, sizeof(s_status.script));
    s_status.line = 0;
    strlcpy(s_status.result, "-", sizeof(s_status.result));
    s_status.detail[0] = 0;
    set_rx_state(state);
    if (state == HID_STATE_RUNNING || state == HID_STATE_LIVE) {
        rx_drain(true);  /* receiver reports are never queued behind a script or phone live activation */
    }
}

/* The activation is over (the gate closed): apply receiver pause policy, discard everything still to send, record why. */
static void finish(void)
{
    td_usb_hid_status_t g;
    td_usb_hid_status(&g);
    pause_receiver_for_stop(g.last_stop);
    hid_action_free(&s_cur);
    drop_pending();
    hid_action_t a;
    while (xQueueReceive(s_live, &a, 0) == pdTRUE) { hid_action_free(&a); }
    rx_drain(false);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = HID_STATE_IDLE;
    strlcpy(s_status.result, hid_stop_name(g.last_stop), sizeof(s_status.result));
    set_rx_state(HID_STATE_IDLE);
    xSemaphoreGive(s_lock);
}

/* The action or run in progress has had its last report accepted. A script's end closes the gate: a FINISHED stop
 * keeps the reports still queued and appends the releases (td_usb_hid.h); the task ends the run at its next step. */
static void action_done(hid_state_t state, uint32_t now)
{
    hid_action_free(&s_cur);
    if (state == HID_STATE_RUNNING) {
        td_usb_hid_stop(TD_HID_STOP_FINISHED);
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_live_last = now;  /* the session's silence counts from here */
    xSemaphoreGive(s_lock);
}

static void start(const hid_action_t *a, uint32_t now)
{
    s_cur = *a;
    s_next = 0;
    s_due = now;
    if (s_cur.kind == HID_ACTION_KEYS) { td_hid_run_start(&s_run, s_cur.ops, s_cur.count, now); }
}

/* Lazily open the USB HID gate for the BLE receiver on the first non-zero queued report. */
static uint32_t step_idle_receiver(void)
{
    td_hid_report_t r;
    while (xQueueReceive(s_rx_q, &r, 0) == pdTRUE) {
        if (rx_report_is_zero(&r)) {
            command_wipe(&r, sizeof(r));
            continue;  /* never open the gate for an all-zero release report */
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        esp_err_t err = s_status.state != HID_STATE_IDLE ? ESP_ERR_INVALID_STATE : td_usb_hid_open(TD_HID_SRC_RECEIVER);
        if (err == ESP_OK) { activation(HID_STATE_RECEIVER, ""); }
        xSemaphoreGive(s_lock);
        if (err != ESP_OK) {
            command_wipe(&r, sizeof(r));
            portENTER_CRITICAL(&s_rx_mux);
            s_rx_stats.dropped_busy++;
            portEXIT_CRITICAL(&s_rx_mux);
            return 0;
        }
        esp_err_t serr = send(&r);
        command_wipe(&r, sizeof(r));
        if (serr == ESP_ERR_TIMEOUT) { return RETRY_MS; }
        return 0;
    }
    return LED_POLL_MS;
}

/* Forward queued BLE HID receiver reports while the receiver holds the gate; no 5 s idle timeout. */
static uint32_t step_receiver(void)
{
    td_hid_report_t r;
    if (xQueueReceive(s_rx_q, &r, 0) == pdTRUE) {
        esp_err_t err = send(&r);
        command_wipe(&r, sizeof(r));
        if (err == ESP_ERR_TIMEOUT) { return RETRY_MS; }
        return 0;
    }
#if CONFIG_BT_NIMBLE_ENABLED
    /* Close rule: stop with TD_HID_STOP_LINK only once no BLE HID device remains connected;
     * if receiver mode left ON (e.g. bt receiver off|dry), close cleanly without pausing it. */
    td_ble_hid_status(&s_ble_st);
    if (s_ble_st.rx_mode != TD_BLE_HID_RX_ON) {
        td_usb_hid_stop(TD_HID_STOP_FINISHED);
        return 0;
    }
    if (s_ble_st.connected_count == 0U) {
        td_usb_hid_stop(TD_HID_STOP_LINK);
        return 0;
    }
#endif
    return WATCH_MS;
}

/* One step; returns how long to sleep (ms; 0 runs again at once). */
static uint32_t step(void)
{
    uint32_t now = now_ms();
    poll_leds(now);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    hid_state_t state = s_status.state;
    if (s_start_ops) {  /* a run handed over: start it */
        hid_action_t run = {.kind = HID_ACTION_KEYS, .count = s_start_count, .ops = s_start_ops};
        s_start_ops = NULL;
        start(&run, now);
    }
    xSemaphoreGive(s_lock);
    if (state == HID_STATE_IDLE) { return step_idle_receiver(); }
    if (!td_usb_hid_is_open()) {
        finish();
        return 0;
    }
    if (s_pend_len) {  /* a report the full queue refused: it goes before anything else */
        esp_err_t err = submit();
        if (err == ESP_ERR_TIMEOUT) { return RETRY_MS; }
        if (err != ESP_OK) { return 0; }
    }
    if (state == HID_STATE_RECEIVER) { return step_receiver(); }
    if (!s_cur.count && state == HID_STATE_RUNNING) {  /* a script of comments only: nothing to send */
        action_done(state, now);
        return 0;
    }
    if (!s_cur.count) {
        hid_action_t a;
        if (xQueueReceive(s_live, &a, 0) == pdTRUE) {
            start(&a, now);
        } else {
            xSemaphoreTake(s_lock, portMAX_DELAY);  /* with the lock, so no live command slips in after the check */
            bool expired = !uxQueueMessagesWaiting(s_live) && hid_live_expired(now, s_live_last);
            uint32_t left = expired ? 0 : until(now, s_live_last + HID_LIVE_TIMEOUT_MS);
            if (expired) { td_usb_hid_stop(TD_HID_STOP_TIMEOUT); }
            xSemaphoreGive(s_lock);
            return expired ? 0 : at_most(left, WATCH_MS);
        }
    }
    if (s_cur.kind == HID_ACTION_KEYS) {
        td_hid_report_t r;
        uint32_t wake = now;
        td_hid_step_t st = td_hid_run_step(&s_run, now, &r, &wake);
        if (state == HID_STATE_RUNNING) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.line = s_run.line;
            xSemaphoreGive(s_lock);
        }
        if (st == TD_HID_STEP_DONE) {
            action_done(state, now);
            return 0;
        }
        esp_err_t err = st == TD_HID_STEP_REPORT ? send(&r) : ESP_OK;
        command_wipe(&r, sizeof(r));
        if (err == ESP_ERR_TIMEOUT) { return RETRY_MS; }
        return err == ESP_OK ? at_most(until(now, wake), WATCH_MS) : 0;
    }
    if (!reached(now, s_due)) { return at_most(until(now, s_due), WATCH_MS); }
    if (s_next >= s_cur.count) {  /* the last report has been held its poll period */
        action_done(state, now);
        return 0;
    }
    s_due = now + TD_HID_POLL_MS;
    esp_err_t err = send(&s_cur.mouse[s_next++]);
    if (err == ESP_ERR_TIMEOUT) { return RETRY_MS; }
    return err == ESP_OK ? TD_HID_POLL_MS : 0;
}

static void hid_task(void *unused)
{
    (void)unused;
    for (;;) {
        uint32_t wait = step();
        if (wait) { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait)); }
    }
}

esp_err_t hid_runner_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_live = xQueueCreate(HID_RUNNER_LIVE_QUEUE, sizeof(hid_action_t));
    s_rx_q = xQueueCreate(HID_RUNNER_RX_QUEUE, sizeof(td_hid_report_t));
    if (!s_lock || !s_live || !s_rx_q) { return ESP_ERR_NO_MEM; }
    /* Core 1, above the storage worker: the producer's clock keeps time while a card job runs. */
    return xTaskCreatePinnedToCore(hid_task, "td_hid", 3072, NULL, 4, &s_task, 1) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t hid_runner_run(const char *name, td_hid_op_t *ops, size_t count, td_hid_source_t source)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = s_status.state != HID_STATE_IDLE ? ESP_ERR_INVALID_STATE : td_usb_hid_open(source);
    if (err == ESP_OK) {
        activation(HID_STATE_RUNNING, name);
        s_start_ops = ops;
        s_start_count = count;
    }
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        command_wipe(ops, count * sizeof(*ops));
        free(ops);
    }
    xTaskNotifyGive(s_task);
    return err;
}

esp_err_t hid_runner_live(hid_action_t *action)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s_status.state == HID_STATE_RUNNING || s_status.state == HID_STATE_RECEIVER ||
        (s_status.state == HID_STATE_LIVE && !td_usb_hid_is_open())) {
        err = ESP_ERR_INVALID_STATE;
    } else if (s_status.state == HID_STATE_IDLE && (err = td_usb_hid_open(TD_HID_SRC_PHONE)) == ESP_OK) {
        activation(HID_STATE_LIVE, "");
    }
    if (err == ESP_OK && xQueueSend(s_live, action, 0) != pdTRUE) { err = ESP_ERR_TIMEOUT; }
    if (err == ESP_OK) {
        s_live_last = now_ms();
        memset(action, 0, sizeof(*action));  /* the queue holds it now */
    }
    xSemaphoreGive(s_lock);
    hid_action_free(action);
    xTaskNotifyGive(s_task);
    return err;
}

static bool rx_enqueue_nonblock(const td_hid_report_t *r, void *ctx)
{
    (void)ctx;
    return s_rx_q && xQueueSend(s_rx_q, r, 0) == pdTRUE;
}

void hid_runner_rx_sink(const td_hid_report_t *report, void *ctx)
{
    (void)ctx;
    if (!report || !s_rx_q) { return; }
    portENTER_CRITICAL(&s_rx_mux);
    hid_state_t state = s_rx_state;
    portEXIT_CRITICAL(&s_rx_mux);

    hid_rx_sink_stats_t delta = {0};
    bool accepted = hid_rx_sink_push(state, report, rx_enqueue_nonblock, NULL, &delta);

    portENTER_CRITICAL(&s_rx_mux);
    s_rx_stats.queued += delta.queued;
    s_rx_stats.dropped_full += delta.dropped_full;
    s_rx_stats.dropped_busy += delta.dropped_busy;
    portEXIT_CRITICAL(&s_rx_mux);

    if (accepted && s_task) {
        xTaskNotifyGive(s_task);
    }
}

void hid_runner_rx_stats(hid_rx_sink_stats_t *out)
{
    if (!out) { return; }
    portENTER_CRITICAL(&s_rx_mux);
    *out = s_rx_stats;
    portEXIT_CRITICAL(&s_rx_mux);
}

void hid_runner_refused(const char *name, const char *result, uint32_t line, const char *detail)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status.state == HID_STATE_IDLE) {  /* never over an activation that holds the gate */
        strlcpy(s_status.script, name, sizeof(s_status.script));
        s_status.line = line;
        strlcpy(s_status.result, result, sizeof(s_status.result));
        strlcpy(s_status.detail, detail, sizeof(s_status.detail));
    }
    xSemaphoreGive(s_lock);
}

void hid_runner_stop(void)
{
    td_usb_hid_stop(TD_HID_STOP_COMMAND);
    pause_receiver_for_stop(TD_HID_STOP_COMMAND);
    xTaskNotifyGive(s_task);
    for (int waited = 0; waited < 20; waited++) {  /* the task ends the activation within a step */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool idle = s_status.state == HID_STATE_IDLE;
        xSemaphoreGive(s_lock);
        if (idle) { return; }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void hid_runner_link_lost(void)
{
    if (!s_lock) { return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);  /* gates open only under s_lock: the source read is the one stopped */
    td_usb_hid_status_t g;
    td_usb_hid_status(&g);
    if (g.open && g.source == TD_HID_SRC_PHONE) { td_usb_hid_stop(TD_HID_STOP_LINK); }
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
}

void hid_runner_status(hid_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}
