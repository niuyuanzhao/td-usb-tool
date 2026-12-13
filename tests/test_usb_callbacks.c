/* Bounded, single-threaded host tests of the real td_usb.c and td_usb_hid.c: its own mass-storage class driver
 * (td_bot over td_scsi) driven through usbd's class-driver callbacks by a host that behaves like Linux usb-storage,
 * the hand-off of medium requests to a simulated Core-1 worker, media staging (the reader mode's whole-card disk too),
 * CDC sessions, and the HID output (gate, send step, stops from mount, CDC and the button interrupt, GET/SET_REPORT).
 * Task creation never executes its function; critical sections are no-ops. These are sequential contracts,
 * not scheduler races or USB hardware. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_private/usb_phy.h"
#include "tusb.h"
#include "device/usbd_pvt.h"

static unsigned production_frees;
static void host_free(void *p) { if (p) { production_frees++; } free(p); }
/* Include the implementation to inspect its state without adding production hooks. */
#define free host_free
#include "../components/td_usb/td_usb.c"
#undef free
#include "../components/td_usb/td_usb_hid.c"

struct host_queue {
    size_t capacity, item_size, head, count;
    unsigned char data[];
};
QueueHandle_t xQueueCreate(UBaseType_t count, UBaseType_t size)
{
    struct host_queue *q = calloc(1, sizeof(*q) + (size_t)count * size);
    assert(q && count && size);
    q->capacity = count;
    q->item_size = size;
    return q;
}
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    (void)wait;
    if (!q || q->count == q->capacity) { return pdFALSE; }
    memcpy(q->data + ((q->head + q->count) % q->capacity) * q->item_size, item, q->item_size);
    q->count++;
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait)
{
    (void)wait;
    if (!q || !q->count) { return pdFALSE; }
    memcpy(item, q->data + q->head * q->item_size, q->item_size);
    q->head = (q->head + 1) % q->capacity;
    q->count--;
    return pdTRUE;
}
BaseType_t xQueueReset(QueueHandle_t q)
{
    if (!q) { return pdFALSE; }
    q->head = q->count = 0;
    return pdTRUE;
}
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q) { return q ? (UBaseType_t)q->count : 0; }
void vQueueDelete(QueueHandle_t q) { free(q); }
static int task_marker, worker_marker;
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &task_marker; }
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack,
                                 void *arg, UBaseType_t priority, TaskHandle_t *task, BaseType_t core)
{
    (void)fn; (void)name; (void)stack; (void)arg; (void)priority; (void)core;
    *task = &task_marker; /* Deliberately never call fn. */
    return pdPASS;
}
static unsigned notify_waits;
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t wait) { (void)clear; (void)wait; notify_waits++; return 0; }
static unsigned notifies;
void xTaskNotifyGive(TaskHandle_t task) { assert(task == &worker_marker); notifies++; }
/* td_usb_tray waits in vTaskDelay for the USB task: run its tray step there. */
void vTaskDelay(TickType_t ticks) { (void)ticks; if (s_tray_requested) { tray_step(); } }
void vTaskDelete(TaskHandle_t task) { (void)task; }
esp_err_t usb_new_phy(const usb_phy_config_t *config, usb_phy_handle_t *phy)
{ (void)config; *phy = &task_marker; return ESP_OK; }
esp_err_t usb_del_phy(usb_phy_handle_t phy) { (void)phy; return ESP_OK; }
static uint16_t dwc2_double_buf_seen;
bool tud_configure(uint8_t rhport, uint32_t cfg_id, const void *cfg_param)
{
    (void)rhport;
    if (cfg_id == TUD_CFGID_DWC2 && cfg_param) {
        dwc2_double_buf_seen = ((const tud_configure_param_t *)cfg_param)->dwc2.bm_double_buffered;
    }
    return true;
}
bool tusb_rhport_init(uint8_t rhport, const tusb_rhport_init_t *init) { (void)rhport; (void)init; return true; }
bool tusb_deinit(uint8_t rhport) { (void)rhport; return true; }
void tud_task_ext(uint32_t timeout_ms, bool in_isr) { (void)timeout_ms; (void)in_isr; }
static unsigned disconnects;
bool tud_disconnect(void) { disconnects++; return true; }
bool tud_connect(void) { return true; }

/* ---- usbd: two bulk endpoints, stalls, deferred calls, control replies ---- */
#define EP_OUT 0x01
#define EP_IN 0x81
static struct {
    uint8_t *in_buf, *out_buf;
    uint32_t in_len, out_len;
    bool in_q, out_q, in_stall, out_stall;
} ep;
bool usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr)
{
    (void)rhport; (void)is_isr;
    if (ep_addr == EP_IN) {
        assert(!ep.in_q && !ep.in_stall);
        ep.in_buf = buffer; ep.in_len = total_bytes; ep.in_q = true;
    } else {
        assert(ep_addr == EP_OUT && !ep.out_q && !ep.out_stall);
        ep.out_buf = buffer; ep.out_len = total_bytes; ep.out_q = true;
    }
    return true;
}
void usbd_edpt_stall(uint8_t rhport, uint8_t ep_addr)
{
    (void)rhport;
    if (ep_addr == EP_IN) { ep.in_stall = true; ep.in_q = false; }
    else { ep.out_stall = true; ep.out_q = false; }
}
bool usbd_open_edpt_pair(uint8_t rhport, uint8_t const *p_desc, uint8_t ep_count, uint8_t xfer_type,
                         uint8_t *ep_out, uint8_t *ep_in)
{
    (void)rhport; (void)p_desc;
    assert(ep_count == 2 && xfer_type == TUSB_XFER_BULK);
    *ep_out = EP_OUT;
    *ep_in = EP_IN;
    return true;
}
static struct { osal_task_func_t fn; void *param; } deferred[8];
static unsigned deferred_count;
void usbd_defer_func(osal_task_func_t fn, void *param, bool in_isr)
{
    assert(!in_isr && deferred_count < 8);
    deferred[deferred_count].fn = fn;
    deferred[deferred_count].param = param;
    deferred_count++;
}
static void run_deferred(void)  /* what tud_task does with deferred calls, in the USB task */
{
    while (deferred_count) {
        osal_task_func_t fn = deferred[0].fn;
        void *param = deferred[0].param;
        memmove(&deferred[0], &deferred[1], (--deferred_count) * sizeof(deferred[0]));
        fn(param);
    }
}
static uint8_t control_reply[8];
static uint16_t control_len;
bool tud_control_status(uint8_t rhport, const tusb_control_request_t *request)
{ (void)rhport; (void)request; control_len = 0; return true; }
bool tud_control_xfer(uint8_t rhport, const tusb_control_request_t *request, void *buffer, uint16_t len)
{
    (void)rhport; (void)request;
    assert(len <= sizeof(control_reply));
    memcpy(control_reply, buffer, len);
    control_len = len;
    return true;
}

/* ---- CDC / HID / built-in image ---- */
static char rx[512], tx[2048];
static size_t rx_used, rx_at, tx_used;
uint32_t tud_cdc_available(void) { return (uint32_t)(rx_used - rx_at); }
uint32_t tud_cdc_read(void *buffer, uint32_t size)
{
    size_t n = rx_used - rx_at;
    if (n > size) { n = size; }
    memcpy(buffer, rx + rx_at, n); rx_at += n;
    return (uint32_t)n;
}
bool tud_cdc_connected(void) { return true; }
uint32_t tud_cdc_write_available(void) { return 512; }
uint32_t tud_cdc_write_str(const char *text)
{
    size_t n = strlen(text);
    assert(tx_used + n < sizeof(tx));
    memcpy(tx + tx_used, text, n + 1); tx_used += n;
    return (uint32_t)n;
}
uint32_t tud_cdc_write_flush(void) { return (uint32_t)tx_used; }
void tud_cdc_read_flush(void) { rx_used = rx_at = 0; }
bool tud_cdc_write_clear(void) { tx_used = 0; tx[0] = 0; return true; }
/* The HID endpoint: what the host received, in order. */
static bool hid_ready = true, hid_refuse;
static uint8_t hid_protocol = HID_PROTOCOL_REPORT;
static uint8_t hid_log[64][TD_HID_REPORT_MAX];
static uint16_t hid_log_len[64];
static unsigned hid_logged;
bool tud_hid_ready(void) { return hid_ready; }
uint8_t tud_hid_get_protocol(void) { return hid_protocol; }
bool tud_hid_report(uint8_t id, const void *report, uint16_t size)
{
    assert(id == 0 && size <= TD_HID_REPORT_MAX && hid_logged < 64);  /* the ID, if any, travels in the bytes */
    if (hid_refuse) { return false; }
    memcpy(hid_log[hid_logged], report, size);
    hid_log_len[hid_logged++] = size;
    return true;
}
/* GPIO0: what the button installation asked for. */
static gpio_config_t gpio_seen;
static int isr_flags = -1;
static gpio_isr_t isr_fn;
static unsigned gpio_configs;
esp_err_t gpio_config(const gpio_config_t *config) { gpio_seen = *config; gpio_configs++; return ESP_OK; }
esp_err_t gpio_install_isr_service(int flags) { isr_flags = flags; return ESP_ERR_INVALID_STATE; }  /* already there */
esp_err_t gpio_isr_handler_add(gpio_num_t pin, gpio_isr_t fn, void *args)
{ assert(pin == GPIO_NUM_0 && !args); isr_fn = fn; return ESP_OK; }
/* The button line and the clock the handler reads. */
struct gpio_dev_s { int unused; };
gpio_dev_t GPIO;
static bool button_low;
static int64_t clock_us;
int gpio_ll_get_level(gpio_dev_t *hw, uint32_t pin) { assert(hw == &GPIO && pin == 0); return button_low ? 0 : 1; }
int64_t esp_timer_get_time(void) { return clock_us; }
static size_t image_size = 65536;
static unsigned read_calls;
size_t td_profile_size(void) { return image_size; }
int32_t td_profile_read(uint32_t lba, uint32_t offset, void *buffer, uint32_t size)
{
    uint64_t at = (uint64_t)lba * 512 + offset;
    read_calls++;
    if (offset >= 512 || at > image_size || size > image_size - at || (!buffer && size)) { return -1; }
    if (size) { memset(buffer, 0xA5, size); }
    return (int32_t)size;
}

/* ---- the simulated Core-1 worker and its card ---- */
static uint8_t card[512000];  /* the streamed image: 1000 disk blocks, or 250 optical blocks */
static uint8_t frame[TD_CD_FRAME_BYTES], sector[TD_CD_FRAME_BYTES + 296 + 96];
static bool worker_hold;      /* take requests but do not finish them yet */
static td_usb_io_t held;
static bool held_valid;
static const uint8_t *card_user(void *ctx, uint32_t k)
{
    const td_usb_io_t *r = ctx;
    return &card[(size_t)(r->plan.lba + k) * 2048U];
}
static bool is_pool_buf(const uint8_t *p)
{
    return p == s_pool[0] || p == s_pool[1] || p == s_pool[2];
}
static void worker_finish(td_usb_io_t *req)
{
    assert(is_pool_buf(req->buf) && req->buf == s_worker_held);
    bool ok = false;
    if (td_usb_io_current(req)) {
        /* Normal hot path: zero-copy directly into/from one of s_bot's two buffers. */
        assert(req->buf == s_bot.buf[0] || req->buf == s_bot.buf[1]);
        if (req->source == TD_USB_SOURCE_ANSWER) {
            /* The answer disk: a pattern that depends on the LUN, so a misrouted request shows. */
            uint64_t at = (uint64_t)req->plan.lba * req->plan.unit + req->offset;
            for (uint32_t k = 0; k < req->len; k++) { req->buf[k] = (uint8_t)(0x80 + req->lun * 0x10 + ((at + k) & 0x0F)); }
            ok = true;
        } else if (req->plan.cd) {
            ok = td_scsi_fill_cd(&req->plan, req->offset, req->buf, req->len, card_user, req, frame, sector);
        } else {
            uint64_t at = (uint64_t)req->plan.lba * req->plan.unit + req->offset;
            assert(at + req->len <= sizeof(card));
            if (req->write) { memcpy(&card[at], req->buf, req->len); }
            else { memcpy(req->buf, &card[at], req->len); }
            ok = true;
        }
    } else {
        /* Stale after reset/abort: swapped out to s_spare, never shared with s_bot.buf[0..1]. */
        assert(req->buf == s_spare && req->buf != s_bot.buf[0] && req->buf != s_bot.buf[1]);
        memset(req->buf, 0xEE, req->len);
    }
    td_usb_io_done(req, ok);
}
static bool worker_step(void)
{
    td_usb_io_t req;
    if (!td_usb_io_wait(&req, 0)) { return false; }
    if (worker_hold) {
        assert(!held_valid);
        held = req;
        held_valid = true;
        return true;
    }
    worker_finish(&req);
    run_deferred();
    return true;
}

