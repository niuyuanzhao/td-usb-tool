/* Host tests of the pure HID gate (td_usb_guard.c): the gate, the queue, the per-protocol formatting, stops, the CDC
 * session rule, GET/SET_REPORT state, and the USB endpoint layout. The firmware runs the same calls under its lock. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "td_usb_guard.h"

static const uint8_t KEY_A[TD_HID_KEYBOARD_LEN] = {TD_HID_ID_KEYBOARD, 0x02, 0, 0x04, 0, 0, 0, 0, 0};  /* SHIFT a */
static const uint8_t KEY_UP[TD_HID_KEYBOARD_LEN] = {TD_HID_ID_KEYBOARD};
static const uint8_t MOVE[TD_HID_MOUSE_LEN] = {TD_HID_ID_MOUSE, 0x01, 5, (uint8_t)-3, 1};          /* left, move */
static const uint8_t STILL[TD_HID_MOUSE_LEN] = {TD_HID_ID_MOUSE};

/* The next bytes the USB task would send, and the host takes them. */
static size_t next(td_usb_hid_gate_t *g, bool boot, uint8_t *out)
{
    size_t n = td_usb_hid_gate_take(g, boot, out);
    if (n) { td_usb_hid_gate_sent(g); }
    return n;
}
static void expect(td_usb_hid_gate_t *g, bool boot, const uint8_t *bytes, size_t len)
{
    uint8_t out[TD_HID_REPORT_MAX];
    size_t n = next(g, boot, out);
    assert(n == len && !memcmp(out, bytes, len));
}

static void test_gate(void)
{
    td_usb_hid_gate_t g;
    td_usb_hid_gate_init(&g);
    td_usb_hid_status_t st;
    td_usb_hid_gate_status(&g, &st);
    assert(!st.open && st.source == TD_HID_SRC_NONE && st.last_stop == TD_HID_STOP_NONE && !st.sent && !st.refused);
    /* Closed: every non-zero report is refused and counted, every byte of both payloads; a zero one is accepted. */
    unsigned refused = 0;
    const uint8_t *zero[] = {KEY_UP, STILL};
    const size_t lens[] = {TD_HID_KEYBOARD_LEN, TD_HID_MOUSE_LEN};
    for (unsigned k = 0; k < 2; k++) {
        for (size_t at = 1; at < lens[k]; at++) {
            for (unsigned v = 1; v <= 255; v++) {
                uint8_t r[TD_HID_REPORT_MAX];
                memcpy(r, zero[k], lens[k]);
                r[at] = (uint8_t)v;
                assert(td_usb_hid_gate_submit(&g, r, lens[k]) == ESP_ERR_INVALID_STATE);
                refused++;
            }
        }
    }
    assert(g.count == 0 && g.refused == refused && refused == (8 + 4) * 255);
    assert(td_usb_hid_gate_submit(&g, KEY_UP, sizeof(KEY_UP)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, STILL, sizeof(STILL)) == ESP_OK && g.count == 2);
    /* Shape: a known ID with its length only, never counted as refused. */
    uint8_t bad[TD_HID_REPORT_MAX] = {0};
    assert(td_usb_hid_gate_submit(&g, NULL, 9) == ESP_ERR_NOT_SUPPORTED);
    assert(td_usb_hid_gate_submit(&g, KEY_UP, 0) == ESP_ERR_NOT_SUPPORTED);
    assert(td_usb_hid_gate_submit(&g, KEY_UP, 8) == ESP_ERR_NOT_SUPPORTED);
    assert(td_usb_hid_gate_submit(&g, STILL, 4) == ESP_ERR_NOT_SUPPORTED);
    assert(td_usb_hid_gate_submit(&g, bad, 9) == ESP_ERR_NOT_SUPPORTED);  /* ID 0 */
    bad[0] = 3;
    assert(td_usb_hid_gate_submit(&g, bad, 5) == ESP_ERR_NOT_SUPPORTED);
    assert(g.refused == refused && g.count == 2);
    /* One activation at a time. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_NONE) == ESP_ERR_INVALID_ARG);
    assert(td_usb_hid_gate_open(&g, (td_hid_source_t)4) == ESP_ERR_INVALID_ARG);
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_ERR_INVALID_STATE);
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_USB) == ESP_ERR_INVALID_STATE);
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_RECEIVER) == ESP_ERR_INVALID_STATE);
    td_usb_hid_gate_status(&g, &st);
    assert(st.open && st.source == TD_HID_SRC_PHONE);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, MOVE, sizeof(MOVE)) == ESP_OK && g.refused == refused);
    puts("PASS HID gate: closed refuses all 3060 non-zero single-byte reports (counted) and takes zero ones, shape "
         "checks, one activation at a time");
}

static void test_protocols(void)
{
    td_usb_hid_gate_t g;
    td_usb_hid_gate_init(&g);
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    /* Report protocol: the ID, then the payload, as queued. */
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, MOVE, sizeof(MOVE)) == ESP_OK);
    expect(&g, false, KEY_A, sizeof(KEY_A));
    expect(&g, false, MOVE, sizeof(MOVE));
    assert(g.sent == 2 && !g.held && g.count == 0);
    /* Boot protocol: the keyboard's 8 bytes without the ID; a non-zero mouse report is withheld and counted, a zero
     * one skipped uncounted. */
    assert(td_usb_hid_gate_submit(&g, MOVE, sizeof(MOVE)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, STILL, sizeof(STILL)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, STILL, sizeof(STILL)) == ESP_OK);
    expect(&g, true, &KEY_A[1], TD_HID_BOOT_KEYBOARD_LEN);
    assert(g.held == 1 && g.sent == 3 && g.count == 1);
    uint8_t out[TD_HID_REPORT_MAX];
    assert(next(&g, true, out) == 0 && g.held == 1 && g.count == 0 && g.sent == 3);
    td_usb_hid_status_t st;
    td_usb_hid_gate_status(&g, &st);
    assert(st.boot_protocol && st.held == 1);
    /* A send the stack refused: the same report is offered again, nothing lost or repeated. */
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_UP, sizeof(KEY_UP)) == ESP_OK);
    assert(td_usb_hid_gate_take(&g, false, out) == 9 && !memcmp(out, KEY_A, 9));
    assert(td_usb_hid_gate_take(&g, false, out) == 9 && !memcmp(out, KEY_A, 9));
    td_usb_hid_gate_sent(&g);
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    assert(next(&g, false, out) == 0);
    puts("PASS HID protocols: report protocol ID + payload, boot keyboard 8 bytes without ID, boot mouse held "
         "(counted) or skipped (zero), a refused send is offered again");
}

