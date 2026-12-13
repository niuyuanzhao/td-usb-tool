/* Host tests for td_hogp: HID 1.11 Report Map parser, Boot keyboard/mouse constructors, NKRO bitmap, 12-bit packed
 * signed axes, 16-bit high-DPI mouse split, composite Apple/generic descriptors with extended usages/long items/
 * delimiters, malformed/adversarial descriptors, authentication gate, multi-slot state mixer, and LED packing. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "td_hid.h"
#include "td_hogp.h"

static unsigned s_checks, s_failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        s_checks++;                                                          \
        if (!(cond)) {                                                       \
            s_failures++;                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                    \
    } while (0)

static bool is_zeroed(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) {
        if (b[i] != 0U) { return false; }
    }
    return true;
}

/* 1. Own td_hid_report_descriptor() parses cleanly and round-trips keyboard, mouse and LED reports. */
static void test_own_descriptor(void)
{
    size_t len = 0;
    const uint8_t *raw = td_hid_report_descriptor(&len);
    td_hogp_map_t m;
    CHECK(td_hogp_parse_map(raw, len, &m));
    CHECK(m.uses_report_ids);
    CHECK(m.caps == (TD_HOGP_CAP_KBD | TD_HOGP_CAP_MOUSE | TD_HOGP_CAP_LED));
    CHECK(m.input_report_count == 2U);
    uint8_t c = 0;
    CHECK(td_hogp_map_has_input(&m, TD_HID_ID_KEYBOARD, &c) && c == TD_HOGP_CAP_KBD);
    CHECK(td_hogp_map_has_input(&m, TD_HID_ID_MOUSE, &c) && c == TD_HOGP_CAP_MOUSE);
    CHECK(!td_hogp_map_has_input(&m, 0U, &c) && c == 0U);
    CHECK(!td_hogp_map_has_input(&m, 3U, &c) && c == 0U);
    CHECK(m.led_report_id == TD_HID_ID_KEYBOARD && m.led_report_bytes == 1U);

    /* Keyboard round-trip through td_hid_encode() -> strip report ID (HOGP 1.0 §4.10) -> td_hogp_decode(). */
    td_hid_report_t kr = {.kind = TD_HID_KEYBOARD};
    kr.u.kbd.mods = TD_HID_MOD_CTRL | TD_HID_MOD_SHIFT | 0x20U;  /* L-Ctrl, L-Shift, R-Shift */
    kr.u.kbd.keys[0] = 0x04U;
    kr.u.kbd.keys[1] = 0x1EU;
    kr.u.kbd.keys[2] = 0x28U;
    uint8_t enc[TD_HID_REPORT_MAX];
    size_t elen = 0;
    CHECK(td_hid_encode(&kr, TD_HID_PROTO_REPORT, enc, sizeof(enc), &elen) == TD_HID_OK);
    CHECK(elen == TD_HID_KEYBOARD_LEN && enc[0] == TD_HID_ID_KEYBOARD);
    td_hogp_event_t ev;
    CHECK(td_hogp_decode(&m, TD_HID_ID_KEYBOARD, enc + 1U, elen - 1U, &ev));
    CHECK(ev.has_kbd && !ev.has_mouse);
    CHECK(memcmp(&ev.kbd, &kr.u.kbd, sizeof(ev.kbd)) == 0);

    /* ErrorRollOver/POSTFail/ErrorUndefined (0x01..0x03) and duplicates are filtered cleanly. */
    uint8_t err_payload[8] = {0x04U, 0x00U, 0x01U, 0x02U, 0x03U, 0x04U, 0x04U, 0x05U};
    CHECK(td_hogp_decode(&m, TD_HID_ID_KEYBOARD, err_payload, sizeof(err_payload), &ev));
    CHECK(ev.has_kbd && !ev.kbd_rollover && ev.kbd.mods == 0x04U);
    CHECK(ev.kbd.keys[0] == 0x04U && ev.kbd.keys[1] == 0x05U && ev.kbd.keys[2] == 0U);

    /* High keycodes (Keypad = 0x67, F13 0x68, International1 0x87) round-trip through descriptor + td_hogp. */
    td_hid_report_t hk = {.kind = TD_HID_KEYBOARD};
    hk.u.kbd.mods = TD_HID_MOD_ALT;
    hk.u.kbd.keys[0] = 0x67U;
    hk.u.kbd.keys[1] = 0x68U;
    hk.u.kbd.keys[2] = 0x87U;
    CHECK(td_hid_encode(&hk, TD_HID_PROTO_REPORT, enc, sizeof(enc), &elen) == TD_HID_OK);
    CHECK(td_hogp_decode(&m, TD_HID_ID_KEYBOARD, enc + 1U, elen - 1U, &ev));
    CHECK(ev.has_kbd && !ev.kbd_rollover && memcmp(&ev.kbd, &hk.u.kbd, sizeof(ev.kbd)) == 0);

    /* Mouse round-trip across step range. */
    const int8_t steps[] = {-127, -1, 0, 1, 127};
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        td_hid_report_t mr = {.kind = TD_HID_MOUSE};
        mr.u.mouse.buttons = (uint8_t)(i & TD_HID_BUTTONS);
        mr.u.mouse.dx = steps[i];
        mr.u.mouse.dy = (int8_t)-steps[i];
        mr.u.mouse.wheel = (int8_t)(steps[i] / 2);
        CHECK(td_hid_encode(&mr, TD_HID_PROTO_REPORT, enc, sizeof(enc), &elen) == TD_HID_OK);
        CHECK(elen == TD_HID_MOUSE_LEN && enc[0] == TD_HID_ID_MOUSE);
        CHECK(td_hogp_decode(&m, TD_HID_ID_MOUSE, enc + 1U, elen - 1U, &ev));
        CHECK(!ev.has_kbd && ev.has_mouse);
        CHECK(ev.buttons == mr.u.mouse.buttons && ev.dx == mr.u.mouse.dx && ev.dy == mr.u.mouse.dy &&
              ev.wheel == mr.u.mouse.wheel);
    }

    /* LED output packing on own descriptor. */
    uint8_t led_buf[4] = {0xFFU, 0xFFU, 0xFFU, 0xFFU};
    CHECK(td_hogp_pack_leds(&m, 0x15U, led_buf, sizeof(led_buf)) == 1U);
    CHECK(led_buf[0] == 0x15U);
}

