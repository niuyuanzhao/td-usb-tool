#include "hid_cmd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "answer_store.h"
#include "commands.h"
#include "td_usb_hid.h"

/* ---- arguments ---- */

typedef struct {
    const char *name;
    uint8_t bit;
} button_t;
/* The mouse buttons by name: HID usage page Button 1-3, the bits of the mouse report (td_hid.h). */
static const button_t s_buttons[] = {
    {"left", TD_HID_BUTTON_LEFT},
    {"right", TD_HID_BUTTON_RIGHT},
    {"middle", TD_HID_BUTTON_MIDDLE},
};
#define BUTTON_COUNT (sizeof(s_buttons) / sizeof(s_buttons[0]))

static const button_t *button_find(const char *s, size_t len)
{
    for (size_t i = 0; i < BUTTON_COUNT; i++) {
        if (strlen(s_buttons[i].name) == len && !strncmp(s_buttons[i].name, s, len)) { return &s_buttons[i]; }
    }
    return NULL;
}

bool hid_cmd_number(const char *s, size_t len, int32_t *out)
{
    size_t at = len && s[0] == '-' ? 1U : 0U;
    if (len <= at || len - at > 5U) { return false; }
    int32_t v = 0;
    for (size_t i = at; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') { return false; }
        v = v * 10 + (s[i] - '0');
    }
    if (v > TD_HID_MOVE_MAX) { return false; }
    *out = at ? -v : v;
    return true;
}

bool hid_cmd_buttons(const char *s, size_t len, uint8_t *out)
{
    uint8_t bits = 0;
    for (size_t at = 0;;) {
        const char *plus = memchr(s + at, '+', len - at);
        size_t end = plus ? (size_t)(plus - s) : len;
        const button_t *b = button_find(s + at, end - at);
        if (!b || (bits & b->bit)) { return false; }  /* unknown, empty or named twice */
        bits |= b->bit;
        if (!plus) { break; }
        at = end + 1U;
    }
    *out = bits;
    return true;
}

/* Split arg into at most max space-separated words (exactly one space between them, none around). */
static size_t words(const char *arg, const char *w[], size_t wl[], size_t max)
{
    size_t n = 0;
    for (const char *p = arg; *p;) {
        size_t len = strcspn(p, " ");
        if (!len || n == max) { return 0; }
        w[n] = p;
        wl[n++] = len;
        p += len;
        if (*p == ' ' && !*++p) { return 0; }  /* a trailing space */
    }
    return n;
}

bool hid_cmd_move(const char *arg, int32_t *dx, int32_t *dy, uint8_t *buttons)
{
    const char *w[3];
    size_t wl[3];
    size_t n = words(arg, w, wl, 3);
    *buttons = 0;
    return n >= 2 && hid_cmd_number(w[0], wl[0], dx) && hid_cmd_number(w[1], wl[1], dy) &&
           (n == 2 || hid_cmd_buttons(w[2], wl[2], buttons));
}

bool hid_cmd_click(const char *arg, uint8_t *button)
{
    const button_t *b = button_find(arg, strlen(arg));
    if (b) { *button = b->bit; }
    return b != NULL;
}

bool hid_cmd_wheel(const char *arg, int32_t *n) { return hid_cmd_number(arg, strlen(arg), n); }

/* ---- actions ---- */

static hid_live_result_t refused(td_hid_err_t rc, td_hid_err_t *code)
{
    if (code) { *code = rc; }
    return HID_LIVE_REFUSED;
}

static hid_live_result_t build_key(const char *arg, hid_action_t *out, td_hid_err_t *code)
{
    td_hid_kbd_t k;
    td_hid_err_t rc = td_hid_parse_keys(arg, strlen(arg), &k, NULL);
    if (rc != TD_HID_OK) { return refused(rc, code); }
    td_hid_op_t *ops = calloc(2, sizeof(*ops));
    if (!ops) { return HID_LIVE_NO_MEM; }
    ops[0].kind = TD_HID_OP_PRESS;
    ops[0].mods = k.mods;
    memcpy(ops[0].u.keys, k.keys, sizeof(k.keys));
    ops[1].kind = TD_HID_OP_RELEASE;
    command_wipe(&k, sizeof(k));
    *out = (hid_action_t){.kind = HID_ACTION_KEYS, .count = 2, .ops = ops};
    return HID_LIVE_OK;
}