static void test_stop_and_queue(void)
{
    td_usb_hid_gate_t g;
    td_usb_hid_gate_init(&g);
    uint8_t out[TD_HID_REPORT_MAX];
    /* A stop before any activation: releases queued, no reason recorded, nothing counted as dropped. */
    td_usb_hid_gate_stop(&g, TD_HID_STOP_USB);
    assert(g.last_stop == TD_HID_STOP_NONE && g.count == 2 && !g.dropped);
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    expect(&g, false, STILL, sizeof(STILL));
    /* A full queue refuses with ESP_ERR_TIMEOUT (counted) and drops nothing: every report comes out, in order. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    uint8_t r[TD_USB_HID_QUEUE_MAX][TD_HID_KEYBOARD_LEN];
    for (unsigned i = 0; i < TD_USB_HID_QUEUE_MAX; i++) {
        memcpy(r[i], KEY_A, sizeof(KEY_A));
        r[i][3] = (uint8_t)(4 + i);
        assert(td_usb_hid_gate_submit(&g, r[i], sizeof(r[i])) == ESP_OK);
    }
    uint32_t refused = g.refused;
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_ERR_TIMEOUT);
    assert(td_usb_hid_gate_submit(&g, KEY_UP, sizeof(KEY_UP)) == ESP_ERR_TIMEOUT);
    assert(g.refused == refused + 2 && g.count == TD_USB_HID_QUEUE_MAX && !g.dropped);
    for (unsigned i = 0; i < TD_USB_HID_QUEUE_MAX; i++) {
        expect(&g, false, r[i], sizeof(r[i]));
        assert(td_usb_hid_gate_submit(&g, KEY_UP, sizeof(KEY_UP)) == ESP_OK);  /* the ring wraps */
    }
    for (unsigned i = 0; i < TD_USB_HID_QUEUE_MAX; i++) { expect(&g, false, KEY_UP, sizeof(KEY_UP)); }
    /* A stop with reports queued: they are dropped (the non-zero ones counted), the gate closes, and the next bytes
     * are the zero keyboard report, then the zero mouse report. */
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, MOVE, sizeof(MOVE)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_UP, sizeof(KEY_UP)) == ESP_OK);
    td_usb_hid_gate_stop(&g, TD_HID_STOP_COMMAND);
    td_usb_hid_status_t st;
    td_usb_hid_gate_status(&g, &st);
    assert(!st.open && st.source == TD_HID_SRC_NONE && st.last_stop == TD_HID_STOP_COMMAND && st.dropped == 2);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_ERR_INVALID_STATE);
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    expect(&g, false, STILL, sizeof(STILL));
    assert(next(&g, false, out) == 0);
    /* In boot protocol the zero keyboard report goes, the zero mouse report is skipped. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    td_usb_hid_gate_stop(&g, TD_HID_STOP_BUTTON);
    uint32_t held = g.held;
    expect(&g, true, &KEY_UP[1], TD_HID_BOOT_KEYBOARD_LEN);
    assert(next(&g, true, out) == 0 && g.held == held && g.last_stop == TD_HID_STOP_BUTTON);
    /* A stop between take and the stack's acceptance: the report taken was already on its way; the releases stay
     * queued and follow it. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_take(&g, false, out) == 9);
    td_usb_hid_gate_stop(&g, TD_HID_STOP_LINK);
    td_usb_hid_gate_sent(&g);
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    expect(&g, false, STILL, sizeof(STILL));
    assert(next(&g, false, out) == 0);
    /* A second stop while closed keeps the reason of the activation that ended. */
    td_usb_hid_gate_stop(&g, TD_HID_STOP_FAULT);
    assert(g.last_stop == TD_HID_STOP_LINK);
    puts("PASS HID stop: releases first (keyboard, then mouse; boot skips the mouse), queued reports never sent, "
         "full queue ESP_ERR_TIMEOUT without a drop, reason of the activation kept");
}

