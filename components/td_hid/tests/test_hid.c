/* Host tests for td_hid: key table, script compiler (accepted and refused forms), interpreter timing and stop,
 * report encodings, mouse splitting and the dry-run hash.
 *
 *     test_hid SAMPLE.ds TRACE_LAST_LINE
 *
 * SAMPLE.ds is tests/sample.ds; TRACE_LAST_LINE is the last line the trace tool printed for it. Both must give the
 * hash recorded below. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "td_hid.h"

/* Recorded from trace tests/sample.ds; the sequence was checked by hand (times, usages, SHIFT, default
 * delays, REPEAT) and the hash recomputed independently over the printed bytes. */
#define SAMPLE_HASH 0xfb3fa026U
#define SAMPLE_REPORTS 66U
#define SAMPLE_MS 1130U

static unsigned s_checks, s_failed;

#define CHECK(cond) do { \
        s_checks++; \
        if (!(cond)) { \
            s_failed++; \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

static td_hid_op_t s_ops[TD_HID_OPS_MAX];

static td_hid_err_t parse(const char *s, size_t *count, td_hid_error_t *err)
{
    return td_hid_parse(s, strlen(s), s_ops, TD_HID_OPS_MAX, count, err);
}

/* The script is refused with this code, line and detail, and nothing is compiled. */
static void refused_at(int at, const char *s, td_hid_err_t code, uint32_t line, const char *detail)
{
    size_t count = 99;
    td_hid_error_t err;
    td_hid_err_t rc = parse(s, &count, &err);
    bool ok = rc == code && err.code == code && err.line == line && count == 0 && strlen(err.detail) < 32U &&
              (!detail || !strcmp(err.detail, detail));
    s_checks++;
    if (!ok) {
        s_failed++;
        fprintf(stderr, "test_hid.c:%d: refusal of \"%s\": got %s line %lu \"%s\"\n", at, s, td_hid_err_name(rc),
                (unsigned long)err.line, err.detail);
    }
    for (size_t i = 0; i < strlen(err.detail); i++) { CHECK(err.detail[i] >= 0x20 && err.detail[i] < 0x7F); }
}
#define REFUSED(s, code, line, detail) refused_at(__LINE__, (s), (code), (line), (detail))

static size_t accepted_at(int at, const char *s)
{
    size_t count = 0;
    td_hid_error_t err;
    td_hid_err_t rc = parse(s, &count, &err);
    s_checks++;
    if (rc != TD_HID_OK) {
        s_failed++;
        fprintf(stderr, "test_hid.c:%d: \"%s\" refused: %s line %lu \"%s\"\n", at, s, td_hid_err_name(rc),
                (unsigned long)err.line, err.detail);
        return 0;
    }
    return count;
}
#define ACCEPTED(s) accepted_at(__LINE__, (s))

static bool is_press(const td_hid_op_t *op, uint8_t mods, uint8_t key)
{
    if (op->kind != TD_HID_OP_PRESS || op->mods != mods || op->u.keys[0] != key) { return false; }
    for (unsigned i = 1; i < TD_HID_KEYS; i++) {
        if (op->u.keys[i]) { return false; }
    }
    return true;
}

static bool is_delay(const td_hid_op_t *op, unsigned ms) { return op->kind == TD_HID_OP_DELAY && op->u.ms == ms; }

/* ---- key table ---- */

static void test_ascii(void)
{
    /* Expected values from the HID usage tables, written independently of td_hid.c's table. */
    static const char plain[] = "`-=[]\\;',./", shifted[] = "~_+{}|:\"<>?", digits_shifted[] = "!@#$%^&*()";
    static const uint8_t symbol_usage[] = {0x35, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x33, 0x34, 0x36, 0x37, 0x38};
    unsigned mapped = 0;
    for (int c = 0x20; c <= 0x7E; c++) {
        uint8_t usage = 0, mods = 0xFF, want = 0, want_mods = 0;
        const char *p;
        CHECK(td_hid_ascii((char)c, &usage, &mods));
        if (c == ' ') {
            want = 0x2C;
        } else if (c >= 'a' && c <= 'z') {
            want = (uint8_t)(0x04 + c - 'a');
        } else if (c >= 'A' && c <= 'Z') {
            want = (uint8_t)(0x04 + c - 'A');
            want_mods = TD_HID_MOD_SHIFT;
        } else if (c >= '1' && c <= '9') {
            want = (uint8_t)(0x1E + c - '1');
        } else if (c == '0') {
            want = 0x27;
        } else if ((p = strchr(digits_shifted, c)) != NULL) {
            want = (uint8_t)(0x1E + (p - digits_shifted));
            want_mods = TD_HID_MOD_SHIFT;
        } else if ((p = strchr(plain, c)) != NULL) {
            want = symbol_usage[p - plain];
        } else if ((p = strchr(shifted, c)) != NULL) {
            want = symbol_usage[p - shifted];
            want_mods = TD_HID_MOD_SHIFT;
        }
        if (usage != want || mods != want_mods) {
            fprintf(stderr, "ascii '%c': usage 0x%02X mods 0x%02X, want 0x%02X 0x%02X\n", c, usage, mods, want,
                    want_mods);
        }
        CHECK(want != 0 && usage == want && mods == want_mods);
        mapped += want != 0;
    }
    CHECK(mapped == 95U);
    static const int outside[] = {0x00, 0x09, 0x0A, 0x0D, 0x1F, 0x7F, 0x80, 0xC3, 0xFF};
    for (size_t i = 0; i < sizeof(outside) / sizeof(outside[0]); i++) {
        uint8_t usage = 0x55, mods = 0x55;
        CHECK(!td_hid_ascii((char)outside[i], &usage, &mods) && usage == 0x55 && mods == 0x55);
    }
}

static void test_names(void)
{
    /* The required subset with its usages from the HID usage tables (a check, not a source). */
    static const struct { const char *name; uint8_t usage, mods; } want[] = {
        {"ENTER", 0x28, 0}, {"TAB", 0x2B, 0}, {"ESC", 0x29, 0}, {"ESCAPE", 0x29, 0}, {"SPACE", 0x2C, 0},
        {"BACKSPACE", 0x2A, 0}, {"DELETE", 0x4C, 0}, {"INSERT", 0x49, 0}, {"HOME", 0x4A, 0}, {"END", 0x4D, 0},
        {"PAGEUP", 0x4B, 0}, {"PAGEDOWN", 0x4E, 0}, {"UP", 0x52, 0}, {"DOWN", 0x51, 0}, {"LEFT", 0x50, 0},
        {"RIGHT", 0x4F, 0}, {"UPARROW", 0x52, 0}, {"DOWNARROW", 0x51, 0}, {"LEFTARROW", 0x50, 0},
        {"RIGHTARROW", 0x4F, 0}, {"F1", 0x3A, 0}, {"F2", 0x3B, 0}, {"F3", 0x3C, 0}, {"F4", 0x3D, 0},
        {"F5", 0x3E, 0}, {"F6", 0x3F, 0}, {"F7", 0x40, 0}, {"F8", 0x41, 0}, {"F9", 0x42, 0}, {"F10", 0x43, 0},
        {"F11", 0x44, 0}, {"F12", 0x45, 0}, {"CAPSLOCK", 0x39, 0}, {"PRINTSCREEN", 0x46, 0}, {"MENU", 0x65, 0},
        {"APP", 0x65, 0}, {"GUI", 0, 0x08}, {"WINDOWS", 0, 0x08}, {"CTRL", 0, 0x01}, {"CONTROL", 0, 0x01},
        {"ALT", 0, 0x04}, {"SHIFT", 0, 0x02},
    };
    size_t n = 0;
    const td_hid_name_t *names = td_hid_names(&n);
    CHECK(n == sizeof(want) / sizeof(want[0]));
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        const td_hid_name_t *e = td_hid_name_find(want[i].name, strlen(want[i].name));
        CHECK(e && e->usage == want[i].usage && e->mods == want[i].mods);
    }
    /* Every table name is accepted alone on a line and as a combination; its lower-case form is refused. */
    for (size_t i = 0; i < n; i++) {
        char line[64], lower[64] = "";
        size_t count = 0;
        CHECK((names[i].usage != 0) != (names[i].mods != 0));
        snprintf(line, sizeof(line), "%s\n", names[i].name);
        count = ACCEPTED(line);
        CHECK(count == 2 && is_press(&s_ops[0], names[i].mods, names[i].usage) &&
              s_ops[1].kind == TD_HID_OP_RELEASE);
        snprintf(line, sizeof(line), "CTRL %s", names[i].name);
        count = ACCEPTED(line);
        CHECK(count == 2 && is_press(&s_ops[0], (uint8_t)(names[i].mods | TD_HID_MOD_CTRL), names[i].usage));
        for (size_t k = 0; names[i].name[k] && k + 1 < sizeof(lower); k++) {
            char c = names[i].name[k];
            lower[k] = c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
            lower[k + 1] = 0;
        }
        REFUSED(lower, TD_HID_ERR_WORD, 1, lower);
        CHECK(td_hid_name_find(lower, strlen(lower)) == NULL);
        snprintf(line, sizeof(line), "%sX", names[i].name);
        REFUSED(line, TD_HID_ERR_WORD, 1, line);
    }
    static const char *const others[] = {
        "F0", "F13", "F24", "Enter", "ESC_", "WIN", "COMMAND", "OPTION", "BREAK", "PAUSE", "NUMLOCK", "SCROLLLOCK",
        "PRINTSCRN", "ARROW", "CTL", "LCTRL", "RIGHTCTRL", "KEY", "A", "a", "1", "!", "STRINGX", "DELAYS",
    };
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        REFUSED(others[i], TD_HID_ERR_WORD, 1, others[i]);
        CHECK(td_hid_name_find(others[i], strlen(others[i])) == NULL);
    }
    CHECK(td_hid_name_find("ENTER", 4) == NULL && td_hid_name_find(NULL, 0) == NULL);
    CHECK(!strcmp(td_hid_err_name(TD_HID_OK), "ok") && !strcmp(td_hid_err_name((td_hid_err_t)99), "unknown"));
    for (int e = TD_HID_OK; e <= TD_HID_ERR_BOOT; e++) { CHECK(strcmp(td_hid_err_name((td_hid_err_t)e), "unknown")); }
}