/* ---- the host ---- */
static const usbd_class_driver_t *drv;
static void connect(void)  /* bus reset + SET_CONFIGURATION */
{
    static const uint8_t desc[] = {9, 4, TD_USB_IF_MSC, 0, 2, 0x08, 0x06, 0x50, 0,
                                   7, 5, EP_OUT, 2, 64, 0, 0, 7, 5, EP_IN, 2, 64, 0, 0};
    memset(&ep, 0, sizeof(ep));
    drv->reset(0);
    assert(drv->open(0, (const tusb_desc_interface_t *)desc, sizeof(desc)) == 23 && ep.out_q);
}
static void control_dir(uint8_t type, uint8_t recipient, uint8_t direction, uint8_t request, uint16_t value,
                        uint16_t index, uint16_t length, bool expect)
{
    tusb_control_request_t r;
    memset(&r, 0, sizeof(r));
    r.bmRequestType_bit.type = type;
    r.bmRequestType_bit.recipient = recipient;
    r.bmRequestType_bit.direction = direction;
    r.bRequest = request;
    r.wValue = value;
    r.wIndex = index;
    r.wLength = length;
    assert(drv->control_xfer_cb(0, CONTROL_STAGE_SETUP, &r) == expect);
}
static void control(uint8_t type, uint8_t recipient, uint8_t request, uint16_t value, uint16_t index, uint16_t length,
                    bool expect)
{
    control_dir(type, recipient, length ? TUSB_DIR_IN : TUSB_DIR_OUT, request, value, index, length, expect);
}
static void clear_halt(uint8_t ep_addr)
{
    if (ep_addr == EP_IN) { ep.in_stall = false; } else { ep.out_stall = false; }  /* usbd clears it first */
    control(TUSB_REQ_TYPE_STANDARD, TUSB_REQ_RCPT_ENDPOINT, TUSB_REQ_CLEAR_FEATURE, TUSB_REQ_FEATURE_EDPT_HALT,
            ep_addr, 0, true);
}
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void put_le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) { p[i] = (uint8_t)(v >> (8 * i)); } }
typedef struct { uint8_t status; uint32_t residue, got; } result_t;
static bool pump(void)  /* let the other side move: the worker, then the USB task's deferred calls */
{
    if (worker_step()) { return true; }
    if (deferred_count) { run_deferred(); return true; }
    return false;
}
static void send_cbw(uint32_t tag, uint8_t lun, const uint8_t *cdb, uint8_t cblen, uint32_t host_len, bool in)
{
    assert(ep.out_q && ep.out_len >= 31);
    uint8_t *c = ep.out_buf;
    memset(c, 0, 31);
    put_le32(c, 0x43425355U);
    put_le32(&c[4], tag);
    put_le32(&c[8], host_len);
    c[12] = in ? 0x80 : 0;
    c[13] = lun;
    c[14] = cblen;
    memcpy(&c[15], cdb, cblen);
    ep.out_q = false;
    drv->xfer_cb(0, EP_OUT, XFER_RESULT_SUCCESS, 31);
}
static result_t bot(uint8_t lun, const uint8_t *cdb, uint8_t cblen, uint32_t host_len, bool in, uint8_t *data)
{
    static uint32_t tag = 1;
    result_t r = {0};
    send_cbw(++tag, lun, cdb, cblen, host_len, in);
    if (host_len && in) {
        for (int guard = 0; guard < 10000; guard++) {
            if (ep.in_stall) { clear_halt(EP_IN); break; }
            if (!ep.in_q) { assert(pump()); continue; }
            uint32_t len = ep.in_len;
            memcpy(data + r.got, ep.in_buf, len);
            r.got += len;
            ep.in_q = false;
            drv->xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, len);
            if (r.got >= host_len || len == 0 || len % 64) { break; }
        }
    } else if (host_len) {
        for (int guard = 0; guard < 10000 && r.got < host_len; guard++) {
            if (ep.out_stall) { clear_halt(EP_OUT); break; }
            if (!ep.out_q || s_bot.state == 0) { assert(pump()); continue; }
            uint32_t n = ep.out_len < host_len - r.got ? ep.out_len : host_len - r.got;
            memcpy(ep.out_buf, data + r.got, n);
            r.got += n;
            ep.out_q = false;
            drv->xfer_cb(0, EP_OUT, XFER_RESULT_SUCCESS, n);
        }
    }
    for (int guard = 0; guard < 10000 && !ep.in_q; guard++) {
        if (ep.in_stall) { clear_halt(EP_IN); continue; }
        assert(pump());
    }
    assert(ep.in_q && ep.in_len == 13 && le32(ep.in_buf) == 0x53425355U && le32(&ep.in_buf[4]) == tag);
    r.residue = le32(&ep.in_buf[8]);
    r.status = ep.in_buf[12];
    ep.in_q = false;
    drv->xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, 13);
    refresh_media_state();  /* the USB task does this every loop */
    return r;
}
#define CDB(...) (const uint8_t[]){__VA_ARGS__}, (uint8_t)sizeof((const uint8_t[]){__VA_ARGS__})
static uint8_t data[16384];
static void sense_is(uint8_t lun, uint8_t key, uint8_t asc)
{
    result_t r = bot(lun, CDB(0x03, 0, 0, 0, 18, 0), 18, true, data);
    if (r.status != 0 || data[2] != key || data[12] != asc) {
        fprintf(stderr, "LUN %u sense %02x/%02x (status %u), want %02x/%02x\n", lun, data[2], data[12], r.status, key, asc);
        assert(0);
    }
}
static bool ready(uint8_t lun)
{
    result_t r = bot(lun, CDB(0x00, 0, 0, 0, 0, 0), 0, true, data);
    if (r.status) {  /* consume the sense, as a host does */
        assert(bot(lun, CDB(0x03, 0, 0, 0, 18, 0), 18, true, data).status == 0);
    }
    return r.status == 0;
}
static void host_eject(uint8_t lun)
{
    assert(bot(lun, CDB(0x1B, 0, 0, 0, 0x02, 0), 0, true, data).status == 0);
}

static unsigned owned_images(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) {
        n += s_lun[i].active && !s_lun[i].builtin && !s_lun[i].stream && !s_lun[i].flash && !s_lun[i].answer;
    }
    return n;
}
static void fixture(void)
{
    vQueueDelete(s_commands); vQueueDelete(s_replies);
    for (unsigned i = 0; i < TD_USB_LUN_COUNT; i++) {
        if (!s_lun[i].builtin && !s_lun[i].stream) { free(s_lun[i].ram); }
        if (s_staged[i] && !s_stage[i].builtin && !s_stage[i].stream) { free(s_stage[i].ram); }
    }
    memset(s_lun, 0, sizeof(s_lun)); memset(s_stage, 0, sizeof(s_stage)); memset(s_staged, 0, sizeof(s_staged));
    memset(&s_tools, 0, sizeof(s_tools)); s_tools_on = false;
    memset(&s_answer, 0, sizeof(s_answer)); s_answer_on = false;
    s_commands = xQueueCreate(8, sizeof(line_t));
    s_replies = xQueueCreate(12, sizeof(line_t));
    memset(&s_status, 0, sizeof(s_status));
    image_size = 65536;
    set_lun0_builtin();
    memset(&s_scsi, 0, sizeof(s_scsi));
    s_rejected_base = 0;
    memset(&s_media_cache, 0, sizeof(s_media_cache));
    apply_luns();
    s_spare = s_pool[2];
    s_worker_held = NULL;
    s_worker_read = false;
    td_bot_init(&s_bot, &s_scsi, &s_bot_ops, NULL, s_pool[0], s_pool[1]);
    s_queued_valid = s_worker_busy = s_io_pending = false;
    s_io_current = 0;
    s_status.media_present = true;
    mirror_luns();
    s_task = &task_marker;
    s_io_task = NULL;
    s_cdc_session = 0;
    s_detach_requested = s_attach_requested = s_reinsert = s_stop = s_ok = false;
    production_frees = read_calls = notifies = notify_waits = disconnects = 0;
    deferred_count = 0;
    worker_hold = held_valid = false;
    rx_used = rx_at = tx_used = 0; tx[0] = 0;
    uint8_t n;
    drv = usbd_app_driver_get_cb(&n);
    assert(n == 1 && drv && drv->open && drv->xfer_cb && drv->control_xfer_cb && drv->reset);
    tud_mount_cb();
    td_usb_hid_gate_init(&s_gate);  /* a fresh device: no releases waiting, nothing counted */
    s_hid_busy = s_press_consumed = false;
    s_edge_seen = s_low = button_low = false;
    hid_ready = true; hid_refuse = false; hid_protocol = HID_PROTOCOL_REPORT; hid_logged = 0;
    connect();
    refresh_media_state();
}
static td_usb_media_t ram_media(uint8_t *ram, const char *id)
{
    td_usb_media_t m = {.ram = ram, .block_count = 128, .block_size = 512};
    strcpy(m.id, id);
    return m;
}
static td_usb_media_t builtin_media(void)
{
    td_usb_media_t m = {.builtin = true, .block_count = 128, .block_size = 512};
    strcpy(m.id, "builtin");
    return m;
}
static td_usb_media_t stream_media(const char *id, uint32_t blocks, bool cdrom, bool writable)
{
    td_usb_media_t m = {.stream = true, .cdrom = cdrom, .writable = writable, .block_count = blocks,
                        .block_size = cdrom ? 2048 : 512};
    strcpy(m.id, id);
    return m;
}
static void rejected_detach(void)
{
    td_usb_status_t before = s_status;
    uint32_t session = s_cdc_session;
    uint8_t *owned = s_lun[0].ram;
    bool requested = s_detach_requested;
    unsigned frees = production_frees;
    assert(td_usb_detach() == ESP_ERR_INVALID_STATE);
    assert(!memcmp(&before, &s_status, sizeof(before)) && session == s_cdc_session);
    assert(owned == s_lun[0].ram && requested == s_detach_requested && production_frees == frees);
}
/* Detach, then run the USB task's half: disconnect and release every owned RAM image. */
static void accepted_detach(void)
{
    uint32_t next = s_cdc_session + 1 ? s_cdc_session + 1 : 1;
    unsigned owned = owned_images(), frees = production_frees;
    assert(td_usb_detach() == ESP_OK);
    assert(s_status.publishing && !s_status.detached && s_detach_requested && s_cdc_session == next);
    assert(production_frees == frees);  /* nothing happens outside the USB task */
    media_transitions();
    assert(s_status.detached && s_status.publishing && !s_detach_requested && disconnects);
    assert(!s_lun[0].active && !s_lun[1].active && !strcmp(s_status.profile_id, "none"));
    assert(production_frees == frees + owned);
}
/* Detach (host already ejected), stage the given LUNs, attach, let the USB task present them, reconnect. */
static void present(const td_usb_media_t *lun0, const td_usb_media_t *lun1)
{
    fixture(); host_eject(0); accepted_detach();
    assert(td_usb_stage(0, lun0) == ESP_OK);
    if (lun1) { assert(td_usb_stage(1, lun1) == ESP_OK); }
    assert(td_usb_attach() == ESP_OK);
    media_transitions();
    assert(!s_status.publishing && s_status.media_present && !s_status.ejected);
    connect();
}

