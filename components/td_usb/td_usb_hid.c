/* HID output (td_usb_hid.h): the gate and queue of td_usb_guard.c under one lock, the USB task's send step, TinyUSB's
 * HID callbacks and the BOOT button's emergency stop. Every gate call runs inside s_hid_mux, a spinlock taken with
 * interrupts masked, so the GPIO0 interrupt and the tasks on both cores each see a gate step whole. */
#include "td_usb.h"
#include "td_usb_guard.h"
#include "td_usb_hid.h"
#include "td_usb_hid_priv.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_intr_alloc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "hal/gpio_ll.h"
#include "tusb.h"

#define BOOT_BUTTON GPIO_NUM_0
/* The line must have been still this long before an edge starts a press: td_board's debounce (td_board_button_event
 * counts a press held TD_BOARD_PRESS_MIN_MS, 30 ms), so a press it counts and a press start here are the same press.
 * Press and release bounces fall inside it. */
#define BUTTON_STABLE_US 30000

static portMUX_TYPE s_hid_mux = portMUX_INITIALIZER_UNLOCKED;
static td_usb_hid_gate_t s_gate;      /* s_hid_mux */
static bool s_press_consumed;         /* s_hid_mux: the most recent press stopped the output */
static int64_t s_edge_us;             /* s_hid_mux: time of the last GPIO0 edge (esp_timer, in IRAM here) */
static bool s_edge_seen;              /* s_hid_mux */
static bool s_low;                    /* s_hid_mux: GPIO0 read low (pressed) at the last edge */
static bool s_hid_busy;               /* USB task: a report is on the endpoint until TinyUSB reports its end */
static bool s_button_installed;       /* the USB task */

esp_err_t td_usb_hid_open(td_hid_source_t source)
{
    portENTER_CRITICAL(&s_hid_mux);
    esp_err_t r = td_usb_hid_gate_open(&s_gate, source);
    portEXIT_CRITICAL(&s_hid_mux);
    return r;
}
void td_usb_hid_stop(td_hid_stop_t why)
{
    portENTER_CRITICAL(&s_hid_mux);
    td_usb_hid_gate_stop(&s_gate, why);
    portEXIT_CRITICAL(&s_hid_mux);
}
IRAM_ATTR void td_usb_hid_stop_from_isr(td_hid_stop_t why)
{
    portENTER_CRITICAL_ISR(&s_hid_mux);
    td_usb_hid_gate_stop(&s_gate, why);
    portEXIT_CRITICAL_ISR(&s_hid_mux);
}
bool td_usb_hid_is_open(void)
{
    portENTER_CRITICAL(&s_hid_mux);
    bool open = s_gate.open;
    portEXIT_CRITICAL(&s_hid_mux);
    return open;
}
esp_err_t td_usb_hid_submit(const uint8_t *report, size_t len)
{
    portENTER_CRITICAL(&s_hid_mux);
    esp_err_t r = td_usb_hid_gate_submit(&s_gate, report, len);  /* the gate check and the enqueue: one step */
    portEXIT_CRITICAL(&s_hid_mux);
    return r;
}
void td_usb_hid_status(td_usb_hid_status_t *out)
{
    portENTER_CRITICAL(&s_hid_mux);
    td_usb_hid_gate_status(&s_gate, out);
    portEXIT_CRITICAL(&s_hid_mux);
}
uint8_t td_usb_hid_leds(void)
{
    portENTER_CRITICAL(&s_hid_mux);
    uint8_t leds = s_gate.leds;
    portEXIT_CRITICAL(&s_hid_mux);
    return leds;
}
bool td_usb_hid_press_consumed(void)
{
    portENTER_CRITICAL(&s_hid_mux);
    bool consumed = s_press_consumed;
    s_press_consumed = false;
    portEXIT_CRITICAL(&s_hid_mux);
    return consumed;
}

/* Every GPIO0 edge. A press starts at an edge that ends at least BUTTON_STABLE_US of a still, released line; every
 * other edge (press bounces, the release and its bounces) only moves the time on. Whether the line was released is
 * the level read at the previous edge: any later change is another edge, so that reading is the still level, even when
 * a bounce makes the reading at this edge high. Each press start decides the press, in one step with the gate: it is
 * consumed exactly when it stops an open gate, so a press that stops nothing clears what an earlier one left. */