/* 2. Boot keyboard (B.1) and Boot mouse (B.2) constructors + decode + LED pack. */
static void test_boot_maps(void)
{
    td_hogp_map_t kb, ms;
    td_hogp_map_boot_kbd(&kb);
    CHECK(!kb.uses_report_ids && kb.caps == (TD_HOGP_CAP_KBD | TD_HOGP_CAP_LED));
    uint8_t c = 0;
    CHECK(td_hogp_map_has_input(&kb, 0U, &c) && c == TD_HOGP_CAP_KBD);
    CHECK(kb.led_report_id == 0U && kb.led_report_bytes == 1U);

    uint8_t kpay[8] = {0x09U, 0x00U, 0x04U, 0x05U, 0x06U, 0x00U, 0x00U, 0x00U};
    td_hogp_event_t ev;
    CHECK(td_hogp_decode(&kb, 0U, kpay, sizeof(kpay), &ev));
    CHECK(ev.has_kbd && !ev.has_mouse && ev.kbd.mods == 0x09U);
    CHECK(ev.kbd.keys[0] == 0x04U && ev.kbd.keys[1] == 0x05U && ev.kbd.keys[2] == 0x06U && ev.kbd.keys[3] == 0U);
    CHECK(!td_hogp_decode(&kb, 1U, kpay, sizeof(kpay), &ev));

    uint8_t led_out[2] = {0};
    CHECK(td_hogp_pack_leds(&kb, 0xFFU, led_out, sizeof(led_out)) == 1U);
    CHECK(led_out[0] == 0x1FU);  /* only 5 LED bits packed */

    td_hogp_map_boot_mouse(&ms);
    CHECK(!ms.uses_report_ids && ms.caps == TD_HOGP_CAP_MOUSE);
    CHECK(td_hogp_map_has_input(&ms, 0U, &c) && c == TD_HOGP_CAP_MOUSE);
    uint8_t mpay[3] = {0x07U, (uint8_t)-42, 19U};
    CHECK(td_hogp_decode(&ms, 0U, mpay, sizeof(mpay), &ev));
    CHECK(!ev.has_kbd && ev.has_mouse && ev.buttons == 0x07U && ev.dx == -42 && ev.dy == 19 && ev.wheel == 0);
    CHECK(td_hogp_pack_leds(&ms, 0x01U, led_out, sizeof(led_out)) == 0U);
}