static void test_cdc_and_mount(void)
{
    td_usb_hid_gate_t g;
    td_usb_hid_gate_init(&g);
    /* A USB-source activation ends with its CDC session: DTR dropped, or a new session. */
    assert(!td_usb_hid_gate_cdc(&g, 7, true));
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_USB) == ESP_OK && g.session == 7);
    assert(!td_usb_hid_gate_cdc(&g, 7, true) && g.open);
    assert(td_usb_hid_gate_cdc(&g, 7, false) && !g.open && g.last_stop == TD_HID_STOP_USB);
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_USB) == ESP_OK);
    assert(td_usb_hid_gate_cdc(&g, 8, true) && !g.open && g.last_stop == TD_HID_STOP_USB);
    /* The phone's activation does not depend on the USB console. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(!td_usb_hid_gate_cdc(&g, 9, false) && !td_usb_hid_gate_cdc(&g, 10, true) && g.open);
    /* A new configuration: stopped, report protocol, nothing sent yet, LEDs off. */
    uint8_t leds = 0x03, out[TD_HID_REPORT_MAX];
    assert(td_usb_hid_gate_set(&g, 1, &leds, 1) && g.leds == 3);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    expect(&g, true, &KEY_UP[1], 8);  /* the releases of the last stop first; the mouse one skipped in boot */
    expect(&g, true, &KEY_A[1], 8);
    td_usb_hid_gate_mount(&g);
    assert(!g.open && g.last_stop == TD_HID_STOP_USB && !g.boot && !g.leds);
    uint8_t buf[16];
    assert(td_usb_hid_gate_get(&g, true, 1, buf, sizeof(buf)) == 8);
    for (int i = 0; i < 8; i++) { assert(buf[i] == 0); }
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    assert(next(&g, false, out) == TD_HID_MOUSE_LEN);
    puts("PASS HID sessions: a CDC session end (DTR, new session) stops the USB source only; mount stops and resets");
}

