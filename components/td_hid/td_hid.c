/* td_hid: key table, report encodings, DuckyScript subset compiler and interpreter (see td_hid.h). Pure C11, no
 * malloc, no static mutable state. */
#include "td_hid.h"
#include <string.h>

/* ---- the key table: the only source of characters, key names and modifier names ---- */

#define S TD_HID_MOD_SHIFT
#define CH(c, usage, mods) [(c) - 0x20] = {(usage), (mods)}

/* Printable ASCII, US layout: usage (HID keyboard page) and SHIFT when the character needs it. */
static const struct {
    uint8_t usage, mods;
} s_ascii[0x7F - 0x20] = {
    CH(' ', 0x2C, 0), CH('!', 0x1E, S), CH('"', 0x34, S), CH('#', 0x20, S), CH('$', 0x21, S), CH('%', 0x22, S),
    CH('&', 0x24, S), CH('\'', 0x34, 0), CH('(', 0x26, S), CH(')', 0x27, S), CH('*', 0x25, S), CH('+', 0x2E, S),
    CH(',', 0x36, 0), CH('-', 0x2D, 0), CH('.', 0x37, 0), CH('/', 0x38, 0),
    CH('0', 0x27, 0), CH('1', 0x1E, 0), CH('2', 0x1F, 0), CH('3', 0x20, 0), CH('4', 0x21, 0), CH('5', 0x22, 0),
    CH('6', 0x23, 0), CH('7', 0x24, 0), CH('8', 0x25, 0), CH('9', 0x26, 0),
    CH(':', 0x33, S), CH(';', 0x33, 0), CH('<', 0x36, S), CH('=', 0x2E, 0), CH('>', 0x37, S), CH('?', 0x38, S),
    CH('@', 0x1F, S),
    CH('A', 0x04, S), CH('B', 0x05, S), CH('C', 0x06, S), CH('D', 0x07, S), CH('E', 0x08, S), CH('F', 0x09, S),
    CH('G', 0x0A, S), CH('H', 0x0B, S), CH('I', 0x0C, S), CH('J', 0x0D, S), CH('K', 0x0E, S), CH('L', 0x0F, S),
    CH('M', 0x10, S), CH('N', 0x11, S), CH('O', 0x12, S), CH('P', 0x13, S), CH('Q', 0x14, S), CH('R', 0x15, S),
    CH('S', 0x16, S), CH('T', 0x17, S), CH('U', 0x18, S), CH('V', 0x19, S), CH('W', 0x1A, S), CH('X', 0x1B, S),
    CH('Y', 0x1C, S), CH('Z', 0x1D, S),
    CH('[', 0x2F, 0), CH('\\', 0x31, 0), CH(']', 0x30, 0), CH('^', 0x23, S), CH('_', 0x2D, S), CH('`', 0x35, 0),
    CH('a', 0x04, 0), CH('b', 0x05, 0), CH('c', 0x06, 0), CH('d', 0x07, 0), CH('e', 0x08, 0), CH('f', 0x09, 0),
    CH('g', 0x0A, 0), CH('h', 0x0B, 0), CH('i', 0x0C, 0), CH('j', 0x0D, 0), CH('k', 0x0E, 0), CH('l', 0x0F, 0),
    CH('m', 0x10, 0), CH('n', 0x11, 0), CH('o', 0x12, 0), CH('p', 0x13, 0), CH('q', 0x14, 0), CH('r', 0x15, 0),
    CH('s', 0x16, 0), CH('t', 0x17, 0), CH('u', 0x18, 0), CH('v', 0x19, 0), CH('w', 0x1A, 0), CH('x', 0x1B, 0),
    CH('y', 0x1C, 0), CH('z', 0x1D, 0),
    CH('{', 0x2F, S), CH('|', 0x31, S), CH('}', 0x30, S), CH('~', 0x35, S),
};

