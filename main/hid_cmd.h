/* The HID commands' pure parts, host-tested: the live commands and the actions they make, the script name rule, the
 * live session's timeout and the status line. main/hid_runner.c sends what they make; td_hid compiles and splits.
 *
 * Live commands (each one self-contained: whatever it presses it releases):
 *   hid key <keys>                 one press of the key combination (td_hid_parse_keys: "CTRL ALT DELETE", "GUI r"),
 *                                  then the release
 *   hid type <text>                the text as STRING types it (td_hid_parse_text), written as an answer value is:
 *                                  each space as '|', any byte as %XX (answer_text_decode)
 *   hid move <dx> <dy> [buttons]   one relative move split along a straight line (td_hid_mouse_split), holding the
 *                                  buttons (names from the button table joined by '+': "left", "left+right"), then,
 *                                  with buttons, their release: one whole drag
 *   hid click left|right|middle    the button pressed, then released
 *   hid wheel <n>                  the wheel turned n detents (positive away from the user)
 * Numbers are decimal, an optional '-' then 1-5 digits, at most TD_HID_MOVE_MAX in magnitude. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "td_hid.h"

#define HID_LIVE_TIMEOUT_MS 5000U  /* a live session closes after this long without a live command */
#define HID_SCRIPT_DIR "scripts"   /* under /tdongle */
#define HID_SCRIPT_SUFFIX ".ds"

/* What one live command sends: keyboard operations (run by td_hid_run) or mouse reports (one per poll period). */
typedef enum { HID_ACTION_KEYS, HID_ACTION_MOUSE } hid_action_kind_t;
typedef struct {
    hid_action_kind_t kind;
    size_t count;            /* operations or reports */
    td_hid_op_t *ops;        /* KEYS (malloc) */
    td_hid_report_t *mouse;  /* MOUSE (malloc) */
} hid_action_t;

typedef enum {
    HID_LIVE_OK,       /* *out holds the action; free it with hid_action_free */
    HID_LIVE_UNKNOWN,  /* not a live command */
    HID_LIVE_USAGE,    /* the arguments do not have the command's form (hid_live_usage says it) */
    HID_LIVE_REFUSED,  /* td_hid refused them: *code says why */
    HID_LIVE_NO_MEM,
} hid_live_result_t;

/* Whether sub ("key", "type", ...) names a live command. */
bool hid_live_known(const char *sub);
/* The form of a live command, for an error reply ("hid move <dx> <dy> [left+right+middle]"); "" if unknown. */
const char *hid_live_usage(const char *sub);
/* Build the action of the live command sub with its arguments arg (everything after "hid <sub> "). Typed text is
 * decoded on the stack and wiped before this returns; *code (may be NULL) gets td_hid's refusal. */
hid_live_result_t hid_live_build(const char *sub, const char *arg, hid_action_t *out, td_hid_err_t *code);
/* Wipe (typed text is a secret) and free the action's memory; a zeroed action is a no-op. */
void hid_action_free(hid_action_t *a);

/* The argument parsers the builders use, exposed for the tests. */
bool hid_cmd_number(const char *s, size_t len, int32_t *out);
bool hid_cmd_buttons(const char *s, size_t len, uint8_t *out);  /* "left", "left+middle", ...: each name once */
bool hid_cmd_move(const char *arg, int32_t *dx, int32_t *dy, uint8_t *buttons);
bool hid_cmd_click(const char *arg, uint8_t *button);
bool hid_cmd_wheel(const char *arg, int32_t *n);

/* A script name, as `scripts` lists it and `hid run`/`hid dry` take it: a name under /tdongle by the card's rules
 * (command_name_ok) that ends in ".ds" with something before it. */
bool hid_script_name_ok(const char *name);

/* Whether a live session whose last activity was at last_ms has been silent for HID_LIVE_TIMEOUT_MS at now_ms
 * (milliseconds, wrapping modulo 2^32). */
bool hid_live_expired(uint32_t now_ms, uint32_t last_ms);

/* The `hid` status, one reply line:
 *   hid state=<idle|running|live|receiver> script=<name|-> line=<n> result=<result> detail=<text|->
 * state: idle (the gate is closed), running (a script), live (a live session), receiver (BLE HID receiver forwarding).
 * script: the script running or run last. line: the script line reached last, or the line a refusal names. result: "-"
 * during an activation; then how it ended (the stop names of td_usb_hid.h: finished, command, link, usb, timeout,
 * button, fault), or why a run never started (refused: the compiler refused the script; unreadable: the card could not
 * give it; nomem: no memory for its operations; busy: the gate was held);
 * "none" before the first. detail last, as every detail= field: free text, cut to fit the line. Nothing a script or
 * a live command would type appears in it: a refusal gives only its line and td_hid's reason (td_hid_err_name, e.g.
 * "unknown word"), never the offending word or byte (the host trace tool shows those, locally). */
typedef enum { HID_STATE_IDLE, HID_STATE_RUNNING, HID_STATE_LIVE, HID_STATE_RECEIVER } hid_state_t;
typedef struct {
    hid_state_t state;
    char script[48];  /* "" none */
    uint32_t line;
    char result[16];
    char detail[96];  /* "" none */
} hid_status_t;
void hid_status_line(const hid_status_t *s, char *out, size_t n);
const char *hid_state_name(hid_state_t state);
/* The result name of a td_hid_stop_t value (td_usb_hid.h), "fault" for anything unknown. */
const char *hid_stop_name(int why);

/* Table-driven pause policy for the BLE HID receiver on a USB HID gate stop (td_hid_stop_t).
 * FINISHED (normal script completion), TIMEOUT (phone live-idle), and NONE do not pause the receiver;
 * BUTTON, COMMAND, USB, FAULT, and LINK (and any unknown value, fail-closed) pause it via td_ble_hid_pause(). */
bool hid_stop_pauses_receiver(int why);

/* Counters for the non-blocking BLE HID receiver sink into hid_runner's report queue. */
typedef struct {
    uint32_t queued;        /* reports accepted into the runner queue */
    uint32_t dropped_full;  /* reports dropped because the runner queue was full */
    uint32_t dropped_busy;  /* reports dropped because a script or phone live session held the gate */
} hid_rx_sink_stats_t;

/* Pure non-blocking receiver sink decision shared by main/hid_runner.c and host tests.
 * Refuses (counts dropped_busy, never calls enqueue) while state is HID_STATE_RUNNING or HID_STATE_LIVE;
 * otherwise calls enqueue(report, enqueue_ctx) (which must not block) and counts queued or dropped_full. */
bool hid_rx_sink_push(hid_state_t state, const td_hid_report_t *report,
                      bool (*enqueue)(const td_hid_report_t *r, void *ctx), void *enqueue_ctx,
                      hid_rx_sink_stats_t *stats);

/* A refused script's status fields: result "refused", the line td_hid names and detail td_hid_err_name(code) only.
 * td_hid's own detail names the offending word or byte, which may be a secret (a password line without STRING), so
 * it never leaves the device; the host trace tool prints it from the same file. */
void hid_script_refused(td_hid_err_t code, const td_hid_error_t *err, hid_status_t *why);
/* td_hid's own refusal of a script longer than TD_HID_SCRIPT_MAX: TD_HID_ERR_SCRIPT, line 0. For a script
 * the card would not read whole because of its size (td_store_read_text: ESP_ERR_INVALID_SIZE), so `hid run` and
 * `hid dry` refuse it as td_hid_parse and the trace tool do (tests/test_hid_cmd.c compares the two). */
td_hid_err_t hid_script_too_long(td_hid_error_t *err);