/* 3. ZMK/QMK-style 120-bit NKRO bitmap keyboard (separate mods byte + 120-bit bitmap, plus full 0..0xE7 bitmap). */
static void test_nkro_bitmap(void)
{
    static const uint8_t zmk_nkro[] = {
        0x05, 0x01,        /* Usage Page (Generic Desktop) */
        0x09, 0x06,        /* Usage (Keyboard) */
        0xA1, 0x01,        /* Collection (Application) */
        0x85, 0x01,        /*   Report ID (1) */
        0x05, 0x07,        /*   Usage Page (Keyboard/Keypad) */
        0x19, 0xE0,        /*   Usage Minimum (0xE0) */
        0x29, 0xE7,        /*   Usage Maximum (0xE7) */
        0x15, 0x00,        /*   Logical Minimum (0) */
        0x25, 0x01,        /*   Logical Maximum (1) */
        0x75, 0x01,        /*   Report Size (1) */
        0x95, 0x08,        /*   Report Count (8) */
        0x81, 0x02,        /*   Input (Data, Variable, Absolute): mods */
        0x19, 0x00,        /*   Usage Minimum (0x00) */
        0x29, 0x77,        /*   Usage Maximum (0x77): 120 keys */
        0x75, 0x01,        /*   Report Size (1) */
        0x95, 0x78,        /*   Report Count (120) */
        0x81, 0x02,        /*   Input (Data, Variable, Absolute): 120-bit NKRO bitmap */
        0xC0,              /* End Collection */
    };

    td_hogp_map_t m;
    CHECK(td_hogp_parse_map(zmk_nkro, sizeof(zmk_nkro), &m));
    CHECK(m.uses_report_ids && m.caps == TD_HOGP_CAP_KBD);

    /* Press L-Ctrl + R-Alt and 8 keys simultaneously (0x04..0x0B): verify mods preserved and keys clamped to 6. */
    uint8_t pay[16];
    memset(pay, 0, sizeof(pay));
    pay[0] = 0x41U;  /* L-Ctrl (bit 0) + R-Alt (bit 6) */
    const uint8_t pressed[8] = {0x04U, 0x05U, 0x06U, 0x07U, 0x08U, 0x09U, 0x28U, 0x65U};
    for (size_t i = 0; i < 8; i++) {
        uint8_t u = pressed[i];
        pay[1U + (u / 8U)] |= (uint8_t)(1U << (u % 8U));
    }
    /* Also set usage 0x01 (ErrorRollOver) bit to verify usages < 0x04 are ignored in bitmaps too. */
    pay[1U] |= (1U << 1U);

    td_hogp_event_t ev;
    CHECK(td_hogp_decode(&m, 1U, pay, sizeof(pay), &ev));
    CHECK(ev.has_kbd && !ev.has_mouse && ev.kbd.mods == 0x41U);
    for (size_t i = 0; i < TD_HID_KEYS; i++) { CHECK(ev.kbd.keys[i] == pressed[i]); }

    /* Single unified bitmap covering 0x00..0xE7 (232 bits = 29 bytes) including modifiers inside the bitmap. */
    static const uint8_t unified_nkro[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
        0x05, 0x07,
        0x19, 0x00,
        0x29, 0xE7,
        0x15, 0x00, 0x25, 0x01,
        0x75, 0x01,
        0x95, 0xE8,        /* 232 bits */
        0x81, 0x02,
        0xC0,
    };
    CHECK(td_hogp_parse_map(unified_nkro, sizeof(unified_nkro), &m));
    CHECK(!m.uses_report_ids && m.caps == TD_HOGP_CAP_KBD);
    uint8_t upay[29];
    memset(upay, 0, sizeof(upay));
    upay[0x04U / 8U] |= (uint8_t)(1U << (0x04U % 8U));  /* 'a' */
    upay[0xE1U / 8U] |= (uint8_t)(1U << (0xE1U % 8U));  /* L-Shift */
    upay[0xE7U / 8U] |= (uint8_t)(1U << (0xE7U % 8U));  /* R-GUI */
    CHECK(td_hogp_decode(&m, 0U, upay, sizeof(upay), &ev));
    CHECK(ev.has_kbd && ev.kbd.mods == 0x82U && ev.kbd.keys[0] == 0x04U && ev.kbd.keys[1] == 0U);
}

/* 4. Logitech-style 12-bit packed signed X/Y mouse with Push/Pop, 5 buttons (masked to 3), wheel, ignored AC Pan. */
static void test_logitech_12bit_mouse(void)
{
    static const uint8_t logi_mouse[] = {
        0x05, 0x01,              /* Usage Page (Generic Desktop) */
        0x09, 0x02,              /* Usage (Mouse) */
        0xA1, 0x01,              /* Collection (Application) */
        0x85, 0x02,              /*   Report ID (2) */
        0x09, 0x01,              /*   Usage (Pointer) */
        0xA1, 0x00,              /*   Collection (Physical) */
        0x05, 0x09,              /*     Usage Page (Button) */
        0x19, 0x01,              /*     Usage Minimum (1) */
        0x29, 0x05,              /*     Usage Maximum (5) */
        0x15, 0x00,              /*     Logical Minimum (0) */
        0x25, 0x01,              /*     Logical Maximum (1) */
        0x75, 0x01,              /*     Report Size (1) */
        0x95, 0x05,              /*     Report Count (5) */
        0x81, 0x02,              /*     Input (Var): 5 buttons */
        0x95, 0x03,              /*     Report Count (3) */
        0x81, 0x01,              /*     Input (Const): 3-bit padding -> bit 8 */
        0xA4,                    /*     Push */
        0x05, 0x01,              /*     Usage Page (Generic Desktop) */
        0x09, 0x30,              /*     Usage (X) */
        0x09, 0x31,              /*     Usage (Y) */
        0x16, 0x01, 0xF8,        /*     Logical Minimum (-2047) */
        0x26, 0xFF, 0x07,        /*     Logical Maximum (2047) */
        0x75, 0x0C,              /*     Report Size (12) */
        0x95, 0x02,              /*     Report Count (2): 24 bits -> bit 32 */
        0x81, 0x06,              /*     Input (Data, Var, Rel) */
        0xB4,                    /*     Pop (restores global state incl. Report ID 2) */
        0x05, 0x01,              /*     Usage Page (Generic Desktop) */
        0x09, 0x38,              /*     Usage (Wheel) */
        0x15, 0x81,              /*     Logical Minimum (-127) */
        0x25, 0x7F,              /*     Logical Maximum (127) */
        0x75, 0x08,              /*     Report Size (8) */
        0x95, 0x01,              /*     Report Count (1) -> bit 40 */
        0x81, 0x06,              /*     Input (Data, Var, Rel) */
        0x05, 0x0C,              /*     Usage Page (Consumer) */
        0x0A, 0x38, 0x02,        /*     Usage (AC Pan) */
        0x81, 0x06,              /*     Input (Data, Var, Rel): ignored, advances to bit 48 */
        0xC0,                    /*   End Collection */
        0xC0,                    /* End Collection */
    };

    td_hogp_map_t m;
    CHECK(td_hogp_parse_map(logi_mouse, sizeof(logi_mouse), &m));
    CHECK(m.uses_report_ids && m.caps == TD_HOGP_CAP_MOUSE);

    const struct {
        uint8_t raw_btns;
        int16_t dx;
        int16_t dy;
        int8_t wheel;
    } cases[] = {
        {0x1FU, -2048, 2047, -5},
        {0x15U, 2047, -2048, 7},
        {0x08U, -1, -1, 0},
        {0x02U, 1024, -513, 1},
        {0x00U, 0, 0, -127},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint32_t ux = (uint32_t)cases[i].dx & 0xFFFU;
        uint32_t uy = (uint32_t)cases[i].dy & 0xFFFU;
        uint8_t pay[6];
        pay[0] = cases[i].raw_btns;
        pay[1] = (uint8_t)(ux & 0xFFU);
        pay[2] = (uint8_t)((ux >> 8) | ((uy & 0x0FU) << 4));
        pay[3] = (uint8_t)(uy >> 4);
        pay[4] = (uint8_t)cases[i].wheel;
        pay[5] = 0x5AU;  /* AC Pan value: must be ignored */
        td_hogp_event_t ev;
        CHECK(td_hogp_decode(&m, 2U, pay, sizeof(pay), &ev));
        CHECK(ev.has_mouse && !ev.has_kbd);
        CHECK(ev.buttons == (cases[i].raw_btns & TD_HID_BUTTONS));
        CHECK(ev.dx == cases[i].dx && ev.dy == cases[i].dy && ev.wheel == cases[i].wheel);
    }
}

