/* Host test of td_hid_report_descriptor(). A small HID 1.11 short-item parser turns the descriptor into fields; the
 * test checks the fields (two application collections, report lengths, the keyboard input in the boot layout of
 * appendix B.1, the mouse buttons and axes, the keycode range against the key table) and then decodes reports made
 * by td_hid_encode() through the parsed fields, so the descriptor and the encoder cannot drift apart. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "td_hid.h"

static unsigned s_checks, s_failures;

#define CHECK(cond)                                                              \
    do {                                                                         \
        s_checks++;                                                              \
        if (!(cond)) {                                                           \
            s_failures++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
        }                                                                        \
    } while (0)

enum { MAIN_INPUT = 0x8, MAIN_OUTPUT = 0x9, MAIN_COLLECTION = 0xA, MAIN_FEATURE = 0xB, MAIN_END = 0xC };
enum { FLAG_CONST = 0x01, FLAG_VAR = 0x02, FLAG_REL = 0x04 };
enum { PAGE_DESKTOP = 0x01, PAGE_KEYS = 0x07, PAGE_LEDS = 0x08, PAGE_BUTTONS = 0x09 };

typedef struct {
    uint8_t id, main, flags;
    uint16_t page;
    uint16_t usages[4];   /* explicit Usage items, in order */
    size_t nusages;
    uint16_t umin, umax;  /* Usage Minimum/Maximum, when range */
    bool range;
    int32_t lmin, lmax;
    uint32_t size, count, offset;  /* bits; offset counts from the first bit after the report ID */
} field_t;

typedef struct {
    field_t f[32];
    size_t n;
    uint16_t apps[4][2];  /* usage page and usage of each top-level application collection */
    size_t napps;
    uint32_t bits[3][3];  /* [report ID 0..2][input, output, feature] */
} desc_t;

static int32_t item_value(const uint8_t *p, size_t size, bool sign)
{
    uint32_t v = 0;
    for (size_t i = 0; i < size; i++) { v |= (uint32_t)p[i] << (8U * i); }
    if (sign && size > 0 && size < 4 && (v & (1U << (8U * size - 1U)))) { v |= ~0U << (8U * size); }
    return (int32_t)v;
}

/* Short items only; physical ranges, units, push/pop and delimiters are refused (the descriptor uses none). */
static bool parse(const uint8_t *d, size_t len, desc_t *out)
{
    memset(out, 0, sizeof(*out));
    uint16_t page = 0, usages[4] = {0}, umin = 0, umax = 0;
    int32_t lmin = 0, lmax = 0;
    uint32_t size = 0, count = 0;
    uint8_t id = 0;
    size_t nusages = 0;
    bool range = false;
    int depth = 0;
    for (size_t i = 0; i < len;) {
        uint8_t prefix = d[i];
        if (prefix == 0xFE) { return false; }
        size_t n = prefix & 3U;
        if (n == 3) { n = 4; }
        if (i + 1 + n > len) { return false; }
        const uint8_t *p = d + i + 1;
        unsigned type = (prefix >> 2) & 3U, tag = prefix >> 4;
        uint32_t u = (uint32_t)item_value(p, n, false);
        if (type == 0) {
            if (tag == MAIN_INPUT || tag == MAIN_OUTPUT || tag == MAIN_FEATURE) {
                if (out->n == sizeof(out->f) / sizeof(out->f[0])) { return false; }
                unsigned k = tag == MAIN_INPUT ? 0 : tag == MAIN_OUTPUT ? 1 : 2;
                field_t *f = &out->f[out->n++];
                *f = (field_t){.id = id, .main = (uint8_t)tag, .flags = (uint8_t)u, .page = page,
                               .nusages = nusages, .umin = umin, .umax = umax, .range = range,
                               .lmin = lmin, .lmax = lmax, .size = size, .count = count,
                               .offset = out->bits[id][k]};
                memcpy(f->usages, usages, sizeof(usages));
                out->bits[id][k] += size * count;
            } else if (tag == MAIN_COLLECTION) {
                if (depth == 0 && u == 1) {
                    if (out->napps == 4 || nusages != 1) { return false; }
                    out->apps[out->napps][0] = page;
                    out->apps[out->napps][1] = usages[0];
                    out->napps++;
                }
                depth++;
            } else if (tag == MAIN_END) {
                if (--depth < 0) { return false; }
            } else {
                return false;
            }
            nusages = 0;  /* local items end at every main item */
            range = false;
            umin = umax = 0;
        } else if (type == 1) {
            switch (tag) {
            case 0x0: page = (uint16_t)u; break;
            case 0x1: lmin = item_value(p, n, true); break;
            case 0x2: lmax = item_value(p, n, true); break;  /* HID 1.11 §6.2.2.2: signed 2's complement (0x26 FF 00 = +255) */
            case 0x7: size = u; break;
            case 0x8: if (u == 0 || u > 2) { return false; } id = (uint8_t)u; break;
            case 0x9: count = u; break;
            default: return false;
            }
        } else if (type == 2) {
            switch (tag) {
            case 0x0: if (nusages == 4) { return false; } usages[nusages++] = (uint16_t)u; break;
            case 0x1: umin = (uint16_t)u; range = true; break;
            case 0x2: umax = (uint16_t)u; range = true; break;
            default: return false;
            }
        } else {
            return false;
        }
        i += 1 + n;
    }
    return depth == 0;
}