/* DuckyScript key names (usage) and modifier names (modifier bit). Upper case only. */
static const td_hid_name_t s_names[] = {
    {"ENTER", 0x28, 0}, {"ESC", 0x29, 0}, {"ESCAPE", 0x29, 0}, {"BACKSPACE", 0x2A, 0}, {"TAB", 0x2B, 0},
    {"SPACE", 0x2C, 0}, {"CAPSLOCK", 0x39, 0},
    {"F1", 0x3A, 0}, {"F2", 0x3B, 0}, {"F3", 0x3C, 0}, {"F4", 0x3D, 0}, {"F5", 0x3E, 0}, {"F6", 0x3F, 0},
    {"F7", 0x40, 0}, {"F8", 0x41, 0}, {"F9", 0x42, 0}, {"F10", 0x43, 0}, {"F11", 0x44, 0}, {"F12", 0x45, 0},
    {"PRINTSCREEN", 0x46, 0}, {"INSERT", 0x49, 0}, {"HOME", 0x4A, 0}, {"PAGEUP", 0x4B, 0}, {"DELETE", 0x4C, 0},
    {"END", 0x4D, 0}, {"PAGEDOWN", 0x4E, 0},
    {"RIGHT", 0x4F, 0}, {"RIGHTARROW", 0x4F, 0}, {"LEFT", 0x50, 0}, {"LEFTARROW", 0x50, 0},
    {"DOWN", 0x51, 0}, {"DOWNARROW", 0x51, 0}, {"UP", 0x52, 0}, {"UPARROW", 0x52, 0},
    {"MENU", 0x65, 0}, {"APP", 0x65, 0},
    {"CTRL", 0, TD_HID_MOD_CTRL}, {"CONTROL", 0, TD_HID_MOD_CTRL}, {"SHIFT", 0, TD_HID_MOD_SHIFT},
    {"ALT", 0, TD_HID_MOD_ALT}, {"GUI", 0, TD_HID_MOD_GUI}, {"WINDOWS", 0, TD_HID_MOD_GUI},
};

#undef CH
#undef S

/* The commands; a line whose first word is none of these is a key line. */
typedef enum { CMD_REM, CMD_STRING, CMD_DELAY, CMD_DEFAULT, CMD_REPEAT } cmd_t;
static const struct {
    const char *name;
    cmd_t cmd;
    uint16_t min, max;  /* the number argument's range (commands with a number) */
} s_commands[] = {
    {"REM", CMD_REM, 0, 0},
    {"STRING", CMD_STRING, 0, 0},
    {"DELAY", CMD_DELAY, 0, TD_HID_DELAY_MAX},
    {"DEFAULT_DELAY", CMD_DEFAULT, 0, TD_HID_DELAY_MAX},
    {"DEFAULTDELAY", CMD_DEFAULT, 0, TD_HID_DELAY_MAX},
    {"REPEAT", CMD_REPEAT, 1, TD_HID_REPEAT_MAX},
};

static const char *const s_err_names[] = {
    [TD_HID_OK] = "ok", [TD_HID_ERR_ARG] = "bad argument", [TD_HID_ERR_SPACE] = "buffer too small",
    [TD_HID_ERR_SCRIPT] = "script too long", [TD_HID_ERR_LINE] = "line too long",
    [TD_HID_ERR_WORD] = "unknown word", [TD_HID_ERR_FORM] = "missing or extra word",
    [TD_HID_ERR_NUMBER] = "bad number", [TD_HID_ERR_CHAR] = "character not typable",
    [TD_HID_ERR_ROLLOVER] = "more than six keys", [TD_HID_ERR_REPEAT] = "nothing to repeat",
    [TD_HID_ERR_OPS] = "too many operations", [TD_HID_ERR_RANGE] = "value out of range",
    [TD_HID_ERR_BOOT] = "no boot-protocol form",
};

const td_hid_name_t *td_hid_names(size_t *count)
{
    if (count) { *count = sizeof(s_names) / sizeof(s_names[0]); }
    return s_names;
}

static bool word_is(const char *word, size_t len, const char *name)
{
    return strlen(name) == len && memcmp(word, name, len) == 0;
}

const td_hid_name_t *td_hid_name_find(const char *word, size_t len)
{
    if (!word) { return NULL; }
    for (size_t i = 0; i < sizeof(s_names) / sizeof(s_names[0]); i++) {
        if (word_is(word, len, s_names[i].name)) { return &s_names[i]; }
    }
    return NULL;
}

bool td_hid_ascii(char c, uint8_t *usage, uint8_t *mods)
{
    unsigned char u = (unsigned char)c;
    if (u < 0x20U || u > 0x7EU) { return false; }
    if (usage) { *usage = s_ascii[u - 0x20U].usage; }
    if (mods) { *mods = s_ascii[u - 0x20U].mods; }
    return true;
}

