/* Standard HOGP 1.0 / HIDS 1.0 / HID 1.11 client core: a general HID 1.11 Report Map parser for BLE HID keyboards
 * and mice, report payload decoder, LED output report packer, and multi-slot state mixer with authentication gating.
 * Pure C11 (standard headers and td_hid.h only), no malloc and no static mutable state: the same file builds on the
 * host, in firmware, and in tools/sim_dongle.
 *
 * References:
 *   - USB Device Class Definition for Human Interface Devices (HID) Version 1.11 (§5.8, §6.2.2, Appendix B.1/B.2)
 *   - Bluetooth HID Service (HIDS) Specification 1.0 (§3.3.3.1 Report Reference descriptor 0x2908)
 *   - Bluetooth HID over GATT Profile (HOGP) Specification 1.0 (§4.10 Report characteristic 0x2A4D carries report
 *     payload without a leading Report ID byte; Report ID is carried in 0x2908)
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "td_hid.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TD_HOGP_MAP_MAX       1024U  /* max raw Report Map size, bytes */
#define TD_HOGP_REPORTS_MAX   8U     /* max distinct keyboard/mouse Input report entries per device */
#define TD_HOGP_FIELDS_MAX    24U    /* max extracted keyboard/mouse/LED fields per device */
#define TD_HOGP_SLOTS         2U     /* max simultaneous BLE HID devices */
#define TD_HOGP_MOUSE_OUT_MAX 16U    /* caller-provided report buffer hint for mouse splits */

/* Device / per-report capability flags. */
#define TD_HOGP_CAP_KBD       0x01U
#define TD_HOGP_CAP_MOUSE     0x02U
#define TD_HOGP_CAP_LED       0x04U

typedef enum {
    TD_HOGP_F_MODS = 1,      /* Usage Page 0x07, Input Variable, size 1, usages in 0xE0..0xE7 */
    TD_HOGP_F_KEYS_ARRAY,    /* Usage Page 0x07, Input Array, size 8, count >= 1 (6KRO/NKRO array) */
    TD_HOGP_F_KEYS_BITMAP,   /* Usage Page 0x07, Input Variable, size 1, NKRO key bitmap */
    TD_HOGP_F_BUTTONS,       /* Usage Page 0x09, Input Variable, size 1, usages 1..8 */
    TD_HOGP_F_REL_X,         /* Usage Page 0x01, Input Variable Relative, usage 0x30, size 1..16 */
    TD_HOGP_F_REL_Y,         /* Usage Page 0x01, Input Variable Relative, usage 0x31, size 1..16 */
    TD_HOGP_F_REL_WHEEL,     /* Usage Page 0x01, Input Variable Relative, usage 0x38, size 1..16 */
    TD_HOGP_F_LED            /* Usage Page 0x08, Output Variable, size 1, usages 1..5 */
} td_hogp_field_kind_t;

/* One extracted Input or Output field (10 bytes). */
typedef struct {
    uint16_t bit_offset;  /* bit offset from start of GATT report payload (no Report ID prefix) */
    uint16_t umin;        /* first usage for range/bitmap/buttons/mods/LEDs */
    uint16_t count;       /* number of elements in this field */
    uint8_t report_id;    /* 0 if descriptor has no Report IDs */
    uint8_t kind;         /* td_hogp_field_kind_t */
    uint8_t bit_size;     /* bits per element (1..16) */
    bool is_signed;       /* true when Logical Minimum < 0 (HID 1.11 §5.8) */
} td_hogp_field_t;

/* Compact parsed HID Report Map (264 bytes; 2 slots fit well under 1 KiB). */
typedef struct {
    td_hogp_field_t fields[TD_HOGP_FIELDS_MAX];
    uint16_t led_report_bytes;                      /* Output report byte count for packing host LEDs */
    uint8_t input_report_ids[TD_HOGP_REPORTS_MAX];  /* distinct Input report IDs with kbd or mouse fields */
    uint8_t input_report_caps[TD_HOGP_REPORTS_MAX]; /* TD_HOGP_CAP_KBD / TD_HOGP_CAP_MOUSE per entry */
    uint8_t input_report_count;
    uint8_t field_count;
    uint8_t caps;           /* TD_HOGP_CAP_* */
    uint8_t led_report_id;  /* Output report ID for LEDs (0 when !uses_report_ids) */
    bool uses_report_ids;   /* true if descriptor declares any Report ID item */
} td_hogp_map_t;

/* Decoded keyboard and/or mouse event from one BLE HID Input report. */
typedef struct {
    bool has_kbd;
    bool kbd_rollover;        /* ErrorRollOver (0x01) in key array with no valid keys: preserve held keys */
    td_hid_kbd_t kbd;
    bool has_mouse;
    uint8_t buttons;
    int32_t dx;
    int32_t dy;
    int32_t wheel;
} td_hogp_event_t;