static void test_builtin_and_eject(void)
{
    fixture();
    /* USB MSC BOT 1.0 §3.1/§3.2 control request validation: wrong interface, recipient, direction, wValue, wLength. */
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_GET_MAX_LUN, 0, 0, 1, false);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_DEVICE, MSC_REQ_GET_MAX_LUN, 0, TD_USB_IF_MSC, 1, false);
    control_dir(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, TUSB_DIR_OUT, MSC_REQ_GET_MAX_LUN, 0, TD_USB_IF_MSC, 1,
                false);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_GET_MAX_LUN, 1, TD_USB_IF_MSC, 1, false);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_GET_MAX_LUN, 0, TD_USB_IF_MSC, 2, false);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_RESET, 0, 0, 0, false);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_DEVICE, MSC_REQ_RESET, 0, TD_USB_IF_MSC, 0, false);
    control_dir(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, TUSB_DIR_IN, MSC_REQ_RESET, 0, TD_USB_IF_MSC, 0, false);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_RESET, 1, TD_USB_IF_MSC, 0, false);
    control_dir(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, TUSB_DIR_OUT, MSC_REQ_RESET, 0, TD_USB_IF_MSC, 1, false);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_GET_MAX_LUN, 0, TD_USB_IF_MSC, 1, true);
    assert(control_len == 1 && control_reply[0] == 0);
    result_t r = bot(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && r.got == 36 && data[0] == 0x00 && (data[1] & 0x80) && !memcmp(&data[16], "Readonly profile", 16));
    assert(ready(0));
    r = bot(0, CDB(0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0), 8, true, data);
    assert(r.status == 0 && data[3] == 127 && data[6] == 2);  /* 128 blocks of 512 */
    unsigned reads = read_calls;
    r = bot(0, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 9, 0), 9 * 512, true, data);  /* 4096 + 512, served inline */
    assert(r.status == 0 && r.got == 4608 && data[0] == 0xA5 && data[4607] == 0xA5 && read_calls == reads + 2);
    assert(!notifies && s_status.msc_reads == 2);
    r = bot(0, CDB(0x2A, 0, 0, 0, 0, 0, 0, 0, 1, 0), 512, false, data);
    assert(r.status == 1 && s_status.msc_rejected_writes == 1);
    sense_is(0, 0x07, 0x27);
    /* The host holds the disk until it ejects it; then the disk is gone until it is presented again. */
    assert(!s_status.ejected);
    rejected_detach();
    host_eject(0);
    assert(s_status.ejected && !s_status.media_present && !ready(0));
    assert(td_usb_reinsert() == ESP_OK);
    media_transitions();
    connect();
    assert(!s_status.ejected && ready(0));
    puts("PASS td_usb mass storage: own class driver, max LUN, INQUIRY, inline built-in reads, write protect, "
         "host eject gates detach, reinsert");
}
static void test_detach_gate(void)
{
    fixture();
    rejected_detach();
    rejected_detach();
    host_eject(0);
    accepted_detach();
    rejected_detach();  /* never during a transition */
    fixture(); host_eject(0); s_task = NULL;
    rejected_detach();
    s_task = &task_marker;
    fixture(); tud_umount_cb();  /* no host configured: nothing to spare */
    accepted_detach();
    puts("PASS detach: refused while the host holds the media (no override), allowed after eject or hostless");
}
static void rejected_stage(uint8_t lun, const td_usb_media_t *m, esp_err_t error)
{
    td_usb_status_t before = s_status;
    lun_t staged[TD_USB_LUN_COUNT];
    bool flags[TD_USB_LUN_COUNT];
    memcpy(staged, s_stage, sizeof(staged));
    memcpy(flags, s_staged, sizeof(flags));
    unsigned frees = production_frees;
    assert(td_usb_stage(lun, m) == error);
    assert(!memcmp(&before, &s_status, sizeof(before)) && production_frees == frees);
    assert(!memcmp(staged, s_stage, sizeof(staged)) && !memcmp(flags, s_staged, sizeof(flags)));
    if (m && m->ram) { m->ram[0] = 0x5A; }  /* ASan detects an incorrectly freed caller buffer here */
}
static void test_stage_attach(void)
{
    fixture();
    uint8_t *candidate = malloc(65536); assert(candidate);
    td_usb_media_t m = ram_media(candidate, "demo");
    rejected_stage(0, &m, ESP_ERR_INVALID_STATE);
    assert(td_usb_attach() == ESP_ERR_INVALID_STATE);
    host_eject(0);
    accepted_detach();
    assert(td_usb_attach() == ESP_ERR_INVALID_STATE);
    rejected_stage(TD_USB_LUN_COUNT, &m, ESP_ERR_INVALID_ARG);
    rejected_stage(0, NULL, ESP_ERR_INVALID_ARG);
    td_usb_media_t bad = m; bad.block_count = 0; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = m; bad.id[0] = 0; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = m; memset(bad.id, 'x', sizeof(bad.id)); rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = m; bad.writable = true; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = m; bad.block_size = 2048; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = m; bad.cdrom = true; bad.block_size = 2048; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = m; bad.ram = NULL; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = m; bad.stream = true; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = m; bad.builtin = true; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    td_usb_media_t cd = stream_media("x.iso", 10, true, true); rejected_stage(0, &cd, ESP_ERR_INVALID_ARG);
    cd = stream_media("x.iso", 10, true, false); cd.block_size = 512; rejected_stage(0, &cd, ESP_ERR_INVALID_ARG);
    cd = stream_media("big.iso", 4173825, true, false); rejected_stage(0, &cd, ESP_ERR_INVALID_ARG);  /* > DVD-9 */
    s_task = NULL; rejected_stage(0, &m, ESP_ERR_INVALID_STATE); s_task = &task_marker;
    memset(candidate, 0xC3, 65536);
    assert(td_usb_stage(0, &m) == ESP_OK && s_staged[0] && s_stage[0].ram == candidate);
    uint8_t *other = malloc(65536); assert(other);
    memset(other, 0xC4, 65536);
    td_usb_media_t m2 = ram_media(other, "demo");
    unsigned frees = production_frees;
    assert(td_usb_stage(0, &m2) == ESP_OK && production_frees == frees + 1 && s_stage[0].ram == other);
    assert(td_usb_stage(1, NULL) == ESP_OK && !s_staged[1]);
    assert(td_usb_attach() == ESP_OK && td_usb_attach() == ESP_ERR_INVALID_STATE);
    uint8_t *late = malloc(65536); assert(late);
    td_usb_media_t m3 = ram_media(late, "late");
    rejected_stage(0, &m3, ESP_ERR_INVALID_STATE);
    free(late);
    media_transitions();
    connect();
    assert(!s_status.publishing && !s_status.detached && !s_status.ejected && s_lun[0].ram == other);
    assert(!strcmp(s_status.profile_id, "demo") && s_status.profile_size == 65536 && s_status.lun_count == 1);
    result_t r = bot(0, CDB(0x28, 0, 0, 0, 0, 127, 0, 0, 1, 0), 512, true, data);
    assert(r.status == 0 && data[0] == 0xC4 && data[511] == 0xC4);
    host_eject(0); accepted_detach();
    fixture(); host_eject(0);
    s_cdc_session = UINT32_MAX;
    accepted_detach();
    assert(s_cdc_session == 1);
    td_usb_media_t b = builtin_media();
    assert(td_usb_stage(0, &b) == ESP_OK && td_usb_attach() == ESP_OK);
    media_transitions();
    connect();
    assert(s_lun[0].builtin && !s_lun[0].ram && !strcmp(s_status.profile_id, "builtin") && ready(0));
    puts("PASS stage/attach: only while detached, shape checks keep caller ownership, restage frees, built-in");
}
static void test_stream_disk(void)
{
    td_usb_media_t img = stream_media("boot.img", 1000, false, true);
    present(&img, NULL);
    for (size_t i = 0; i < sizeof(card); i++) { card[i] = (uint8_t)(i * 13U + i / 512U); }
    result_t r = bot(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && !memcmp(&data[16], "Card image disk ", 16));
    /* No worker registered: the read fails as a medium error, nothing reaches a task. */
    r = bot(0, CDB(0x28, 0, 0, 0, 0, 10, 0, 0, 8, 0), 4096, true, data);
    assert(r.status == 1 && !notifies);
    sense_is(0, 0x03, 0x11);
    td_usb_set_io_task(&worker_marker);
    r = bot(0, CDB(0x28, 0, 0, 0, 0, 10, 0, 0, 20, 0), 20 * 512, true, data);  /* 4096 + 4096 + 2048 */
    assert(r.status == 0 && r.got == 10240 && !memcmp(data, &card[10 * 512], 10240) && notifies == 3);
    assert(s_status.msc_reads == 3);
    for (size_t i = 0; i < 9 * 512; i++) { data[i] = (uint8_t)(0x40 ^ i); }
    r = bot(0, CDB(0x2A, 0, 0, 0, 0x03, 0xDF, 0, 0, 9, 0), 9 * 512, false, data);  /* blocks 991..999, the last */
    assert(r.status == 0 && !memcmp(&card[991 * 512], data, 9 * 512) && s_status.msc_writes == 2);
    r = bot(0, CDB(0x28, 0, 0, 0, 0x03, 0xE8, 0, 0, 1, 0), 512, true, data);  /* block 1000: past the end */
    assert(r.status == 1);
    sense_is(0, 0x05, 0x21);

    /* A reset while the worker holds a request: zero-copy buffer is swapped out for s_spare so the transfer
     * buffers are never shared with Core 1 (even across consecutive resets), the stale completion is ignored,
     * and the next request waits until the worker has reported. */
    worker_hold = true;
    send_cbw(900, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 0, 0, 0, 16, 0}, 10, 16 * 512, true);
    assert(worker_step() && held_valid && td_usb_io_current(&held));
    uint8_t *held_buf = held.buf;
    assert(held_buf == s_bot.buf[0] || held_buf == s_bot.buf[1]);
    connect();  /* bus reset -> swaps held_buf into s_spare */
    assert(!td_usb_io_current(&held) && s_spare == held_buf);
    assert(s_bot.buf[0] != held_buf && s_bot.buf[1] != held_buf && s_bot.buf[0] != s_bot.buf[1]);
    connect();  /* second consecutive reset before worker finishes: swap is a safe no-op */
    assert(s_spare == held_buf && s_bot.buf[0] != held_buf && s_bot.buf[1] != held_buf && s_bot.buf[0] != s_bot.buf[1]);
    worker_hold = false;
    r = bot(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);  /* runs while the worker still holds s_spare */
    assert(r.status == 0 && data[8] == 'T');
    send_cbw(901, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 2, 0, 0, 2, 0}, 10, 1024, true);
    assert(!s_io_pending && s_queued_valid);  /* queued: the worker has not reported yet */
    worker_finish(&held);                      /* scribbles only s_spare, never s_bot.buf[0..1] */
    held_valid = false;
    run_deferred();
    assert(s_io_pending && !s_queued_valid);   /* now handed over */
    assert(worker_step() && ep.in_q && !memcmp(ep.in_buf, &card[1024], 1024));
    ep.in_q = false;
    drv->xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, 1024);
    assert(ep.in_q && ep.in_len == 13 && ep.in_buf[12] == 0);
    ep.in_q = false;
    drv->xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, 13);
    /* Mass Storage Reset with a request waiting: dropped and swapped cleanly. */
    worker_hold = true;
    send_cbw(902, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 0, 0, 0, 16, 0}, 10, 16 * 512, true);
    assert(worker_step() && held_valid);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_RESET, 0, TD_USB_IF_MSC, 0, true);
    clear_halt(EP_IN);
    clear_halt(EP_OUT);
    assert(!td_usb_io_current(&held) && s_spare == held.buf && ep.out_q);
    worker_hold = false;
    worker_finish(&held);
    held_valid = false;
    run_deferred();
    r = bot(0, CDB(0x28, 0, 0, 0, 0, 4, 0, 0, 1, 0), 512, true, data);
    assert(r.status == 0 && !memcmp(data, &card[4 * 512], 512));
    /* Unsolicited CLEAR_FEATURE(ENDPOINT_HALT) mid-data-IN while worker holds a request: drops request & swaps buffer. */
    worker_hold = true;
    send_cbw(905, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 5, 0, 0, 16, 0}, 10, 16 * 512, true);
    assert(worker_step() && held_valid && s_bot.io_busy);
    clear_halt(EP_IN);
    assert(!s_bot.io_busy && !td_usb_io_current(&held) && s_spare == held.buf);
    assert(ep.in_q && ep.in_len == 13 && ep.in_buf[12] == 1);  /* failed CSW sent cleanly */
    ep.in_q = false;
    drv->xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, 13);
    worker_hold = false;
    worker_finish(&held);
    held_valid = false;
    run_deferred();
    r = bot(0, CDB(0x28, 0, 0, 0, 0, 6, 0, 0, 1, 0), 512, true, data);
    assert(r.status == 0 && !memcmp(data, &card[6 * 512], 512));
    /* td_usb_io_wait(): returns an already-pending request without blocking (ulTaskNotifyTake not called);
     * blocks only when nothing is pending yet. */
    td_usb_io_t probe;
    unsigned waits = notify_waits;
    assert(!td_usb_io_wait(&probe, 50) && notify_waits == waits + 1);
    send_cbw(903, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0}, 10, 512, true);
    assert(s_io_pending);
    waits = notify_waits;
    assert(td_usb_io_wait(&probe, 1000) && notify_waits == waits && !s_io_pending);
    worker_finish(&probe);
    run_deferred();
    assert(ep.in_q && ep.in_len == 512 && !memcmp(ep.in_buf, &card[512], 512));
    ep.in_q = false;
    drv->xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, 512);
    assert(ep.in_q && ep.in_len == 13 && ep.in_buf[12] == 0);
    ep.in_q = false;
    drv->xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, 13);

    /* Non-success xfer_cb result drops stale I/O and stalls for Reset Recovery instead of advancing BOT. */
    send_cbw(904, 0, (const uint8_t[]){0x28, 0, 0, 0, 0, 2, 0, 0, 1, 0}, 10, 512, true);
    assert(worker_step() && ep.in_q);
    ep.in_q = false;
    drv->xfer_cb(0, EP_IN, XFER_RESULT_FAILED, 0);
    assert(ep.in_stall && ep.out_stall && !s_bot.in_busy && !s_bot.out_busy);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_RESET, 0, TD_USB_IF_MSC, 0, true);
    clear_halt(EP_IN);
    clear_halt(EP_OUT);
    assert(ep.out_q);
    r = bot(0, CDB(0x28, 0, 0, 0, 0, 3, 0, 0, 1, 0), 512, true, data);
    assert(r.status == 0 && !memcmp(data, &card[3 * 512], 512));
    puts("PASS td_usb stream disk: zero-copy 3-buffer pool, chunks, range, "
         "stale request buffer swap after bus reset / MSR / ClearHalt, queued until the worker reports, "
         "io_wait check-before-block, failed xfer recovery");
}
static void test_optical_dual(void)
{
    uint8_t *answers = malloc(65536); assert(answers);
    memset(answers, 0x3C, 65536);
    td_usb_media_t iso = stream_media("rescue.iso", 250, true, false);
    td_usb_media_t ans = ram_media(answers, "answers");
    present(&iso, &ans);
    td_usb_set_io_task(&worker_marker);
    for (size_t i = 0; i < sizeof(card); i++) { card[i] = (uint8_t)(i ^ (i >> 11)); }
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_GET_MAX_LUN, 0, TD_USB_IF_MSC, 1, true);
    assert(control_reply[0] == 1 && s_status.lun_count == 2);
    result_t r = bot(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && data[0] == 0x05 && !memcmp(&data[16], "Virtual DVD-ROM ", 16));
    assert(!ready(0) && ready(0));  /* power-on attention once, then a CD-ROM in a closed tray */
    r = bot(0, CDB(0x46, 0, 0, 0, 0, 0, 0, 0, 255, 0), 255, true, data);
    assert(r.status == 0 && data[6] == 0x00 && data[7] == 0x08);  /* current profile: CD-ROM */
    r = bot(1, CDB(0x28, 0, 0, 0, 0, 3, 0, 0, 1, 0), 512, true, data);  /* LUN 1 inline from RAM */
    assert(r.status == 0 && data[0] == 0x3C);
    r = bot(0, CDB(0x28, 0, 0, 0, 0, 2, 0, 0, 2, 0), 4096, true, data);
    assert(r.status == 0 && !memcmp(data, &card[2 * 2048], 4096));
    /* READ CD, raw sectors: the worker synthesizes them; the host gets exact ECMA-130 Mode 1 frames. */
    r = bot(0, CDB(0xBE, 0, 0, 0, 0, 16, 0, 0, 3, 0xF8, 0, 0), 3 * 2352, true, data);
    assert(r.status == 0 && r.got == 3 * 2352);
    for (uint32_t k = 0; k < 3; k++) {
        uint8_t raw[TD_CD_FRAME_BYTES];
        td_cd_mode1(16 + k, &card[(16 + k) * 2048], raw);
        assert(!memcmp(&data[k * 2352], raw, sizeof(raw)));
    }
    /* The host locks the tray (mounted): it holds the media, and so do both LUNs until each is ejected. */
    assert(bot(0, CDB(0x1E, 0, 0, 0, 1, 0), 0, true, data).status == 0);
    assert(bot(0, CDB(0x1B, 0, 0, 0, 0x02, 0), 0, true, data).status == 1);
    sense_is(0, 0x05, 0x53);
    assert(!s_status.ejected && !s_status.lun[0].ejected);
    rejected_detach();
    assert(bot(0, CDB(0x1E, 0, 0, 0, 0, 0), 0, true, data).status == 0);
    host_eject(0);  /* the tray opens */
    assert(s_status.lun[0].ejected && !s_status.lun[1].ejected && !s_status.ejected);
    rejected_detach();  /* LUN 1 is still held */
    host_eject(1);
    assert(s_status.ejected);
    accepted_detach();
    assert(production_frees == 1);
    puts("PASS td_usb optical + dual LUN: DVD-ROM drive holding a CD-ROM, power-on attention, READ CD frames "
         "from the worker, locked tray, a switch waits for every LUN to be ejected");
}
static void test_tray(void)
{
    td_usb_media_t cd1 = stream_media("cd1.iso", 250, true, false);
    present(&cd1, NULL);
    td_usb_set_io_task(&worker_marker);
    assert(!ready(0) && ready(0));  /* power-on attention, then the disc */
    assert(bot(0, CDB(0x1E, 0, 0, 0, 1, 0), 0, true, data).status == 0);  /* the computer locks it (mounted) */
    /* The dongle's eject while the computer holds the disc: only an eject request event, nothing taken. */
    assert(td_usb_tray(TD_TRAY_OPEN, NULL) == ESP_ERR_INVALID_STATE);
    result_t r = bot(0, CDB(0x4A, 1, 0, 0, 0x10, 0, 0, 0, 8, 0), 8, true, data);
    assert(r.status == 0 && data[2] == 4 && data[4] == 1 && !s_status.lun[0].tray_open && s_status.lun[0].locked);
    td_usb_media_t cd2 = stream_media("cd2.iso", 200, true, false);
    assert(td_usb_tray(TD_TRAY_PUT, &cd2) == ESP_ERR_INVALID_STATE);  /* not into a closed tray */
    assert(bot(0, CDB(0x1E, 0, 0, 0, 0, 0), 0, true, data).status == 0);
    host_eject(0);
    assert(s_status.lun[0].tray_open && s_status.ejected);
    /* The computer released it: a new disc goes into the tray, the tray closes, USB stays connected. */
    unsigned before = disconnects;
    td_usb_media_t bad = cd2; bad.block_count = 4173825;
    assert(td_usb_tray(TD_TRAY_PUT, &bad) == ESP_ERR_INVALID_ARG);
    bad = stream_media("x.img", 200, false, false);
    assert(td_usb_tray(TD_TRAY_PUT, &bad) == ESP_ERR_INVALID_ARG);
    assert(td_usb_tray(TD_TRAY_PUT, &cd2) == ESP_OK && !strcmp(s_status.profile_id, "cd2.iso"));
    assert(td_usb_tray(TD_TRAY_CLOSE, NULL) == ESP_OK);
    assert(disconnects == before);
    assert(!ready(0) && ready(0));  /* medium changed, then ready */
    r = bot(0, CDB(0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0), 8, true, data);
    assert(r.status == 0 && data[3] == 199);  /* the new disc's capacity */
    r = bot(0, CDB(0x4A, 1, 0, 0, 0x10, 0, 0, 0, 8, 0), 8, true, data);
    assert(data[4] == 2 && data[5] == 0x02);  /* new media, present */
    refresh_media_state();
    assert(!s_status.ejected && s_status.lun[0].block_count == 200 && s_status.lun[0].disc == TD_DISC_CD);
    /* A sidecar asked for a DVD: the same small image goes in as a DVD-ROM. */
    host_eject(0);
    td_usb_media_t dvd = stream_media("dvd.iso", 200, true, false);
    dvd.disc = TD_DISC_WANT_DVD;
    assert(td_usb_tray(TD_TRAY_PUT, &dvd) == ESP_OK && td_usb_tray(TD_TRAY_CLOSE, NULL) == ESP_OK);
    assert(!ready(0) && ready(0));
    r = bot(0, CDB(0x46, 0, 0, 0, 0, 0, 0, 0, 255, 0), 255, true, data);
    assert(data[6] == 0x00 && data[7] == 0x10);
    /* With no computer configured, the eject button simply opens the tray. */
    tud_umount_cb();
    assert(td_usb_tray(TD_TRAY_OPEN, NULL) == ESP_OK && s_scsi.lun[0].tray_open);
    tud_mount_cb();
    /* A disk on LUN 0 has no tray. */
    td_usb_media_t img = stream_media("boot.img", 1000, false, false);
    present(&img, NULL);
    assert(td_usb_tray(TD_TRAY_OPEN, NULL) == ESP_ERR_NOT_SUPPORTED);
    assert(td_usb_tray(TD_TRAY_CLOSE, NULL) == ESP_ERR_NOT_SUPPORTED);
    puts("PASS td_usb tray: eject only asks while held, disc change in the open tray without re-enumeration, "
         "medium changed + new capacity, sidecar DVD, hostless eject, no tray on a disk");
}
/* A medium change on LUN 0 (td_usb_change): the same device takes another medium without re-enumeration, once the host
 * has let go of LUN 0 alone; the tools disk the host still has mounted on LUN 1 stays as it is. */