const char *td_hid_err_name(td_hid_err_t err)
{
    if ((unsigned)err >= sizeof(s_err_names) / sizeof(s_err_names[0]) || !s_err_names[err]) { return "unknown"; }
    return s_err_names[err];
}

/* ---- refusals ---- */

/* Records a refusal: the word (truncated, non-printable bytes as '?') as the detail. */
static td_hid_err_t fail(td_hid_error_t *err, td_hid_err_t code, uint32_t line, const char *word, size_t len)
{
    if (err) {
        size_t n = len < TD_HID_DETAIL_MAX - 1U ? len : TD_HID_DETAIL_MAX - 1U;
        err->code = code;
        err->line = line;
        for (size_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)word[i];
            err->detail[i] = c >= 0x20U && c < 0x7FU ? (char)c : '?';
        }
        err->detail[n] = 0;
    }
    return code;
}

static td_hid_err_t fail_text(td_hid_error_t *err, td_hid_err_t code, uint32_t line, const char *text)
{
    return fail(err, code, line, text, strlen(text));
}

/* "<prefix><decimal>" as the detail, e.g. "more than 255 bytes" is "more than " 255 " bytes". */
static td_hid_err_t fail_number(td_hid_error_t *err, td_hid_err_t code, uint32_t line, const char *prefix,
                                unsigned long value, const char *suffix)
{
    char text[TD_HID_DETAIL_MAX], digits[12];
    size_t n = 0, d = 0;
    do {
        digits[d++] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value && d < sizeof(digits));
    for (const char *p = prefix; *p && n + 1U < sizeof(text); p++) { text[n++] = *p; }
    while (d && n + 1U < sizeof(text)) { text[n++] = digits[--d]; }
    for (const char *p = suffix; *p && n + 1U < sizeof(text); p++) { text[n++] = *p; }
    return fail(err, code, line, text, n);
}

/* "byte 0xHH" for an untypable byte. */
static td_hid_err_t fail_byte(td_hid_error_t *err, uint32_t line, unsigned char c)
{
    static const char hex[] = "0123456789ABCDEF";
    char text[] = "byte 0x00";
    text[7] = hex[c >> 4];
    text[8] = hex[c & 15U];
    return fail(err, TD_HID_ERR_CHAR, line, text, sizeof(text) - 1U);
}

/* ---- compiler ---- */

typedef struct {
    td_hid_op_t *ops;
    size_t cap, count;
    uint32_t line;
    td_hid_error_t *err;
} out_t;

static td_hid_err_t emit(out_t *o, const td_hid_op_t *op, const char *word, size_t wl)
{
    if (o->count >= TD_HID_OPS_MAX) {
        return fail(o->err, TD_HID_ERR_OPS, o->line, word, wl);
    }
    if (o->count >= o->cap) {
        return fail(o->err, TD_HID_ERR_SPACE, o->line, word, wl);
    }
    o->ops[o->count] = *op;
    o->ops[o->count].line = (uint16_t)o->line;
    o->count++;
    return TD_HID_OK;
}

/* One press of the key set, then one release. */
static td_hid_err_t tap(out_t *o, const td_hid_kbd_t *k, const char *word, size_t wl)
{
    td_hid_op_t op;
    memset(&op, 0, sizeof(op));
    op.kind = TD_HID_OP_PRESS;
    op.mods = k->mods;
    memcpy(op.u.keys, k->keys, TD_HID_KEYS);
    td_hid_err_t rc = emit(o, &op, word, wl);
    if (rc) { return rc; }
    memset(&op, 0, sizeof(op));
    op.kind = TD_HID_OP_RELEASE;
    return emit(o, &op, word, wl);
}

static td_hid_err_t delay(out_t *o, unsigned ms, const char *word, size_t wl)
{
    td_hid_op_t op;
    if (!ms) { return TD_HID_OK; }
    memset(&op, 0, sizeof(op));
    op.kind = TD_HID_OP_DELAY;
    op.u.ms = (uint16_t)ms;
    return emit(o, &op, word, wl);
}