/* Multi-slot input merger and authentication gate for up to TD_HOGP_SLOTS concurrent BLE HID devices. */
typedef struct {
    bool slot_active[TD_HOGP_SLOTS];
    td_hid_kbd_t slot_kbd[TD_HOGP_SLOTS];
    uint8_t slot_buttons[TD_HOGP_SLOTS];
    td_hid_kbd_t out_kbd;     /* last emitted merged keyboard state */
    uint8_t out_buttons;      /* last emitted merged mouse buttons */
    uint32_t kbd_blocked;     /* keyboard events dropped because !authenticated */
} td_hogp_mixer_t;

/* ---- Report Map parsing & Boot constructors ---- */

/* Parses a raw HID 1.11 Report Map into *out. Always zeroes *out first; returns true iff the descriptor is
 * well-formed (balanced collections and Push/Pop, valid items, no overflow, 0 < len <= TD_HOGP_MAP_MAX) and
 * contains at least one keyboard or mouse Input field. Leaves *out zeroed on false. */
bool td_hogp_parse_map(const uint8_t *raw, size_t len, td_hogp_map_t *out);

/* Populates *out with the standard Boot Keyboard layout (HID 1.11 Appendix B.1: 8-byte Input, 5-bit LED Output,
 * report_id 0) so Boot-protocol devices go through the same td_hogp_decode() / td_hogp_pack_leds() path. */
void td_hogp_map_boot_kbd(td_hogp_map_t *out);

/* Populates *out with the standard Boot Mouse layout (HID 1.11 Appendix B.2: 3-byte Input, 3 buttons + int8 X/Y,
 * report_id 0). */
void td_hogp_map_boot_mouse(td_hogp_map_t *out);

/* Returns true if *m subscribes to Input reports with report_id (0 when !m->uses_report_ids). Sets *caps_out
 * (may be NULL) to the TD_HOGP_CAP_KBD / TD_HOGP_CAP_MOUSE bits for that report ID (0 on false). */
bool td_hogp_map_has_input(const td_hogp_map_t *m, uint8_t report_id, uint8_t *caps_out);

/* ---- Report decoding & LED packing ---- */

/* Decodes a GATT 0x2A4D Input report payload (WITHOUT leading Report ID byte per HOGP 1.0 §4.10; report_id comes
 * from the 0x2908 Report Reference descriptor, or 0 when !map->uses_report_ids). Always zeroes *out first.
 * Returns true if at least one keyboard or mouse field matched report_id. Short payloads are read safely without
 * out-of-bounds access. */
bool td_hogp_decode(const td_hogp_map_t *map, uint8_t report_id, const uint8_t *payload, size_t len,
                    td_hogp_event_t *out);

/* Packs the 5-bit USB keyboard_leds bitmask (Num, Caps, Scroll, Compose, Kana) into out[cap] as a GATT 0x2A4D
 * Output report payload (no Report ID prefix). Returns map->led_report_bytes on success, or 0 if the map has no
 * LED Output field or cap is too small. */
size_t td_hogp_pack_leds(const td_hogp_map_t *map, uint8_t usb_leds, uint8_t *out, size_t cap);

/* ---- Multi-slot mixer & security filter ---- */

/* Resets all slots, emitted state and counters. */
void td_hogp_mixer_init(td_hogp_mixer_t *mx);

/* Feeds one decoded event from slot (0..TD_HOGP_SLOTS-1) into the mixer and writes 0..cap USB HID reports into out.
 * Keyboard events from an unauthenticated link (!authenticated) are dropped (mx->kbd_blocked increments); mouse
 * events are still accepted. Mouse deltas exceeding TD_HID_STEP_MAX are split via td_hid_mouse_split(). */
size_t td_hogp_mixer_input(td_hogp_mixer_t *mx, unsigned slot, bool authenticated, const td_hogp_event_t *ev,
                           td_hid_report_t *out, size_t cap);

/* Releases all keys and buttons held by slot alone, emitting only the changed merged keyboard and/or mouse report(s)
 * without disturbing other active slots. */
size_t td_hogp_mixer_release_slot(td_hogp_mixer_t *mx, unsigned slot, td_hid_report_t *out, size_t cap);

/* Clears every slot and emits all-released report(s) for any currently held keyboard keys and/or mouse buttons. */
size_t td_hogp_mixer_release_all(td_hogp_mixer_t *mx, td_hid_report_t *out, size_t cap);

#ifdef __cplusplus
}
#endif