/* The first data field (not constant) of a report with this page and kind (variable or array). */
static const field_t *find(const desc_t *d, unsigned id, unsigned main, unsigned page, bool var)
{
    for (size_t i = 0; i < d->n; i++) {
        const field_t *f = &d->f[i];
        if (f->id == id && f->main == main && f->page == page && !(f->flags & FLAG_CONST) &&
            !!(f->flags & FLAG_VAR) == var) {
            return f;
        }
    }
    return NULL;
}

static uint32_t bits_at(const uint8_t *payload, uint32_t offset, uint32_t size)
{
    uint32_t v = 0;
    for (uint32_t b = 0; b < size; b++) {
        uint32_t at = offset + b;
        v |= (uint32_t)((payload[at / 8U] >> (at % 8U)) & 1U) << b;
    }
    return v;
}

static int32_t field_value(const field_t *f, const uint8_t *payload, uint32_t index)
{
    uint32_t v = bits_at(payload, f->offset + index * f->size, f->size);
    if (f->lmin < 0 && f->size < 32 && (v & (1U << (f->size - 1U)))) { v |= ~0U << f->size; }
    return (int32_t)v;
}

static uint16_t field_usage(const field_t *f, uint32_t index)  /* the usage of a variable field's index-th value */
{
    if (f->range) { return (uint16_t)(f->umin + index); }
    return f->nusages ? f->usages[index < f->nusages ? index : f->nusages - 1U] : 0;
}

static bool decode_kbd(const desc_t *d, const uint8_t *bytes, size_t len, td_hid_kbd_t *out)
{
    const field_t *mods = find(d, TD_HID_ID_KEYBOARD, MAIN_INPUT, PAGE_KEYS, true);
    const field_t *keys = find(d, TD_HID_ID_KEYBOARD, MAIN_INPUT, PAGE_KEYS, false);
    if (!mods || !keys || keys->count != TD_HID_KEYS || len != 1U + d->bits[TD_HID_ID_KEYBOARD][0] / 8U ||
        bytes[0] != TD_HID_ID_KEYBOARD) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    for (uint32_t i = 0; i < mods->count; i++) {
        if (field_value(mods, bytes + 1, i)) {
            uint16_t u = field_usage(mods, i);
            if (u < 0xE0 || u > 0xE7) { return false; }
            out->mods |= (uint8_t)(1U << (u - 0xE0));
        }
    }
    for (uint32_t i = 0; i < keys->count; i++) { out->keys[i] = (uint8_t)field_value(keys, bytes + 1, i); }
    return true;
}

static bool decode_mouse(const desc_t *d, const uint8_t *bytes, size_t len, td_hid_mouse_t *out)
{
    const field_t *buttons = find(d, TD_HID_ID_MOUSE, MAIN_INPUT, PAGE_BUTTONS, true);
    const field_t *axes = find(d, TD_HID_ID_MOUSE, MAIN_INPUT, PAGE_DESKTOP, true);
    if (!buttons || !axes || len != 1U + d->bits[TD_HID_ID_MOUSE][0] / 8U || bytes[0] != TD_HID_ID_MOUSE) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    for (uint32_t i = 0; i < buttons->count; i++) {
        uint16_t u = field_usage(buttons, i);
        if (u < 1 || u > 8) { return false; }
        if (field_value(buttons, bytes + 1, i)) { out->buttons |= (uint8_t)(1U << (u - 1U)); }
    }
    for (uint32_t i = 0; i < axes->count; i++) {
        int32_t v = field_value(axes, bytes + 1, i);
        switch (field_usage(axes, i)) {
        case 0x30: out->dx = (int8_t)v; break;
        case 0x31: out->dy = (int8_t)v; break;
        case 0x38: out->wheel = (int8_t)v; break;
        default: return false;
        }
    }
    return true;
}