static hid_live_result_t build_type(const char *arg, hid_action_t *out, td_hid_err_t *code)
{
    char text[COMMAND_LINE_MAX + 1U];  /* decoding never lengthens: a command's text always fits */
    if (!answer_text_decode(arg, text, sizeof(text))) { return HID_LIVE_USAGE; }
    size_t len = strlen(text), cap = 2U * len;  /* each byte is one press and one release */
    td_hid_op_t *ops = cap ? calloc(cap, sizeof(*ops)) : NULL;
    hid_live_result_t result = HID_LIVE_OK;
    size_t count = 0;
    td_hid_err_t rc = cap && !ops ? TD_HID_OK : td_hid_parse_text(text, len, ops, cap, &count, NULL);
    if (cap && !ops) { result = HID_LIVE_NO_MEM; }
    else if (rc != TD_HID_OK) { result = refused(rc, code); }
    command_wipe(text, sizeof(text));
    if (result != HID_LIVE_OK) {
        if (ops) { command_wipe(ops, cap * sizeof(*ops)); }
        free(ops);
        return result;
    }
    *out = (hid_action_t){.kind = HID_ACTION_KEYS, .count = count, .ops = ops};
    return HID_LIVE_OK;
}

/* One split move (td_hid_mouse_split), then, when it holds buttons, the release: a live command leaves nothing held. */
static hid_live_result_t build_mouse(int32_t dx, int32_t dy, int32_t wheel, uint8_t buttons, bool release,
                                     hid_action_t *out, td_hid_err_t *code)
{
    size_t count = 0;
    td_hid_err_t rc = td_hid_mouse_split(dx, dy, wheel, buttons, NULL, 0, &count);
    if (rc != TD_HID_OK && rc != TD_HID_ERR_SPACE) { return refused(rc, code); }
    td_hid_report_t *r = calloc(count + (release ? 1U : 0U), sizeof(*r));
    if (!r) { return HID_LIVE_NO_MEM; }
    rc = td_hid_mouse_split(dx, dy, wheel, buttons, r, count, &count);
    if (rc != TD_HID_OK) {
        free(r);
        return refused(rc, code);
    }
    if (release) { r[count++].kind = TD_HID_MOUSE; }  /* all buttons up, no movement */
    *out = (hid_action_t){.kind = HID_ACTION_MOUSE, .count = count, .mouse = r};
    return HID_LIVE_OK;
}

static hid_live_result_t build_move(const char *arg, hid_action_t *out, td_hid_err_t *code)
{
    int32_t dx, dy;
    uint8_t buttons;
    return hid_cmd_move(arg, &dx, &dy, &buttons) ? build_mouse(dx, dy, 0, buttons, buttons != 0, out, code)
                                                 : HID_LIVE_USAGE;  /* with buttons: one whole drag */
}

static hid_live_result_t build_click(const char *arg, hid_action_t *out, td_hid_err_t *code)
{
    uint8_t button;
    return hid_cmd_click(arg, &button) ? build_mouse(0, 0, 0, button, true, out, code) : HID_LIVE_USAGE;
}

static hid_live_result_t build_wheel(const char *arg, hid_action_t *out, td_hid_err_t *code)
{
    int32_t n;
    return hid_cmd_wheel(arg, &n) ? build_mouse(0, 0, n, 0, false, out, code) : HID_LIVE_USAGE;
}

typedef struct {
    const char *sub;
    const char *usage;
    hid_live_result_t (*build)(const char *arg, hid_action_t *out, td_hid_err_t *code);
} live_t;
static const live_t s_live[] = {
    {"key", "hid key <keys>", build_key},
    {"type", "hid type <text> (| for a space, %XX any byte)", build_type},
    {"move", "hid move <dx> <dy> [left+right+middle]", build_move},
    {"click", "hid click left|right|middle", build_click},
    {"wheel", "hid wheel <n>", build_wheel},
};

static const live_t *live_find(const char *sub)
{
    for (size_t i = 0; sub && i < sizeof(s_live) / sizeof(s_live[0]); i++) {
        if (!strcmp(s_live[i].sub, sub)) { return &s_live[i]; }
    }
    return NULL;
}

bool hid_live_known(const char *sub) { return live_find(sub) != NULL; }

const char *hid_live_usage(const char *sub)
{
    const live_t *l = live_find(sub);
    return l ? l->usage : "";
}

hid_live_result_t hid_live_build(const char *sub, const char *arg, hid_action_t *out, td_hid_err_t *code)
{
    memset(out, 0, sizeof(*out));
    if (code) { *code = TD_HID_OK; }
    const live_t *l = live_find(sub);
    if (!l) { return HID_LIVE_UNKNOWN; }
    if (!arg || !arg[0]) { return HID_LIVE_USAGE; }
    return l->build(arg, out, code);
}