/* ---- compiler ---- */

static void test_commands(void)
{
    size_t count;
    /* REM */
    CHECK(ACCEPTED("REM") == 0 && ACCEPTED("REM anything \xff\x01 goes\n") == 0 && ACCEPTED("  REM x") == 0);
    REFUSED("REMARK x", TD_HID_ERR_WORD, 1, "REMARK");
    REFUSED("rem x", TD_HID_ERR_WORD, 1, "rem");
    /* blank lines, CR LF, blanks around words */
    CHECK(ACCEPTED("") == 0 && ACCEPTED("\n\n \t\n") == 0);
    count = ACCEPTED("\r\n  ENTER \t\r\n");
    CHECK(count == 2 && is_press(&s_ops[0], 0, 0x28) && s_ops[0].line == 2);
    /* DELAY */
    CHECK(ACCEPTED("DELAY 0") == 0);
    count = ACCEPTED("DELAY 60000");
    CHECK(count == 1 && is_delay(&s_ops[0], 60000));
    count = ACCEPTED("DELAY 007\t");
    CHECK(count == 1 && is_delay(&s_ops[0], 7));
    REFUSED("DELAY 60001", TD_HID_ERR_NUMBER, 1, "60001");
    REFUSED("DELAY 99999999999999999999", TD_HID_ERR_NUMBER, 1, "99999999999999999999");
    REFUSED("DELAY", TD_HID_ERR_FORM, 1, "DELAY");
    REFUSED("DELAY   ", TD_HID_ERR_FORM, 1, "DELAY");
    REFUSED("DELAY -1", TD_HID_ERR_NUMBER, 1, "-1");
    REFUSED("DELAY +5", TD_HID_ERR_NUMBER, 1, "+5");
    REFUSED("DELAY 1x", TD_HID_ERR_NUMBER, 1, "1x");
    REFUSED("DELAY 0x10", TD_HID_ERR_NUMBER, 1, "0x10");
    REFUSED("DELAY 10 20", TD_HID_ERR_FORM, 1, "20");
    REFUSED("delay 10", TD_HID_ERR_WORD, 1, "delay");
    /* DEFAULT_DELAY and DEFAULTDELAY */
    CHECK(ACCEPTED("DEFAULT_DELAY 0") == 0 && ACCEPTED("DEFAULT_DELAY 60000") == 0);
    CHECK(ACCEPTED("DEFAULTDELAY 60000") == 0);
    REFUSED("DEFAULT_DELAY 60001", TD_HID_ERR_NUMBER, 1, "60001");
    REFUSED("DEFAULTDELAY 60001", TD_HID_ERR_NUMBER, 1, "60001");
    REFUSED("DEFAULT_DELAY", TD_HID_ERR_FORM, 1, "DEFAULT_DELAY");
    REFUSED("DEFAULTDELAY x", TD_HID_ERR_NUMBER, 1, "x");
    REFUSED("DEFAULT_DELAY 5 5", TD_HID_ERR_FORM, 1, "5");
    REFUSED("DEFAULT DELAY 5", TD_HID_ERR_WORD, 1, "DEFAULT");
    /* STRING */
    count = ACCEPTED("STRING aB");
    CHECK(count == 4 && is_press(&s_ops[0], 0, 0x04) && s_ops[1].kind == TD_HID_OP_RELEASE &&
          is_press(&s_ops[2], TD_HID_MOD_SHIFT, 0x05) && s_ops[3].kind == TD_HID_OP_RELEASE);
    count = ACCEPTED("STRING  x \r\n");  /* text: " x " (CR dropped) */
    CHECK(count == 6 && is_press(&s_ops[0], 0, 0x2C) && is_press(&s_ops[2], 0, 0x1B) && is_press(&s_ops[4], 0, 0x2C));
    count = ACCEPTED("STRING STRING REM DELAY");
    CHECK(count == 2 * 16);
    REFUSED("STRING", TD_HID_ERR_FORM, 1, "STRING");
    REFUSED("STRING ", TD_HID_ERR_FORM, 1, "empty text");
    REFUSED("STRING\tx", TD_HID_ERR_FORM, 1, "STRING");
    REFUSED("STRINGx", TD_HID_ERR_WORD, 1, "STRINGx");
    REFUSED("string x", TD_HID_ERR_WORD, 1, "string");
    REFUSED("STRING caf\xc3\xa9", TD_HID_ERR_CHAR, 1, "byte 0xC3");
    REFUSED("STRING a\tb", TD_HID_ERR_CHAR, 1, "byte 0x09");
    REFUSED("STRING a\rb", TD_HID_ERR_CHAR, 1, "byte 0x0D");
    REFUSED("STRING a\x7f", TD_HID_ERR_CHAR, 1, "byte 0x7F");
    {
        static const char nul[] = "ENTER\nSTRING a\0b\n";
        size_t c = 9;
        td_hid_error_t err;
        CHECK(td_hid_parse(nul, sizeof(nul) - 1U, s_ops, TD_HID_OPS_MAX, &c, &err) == TD_HID_ERR_CHAR &&
              err.line == 2 && !strcmp(err.detail, "byte 0x00") && c == 0);
    }
    /* REPEAT */
    REFUSED("REPEAT 1", TD_HID_ERR_REPEAT, 1, "REPEAT");
    REFUSED("REM x\nDEFAULT_DELAY 5\nREPEAT 1", TD_HID_ERR_REPEAT, 3, "REPEAT");
    REFUSED("ENTER\nREPEAT 0", TD_HID_ERR_NUMBER, 2, "0");
    REFUSED("ENTER\nREPEAT 101", TD_HID_ERR_NUMBER, 2, "101");
    REFUSED("ENTER\nREPEAT", TD_HID_ERR_FORM, 2, "REPEAT");
    REFUSED("ENTER\nREPEAT 2 x", TD_HID_ERR_FORM, 2, "x");
    CHECK(ACCEPTED("ENTER\nREPEAT 100") == 202);
    /* unknown words and the detail */
    REFUSED("ENTER\nTAB\nFOO", TD_HID_ERR_WORD, 3, "FOO");
    REFUSED("CTRL ALT DELET", TD_HID_ERR_WORD, 1, "DELET");
    REFUSED("GUI rr", TD_HID_ERR_WORD, 1, "rr");
    REFUSED("r", TD_HID_ERR_WORD, 1, "r");
    REFUSED("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789", TD_HID_ERR_WORD, 1, "ABCDEFGHIJKLMNOPQRSTUVWXYZ01234");
    REFUSED("GUI \xc3\xa9", TD_HID_ERR_WORD, 1, "??");
    REFUSED("ENTER\nSTRING ok\nENTER x\x01", TD_HID_ERR_WORD, 3, "x?");
}