/* Each byte of s[0..n) typed through the ASCII table; word names the command in a limit refusal. */
static td_hid_err_t type_text(out_t *o, const char *s, size_t n, const char *word, size_t wl)
{
    if (!n) { return fail_text(o->err, TD_HID_ERR_FORM, o->line, "empty text"); }
    for (size_t i = 0; i < n; i++) {
        td_hid_kbd_t k;
        memset(&k, 0, sizeof(k));
        if (!td_hid_ascii(s[i], &k.keys[0], &k.mods)) { return fail_byte(o->err, o->line, (unsigned char)s[i]); }
        td_hid_err_t rc = tap(o, &k, word, wl);
        if (rc) { return rc; }
    }
    return TD_HID_OK;
}

static bool is_blank(char c) { return c == ' ' || c == '\t'; }

/* The next word of s[0..n) from *at; false when only blanks remain. */
static bool next_word(const char *s, size_t n, size_t *at, const char **w, size_t *wl)
{
    size_t i = *at;
    while (i < n && is_blank(s[i])) { i++; }
    if (i == n) {
        *at = i;
        return false;
    }
    size_t b = i;
    while (i < n && !is_blank(s[i])) { i++; }
    *w = s + b;
    *wl = i - b;
    *at = i;
    return true;
}

/* The words of one key line into a key set: the first a name, later ones a name or one ASCII character. */
static td_hid_err_t combo(const char *s, size_t n, uint32_t line, td_hid_kbd_t *k, td_hid_error_t *err)
{
    size_t at = 0, used = 0, wl = 0;
    const char *w = NULL;
    bool first = true;
    memset(k, 0, sizeof(*k));
    while (next_word(s, n, &at, &w, &wl)) {
        uint8_t usage = 0, mods = 0;
        const td_hid_name_t *e = td_hid_name_find(w, wl);
        if (e) {
            usage = e->usage;
            mods = e->mods;
        } else if (first || wl != 1 || !td_hid_ascii(w[0], &usage, &mods)) {
            return fail(err, TD_HID_ERR_WORD, line, w, wl);
        }
        first = false;
        k->mods |= mods;
        if (!usage || memchr(k->keys, usage, used)) { continue; }
        if (used == TD_HID_KEYS) { return fail(err, TD_HID_ERR_ROLLOVER, line, w, wl); }
        k->keys[used++] = usage;
    }
    if (first) { return fail_text(err, TD_HID_ERR_FORM, line, "no keys"); }
    return TD_HID_OK;
}

/* A decimal number within [min, max]: digits only, no sign. */
static td_hid_err_t number(const char *w, size_t wl, unsigned min, unsigned max, uint32_t line, unsigned *v,
                           td_hid_error_t *err)
{
    unsigned long x = 0;
    for (size_t i = 0; i < wl; i++) {
        if (w[i] < '0' || w[i] > '9') { return fail(err, TD_HID_ERR_NUMBER, line, w, wl); }
        if (x <= max) { x = x * 10U + (unsigned long)(w[i] - '0'); }
    }
    if (!wl || x < min || x > max) { return fail(err, TD_HID_ERR_NUMBER, line, w, wl); }
    *v = (unsigned)x;
    return TD_HID_OK;
}

typedef struct {
    out_t o;
    unsigned default_ms;
    size_t last_start, last_end;  /* the operations of the last STRING, DELAY or key line */
    bool have_last;
} parser_t;