/* 5. High-DPI 16-bit mouse: verify td_hogp_mixer_input() splits via td_hid_mouse_split() with exact sums. */
static void test_high_dpi_16bit_mouse(void)
{
    static const uint8_t hi_mouse[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,
        0x09, 0x01, 0xA1, 0x00,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02,
        0x75, 0x05, 0x95, 0x01, 0x81, 0x01,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
        0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
        0xC0, 0xC0,
    };
    td_hogp_map_t m;
    CHECK(td_hogp_parse_map(hi_mouse, sizeof(hi_mouse), &m));
    CHECK(!m.uses_report_ids && m.caps == TD_HOGP_CAP_MOUSE);

    int16_t want_dx = 300, want_dy = -450;
    int8_t want_wheel = 2;
    uint8_t pay[6] = {
        TD_HID_BUTTON_LEFT,
        (uint8_t)((uint16_t)want_dx & 0xFFU), (uint8_t)((uint16_t)want_dx >> 8),
        (uint8_t)((uint16_t)want_dy & 0xFFU), (uint8_t)((uint16_t)want_dy >> 8),
        (uint8_t)want_wheel,
    };
    td_hogp_event_t ev;
    CHECK(td_hogp_decode(&m, 0U, pay, sizeof(pay), &ev));
    CHECK(ev.has_mouse && ev.buttons == TD_HID_BUTTON_LEFT && ev.dx == 300 && ev.dy == -450 && ev.wheel == 2);

    td_hogp_mixer_t mx;
    td_hogp_mixer_init(&mx);
    td_hid_report_t out[TD_HOGP_MOUSE_OUT_MAX];
    size_t n = td_hogp_mixer_input(&mx, 0U, false, &ev, out, TD_HOGP_MOUSE_OUT_MAX);
    CHECK(n == 4U);  /* ceil(450 / 127) = 4 */
    int32_t sx = 0, sy = 0, sw = 0;
    for (size_t i = 0; i < n; i++) {
        CHECK(out[i].kind == TD_HID_MOUSE);
        CHECK(out[i].u.mouse.buttons == TD_HID_BUTTON_LEFT);
        CHECK(out[i].u.mouse.dx >= -TD_HID_STEP_MAX && out[i].u.mouse.dx <= TD_HID_STEP_MAX);
        CHECK(out[i].u.mouse.dy >= -TD_HID_STEP_MAX && out[i].u.mouse.dy <= TD_HID_STEP_MAX);
        CHECK(out[i].u.mouse.wheel >= -TD_HID_STEP_MAX && out[i].u.mouse.wheel <= TD_HID_STEP_MAX);
        sx += out[i].u.mouse.dx;
        sy += out[i].u.mouse.dy;
        sw += out[i].u.mouse.wheel;
    }
    CHECK(sx == 300 && sy == -450 && sw == 2);
}

/* 6. Composite descriptor: Keyboard (ID 1) + Mouse (ID 2) + Consumer (ID 3) + Vendor (ID 4) +
 *    32-bit extended usage + long item 0xFE + Delimiter. */
