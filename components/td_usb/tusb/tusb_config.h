#pragma once
#define CFG_TUSB_OS OPT_OS_FREERTOS
#define CFG_TUSB_DEBUG 0
#define CFG_TUD_ENABLED 1
#define CFG_TUD_MAX_SPEED OPT_MODE_FULL_SPEED
#define CFG_TUD_DWC2_SLAVE_ENABLE 0
#define CFG_TUD_DWC2_DMA_ENABLE 1
#define CFG_TUD_ENDPOINT0_SIZE 64
#define CFG_TUSB_MEM_SECTION
#define CFG_TUSB_MEM_ALIGN __attribute__((aligned(4)))
#define CFG_TUD_CDC 1
#define CFG_TUD_CDC_RX_BUFSIZE 512
#define CFG_TUD_CDC_TX_BUFSIZE 2048
#define CFG_TUD_CDC_EP_BUFSIZE 64
// Mass storage is td_usb's own Bulk-Only class driver (td_bot over td_scsi), registered through
// usbd_app_driver_get_cb; its transfers stay at TD_BOT_CHUNK, below the DWC2 127-packet limit.
#define CFG_TUD_MSC 0
#define CFG_TUD_HID 1
// The longest HID report: the keyboard in report protocol, ID + 8 bytes (TD_HID_REPORT_MAX; td_usb_desc.c checks).
// TinyUSB also bounds GET_REPORT and SET_REPORT control data by it.
#define CFG_TUD_HID_EP_BUFSIZE 9