static void test_reports(void)
{
    td_usb_hid_gate_t g;
    td_usb_hid_gate_init(&g);
    uint8_t buf[16];
    memset(buf, 0xEE, sizeof(buf));
    /* Idle: zeros, the payload only (TinyUSB writes the ID in front). */
    assert(td_usb_hid_gate_get(&g, true, TD_HID_ID_KEYBOARD, buf, sizeof(buf)) == 8);
    for (int i = 0; i < 8; i++) { assert(buf[i] == 0); }
    assert(buf[8] == 0xEE);
    assert(td_usb_hid_gate_get(&g, true, TD_HID_ID_MOUSE, buf, sizeof(buf)) == 4);
    assert(td_usb_hid_gate_get(&g, true, 0, buf, sizeof(buf)) == 0);  /* no ID 0 in report protocol */
    assert(td_usb_hid_gate_get(&g, true, 3, buf, sizeof(buf)) == 0);
    assert(td_usb_hid_gate_get(&g, false, TD_HID_ID_MOUSE, buf, sizeof(buf)) == 0);  /* the mouse has no output */
    /* What was last sent. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, MOVE, sizeof(MOVE)) == ESP_OK);
    assert(td_usb_hid_gate_get(&g, true, 1, buf, sizeof(buf)) == 8 && buf[2] == 0);  /* queued is not sent */
    expect(&g, false, KEY_A, sizeof(KEY_A));
    expect(&g, false, MOVE, sizeof(MOVE));
    assert(td_usb_hid_gate_get(&g, true, 1, buf, sizeof(buf)) == 8 && !memcmp(buf, &KEY_A[1], 8));
    assert(td_usb_hid_gate_get(&g, true, 2, buf, sizeof(buf)) == 4);
    assert(buf[0] == 0x01 && buf[1] == 0 && buf[2] == 0 && buf[3] == 0);  /* buttons; relative axes 0 */
    assert(td_usb_hid_gate_get(&g, true, 1, buf, 3) == 3 && !memcmp(buf, &KEY_A[1], 3));  /* a shorter request */
    /* Boot protocol: the keyboard is ID 0 too. */
    assert(td_usb_hid_gate_take(&g, true, buf) == 0 && g.boot);
    assert(td_usb_hid_gate_get(&g, true, 0, buf, sizeof(buf)) == 8 && !memcmp(buf, &KEY_A[1], 8));
    /* LEDs: output ID 1 (or 0 in boot protocol), five bits; others refused and nothing kept. */
    uint8_t leds = 0xFF;
    assert(td_usb_hid_gate_set(&g, 0, &leds, 1) && g.leds == 0x1F);
    leds = 0x02;
    assert(td_usb_hid_gate_set(&g, 1, &leds, 1) && g.leds == 0x02);
    assert(!td_usb_hid_gate_set(&g, 2, &leds, 1) && !td_usb_hid_gate_set(&g, 1, &leds, 0) && g.leds == 0x02);
    assert(td_usb_hid_gate_get(&g, false, 1, buf, sizeof(buf)) == 1 && buf[0] == 0x02);
    assert(td_usb_hid_gate_get(&g, false, 0, buf, sizeof(buf)) == 1 && buf[0] == 0x02);
    assert(td_usb_hid_gate_take(&g, false, buf) == 0 && !g.boot);
    leds = 0x04;
    assert(!td_usb_hid_gate_set(&g, 0, &leds, 1) && td_usb_hid_gate_get(&g, false, 0, buf, sizeof(buf)) == 0);
    /* After a stop, the releases sent make the state idle again. */
    td_usb_hid_gate_stop(&g, TD_HID_STOP_COMMAND);
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    expect(&g, false, STILL, sizeof(STILL));
    assert(td_usb_hid_gate_get(&g, true, 1, buf, sizeof(buf)) == 8 && buf[0] == 0 && buf[2] == 0);
    assert(td_usb_hid_gate_get(&g, true, 2, buf, sizeof(buf)) == 4 && buf[0] == 0);
    puts("PASS HID GET/SET_REPORT: last sent keyboard and mouse buttons (axes 0), zeros when idle, ID 0 only in boot, "
         "LEDs by output report");
}