static td_hid_err_t parse_line(parser_t *p, const char *s, size_t n)
{
    size_t at = 0, wl = 0, al = 0;
    const char *w = NULL, *a = NULL;
    td_hid_err_t rc;
    size_t start = p->o.count;
    if (!next_word(s, n, &at, &w, &wl)) { return TD_HID_OK; }  /* blank line */
    size_t c = 0;
    while (c < sizeof(s_commands) / sizeof(s_commands[0]) && !word_is(w, wl, s_commands[c].name)) { c++; }
    if (c == sizeof(s_commands) / sizeof(s_commands[0])) {  /* a key line */
        td_hid_kbd_t k;
        rc = combo(s, n, p->o.line, &k, p->o.err);
        if (!rc) { rc = tap(&p->o, &k, w, wl); }
        if (!rc) { rc = delay(&p->o, p->default_ms, w, wl); }
    } else if (s_commands[c].cmd == CMD_REM) {
        return TD_HID_OK;
    } else if (s_commands[c].cmd == CMD_STRING) {
        if (at >= n || s[at] != ' ') { return fail(p->o.err, TD_HID_ERR_FORM, p->o.line, w, wl); }
        rc = type_text(&p->o, s + at + 1U, n - at - 1U, w, wl);
        if (!rc) { rc = delay(&p->o, p->default_ms, w, wl); }
    } else {
        unsigned v = 0;
        if (!next_word(s, n, &at, &a, &al)) { return fail(p->o.err, TD_HID_ERR_FORM, p->o.line, w, wl); }
        rc = number(a, al, s_commands[c].min, s_commands[c].max, p->o.line, &v, p->o.err);
        if (rc) { return rc; }
        if (next_word(s, n, &at, &a, &al)) { return fail(p->o.err, TD_HID_ERR_FORM, p->o.line, a, al); }
        if (s_commands[c].cmd == CMD_DEFAULT) {
            p->default_ms = v;
            return TD_HID_OK;
        }
        if (s_commands[c].cmd == CMD_REPEAT) {
            if (!p->have_last) { return fail(p->o.err, TD_HID_ERR_REPEAT, p->o.line, w, wl); }
            for (unsigned r = 0; r < v; r++) {
                for (size_t i = p->last_start; i < p->last_end; i++) {
                    td_hid_op_t op = p->o.ops[i];
                    rc = emit(&p->o, &op, w, wl);
                    if (rc) { return rc; }
                }
            }
            return TD_HID_OK;  /* REPEAT itself is never what a later REPEAT repeats */
        }
        rc = delay(&p->o, v, w, wl);  /* DELAY: no default delay after it */
    }
    if (rc) { return rc; }
    p->last_start = start;
    p->last_end = p->o.count;
    p->have_last = true;
    return TD_HID_OK;
}

static void clear_error(td_hid_error_t *err)
{
    if (err) { memset(err, 0, sizeof(*err)); }
}

td_hid_err_t td_hid_parse(const char *text, size_t len, td_hid_op_t *ops, size_t cap, size_t *count,
                          td_hid_error_t *err)
{
    clear_error(err);
    if (count) { *count = 0; }
    if (!count || (!text && len) || (!ops && cap)) { return fail_text(err, TD_HID_ERR_ARG, 0, "argument"); }
    if (len > TD_HID_SCRIPT_MAX) {
        return fail_number(err, TD_HID_ERR_SCRIPT, 0, "more than ", TD_HID_SCRIPT_MAX, " bytes");
    }
    parser_t p;
    memset(&p, 0, sizeof(p));
    p.o.ops = ops;
    p.o.cap = cap;
    p.o.err = err;
    for (size_t at = 0; at < len;) {
        size_t end = at;
        while (end < len && text[end] != '\n') { end++; }
        size_t n = end - at;
        if (n && text[at + n - 1U] == '\r') { n--; }
        p.o.line++;
        if (n > TD_HID_LINE_MAX) {
            return fail_number(err, TD_HID_ERR_LINE, p.o.line, "more than ", TD_HID_LINE_MAX, " bytes");
        }
        td_hid_err_t rc = parse_line(&p, text + at, n);
        if (rc) { return rc; }
        at = end + 1U;
    }
    *count = p.o.count;
    return TD_HID_OK;
}

td_hid_err_t td_hid_parse_keys(const char *text, size_t len, td_hid_kbd_t *out, td_hid_error_t *err)
{
    clear_error(err);
    if (!out || (!text && len)) { return fail_text(err, TD_HID_ERR_ARG, 0, "argument"); }
    memset(out, 0, sizeof(*out));
    if (len > TD_HID_LINE_MAX) { return fail_number(err, TD_HID_ERR_LINE, 0, "more than ", TD_HID_LINE_MAX, " bytes"); }
    td_hid_err_t rc = combo(text, len, 0, out, err);
    if (rc) { memset(out, 0, sizeof(*out)); }
    return rc;
}