static void attach_with(const td_usb_media_t *lun0, const td_usb_media_t *lun1);
static void test_medium_change(void)
{
    static uint8_t flash[64 * 512];
    td_usb_media_t t = {.flash = flash, .block_count = 64, .block_size = 512};
    strcpy(t.id, "tools");
    fixture();
    assert(td_usb_set_tools(&t) == ESP_OK);
    td_usb_media_t a = stream_media("a.img", 1000, false, false);
    attach_with(&a, NULL);
    td_usb_set_io_task(&worker_marker);
    for (size_t i = 0; i < sizeof(card); i++) { card[i] = (uint8_t)(i * 7 + (i >> 9)); }
    assert(ready(0) && ready(1) && s_status.lun[1].tools);

    /* What counts as the same device: another streamed card image; not a disc, the built-in disk or the reader. */
    td_usb_media_t b = stream_media("b.img", 500, false, true);
    td_usb_media_t cd = stream_media("c.iso", 200, true, false);
    td_usb_media_t built = builtin_media();
    td_usb_media_t rd = {.stream = true, .reader = true, .writable = true, .block_count = 1000, .block_size = 512};
    strcpy(rd.id, "card-reader");
    assert(td_usb_can_change(&b) && !td_usb_can_change(&cd) && !td_usb_can_change(&built) && !td_usb_can_change(&rd));
    td_usb_media_t empty = b; empty.block_count = 0;
    assert(td_usb_change(NULL) == ESP_ERR_INVALID_ARG && td_usb_change(&empty) == ESP_ERR_INVALID_ARG);

    /* The host holds LUN 0 (mounted, removal prevented): never changed under it, and its eject is refused. */
    assert(bot(0, CDB(0x1E, 0, 0, 0, 1, 0), 0, true, data).status == 0);
    assert(td_usb_change(&b) == ESP_ERR_INVALID_STATE && !strcmp(s_status.profile_id, "a.img"));
    assert(bot(0, CDB(0x1B, 0, 0, 0, 0x02, 0), 0, true, data).status == 1);
    sense_is(0, 0x05, 0x53);
    assert(bot(0, CDB(0x1E, 0, 0, 0, 0, 0), 0, true, data).status == 0);

    /* It ejects LUN 0 alone: a switch that re-enumerates still waits (the tools disk is held), a medium change does not. */
    host_eject(0);
    assert(s_status.lun[0].ejected && !s_status.lun[1].ejected && !s_status.ejected);
    rejected_detach();
    unsigned before = disconnects, sessions = s_status.sessions;
    uint32_t cdc = s_cdc_session;
    assert(td_usb_change(&cd) == ESP_ERR_NOT_SUPPORTED && td_usb_change(&built) == ESP_ERR_NOT_SUPPORTED);
    assert(td_usb_change(&b) == ESP_OK);
    assert(disconnects == before && s_status.sessions == sessions && s_cdc_session == cdc && !s_status.publishing);
    assert(!strcmp(s_status.profile_id, "b.img") && s_status.lun[0].block_count == 500 && s_status.lun[0].writable);
    assert(s_status.lun[1].active && s_status.lun[1].tools && !s_status.lun[1].ejected);
    /* The host's next command learns of the new medium, then reads it: same device, new capacity, writable. */
    assert(!ready(0));  /* UNIT ATTENTION, consumed */
    assert(ready(0) && !s_status.lun[0].ejected);
    result_t r = bot(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && data[0] == 0x00 && data[1] == 0x80 && !memcmp(&data[16], "Card image disk ", 16));
    r = bot(0, CDB(0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0), 8, true, data);
    assert(r.status == 0 && data[2] == 0x01 && data[3] == 0xF3);  /* last LBA 499 */
    r = bot(0, CDB(0x1A, 0, 0x3F, 0, 192, 0), 192, true, data);
    assert(r.status == 0 && !(data[2] & 0x80));  /* no write protection */
    r = bot(0, CDB(0x28, 0, 0, 0, 0, 3, 0, 0, 2, 0), 1024, true, data);
    assert(r.status == 0 && !memcmp(data, &card[3 * 512], 1024));
    memset(data, 0x5A, 512);
    r = bot(0, CDB(0x2A, 0, 0, 0, 0, 9, 0, 0, 1, 0), 512, false, data);
    assert(r.status == 0 && card[9 * 512] == 0x5A);
    r = bot(1, CDB(0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0), 512, true, data);
    assert(r.status == 0 && !memcmp(data, &flash[512], 512));  /* LUN 1 untouched throughout */

    /* Back to a read-only image: write protection comes with the medium. */
    host_eject(0);
    assert(td_usb_change(&a) == ESP_OK && !ready(0) && ready(0));
    r = bot(0, CDB(0x1A, 0, 0x3F, 0, 192, 0), 192, true, data);
    assert(r.status == 0 && (data[2] & 0x80));
    r = bot(0, CDB(0x2A, 0, 0, 0, 0, 9, 0, 0, 1, 0), 512, false, data);
    assert(r.status == 1);
    sense_is(0, 0x07, 0x27);

    /* No host configured: nobody holds LUN 0, so it changes in place. During a switch nothing changes. */
    tud_umount_cb();
    assert(td_usb_change(&b) == ESP_OK && !strcmp(s_status.profile_id, "b.img"));
    tud_mount_cb();
    assert(!ready(0) && ready(0));  /* the next host hears of it first */
    host_eject(0);
    host_eject(1);
    assert(td_usb_detach() == ESP_OK && td_usb_change(&a) == ESP_ERR_INVALID_STATE);
    media_transitions();

    /* The optical drive through the same call: the disc goes into the tray, which closes. */
    td_usb_media_t cd1 = stream_media("cd1.iso", 250, true, false);
    present(&cd1, NULL);
    td_usb_set_io_task(&worker_marker);
    assert(!ready(0) && ready(0));
    assert(td_usb_can_change(&cd) && !td_usb_can_change(&b));
    assert(bot(0, CDB(0x1E, 0, 0, 0, 1, 0), 0, true, data).status == 0);
    assert(td_usb_change(&cd) == ESP_ERR_INVALID_STATE);  /* a disc the host holds in a closed tray */
    assert(bot(0, CDB(0x1E, 0, 0, 0, 0, 0), 0, true, data).status == 0);
    host_eject(0);
    assert(td_usb_change(&b) == ESP_ERR_NOT_SUPPORTED);
    td_usb_media_t huge = cd; huge.block_count = 4173825;
    assert(td_usb_change(&huge) == ESP_ERR_INVALID_ARG && s_scsi.lun[0].tray_open);
    assert(td_usb_change(&cd) == ESP_OK && !s_scsi.lun[0].tray_open && !strcmp(s_status.profile_id, "c.iso"));
    assert(!ready(0) && ready(0));
    r = bot(0, CDB(0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0), 8, true, data);
    assert(r.status == 0 && data[3] == 199);
    tud_umount_cb();  /* no host: the tray opens for the next disc by itself */
    assert(td_usb_change(&cd1) == ESP_OK && !s_scsi.lun[0].tray_open && s_status.lun[0].block_count == 250);
    tud_mount_cb();
    puts("PASS td_usb medium change: the same device takes another medium without re-enumeration once LUN 0 alone is "
         "ejected (tools disk kept), never under a host that holds it, UNIT ATTENTION + new capacity and write "
         "protection, another device refused, hostless change, the drive through the same call");
}
static void input_text(const char *text)
{
    assert(strlen(text) < sizeof(rx));
    strcpy(rx, text); rx_used = strlen(text); rx_at = 0;
}
static void test_sessions(bool publish)
{
    fixture();
    uint32_t old = s_cdc_session;
    char command[160]; uint32_t session;
    input_text("old-command\n"); serial_step();
    assert(td_usb_reply_session("old-reply", 0, old) == ESP_OK);
    assert(s_commands->count == 1 && s_replies->count == 1);
    assert(td_usb_reinsert() == ESP_ERR_INVALID_STATE);
    host_eject(0);
    tx_used = 0; tx[0] = 0;
    assert((publish ? td_usb_detach() : td_usb_reinsert()) == ESP_OK);
    assert(s_cdc_session == old + 1 && s_status.publishing);
    assert(td_usb_reply_session("late-old", 0, old) == ESP_ERR_INVALID_STATE);
    assert(td_usb_reply("unbound-during-transition", 0) == ESP_ERR_INVALID_STATE);
    assert(!td_usb_command(command, sizeof(command), 0, &session));
    input_text("held-command\n"); serial_step();
    assert(rx_at == 0 && tx_used == 0 && s_replies->count == 1);
    assert(td_usb_reinsert() == ESP_ERR_INVALID_STATE);
    s_status.publishing = false;  /* model a completed transition without running the USB task */
    assert(td_usb_reply_session("late-old", 0, old) == ESP_ERR_INVALID_STATE);
    assert(td_usb_reply_session("fresh", 0, s_cdc_session) == ESP_OK);
    serial_step();
    assert(!strcmp(tx, "fresh\r\n") && s_replies->count == 0);
    assert(td_usb_command(command, sizeof(command), 0, &session));
    assert(!strcmp(command, "held-command") && session == s_cdc_session);
    input_text("partial-old"); serial_step();
    tud_umount_cb(); tud_mount_cb();
    input_text("new\n"); serial_step();
    assert(td_usb_command(command, sizeof(command), 0, &session) && !strcmp(command, "new"));
    assert(td_usb_reply_session("stale-after-mount", 0, old) == ESP_ERR_INVALID_STATE);
    assert(td_usb_reply_session(NULL, 0, session) == ESP_ERR_INVALID_ARG);
    for (unsigned i = 0; i < 12; i++) { assert(td_usb_reply("full", 0) == ESP_OK); }
    assert(td_usb_reply("overflow", 0) == ESP_ERR_TIMEOUT);
    puts(publish ? "PASS detach session advance and stale CDC command/reply filtering" :
                   "PASS reinsert session advance and stale CDC command/reply filtering");
}
/* HID through the real glue: the USB task's send step (td_usb_hid_poll) with TinyUSB's endpoint and protocol. */
static const uint8_t KB_A[TD_HID_KEYBOARD_LEN] = {TD_HID_ID_KEYBOARD, 0, 0, 0x04, 0, 0, 0, 0, 0};
static const uint8_t KB_UP[TD_HID_KEYBOARD_LEN] = {TD_HID_ID_KEYBOARD};
static const uint8_t MS_MOVE[TD_HID_MOUSE_LEN] = {TD_HID_ID_MOUSE, 0, 10, 0, 0};
static const uint8_t MS_UP[TD_HID_MOUSE_LEN] = {TD_HID_ID_MOUSE};
/* Runs the send step until it has nothing left, the host completing each transfer; returns the reports it got. */
static unsigned hid_drain(void)
{
    unsigned before = hid_logged;
    for (int guard = 0; guard < 64; guard++) {
        unsigned n = hid_logged;
        td_usb_hid_poll();
        if (hid_logged == n) { break; }
        assert(s_hid_busy);
        td_usb_hid_poll();  /* busy: nothing more until the host takes it */
        assert(hid_logged == n + 1);
        tud_hid_report_complete_cb(0, hid_log[n], hid_log_len[n]);
    }
    return hid_logged - before;
}
static bool hid_got(unsigned at, const uint8_t *bytes, size_t len)
{
    return hid_log_len[at] == len && !memcmp(hid_log[at], bytes, len);
}
static bool releases_at(unsigned at)  /* the zero keyboard report, then the zero mouse report (report protocol) */
{
    return hid_got(at, KB_UP, sizeof(KB_UP)) && hid_got(at + 1, MS_UP, sizeof(MS_UP));
}
static void test_hid_send(void)
{
    fixture();
    /* Closed: nothing but zero reports; open: sent in report protocol as ID + payload. */
    assert(!td_usb_hid_is_open());
    assert(td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_ERR_INVALID_STATE);
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK && td_usb_hid_is_open());
    assert(td_usb_hid_open(TD_HID_SRC_USB) == ESP_ERR_INVALID_STATE);
    assert(td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK && td_usb_hid_submit(MS_MOVE, sizeof(MS_MOVE)) == ESP_OK);
    assert(hid_drain() == 2 && hid_got(0, KB_A, 9) && hid_got(1, MS_MOVE, 5));
    /* Not ready (unconfigured or suspended): nothing leaves; a full queue refuses and drops nothing. */
    hid_ready = false;
    for (unsigned i = 0; i < TD_USB_HID_QUEUE_MAX; i++) { assert(td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK); }
    assert(td_usb_hid_submit(KB_UP, sizeof(KB_UP)) == ESP_ERR_TIMEOUT && hid_drain() == 0);
    hid_ready = true;
    /* A send the stack refuses stays queued. */
    hid_refuse = true;
    td_usb_hid_poll();
    assert(!s_hid_busy && hid_logged == 2);
    hid_refuse = false;
    assert(hid_drain() == TD_USB_HID_QUEUE_MAX);
    /* Boot protocol (SET_PROTOCOL): the keyboard without its ID, the mouse withheld and counted. */
    hid_protocol = HID_PROTOCOL_BOOT;
    tud_hid_set_protocol_cb(0, HID_PROTOCOL_BOOT);
    unsigned at = hid_logged;
    assert(td_usb_hid_submit(MS_MOVE, sizeof(MS_MOVE)) == ESP_OK && td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK);
    assert(td_usb_hid_submit(MS_UP, sizeof(MS_UP)) == ESP_OK);
    assert(hid_drain() == 1 && hid_got(at, &KB_A[1], 8));
    td_usb_hid_status_t st;
    td_usb_hid_status(&st);
    assert(st.boot_protocol && st.held == 1 && st.sent == 2 + TD_USB_HID_QUEUE_MAX + 1 && st.refused == 2);
    /* A failed IN transfer frees the endpoint too. */
    assert(td_usb_hid_submit(KB_UP, sizeof(KB_UP)) == ESP_OK);
    td_usb_hid_poll();
    assert(s_hid_busy);
    tud_hid_report_failed_cb(0, HID_REPORT_TYPE_INPUT, hid_log[hid_logged - 1], 0);
    assert(!s_hid_busy);
    puts("PASS HID send step: gate, report protocol ID + payload, boot keyboard 8 bytes, boot mouse held, not ready "
         "holds, full queue ESP_ERR_TIMEOUT, refused send retried, busy until the transfer ends");
}
static void test_hid_stops(void)
{
    fixture();
    /* A stop: what was queued is never sent; the releases go next. */
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK && td_usb_hid_submit(MS_MOVE, sizeof(MS_MOVE)) == ESP_OK);
    td_usb_hid_stop(TD_HID_STOP_COMMAND);
    assert(td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_ERR_INVALID_STATE);
    assert(hid_drain() == 2 && releases_at(0));
    td_usb_hid_status_t st;
    td_usb_hid_status(&st);
    assert(!st.open && st.last_stop == TD_HID_STOP_COMMAND && st.dropped == 2 && st.nonzero == 0);
    /* A finished activation keeps its queue: the last key, then the releases. */
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK && td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK);
    td_usb_hid_stop(TD_HID_STOP_FINISHED);
    assert(td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_ERR_INVALID_STATE);
    assert(hid_drain() == 3 && hid_got(2, KB_A, 9) && releases_at(3));
    td_usb_hid_status(&st);
    assert(st.last_stop == TD_HID_STOP_FINISHED && st.dropped == 2 && st.nonzero == 1);
    hid_logged = 0;
    /* Mount and umount close the gate. */
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK && td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK);
    tud_mount_cb();
    td_usb_hid_status(&st);
    assert(!st.open && st.last_stop == TD_HID_STOP_USB && hid_drain() == 2 && releases_at(0));
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK);
    tud_umount_cb();
    assert(!td_usb_hid_is_open());
    tud_mount_cb();
    /* A CDC session end stops the USB source: DTR dropped ... */
    tud_cdc_line_state_cb(0, true, false);
    hid_cdc_step();
    assert(td_usb_hid_open(TD_HID_SRC_USB) == ESP_OK);
    hid_cdc_step();
    assert(td_usb_hid_is_open());
    tud_cdc_line_state_cb(0, false, false);
    hid_cdc_step();
    td_usb_hid_status(&st);
    assert(!st.open && st.last_stop == TD_HID_STOP_USB);
    /* ... or a new session (a media change advances it), but never the phone's activation. */
    tud_cdc_line_state_cb(0, true, false);
    hid_cdc_step();
    assert(td_usb_hid_open(TD_HID_SRC_USB) == ESP_OK);
    host_eject(0);
    assert(td_usb_reinsert() == ESP_OK);
    hid_cdc_step();
    assert(!td_usb_hid_is_open());
    media_transitions();
    connect();
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK);
    tud_cdc_line_state_cb(0, false, false);
    hid_cdc_step();
    s_cdc_session++;
    hid_cdc_step();
    assert(td_usb_hid_is_open());
    td_usb_hid_stop(TD_HID_STOP_FINISHED);
    /* However many mounts, a device with no further activation sends nothing that is not all zero. */
    for (unsigned i = 0; i < 10; i++) { tud_umount_cb(); tud_mount_cb(); hid_drain(); }
    td_usb_hid_status(&st);
    assert(st.nonzero == 1);
    puts("PASS HID stops: queued reports never sent, releases next; FINISHED sends its queue first; mount and umount "
         "close the gate; a CDC session end (DTR, new session) closes it for the USB source only; nonzero counts keys "
         "only");
}
/* One GPIO0 edge at time ms, leaving the line low (pressed) or high. */
static void edge(int64_t ms, bool low)
{
    clock_us = ms * 1000;
    button_low = low;
    isr_fn(NULL);
}
static void test_hid_button(void)
{
    fixture();
    /* Installed once: GPIO0 input with pull-up, any edge, the IRAM service (already installed is fine). */
    s_button_installed = false;
    gpio_configs = 0;
    assert(td_usb_hid_install_button() == ESP_OK && td_usb_hid_install_button() == ESP_OK && gpio_configs == 1);
    assert(gpio_seen.pin_bit_mask == 1ULL && gpio_seen.mode == GPIO_MODE_INPUT);
    assert(gpio_seen.pull_up_en == GPIO_PULLUP_ENABLE && gpio_seen.pull_down_en == GPIO_PULLDOWN_DISABLE);
    assert(gpio_seen.intr_type == GPIO_INTR_ANYEDGE && isr_flags == ESP_INTR_FLAG_IRAM && isr_fn == button_isr);
    td_usb_hid_status_t st;
    /* A press while closed: no stop, not consumed. */
    uint32_t stops = s_gate.flushes;  /* a BUTTON stop drops the queue: one flush per stop */
    edge(1000, true); edge(1100, false);
    assert(s_gate.flushes == stops && !td_usb_hid_press_consumed() && hid_drain() == 0);
    /* A long stopping press: stopped at its start, releases next, consumed once; the release decides nothing. */
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK && td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK);
    edge(2000, true);
    td_usb_hid_status(&st);
    assert(!st.open && st.last_stop == TD_HID_STOP_BUTTON && st.dropped == 1 && s_gate.flushes == stops + 1);
    edge(4000, false);
    assert(td_usb_hid_press_consumed() && !td_usb_hid_press_consumed());
    assert(hid_drain() == 2 && releases_at(0));
    /* A short stopping press (td_board never reports it), then a normal press: the second is not consumed. */
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK);
    edge(5000, true); edge(5012, false);
    assert(!td_usb_hid_is_open() && s_gate.flushes == stops + 2);
    edge(6000, true); edge(6200, false);
    assert(!td_usb_hid_press_consumed() && s_gate.flushes == stops + 2);
    /* A stopping press with bounces on press and release: one stop, consumed. A bounce stops nothing, not even an
     * activation opened inside the bounce window. */
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK);
    edge(7000, true);
    edge(7001, false); edge(7002, true);
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK);
    edge(7003, false); edge(7004, true); edge(7029, false); edge(7030, true);
    assert(td_usb_hid_is_open() && s_gate.flushes == stops + 3);
    edge(7400, false); edge(7401, true); edge(7402, false);
    assert(td_usb_hid_is_open() && s_gate.flushes == stops + 3);
    assert(td_usb_hid_press_consumed() && !td_usb_hid_press_consumed());
    td_usb_hid_stop(TD_HID_STOP_COMMAND);
    /* A bounce that reads high at the press start still starts the press: the line was still and released. */
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK);
    edge(9000, false);
    assert(!td_usb_hid_is_open());
    edge(9001, true); edge(9300, false);
    assert(td_usb_hid_press_consumed());
    /* Held when installed: its release is no press. */
    s_button_installed = false;
    button_low = true;
    assert(td_usb_hid_install_button() == ESP_OK);
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK);
    edge(20000, false);
    assert(td_usb_hid_is_open() && !td_usb_hid_press_consumed());
    td_usb_hid_stop(TD_HID_STOP_COMMAND);
    hid_drain();
    /* The ISR stop itself. */
    unsigned at = hid_logged;
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK && td_usb_hid_submit(MS_MOVE, sizeof(MS_MOVE)) == ESP_OK);
    td_usb_hid_stop_from_isr(TD_HID_STOP_LINK);
    td_usb_hid_status(&st);
    assert(!st.open && st.last_stop == TD_HID_STOP_LINK && !td_usb_hid_press_consumed());
    assert(hid_drain() == 2 && releases_at(at));
    puts("PASS HID button: any edge with the IRAM service, each press decided at its start (30 ms still line): "
         "closed press not consumed, long press consumed once, short stopping press leaves nothing for the next, "
         "bounces one stop, held at install; ISR stop");
}
static void test_hid_control(void)
{
    fixture();
    uint8_t buf[16];
    /* GET_REPORT, the payload after the ID TinyUSB writes: keyboard and mouse as last sent, zeros when idle. */
    assert(tud_hid_get_report_cb(0, 1, HID_REPORT_TYPE_INPUT, buf, 8) == 8 && buf[2] == 0);
    assert(tud_hid_get_report_cb(0, 0, HID_REPORT_TYPE_INPUT, buf, 9) == 0);  /* no ID 0 in report protocol */
    assert(tud_hid_get_report_cb(0, 1, HID_REPORT_TYPE_FEATURE, buf, 8) == 0);
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK && td_usb_hid_submit(MS_MOVE, sizeof(MS_MOVE)) == ESP_OK);
    assert(hid_drain() == 2);
    assert(tud_hid_get_report_cb(0, 1, HID_REPORT_TYPE_INPUT, buf, 8) == 8 && !memcmp(buf, &KB_A[1], 8));
    assert(tud_hid_get_report_cb(0, 2, HID_REPORT_TYPE_INPUT, buf, 8) == 4 && buf[0] == 0 && buf[1] == 0);
    /* SET_REPORT output: the LEDs, by ID 1 in report protocol, ID 0 in boot protocol. */
    uint8_t leds = 0x02;
    tud_hid_set_report_cb(0, 1, HID_REPORT_TYPE_OUTPUT, &leds, 1);
    assert(tud_hid_get_report_cb(0, 1, HID_REPORT_TYPE_OUTPUT, buf, 8) == 1 && buf[0] == 0x02);
    td_usb_status_t us;
    td_usb_status(&us);
    assert(us.keyboard_leds == 0x02 && td_usb_hid_leds() == 0x02);
    leds = 0x01;
    tud_hid_set_report_cb(0, 0, HID_REPORT_TYPE_OUTPUT, &leds, 1);
    td_usb_status(&us);
    assert(us.keyboard_leds == 0x02 && td_usb_hid_leds() == 0x02);
    tud_hid_set_protocol_cb(0, HID_PROTOCOL_BOOT);
    tud_hid_set_report_cb(0, 0, HID_REPORT_TYPE_OUTPUT, &leds, 1);
    assert(tud_hid_get_report_cb(0, 0, HID_REPORT_TYPE_INPUT, buf, 8) == 8 && !memcmp(buf, &KB_A[1], 8));
    td_usb_status(&us);
    assert(us.keyboard_leds == 0x01 && td_usb_hid_leds() == 0x01);
    tud_mount_cb();
    assert(td_usb_hid_leds() == 0);
    /* SET_IDLE callback: rate > 0 resends last keyboard report after rate * 4 ms while open, silent when closed. */
    assert(hid_drain() == 2);
    hid_logged = 0;
    clock_us = 1000000;  /* 1000 ms */
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK);
    assert(hid_drain() == 1 && hid_got(0, KB_A, 9));
    assert(tud_hid_set_idle_cb(0, 5U));  /* 20 ms */
    clock_us = 1019000;  /* 1019 ms: not due yet */
    td_usb_hid_poll();
    assert(hid_logged == 1);
    clock_us = 1020000;  /* 1020 ms: due -> resends KB_A */
    assert(hid_drain() == 1 && hid_got(1, KB_A, 9));
    td_usb_hid_stop(TD_HID_STOP_COMMAND);
    assert(hid_drain() == 2);
    unsigned closed_logged = hid_logged;
    clock_us = 2000000;  /* closed: no idle resends */
    td_usb_hid_poll();
    assert(hid_logged == closed_logged);
    tud_mount_cb();
    assert(s_gate.idle_rate == 0U);
    td_usb_hid_stop(TD_HID_STOP_FINISHED);
    puts("PASS HID GET/SET_REPORT and SET_IDLE through TinyUSB's callbacks: last sent state, ID 0 only in boot, LEDs, idle rate");
}
static void test_hid_receiver(void)
{
    fixture();
    s_button_installed = false;
    assert(td_usb_hid_install_button() == ESP_OK);
    td_usb_hid_status_t st;
    /* Open RECEIVER: exclusive against PHONE and USB; keyboard + mouse sent in report protocol. */
    assert(td_usb_hid_open(TD_HID_SRC_RECEIVER) == ESP_OK && td_usb_hid_is_open());
    assert(td_usb_hid_open(TD_HID_SRC_PHONE) == ESP_ERR_INVALID_STATE);
    assert(td_usb_hid_open(TD_HID_SRC_USB) == ESP_ERR_INVALID_STATE);
    td_usb_hid_status(&st);
    assert(st.open && st.source == TD_HID_SRC_RECEIVER);
    assert(td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK && td_usb_hid_submit(MS_MOVE, sizeof(MS_MOVE)) == ESP_OK);
    assert(hid_drain() == 2 && hid_got(0, KB_A, 9) && hid_got(1, MS_MOVE, 5));
    /* Boot protocol: keyboard goes 8 bytes without ID; mouse is withheld and counted. */
    hid_protocol = HID_PROTOCOL_BOOT;
    tud_hid_set_protocol_cb(0, HID_PROTOCOL_BOOT);
    unsigned at = hid_logged;
    assert(td_usb_hid_submit(MS_MOVE, sizeof(MS_MOVE)) == ESP_OK && td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK);
    assert(hid_drain() == 1 && hid_got(at, &KB_A[1], 8));
    td_usb_hid_status(&st);
    assert(st.held == 1);
    hid_protocol = HID_PROTOCOL_REPORT;
    tud_hid_set_protocol_cb(0, HID_PROTOCOL_REPORT);
    /* CDC drop and session advance do NOT stop RECEIVER. */
    tud_cdc_line_state_cb(0, true, false);
    hid_cdc_step();
    tud_cdc_line_state_cb(0, false, false);
    hid_cdc_step();
    s_cdc_session++;
    hid_cdc_step();
    assert(td_usb_hid_is_open());
    /* LEDs via SET_REPORT tracked by td_usb_hid_leds() and zeroed on mount, which also stops RECEIVER. */
    uint8_t leds = 0x07;
    tud_hid_set_report_cb(0, 1, HID_REPORT_TYPE_OUTPUT, &leds, 1);
    assert(td_usb_hid_leds() == 0x07);
    at = hid_logged;
    assert(td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK);
    tud_mount_cb();
    td_usb_hid_status(&st);
    assert(!st.open && st.last_stop == TD_HID_STOP_USB && td_usb_hid_leds() == 0);
    assert(hid_drain() == 2 && releases_at(at));
    /* Umount stops RECEIVER and queues releases. */
    at = hid_logged;
    assert(td_usb_hid_open(TD_HID_SRC_RECEIVER) == ESP_OK && td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK);
    tud_umount_cb();
    td_usb_hid_status(&st);
    assert(!st.open && st.last_stop == TD_HID_STOP_USB && hid_drain() == 2 && releases_at(at));
    /* BOOT button ISR stops RECEIVER, queues releases, and consumes the press. */
    at = hid_logged;
    assert(td_usb_hid_open(TD_HID_SRC_RECEIVER) == ESP_OK && td_usb_hid_submit(KB_A, sizeof(KB_A)) == ESP_OK);
    edge(1000, true);
    edge(1100, false);
    td_usb_hid_status(&st);
    assert(!st.open && st.last_stop == TD_HID_STOP_BUTTON && td_usb_hid_press_consumed());
    assert(hid_drain() == 2 && releases_at(at));
    /* hid stop (TD_HID_STOP_COMMAND) stops RECEIVER and queues releases. */
    at = hid_logged;
    assert(td_usb_hid_open(TD_HID_SRC_RECEIVER) == ESP_OK && td_usb_hid_submit(MS_MOVE, sizeof(MS_MOVE)) == ESP_OK);
    td_usb_hid_stop(TD_HID_STOP_COMMAND);
    td_usb_hid_status(&st);
    assert(!st.open && st.last_stop == TD_HID_STOP_COMMAND && hid_drain() == 2 && releases_at(at));
    puts("PASS HID receiver: open, exclusive, report/boot mouse held, CDC drop ignored, mount/umount/button/stop close "
         "with releases, td_usb_hid_leds() tracks LEDs and zeroes on mount");
}
/* The tools disk without an answer disk: a read-only flash image td_usb presents right after LUN 0 and any staged
 * LUN at every attach, and no longer after td_usb_set_tools(NULL) once the next attach comes. Served inline, never
 * owned, never written. (With the answer disk, see test_answer_layout.) */
