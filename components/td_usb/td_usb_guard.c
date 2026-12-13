#include "td_usb_guard.h"
#include <string.h>

/* The stop runs in the GPIO0 interrupt too, which may run while the flash cache is off (td_usb_hid.c installs it with
 * ESP_INTR_FLAG_IRAM): it and what it calls are in IRAM in the firmware. memset is in ROM. The host build has no
 * IRAM. */
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define GATE_IRAM IRAM_ATTR
#define GATE_DRAM DRAM_ATTR
#else
#define GATE_IRAM
#define GATE_DRAM
#endif

/* The reports of td_hid_report_descriptor(), one row per collection, in the order a stop releases them. id: the
 * report ID. len: input report bytes in report protocol (ID first). boot: input bytes in boot protocol (the payload
 * without the ID), 0 when the report has no boot form: boot protocol knows only a keyboard or a mouse on an interface
 * of its own (HID 1.11 appendix B), and this interface declares the keyboard protocol. A host using boot protocol
 * names the report with a boot form ID 0 (no report IDs in boot protocol). held: payload bytes that are state, which
 * GET_REPORT repeats; the rest are relative axes, which a repeated report must not move again (read as 0). output:
 * output report payload bytes (the keyboard's LEDs), 0 when there is none. In DRAM: the stop reads it in the ISR. */
typedef struct {
    uint8_t id, len, boot, held, output;
} kind_t;
static GATE_DRAM const kind_t s_kinds[TD_USB_HID_KINDS] = {
    {TD_HID_ID_KEYBOARD, TD_HID_KEYBOARD_LEN, TD_HID_BOOT_KEYBOARD_LEN, TD_HID_BOOT_KEYBOARD_LEN, 1},
    {TD_HID_ID_MOUSE, TD_HID_MOUSE_LEN, 0, 1, 0},  /* buttons; then dx, dy, wheel */
};
_Static_assert(TD_HID_KEYBOARD_LEN <= TD_HID_REPORT_MAX && TD_HID_MOUSE_LEN <= TD_HID_REPORT_MAX, "slot size");
_Static_assert(TD_USB_HID_QUEUE_MAX >= TD_USB_HID_KINDS && TD_USB_HID_RING < 256, "a stop queues every release");

/* What each stop does with the queue. A finished activation submitted everything while the gate was open, so the host
 * still gets it, then the releases. Every other reason ends the output now: what is queued is dropped. In DRAM: the
 * stop reads it in the ISR. */
static GATE_DRAM const bool s_stop_keeps[TD_HID_STOP_FAULT + 1] = {
    [TD_HID_STOP_FINISHED] = true,
};

static td_usb_hid_slot_t *slot_at(td_usb_hid_gate_t *g, unsigned i)  /* the i-th queued report, from the head */
{
    unsigned at = g->head + i;
    return &g->slot[at >= TD_USB_HID_RING ? at - TD_USB_HID_RING : at];
}
static int kind_of(const uint8_t *report, size_t len)
{
    for (unsigned k = 0; k < TD_USB_HID_KINDS; k++) {
        if (report[0] == s_kinds[k].id) { return len == s_kinds[k].len ? (int)k : -1; }
    }
    return -1;
}
static bool payload_zero(const uint8_t *report, size_t len)
{
    uint8_t any = 0;
    for (size_t i = 1; i < len; i++) { any |= report[i]; }
    return any == 0;
}
static void push(td_usb_hid_gate_t *g, const uint8_t *report, size_t len)
{
    td_usb_hid_slot_t *s = slot_at(g, g->count);
    memcpy(s->bytes, report, len);
    s->len = (uint8_t)len;
    g->count++;
}
static void pop(td_usb_hid_gate_t *g)
{
    g->head = (uint8_t)(g->head + 1U == TD_USB_HID_RING ? 0 : g->head + 1U);
    g->count--;
}