static unsigned max_table_usage(void)  /* the highest keycode the key table can put in a report */
{
    unsigned max = 0;
    size_t n = 0;
    const td_hid_name_t *names = td_hid_names(&n);
    for (size_t i = 0; i < n; i++) {
        if (names[i].usage > max) { max = names[i].usage; }
    }
    for (int c = 0x20; c <= 0x7E; c++) {
        uint8_t usage = 0, mods = 0;
        if (td_hid_ascii((char)c, &usage, &mods) && usage > max) { max = usage; }
    }
    return max;
}

static unsigned popcount8(unsigned v)
{
    unsigned n = 0;
    for (; v; v &= v - 1U) { n++; }
    return n;
}

int main(void)
{
    size_t len = 0;
    const uint8_t *raw = td_hid_report_descriptor(&len);
    CHECK(raw != NULL && len > 0);
    CHECK(td_hid_report_descriptor(NULL) == raw);
    desc_t d;
    bool ok = raw && parse(raw, len, &d);
    CHECK(ok);
    if (!ok) {
        fprintf(stderr, "FAIL td_hid descriptor: does not parse\n");
        return 1;
    }

    /* Two top-level application collections: the keyboard, then the mouse. */
    CHECK(d.napps == 2);
    CHECK(d.apps[0][0] == PAGE_DESKTOP && d.apps[0][1] == 0x06);
    CHECK(d.apps[1][0] == PAGE_DESKTOP && d.apps[1][1] == 0x02);

    /* Every main item has a report ID (1 or 2), and the lengths are the encodings'. */
    CHECK(d.bits[0][0] == 0 && d.bits[0][1] == 0 && d.bits[0][2] == 0);
    CHECK(d.bits[TD_HID_ID_KEYBOARD][0] == (TD_HID_KEYBOARD_LEN - 1U) * 8U);
    CHECK(d.bits[TD_HID_ID_KEYBOARD][1] == 8U);
    CHECK(d.bits[TD_HID_ID_KEYBOARD][2] == 0U);
    CHECK(d.bits[TD_HID_ID_MOUSE][0] == (TD_HID_MOUSE_LEN - 1U) * 8U);
    CHECK(d.bits[TD_HID_ID_MOUSE][1] == 0U && d.bits[TD_HID_ID_MOUSE][2] == 0U);
    CHECK(TD_HID_KEYBOARD_LEN == TD_HID_BOOT_KEYBOARD_LEN + 1U);
    CHECK(TD_HID_REPORT_MAX >= TD_HID_KEYBOARD_LEN && TD_HID_REPORT_MAX >= TD_HID_MOUSE_LEN);

    /* Keyboard input: the boot layout (modifiers byte, reserved byte, six keycodes); output: five LEDs. */
    unsigned top = max_table_usage();
    const field_t *mods = find(&d, TD_HID_ID_KEYBOARD, MAIN_INPUT, PAGE_KEYS, true);
    const field_t *keys = find(&d, TD_HID_ID_KEYBOARD, MAIN_INPUT, PAGE_KEYS, false);
    const field_t *leds = find(&d, TD_HID_ID_KEYBOARD, MAIN_OUTPUT, PAGE_LEDS, true);
    CHECK(mods && mods->range && mods->umin == 0xE0 && mods->umax == 0xE7 && mods->size == 1 && mods->count == 8 &&
          mods->offset == 0 && !(mods->flags & FLAG_REL) && mods->lmin == 0 && mods->lmax == 1);
    bool reserved = false;
    for (size_t i = 0; i < d.n; i++) {
        const field_t *f = &d.f[i];
        if (f->id == TD_HID_ID_KEYBOARD && f->main == MAIN_INPUT && (f->flags & FLAG_CONST) && f->offset == 8 &&
            f->size * f->count == 8) {
            reserved = true;
        }
    }
    CHECK(reserved);
    CHECK(keys && keys->offset == 16 && keys->size == 8 && keys->count == TD_HID_KEYS && keys->range &&
          keys->umin == 0 && keys->lmin == 0 && keys->umax == 0xFF && keys->lmax == 0xFF &&
          keys->umax >= top && keys->lmax >= (int32_t)top);
    CHECK(leds && leds->range && leds->umin == 1 && leds->umax == 5 && leds->size == 1 && leds->count == 5 &&
          leds->offset == 0);

    /* Mouse input: three buttons, padding, then X, Y and wheel as relative int8 within the step bound. */
    const field_t *buttons = find(&d, TD_HID_ID_MOUSE, MAIN_INPUT, PAGE_BUTTONS, true);
    const field_t *axes = find(&d, TD_HID_ID_MOUSE, MAIN_INPUT, PAGE_DESKTOP, true);
    CHECK(buttons && buttons->range && buttons->umin == 1 && buttons->umax == 3 && buttons->size == 1 &&
          buttons->count == popcount8(TD_HID_BUTTONS) && buttons->offset == 0);
    CHECK(axes && axes->nusages == 3 && axes->usages[0] == 0x30 && axes->usages[1] == 0x31 &&
          axes->usages[2] == 0x38 && axes->size == 8 && axes->count == 3 && axes->offset == 8 &&
          (axes->flags & FLAG_REL) && axes->lmin == -TD_HID_STEP_MAX && axes->lmax == TD_HID_STEP_MAX);

    /* Keyboard round trips: every modifier byte, keycodes across the table's range; boot = report minus the ID. */
    for (unsigned m = 0; m < 256; m++) {
        td_hid_report_t r = {.kind = TD_HID_KEYBOARD};
        r.u.kbd.mods = (uint8_t)m;
        for (unsigned k = 0; k < TD_HID_KEYS; k++) { r.u.kbd.keys[k] = (uint8_t)((m * 7U + k * 13U) % (top + 1U)); }
        uint8_t rep[TD_HID_REPORT_MAX], boot[TD_HID_REPORT_MAX];
        size_t rlen = 0, blen = 0;
        CHECK(td_hid_encode(&r, TD_HID_PROTO_REPORT, rep, sizeof(rep), &rlen) == TD_HID_OK);
        CHECK(td_hid_encode(&r, TD_HID_PROTO_BOOT, boot, sizeof(boot), &blen) == TD_HID_OK);
        CHECK(rlen == TD_HID_KEYBOARD_LEN && blen == TD_HID_BOOT_KEYBOARD_LEN && !memcmp(boot, rep + 1, blen));
        td_hid_kbd_t back;
        CHECK(decode_kbd(&d, rep, rlen, &back) && !memcmp(&back, &r.u.kbd, sizeof(back)));
    }

    /* Mouse round trips: every step value on each axis, every button combination; no boot form. */
    for (int v = -TD_HID_STEP_MAX; v <= TD_HID_STEP_MAX; v++) {
        td_hid_report_t r = {.kind = TD_HID_MOUSE};
        r.u.mouse.buttons = (uint8_t)((unsigned)(v + TD_HID_STEP_MAX) & TD_HID_BUTTONS);
        r.u.mouse.dx = (int8_t)v;
        r.u.mouse.dy = (int8_t)-v;
        r.u.mouse.wheel = (int8_t)(v / 2);
        uint8_t rep[TD_HID_REPORT_MAX];
        size_t rlen = 0;
        CHECK(td_hid_encode(&r, TD_HID_PROTO_REPORT, rep, sizeof(rep), &rlen) == TD_HID_OK);
        CHECK(rlen == TD_HID_MOUSE_LEN);
        td_hid_mouse_t back;
        CHECK(decode_mouse(&d, rep, rlen, &back) && back.buttons == r.u.mouse.buttons && back.dx == r.u.mouse.dx &&
              back.dy == r.u.mouse.dy && back.wheel == r.u.mouse.wheel);
        CHECK(td_hid_encode(&r, TD_HID_PROTO_BOOT, rep, sizeof(rep), &rlen) == TD_HID_ERR_BOOT);
    }

    if (s_failures) {
        fprintf(stderr, "FAIL td_hid descriptor: %u of %u checks\n", s_failures, s_checks);
        return 1;
    }
    printf("PASS td_hid descriptor: %u checks (%zu bytes; fields, lengths, boot layout, encoder round trips)\n",
           s_checks, len);
    return 0;
}
