/* HID keyboard and mouse core: the key table, report encodings, a strict DuckyScript 1.0 subset compiler and a
 * clock-injected interpreter. Pure C11 (only the standard headers), no malloc and no static mutable state: the same
 * file builds on the host and in the firmware, every buffer comes from the caller, and two runs never share state.
 *
 * Key table. td_hid.c holds the only key table: printable ASCII (US layout, 0x20..0x7E) to a usage plus a shift
 * flag, and the names (DuckyScript key names and modifier names) to a usage or a modifier bit. Everything else
 * (docs, pages, tests) enumerates it through td_hid_names() and td_hid_ascii(); there is no second list.
 *
 * Reports. Keyboard, boot protocol: 8 bytes (modifiers, 0, six keycodes). Keyboard, report protocol: report ID 1
 * then the same 8 bytes (9 bytes). Mouse, report protocol only: report ID 2, buttons (bits 0-2), dx, dy, wheel as
 * int8 (5 bytes). A mouse report has no boot-protocol form here: td_hid_encode() refuses it (TD_HID_ERR_BOOT).
 *
 * Script language (DuckyScript 1.0 subset). One command per line; lines end in LF, a CR before the LF is dropped.
 * Command and key names are case-sensitive and accepted only in upper case, as DuckyScript writes them ("enter" is
 * refused). Leading spaces and tabs are skipped; words are separated by spaces or tabs.
 *   REM ...            comment: the rest of the line is ignored
 *   DELAY n            wait n ms, 0..60000 (no default delay after it)
 *   DEFAULT_DELAY n    (also DEFAULTDELAY) wait n ms, 0..60000, after each later STRING or key line (default 0)
 *   STRING text        type text: everything after the one space that follows STRING, trailing spaces included;
 *                      every byte must be in the ASCII table (upper case and shifted symbols press SHIFT)
 *   REPEAT n           run the previous STRING, DELAY or key line n more times, 1..100, exactly as it was
 *                      compiled (with the default delay that applied to it); REM, DEFAULT_DELAY and other REPEAT
 *                      lines in between are skipped when looking back
 *   key line           one or more of: a key name (ENTER TAB ESC ESCAPE SPACE BACKSPACE DELETE INSERT HOME END
 *                      PAGEUP PAGEDOWN UP DOWN LEFT RIGHT UPARROW DOWNARROW LEFTARROW RIGHTARROW F1..F12 CAPSLOCK
 *                      PRINTSCREEN MENU APP), a modifier name (GUI WINDOWS CTRL CONTROL ALT SHIFT) or, after the
 *                      first word, one ASCII character with its shift ("GUI r", "CTRL ALT DELETE"). The first word
 *                      must be a name. The whole line is one press of all its keys, then one release. At most six
 *                      distinct non-modifier keys (a repeated key counts once); more is refused.
 * Blank lines are ignored. Parsing is all-or-nothing: the whole script is compiled before anything runs, and any
 * unknown word, bad number, over-long line or script, or limit overrun refuses the whole script with the line number
 * and a detail (at most TD_HID_DETAIL_MAX bytes with the NUL, ASCII only, naming the offending word).
 *
 * Interpreter. A compiled program is an array of operations: press a key set, release all, delay. The stepper takes
 * the current time in ms (the caller's clock; the core never reads one) and returns at most one report per call and
 * the time to call again. Every report (press or release) holds the line for at least TD_HID_POLL_MS. A stop makes
 * the next report the all-released keyboard report and ends the run, from any state. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TD_HID_SCRIPT_MAX 8192U  /* script bytes */
#define TD_HID_LINE_MAX 255U     /* bytes per line, without the LF and a CR before it */
#define TD_HID_OPS_MAX 2048U     /* operations per compiled program (a typed character is two: press, release) */
#define TD_HID_DELAY_MAX 60000U  /* DELAY and DEFAULT_DELAY, ms */
#define TD_HID_REPEAT_MAX 100U   /* REPEAT n: 1..100 */
#define TD_HID_DETAIL_MAX 32U    /* refusal detail, bytes including the NUL */
#define TD_HID_POLL_MS 10U       /* the shortest time any report is held: one poll period */
#define TD_HID_KEYS 6U           /* non-modifier keys in one keyboard report */

#define TD_HID_ID_KEYBOARD 1U    /* report IDs in report protocol */
#define TD_HID_ID_MOUSE 2U
#define TD_HID_BOOT_KEYBOARD_LEN 8U
#define TD_HID_KEYBOARD_LEN 9U   /* report protocol: ID + 8 */
#define TD_HID_MOUSE_LEN 5U      /* report protocol: ID + buttons + dx + dy + wheel */
#define TD_HID_REPORT_MAX 9U     /* the longest encoded report */

#define TD_HID_MOD_CTRL 0x01U    /* modifier bits (left keys) */
#define TD_HID_MOD_SHIFT 0x02U
#define TD_HID_MOD_ALT 0x04U
#define TD_HID_MOD_GUI 0x08U

