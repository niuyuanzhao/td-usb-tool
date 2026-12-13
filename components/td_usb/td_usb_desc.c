#include "td_usb_guard.h"
#include "td_hid.h"
#include <string.h>
#include "esp_mac.h"
#include "tusb.h"
#include "class/msc/msc.h"  /* the interface constants; the MSC class driver itself is td_usb's own */

enum { STR_LANG, STR_MANUFACTURER, STR_PRODUCT, STR_SERIAL, STR_CDC, STR_MSC, STR_HID };
static const tusb_desc_device_t s_device = {
    .bLength = sizeof(tusb_desc_device_t), .bDescriptorType = TUSB_DESC_DEVICE, .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC, .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD, .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = TD_USB_VID, .idProduct = TD_USB_PID, .bcdDevice = 0x0002,
    .iManufacturer = STR_MANUFACTURER, .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};
/* Identical to TinyUSB's TUD_CDC_DESCRIPTOR except the unused CDC notification interrupt IN endpoint polls every
 * _interval ms (32 ms instead of 1 ms) to avoid 1 kHz host polling overhead alongside MSC traffic. */
#define TD_CDC_DESCRIPTOR(_itfnum, _stridx, _ep_notif, _ep_notif_size, _interval, _epout, _epin, _epsize) \
    8, TUSB_DESC_INTERFACE_ASSOCIATION, _itfnum, 2, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, \
        CDC_COMM_PROTOCOL_NONE, 0, \
    9, TUSB_DESC_INTERFACE, _itfnum, 0, 1, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, \
        CDC_COMM_PROTOCOL_NONE, _stridx, \
    5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_HEADER, U16_TO_U8S_LE(0x0120), \
    5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_CALL_MANAGEMENT, 0, (uint8_t)((_itfnum) + 1), \
    4, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_ABSTRACT_CONTROL_MANAGEMENT, 6, \
    5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_UNION, _itfnum, (uint8_t)((_itfnum) + 1), \
    7, TUSB_DESC_ENDPOINT, _ep_notif, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(_ep_notif_size), _interval, \
    9, TUSB_DESC_INTERFACE, (uint8_t)((_itfnum) + 1), 0, 2, TUSB_CLASS_CDC_DATA, 0, 0, 0, \
    7, TUSB_DESC_ENDPOINT, _epout, TUSB_XFER_BULK, U16_TO_U8S_LE(_epsize), 0, \
    7, TUSB_DESC_ENDPOINT, _epin, TUSB_XFER_BULK, U16_TO_U8S_LE(_epsize), 0

/* The HID interface: one keyboard-and-mouse report descriptor (td_hid_report_descriptor(), shared with the emulator),
 * boot subclass with the keyboard protocol so a BIOS can drive the keyboard in boot protocol (HID 1.11 4.2, 4.3), and
 * one interrupt IN endpoint polled every 10 ms whose packet holds the longest report, the keyboard with its ID. */
#define TOTAL_LENGTH (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_MSC_DESC_LEN + TUD_HID_DESC_LEN)
static const uint8_t s_config[] = {
    TUD_CONFIG_DESCRIPTOR(1, TD_USB_IF_COUNT, 0, TOTAL_LENGTH, 0, 250),
    TD_CDC_DESCRIPTOR(TD_USB_IF_CDC, STR_CDC, TD_EP_CDC_NOTIFY, 8, 32, TD_EP_CDC_OUT, TD_EP_CDC_IN, 64),
    TUD_MSC_DESCRIPTOR(TD_USB_IF_MSC, STR_MSC, TD_EP_MSC_OUT, TD_EP_MSC_IN, 64),
    TUD_HID_DESCRIPTOR(TD_USB_IF_HID, STR_HID, HID_ITF_PROTOCOL_KEYBOARD, TD_HID_REPORT_DESC_LEN, TD_EP_HID_IN,
                       TD_HID_REPORT_MAX, 10),
};
/* TinyUSB's HID buffers (hid_device.c) take one report each: the IN transfer, and the GET_REPORT and SET_REPORT
 * control data, which it bounds by CFG_TUD_HID_EP_BUFSIZE (a longer SET_REPORT is stalled). */
_Static_assert(CFG_TUD_HID_EP_BUFSIZE >= TD_HID_REPORT_MAX, "HID buffers hold the longest report");
_Static_assert(sizeof(s_config) == TOTAL_LENGTH, "USB configuration length");
_Static_assert(TD_USB_IF_COUNT == 4, "CDC uses two interfaces");
_Static_assert((TD_EP_CDC_NOTIFY & 15) != (TD_EP_HID_IN & 15), "IN endpoint uniqueness");
_Static_assert((TD_EP_HID_IN & 15) <= 4, "S3 USB endpoint budget");

const uint8_t *tud_descriptor_device_cb(void) { return (const uint8_t *)&s_device; }
const uint8_t *tud_descriptor_configuration_cb(uint8_t index) { return index == 0 ? s_config : NULL; }
const uint8_t *tud_hid_descriptor_report_cb(uint8_t instance)
{
    return instance == 0 ? td_hid_report_descriptor(NULL) : NULL;
}
const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    (void)langid;
    static uint16_t out[33];
    if (index == STR_LANG) {
        out[0] = (TUSB_DESC_STRING << 8) | 4;
        out[1] = 0x0409;
        return out;
    }
    static const char *const strings[] = {
        "", "Local tools", "T-Dongle USB Tool", "", "Control console", "T-Dongle storage", "T-Dongle keyboard"
    };
    if (index >= sizeof(strings) / sizeof(strings[0])) { return NULL; }
    char serial[13];
    const char *text = strings[index];
    if (index == STR_SERIAL) {
        uint8_t mac[6];
        esp_efuse_mac_get_default(mac);
        const char hex[] = "0123456789ABCDEF";
        for (int i = 0; i < 6; i++) {
            serial[2 * i] = hex[mac[i] >> 4];
            serial[2 * i + 1] = hex[mac[i] & 15];
        }
        serial[12] = 0;
        text = serial;
    }
    size_t n = strlen(text);
    if (n > 32) { n = 32; }
    for (size_t i = 0; i < n; i++) { out[i + 1] = (uint8_t)text[i]; }
    out[0] = (TUSB_DESC_STRING << 8) | (2 * n + 2);
    return out;
}