static void test_limits(void)
{
    static char big[TD_HID_SCRIPT_MAX + 64U];
    size_t count = 0;
    td_hid_error_t err;
    /* line length: 255 bytes accepted (with or without CR), 256 refused */
    memset(big, 0, sizeof(big));
    memcpy(big, "REM ", 4);
    memset(big + 4, 'x', 251);
    CHECK(strlen(big) == 255U && ACCEPTED(big) == 0);
    strcat(big, "\r\n");
    CHECK(ACCEPTED(big) == 0);
    big[255] = 'x';
    big[256] = '\n';
    REFUSED(big, TD_HID_ERR_LINE, 1, "more than 255 bytes");
    memset(big, 0, sizeof(big));
    strcpy(big, "ENTER\n\nSTRING ");
    memset(big + strlen(big), 'a', 250);
    REFUSED(big, TD_HID_ERR_LINE, 3, "more than 255 bytes");
    /* script length: 8192 bytes accepted, 8193 refused before anything else */
    memset(big, 0, sizeof(big));
    for (size_t at = 0; at < TD_HID_SCRIPT_MAX; at += 128) {
        memset(big + at, ' ', 127);
        memcpy(big + at, "REM", 3);
        big[at + 127] = '\n';
    }
    CHECK(td_hid_parse(big, TD_HID_SCRIPT_MAX, s_ops, TD_HID_OPS_MAX, &count, &err) == TD_HID_OK && count == 0);
    count = 5;
    CHECK(td_hid_parse(big, TD_HID_SCRIPT_MAX + 1U, s_ops, TD_HID_OPS_MAX, &count, &err) == TD_HID_ERR_SCRIPT &&
          err.line == 0 && !strcmp(err.detail, "more than 8192 bytes") && count == 0);
    /* operation limit: 2048 accepted, one more refused at the line that overflows */
    memset(big, 0, sizeof(big));
    strcpy(big, "STRING ");
    memset(big + 7, 'a', 128);
    strcat(big, "\nREPEAT 7\n");  /* 256 * 8 = 2048 */
    CHECK(ACCEPTED(big) == TD_HID_OPS_MAX);
    strcat(big, "ENTER\n");
    REFUSED(big, TD_HID_ERR_OPS, 3, "ENTER");
    memset(big, 0, sizeof(big));
    strcpy(big, "REM\nSTRING ");
    memset(big + 11, 'b', 200);
    strcat(big, "\nREPEAT 100\n");
    REFUSED(big, TD_HID_ERR_OPS, 3, "REPEAT");
    /* a buffer below what the script needs */
    count = 7;
    CHECK(td_hid_parse("STRING abc", 10, s_ops, 5, &count, &err) == TD_HID_ERR_SPACE && err.line == 1 &&
          !strcmp(err.detail, "STRING") && count == 0);
    CHECK(td_hid_parse("STRING abc", 10, s_ops, 6, &count, &err) == TD_HID_OK && count == 6);
    CHECK(td_hid_parse("REM", 3, NULL, 0, &count, &err) == TD_HID_OK && count == 0);
    CHECK(td_hid_parse("ENTER", 5, NULL, 0, &count, &err) == TD_HID_ERR_SPACE);
    CHECK(td_hid_parse(NULL, 1, s_ops, 4, &count, &err) == TD_HID_ERR_ARG);
    CHECK(td_hid_parse("ENTER", 5, s_ops, 4, NULL, &err) == TD_HID_ERR_ARG);
    CHECK(td_hid_parse("FOO", 3, s_ops, 4, &count, NULL) == TD_HID_ERR_WORD && count == 0);
    /* the compiler writes no operation past cap */
    td_hid_op_t guard[8];
    memset(guard, 0xA5, sizeof(guard));
    CHECK(td_hid_parse("STRING abcdef", 13, guard, 3, &count, &err) == TD_HID_ERR_SPACE);
    for (size_t i = 3 * sizeof(td_hid_op_t); i < sizeof(guard); i++) { CHECK(((uint8_t *)guard)[i] == 0xA5); }
}