static void attach_with(const td_usb_media_t *lun0, const td_usb_media_t *lun1)
{
    host_eject(0);
    for (unsigned i = 1; i < TD_USB_LUN_COUNT; i++) { if (s_lun[i].active) { host_eject(i); } }
    accepted_detach();
    assert(td_usb_stage(0, lun0) == ESP_OK);
    if (lun1) { assert(td_usb_stage(1, lun1) == ESP_OK); }
    assert(td_usb_attach() == ESP_OK);
    media_transitions();
    connect();
}
static void test_tools(void)
{
    static uint8_t flash[64 * 512];
    for (size_t i = 0; i < sizeof(flash); i++) { flash[i] = (uint8_t)(i * 3 + 1); }
    td_usb_media_t t = {.flash = flash, .block_count = 64, .block_size = 512};
    strcpy(t.id, "tools");
    td_usb_media_t bad = t;
    bad.writable = true;
    assert(td_usb_set_tools(&bad) == ESP_ERR_INVALID_ARG);
    bad = t; bad.flash = NULL; bad.ram = flash;
    assert(td_usb_set_tools(&bad) == ESP_ERR_INVALID_ARG);

    fixture();
    assert(td_usb_set_tools(&t) == ESP_OK);
    assert(!s_lun[1].active);  /* nothing changes on a live link */
    td_usb_media_t b = builtin_media();
    attach_with(&b, NULL);
    assert(s_lun[1].active && s_lun[1].flash == flash && s_status.lun_count == 2 && s_status.lun[1].tools);
    assert(!strcmp(s_status.lun[1].id, "tools"));
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_GET_MAX_LUN, 0, TD_USB_IF_MSC, 1, true);
    assert(control_len == 1 && control_reply[0] == 1);
    result_t r = bot(1, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && !memcmp(&data[16], "T-Dongle tools  ", 16));
    assert(ready(1));
    unsigned frees = production_frees;
    r = bot(1, CDB(0x28, 0, 0, 0, 0, 2, 0, 0, 3, 0), 3 * 512, true, data);
    assert(r.status == 0 && r.got == 1536 && !memcmp(data, &flash[1024], 1536) && !notifies);
    r = bot(1, CDB(0x2A, 0, 0, 0, 0, 0, 0, 0, 1, 0), 512, false, data);
    assert(r.status == 1);
    sense_is(1, 0x07, 0x27);  /* write protected */
    assert(flash[0] == 1);

    /* A LUN staged after LUN 0 takes LUN 1; the tools disk follows it on LUN 2, and the layout stays contiguous. */
    td_usb_media_t other = stream_media("other.img", 128, false, false);
    attach_with(&b, &other);
    assert(s_lun[1].active && !s_lun[1].flash && s_lun[1].stream && !s_status.lun[1].tools);
    assert(s_lun[2].active && s_lun[2].flash == flash && s_status.lun[2].tools && s_status.lun_count == 3);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_GET_MAX_LUN, 0, TD_USB_IF_MSC, 1, true);
    assert(control_reply[0] == 2);
    attach_with(&b, NULL);
    assert(s_lun[1].active && s_lun[1].flash == flash && !s_lun[2].active);
    assert(production_frees == frees);  /* the flash image is never freed */

    /* Hidden: gone from the next attach on. */
    assert(td_usb_set_tools(NULL) == ESP_OK);
    assert(s_lun[1].active);
    attach_with(&b, NULL);
    assert(!s_lun[1].active && s_status.lun_count == 1);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_GET_MAX_LUN, 0, TD_USB_IF_MSC, 1, true);
    assert(control_len == 1 && control_reply[0] == 0);
    puts("PASS tools disk: flash LUN 1 at every attach, read-only, LUN 2 behind a staged LUN 1, hidden from the next attach");
}