td_hid_err_t td_hid_parse_text(const char *text, size_t len, td_hid_op_t *ops, size_t cap, size_t *count,
                               td_hid_error_t *err)
{
    clear_error(err);
    if (count) { *count = 0; }
    if (!count || (!text && len) || (!ops && cap)) { return fail_text(err, TD_HID_ERR_ARG, 0, "argument"); }
    if (len > TD_HID_LINE_MAX) { return fail_number(err, TD_HID_ERR_LINE, 0, "more than ", TD_HID_LINE_MAX, " bytes"); }
    out_t o = {ops, cap, 0, 0, err};
    td_hid_err_t rc = type_text(&o, text, len, "text", 4);
    if (!rc) { *count = o.count; }
    return rc;
}

/* ---- reports ---- */

td_hid_err_t td_hid_encode(const td_hid_report_t *r, td_hid_proto_t proto, uint8_t *out, size_t size, size_t *len)
{
    uint8_t b[TD_HID_REPORT_MAX];
    size_t n = 0;
    if (len) { *len = 0; }
    if (!r || !out || !len || (proto != TD_HID_PROTO_BOOT && proto != TD_HID_PROTO_REPORT)) { return TD_HID_ERR_ARG; }
    if (r->kind == TD_HID_KEYBOARD) {
        if (proto == TD_HID_PROTO_REPORT) { b[n++] = TD_HID_ID_KEYBOARD; }
        b[n++] = r->u.kbd.mods;
        b[n++] = 0;
        memcpy(b + n, r->u.kbd.keys, TD_HID_KEYS);
        n += TD_HID_KEYS;
    } else if (r->kind == TD_HID_MOUSE) {
        const td_hid_mouse_t *m = &r->u.mouse;
        if (proto != TD_HID_PROTO_REPORT) { return TD_HID_ERR_BOOT; }
        if ((m->buttons & ~TD_HID_BUTTONS) || m->dx < -TD_HID_STEP_MAX || m->dy < -TD_HID_STEP_MAX ||
            m->wheel < -TD_HID_STEP_MAX) {
            return TD_HID_ERR_RANGE;
        }
        b[n++] = TD_HID_ID_MOUSE;
        b[n++] = m->buttons;
        b[n++] = (uint8_t)m->dx;
        b[n++] = (uint8_t)m->dy;
        b[n++] = (uint8_t)m->wheel;
    } else {
        return TD_HID_ERR_ARG;
    }
    if (size < n) { return TD_HID_ERR_SPACE; }
    memcpy(out, b, n);
    *len = n;
    return TD_HID_OK;
}

static bool in_move_range(int32_t v) { return v >= -TD_HID_MOVE_MAX && v <= TD_HID_MOVE_MAX; }

/* Step i of n of v along a straight line: floor(|v|(i+1)/n) - floor(|v|i/n) with v's sign, so |step| <=
 * ceil(|v|/n) <= TD_HID_STEP_MAX and the steps sum to v. */
static int8_t step_of(int32_t v, size_t i, size_t n)
{
    int64_t a = v < 0 ? -(int64_t)v : (int64_t)v;
    int64_t s = a * (int64_t)(i + 1U) / (int64_t)n - a * (int64_t)i / (int64_t)n;
    return (int8_t)(v < 0 ? -s : s);
}

td_hid_err_t td_hid_mouse_split(int32_t dx, int32_t dy, int32_t wheel, uint8_t buttons,
                                td_hid_report_t *out, size_t cap, size_t *count)
{
    if (count) { *count = 0; }
    if (!count) { return TD_HID_ERR_ARG; }
    if (!in_move_range(dx) || !in_move_range(dy) || !in_move_range(wheel) || (buttons & ~TD_HID_BUTTONS)) {
        return TD_HID_ERR_RANGE;
    }
    int32_t m = 0;
    int32_t mags[3] = {dx < 0 ? -dx : dx, dy < 0 ? -dy : dy, wheel < 0 ? -wheel : wheel};
    for (int i = 0; i < 3; i++) { m = mags[i] > m ? mags[i] : m; }
    size_t n = m ? (size_t)((m + TD_HID_STEP_MAX - 1) / TD_HID_STEP_MAX) : 1U;
    *count = n;
    if (!out || cap < n) { return TD_HID_ERR_SPACE; }
    for (size_t i = 0; i < n; i++) {
        memset(&out[i], 0, sizeof(out[i]));
        out[i].kind = TD_HID_MOUSE;
        out[i].u.mouse.buttons = buttons;
        out[i].u.mouse.dx = step_of(dx, i, n);
        out[i].u.mouse.dy = step_of(dy, i, n);
        out[i].u.mouse.wheel = step_of(wheel, i, n);
    }
    return TD_HID_OK;
}