static void test_default_delay(void)
{
    size_t count = ACCEPTED("STRING a\nDEFAULT_DELAY 100\nSTRING b\nENTER\nDELAY 5\nREM\nDEFAULTDELAY 0\nTAB");
    CHECK(count == 11);
    CHECK(count == 11 && is_press(&s_ops[0], 0, 0x04) && s_ops[1].kind == TD_HID_OP_RELEASE &&
          is_press(&s_ops[2], 0, 0x05) && s_ops[3].kind == TD_HID_OP_RELEASE && is_delay(&s_ops[4], 100) &&
          is_press(&s_ops[5], 0, 0x28) && s_ops[6].kind == TD_HID_OP_RELEASE && is_delay(&s_ops[7], 100) &&
          is_delay(&s_ops[8], 5) && is_press(&s_ops[9], 0, 0x2B) && s_ops[10].kind == TD_HID_OP_RELEASE);
    CHECK(s_ops[4].line == 3 && s_ops[8].line == 5 && s_ops[9].line == 8);
}

static void test_repeat(void)
{
    size_t count = ACCEPTED("STRING ab\nREPEAT 3");
    CHECK(count == 16 && is_press(&s_ops[12], 0, 0x04) && is_press(&s_ops[14], 0, 0x05) && s_ops[15].line == 2 &&
          s_ops[3].line == 1);
    /* the repeated command keeps the default delay it was compiled with; REM and DEFAULT_DELAY are skipped */
    count = ACCEPTED("DEFAULT_DELAY 3\nENTER\nREM x\nDEFAULT_DELAY 7\nREPEAT 2\nTAB");
    CHECK(count == 12 && is_delay(&s_ops[2], 3) && is_press(&s_ops[3], 0, 0x28) && is_delay(&s_ops[5], 3) &&
          is_delay(&s_ops[8], 3) && is_press(&s_ops[9], 0, 0x2B) && is_delay(&s_ops[11], 7));
    count = ACCEPTED("DELAY 30\nREPEAT 2");
    CHECK(count == 3 && is_delay(&s_ops[0], 30) && is_delay(&s_ops[1], 30) && is_delay(&s_ops[2], 30));
    count = ACCEPTED("ENTER\nREPEAT 1\nREPEAT 2");  /* consecutive REPEATs repeat the same command */
    CHECK(count == 8 && is_press(&s_ops[6], 0, 0x28));
    count = ACCEPTED("DELAY 0\nREPEAT 5");
    CHECK(count == 0);
    count = ACCEPTED("CTRL ALT DELETE\nREPEAT 1");
    CHECK(count == 4 && s_ops[2].kind == TD_HID_OP_PRESS && s_ops[2].mods == 0x05 && s_ops[2].u.keys[0] == 0x4C);
}

