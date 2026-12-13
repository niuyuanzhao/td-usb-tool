/* The HID commands' pure parts (main/hid_cmd.c), host only: live command arguments and actions, script names, the
 * live session's timeout and the status line. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "commands.h"
#include "hid_cmd.h"
#include "td_usb_hid.h"

static void number(const char *s, bool ok, int32_t want)
{
    int32_t v = 12345;
    assert(hid_cmd_number(s, strlen(s), &v) == ok);
    assert(ok ? v == want : v == 12345);
}
static void move(const char *arg, bool ok, int32_t dx, int32_t dy, uint8_t buttons)
{
    int32_t x = 1, y = 1;
    uint8_t b = 9;
    assert(hid_cmd_move(arg, &x, &y, &b) == ok);
    if (ok) { assert(x == dx && y == dy && b == buttons); }
}
/* The mouse reports of an action: their sums, and every report within a step. */
static void sums(const hid_action_t *a, int32_t *dx, int32_t *dy, int32_t *wheel)
{
    *dx = *dy = *wheel = 0;
    for (size_t i = 0; i < a->count; i++) {
        const td_hid_mouse_t *m = &a->mouse[i].u.mouse;
        assert(a->mouse[i].kind == TD_HID_MOUSE && m->dx >= -TD_HID_STEP_MAX && m->dy >= -TD_HID_STEP_MAX &&
               m->wheel >= -TD_HID_STEP_MAX);
        *dx += m->dx;
        *dy += m->dy;
        *wheel += m->wheel;
    }
}