#define TD_HID_BUTTON_LEFT 0x01U
#define TD_HID_BUTTON_RIGHT 0x02U
#define TD_HID_BUTTON_MIDDLE 0x04U
#define TD_HID_BUTTONS 0x07U     /* the button bits a mouse report carries */
#define TD_HID_STEP_MAX 127      /* largest |dx|, |dy|, |wheel| in one mouse report */
#define TD_HID_MOVE_MAX 32767    /* largest |dx|, |dy|, |wheel| td_hid_mouse_split() accepts */
#define TD_HID_SPLIT_MAX ((TD_HID_MOVE_MAX + TD_HID_STEP_MAX - 1) / TD_HID_STEP_MAX)  /* reports per split */

#define TD_HID_FNV_OFFSET 0x811c9dc5U  /* FNV-1a 32-bit offset basis; the prime is 0x01000193 */

typedef enum {
    TD_HID_OK = 0,
    TD_HID_ERR_ARG,       /* a NULL pointer where data is needed */
    TD_HID_ERR_SPACE,     /* the caller's buffer is too small */
    TD_HID_ERR_SCRIPT,    /* script longer than TD_HID_SCRIPT_MAX */
    TD_HID_ERR_LINE,      /* line longer than TD_HID_LINE_MAX */
    TD_HID_ERR_WORD,      /* unknown command, key or modifier name */
    TD_HID_ERR_FORM,      /* a missing or extra word, or an empty STRING */
    TD_HID_ERR_NUMBER,    /* not a decimal number, or outside the command's range */
    TD_HID_ERR_CHAR,      /* a byte the ASCII table cannot type */
    TD_HID_ERR_ROLLOVER,  /* more than TD_HID_KEYS non-modifier keys pressed together */
    TD_HID_ERR_REPEAT,    /* REPEAT with no command before it */
    TD_HID_ERR_OPS,       /* the program would exceed TD_HID_OPS_MAX operations */
    TD_HID_ERR_RANGE,     /* a mouse value outside its bound */
    TD_HID_ERR_BOOT       /* a mouse report has no boot-protocol form */
} td_hid_err_t;

typedef struct {
    td_hid_err_t code;
    uint32_t line;                    /* 1-based script line, 0 when not about a line */
    char detail[TD_HID_DETAIL_MAX];   /* the offending word (truncated, non-printable bytes as '?') or a reason */
} td_hid_error_t;

/* One entry of the name table: a key (usage != 0, mods == 0) or a modifier (usage == 0, one mods bit). */
typedef struct {
    const char *name;
    uint8_t usage;
    uint8_t mods;
} td_hid_name_t;

typedef struct {
    uint8_t mods;
    uint8_t keys[TD_HID_KEYS];
} td_hid_kbd_t;

typedef struct {
    uint8_t buttons;
    int8_t dx, dy, wheel;
} td_hid_mouse_t;

typedef enum { TD_HID_KEYBOARD = TD_HID_ID_KEYBOARD, TD_HID_MOUSE = TD_HID_ID_MOUSE } td_hid_kind_t;

typedef struct {
    td_hid_kind_t kind;
    union {
        td_hid_kbd_t kbd;
        td_hid_mouse_t mouse;
    } u;
} td_hid_report_t;

typedef enum { TD_HID_PROTO_BOOT = 0, TD_HID_PROTO_REPORT = 1 } td_hid_proto_t;  /* USB HID protocol values */

typedef enum { TD_HID_OP_PRESS = 1, TD_HID_OP_RELEASE, TD_HID_OP_DELAY } td_hid_op_kind_t;

/* One compiled operation (10 bytes). PRESS uses mods and keys, DELAY uses ms, RELEASE neither. */
typedef struct {
    uint8_t kind;   /* td_hid_op_kind_t */
    uint8_t mods;
    uint16_t line;  /* script line that produced it */
    union {
        uint8_t keys[TD_HID_KEYS];
        uint16_t ms;
    } u;
} td_hid_op_t;

typedef enum { TD_HID_STEP_WAIT, TD_HID_STEP_REPORT, TD_HID_STEP_DONE } td_hid_step_t;

/* One run of a program. Fields are the stepper's; callers only read line and reports. A zeroed struct is an empty,
 * finished run. */
typedef struct {
    const td_hid_op_t *ops;
    size_t count;
    size_t pc;          /* next operation */
    uint32_t due;       /* earliest time of the next operation, ms */
    uint32_t line;      /* script line of the last operation reached (0 before the first) */
    uint32_t reports;   /* reports returned so far */
    uint8_t stop;       /* 0 running, 1 stop report pending, 2 stopped */
} td_hid_run_t;

/* Called by td_hid_dry() for each report: time since the start in ms and the report-protocol bytes. */
typedef void (*td_hid_report_fn)(void *ctx, uint32_t ms, const uint8_t *bytes, size_t len);