static void test_combinations(void)
{
    size_t count = ACCEPTED("CTRL ALT DELETE");
    CHECK(count == 2 && is_press(&s_ops[0], TD_HID_MOD_CTRL | TD_HID_MOD_ALT, 0x4C) &&
          s_ops[1].kind == TD_HID_OP_RELEASE);
    count = ACCEPTED("GUI r");
    CHECK(count == 2 && is_press(&s_ops[0], TD_HID_MOD_GUI, 0x15));
    count = ACCEPTED("GUI R");
    CHECK(count == 2 && is_press(&s_ops[0], TD_HID_MOD_GUI | TD_HID_MOD_SHIFT, 0x15));
    count = ACCEPTED("WINDOWS CONTROL ;");
    CHECK(count == 2 && is_press(&s_ops[0], TD_HID_MOD_GUI | TD_HID_MOD_CTRL, 0x33));
    count = ACCEPTED("SHIFT");
    CHECK(count == 2 && is_press(&s_ops[0], TD_HID_MOD_SHIFT, 0));
    count = ACCEPTED("CTRL CONTROL c c C");  /* repeats count once; C adds SHIFT */
    CHECK(count == 2 && is_press(&s_ops[0], TD_HID_MOD_CTRL | TD_HID_MOD_SHIFT, 0x06));
    count = ACCEPTED("ALT F4\nCTRL SHIFT ESC");
    CHECK(count == 4 && is_press(&s_ops[0], TD_HID_MOD_ALT, 0x3D) &&
          is_press(&s_ops[2], TD_HID_MOD_CTRL | TD_HID_MOD_SHIFT, 0x29));
    count = ACCEPTED("UP LEFT");
    CHECK(count == 2 && s_ops[0].u.keys[0] == 0x52 && s_ops[0].u.keys[1] == 0x50 && s_ops[0].u.keys[2] == 0);
    /* roll-over: six keys pressed together, a seventh refused; modifiers never count */
    count = ACCEPTED("CTRL ALT SHIFT GUI a b c d e f");
    CHECK(count == 2 && s_ops[0].mods == 0x0F && s_ops[0].u.keys[5] == 0x09);
    REFUSED("SHIFT a b c d e f g", TD_HID_ERR_ROLLOVER, 1, "g");
    REFUSED("ENTER\nENTER TAB ESC SPACE UP DOWN LEFT", TD_HID_ERR_ROLLOVER, 2, "LEFT");
    CHECK(ACCEPTED("ENTER a a a a a a a a b c d e") == 2);
    /* live key combinations go through the same rules */
    td_hid_kbd_t k;
    td_hid_error_t err;
    CHECK(td_hid_parse_keys("CTRL ALT DELETE", 15, &k, &err) == TD_HID_OK && k.mods == 0x05 && k.keys[0] == 0x4C);
    CHECK(td_hid_parse_keys("enter", 5, &k, &err) == TD_HID_ERR_WORD && !strcmp(err.detail, "enter") &&
          k.mods == 0 && k.keys[0] == 0);
    CHECK(td_hid_parse_keys("SHIFT 1 2 3 4 5 6 7", 19, &k, &err) == TD_HID_ERR_ROLLOVER && k.keys[0] == 0);
    CHECK(td_hid_parse_keys("  ", 2, &k, &err) == TD_HID_ERR_FORM);
    CHECK(td_hid_parse_keys(NULL, 0, NULL, &err) == TD_HID_ERR_ARG);
    /* live text: as STRING */
    CHECK(td_hid_parse_text("Hi!", 3, s_ops, 6, &count, &err) == TD_HID_OK && count == 6 &&
          is_press(&s_ops[0], TD_HID_MOD_SHIFT, 0x0B) && is_press(&s_ops[4], TD_HID_MOD_SHIFT, 0x1E));
    CHECK(td_hid_parse_text("Hi!", 3, s_ops, 5, &count, &err) == TD_HID_ERR_SPACE && count == 0);
    CHECK(td_hid_parse_text("", 0, s_ops, 5, &count, &err) == TD_HID_ERR_FORM);
    CHECK(td_hid_parse_text("a\n", 2, s_ops, 8, &count, &err) == TD_HID_ERR_CHAR && !strcmp(err.detail, "byte 0x0A"));
}

/* ---- reports ---- */

static void test_encode(void)
{
    uint8_t out[16];
    size_t len = 99;
    td_hid_report_t r;
    memset(&r, 0, sizeof(r));
    r.kind = TD_HID_KEYBOARD;
    r.u.kbd.mods = 0x22;
    for (unsigned i = 0; i < TD_HID_KEYS; i++) { r.u.kbd.keys[i] = (uint8_t)(0x04 + i); }
    static const uint8_t boot[] = {0x22, 0, 4, 5, 6, 7, 8, 9}, report[] = {1, 0x22, 0, 4, 5, 6, 7, 8, 9};
    CHECK(td_hid_encode(&r, TD_HID_PROTO_BOOT, out, sizeof(out), &len) == TD_HID_OK && len == 8 &&
          !memcmp(out, boot, 8));
    CHECK(td_hid_encode(&r, TD_HID_PROTO_REPORT, out, sizeof(out), &len) == TD_HID_OK && len == 9 &&
          !memcmp(out, report, 9));
    CHECK(td_hid_encode(&r, TD_HID_PROTO_BOOT, out, 8, &len) == TD_HID_OK && len == TD_HID_BOOT_KEYBOARD_LEN);
    memset(out, 0xEE, sizeof(out));
    CHECK(td_hid_encode(&r, TD_HID_PROTO_BOOT, out, 7, &len) == TD_HID_ERR_SPACE && len == 0 && out[0] == 0xEE);
    CHECK(td_hid_encode(&r, TD_HID_PROTO_REPORT, out, 8, &len) == TD_HID_ERR_SPACE && out[0] == 0xEE);
    CHECK(td_hid_encode(&r, (td_hid_proto_t)2, out, sizeof(out), &len) == TD_HID_ERR_ARG);
    CHECK(td_hid_encode(NULL, TD_HID_PROTO_BOOT, out, sizeof(out), &len) == TD_HID_ERR_ARG);
    CHECK(td_hid_encode(&r, TD_HID_PROTO_BOOT, NULL, 0, &len) == TD_HID_ERR_ARG);
    CHECK(td_hid_encode(&r, TD_HID_PROTO_BOOT, out, sizeof(out), NULL) == TD_HID_ERR_ARG);
    memset(&r, 0, sizeof(r));
    r.kind = TD_HID_MOUSE;
    r.u.mouse.buttons = TD_HID_BUTTON_LEFT | TD_HID_BUTTON_MIDDLE;
    r.u.mouse.dx = -1;
    r.u.mouse.dy = 127;
    r.u.mouse.wheel = -127;
    static const uint8_t mouse[] = {2, 5, 0xFF, 0x7F, 0x81};
    CHECK(td_hid_encode(&r, TD_HID_PROTO_REPORT, out, sizeof(out), &len) == TD_HID_OK && len == 5 &&
          !memcmp(out, mouse, 5));
    CHECK(td_hid_encode(&r, TD_HID_PROTO_REPORT, out, 5, &len) == TD_HID_OK && len == TD_HID_MOUSE_LEN);
    memset(out, 0xEE, sizeof(out));
    len = 99;
    CHECK(td_hid_encode(&r, TD_HID_PROTO_BOOT, out, sizeof(out), &len) == TD_HID_ERR_BOOT && len == 0 &&
          out[0] == 0xEE);
    CHECK(td_hid_encode(&r, TD_HID_PROTO_REPORT, out, 4, &len) == TD_HID_ERR_SPACE && out[0] == 0xEE);
    r.u.mouse.buttons = 0x08;
    CHECK(td_hid_encode(&r, TD_HID_PROTO_REPORT, out, sizeof(out), &len) == TD_HID_ERR_RANGE);
    r.u.mouse.buttons = 0;
    r.u.mouse.dx = -128;
    CHECK(td_hid_encode(&r, TD_HID_PROTO_REPORT, out, sizeof(out), &len) == TD_HID_ERR_RANGE && out[0] == 0xEE);
    r.kind = (td_hid_kind_t)3;
    CHECK(td_hid_encode(&r, TD_HID_PROTO_REPORT, out, sizeof(out), &len) == TD_HID_ERR_ARG);
}