static void test_composite_descriptor(void)
{
    static const uint8_t comp[] = {
        /* Long item (0xFE, bDataSize=3, bLongItemTag=0x01, 3 payload bytes) at top level */
        0xFE, 0x03, 0x01, 0xAA, 0xBB, 0xCC,
        /* Keyboard (ID 1) opened using 32-bit extended Usage (Desktop 0x0001, Keyboard 0x0006) */
        0x0B, 0x06, 0x00, 0x01, 0x00,
        0xA1, 0x01,
        0x85, 0x01,
        0x05, 0x07,
        0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
        0x75, 0x08, 0x95, 0x01, 0x81, 0x01,
        0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00,
        0xC0,
        /* Consumer Control (ID 3) - must be ignored without breaking offsets */
        0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,
        0x85, 0x03,
        0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
        0xC0,
        /* Vendor collection (ID 4, page 0xFF00) - ignored */
        0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01,
        0x85, 0x04,
        0x09, 0x02, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x08, 0x81, 0x02,
        0xC0,
        /* Mouse (ID 2) using Delimiter (first usage X kept, alternate ignored) + 32-bit extended usage for Y */
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,
        0x85, 0x02,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02,
        0x75, 0x05, 0x95, 0x01, 0x81, 0x01,
        0x05, 0x01,
        0xA9, 0x01,                    /* Delimiter (Open) */
        0x09, 0x30,                    /*   Preferred Usage: X */
        0x09, 0x38,                    /*   Alternate Usage: Wheel (ignored inside delimiter) */
        0xA9, 0x00,                    /* Delimiter (Close) */
        0x0B, 0x31, 0x00, 0x01, 0x00,  /* 32-bit Extended Usage (Desktop 0x0001, Y 0x0031) */
        0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
        0xC0,
    };

    td_hogp_map_t m;
    CHECK(td_hogp_parse_map(comp, sizeof(comp), &m));
    CHECK(m.uses_report_ids && m.caps == (TD_HOGP_CAP_KBD | TD_HOGP_CAP_MOUSE));
    CHECK(m.input_report_count == 2U);
    uint8_t c = 0;
    CHECK(td_hogp_map_has_input(&m, 1U, &c) && c == TD_HOGP_CAP_KBD);
    CHECK(td_hogp_map_has_input(&m, 2U, &c) && c == TD_HOGP_CAP_MOUSE);
    CHECK(!td_hogp_map_has_input(&m, 3U, &c));
    CHECK(!td_hogp_map_has_input(&m, 4U, &c));

    uint8_t kpay[8] = {0x02U, 0x00U, 0x0BU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U};
    td_hogp_event_t ev;
    CHECK(td_hogp_decode(&m, 1U, kpay, sizeof(kpay), &ev));
    CHECK(ev.has_kbd && !ev.has_mouse && ev.kbd.mods == 0x02U && ev.kbd.keys[0] == 0x0BU);

    uint8_t mpay[3] = {0x02U, 15U, (uint8_t)-20};
    CHECK(td_hogp_decode(&m, 2U, mpay, sizeof(mpay), &ev));
    CHECK(ev.has_mouse && !ev.has_kbd && ev.buttons == 0x02U && ev.dx == 15 && ev.dy == -20 && ev.wheel == 0);

    uint8_t cpay[2] = {0xE9U, 0x00U};
    CHECK(!td_hogp_decode(&m, 3U, cpay, sizeof(cpay), &ev));
    CHECK(!td_hogp_decode(&m, 4U, kpay, sizeof(kpay), &ev));
}