static void test_finished(void)
{
    td_usb_hid_gate_t g;
    td_usb_hid_gate_init(&g);
    uint8_t out[TD_HID_REPORT_MAX];
    /* FINISHED keeps what the activation queued: all of it, then the releases; nothing dropped; the gate closed. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_UP, sizeof(KEY_UP)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, MOVE, sizeof(MOVE)) == ESP_OK);
    td_usb_hid_gate_stop(&g, TD_HID_STOP_FINISHED);
    assert(!g.open && g.last_stop == TD_HID_STOP_FINISHED && !g.dropped);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_ERR_INVALID_STATE);  /* closed to new keys */
    expect(&g, false, KEY_A, sizeof(KEY_A));
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    expect(&g, false, MOVE, sizeof(MOVE));
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    expect(&g, false, STILL, sizeof(STILL));
    assert(next(&g, false, out) == 0 && !g.dropped);
    /* A full queue at FINISHED still gets both releases behind it. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    uint8_t r[TD_USB_HID_QUEUE_MAX][TD_HID_KEYBOARD_LEN];
    for (unsigned i = 0; i < TD_USB_HID_QUEUE_MAX; i++) {
        memcpy(r[i], KEY_A, sizeof(KEY_A));
        r[i][4] = (uint8_t)(10 + i);
        assert(td_usb_hid_gate_submit(&g, r[i], sizeof(r[i])) == ESP_OK);
    }
    td_usb_hid_gate_stop(&g, TD_HID_STOP_FINISHED);
    assert(g.count == TD_USB_HID_RING && td_usb_hid_gate_submit(&g, KEY_UP, sizeof(KEY_UP)) == ESP_ERR_TIMEOUT);
    /* Another activation before the host took any of it: nothing fits, and its FINISHED adds no second releases. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_ERR_TIMEOUT);
    expect(&g, false, r[0], sizeof(r[0]));  /* one taken: still more than the submit limit queued */
    td_usb_hid_gate_stop(&g, TD_HID_STOP_FINISHED);
    assert(g.count == TD_USB_HID_RING - 1);
    for (unsigned i = 1; i < TD_USB_HID_QUEUE_MAX; i++) { expect(&g, false, r[i], sizeof(r[i])); }
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    expect(&g, false, STILL, sizeof(STILL));
    assert(next(&g, false, out) == 0 && !g.dropped);
    /* FINISHED between take and the stack's acceptance: the taken report is dequeued once, never sent twice. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_take(&g, false, out) == 9);
    td_usb_hid_gate_stop(&g, TD_HID_STOP_FINISHED);
    td_usb_hid_gate_sent(&g);
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    expect(&g, false, STILL, sizeof(STILL));
    assert(next(&g, false, out) == 0);
    /* BUTTON and COMMAND after queued reports: only the releases. */
    const td_hid_stop_t drops[] = {TD_HID_STOP_BUTTON, TD_HID_STOP_COMMAND};
    for (unsigned i = 0; i < 2; i++) {
        uint32_t dropped = g.dropped;
        assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
        assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
        assert(td_usb_hid_gate_submit(&g, KEY_UP, sizeof(KEY_UP)) == ESP_OK);
        td_usb_hid_gate_stop(&g, drops[i]);
        assert(g.dropped == dropped + 1 && g.last_stop == drops[i]);
        expect(&g, false, KEY_UP, sizeof(KEY_UP));
        expect(&g, false, STILL, sizeof(STILL));
        assert(next(&g, false, out) == 0);
    }
    puts("PASS HID FINISHED: queued reports sent, then the releases, nothing dropped, also behind a full queue and "
         "without a second set; later non-zero refused; BUTTON and COMMAND send only the releases");
}

