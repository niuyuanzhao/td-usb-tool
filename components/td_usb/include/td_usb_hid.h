/* HID output: the gate, the report queue and the emergency stop. Implemented in td_usb_hid.c (core 0 side) and used by
 * main/ (core 1: commands, the script runner, the live session timer).
 *
 * The gate. Closed at boot, after every stop, and at every USB mount and unmount. A gate is opened for one activation
 * only (one script run, or one live session) by td_usb_hid_open(). While it is closed, every report that is not all
 * zero is refused, so the host sees nothing the firmware did not ask for. An all-zero report is always accepted: it
 * releases keys and buttons, and it is the only thing a stop sends.
 *
 * Stop. td_usb_hid_stop() and td_usb_hid_stop_from_isr() close the gate, then queue an all-released keyboard report
 * and an all-released mouse report, in that order, ahead of anything later. The reason decides what was queued before:
 * TD_HID_STOP_FINISHED keeps it (the activation submitted it while the gate was open, so a script's last keys still
 * reach the host, then the releases); every other reason drops it, and the releases come next. Mount and unmount drop.
 * The check of the gate and the enqueue in td_usb_hid_submit() are one step with respect to a stop: no non-zero report
 * submitted after a stop is ever queued.
 *
 * Protocol. The queue carries report-protocol bytes (report ID first). The USB task sends each one in the host's
 * current protocol (tud_hid_get_protocol()): report protocol as is; boot protocol, the keyboard without its ID (8
 * bytes); a mouse report in boot protocol is withheld (not sent, counted as held), because boot has no mouse. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TD_USB_HID_QUEUE_MAX 8U  /* queued reports; a full queue refuses (ESP_ERR_TIMEOUT), it never drops one */

typedef enum {
    TD_HID_SRC_NONE = 0,
    TD_HID_SRC_PHONE = 1,     /* a bonded BLE session: a script run, or the live keyboard and touchpad */
    TD_HID_SRC_USB = 2,       /* the USB console (the computer page): a script run only */
    TD_HID_SRC_RECEIVER = 3,  /* bonded BLE keyboard/mouse receiver forwarding to USB */
} td_hid_source_t;

typedef enum {
    TD_HID_STOP_NONE = 0,
    TD_HID_STOP_COMMAND,   /* hid stop */
    TD_HID_STOP_FINISHED,  /* the script ran to its end, or the live session was closed; keeps what is queued */
    TD_HID_STOP_LINK,      /* the phone disconnected */
    TD_HID_STOP_USB,       /* the USB device was unmounted or mounted again, or the CDC session that opened it ended */
    TD_HID_STOP_TIMEOUT,   /* the live session was silent for 5 s */
    TD_HID_STOP_BUTTON,    /* the BOOT button was pressed while the gate was open */
    TD_HID_STOP_FAULT,     /* the engine refused or failed */
} td_hid_stop_t;

typedef struct {
    bool open;               /* the gate is open for an activation */
    td_hid_source_t source;  /* who opened it; TD_HID_SRC_NONE while closed */
    td_hid_stop_t last_stop; /* why the last activation ended; TD_HID_STOP_NONE before the first */
    uint32_t sent;           /* reports handed to the host */
    uint32_t nonzero;        /* of those, reports whose payload was not all zero (a key, button or move): stays 0 on
                              * a device that never had an activation, however many mounts and stops (all releases) */
    uint32_t held;           /* mouse reports withheld: the host uses boot protocol */
    uint32_t refused;        /* submits refused: a non-zero report while closed, or a full queue */
    uint32_t dropped;        /* queued non-zero reports discarded by a stop (a release it discards, it queues again) */
    bool boot_protocol;      /* the host's current protocol is boot */
} td_usb_hid_status_t;

/* Opens the gate for one activation. ESP_ERR_INVALID_STATE while another activation holds it. Any task. */
esp_err_t td_usb_hid_open(td_hid_source_t source);

/* Closes the gate and sends the releases. Any task except the GPIO0 ISR. */
void td_usb_hid_stop(td_hid_stop_t why);

/* The same, from the GPIO0 ISR only. */
void td_usb_hid_stop_from_isr(td_hid_stop_t why);

/* True while the gate is open. Any task, any core. */
bool td_usb_hid_is_open(void);

/* Queues one report in report-protocol bytes: report[0] is the report ID (1: keyboard, len 9; 2: mouse, len 5).
 * An all-zero payload is accepted at any time; a non-zero one only while the gate is open. Returns ESP_ERR_INVALID_STATE
 * (gate closed), ESP_ERR_NOT_SUPPORTED (bad ID or length), or ESP_ERR_TIMEOUT (queue full: the caller keeps the report
 * and submits it again; it is never dropped). Core 1. */
esp_err_t td_usb_hid_submit(const uint8_t *report, size_t len);

/* A copy of the counters and the gate state. Any task. */
void td_usb_hid_status(td_usb_hid_status_t *out);

/* The 5-bit host keyboard LED state (SET_REPORT Output; zeroed on mount). Any task. */
uint8_t td_usb_hid_leds(void);

/* Whether the most recent press (BOOT button, GPIO0) stopped the output, decided when that press started; clears it.
 * The main loop calls it when td_board reports a press, and skips the tools-disk toggle for a consumed one. A press
 * that stopped nothing (the gate was closed) leaves it false, so a short stopping press td_board never reported cannot
 * eat the toggle of the next one. Core 1. */
bool td_usb_hid_press_consumed(void);

/* Installs the GPIO0 interrupt on any edge (IRAM handler). The handler decides each press at its start (an edge after
 * 30 ms of a still, released line, td_board's debounce; bounces and releases decide nothing): it stops the output if
 * the gate is open, and records whether it did. td_usb's USB task calls it when it starts, on core 0: main need not
 * call it. Again after success: ESP_OK, no-op. */
esp_err_t td_usb_hid_install_button(void);

#ifdef __cplusplus
}
#endif