void hid_action_free(hid_action_t *a)
{
    if (a->ops) { command_wipe(a->ops, a->count * sizeof(*a->ops)); }
    if (a->mouse) { command_wipe(a->mouse, a->count * sizeof(*a->mouse)); }
    free(a->ops);
    free(a->mouse);
    memset(a, 0, sizeof(*a));
}

/* ---- scripts, the session, the status ---- */

bool hid_script_name_ok(const char *name)
{
    size_t len = name ? strlen(name) : 0, k = sizeof(HID_SCRIPT_SUFFIX) - 1U;
    return command_name_ok(name) && len > k && !strcmp(name + len - k, HID_SCRIPT_SUFFIX);
}

void hid_script_refused(td_hid_err_t code, const td_hid_error_t *err, hid_status_t *why)
{
    why->line = err->line;
    snprintf(why->result, sizeof(why->result), "refused");
    snprintf(why->detail, sizeof(why->detail), "%s", td_hid_err_name(code));  /* never err->detail: script words */
}

td_hid_err_t hid_script_too_long(td_hid_error_t *err)
{
    memset(err, 0, sizeof(*err));
    err->code = TD_HID_ERR_SCRIPT;
    snprintf(err->detail, sizeof(err->detail), "more than %u bytes", (unsigned)TD_HID_SCRIPT_MAX);
    return TD_HID_ERR_SCRIPT;
}

bool hid_live_expired(uint32_t now_ms, uint32_t last_ms) { return now_ms - last_ms >= HID_LIVE_TIMEOUT_MS; }

const char *hid_state_name(hid_state_t state)
{
    static const char *const names[] = {
        [HID_STATE_IDLE] = "idle",
        [HID_STATE_RUNNING] = "running",
        [HID_STATE_LIVE] = "live",
        [HID_STATE_RECEIVER] = "receiver",
    };
    return (unsigned)state < sizeof(names) / sizeof(names[0]) && names[state] ? names[state] : "idle";
}

const char *hid_stop_name(int why)
{
    static const char *const names[] = {
        [TD_HID_STOP_NONE] = "none",       [TD_HID_STOP_COMMAND] = "command", [TD_HID_STOP_FINISHED] = "finished",
        [TD_HID_STOP_LINK] = "link",       [TD_HID_STOP_USB] = "usb",         [TD_HID_STOP_TIMEOUT] = "timeout",
        [TD_HID_STOP_BUTTON] = "button",   [TD_HID_STOP_FAULT] = "fault",
    };
    return why >= 0 && (size_t)why < sizeof(names) / sizeof(names[0]) && names[why] ? names[why] : "fault";
}

bool hid_stop_pauses_receiver(int why)
{
    static const bool pauses[] = {
        [TD_HID_STOP_NONE] = false,
        [TD_HID_STOP_COMMAND] = true,
        [TD_HID_STOP_FINISHED] = false,
        [TD_HID_STOP_LINK] = true,
        [TD_HID_STOP_USB] = true,
        [TD_HID_STOP_TIMEOUT] = false,
        [TD_HID_STOP_BUTTON] = true,
        [TD_HID_STOP_FAULT] = true,
    };
    _Static_assert(sizeof(pauses) / sizeof(pauses[0]) == TD_HID_STOP_FAULT + 1,
                   "pause policy table must cover every td_hid_stop_t value");
    return why >= 0 && (size_t)why < sizeof(pauses) / sizeof(pauses[0]) ? pauses[why] : true;
}

bool hid_rx_sink_push(hid_state_t state, const td_hid_report_t *report,
                      bool (*enqueue)(const td_hid_report_t *r, void *ctx), void *enqueue_ctx,
                      hid_rx_sink_stats_t *stats)
{
    if (!report) { return false; }
    if (state == HID_STATE_RUNNING || state == HID_STATE_LIVE) {
        if (stats) { stats->dropped_busy++; }
        return false;
    }
    if (enqueue && enqueue(report, enqueue_ctx)) {
        if (stats) { stats->queued++; }
        return true;
    }
    if (stats) { stats->dropped_full++; }
    return false;
}

void hid_status_line(const hid_status_t *s, char *out, size_t n)
{
    if (!n) { return; }
    int w = snprintf(out, n, "hid state=%s script=%s line=%lu result=%s detail=", hid_state_name(s->state),
                     s->script[0] ? s->script : "-", (unsigned long)s->line, s->result[0] ? s->result : "none");
    if (w < 0 || (size_t)w >= n) { return; }
    snprintf(out + w, n - (size_t)w, "%s", s->detail[0] ? s->detail : "-");
}