static void test_nonzero(void)
{
    td_usb_hid_gate_t g;
    td_usb_hid_gate_init(&g);
    uint8_t out[TD_HID_REPORT_MAX];
    /* Never activated: mounts and stops send only releases, in both protocols. */
    for (unsigned i = 0; i < 20; i++) {
        td_usb_hid_gate_mount(&g);
        td_usb_hid_gate_stop(&g, i % 2 ? TD_HID_STOP_COMMAND : TD_HID_STOP_FINISHED);
        while (next(&g, i % 3 == 0, out)) {}
    }
    td_usb_hid_status_t st;
    td_usb_hid_gate_status(&g, &st);
    assert(st.sent >= 20 && st.nonzero == 0);
    /* One key press handed to the host: exactly 1. A held boot mouse report is not handed over. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, MOVE, sizeof(MOVE)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_UP, sizeof(KEY_UP)) == ESP_OK);
    while (next(&g, true, out)) {}
    td_usb_hid_gate_stop(&g, TD_HID_STOP_FINISHED);
    while (next(&g, false, out)) {}
    td_usb_hid_gate_status(&g, &st);
    assert(st.nonzero == 1 && st.held == 1);
    puts("PASS HID nonzero: 0 after 20 mounts and stops, exactly 1 after one key press");
}

static void test_receiver(void)
{
    td_usb_hid_gate_t g;
    td_usb_hid_gate_init(&g);
    uint8_t out[TD_HID_REPORT_MAX];
    td_usb_hid_status_t st;
    /* Open for RECEIVER: exclusive against PHONE, USB and RECEIVER. */
    assert(!td_usb_hid_gate_cdc(&g, 5, true));
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_RECEIVER) == ESP_OK && g.session == 0);
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_ERR_INVALID_STATE);
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_USB) == ESP_ERR_INVALID_STATE);
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_RECEIVER) == ESP_ERR_INVALID_STATE);
    td_usb_hid_gate_status(&g, &st);
    assert(st.open && st.source == TD_HID_SRC_RECEIVER);
    /* Report protocol: keyboard and mouse go through. */
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, MOVE, sizeof(MOVE)) == ESP_OK);
    expect(&g, false, KEY_A, sizeof(KEY_A));
    expect(&g, false, MOVE, sizeof(MOVE));
    /* Boot protocol: keyboard goes without ID, mouse is withheld and counted. */
    assert(td_usb_hid_gate_submit(&g, MOVE, sizeof(MOVE)) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    expect(&g, true, &KEY_A[1], TD_HID_BOOT_KEYBOARD_LEN);
    assert(g.held == 1 && next(&g, true, out) == 0);
    /* CDC drop or session advance does NOT stop RECEIVER. */
    assert(!td_usb_hid_gate_cdc(&g, 5, false) && !td_usb_hid_gate_cdc(&g, 6, true) && g.open);
    /* Mount stops RECEIVER with TD_HID_STOP_USB, queues releases and zeroes LEDs. */
    uint8_t leds = 0x05;
    assert(td_usb_hid_gate_set(&g, 1, &leds, 1) && g.leds == 0x05);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    td_usb_hid_gate_mount(&g);
    assert(!g.open && g.source == TD_HID_SRC_NONE && g.last_stop == TD_HID_STOP_USB && g.leds == 0);
    expect(&g, false, KEY_UP, sizeof(KEY_UP));
    expect(&g, false, STILL, sizeof(STILL));
    assert(next(&g, false, out) == 0);
    /* BUTTON and COMMAND stops close RECEIVER and queue releases. */
    const td_hid_stop_t reasons[] = {TD_HID_STOP_BUTTON, TD_HID_STOP_COMMAND};
    for (unsigned i = 0; i < 2; i++) {
        assert(td_usb_hid_gate_open(&g, TD_HID_SRC_RECEIVER) == ESP_OK);
        assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
        td_usb_hid_gate_stop(&g, reasons[i]);
        assert(!g.open && g.last_stop == reasons[i]);
        expect(&g, false, KEY_UP, sizeof(KEY_UP));
        expect(&g, false, STILL, sizeof(STILL));
        assert(next(&g, false, out) == 0);
    }
    puts("PASS HID receiver gate: open, exclusive, report/boot mouse held, CDC-independent, mount/button/command stops");
}