/* The answer disk: served by the worker, right after LUN 0 and any staged LUN, and the tools disk after it, moving
 * down into its place when it goes. Each eject is awaited before the next, and the computer holds the layout until
 * every LUN it sees is ejected. */
static void test_answer_layout(void)
{
    static uint8_t flash[64 * 512];
    for (size_t i = 0; i < sizeof(flash); i++) { flash[i] = (uint8_t)(i * 5 + 2); }
    td_usb_media_t t = {.flash = flash, .block_count = 64, .block_size = 512};
    strcpy(t.id, "tools");
    td_usb_media_t ans = {.answer = true, .block_count = 96, .block_size = 512};
    strcpy(ans.id, "answers");
    td_usb_media_t bad = ans;
    bad.writable = true;
    assert(td_usb_set_answer(&bad) == ESP_ERR_INVALID_ARG);
    bad = ans; bad.stream = true;
    assert(td_usb_set_answer(&bad) == ESP_ERR_INVALID_ARG);
    bad = ans; bad.ram = flash;
    assert(td_usb_set_answer(&bad) == ESP_ERR_INVALID_ARG);
    bad = ans; bad.answer = false; bad.flash = flash;  /* a tools image is not an answer disk, nor the reverse */
    assert(td_usb_set_answer(&bad) == ESP_ERR_INVALID_ARG && td_usb_set_tools(&ans) == ESP_ERR_INVALID_ARG);

    /* Answers shown and tools shown: LUN 0, then the answer disk, then the tools disk. */
    fixture();
    assert(td_usb_set_tools(&t) == ESP_OK && td_usb_set_answer(&ans) == ESP_OK);
    td_usb_media_t b = builtin_media();
    attach_with(&b, NULL);
    assert(s_lun[1].active && s_lun[1].answer && !s_lun[1].stream && !s_lun[1].flash && s_lun[2].flash == flash);
    assert(s_status.lun_count == 3 && s_status.lun[1].answer && !strcmp(s_status.lun[1].id, "answers"));
    assert(s_status.lun[2].tools && !s_status.lun[2].answer);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_GET_MAX_LUN, 0, TD_USB_IF_MSC, 1, true);
    assert(control_reply[0] == 2);
    td_usb_set_io_task(&worker_marker);
    result_t r = bot(1, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && !memcmp(&data[16], "T-Dongle answers", 16));
    assert(ready(1));
    unsigned notified = notifies;
    r = bot(1, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 2, 0), 1024, true, data);  /* blocks 0 and 1 from the worker */
    assert(r.status == 0 && r.got == 1024 && notifies == notified + 1);
    for (uint32_t k = 0; k < 1024; k++) { assert(data[k] == (uint8_t)(0x80 + 1 * 0x10 + (k & 0x0F))); }
    r = bot(1, CDB(0x2A, 0, 0, 0, 0, 0, 0, 0, 1, 0), 512, false, data);
    assert(r.status == 1);  /* read-only */
    sense_is(1, 0x07, 0x27);
    r = bot(2, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && !memcmp(&data[16], "T-Dongle tools  ", 16));
    notified = notifies;
    r = bot(2, CDB(0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0), 512, true, data);  /* inline from flash, not the worker */
    assert(r.status == 0 && !memcmp(data, &flash[512], 512) && notifies == notified);
    /* The computer ejects the answer disk and the tools disk stays held: the layout is not released until both are. */
    host_eject(0);
    host_eject(1);
    assert(!s_status.ejected && s_status.lun[2].ejected == false);
    host_eject(2);
    assert(s_status.ejected);

    /* Tools hidden: the answer disk keeps its LUN right after LUN 0, nothing after it. */
    assert(td_usb_set_tools(NULL) == ESP_OK);
    attach_with(&b, NULL);
    assert(!s_lun[2].active && s_lun[1].answer && s_status.lun_count == 2 && s_status.lun[1].answer);
    control(TUSB_REQ_TYPE_CLASS, TUSB_REQ_RCPT_INTERFACE, MSC_REQ_GET_MAX_LUN, 0, TD_USB_IF_MSC, 1, true);
    assert(control_reply[0] == 1);
    r = bot(1, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && !memcmp(&data[16], "T-Dongle answers", 16));
    r = bot(1, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0), 512, true, data);
    assert(r.status == 0 && data[0] == (uint8_t)(0x80 + 1 * 0x10));

    /* Tools shown again, with a staged LUN taking the place right after LUN 0: the answers follow it, and the tools
     * disk finds no LUN left, so it is not presented at all rather than presented after a gap. */
    assert(td_usb_set_tools(&t) == ESP_OK);
    td_usb_media_t other = stream_media("other.img", 128, false, false);
    attach_with(&b, &other);
    assert(s_lun[1].stream && s_lun[2].answer && s_status.lun_count == 3);
    assert(!s_status.lun[1].tools && !s_status.lun[2].tools && s_status.lun[2].answer);

    /* Answers removed: the tools disk moves down into their place at the next attach, no gap. */
    assert(td_usb_set_answer(NULL) == ESP_OK);
    attach_with(&b, NULL);
    assert(s_lun[1].flash == flash && !s_lun[1].answer && !s_lun[2].active && s_status.lun_count == 2);
    assert(s_status.lun[1].tools);
    puts("PASS answer disk: worker-served, right after LUN 0 with the tools disk after it, which moves down when it "
         "goes; no gap, held as a layout");
}