void td_usb_hid_gate_init(td_usb_hid_gate_t *g)
{
    memset(g, 0, sizeof(*g));
}
esp_err_t td_usb_hid_gate_open(td_usb_hid_gate_t *g, td_hid_source_t source)
{
    if (source != TD_HID_SRC_PHONE && source != TD_HID_SRC_USB && source != TD_HID_SRC_RECEIVER) {
        return ESP_ERR_INVALID_ARG;
    }
    if (g->open) { return ESP_ERR_INVALID_STATE; }  /* one activation at a time */
    g->open = true;
    g->source = source;
    g->session = source == TD_HID_SRC_USB ? g->cdc_session : 0;
    return ESP_OK;
}
/* The helpers above are inlined into this one (static, small); it stays in IRAM with them. */
GATE_IRAM void td_usb_hid_gate_stop(td_usb_hid_gate_t *g, td_hid_stop_t why)
{
    bool keep = (unsigned)why < sizeof(s_stop_keeps) && s_stop_keeps[why];
    if (g->open) { g->last_stop = why; }
    g->open = false;
    g->source = TD_HID_SRC_NONE;
    g->session = 0;
    if (!keep) {
        for (unsigned i = 0; i < g->count; i++) {
            const td_usb_hid_slot_t *s = slot_at(g, i);
            uint8_t any = 0;
            for (unsigned b = 1; b < s->len; b++) { any |= s->bytes[b]; }
            g->dropped += any != 0;
        }
        g->head = g->count = 0;
        g->taken = false;
        g->taken_idle = false;
        g->flushes++;
    } else if (g->count > TD_USB_HID_QUEUE_MAX) {
        return;  /* it already ends with a stop's releases, and nothing came after them */
    }
    for (unsigned k = 0; k < TD_USB_HID_KINDS; k++) {  /* every report released, in table order */
        td_usb_hid_slot_t *s = slot_at(g, g->count++);
        memset(s->bytes, 0, sizeof(s->bytes));
        s->bytes[0] = s_kinds[k].id;
        s->len = s_kinds[k].len;
    }
}
void td_usb_hid_gate_mount(td_usb_hid_gate_t *g)
{
    td_usb_hid_gate_stop(g, TD_HID_STOP_USB);
    g->boot = false;
    g->idle_rate = 0;
    g->last_kbd_sent_ms = 0;
    memset(g->last, 0, sizeof(g->last));
    g->leds = 0;
}
bool td_usb_hid_gate_cdc(td_usb_hid_gate_t *g, uint32_t session, bool connected)
{
    g->cdc_session = session;
    if (!g->open || g->source != TD_HID_SRC_USB || (connected && session == g->session)) { return false; }
    td_usb_hid_gate_stop(g, TD_HID_STOP_USB);
    return true;
}
esp_err_t td_usb_hid_gate_submit(td_usb_hid_gate_t *g, const uint8_t *report, size_t len)
{
    if (!report || !len || kind_of(report, len) < 0) { return ESP_ERR_NOT_SUPPORTED; }
    if (!g->open && !payload_zero(report, len)) {
        g->refused++;
        return ESP_ERR_INVALID_STATE;
    }
    if (g->count >= TD_USB_HID_QUEUE_MAX) {  /* the ring's last slots are for a stop's releases */
        g->refused++;
        return ESP_ERR_TIMEOUT;  /* the caller keeps it */
    }
    push(g, report, len);
    return ESP_OK;
}
size_t td_usb_hid_gate_take(td_usb_hid_gate_t *g, bool boot, uint8_t out[TD_HID_REPORT_MAX])
{
    g->boot = boot;
    while (g->count) {
        const td_usb_hid_slot_t *s = &g->slot[g->head];
        int k = kind_of(s->bytes, s->len);  /* every queued report passed submit or is a release */
        size_t n = boot ? s_kinds[k].boot : s->len;
        if (!n) {
            g->held += !payload_zero(s->bytes, s->len);
            pop(g);
            continue;
        }
        memcpy(out, boot ? &s->bytes[1] : s->bytes, n);
        g->taken = true;
        g->taken_idle = false;
        g->taken_kbd = k == 0;
        g->taken_at = g->flushes;
        g->taken_nonzero = !payload_zero(s->bytes, s->len);
        return n;
    }
    return 0;
}
void td_usb_hid_gate_set_idle(td_usb_hid_gate_t *g, uint8_t idle_rate, uint32_t now_ms)
{
    g->idle_rate = idle_rate;
    g->last_kbd_sent_ms = now_ms;
}
size_t td_usb_hid_gate_take_idle(td_usb_hid_gate_t *g, bool boot, uint32_t now_ms, uint8_t out[TD_HID_REPORT_MAX])
{
    g->boot = boot;
    if (g->count || !g->open || g->idle_rate == 0U) { return 0; }
    uint32_t idle_ms = (uint32_t)g->idle_rate * 4U;
    if ((uint32_t)(now_ms - g->last_kbd_sent_ms) < idle_ms) { return 0; }
    size_t n = boot ? s_kinds[0].boot : s_kinds[0].len;
    if (boot) {
        memcpy(out, g->last[0], n);
    } else {
        out[0] = s_kinds[0].id;
        memcpy(&out[1], g->last[0], n - 1U);
    }
    uint8_t any = 0;
    for (unsigned i = 0; i < s_kinds[0].boot; i++) { any |= g->last[0][i]; }
    g->taken = true;
    g->taken_idle = true;
    g->taken_kbd = true;
    g->taken_at = g->flushes;
    g->taken_nonzero = any != 0;
    return n;
}
void td_usb_hid_gate_sent_at(td_usb_hid_gate_t *g, uint32_t now_ms)
{
    g->sent++;
    g->nonzero += g->taken && g->taken_nonzero;
    if (g->taken && g->taken_kbd) { g->last_kbd_sent_ms = now_ms; }
    if (g->taken && g->taken_idle) {
        g->taken = false;
        g->taken_idle = false;
        return;
    }
    if (!g->taken || g->taken_at != g->flushes || !g->count) {
        g->taken = false;
        g->taken_idle = false;
        return;  /* a stop dropped it: the queue holds the releases, kept */
    }
    const td_usb_hid_slot_t *s = &g->slot[g->head];
    int k = kind_of(s->bytes, s->len);
    memcpy(g->last[k], &s->bytes[1], s->len - 1U);
    g->taken = false;
    g->taken_idle = false;
    pop(g);
}
void td_usb_hid_gate_sent(td_usb_hid_gate_t *g)
{
    td_usb_hid_gate_sent_at(g, g->last_kbd_sent_ms);
}
/* The report a control request names (wValue's low byte, HID 1.11 7.2.1), -1 for none. */
static int kind_named(const td_usb_hid_gate_t *g, uint8_t id)
{
    for (unsigned k = 0; k < TD_USB_HID_KINDS; k++) {
        if (id == s_kinds[k].id || (id == 0 && g->boot && s_kinds[k].boot)) { return (int)k; }
    }
    return -1;
}
uint16_t td_usb_hid_gate_get(const td_usb_hid_gate_t *g, bool input, uint8_t id, uint8_t *buf, uint16_t size)
{
    uint8_t payload[TD_HID_REPORT_MAX - 1U] = {0};
    int k = kind_named(g, id);
    if (k < 0) { return 0; }
    size_t n = input ? s_kinds[k].len - 1U : s_kinds[k].output;
    if (input) { memcpy(payload, g->last[k], s_kinds[k].held); }
    else { payload[0] = g->leds; }  /* the one output report */
    if (n > size) { n = size; }
    if (n) { memcpy(buf, payload, n); }
    return (uint16_t)n;
}
bool td_usb_hid_gate_set(td_usb_hid_gate_t *g, uint8_t id, const uint8_t *buf, uint16_t size)
{
    int k = kind_named(g, id);
    if (k < 0 || !s_kinds[k].output || !buf || !size) { return false; }
    g->leds = buf[0] & 0x1FU;  /* five LED bits, then padding (td_hid's output report) */
    return true;
}
void td_usb_hid_gate_status(const td_usb_hid_gate_t *g, td_usb_hid_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->open = g->open;
    out->source = g->open ? g->source : TD_HID_SRC_NONE;
    out->last_stop = g->last_stop;
    out->sent = g->sent;
    out->nonzero = g->nonzero;
    out->held = g->held;
    out->refused = g->refused;
    out->dropped = g->dropped;
    out->boot_protocol = g->boot;
}