static IRAM_ATTR void button_isr(void *arg)
{
    (void)arg;
    int64_t now = esp_timer_get_time();
    bool low = gpio_ll_get_level(&GPIO, BOOT_BUTTON) == 0;  /* the HAL inline: gpio_get_level() may be in flash */
    portENTER_CRITICAL_ISR(&s_hid_mux);
    bool start = !s_low && (!s_edge_seen || now - s_edge_us >= BUTTON_STABLE_US);
    s_edge_us = now;
    s_edge_seen = true;
    s_low = low;
    if (start) {
        s_press_consumed = s_gate.open;
        if (s_gate.open) { td_usb_hid_gate_stop(&s_gate, TD_HID_STOP_BUTTON); }
    }
    portEXIT_CRITICAL_ISR(&s_hid_mux);
}
esp_err_t td_usb_hid_install_button(void)
{
    if (s_button_installed) { return ESP_OK; }
    /* An input with its pull-up (the button pulls it low), interrupting on every edge: the handler tells press starts
     * from bounces and releases by time. td_board reads the same pin for the tools-disk toggle and sets only its
     * direction and pull, never its interrupt. */
    gpio_config_t in = {.pin_bit_mask = 1ULL << BOOT_BUTTON, .mode = GPIO_MODE_INPUT,
                        .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
                        .intr_type = GPIO_INTR_ANYEDGE};
    esp_err_t err = gpio_config(&in);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&s_hid_mux);
        s_low = gpio_ll_get_level(&GPIO, BOOT_BUTTON) == 0;  /* held at start: its release is no press */
        s_edge_seen = false;
        portEXIT_CRITICAL(&s_hid_mux);
    }
    if (err == ESP_OK) {
        /* IRAM: the stop also works while the flash cache is off (an NVS write). The service runs on the core that
         * installs it, here the USB task's; ESP_ERR_INVALID_STATE: another driver installed it already. */
        err = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
        if (err == ESP_ERR_INVALID_STATE) { err = ESP_OK; }
    }
    if (err == ESP_OK) { err = gpio_isr_handler_add(BOOT_BUTTON, button_isr, NULL); }
    s_button_installed = err == ESP_OK;
    return err;
}

/* ---- the USB task (core 0) ---- */

void td_usb_hid_mount(void)
{
    portENTER_CRITICAL(&s_hid_mux);
    td_usb_hid_gate_mount(&s_gate);
    portEXIT_CRITICAL(&s_hid_mux);
    s_hid_busy = false;  /* the endpoint was just opened (a bus reset ends a transfer without its callback) */
}
void td_usb_hid_umount(void)
{
    portENTER_CRITICAL(&s_hid_mux);
    td_usb_hid_gate_stop(&s_gate, TD_HID_STOP_USB);
    portEXIT_CRITICAL(&s_hid_mux);
    s_hid_busy = false;
}
void td_usb_hid_cdc(uint32_t session, bool connected)
{
    portENTER_CRITICAL(&s_hid_mux);
    td_usb_hid_gate_cdc(&s_gate, session, connected);
    portEXIT_CRITICAL(&s_hid_mux);
}
void td_usb_hid_poll(void)
{
    if (s_hid_busy || !tud_hid_ready()) { return; }
    uint8_t out[TD_HID_REPORT_MAX];
    bool boot = tud_hid_get_protocol() == HID_PROTOCOL_BOOT;
    uint32_t now_ms = 0;
    bool have_now = false;
    portENTER_CRITICAL(&s_hid_mux);
    size_t n = td_usb_hid_gate_take(&s_gate, boot, out);
    bool check_idle = !n && s_gate.open && s_gate.idle_rate != 0U;
    portEXIT_CRITICAL(&s_hid_mux);
    if (check_idle) {
        now_ms = (uint32_t)((uint64_t)esp_timer_get_time() / 1000ULL);
        have_now = true;
        portENTER_CRITICAL(&s_hid_mux);
        n = td_usb_hid_gate_take(&s_gate, boot, out);
        if (!n) { n = td_usb_hid_gate_take_idle(&s_gate, boot, now_ms, out); }
        portEXIT_CRITICAL(&s_hid_mux);
    }
    /* The bytes go as formatted: tud_hid_report() writes a report ID in front only when given a non-zero one, and
     * never strips or adds anything by protocol (hid_device.c, tud_hid_n_report), so in report protocol the ID is
     * already out[0]. A refused send stays queued and is offered again. */
    if (!n || !tud_hid_report(0, out, (uint16_t)n)) { return; }
    s_hid_busy = true;
    if (!have_now) { now_ms = (uint32_t)((uint64_t)esp_timer_get_time() / 1000ULL); }
    portENTER_CRITICAL(&s_hid_mux);
    td_usb_hid_gate_sent_at(&s_gate, now_ms);
    portEXIT_CRITICAL(&s_hid_mux);
}