/* Reader mode: the whole TF card as LUN 0 of a USB card reader. */
static td_usb_media_t reader_media(uint32_t sectors, bool writable)
{
    td_usb_media_t m = {.stream = true, .reader = true, .writable = writable, .block_count = sectors,
                        .block_size = 512};
    strcpy(m.id, "tfcard");
    return m;
}
static void sense3(uint8_t lun, uint8_t key, uint8_t asc, uint8_t ascq)
{
    result_t r = bot(lun, CDB(0x03, 0, 0, 0, 18, 0), 18, true, data);
    if (r.status != 0 || data[2] != key || data[12] != asc || data[13] != ascq) {
        fprintf(stderr, "LUN %u sense %02x/%02x/%02x (status %u), want %02x/%02x/%02x\n", lun, data[2], data[12],
                data[13], r.status, key, asc, ascq);
        assert(0);
    }
}
/* One READ the test serves itself (an LBA beyond the simulated card): the request as the worker gets it. */
static td_usb_io_t held_read(const uint8_t *cdb, uint8_t cblen, uint32_t len)
{
    worker_hold = true;
    send_cbw(950, 0, cdb, cblen, len, true);
    assert(worker_step() && held_valid);
    worker_hold = false;
    held_valid = false;
    return held;
}
static void test_reader(void)
{
    /* The shape: a stream disk of 512-byte sectors, read-write or read-only, and nothing else. */
    static uint8_t ram[512 * 128], flash[512 * 64];
    td_usb_media_t rw = reader_media(1000, true), ro = reader_media(1000, false);
    assert(td_usb_media_valid(&rw) && td_usb_media_valid(&ro));
    td_usb_media_t big = reader_media(UINT32_MAX, true);
    assert(td_usb_media_valid(&big));
    fixture(); host_eject(0); accepted_detach();
    td_usb_media_t bad = rw; bad.block_count = 0; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);  /* a refused map */
    bad = rw; bad.stream = false; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = rw; bad.block_size = 2048; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = rw; bad.cdrom = true; bad.block_size = 2048; bad.writable = false;
    rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = rw; bad.ram = ram; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = rw; bad.answer = true; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = rw; bad.flash = flash; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    bad = rw; bad.builtin = true; rejected_stage(0, &bad, ESP_ERR_INVALID_ARG);
    assert(td_usb_set_answer(&rw) == ESP_ERR_INVALID_ARG && td_usb_set_tools(&rw) == ESP_ERR_INVALID_ARG);
    assert(td_usb_tray(TD_TRAY_PUT, &rw) == ESP_ERR_INVALID_ARG);  /* no disc */

    /* Read-write: presented as a USB card reader's removable disk, its status flagged `reader`. */
    present(&rw, NULL);
    td_usb_set_io_task(&worker_marker);
    for (size_t i = 0; i < sizeof(card); i++) { card[i] = (uint8_t)(i * 7U + i / 512U); }
    assert(s_lun[0].reader && s_status.lun[0].reader && s_status.lun[0].stream && s_status.lun[0].writable &&
           !s_status.lun[0].cdrom && !s_status.lun[0].tools && !s_status.lun[0].answer);
    assert(s_status.lun[0].block_count == 1000 && s_status.lun[0].block_size == 512 && s_status.lun_count == 1 &&
           !strcmp(s_status.lun[0].id, "tfcard") && !strcmp(s_status.profile_id, "tfcard"));
    result_t r = bot(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && r.got == 36 && data[0] == 0x00 && data[1] == 0x80 && !memcmp(&data[8], "TDLOCAL ", 8) &&
           !memcmp(&data[16], "TF card reader  ", 16));
    assert(ready(0));
    r = bot(0, CDB(0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0), 8, true, data);
    assert(r.status == 0 && data[0] == 0 && data[1] == 0 && data[2] == 0x03 && data[3] == 0xE7 && data[6] == 2);
    r = bot(0, CDB(0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0, 0), 32, true, data);
    assert(r.status == 0 && r.got == 32 && data[6] == 0x03 && data[7] == 0xE7 && data[10] == 2 && !(data[14] & 0x80));
    /* MODE SENSE (6), all pages: WP 0; the caching page (after the header, block descriptor, page 01h) WCE 0. */
    r = bot(0, CDB(0x1A, 0, 0x3F, 0, 255, 0), 255, true, data);
    assert(r.status == 0 && r.got == 44 && data[2] == 0x00 && data[24] == 0x08 && !(data[26] & 0x04));

    /* A WRITE goes to the Core-1 worker exactly as for a writable card image: source CARD, LUN 0, the host's bytes
     * already in the worker's buffer. */
    for (size_t i = 0; i < 512; i++) { data[i] = (uint8_t)(0xC0 ^ i); }
    unsigned notified = notifies;
    uint32_t writes = s_status.msc_writes;
    worker_hold = true;
    send_cbw(940, 0, (const uint8_t[]){0x2A, 0, 0, 0, 0, 5, 0, 0, 1, 0}, 10, 512, false);
    assert(ep.out_q && ep.out_len >= 512);
    memcpy(ep.out_buf, data, 512);
    ep.out_q = false;
    drv->xfer_cb(0, EP_OUT, XFER_RESULT_SUCCESS, 512);
    assert(worker_step() && held_valid && notifies == notified + 1);
    assert(held.write && held.source == TD_USB_SOURCE_CARD && held.lun == 0 && held.plan.lba == 5 &&
           held.plan.unit == 512 && held.offset == 0 && held.len == 512 && !memcmp(held.buf, data, 512));
    worker_hold = false;
    worker_finish(&held);
    held_valid = false;
    run_deferred();
    assert(ep.in_q && ep.in_len == 13 && ep.in_buf[12] == 0 && le32(&ep.in_buf[8]) == 0);
    ep.in_q = false;
    drv->xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, 13);
    assert(!memcmp(&card[5 * 512], data, 512) && s_status.msc_writes == writes + 1);
    /* WRITE (16) of the last sector, WRITE (10) across a chunk boundary, then read back through the worker. */
    for (size_t i = 0; i < 9 * 512; i++) { data[i] = (uint8_t)(0x21 + i * 5U); }
    r = bot(0, CDB(0x8A, 0, 0, 0, 0, 0, 0, 0, 0x03, 0xE7, 0, 0, 0, 1, 0, 0), 512, false, data);
    assert(r.status == 0 && r.residue == 0 && !memcmp(&card[999 * 512], data, 512));
    r = bot(0, CDB(0x2A, 0, 0, 0, 0x01, 0x00, 0, 0, 9, 0), 9 * 512, false, data);
    assert(r.status == 0 && !memcmp(&card[256 * 512], data, 9 * 512) && s_status.msc_writes == writes + 1 + 1 + 2);
    static uint8_t back[9 * 512];
    memcpy(back, data, sizeof(back));
    r = bot(0, CDB(0x28, 0, 0, 0, 0x01, 0x00, 0, 0, 9, 0), 9 * 512, true, data);
    assert(r.status == 0 && r.got == 9 * 512 && !memcmp(data, back, sizeof(back)));
    r = bot(0, CDB(0x8A, 0, 0, 0, 0, 0, 0, 0, 0x03, 0xE8, 0, 0, 0, 1, 0, 0), 512, false, data);  /* past the end */
    assert(r.status == 1);
    sense3(0, 0x05, 0x21, 0x00);
    assert(s_status.msc_rejected_writes == 0);
    /* SYNCHRONIZE CACHE (10) and (16): GOOD, nothing is cached. FORMAT UNIT and UNMAP: invalid operation code. */
    assert(bot(0, CDB(0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0), 0, true, data).status == 0);
    assert(bot(0, CDB(0x91, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0), 0, true, data).status == 0);
    assert(bot(0, CDB(0x04, 0, 0, 0, 0, 0), 0, true, data).status == 1);
    sense3(0, 0x05, 0x20, 0x00);
    memset(data, 0, 24);
    r = bot(0, CDB(0x42, 0, 0, 0, 0, 0, 0, 0, 24, 0), 24, false, data);  /* a parameter list announced: refused */
    assert(r.status == 1 && r.residue == 24);
    sense3(0, 0x05, 0x20, 0x00);
    assert(td_usb_tray(TD_TRAY_OPEN, NULL) == ESP_ERR_NOT_SUPPORTED);  /* a card reader has no tray */

    /* The computer locks the medium while it is mounted: its eject is refused and it still holds the disk. */
    assert(bot(0, CDB(0x1E, 0, 0, 0, 1, 0), 0, true, data).status == 0 && s_status.lun[0].locked);
    assert(bot(0, CDB(0x1B, 0, 0, 0, 0x02, 0), 0, true, data).status == 1);
    sense3(0, 0x05, 0x53, 0x02);
    assert(!s_status.lun[0].ejected && !s_status.ejected);
    rejected_detach();
    /* Linux's eject: ALLOW, START STOP UNIT Start 1, then LoEj 1 Start 0. The worker sees lun[0].reader && ejected;
     * the slot is empty for every medium command and nothing reaches the worker. */
    assert(bot(0, CDB(0x1E, 0, 0, 0, 0, 0), 0, true, data).status == 0 && !s_status.lun[0].locked);
    assert(bot(0, CDB(0x1B, 0, 0, 0, 0x01, 0), 0, true, data).status == 0 && !s_status.lun[0].ejected);
    assert(bot(0, CDB(0x1B, 0, 0, 0, 0x02, 0), 0, true, data).status == 0);
    assert(s_status.lun[0].reader && s_status.lun[0].ejected && s_status.ejected && !s_status.media_present);
    notified = notifies;
    assert(bot(0, CDB(0x00, 0, 0, 0, 0, 0), 0, true, data).status == 1);
    sense3(0, 0x02, 0x3A, 0x00);
    assert(bot(0, CDB(0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0), 512, true, data).status == 1);
    sense3(0, 0x02, 0x3A, 0x00);
    assert(bot(0, CDB(0x2A, 0, 0, 0, 0, 0, 0, 0, 1, 0), 512, false, data).status == 1);
    sense3(0, 0x02, 0x3A, 0x00);
    assert(notifies == notified && s_status.msc_rejected_writes == 0);
    /* Loaded again before the worker acted (LoEj 1 Start 1): held again, medium changed once, then ready. */
    assert(bot(0, CDB(0x1B, 0, 0, 0, 0x03, 0), 0, true, data).status == 0);
    assert(!s_status.lun[0].ejected && !s_status.ejected);
    assert(bot(0, CDB(0x00, 0, 0, 0, 0, 0), 0, true, data).status == 1);
    sense3(0, 0x06, 0x28, 0x00);
    assert(ready(0));
    rejected_detach();
    /* macOS's eject: PREVENT ALLOW (Prevent 0), then LoEj 1 Start 0. Then the switch away is allowed. */
    assert(bot(0, CDB(0x1E, 0, 0, 0, 0, 0), 0, true, data).status == 0);
    host_eject(0);
    assert(s_status.lun[0].ejected && s_status.ejected);
    accepted_detach();

    /* Read-only (staged with writable false): WP set, every WRITE refused with DATA PROTECT before the worker. */
    present(&ro, NULL);
    td_usb_set_io_task(&worker_marker);
    assert(s_status.lun[0].reader && !s_status.lun[0].writable);
    r = bot(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && data[1] == 0x80 && !memcmp(&data[16], "TF card reader  ", 16));
    r = bot(0, CDB(0x1A, 0, 0x3F, 0, 255, 0), 255, true, data);
    assert(r.status == 0 && data[2] == 0x80);
    r = bot(0, CDB(0x5A, 0, 0x3F, 0, 0, 0, 0, 0, 255, 0), 255, true, data);
    assert(r.status == 0 && data[3] == 0x80);
    notified = notifies;
    memset(data, 0x77, 512);
    r = bot(0, CDB(0x2A, 0, 0, 0, 0, 7, 0, 0, 1, 0), 512, false, data);
    assert(r.status == 1 && s_status.msc_rejected_writes == 1);
    sense3(0, 0x07, 0x27, 0x00);
    r = bot(0, CDB(0x8A, 0, 0, 0, 0, 0, 0, 0, 0, 7, 0, 0, 0, 1, 0, 0), 512, false, data);
    assert(r.status == 1 && s_status.msc_rejected_writes == 2 && notifies == notified && card[7 * 512] != 0x77);
    sense3(0, 0x07, 0x27, 0x00);
    r = bot(0, CDB(0x28, 0, 0, 0, 0, 7, 0, 0, 1, 0), 512, true, data);
    assert(r.status == 0 && notifies == notified + 1 && !memcmp(data, &card[7 * 512], 512));
    assert(bot(0, CDB(0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0), 0, true, data).status == 0);
    host_eject(0);
    assert(s_status.lun[0].ejected && s_status.ejected);

    /* A card-sized LUN: the largest a map holds (UINT32_MAX sectors). READ CAPACITY (10) is exact (last LBA
     * FFFFFFFEh), (16) the same in 64 bits; a READ (16) of the last sector reaches the worker with that LBA; an LBA
     * past 32 bits is out of range. The status size saturates. */
    present(&big, NULL);
    td_usb_set_io_task(&worker_marker);
    assert(s_status.lun[0].block_count == UINT32_MAX && s_status.profile_size == 0xFFFFFFFFU);
    r = bot(0, CDB(0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0), 8, true, data);
    assert(r.status == 0 && data[0] == 0xFF && data[1] == 0xFF && data[2] == 0xFF && data[3] == 0xFE && data[6] == 2);
    r = bot(0, CDB(0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0, 0), 32, true, data);
    assert(r.status == 0 && !data[0] && !data[1] && !data[2] && !data[3] && data[4] == 0xFF && data[5] == 0xFF &&
           data[6] == 0xFF && data[7] == 0xFE && data[10] == 2);
    r = bot(0, CDB(0x23, 0, 0, 0, 0, 0, 0, 0, 12, 0), 12, true, data);
    assert(r.status == 0 && data[4] == 0xFF && data[7] == 0xFF && data[8] == 0x02);
    td_usb_io_t far = held_read((const uint8_t[]){0x88, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFE, 0, 0, 0, 1, 0, 0}, 16,
                                512);
    assert(!far.write && far.source == TD_USB_SOURCE_CARD && far.plan.lba == 0xFFFFFFFEU && far.len == 512);
    memset(far.buf, 0x5C, far.len);
    td_usb_io_done(&far, true);
    run_deferred();
    assert(ep.in_q && ep.in_len == 512 && ep.in_buf[0] == 0x5C && ep.in_buf[511] == 0x5C);
    ep.in_q = false;
    drv->xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, 512);
    assert(ep.in_q && ep.in_len == 13 && ep.in_buf[12] == 0);
    ep.in_q = false;
    drv->xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, 13);
    r = bot(0, CDB(0x88, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0), 512, true, data);
    assert(r.status == 1);
    sense3(0, 0x05, 0x21, 0x00);

    /* With the tools disk on (td_usb places it after LUN 0 at every attach): the switch away waits for both ejects. */
    td_usb_media_t t = {.flash = flash, .block_count = 64, .block_size = 512};
    strcpy(t.id, "tools");
    assert(td_usb_set_tools(&t) == ESP_OK);
    attach_with(&rw, NULL);
    assert(s_status.lun_count == 2 && s_status.lun[0].reader && s_status.lun[1].tools && !s_status.lun[1].reader);
    host_eject(0);
    assert(s_status.lun[0].ejected && !s_status.ejected);
    rejected_detach();
    host_eject(1);
    assert(s_status.ejected);
    assert(td_usb_set_tools(NULL) == ESP_OK);
    /* Back to an image: not a reader. */
    td_usb_media_t img = stream_media("boot.img", 1000, false, true);
    attach_with(&img, NULL);
    assert(!s_lun[0].reader && !s_status.lun[0].reader && s_status.lun[0].stream);
    r = bot(0, CDB(0x12, 0, 0, 0, 36, 0), 36, true, data);
    assert(r.status == 0 && !memcmp(&data[16], "Card image disk ", 16));
    puts("PASS td_usb reader: shape checks, INQUIRY TF card reader RMB 1, status reader, capacity, WCE 0, WRITE handed "
         "to the worker as a card image's (source CARD), last-sector WRITE (16), SYNCHRONIZE CACHE, FORMAT UNIT/UNMAP "
         "05/20/00, locked eject 05/53/02, Linux and macOS eject 02/3A/00, reload 06/28/00, read-only WP and "
         "07/27/00, UINT32_MAX sectors, tools disk held as a layout");
}

int main(void)
{
    test_builtin_and_eject(); test_detach_gate(); test_stage_attach(); test_stream_disk(); test_optical_dual();
    test_tray();
    test_medium_change();
    test_tools();
    test_answer_layout();
    test_reader();
    test_sessions(true); test_sessions(false);
    test_hid_send(); test_hid_stops(); test_hid_button(); test_hid_control(); test_hid_receiver();
    fixture();
    vQueueDelete(s_commands); vQueueDelete(s_replies);
    s_commands = s_replies = NULL;
    puts("All USB host tests passed (real td_usb.c + td_usb_hid.c + td_bot + td_scsi + td_usb_guard.c; no task/hardware)");
    return 0;
}
