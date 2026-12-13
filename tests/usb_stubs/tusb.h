#pragma once
/* The parts of TinyUSB 0.21 that td_usb.c uses, with the same names and layouts, for host tests. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef enum {
    HID_REPORT_TYPE_INVALID = 0, HID_REPORT_TYPE_INPUT, HID_REPORT_TYPE_OUTPUT, HID_REPORT_TYPE_FEATURE
} hid_report_type_t;
enum { HID_PROTOCOL_BOOT = 0, HID_PROTOCOL_REPORT = 1 };
#define TUSB_ROLE_DEVICE 1
#define TUSB_SPEED_FULL 1
#define CFG_TUSB_MEM_ALIGN __attribute__((aligned(4)))
enum { TUD_CFGID_INVALID = 0, TUD_CFGID_DWC2 = 100 };
typedef struct {
    uint16_t bm_double_buffered;
    bool vbus_sensing;
} tud_configure_dwc2_t;
typedef union {
    tud_configure_dwc2_t dwc2;
} tud_configure_param_t;
bool tud_configure(uint8_t rhport, uint32_t cfg_id, const void *cfg_param);
typedef struct { int role; int speed; } tusb_rhport_init_t;
bool tusb_rhport_init(uint8_t rhport, const tusb_rhport_init_t *init);
bool tusb_deinit(uint8_t rhport);
void tud_task_ext(uint32_t timeout_ms, bool in_isr);
bool tud_disconnect(void);
bool tud_connect(void);

/* descriptors, requests, transfers */
enum { TUSB_DIR_OUT = 0, TUSB_DIR_IN = 1 };
enum { TUSB_CLASS_MSC = 0x08 };
enum { TUSB_XFER_CONTROL = 0, TUSB_XFER_ISOCHRONOUS, TUSB_XFER_BULK, TUSB_XFER_INTERRUPT };
enum { TUSB_REQ_TYPE_STANDARD = 0, TUSB_REQ_TYPE_CLASS, TUSB_REQ_TYPE_VENDOR };
enum { TUSB_REQ_RCPT_DEVICE = 0, TUSB_REQ_RCPT_INTERFACE, TUSB_REQ_RCPT_ENDPOINT };
enum { TUSB_REQ_GET_STATUS = 0, TUSB_REQ_CLEAR_FEATURE = 1, TUSB_REQ_SET_FEATURE = 3 };
enum { TUSB_REQ_FEATURE_EDPT_HALT = 0 };
enum { CONTROL_STAGE_IDLE, CONTROL_STAGE_SETUP, CONTROL_STAGE_DATA, CONTROL_STAGE_ACK };
typedef enum { XFER_RESULT_SUCCESS, XFER_RESULT_FAILED, XFER_RESULT_STALLED, XFER_RESULT_TIMEOUT } xfer_result_t;
typedef struct __attribute__((packed)) {
    uint8_t bLength, bDescriptorType, bInterfaceNumber, bAlternateSetting, bNumEndpoints;
    uint8_t bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, iInterface;
} tusb_desc_interface_t;
typedef struct __attribute__((packed)) {
    uint8_t bLength, bDescriptorType, bEndpointAddress, bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t bInterval;
} tusb_desc_endpoint_t;
typedef struct __attribute__((packed)) {
    union {
        struct __attribute__((packed)) { uint8_t recipient : 5; uint8_t type : 2; uint8_t direction : 1; }
            bmRequestType_bit;
        uint8_t bmRequestType;
    };
    uint8_t bRequest;
    uint16_t wValue, wIndex, wLength;
} tusb_control_request_t;
static inline const uint8_t *tu_desc_next(const void *desc) { const uint8_t *d = desc; return d + d[0]; }
static inline uint8_t tu_u16_low(uint16_t v) { return (uint8_t)v; }
bool tud_control_status(uint8_t rhport, const tusb_control_request_t *request);
bool tud_control_xfer(uint8_t rhport, const tusb_control_request_t *request, void *buffer, uint16_t len);

uint32_t tud_cdc_available(void);
uint32_t tud_cdc_read(void *buffer, uint32_t size);
bool tud_cdc_connected(void);
uint32_t tud_cdc_write_available(void);
uint32_t tud_cdc_write_str(const char *text);
uint32_t tud_cdc_write_flush(void);
void tud_cdc_read_flush(void);
bool tud_cdc_write_clear(void);
bool tud_hid_ready(void);
bool tud_hid_report(uint8_t id, const void *report, uint16_t size);
uint8_t tud_hid_get_protocol(void);
