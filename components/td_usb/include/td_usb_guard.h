#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "td_hid.h"
#include "td_usb_hid.h"

/* The HID gate and report queue of td_usb_hid.h, without locks or USB: td_usb_hid.c runs every call below inside its
 * critical section (so a stop from the GPIO0 ISR never splits one), the host tests call them directly. A zeroed
 * struct (or td_usb_hid_gate_init()) is closed, empty and never stopped.
 *
 * Reports. The queue holds report-protocol bytes: the report ID, then the payload (HID 1.11 5.6: once a descriptor
 * declares report IDs, every report starts with its ID). td_hid's report descriptor declares two input reports, the
 * keyboard (ID 1, the boot layout of HID 1.11 appendix B.1) and the mouse (ID 2). Only the keyboard has a boot form:
 * the same payload without the ID (HID 1.11 7.2.6, appendix B). An all-zero payload releases every key and button. */
#define TD_USB_HID_KINDS 2U  /* input reports: the keyboard, the mouse (the kind table in td_usb_guard.c) */
/* Ring slots: TD_USB_HID_QUEUE_MAX for submits, and room for a stop's releases behind a full queue it keeps. */
#define TD_USB_HID_RING (TD_USB_HID_QUEUE_MAX + TD_USB_HID_KINDS)

typedef struct {
    uint8_t len;                       /* report-protocol bytes, ID first */
    uint8_t bytes[TD_HID_REPORT_MAX];
} td_usb_hid_slot_t;

typedef struct {
    td_usb_hid_slot_t slot[TD_USB_HID_RING];  /* a ring of count reports from head */
    uint8_t head, count;
    bool open;
    td_hid_source_t source;
    uint32_t session;                  /* TD_HID_SRC_USB: the CDC session that opened the gate */
    uint32_t cdc_session;              /* the CDC session as the USB task last saw it */
    td_hid_stop_t last_stop;
    uint32_t sent, nonzero, held, refused, dropped;
    uint32_t flushes;                  /* every stop that drops advances it: a head taken before is not dequeued */
    uint32_t taken_at;                 /* flushes when take() gave the head out */
    bool taken;                        /* take() gave the head out and sent() has not dequeued it */
    bool taken_nonzero;                /* its payload is not all zero */
    bool taken_idle;                   /* take_idle() gave a keyboard idle repeat (not queued) */
    bool taken_kbd;                    /* taken report is the keyboard (kind 0) */
    bool boot;                         /* the host's protocol is boot, as the USB task last saw it */
    uint8_t idle_rate;                 /* SET_IDLE rate in 4 ms units; 0 = indefinite (HID 1.11 7.2.4) */
    uint32_t last_kbd_sent_ms;         /* ms timestamp of last keyboard send or SET_IDLE */
    uint8_t last[TD_USB_HID_KINDS][TD_HID_REPORT_MAX - 1U];  /* per kind, the payload last handed to the host */
    uint8_t leds;                      /* the keyboard's output report (LEDs), as the host last set it */
} td_usb_hid_gate_t;

void td_usb_hid_gate_init(td_usb_hid_gate_t *g);
/* td_usb_hid_open(). A TD_HID_SRC_USB activation is bound to the CDC session the USB task last reported. */
esp_err_t td_usb_hid_gate_open(td_usb_hid_gate_t *g, td_hid_source_t source);
/* td_usb_hid_stop(). Closes the gate; records why only when an activation ends (the gate was open). The reason decides
 * the queue (the stop table in td_usb_guard.c): TD_HID_STOP_FINISHED keeps it, every other reason drops it, counting
 * as dropped the reports that were not all zero (a release it drops is queued again). Then the releases, in kind
 * order, unless a kept queue already ends with them (more than TD_USB_HID_QUEUE_MAX queued: only a stop's releases
 * get past the submit limit, and nothing was queued after them). Safe from the GPIO0 ISR (in IRAM in the firmware). */
void td_usb_hid_gate_stop(td_usb_hid_gate_t *g, td_hid_stop_t why);
/* A new USB configuration (tud_mount_cb): the host starts over. A stop (TD_HID_STOP_USB), report protocol (HID 1.11
 * 7.2.6: report protocol after a reset), nothing sent yet and the LEDs off. */