static void check_split(int32_t dx, int32_t dy, int32_t wheel, uint8_t buttons)
{
    static td_hid_report_t out[TD_HID_SPLIT_MAX + 1];
    size_t count = 0;
    CHECK(td_hid_mouse_split(dx, dy, wheel, buttons, out, TD_HID_SPLIT_MAX + 1, &count) == TD_HID_OK);
    int32_t sx = 0, sy = 0, sw = 0, m = 0;
    int32_t mags[3] = {abs(dx), abs(dy), abs(wheel)};
    for (int i = 0; i < 3; i++) { m = mags[i] > m ? mags[i] : m; }
    CHECK(count == (m ? (size_t)((m + 126) / 127) : 1U) && count >= 1 && count <= TD_HID_SPLIT_MAX);
    bool bounded = true;
    for (size_t i = 0; i < count && i < TD_HID_SPLIT_MAX; i++) {
        const td_hid_mouse_t *r = &out[i].u.mouse;
        bounded = bounded && out[i].kind == TD_HID_MOUSE && r->buttons == buttons && r->dx >= -127 &&
                  r->dx <= 127 && r->dy >= -127 && r->dy <= 127 && r->wheel >= -127 && r->wheel <= 127;
        sx += r->dx;
        sy += r->dy;
        sw += r->wheel;
    }
    CHECK(bounded && sx == dx && sy == dy && sw == wheel);
}

static void test_mouse_split(void)
{
    static td_hid_report_t out[TD_HID_SPLIT_MAX];
    size_t count = 0;
    CHECK(td_hid_mouse_split(1000, 0, 0, 0, out, TD_HID_SPLIT_MAX, &count) == TD_HID_OK && count == 8);
    check_split(1000, 0, 0, 0);
    check_split(-1000, 3, -5, TD_HID_BUTTON_LEFT);
    check_split(0, 0, 0, TD_HID_BUTTON_RIGHT);
    check_split(127, -127, 127, 0);
    check_split(128, 0, 0, 0);
    check_split(TD_HID_MOVE_MAX, -TD_HID_MOVE_MAX, 1, TD_HID_BUTTONS);
    for (int32_t v = -2000; v <= 2000; v += 7) { check_split(v, 2000 - v, v / 3, (uint8_t)(v & 7)); }
    CHECK(td_hid_mouse_split(127, 0, 0, 0, out, 1, &count) == TD_HID_OK && count == 1 && out[0].u.mouse.dx == 127);
    CHECK(td_hid_mouse_split(0, 0, 0, 1, out, 1, &count) == TD_HID_OK && count == 1 && out[0].u.mouse.buttons == 1 &&
          out[0].u.mouse.dx == 0);
    CHECK(td_hid_mouse_split(TD_HID_MOVE_MAX, 0, 0, 0, NULL, 0, &count) == TD_HID_ERR_SPACE &&
          count == TD_HID_SPLIT_MAX && TD_HID_SPLIT_MAX == 259);
    memset(out, 0xEE, sizeof(out));
    CHECK(td_hid_mouse_split(128, 0, 0, 0, out, 1, &count) == TD_HID_ERR_SPACE && count == 2 &&
          ((uint8_t *)out)[0] == 0xEE);
    CHECK(td_hid_mouse_split(TD_HID_MOVE_MAX + 1, 0, 0, 0, out, TD_HID_SPLIT_MAX, &count) == TD_HID_ERR_RANGE &&
          count == 0);
    CHECK(td_hid_mouse_split(0, INT32_MIN, 0, 0, out, TD_HID_SPLIT_MAX, &count) == TD_HID_ERR_RANGE);
    CHECK(td_hid_mouse_split(0, 0, -TD_HID_MOVE_MAX - 1, 0, out, TD_HID_SPLIT_MAX, &count) == TD_HID_ERR_RANGE);
    CHECK(td_hid_mouse_split(0, 0, 0, 0x08, out, TD_HID_SPLIT_MAX, &count) == TD_HID_ERR_RANGE);
    CHECK(td_hid_mouse_split(0, 0, 0, 0, out, 1, NULL) == TD_HID_ERR_ARG);
}

