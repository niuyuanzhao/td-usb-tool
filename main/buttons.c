#include "buttons.h"
#include <stdio.h>
#include <string.h>

static const buttons_row_t s_rows[] = {
#define BUTTON(state, gesture, action, text) {BUTTONS_##state, TD_BOARD_PRESS_##gesture, BUTTONS_##action, text},
#include "buttons.def"
#undef BUTTON
};
#define ROW_COUNT (sizeof(s_rows) / sizeof(s_rows[0]))

const buttons_row_t *buttons_rows(size_t *count)
{
    if (count) { *count = ROW_COUNT; }
    return s_rows;
}

const buttons_row_t *buttons_find(buttons_state_t state, td_board_press_t gesture)
{
    for (size_t i = 0; i < ROW_COUNT; i++) {
        if (s_rows[i].state == state && s_rows[i].gesture == gesture) { return &s_rows[i]; }
    }
    return NULL;
}

const char *buttons_state_name(buttons_state_t state)
{
    static const char *const names[BUTTONS_STATES] = {
        [BUTTONS_STATUS] = "status", [BUTTONS_OUTPUT] = "output", [BUTTONS_KEYS] = "keys", [BUTTONS_CHECK] = "check"};
    return (unsigned)state < BUTTONS_STATES ? names[state] : "?";
}

const char *buttons_gesture_name(td_board_press_t gesture)
{
    return gesture == TD_BOARD_PRESS_SHORT ? "short" : gesture == TD_BOARD_PRESS_LONG ? "long" : "none";
}

buttons_action_t buttons_press(buttons_ui_t *ui, bool output, td_board_press_t gesture, uint32_t held_ms,
                               uint32_t now_ms)
{
    if (output) { ui->page = BUTTONS_STATUS; }  /* output always wins */
    const buttons_row_t *r = buttons_find(output ? BUTTONS_OUTPUT : ui->page, gesture);
    ui->since_ms = now_ms;
    if (!r) { return BUTTONS_DRY; }
    switch (r->action) {
    case BUTTONS_OPEN_KEYS:
        ui->page = BUTTONS_KEYS;
        break;
    case BUTTONS_OPEN_CHECK:
        ui->page = BUTTONS_CHECK;
        ui->pressed = false;
        break;
    case BUTTONS_BACK:
        ui->page = BUTTONS_STATUS;
        break;
    case BUTTONS_DRY:
        ui->pressed = true;
        ui->last = gesture;
        ui->last_ms = held_ms;
        break;
    default:  /* TOOLS, STOP_HID: main.c runs them */
        break;
    }
    return r->action;
}

bool buttons_tick(buttons_ui_t *ui, bool output, uint32_t now_ms)
{
    buttons_state_t before = ui->page;
    if (output || (ui->page != BUTTONS_STATUS && now_ms - ui->since_ms >= BUTTONS_IDLE_MS)) {
        ui->page = BUTTONS_STATUS;
    }
    return ui->page != before;
}

/* ---- pages ---- */

static void blank(buttons_line_t lines[TD_BOARD_ROWS])
{
    for (unsigned i = 0; i < TD_BOARD_ROWS; i++) { lines[i][0] = 0; }
}

/* The gesture thresholds and the idle return, as both pages show them. */
static void legend(buttons_line_t lines[TD_BOARD_ROWS])
{
    snprintf(lines[1], sizeof(lines[1]), "short %u-%u ms, long %u ms+", (unsigned)TD_BOARD_PRESS_MIN_MS,
             (unsigned)TD_BOARD_PRESS_LONG_MS - 1U, (unsigned)TD_BOARD_PRESS_LONG_MS);
    snprintf(lines[TD_BOARD_ROWS - 1], sizeof(lines[0]), "idle %u s: back to status",
             (unsigned)(BUTTONS_IDLE_MS / 1000U));
}

/* text over rows first..first+count-1, broken at spaces (a word longer than a row is cut). */
static void wrap(const char *text, buttons_line_t lines[TD_BOARD_ROWS], unsigned first, unsigned count)
{
    for (unsigned row = first; row < first + count && row < TD_BOARD_ROWS && *text; row++) {
        size_t len = strlen(text), take = len;
        if (len > TD_BOARD_COLUMNS) {
            for (take = TD_BOARD_COLUMNS; take && text[take] != ' '; take--) {}
            if (!take) { take = TD_BOARD_COLUMNS; }
        }
        memcpy(lines[row], text, take);
        lines[row][take] = 0;
        text += take;
        while (*text == ' ') { text++; }
    }
}

void buttons_key_page(buttons_line_t lines[TD_BOARD_ROWS])
{
    blank(lines);
    snprintf(lines[0], sizeof(lines[0]), "Keys: the BOOT button");
    legend(lines);
    unsigned row = 2;
    for (size_t i = 0; i < ROW_COUNT && row < TD_BOARD_ROWS - 2U; i++) {
        const buttons_row_t *r = &s_rows[i];
        if (r->state == BUTTONS_CHECK) { continue; }  /* the key check says these itself */
        snprintf(lines[row++], sizeof(lines[0]), "%s %s: %s", buttons_state_name(r->state),
                 buttons_gesture_name(r->gesture), r->text);
    }
}

void buttons_check_page(const buttons_ui_t *ui, buttons_line_t lines[TD_BOARD_ROWS])
{
    blank(lines);
    snprintf(lines[0], sizeof(lines[0]), "Key check: nothing is done");
    legend(lines);
    if (!ui->pressed) {
        snprintf(lines[3], sizeof(lines[0]), "press the button");
        return;
    }
    snprintf(lines[3], sizeof(lines[0]), "last: %s, %lu ms", buttons_gesture_name(ui->last),
             (unsigned long)ui->last_ms);
    const buttons_row_t *r = buttons_find(BUTTONS_CHECK, ui->last);
    if (r) { wrap(r->text, lines, 4, 2); }
}

void buttons_status_line(bool output, unsigned index, buttons_line_t line)
{
    buttons_state_t state = output ? BUTTONS_OUTPUT : BUTTONS_STATUS;
    size_t n = 0;
    for (size_t i = 0; i < ROW_COUNT; i++) { n += s_rows[i].state == state; }
    line[0] = 0;
    for (size_t i = 0, k = 0; i < ROW_COUNT && n; i++) {
        if (s_rows[i].state != state) { continue; }
        if (k++ == index % n) {
            snprintf(line, sizeof(buttons_line_t), "BOOT %s: %s", buttons_gesture_name(s_rows[i].gesture),
                     s_rows[i].text);
            return;
        }
    }
}