int main(void)
{
    number("0", true, 0);
    number("-0", true, 0);
    number("127", true, 127);
    number("-32767", true, -32767);
    number("32767", true, 32767);
    number("32768", false, 0);
    number("100000", false, 0);  /* six digits */
    number("", false, 0);
    number("-", false, 0);
    number("+5", false, 0);
    number("5x", false, 0);
    number(" 5", false, 0);
    number("--5", false, 0);
    uint8_t b = 0;
    assert(hid_cmd_buttons("left", 4, &b) && b == TD_HID_BUTTON_LEFT);
    assert(hid_cmd_buttons("left+right+middle", 17, &b) && b == TD_HID_BUTTONS);
    assert(hid_cmd_buttons("middle+left", 11, &b) && b == (TD_HID_BUTTON_MIDDLE | TD_HID_BUTTON_LEFT));
    assert(!hid_cmd_buttons("left+left", 9, &b) && !hid_cmd_buttons("left+", 5, &b) && !hid_cmd_buttons("+left", 5, &b));
    assert(!hid_cmd_buttons("Left", 4, &b) && !hid_cmd_buttons("", 0, &b) && !hid_cmd_buttons("back", 4, &b));
    move("10 -5", true, 10, -5, 0);
    move("-32767 32767 left", true, -32767, 32767, TD_HID_BUTTON_LEFT);
    move("0 0 left+right", true, 0, 0, TD_HID_BUTTON_LEFT | TD_HID_BUTTON_RIGHT);
    move("10", false, 0, 0, 0);
    move("", false, 0, 0, 0);
    move("10 5 left right", false, 0, 0, 0);  /* buttons are one word */
    move("10  5", false, 0, 0, 0);
    move("10 5 ", false, 0, 0, 0);
    move(" 10 5", false, 0, 0, 0);
    move("10 5 up", false, 0, 0, 0);
    move("40000 0", false, 0, 0, 0);
    uint8_t button = 0;
    assert(hid_cmd_click("left", &button) && button == TD_HID_BUTTON_LEFT);
    assert(hid_cmd_click("middle", &button) && button == TD_HID_BUTTON_MIDDLE);
    assert(!hid_cmd_click("left+right", &button) && !hid_cmd_click("left ", &button) && !hid_cmd_click("", &button));
    int32_t n = 0;
    assert(hid_cmd_wheel("-3", &n) && n == -3 && !hid_cmd_wheel("3 4", &n) && !hid_cmd_wheel("x", &n));
    puts("PASS hid live arguments: numbers within +-32767, buttons by name joined by +, move/click/wheel forms");

    hid_action_t a;
    td_hid_err_t code;
    assert(hid_live_build("key", "CTRL ALT DELETE", &a, &code) == HID_LIVE_OK && a.kind == HID_ACTION_KEYS &&
           a.count == 2 && a.ops[0].kind == TD_HID_OP_PRESS && a.ops[0].mods == (TD_HID_MOD_CTRL | TD_HID_MOD_ALT) &&
           a.ops[0].u.keys[0] == 0x4C && a.ops[1].kind == TD_HID_OP_RELEASE);
    hid_action_free(&a);
    assert(!a.ops && !a.count);
    assert(hid_live_build("key", "GUI r", &a, &code) == HID_LIVE_OK && a.ops[0].mods == TD_HID_MOD_GUI &&
           a.ops[0].u.keys[0] == 0x15);
    hid_action_free(&a);
    assert(hid_live_build("key", "ctrl", &a, &code) == HID_LIVE_REFUSED && code == TD_HID_ERR_WORD && !a.ops);
    assert(hid_live_build("key", "A B C D E F G", &a, &code) == HID_LIVE_REFUSED);
    /* Typed text, decoded as an answer value is: the same operations as td_hid_parse_text of the plain text. */
    assert(hid_live_build("type", "Hi|there%21", &a, &code) == HID_LIVE_OK && a.kind == HID_ACTION_KEYS);
    td_hid_op_t want[64];
    size_t want_count = 0;
    assert(td_hid_parse_text("Hi there!", 9, want, 64, &want_count, NULL) == TD_HID_OK);
    assert(a.count == want_count && a.count == 18 && !memcmp(a.ops, want, want_count * sizeof(want[0])));
    uint32_t reports = 0;
    assert(td_hid_dry(a.ops, a.count, NULL, NULL, &reports, NULL) == td_hid_dry(want, want_count, NULL, NULL, NULL, NULL) &&
           reports == 18);
    hid_action_free(&a);
    assert(hid_live_build("type", "%7C|%25", &a, &code) == HID_LIVE_OK && a.count == 6);  /* "| %" */
    hid_action_free(&a);
    assert(hid_live_build("type", "50%", &a, &code) == HID_LIVE_USAGE);       /* a malformed escape */
    assert(hid_live_build("type", "%00", &a, &code) == HID_LIVE_USAGE);       /* no NUL */
    assert(hid_live_build("type", "caf%C3%A9", &a, &code) == HID_LIVE_REFUSED && code == TD_HID_ERR_CHAR);
    assert(hid_live_build("type", "tab%09", &a, &code) == HID_LIVE_REFUSED && code == TD_HID_ERR_CHAR);
    char longest[160];
    memset(longest, 'x', 148);
    longest[148] = 0;
    assert(hid_live_build("type", longest, &a, &code) == HID_LIVE_OK && a.count == 296);
    hid_action_free(&a);
    /* Mouse: the sums are exact and every report is one poll's step. */
    int32_t dx, dy, wheel;
    assert(hid_live_build("move", "1000 -300 left", &a, &code) == HID_LIVE_OK && a.kind == HID_ACTION_MOUSE &&
           a.count == 9);
    sums(&a, &dx, &dy, &wheel);
    assert(dx == 1000 && dy == -300 && wheel == 0);
    for (size_t i = 0; i + 1 < a.count; i++) { assert(a.mouse[i].u.mouse.buttons == TD_HID_BUTTON_LEFT); }
    hid_action_free(&a);
    assert(hid_live_build("move", "-32767 32767", &a, &code) == HID_LIVE_OK && a.count == TD_HID_SPLIT_MAX);
    sums(&a, &dx, &dy, &wheel);
    assert(dx == -32767 && dy == 32767);
    hid_action_free(&a);
    assert(hid_live_build("move", "0 0", &a, &code) == HID_LIVE_OK && a.count == 1);
    hid_action_free(&a);
    assert(hid_live_build("click", "right", &a, &code) == HID_LIVE_OK && a.count == 2 &&
           a.mouse[0].u.mouse.buttons == TD_HID_BUTTON_RIGHT && a.mouse[1].kind == TD_HID_MOUSE &&
           !a.mouse[1].u.mouse.buttons && !a.mouse[1].u.mouse.dx && !a.mouse[0].u.mouse.dx);
    hid_action_free(&a);
    assert(hid_live_build("wheel", "-300", &a, &code) == HID_LIVE_OK && a.count == 3);
    sums(&a, &dx, &dy, &wheel);
    assert(wheel == -300 && !dx && !dy);
    hid_action_free(&a);
    static const char *const usage[][2] = {{"move", "1"}, {"click", "back"}, {"wheel", "1 2"}, {"key", ""},
                                           {"type", ""}, {"move", "1 2 left left"}};
    for (size_t i = 0; i < sizeof(usage) / sizeof(usage[0]); i++) {
        assert(hid_live_build(usage[i][0], usage[i][1], &a, &code) == HID_LIVE_USAGE && !a.ops && !a.mouse);
        assert(hid_live_usage(usage[i][0])[0]);
    }
    assert(hid_live_build("run", "x.ds", &a, &code) == HID_LIVE_UNKNOWN && !hid_live_known("stop") &&
           hid_live_known("type") && !hid_live_usage("dry")[0]);
    /* Every live command is a hid subcommand row of main/commands.def: typed input is masked, the rest echoed whole. */
    static const char *const live[][2] = {{"key", "#done hid key *"}, {"type", "#done hid type *"},
                                          {"move", "#done hid move 1 2"}, {"click", "#done hid click 1 2"},
                                          {"wheel", "#done hid wheel 1 2"}};
    for (size_t i = 0; i < sizeof(live) / sizeof(live[0]); i++) {
        char text[32], out[COMMAND_REPLY_MAX + 1];
        snprintf(text, sizeof(text), "hid %s 1 2", live[i][0]);
        command_done_echo(text, out, sizeof(out));
        assert(hid_live_known(live[i][0]) && !strcmp(out, live[i][1]));
    }
    /* Every live action ends with nothing held: a keyboard release, or a mouse report with no buttons. */
    static const char *const ends[][2] = {{"key", "CTRL ALT DELETE"}, {"key", "SHIFT"}, {"type", "Ab%21"},
                                          {"move", "300 -40 left+right"}, {"move", "5 5 middle"}, {"move", "0 0 left"},
                                          {"move", "9 9"}, {"click", "left"}, {"wheel", "500"}, {"wheel", "-1"}};
    for (size_t i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
        assert(hid_live_build(ends[i][0], ends[i][1], &a, &code) == HID_LIVE_OK && a.count);
        if (a.kind == HID_ACTION_KEYS) {
            assert(a.ops[a.count - 1].kind == TD_HID_OP_RELEASE);
        } else {
            assert(a.mouse[a.count - 1].kind == TD_HID_MOUSE && !a.mouse[a.count - 1].u.mouse.buttons);
        }
        hid_action_free(&a);
    }
    assert(hid_live_build("move", "1000 -300 left", &a, &code) == HID_LIVE_OK && a.count == 9 &&
           !a.mouse[8].u.mouse.dx && !a.mouse[8].u.mouse.dy && !a.mouse[8].u.mouse.wheel);  /* 8 moves, the release */
    hid_action_free(&a);
    puts("PASS hid live release: every action ends with no key and no button held (a move with buttons ends released)");
    hid_action_t zero = {0};
    hid_action_free(&zero);
    puts("PASS hid live actions: key press+release, typed text decoded as answer values, exact mouse splits, click "
         "release, refusals");

    assert(hid_script_name_ok("hello.ds") && hid_script_name_ok("a.ds") && hid_script_name_ok("x.y.ds"));
    assert(!hid_script_name_ok(".ds") && !hid_script_name_ok("hello") && !hid_script_name_ok("hello.DS") &&
           !hid_script_name_ok("hello.ds.txt") && !hid_script_name_ok("a b.ds") && !hid_script_name_ok("../a.ds") &&
           !hid_script_name_ok(".hidden.ds") && !hid_script_name_ok("") && !hid_script_name_ok(NULL));
    char name47[48];
    memset(name47, 'n', 44);
    memcpy(name47 + 44, ".ds", 4);
    assert(hid_script_name_ok(name47));
    char name48[49];
    memset(name48, 'n', 45);
    memcpy(name48 + 45, ".ds", 4);
    assert(!hid_script_name_ok(name48));
    puts("PASS hid script names: a card name ending .ds, at most 47 bytes");

    /* A script the card holds more of than TD_HID_SCRIPT_MAX: refused exactly as td_hid_parse refuses it (the host trace
     * tool's "refused line 0: script too long: ..."). */
    static char big[TD_HID_SCRIPT_MAX + 1U];
    memset(big, '\n', sizeof(big));
    static td_hid_op_t big_ops[4];
    size_t big_count = 9;
    td_hid_error_t want_err, got_err;
    td_hid_err_t want_rc = td_hid_parse(big, sizeof(big), big_ops, 4, &big_count, &want_err);
    td_hid_err_t got_rc = hid_script_too_long(&got_err);
    assert(want_rc == TD_HID_ERR_SCRIPT && got_rc == want_rc && got_err.code == want_err.code &&
           got_err.line == 0 && want_err.line == 0 && !strcmp(got_err.detail, want_err.detail));
    hid_status_t why = {0};
    hid_script_refused(got_rc, &got_err, &why);
    assert(!strcmp(why.result, "refused") && why.line == 0 && !strcmp(why.detail, td_hid_err_name(want_rc)));
    /* A refusal never carries the script's words: a password line without STRING, an untypable byte. */
    static const char *const scripts[] = {"REM ok\nDELAY 10\nHunter2Zq9x\n", "STRING ok\nSTRING Hunter2Zq9x\xe9\n",
                                          "ENTER\nCTRL Hunter2Zq9x\n", "DELAY Hunter2Zq9x\n"};
    static const uint32_t lines_want[] = {3, 2, 2, 1};
    for (size_t i = 0; i < sizeof(scripts) / sizeof(scripts[0]); i++) {
        td_hid_error_t e;
        size_t c;
        static td_hid_op_t ops[64];
        td_hid_err_t rc = td_hid_parse(scripts[i], strlen(scripts[i]), ops, 64, &c, &e);
        assert(rc != TD_HID_OK && rc != TD_HID_ERR_SPACE);
        memset(&why, 0, sizeof(why));
        snprintf(why.script, sizeof(why.script), "t.ds");
        hid_script_refused(rc, &e, &why);
        char line[160];
        hid_status_line(&why, line, sizeof(line));
        assert(why.line == lines_want[i] && !strcmp(why.detail, td_hid_err_name(rc)));
        assert(!strstr(line, "Hunter2") && !strstr(line, "0xE9") && !strstr(line, "0xe9"));
    }
    printf("PASS hid script refusals: line and td_hid's reason only (\"%s\" at line 0 for a long one), never the "
           "script's words or bytes\n", why.detail[0] ? td_hid_err_name(want_rc) : "");

    assert(!hid_live_expired(1000, 1000) && !hid_live_expired(5999, 1000) && hid_live_expired(6000, 1000));
    assert(!hid_live_expired(903, 0xFFFFF000U) && hid_live_expired(904, 0xFFFFF000U));  /* 4096 + 904 = 5000 */
    assert(!hid_live_expired(0xFFFFF000U, 0xFFFFF000U - 4999U) && hid_live_expired(0xFFFFF000U, 0xFFFFF000U - 5000U));
    puts("PASS hid live timeout: 5 s of silence, across the 32-bit wrap");

    hid_status_t s = {0};
    char line[160];
    hid_status_line(&s, line, sizeof(line));
    assert(!strcmp(line, "hid state=idle script=- line=0 result=none detail=-"));
    s = (hid_status_t){HID_STATE_RUNNING, "hello.ds", 12, "-", ""};
    hid_status_line(&s, line, sizeof(line));
    assert(!strcmp(line, "hid state=running script=hello.ds line=12 result=- detail=-"));
    s = (hid_status_t){HID_STATE_IDLE, "bad.ds", 3, "refused", "unknown word: FOO"};
    hid_status_line(&s, line, sizeof(line));
    assert(!strcmp(line, "hid state=idle script=bad.ds line=3 result=refused detail=unknown word: FOO"));
    s.state = HID_STATE_LIVE;
    memset(s.detail, 'd', sizeof(s.detail) - 1);
    s.detail[sizeof(s.detail) - 1] = 0;
    memset(s.script, 's', sizeof(s.script) - 1);
    s.script[sizeof(s.script) - 1] = 0;
    hid_status_line(&s, line, sizeof(line));
    assert(strlen(line) == sizeof(line) - 1 && !strncmp(line, "hid state=live script=sss", 25));
    char small[8];
    hid_status_line(&s, small, sizeof(small));
    assert(!strcmp(small, "hid sta"));
    static const struct { int why; const char *name; } stops[] = {
        {TD_HID_STOP_NONE, "none"}, {TD_HID_STOP_COMMAND, "command"}, {TD_HID_STOP_FINISHED, "finished"},
        {TD_HID_STOP_LINK, "link"}, {TD_HID_STOP_USB, "usb"},          {TD_HID_STOP_TIMEOUT, "timeout"},
        {TD_HID_STOP_BUTTON, "button"}, {TD_HID_STOP_FAULT, "fault"}, {99, "fault"}, {-1, "fault"}};
    for (size_t i = 0; i < sizeof(stops) / sizeof(stops[0]); i++) { assert(!strcmp(hid_stop_name(stops[i].why), stops[i].name)); }
    puts("PASS hid status line: state, script, line, result, detail last and cut to the line");
    return 0;
}