/* ---- interpreter ---- */

typedef struct {
    uint32_t t;
    td_hid_report_t r;
} rec_t;

static bool released(const td_hid_report_t *r)
{
    static const td_hid_kbd_t zero;
    return r->kind == TD_HID_KEYBOARD && !memcmp(&r->u.kbd, &zero, sizeof(zero));
}

static bool same_report(const td_hid_report_t *a, const td_hid_report_t *b)
{
    if (a->kind != b->kind) { return false; }
    if (a->kind == TD_HID_KEYBOARD) { return a->u.kbd.mods == b->u.kbd.mods && !memcmp(a->u.kbd.keys, b->u.kbd.keys, TD_HID_KEYS); }
    return a->u.mouse.buttons == b->u.mouse.buttons && a->u.mouse.dx == b->u.mouse.dx &&
           a->u.mouse.dy == b->u.mouse.dy && a->u.mouse.wheel == b->u.mouse.wheel;
}

/* Runs ops from start; each call comes late by a pseudo-random 0..late ms, and every few steps an early call checks
 * that nothing is sent before the wake time. */
static size_t collect(const td_hid_op_t *ops, size_t count, uint32_t start, unsigned late, rec_t *recs, size_t max,
                      uint32_t *end)
{
    td_hid_run_t run;
    uint32_t now = start, wake = 0, seed = 12345;
    size_t n = 0;
    td_hid_run_start(&run, ops, count, start);
    for (unsigned guard = 0; guard < 100000U; guard++) {
        td_hid_report_t r;
        td_hid_step_t s = td_hid_run_step(&run, now, &r, &wake);
        if (s == TD_HID_STEP_DONE) {
            CHECK(wake == now);
            break;
        }
        if (s == TD_HID_STEP_REPORT) {
            CHECK(n < max && wake - now >= TD_HID_POLL_MS);
            if (n < max) {
                recs[n].t = now;
                recs[n].r = r;
                n++;
            }
        } else {
            CHECK((int32_t)(wake - now) > 0);
        }
        if (late && (int32_t)(wake - now) > 1) {  /* too early: nothing */
            uint32_t w2 = 0;
            CHECK(td_hid_run_step(&run, wake - 1U, &r, &w2) == TD_HID_STEP_WAIT && w2 == wake);
        }
        seed = seed * 1103515245U + 12345U;
        now = wake + (late ? (seed >> 16) % (late + 1U) : 0U);
    }
    if (end) { *end = now; }
    return n;
}

static void test_timing(void)
{
    static rec_t recs[64];
    size_t count = ACCEPTED("STRING aA\nDELAY 100\nCTRL ALT DELETE\nDEFAULT_DELAY 40\nTAB\nDELAY 9");
    CHECK(count == 11);
    uint32_t end = 0;
    size_t n = collect(s_ops, count, 0, 0, recs, 64, &end);
    static const uint32_t want_t[] = {0, 10, 20, 30, 140, 150, 160, 170};
    CHECK(n == 8);
    for (size_t i = 0; i < n && i < 8; i++) {
        CHECK(recs[i].t == want_t[i]);
        CHECK((i % 2 == 0) == !released(&recs[i].r));  /* press, then release */
    }
    CHECK(end == 170 + 10 + 40 + 9);
    CHECK(recs[0].r.u.kbd.keys[0] == 0x04 && recs[0].r.u.kbd.mods == 0);
    CHECK(recs[2].r.u.kbd.keys[0] == 0x04 && recs[2].r.u.kbd.mods == TD_HID_MOD_SHIFT);
    CHECK(recs[4].r.u.kbd.keys[0] == 0x4C && recs[4].r.u.kbd.mods == 0x05);
    /* late callers, a clock that wraps: every report still held at least one poll period, delays kept */
    for (unsigned late = 1; late <= 25; late += 6) {
        rec_t lr[64];
        size_t ln = collect(s_ops, count, 0xFFFFFF00U, late, lr, 64, NULL);
        CHECK(ln == 8);
        for (size_t i = 1; i < ln; i++) {
            uint32_t gap = lr[i].t - lr[i - 1].t;
            CHECK(gap >= TD_HID_POLL_MS && same_report(&lr[i].r, &recs[i].r));
        }
        CHECK(ln == 8 && lr[4].t - lr[3].t >= TD_HID_POLL_MS + 100U);
    }
    /* the run's line follows the script */
    td_hid_run_t run;
    td_hid_report_t r;
    uint32_t wake;
    td_hid_run_start(&run, s_ops, count, 50);
    CHECK(run.line == 0 && td_hid_run_step(&run, 49, &r, &wake) == TD_HID_STEP_WAIT && wake == 50);
    CHECK(td_hid_run_step(&run, 50, &r, &wake) == TD_HID_STEP_REPORT && run.line == 1 && wake == 60);
    CHECK(td_hid_run_step(&run, 60, &r, &wake) == TD_HID_STEP_REPORT && run.reports == 2);
    CHECK(td_hid_run_step(NULL, 60, &r, &wake) == TD_HID_STEP_DONE);
    /* an empty program, and a zeroed run, are finished at once */
    td_hid_run_start(&run, s_ops, 0, 7);
    CHECK(td_hid_run_step(&run, 7, &r, &wake) == TD_HID_STEP_DONE);
    memset(&run, 0, sizeof(run));
    CHECK(td_hid_run_step(&run, 123, &r, &wake) == TD_HID_STEP_DONE && wake == 123);
}

static void stop_after(const td_hid_op_t *ops, size_t count, unsigned steps)
{
    td_hid_run_t run;
    td_hid_report_t r;
    uint32_t now = 1000, wake = 0;
    td_hid_run_start(&run, ops, count, now);
    for (unsigned i = 0; i < steps; i++) {
        if (td_hid_run_step(&run, now, &r, &wake) == TD_HID_STEP_DONE) { break; }
        now = wake;
    }
    td_hid_run_stop(&run);
    td_hid_run_stop(&run);  /* a second stop changes nothing */
    uint32_t before = run.reports;
    memset(&r, 0xEE, sizeof(r));
    CHECK(td_hid_run_step(&run, now - 5U, &r, &wake) == TD_HID_STEP_REPORT && released(&r));  /* at once */
    CHECK(run.reports == before + 1U);
    for (unsigned i = 0; i < 5; i++) {
        CHECK(td_hid_run_step(&run, now + i * 1000U, &r, &wake) == TD_HID_STEP_DONE);
    }
    td_hid_run_stop(&run);
    CHECK(td_hid_run_step(&run, now + 9000U, &r, &wake) == TD_HID_STEP_DONE && run.reports == before + 1U);
}

