/* hid_desc: print the HID report descriptor the firmware serves, td_hid_report_descriptor(), as lower-case hex on
 * one line. A host helper linked with components/td_hid/td_hid.c (tools/hid_ref.py builds it under build.nosync), so
 * tools/verify_hid.py compares what macOS read from the dongle with the firmware's own bytes, not with a copy.
 * Exit status: 0 printed, 3 the descriptor's length is not TD_HID_REPORT_DESC_LEN. */
#include <stdio.h>

#include "td_hid.h"

int main(void)
{
    size_t len = 0;
    const uint8_t *desc = td_hid_report_descriptor(&len);
    if (!desc || len != TD_HID_REPORT_DESC_LEN) {
        fprintf(stderr, "hid_desc: descriptor of %lu bytes, want %u\n", (unsigned long)len,
                (unsigned)TD_HID_REPORT_DESC_LEN);
        return 3;
    }
    for (size_t i = 0; i < len; i++) { printf("%02x", desc[i]); }
    printf("\n");
    return 0;
}