/* 7. Malformed/adversarial descriptors and short payloads: all safely rejected/handled without faults. */
static void test_malformed_and_short(void)
{
    td_hogp_map_t m;
    memset(&m, 0xA5, sizeof(m));
    CHECK(!td_hogp_parse_map(NULL, 10U, &m) && is_zeroed(&m, sizeof(m)));

    static const uint8_t empty_buf[1] = {0};
    CHECK(!td_hogp_parse_map(empty_buf, 0U, &m) && is_zeroed(&m, sizeof(m)));

    /* > TD_HOGP_MAP_MAX bytes */
    uint8_t huge[TD_HOGP_MAP_MAX + 1U];
    memset(huge, 0, sizeof(huge));
    CHECK(!td_hogp_parse_map(huge, sizeof(huge), &m) && is_zeroed(&m, sizeof(m)));

    /* Truncated short item (needs 2 payload bytes, only 1 left) */
    static const uint8_t trunc_short[] = {0x06, 0x01};
    CHECK(!td_hogp_parse_map(trunc_short, sizeof(trunc_short), &m) && is_zeroed(&m, sizeof(m)));

    /* Truncated long item (claims 4 data bytes, only 2 left) */
    static const uint8_t trunc_long[] = {0xFE, 0x04, 0x01, 0x00, 0x00};
    CHECK(!td_hogp_parse_map(trunc_long, sizeof(trunc_long), &m) && is_zeroed(&m, sizeof(m)));

    /* Collection nesting depth > 8 */
    static const uint8_t deep_coll[] = {
        0x05, 0x01, 0x09, 0x06,
        0xA1, 0x01, 0xA1, 0x00, 0xA1, 0x00, 0xA1, 0x00,
        0xA1, 0x00, 0xA1, 0x00, 0xA1, 0x00, 0xA1, 0x00,
        0xA1, 0x00,
        0xC0, 0xC0, 0xC0, 0xC0, 0xC0, 0xC0, 0xC0, 0xC0, 0xC0,
    };
    CHECK(!td_hogp_parse_map(deep_coll, sizeof(deep_coll), &m) && is_zeroed(&m, sizeof(m)));

    /* Extra End Collection */
    static const uint8_t extra_end[] = {0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0xC0, 0xC0};
    CHECK(!td_hogp_parse_map(extra_end, sizeof(extra_end), &m) && is_zeroed(&m, sizeof(m)));

    /* Unclosed Collection */
    static const uint8_t unclosed[] = {0x05, 0x01, 0x09, 0x06, 0xA1, 0x01};
    CHECK(!td_hogp_parse_map(unclosed, sizeof(unclosed), &m) && is_zeroed(&m, sizeof(m)));

    /* Push overflow (5 pushes, max stack depth 4) */
    static const uint8_t push_ovf[] = {0xA4, 0xA4, 0xA4, 0xA4, 0xA4, 0xB4, 0xB4, 0xB4, 0xB4, 0xB4};
    CHECK(!td_hogp_parse_map(push_ovf, sizeof(push_ovf), &m) && is_zeroed(&m, sizeof(m)));

    /* Pop underflow */
    static const uint8_t pop_udf[] = {0xB4};
    CHECK(!td_hogp_parse_map(pop_udf, sizeof(pop_udf), &m) && is_zeroed(&m, sizeof(m)));

    /* Report ID 0 (illegal in HID 1.11 §6.2.2.7) */
    static const uint8_t rid_zero[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
        0x85, 0x00,
        0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
        0xC0,
    };
    CHECK(!td_hogp_parse_map(rid_zero, sizeof(rid_zero), &m) && is_zeroed(&m, sizeof(m)));

    /* Report Size > 32 */
    static const uint8_t size_big[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
        0x75, 0x21, 0x95, 0x01, 0x81, 0x01,
        0xC0,
    };
    CHECK(!td_hogp_parse_map(size_big, sizeof(size_big), &m) && is_zeroed(&m, sizeof(m)));

    /* Report Size * Count overflow (> 65535 bits) */
    static const uint8_t count_ovf[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
        0x75, 0x20, 0x96, 0x00, 0x10, 0x81, 0x01,
        0xC0,
    };
    CHECK(!td_hogp_parse_map(count_ovf, sizeof(count_ovf), &m) && is_zeroed(&m, sizeof(m)));

    /* Consumer-only descriptor (well-formed, but no keyboard or mouse Input fields) */
    static const uint8_t consumer_only[] = {
        0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01,
        0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
        0xC0,
    };
    CHECK(!td_hogp_parse_map(consumer_only, sizeof(consumer_only), &m) && is_zeroed(&m, sizeof(m)));

    /* Local usage table overflow (> PARSE_USAGES_MAX = 32 ranges before a Main item) is rejected cleanly. */
    {
        uint8_t many_usages[96];
        size_t pos = 0;
        many_usages[pos++] = 0x05; many_usages[pos++] = 0x01;
        many_usages[pos++] = 0x09; many_usages[pos++] = 0x02;
        many_usages[pos++] = 0xA1; many_usages[pos++] = 0x01;
        many_usages[pos++] = 0x05; many_usages[pos++] = 0x09;
        for (uint8_t u = 1; u <= 33; u++) {
            many_usages[pos++] = 0x09;
            many_usages[pos++] = u;
        }
        many_usages[pos++] = 0x75; many_usages[pos++] = 0x01;
        many_usages[pos++] = 0x95; many_usages[pos++] = 0x21;
        many_usages[pos++] = 0x81; many_usages[pos++] = 0x02;
        many_usages[pos++] = 0xC0;
        CHECK(!td_hogp_parse_map(many_usages, pos, &m) && is_zeroed(&m, sizeof(m)));
    }

    /* Short payload safety on boot keyboard and boot mouse (no OOB reads). */
    td_hogp_map_boot_kbd(&m);
    td_hogp_event_t ev;
    uint8_t short_k[1] = {0x05U};
    CHECK(td_hogp_decode(&m, 0U, short_k, sizeof(short_k), &ev));
    CHECK(ev.has_kbd && ev.kbd.mods == 0x05U && ev.kbd.keys[0] == 0U);
    CHECK(!td_hogp_decode(&m, 0U, short_k, 0U, &ev));

    td_hogp_map_boot_mouse(&m);
    uint8_t short_m[2] = {0x03U, 0x0AU};
    CHECK(td_hogp_decode(&m, 0U, short_m, sizeof(short_m), &ev));
    CHECK(ev.has_mouse && ev.buttons == 0x03U && ev.dx == 10 && ev.dy == 0 && ev.wheel == 0);
}

/* 8. Security gate: !authenticated blocks keyboard reports and increments kbd_blocked, while allowing mouse. */
static void test_security_gate(void)
{
    td_hogp_mixer_t mx;
    td_hogp_mixer_init(&mx);
    td_hid_report_t out[4];

    td_hogp_event_t kev;
    memset(&kev, 0, sizeof(kev));
    kev.has_kbd = true;
    kev.kbd.mods = TD_HID_MOD_GUI;
    kev.kbd.keys[0] = 0x15U;  /* 'r' */

    size_t n = td_hogp_mixer_input(&mx, 0U, false, &kev, out, 4U);
    CHECK(n == 0U && mx.kbd_blocked == 1U);
    CHECK(mx.out_kbd.mods == 0U && mx.out_kbd.keys[0] == 0U);
    CHECK(!mx.slot_active[0]);

    /* Same unauthenticated slot sending mouse input: emitted normally. */
    td_hogp_event_t mev;
    memset(&mev, 0, sizeof(mev));
    mev.has_mouse = true;
    mev.buttons = TD_HID_BUTTON_RIGHT;
    mev.dx = 12;
    mev.dy = -8;
    n = td_hogp_mixer_input(&mx, 0U, false, &mev, out, 4U);
    CHECK(n == 1U && out[0].kind == TD_HID_MOUSE);
    CHECK(out[0].u.mouse.buttons == TD_HID_BUTTON_RIGHT && out[0].u.mouse.dx == 12 && out[0].u.mouse.dy == -8);
    CHECK(mx.kbd_blocked == 1U);

    /* Combined kbd+mouse event while !authenticated: kbd blocked, mouse still emitted. */
    td_hogp_event_t both = kev;
    both.has_mouse = true;
    both.buttons = TD_HID_BUTTON_RIGHT;
    both.dx = 5;
    n = td_hogp_mixer_input(&mx, 0U, false, &both, out, 4U);
    CHECK(n == 1U && out[0].kind == TD_HID_MOUSE && out[0].u.mouse.dx == 5 && mx.kbd_blocked == 2U);

    /* Once authenticated, keyboard event succeeds. */
    n = td_hogp_mixer_input(&mx, 0U, true, &kev, out, 4U);
    CHECK(n == 1U && out[0].kind == TD_HID_KEYBOARD && out[0].u.kbd.mods == TD_HID_MOD_GUI &&
          out[0].u.kbd.keys[0] == 0x15U);
    CHECK(mx.kbd_blocked == 2U);
}