void td_usb_hid_gate_mount(td_usb_hid_gate_t *g);
/* The CDC session as the USB task sees it: stops (TD_HID_STOP_USB) a USB-source activation whose session ended (DTR
 * dropped, or the session counter moved on). True when it stopped. */
bool td_usb_hid_gate_cdc(td_usb_hid_gate_t *g, uint32_t session, bool connected);
/* td_usb_hid_submit(). */
esp_err_t td_usb_hid_gate_submit(td_usb_hid_gate_t *g, const uint8_t *report, size_t len);
/* The next report, formatted for the protocol into out: report protocol as queued (ID first); boot protocol, its boot
 * form (the keyboard without its ID). A report with no boot form is dequeued in boot protocol: withheld and counted as
 * held when not all zero, skipped uncounted when all zero. The report given out stays queued until sent(), so a send
 * the stack refuses is offered again. Returns the byte count, 0 when nothing is left to send. */
size_t td_usb_hid_gate_take(td_usb_hid_gate_t *g, bool boot, uint8_t out[TD_HID_REPORT_MAX]);
/* The stack accepted what take() gave (tud_hid_report returned true): counts it as sent (and as nonzero when its
 * payload was not all zero), dequeues it and keeps it as the state GET_REPORT answers with, unless a stop that drops
 * came in between (then the queue holds the releases, kept). */
void td_usb_hid_gate_sent(td_usb_hid_gate_t *g);
/* Same as td_usb_hid_gate_sent(), also recording now_ms for the HID 1.11 7.2.4 SET_IDLE repeat timer. */
void td_usb_hid_gate_sent_at(td_usb_hid_gate_t *g, uint32_t now_ms);
/* SET_IDLE (HID 1.11 7.2.4): idle_rate in 4 ms units (0 = indefinite). Resets the idle timer to now_ms. */
void td_usb_hid_gate_set_idle(td_usb_hid_gate_t *g, uint8_t idle_rate, uint32_t now_ms);
/* When the queue is empty, the gate is open, idle_rate > 0 and idle_rate * 4 ms have elapsed since last_kbd_sent_ms,
 * formats the last keyboard report into out (boot or report protocol) and returns its byte count; 0 otherwise. */
size_t td_usb_hid_gate_take_idle(td_usb_hid_gate_t *g, bool boot, uint32_t now_ms, uint8_t out[TD_HID_REPORT_MAX]);
/* GET_REPORT (HID 1.11 7.2.1), the payload only into buf[size]: TinyUSB 0.21 (hidd_control_xfer_cb) writes the ID byte
 * in front itself when wValue names one. Input: the keyboard (ID 1, or ID 0 in boot protocol) as last sent; the mouse
 * (ID 2) with its buttons as last sent and the relative axes 0. Output: the LEDs (ID 1, or ID 0 in boot protocol).
 * A host asking for fewer bytes gets the start (USB 2.0 9.3.5). 0: no such report. */
uint16_t td_usb_hid_gate_get(const td_usb_hid_gate_t *g, bool input, uint8_t id, uint8_t *buf, uint16_t size);
/* SET_REPORT Output, the payload only (TinyUSB strips a leading ID equal to wValue's): the LEDs, for ID 1, or ID 0 in
 * boot protocol. False (nothing kept) for any other report. */
bool td_usb_hid_gate_set(td_usb_hid_gate_t *g, uint8_t id, const uint8_t *buf, uint16_t size);
void td_usb_hid_gate_status(const td_usb_hid_gate_t *g, td_usb_hid_status_t *out);

// USB identity is for local development only, not an assigned production VID/PID.
#define TD_USB_VID 0x303A
#define TD_USB_PID 0x4010
#define TD_USB_IF_CDC 0
#define TD_USB_IF_CDC_DATA 1
#define TD_USB_IF_MSC 2
#define TD_USB_IF_HID 3
#define TD_USB_IF_COUNT 4
#define TD_EP_CDC_NOTIFY 0x81
#define TD_EP_CDC_OUT 0x02
#define TD_EP_CDC_IN 0x82
#define TD_EP_MSC_OUT 0x03
#define TD_EP_MSC_IN 0x83
#define TD_EP_HID_IN 0x84