/* ---- key table ---- */
const td_hid_name_t *td_hid_names(size_t *count);
const td_hid_name_t *td_hid_name_find(const char *word, size_t len);  /* exact, case-sensitive; NULL if unknown */
bool td_hid_ascii(char c, uint8_t *usage, uint8_t *mods);  /* false outside 0x20..0x7E; mods is 0 or SHIFT */
const char *td_hid_err_name(td_hid_err_t err);             /* short ASCII name, never NULL */

/* ---- reports ---- */
/* The report descriptor of the one keyboard-and-mouse interface (HID 1.11), served by the firmware and the emulator
 * alike. Two application collections: the keyboard with report ID 1 (input: modifiers, a reserved byte and six
 * keycodes, exactly the boot layout of appendix B.1, so a boot host and a report host see the same bytes after the ID;
 * output: five LED bits and padding) and the mouse with report ID 2 (input: three buttons and padding, then X, Y and
 * wheel as relative int8 in -TD_HID_STEP_MAX..TD_HID_STEP_MAX). The keycode range covers every usage of the key table.
 * *len (may be NULL) gets the byte count, always TD_HID_REPORT_DESC_LEN (a constant for configuration descriptors).
 * tests/test_desc.c decodes td_hid_encode()'s reports through it. */
#define TD_HID_REPORT_DESC_LEN 120U
const uint8_t *td_hid_report_descriptor(size_t *len);
/* Encodes r for the protocol into out[size]; *len gets the byte count. Refuses a mouse report in boot protocol
 * (TD_HID_ERR_BOOT), mouse buttons outside TD_HID_BUTTONS or a step of -128 (TD_HID_ERR_RANGE), and a short buffer
 * (TD_HID_ERR_SPACE). Writes nothing on a refusal. */
td_hid_err_t td_hid_encode(const td_hid_report_t *r, td_hid_proto_t proto, uint8_t *out, size_t size, size_t *len);
/* Splits one relative move into mouse reports along a straight line, every dx, dy and wheel within
 * +-TD_HID_STEP_MAX, the sums exact, all with the same buttons; no movement gives one report (a button change).
 * *count gets the number of reports needed (also when refusing with TD_HID_ERR_SPACE). |values| <= TD_HID_MOVE_MAX
 * and buttons within TD_HID_BUTTONS, otherwise TD_HID_ERR_RANGE. */
td_hid_err_t td_hid_mouse_split(int32_t dx, int32_t dy, int32_t wheel, uint8_t buttons,
                                td_hid_report_t *out, size_t cap, size_t *count);

/* ---- compiler ---- */
/* Compiles a whole script into ops[cap]; *count gets the number of operations. On refusal *count is 0, err (may be
 * NULL) says why, and ops holds nothing usable. cap below what the script needs gives TD_HID_ERR_SPACE; over
 * TD_HID_OPS_MAX gives TD_HID_ERR_OPS. */
td_hid_err_t td_hid_parse(const char *text, size_t len, td_hid_op_t *ops, size_t cap, size_t *count,
                          td_hid_error_t *err);
/* A live key combination (the words of one key line, e.g. "CTRL ALT DELETE") into one keyboard state. */
td_hid_err_t td_hid_parse_keys(const char *text, size_t len, td_hid_kbd_t *out, td_hid_error_t *err);
/* Live text (already decoded; at most TD_HID_LINE_MAX bytes) into press/release operations, as STRING would. */
td_hid_err_t td_hid_parse_text(const char *text, size_t len, td_hid_op_t *ops, size_t cap, size_t *count,
                               td_hid_error_t *err);

/* ---- interpreter ---- */
void td_hid_run_start(td_hid_run_t *run, const td_hid_op_t *ops, size_t count, uint32_t now_ms);
/* REPORT: *out is the report to send now. WAIT: nothing now. DONE: the run is over, nothing more ever. *wake_ms is
 * when to call next (now_ms for DONE). Times wrap modulo 2^32. */
td_hid_step_t td_hid_run_step(td_hid_run_t *run, uint32_t now_ms, td_hid_report_t *out, uint32_t *wake_ms);
/* The next step returns the all-released keyboard report at once and then DONE forever; a second stop is a no-op. */
void td_hid_run_stop(td_hid_run_t *run);

/* ---- dry run ---- */
uint32_t td_hid_fnv1a(uint32_t hash, const uint8_t *data, size_t len);
/* Runs ops on an ideal clock from 0 ms (each call at the wake time asked for), encodes every report in report
 * protocol, calls fn (may be NULL) for each and returns FNV-1a 32 over all report bytes in order, no separators.
 * *reports and *ms (each may be NULL) get the report count and the time the run ends. */
uint32_t td_hid_dry(const td_hid_op_t *ops, size_t count, td_hid_report_fn fn, void *ctx,
                    uint32_t *reports, uint32_t *ms);

#ifdef __cplusplus
}
#endif