static void test_stop(void)
{
    size_t count = ACCEPTED("STRING abc\nDELAY 500\nCTRL ALT DELETE\nSTRING xyz");
    CHECK(count == 15);
    for (unsigned steps = 0; steps <= 20; steps++) { stop_after(s_ops, count, steps); }  /* every state */
    td_hid_run_t run;
    memset(&run, 0, sizeof(run));
    td_hid_report_t r;
    uint32_t wake;
    td_hid_run_stop(&run);
    CHECK(td_hid_run_step(&run, 0, &r, &wake) == TD_HID_STEP_REPORT && released(&r));
    CHECK(td_hid_run_step(&run, 0, &r, &wake) == TD_HID_STEP_DONE);
    td_hid_run_stop(NULL);
}

static void test_two_runs(void)
{
    static td_hid_op_t a[64], b[64];
    static rec_t ra[64], rb[64], ia[64], ib[64];
    size_t na = 0, nb = 0;
    CHECK(td_hid_parse("STRING Hi\nDELAY 15\nENTER", 24, a, 64, &na, NULL) == TD_HID_OK);
    CHECK(td_hid_parse("DEFAULT_DELAY 3\nGUI r\nSTRING x", 30, b, 64, &nb, NULL) == TD_HID_OK);
    size_t ca = collect(a, na, 0, 0, ra, 64, NULL), cb = collect(b, nb, 0, 0, rb, 64, NULL);
    td_hid_run_t x, y;
    td_hid_run_start(&x, a, na, 0);
    td_hid_run_start(&y, b, nb, 0);
    uint32_t now = 0, wx = 0, wy = 0;
    size_t kx = 0, ky = 0;
    bool dx = false, dy = false;
    for (unsigned guard = 0; guard < 1000U && !(dx && dy); guard++) {
        td_hid_report_t r;
        if (!dx && (int32_t)(now - wx) >= 0) {
            td_hid_step_t s = td_hid_run_step(&x, now, &r, &wx);
            if (s == TD_HID_STEP_REPORT && kx < 64) { ia[kx].t = now; ia[kx++].r = r; }
            dx = s == TD_HID_STEP_DONE;
        }
        if (!dy && (int32_t)(now - wy) >= 0) {
            td_hid_step_t s = td_hid_run_step(&y, now, &r, &wy);
            if (s == TD_HID_STEP_REPORT && ky < 64) { ib[ky].t = now; ib[ky++].r = r; }
            dy = s == TD_HID_STEP_DONE;
        }
        now++;
    }
    CHECK(dx && dy && kx == ca && ky == cb && ca == 6 && cb == 4);
    for (size_t i = 0; i < kx && i < ca; i++) { CHECK(ia[i].t == ra[i].t && same_report(&ia[i].r, &ra[i].r)); }
    for (size_t i = 0; i < ky && i < cb; i++) { CHECK(ib[i].t == rb[i].t && same_report(&ib[i].r, &rb[i].r)); }
}

/* ---- dry run and hash ---- */

static void test_hash(const char *sample, const char *trace_line)
{
    CHECK(td_hid_fnv1a(TD_HID_FNV_OFFSET, NULL, 0) == 0x811c9dc5U);
    CHECK(td_hid_fnv1a(TD_HID_FNV_OFFSET, (const uint8_t *)"a", 1) == 0xe40c292cU);
    CHECK(td_hid_fnv1a(TD_HID_FNV_OFFSET, (const uint8_t *)"foobar", 6) == 0xbf9cf968U);
    static char text[TD_HID_SCRIPT_MAX + 1U];
    FILE *f = fopen(sample, "rb");
    CHECK(f != NULL);
    if (!f) { return; }
    size_t len = fread(text, 1, sizeof(text), f);
    fclose(f);
    size_t count = 0;
    td_hid_error_t err;
    CHECK(td_hid_parse(text, len, s_ops, TD_HID_OPS_MAX, &count, &err) == TD_HID_OK);
    uint32_t reports = 0, ms = 0;
    uint32_t hash = td_hid_dry(s_ops, count, NULL, NULL, &reports, &ms);
    char want[32];
    snprintf(want, sizeof(want), "hash %08lx", (unsigned long)SAMPLE_HASH);
    if (hash != SAMPLE_HASH || reports != SAMPLE_REPORTS || ms != SAMPLE_MS) {
        fprintf(stderr, "sample: hash %08lx reports %lu ms %lu\n", (unsigned long)hash, (unsigned long)reports,
                (unsigned long)ms);
    }
    CHECK(hash == SAMPLE_HASH && reports == SAMPLE_REPORTS && ms == SAMPLE_MS);
    CHECK(!strcmp(trace_line, want));
    CHECK(td_hid_dry(s_ops, count, NULL, NULL, NULL, NULL) == hash);  /* deterministic */
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: test_hid SAMPLE.ds TRACE_LAST_LINE\n");
        return 2;
    }
    test_ascii();
    test_names();
    test_commands();
    test_limits();
    test_default_delay();
    test_repeat();
    test_combinations();
    test_encode();
    test_mouse_split();
    test_timing();
    test_stop();
    test_two_runs();
    test_hash(argv[1], argv[2]);
    if (s_failed) {
        fprintf(stderr, "FAIL td_hid: %u of %u checks failed\n", s_failed, s_checks);
        return 1;
    }
    printf("PASS td_hid unit: %u checks (key table, compiler, limits, timing, stop, encodings, mouse, hash)\n",
           s_checks);
    return 0;
}