/* 9. Multi-slot mixer: independent kbd/mouse disconnect and two-keyboard overlap. */
static void test_mixer_multislot(void)
{
    td_hogp_mixer_t mx;
    td_hogp_mixer_init(&mx);
    td_hid_report_t out[4];

    /* Slot 0 holds Shift+A; Slot 1 holds Left mouse button. */
    td_hogp_event_t kev = {.has_kbd = true, .kbd = {.mods = TD_HID_MOD_SHIFT, .keys = {0x04U}}};
    td_hogp_event_t mev = {.has_mouse = true, .buttons = TD_HID_BUTTON_LEFT};
    CHECK(td_hogp_mixer_input(&mx, 0U, true, &kev, out, 4U) == 1U && out[0].kind == TD_HID_KEYBOARD);
    CHECK(td_hogp_mixer_input(&mx, 1U, false, &mev, out, 4U) == 1U && out[0].kind == TD_HID_MOUSE);

    /* Release slot 0: emits ONLY keyboard release; mouse button stays held. */
    size_t n = td_hogp_mixer_release_slot(&mx, 0U, out, 4U);
    CHECK(n == 1U && out[0].kind == TD_HID_KEYBOARD && out[0].u.kbd.mods == 0U && out[0].u.kbd.keys[0] == 0U);
    CHECK(mx.out_buttons == TD_HID_BUTTON_LEFT);

    /* Release slot 1: emits mouse button release. */
    n = td_hogp_mixer_release_slot(&mx, 1U, out, 4U);
    CHECK(n == 1U && out[0].kind == TD_HID_MOUSE && out[0].u.mouse.buttons == 0U);
    CHECK(mx.out_buttons == 0U);

    /* Two keyboards holding different keys + one shared key; releasing slot 0 leaves slot 1 held. */
    td_hogp_event_t k0 = {.has_kbd = true, .kbd = {.mods = TD_HID_MOD_CTRL, .keys = {0x04U, 0x05U}}};
    td_hogp_event_t k1 = {.has_kbd = true, .kbd = {.mods = TD_HID_MOD_ALT, .keys = {0x05U, 0x06U}}};
    CHECK(td_hogp_mixer_input(&mx, 0U, true, &k0, out, 4U) == 1U);
    CHECK(td_hogp_mixer_input(&mx, 1U, true, &k1, out, 4U) == 1U);
    CHECK(out[0].kind == TD_HID_KEYBOARD);
    CHECK(out[0].u.kbd.mods == (TD_HID_MOD_CTRL | TD_HID_MOD_ALT));
    CHECK(out[0].u.kbd.keys[0] == 0x04U && out[0].u.kbd.keys[1] == 0x05U && out[0].u.kbd.keys[2] == 0x06U &&
          out[0].u.kbd.keys[3] == 0U);

    n = td_hogp_mixer_release_slot(&mx, 0U, out, 4U);
    CHECK(n == 1U && out[0].kind == TD_HID_KEYBOARD);
    CHECK(out[0].u.kbd.mods == TD_HID_MOD_ALT);
    CHECK(out[0].u.kbd.keys[0] == 0x05U && out[0].u.kbd.keys[1] == 0x06U && out[0].u.kbd.keys[2] == 0U);

    /* release_all clears remaining state and emits all-released keyboard report (no spurious mouse report). */
    n = td_hogp_mixer_release_all(&mx, out, 4U);
    CHECK(n == 1U && out[0].kind == TD_HID_KEYBOARD && out[0].u.kbd.mods == 0U && out[0].u.kbd.keys[0] == 0U);
    CHECK(td_hogp_mixer_release_all(&mx, out, 4U) == 0U);
}

