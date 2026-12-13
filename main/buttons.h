/* The BOOT button's pages and bindings, pure and host-tested: the binding table (main/buttons.def), what a press does
 * in each state, the key page and the key check, all from that one table. main.c polls the button, runs the action
 * and draws the lines.
 *
 * Output always wins: while an HID activation holds the gate, the status page is shown and any press stops the output.
 * A press that td_usb_hid's interrupt already used to stop it (td_usb_hid_press_consumed) never reaches buttons_press.
 * The key page and the key check go back to the status page after BUTTONS_IDLE_MS without a press: the key check
 * never acts on a press, so its way out is time. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "td_board.h"

#define BUTTONS_IDLE_MS 10000U  /* a page other than status returns to it after this long without a press */

typedef enum { BUTTONS_STATUS, BUTTONS_OUTPUT, BUTTONS_KEYS, BUTTONS_CHECK, BUTTONS_STATES } buttons_state_t;
typedef enum {
    BUTTONS_TOOLS,       /* show the tools disk for this power-on (main.c: profiles_tools_session) */
    BUTTONS_OPEN_KEYS,   /* show the key page */
    BUTTONS_STOP_HID,    /* stop HID output (main.c: td_usb_hid_stop(TD_HID_STOP_BUTTON)) */
    BUTTONS_OPEN_CHECK,  /* show the key check */
    BUTTONS_BACK,        /* back to the status page */
    BUTTONS_DRY,         /* nothing: the key check only shows what the press would do on the status page */
} buttons_action_t;

typedef struct {
    buttons_state_t state;
    td_board_press_t gesture;
    buttons_action_t action;
    const char *text;
} buttons_row_t;

/* The table, and the row of a state and gesture (NULL if none). */
const buttons_row_t *buttons_rows(size_t *count);
const buttons_row_t *buttons_find(buttons_state_t state, td_board_press_t gesture);
const char *buttons_state_name(buttons_state_t state);
const char *buttons_gesture_name(td_board_press_t gesture);

/* The page shown and the key check's last press. A zeroed struct is the status page, nothing pressed. */
typedef struct {
    buttons_state_t page;    /* BUTTONS_STATUS, BUTTONS_KEYS or BUTTONS_CHECK */
    bool pressed;            /* the key check has seen a press since it opened */
    td_board_press_t last;   /* that press */
    uint32_t last_ms;        /* how long it was held */
    uint32_t since_ms;       /* the last press, or when the page opened (the idle return counts from it) */
} buttons_ui_t;

/* A press (gesture SHORT or LONG, held ms) at now_ms; output: the gate is open. Changes the page as the row says and
 * returns the row's action for main.c to run (TOOLS, STOP_HID; the page actions are done here). DRY for anything else. */
buttons_action_t buttons_press(buttons_ui_t *ui, bool output, td_board_press_t gesture, uint32_t held_ms,
                               uint32_t now_ms);
/* Time passes: with the gate open the status page is shown; a page idle for BUTTONS_IDLE_MS returns to it. True when
 * the page changed. */
bool buttons_tick(buttons_ui_t *ui, bool output, uint32_t now_ms);

/* The lines of a page, one per screen row (TD_BOARD_ROWS, each at most TD_BOARD_COLUMNS characters; "" a blank row).
 * The key page lists every row that is not the key check's: "<state> <gesture>: <text>". The key check shows its last
 * press and what the status page would do for it, from the CHECK rows. The status page's last row names what the
 * button does now, "BOOT <gesture>: <text>", for the gestures of the state in turn (index picks one). */
typedef char buttons_line_t[TD_BOARD_COLUMNS + 1];
void buttons_key_page(buttons_line_t lines[TD_BOARD_ROWS]);
void buttons_check_page(const buttons_ui_t *ui, buttons_line_t lines[TD_BOARD_ROWS]);
void buttons_status_line(bool output, unsigned index, buttons_line_t line);