/* TinyUSB 0.21 HID callbacks (hid_device.c, hidd_control_xfer_cb and hidd_xfer_cb), all in the USB task. */
bool tud_hid_set_idle_cb(uint8_t instance, uint8_t idle_rate)
{
    (void)instance;
    uint32_t now_ms = (uint32_t)((uint64_t)esp_timer_get_time() / 1000ULL);
    portENTER_CRITICAL(&s_hid_mux);
    td_usb_hid_gate_set_idle(&s_gate, idle_rate, now_ms);
    portEXIT_CRITICAL(&s_hid_mux);
    return true;
}
void tud_hid_set_protocol_cb(uint8_t instance, uint8_t protocol)
{
    (void)instance;
    portENTER_CRITICAL(&s_hid_mux);
    s_gate.boot = protocol == HID_PROTOCOL_BOOT;  /* GET_REPORT right after SET_PROTOCOL names reports this way */
    portEXIT_CRITICAL(&s_hid_mux);
}
/* GET_REPORT: when wValue names a report ID, TinyUSB has already written it at the start of the reply and passes the
 * rest of the buffer, so this gives the payload only. 0 (no such report): TinyUSB stalls a request with no ID, and
 * replies with the ID byte alone to one with an unknown ID. */
uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type, uint8_t *buffer, uint16_t size)
{
    (void)instance;
    if (type != HID_REPORT_TYPE_INPUT && type != HID_REPORT_TYPE_OUTPUT) { return 0; }  /* no feature reports */
    portENTER_CRITICAL(&s_hid_mux);
    uint16_t n = td_usb_hid_gate_get(&s_gate, type == HID_REPORT_TYPE_INPUT, id, buffer, size);
    portEXIT_CRITICAL(&s_hid_mux);
    return n;
}
/* SET_REPORT: TinyUSB drops a first byte equal to wValue's report ID before this, so buffer is the payload. With no
 * OUT endpoint, output reports arrive only this way (HID 1.11 7.2.2). */
void tud_hid_set_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type, const uint8_t *buffer, uint16_t size)
{
    (void)instance;
    if (type != HID_REPORT_TYPE_OUTPUT) { return; }
    portENTER_CRITICAL(&s_hid_mux);
    td_usb_hid_gate_set(&s_gate, id, buffer, size);
    portEXIT_CRITICAL(&s_hid_mux);
}
void tud_hid_report_complete_cb(uint8_t instance, const uint8_t *report, uint16_t len)
{
    (void)instance; (void)report; (void)len;
    s_hid_busy = false;
}
void tud_hid_report_failed_cb(uint8_t instance, hid_report_type_t type, const uint8_t *report, uint16_t xferred)
{
    (void)instance; (void)report; (void)xferred;
    if (type == HID_REPORT_TYPE_INPUT) { s_hid_busy = false; }  /* the endpoint is free again */
}

void td_usb_hid_usb_status(td_usb_status_t *out)
{
    portENTER_CRITICAL(&s_hid_mux);
    out->keyboard_leds = s_gate.leds;
    portEXIT_CRITICAL(&s_hid_mux);
}