/* 10. LED packing on standard 5-bit LED report and offset multi-byte LED report. */
static void test_led_packing(void)
{
    /* Descriptor with 6 leading constant bits + 5 LED bits (bits 6..10 -> spans byte 0 and byte 1) + 5 pad bits. */
    static const uint8_t offset_led_desc[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
        0x85, 0x05,
        0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
        0x75, 0x06, 0x95, 0x01, 0x91, 0x01,        /* Output Const 6 bits */
        0x05, 0x08, 0x19, 0x01, 0x29, 0x05,
        0x75, 0x01, 0x95, 0x05, 0x91, 0x02,        /* Output LEDs at bits 6..10 */
        0x75, 0x05, 0x95, 0x01, 0x91, 0x01,        /* Output Const 5 bits -> total 16 bits = 2 bytes */
        0xC0,
    };

    td_hogp_map_t m;
    CHECK(td_hogp_parse_map(offset_led_desc, sizeof(offset_led_desc), &m));
    CHECK((m.caps & TD_HOGP_CAP_LED) && m.led_report_id == 5U && m.led_report_bytes == 2U);

    uint8_t buf[2] = {0};
    CHECK(td_hogp_pack_leds(&m, 0x1BU, buf, 1U) == 0U);  /* buffer too small */
    CHECK(td_hogp_pack_leds(&m, 0x1BU, buf, sizeof(buf)) == 2U);
    /* usb_leds = 0b11011 -> bit 6 (Num=1), bit 7 (Caps=1), bit 8 (Scroll=0), bit 9 (Compose=1), bit 10 (Kana=1) */
    CHECK(buf[0] == 0xC0U && buf[1] == 0x06U);
}

/* 11. 6KRO ErrorRollOver (0x01): preserves held keys while updating modifiers, until normal release clears them. */
static void test_rollover_6kro(void)
{
    td_hogp_map_t kb;
    td_hogp_map_boot_kbd(&kb);
    td_hogp_mixer_t mx;
    td_hogp_mixer_init(&mx);
    td_hid_report_t out[4];
    td_hogp_event_t ev;

    /* Press 6 keys with Left Shift. */
    uint8_t six[8] = {TD_HID_MOD_SHIFT, 0x00U, 0x04U, 0x05U, 0x06U, 0x07U, 0x08U, 0x09U};
    CHECK(td_hogp_decode(&kb, 0U, six, sizeof(six), &ev));
    CHECK(ev.has_kbd && !ev.kbd_rollover);
    CHECK(td_hogp_mixer_input(&mx, 0U, true, &ev, out, 4U) == 1U);
    CHECK(out[0].kind == TD_HID_KEYBOARD && out[0].u.kbd.mods == TD_HID_MOD_SHIFT && out[0].u.kbd.keys[5] == 0x09U);

    /* 7th key pressed -> keyboard sends ErrorRollOver [0x01..0x01] with same mods: NO phantom release emitted. */
    uint8_t ro_same[8] = {TD_HID_MOD_SHIFT, 0x00U, 0x01U, 0x01U, 0x01U, 0x01U, 0x01U, 0x01U};
    CHECK(td_hogp_decode(&kb, 0U, ro_same, sizeof(ro_same), &ev));
    CHECK(ev.has_kbd && ev.kbd_rollover);
    CHECK(td_hogp_mixer_input(&mx, 0U, true, &ev, out, 4U) == 0U);
    CHECK(mx.out_kbd.mods == TD_HID_MOD_SHIFT && mx.out_kbd.keys[0] == 0x04U && mx.out_kbd.keys[5] == 0x09U);

    /* Modifier changes during ErrorRollOver: modifier updates, all 6 held keys stay preserved. */
    uint8_t ro_mod[8] = {TD_HID_MOD_SHIFT | TD_HID_MOD_CTRL, 0x00U, 0x01U, 0x01U, 0x01U, 0x01U, 0x01U, 0x01U};
    CHECK(td_hogp_decode(&kb, 0U, ro_mod, sizeof(ro_mod), &ev));
    CHECK(ev.has_kbd && ev.kbd_rollover);
    CHECK(td_hogp_mixer_input(&mx, 0U, true, &ev, out, 4U) == 1U);
    CHECK(out[0].kind == TD_HID_KEYBOARD && out[0].u.kbd.mods == (TD_HID_MOD_SHIFT | TD_HID_MOD_CTRL));
    for (size_t i = 0; i < TD_HID_KEYS; i++) { CHECK(out[0].u.kbd.keys[i] == (uint8_t)(0x04U + i)); }

    /* Subsequent normal all-zero release clears modifiers and all held keys cleanly. */
    uint8_t rel[8] = {0};
    CHECK(td_hogp_decode(&kb, 0U, rel, sizeof(rel), &ev));
    CHECK(ev.has_kbd && !ev.kbd_rollover);
    CHECK(td_hogp_mixer_input(&mx, 0U, true, &ev, out, 4U) == 1U);
    CHECK(out[0].kind == TD_HID_KEYBOARD && out[0].u.kbd.mods == 0U && is_zeroed(out[0].u.kbd.keys, TD_HID_KEYS));
}

int main(void)
{
    CHECK(sizeof(td_hogp_map_t) <= 512U);
    test_own_descriptor();
    test_boot_maps();
    test_nkro_bitmap();
    test_logitech_12bit_mouse();
    test_high_dpi_16bit_mouse();
    test_composite_descriptor();
    test_malformed_and_short();
    test_security_gate();
    test_mixer_multislot();
    test_led_packing();
    test_rollover_6kro();

    if (s_failures) {
        fprintf(stderr, "FAIL td_hogp: %u of %u checks\n", s_failures, s_checks);
        return 1;
    }
    printf("PASS td_hogp: %u checks (map=%zu B, mixer=%zu B)\n",
           s_checks, sizeof(td_hogp_map_t), sizeof(td_hogp_mixer_t));
    return 0;
}