/* ---- interpreter ---- */

enum { RUN_GOING, RUN_STOP_PENDING, RUN_STOPPED };

void td_hid_run_start(td_hid_run_t *run, const td_hid_op_t *ops, size_t count, uint32_t now_ms)
{
    if (!run) { return; }
    memset(run, 0, sizeof(*run));
    run->ops = ops;
    run->count = ops ? count : 0;
    run->due = now_ms;
}

static bool reached(uint32_t now, uint32_t due) { return (int32_t)(now - due) >= 0; }

td_hid_step_t td_hid_run_step(td_hid_run_t *run, uint32_t now_ms, td_hid_report_t *out, uint32_t *wake_ms)
{
    if (!run || !out || !wake_ms) { return TD_HID_STEP_DONE; }
    *wake_ms = now_ms;
    if (run->stop == RUN_STOP_PENDING) {
        memset(out, 0, sizeof(*out));
        out->kind = TD_HID_KEYBOARD;  /* all released */
        run->stop = RUN_STOPPED;
        run->pc = run->count;
        run->reports++;
        return TD_HID_STEP_REPORT;
    }
    if (run->stop == RUN_STOPPED) { return TD_HID_STEP_DONE; }
    for (;;) {
        if (!reached(now_ms, run->due)) {
            *wake_ms = run->due;
            return TD_HID_STEP_WAIT;
        }
        if (run->pc >= run->count) { return TD_HID_STEP_DONE; }
        const td_hid_op_t *op = &run->ops[run->pc++];
        run->line = op->line;
        if (op->kind == TD_HID_OP_DELAY) {
            run->due += op->u.ms;  /* counted from the end of the previous report's poll period */
            continue;
        }
        memset(out, 0, sizeof(*out));
        out->kind = TD_HID_KEYBOARD;
        if (op->kind == TD_HID_OP_PRESS) {  /* anything else releases all */
            out->u.kbd.mods = op->mods;
            memcpy(out->u.kbd.keys, op->u.keys, TD_HID_KEYS);
        }
        run->reports++;
        run->due = now_ms + TD_HID_POLL_MS;
        *wake_ms = run->due;
        return TD_HID_STEP_REPORT;
    }
}

void td_hid_run_stop(td_hid_run_t *run)
{
    if (run && run->stop == RUN_GOING) { run->stop = RUN_STOP_PENDING; }
}

/* ---- dry run ---- */

uint32_t td_hid_fnv1a(uint32_t hash, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        hash ^= data[i];
        hash *= 0x01000193U;
    }
    return hash;
}

uint32_t td_hid_dry(const td_hid_op_t *ops, size_t count, td_hid_report_fn fn, void *ctx,
                    uint32_t *reports, uint32_t *ms)
{
    td_hid_run_t run;
    td_hid_report_t r;
    uint32_t now = 0, wake = 0, hash = TD_HID_FNV_OFFSET;
    td_hid_run_start(&run, ops, count, 0);
    for (;;) {
        td_hid_step_t s = td_hid_run_step(&run, now, &r, &wake);
        if (s == TD_HID_STEP_DONE) { break; }
        if (s == TD_HID_STEP_REPORT) {
            uint8_t b[TD_HID_REPORT_MAX];
            size_t n = 0;
            if (td_hid_encode(&r, TD_HID_PROTO_REPORT, b, sizeof(b), &n) == TD_HID_OK) {
                hash = td_hid_fnv1a(hash, b, n);
                if (fn) { fn(ctx, now, b, n); }
            }
        }
        now = wake;
    }
    if (reports) { *reports = run.reports; }
    if (ms) { *ms = now; }
    return hash;
}

/* ---- report descriptor ---- */