static void test_idle_rate(void)
{
    td_usb_hid_gate_t g;
    td_usb_hid_gate_init(&g);
    uint8_t out[TD_HID_REPORT_MAX];

    /* idle_rate == 0 (indefinite): never resends, even when open after long elapsed time. */
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_gate_submit(&g, KEY_A, sizeof(KEY_A)) == ESP_OK);
    assert(td_usb_hid_gate_take(&g, false, out) == sizeof(KEY_A));
    td_usb_hid_gate_sent_at(&g, 1000U);
    assert(td_usb_hid_gate_take_idle(&g, false, 100000U, out) == 0U);

    /* idle_rate = 10 -> 40 ms: silent before 40 ms, resends last keyboard report at >= 40 ms (report & boot). */
    td_usb_hid_gate_set_idle(&g, 10U, 1000U);
    assert(g.idle_rate == 10U);
    assert(td_usb_hid_gate_take_idle(&g, false, 1039U, out) == 0U);
    assert(td_usb_hid_gate_take_idle(&g, false, 1040U, out) == sizeof(KEY_A) && !memcmp(out, KEY_A, sizeof(KEY_A)));
    td_usb_hid_gate_sent_at(&g, 1040U);
    assert(td_usb_hid_gate_take_idle(&g, false, 1079U, out) == 0U);
    /* Boot protocol idle resend: 8-byte payload without ID. */
    assert(td_usb_hid_gate_take_idle(&g, true, 1080U, out) == TD_HID_BOOT_KEYBOARD_LEN &&
           !memcmp(out, &KEY_A[1], TD_HID_BOOT_KEYBOARD_LEN));
    td_usb_hid_gate_sent_at(&g, 1080U);
    /* Wrap-around across UINT32_MAX works cleanly. */
    td_usb_hid_gate_set_idle(&g, 5U, 0xFFFFFFF0U);  /* 20 ms */
    assert(td_usb_hid_gate_take_idle(&g, false, 0x00000003U, out) == 0U);
    assert(td_usb_hid_gate_take_idle(&g, false, 0x00000004U, out) == sizeof(KEY_A));
    td_usb_hid_gate_sent_at(&g, 0x00000004U);

    /* Never resends while queued reports are pending. */
    assert(td_usb_hid_gate_submit(&g, KEY_UP, sizeof(KEY_UP)) == ESP_OK);
    assert(td_usb_hid_gate_take_idle(&g, false, 0x00001000U, out) == 0U);
    assert(td_usb_hid_gate_take(&g, false, out) == sizeof(KEY_UP));
    td_usb_hid_gate_sent_at(&g, 0x00001000U);

    /* Never resends when gate is closed (!g.open), preserving strict idle silence. */
    td_usb_hid_gate_stop(&g, TD_HID_STOP_COMMAND);
    while (next(&g, false, out)) {}
    uint32_t sent_before = g.sent, nonzero_before = g.nonzero;
    assert(!g.open && g.idle_rate == 5U);
    assert(td_usb_hid_gate_take_idle(&g, false, 0x00010000U, out) == 0U);
    assert(g.sent == sent_before && g.nonzero == nonzero_before);

    /* Mount resets idle_rate back to 0 (indefinite). */
    td_usb_hid_gate_mount(&g);
    assert(g.idle_rate == 0U);
    while (next(&g, false, out)) {}
    assert(td_usb_hid_gate_open(&g, TD_HID_SRC_PHONE) == ESP_OK);
    assert(td_usb_hid_gate_take_idle(&g, false, 0x00020000U, out) == 0U);
    puts("PASS HID SET_IDLE: 0 indefinite, >0 repeats keyboard at rate*4ms (report/boot/wrap), silent when closed, reset on mount");
}

int main(void)
{
    test_gate();
    test_protocols();
    test_stop_and_queue();
    test_finished();
    test_nonzero();
    test_cdc_and_mount();
    test_reports();
    test_receiver();
    test_idle_rate();
    const unsigned eps[] = {TD_EP_CDC_NOTIFY, TD_EP_CDC_OUT, TD_EP_CDC_IN,
                            TD_EP_MSC_OUT, TD_EP_MSC_IN, TD_EP_HID_IN};
    for (size_t i = 0; i < sizeof(eps) / sizeof(eps[0]); i++) {
        assert((eps[i] & 15) > 0 && (eps[i] & 15) <= 4);
        for (size_t j = i + 1; j < sizeof(eps) / sizeof(eps[0]); j++) { assert(eps[i] != eps[j]); }
    }
    puts("HID gate and endpoint tests passed");
    return 0;
}
