/* Between td_usb.c and td_usb_hid.c: the USB task's side of the HID output. USB task (core 0) only, unless noted. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "td_usb.h"

/* tud_mount_cb: a new configuration; stops (TD_HID_STOP_USB) and starts the host state over. */
void td_usb_hid_mount(void);
/* tud_umount_cb: stops (TD_HID_STOP_USB). */
void td_usb_hid_umount(void);
/* Every loop: the CDC session and its DTR, which end a USB-source activation (TD_HID_STOP_USB). */
void td_usb_hid_cdc(uint32_t session, bool connected);
/* Every loop: hands the next report to the endpoint once it is free. */
void td_usb_hid_poll(void);
/* Any task: the HID field of td_usb_status_t (keyboard_leds). */
void td_usb_hid_usb_status(td_usb_status_t *out);