static const uint8_t s_report_desc[] = {
    /* Keyboard, report ID 1. The input after the ID is the boot keyboard of HID 1.11 appendix B.1. */
    0x05, 0x01,                /* Usage Page (Generic Desktop) */
    0x09, 0x06,                /* Usage (Keyboard) */
    0xA1, 0x01,                /* Collection (Application) */
    0x85, TD_HID_ID_KEYBOARD,  /*   Report ID (1) */
    0x05, 0x07,                /*   Usage Page (Keyboard/Keypad) */
    0x19, 0xE0,                /*   Usage Minimum (Left Control) */
    0x29, 0xE7,                /*   Usage Maximum (Right GUI) */
    0x15, 0x00,                /*   Logical Minimum (0) */
    0x25, 0x01,                /*   Logical Maximum (1) */
    0x75, 0x01,                /*   Report Size (1) */
    0x95, 0x08,                /*   Report Count (8) */
    0x81, 0x02,                /*   Input (Data, Variable, Absolute): modifiers */
    0x95, 0x01,                /*   Report Count (1) */
    0x75, 0x08,                /*   Report Size (8) */
    0x81, 0x01,                /*   Input (Constant): reserved byte */
    0x05, 0x08,                /*   Usage Page (LEDs) */
    0x19, 0x01,                /*   Usage Minimum (Num Lock) */
    0x29, 0x05,                /*   Usage Maximum (Kana) */
    0x95, 0x05,                /*   Report Count (5) */
    0x75, 0x01,                /*   Report Size (1) */
    0x91, 0x02,                /*   Output (Data, Variable, Absolute): LEDs */
    0x95, 0x01,                /*   Report Count (1) */
    0x75, 0x03,                /*   Report Size (3) */
    0x91, 0x01,                /*   Output (Constant): LED padding */
    0x05, 0x07,                /*   Usage Page (Keyboard/Keypad) */
    0x19, 0x00,                /*   Usage Minimum (0) */
    0x29, 0xFF,                /*   Usage Maximum (255) */
    0x15, 0x00,                /*   Logical Minimum (0) */
    0x26, 0xFF, 0x00,          /*   Logical Maximum (255): 2-byte so unsigned +255, not signed -1 (HID 1.11 6.2.2.2) */
    0x95, TD_HID_KEYS,         /*   Report Count (6) */
    0x75, 0x08,                /*   Report Size (8) */
    0x81, 0x00,                /*   Input (Data, Array, Absolute): keycodes */
    0xC0,                      /* End Collection */
    /* Mouse, report ID 2. */
    0x05, 0x01,                /* Usage Page (Generic Desktop) */
    0x09, 0x02,                /* Usage (Mouse) */
    0xA1, 0x01,                /* Collection (Application) */
    0x09, 0x01,                /*   Usage (Pointer) */
    0xA1, 0x00,                /*   Collection (Physical) */
    0x85, TD_HID_ID_MOUSE,     /*     Report ID (2) */
    0x05, 0x09,                /*     Usage Page (Button) */
    0x19, 0x01,                /*     Usage Minimum (Button 1) */
    0x29, 0x03,                /*     Usage Maximum (Button 3) */
    0x15, 0x00,                /*     Logical Minimum (0) */
    0x25, 0x01,                /*     Logical Maximum (1) */
    0x95, 0x03,                /*     Report Count (3) */
    0x75, 0x01,                /*     Report Size (1) */
    0x81, 0x02,                /*     Input (Data, Variable, Absolute): buttons */
    0x95, 0x01,                /*     Report Count (1) */
    0x75, 0x05,                /*     Report Size (5) */
    0x81, 0x01,                /*     Input (Constant): padding */
    0x05, 0x01,                /*     Usage Page (Generic Desktop) */
    0x09, 0x30,                /*     Usage (X) */
    0x09, 0x31,                /*     Usage (Y) */
    0x09, 0x38,                /*     Usage (Wheel) */
    0x15, 0x81,                /*     Logical Minimum (-127) */
    0x25, 0x7F,                /*     Logical Maximum (127) */
    0x75, 0x08,                /*     Report Size (8) */
    0x95, 0x03,                /*     Report Count (3) */
    0x81, 0x06,                /*     Input (Data, Variable, Relative): X, Y, wheel */
    0xC0,                      /*   End Collection */
    0xC0,                      /* End Collection */
};

_Static_assert(sizeof(s_report_desc) == TD_HID_REPORT_DESC_LEN, "TD_HID_REPORT_DESC_LEN must match the descriptor");

const uint8_t *td_hid_report_descriptor(size_t *len)
{
    if (len) { *len = sizeof(s_report_desc); }
    return s_report_desc;
}
