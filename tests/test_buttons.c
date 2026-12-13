/* The BOOT button's bindings, pages and key check (main/buttons.c, main/buttons.def), host only. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "buttons.h"

static const td_board_press_t gestures[] = {TD_BOARD_PRESS_SHORT, TD_BOARD_PRESS_LONG};

/* The rows first..first+count-1 joined with single spaces (what wrap() broke at spaces). */
static void joined(buttons_line_t lines[TD_BOARD_ROWS], unsigned first, unsigned count, char *out, size_t n)
{
    out[0] = 0;
    for (unsigned i = first; i < first + count; i++) {
        if (!lines[i][0]) { continue; }
        if (out[0]) { strncat(out, " ", n - strlen(out) - 1); }
        strncat(out, lines[i], n - strlen(out) - 1);
    }
}

int main(void)
{
    assert(td_board_press_class(0) == TD_BOARD_PRESS_NONE && td_board_press_class(29) == TD_BOARD_PRESS_NONE);
    assert(td_board_press_class(30) == TD_BOARD_PRESS_SHORT && td_board_press_class(1499) == TD_BOARD_PRESS_SHORT);
    assert(td_board_press_class(1500) == TD_BOARD_PRESS_LONG && td_board_press_class(UINT32_MAX) == TD_BOARD_PRESS_LONG);
    puts("PASS button gestures: under 30 ms none, short under 1500 ms, long from 1500 ms (decided on release)");

    size_t count = 0;
    const buttons_row_t *rows = buttons_rows(&count);
    for (int s = 0; s < BUTTONS_STATES; s++) {
        for (size_t g = 0; g < 2; g++) {
            unsigned found = 0;
            for (size_t i = 0; i < count; i++) { found += rows[i].state == (buttons_state_t)s && rows[i].gesture == gestures[g]; }
            assert(found == 1 && buttons_find((buttons_state_t)s, gestures[g]));
        }
    }
    assert(count == 2U * BUTTONS_STATES);
    for (size_t i = 0; i < count; i++) {
        assert(rows[i].text && rows[i].text[0]);
        if (rows[i].state == BUTTONS_CHECK) {  /* the key check acts on nothing and says what the status page would do */
            assert(rows[i].action == BUTTONS_DRY);
            char want[96];
            snprintf(want, sizeof(want), "would %s (nothing done here)", buttons_find(BUTTONS_STATUS, rows[i].gesture)->text);
            assert(!strcmp(rows[i].text, want));
        } else {
            assert(rows[i].action != BUTTONS_DRY);
        }
    }
    const buttons_row_t *status_long = buttons_find(BUTTONS_STATUS, TD_BOARD_PRESS_LONG);
    assert(status_long->action != BUTTONS_STOP_HID && status_long->action != BUTTONS_TOOLS);
    assert(buttons_find(BUTTONS_OUTPUT, TD_BOARD_PRESS_SHORT)->action == BUTTONS_STOP_HID &&
           buttons_find(BUTTONS_OUTPUT, TD_BOARD_PRESS_LONG)->action == BUTTONS_STOP_HID);
    assert(!buttons_find(BUTTONS_STATUS, TD_BOARD_PRESS_NONE));
    puts("PASS button table: one row per state and gesture, the key check all DRY and worded from the status rows, a long "
         "press on the status page neither stops output nor shows the tools disk");

    /* Every row's words are on the key page (the others) or the key check (its own), each line whole within a row. */
    buttons_line_t page[TD_BOARD_ROWS];
    buttons_key_page(page);
    for (size_t i = 0; i < count; i++) {
        char line[96];
        snprintf(line, sizeof(line), "%s %s: %s", buttons_state_name(rows[i].state), buttons_gesture_name(rows[i].gesture),
                 rows[i].text);
        bool shown = false;
        for (unsigned r = 0; r < TD_BOARD_ROWS; r++) { shown |= !strcmp(page[r], line); }
        if (rows[i].state != BUTTONS_CHECK) {
            assert(strlen(line) <= TD_BOARD_COLUMNS && shown);
            continue;
        }
        buttons_ui_t ui = {.page = BUTTONS_CHECK, .pressed = true, .last = rows[i].gesture, .last_ms = 1234};
        buttons_line_t check[TD_BOARD_ROWS];
        buttons_check_page(&ui, check);
        char text[TD_BOARD_ROWS * (TD_BOARD_COLUMNS + 1)];
        joined(check, 4, 2, text, sizeof(text));
        assert(!strcmp(text, rows[i].text));
        char last[40];
        snprintf(last, sizeof(last), "last: %s, 1234 ms", buttons_gesture_name(rows[i].gesture));
        assert(!strcmp(check[3], last));
    }
    assert(!strcmp(page[0], "Keys: the BOOT button") && !strcmp(page[1], "short 30-1499 ms, long 1500 ms+") &&
           !strcmp(page[9], "idle 10 s: back to status"));
    buttons_ui_t fresh = {.page = BUTTONS_CHECK};
    buttons_line_t check[TD_BOARD_ROWS];
    buttons_check_page(&fresh, check);
    assert(!strcmp(check[0], "Key check: nothing is done") && !strcmp(check[3], "press the button") && !check[4][0]);
    for (unsigned r = 0; r < TD_BOARD_ROWS; r++) { assert(strlen(page[r]) <= TD_BOARD_COLUMNS && strlen(check[r]) <= TD_BOARD_COLUMNS); }
    buttons_line_t status;
    buttons_status_line(false, 0, status);
    assert(!strcmp(status, "BOOT short: show tools disk"));
    buttons_status_line(false, 1, status);
    assert(!strcmp(status, "BOOT long: open the key page"));
    buttons_status_line(false, 2, status);
    assert(!strcmp(status, "BOOT short: show tools disk"));
    buttons_status_line(true, 0, status);
    assert(!strcmp(status, "BOOT short: stop HID output"));
    buttons_status_line(true, 1, status);
    assert(!strcmp(status, "BOOT long: stop HID output"));
    puts("PASS button pages: the key page lists every binding but the key check's, the key check shows the last press and "
         "its row, the status row names each gesture in turn, every line within 32 columns");

    /* Navigation: status -> keys (long) -> check (short) -> nothing acts -> idle back; output always wins. */
    buttons_ui_t ui = {0};
    assert(buttons_press(&ui, false, TD_BOARD_PRESS_SHORT, 100, 1000) == BUTTONS_TOOLS && ui.page == BUTTONS_STATUS);
    assert(buttons_press(&ui, false, TD_BOARD_PRESS_LONG, 1600, 2000) == BUTTONS_OPEN_KEYS && ui.page == BUTTONS_KEYS);
    assert(buttons_press(&ui, false, TD_BOARD_PRESS_SHORT, 80, 3000) == BUTTONS_OPEN_CHECK && ui.page == BUTTONS_CHECK &&
           !ui.pressed);
    assert(buttons_press(&ui, false, TD_BOARD_PRESS_SHORT, 90, 4000) == BUTTONS_DRY && ui.page == BUTTONS_CHECK &&
           ui.pressed && ui.last == TD_BOARD_PRESS_SHORT && ui.last_ms == 90);
    assert(buttons_press(&ui, false, TD_BOARD_PRESS_LONG, 2500, 5000) == BUTTONS_DRY && ui.page == BUTTONS_CHECK &&
           ui.last == TD_BOARD_PRESS_LONG && ui.last_ms == 2500);
    assert(!buttons_tick(&ui, false, 5000 + BUTTONS_IDLE_MS - 1) && ui.page == BUTTONS_CHECK);
    assert(buttons_tick(&ui, false, 5000 + BUTTONS_IDLE_MS) && ui.page == BUTTONS_STATUS);
    assert(!buttons_tick(&ui, false, 99999) && ui.page == BUTTONS_STATUS);  /* the status page stays */
    assert(buttons_press(&ui, false, TD_BOARD_PRESS_LONG, 1500, 100000) == BUTTONS_OPEN_KEYS);
    assert(buttons_press(&ui, false, TD_BOARD_PRESS_LONG, 1500, 101000) == BUTTONS_BACK && ui.page == BUTTONS_STATUS);
    assert(buttons_press(&ui, false, TD_BOARD_PRESS_LONG, 1500, 102000) == BUTTONS_OPEN_KEYS && ui.page == BUTTONS_KEYS);
    assert(buttons_tick(&ui, true, 102001) && ui.page == BUTTONS_STATUS);  /* the gate opened: the status page */
    for (size_t g = 0; g < 2; g++) {
        ui.page = BUTTONS_CHECK;
        assert(buttons_press(&ui, true, gestures[g], 50, 103000) == BUTTONS_STOP_HID && ui.page == BUTTONS_STATUS);
    }
    assert(buttons_press(&ui, false, TD_BOARD_PRESS_NONE, 5, 104000) == BUTTONS_DRY && ui.page == BUTTONS_STATUS);
    puts("PASS button navigation: short shows the tools disk, long opens the key page, the key check acts on nothing and "
         "returns after 10 s idle, an open gate shows the status page and any press stops output");
    return 0;
}
