/* td_hogp: standard HOGP 1.0 / HIDS 1.0 / HID 1.11 client core (see td_hogp.h). Pure C11, no malloc, no static
 * mutable state. */
#include "td_hogp.h"

#include <string.h>

_Static_assert(sizeof(td_hogp_map_t) <= 512U, "td_hogp_map_t must stay compact (<= 512 bytes)");

/* HID 1.11 §6.2.2 item types, tags, main item flags, and Usage Tables pages/usages. */
enum {
    ITEM_TYPE_MAIN   = 0U,
    ITEM_TYPE_GLOBAL = 1U,
    ITEM_TYPE_LOCAL  = 2U,
};

enum {
    MAIN_INPUT      = 0x8U,
    MAIN_OUTPUT     = 0x9U,
    MAIN_COLLECTION = 0xAU,
    MAIN_FEATURE    = 0xBU,
    MAIN_END_COLL   = 0xCU,
};

enum {
    FLAG_CONST = 0x01U,
    FLAG_VAR   = 0x02U,
    FLAG_REL   = 0x04U,
};

enum {
    COLL_APPLICATION = 0x01U,
};

enum {
    PAGE_DESKTOP = 0x0001U,
    PAGE_KEYS    = 0x0007U,
    PAGE_LEDS    = 0x0008U,
    PAGE_BUTTONS = 0x0009U,
};

enum {
    USAGE_POINTER  = 0x0001U,
    USAGE_MOUSE    = 0x0002U,
    USAGE_KEYBOARD = 0x0006U,
    USAGE_KEYPAD   = 0x0007U,
    USAGE_X        = 0x0030U,
    USAGE_Y        = 0x0031U,
    USAGE_WHEEL    = 0x0038U,
};

#define PARSE_STACK_MAX  4U
#define PARSE_DEPTH_MAX  8U
#define PARSE_USAGES_MAX 32U
#define PARSE_RIDS_MAX   32U

typedef enum { APP_NONE = 0, APP_KBD, APP_MOUSE, APP_OTHER } app_kind_t;

typedef struct {
    uint16_t usage_page;
    int32_t lmin;
    int32_t lmax;
    uint32_t report_size;
    uint32_t report_count;
    uint8_t report_id;
} global_t;

typedef struct {
    uint16_t page;
    uint16_t umin;
    uint16_t umax;
} local_range_t;

typedef struct {
    local_range_t ranges[PARSE_USAGES_MAX];
    size_t nranges;
    bool have_min;
    bool have_max;
    uint16_t min_page;
    uint16_t min_val;
    uint16_t max_page;
    uint16_t max_val;
    bool in_delim;
    bool delim_used;
} local_t;

typedef struct {
    uint8_t id;
    uint16_t bits[3];  /* 0=Input, 1=Output, 2=Feature */
} rid_cursor_t;

/* ---- HID 1.11 Report Map parser helpers ---- */

static uint32_t item_u32(const uint8_t *p, size_t n)
{
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) { v |= (uint32_t)p[i] << (8U * i); }
    return v;
}

static int32_t item_val(const uint8_t *p, size_t n, bool is_signed)
{
    uint32_t v = item_u32(p, n);
    if (is_signed && n > 0U && n < 4U && (v & (1U << (8U * n - 1U)))) {
        v |= (~0U << (8U * n));
    }
    return (int32_t)v;
}

static void local_reset(local_t *loc)
{
    memset(loc, 0, sizeof(*loc));
}

static bool local_append_range(local_t *loc, uint16_t page, uint16_t umin, uint16_t umax)
{
    if (umin > umax || loc->nranges >= PARSE_USAGES_MAX) { return false; }
    loc->ranges[loc->nranges++] = (local_range_t){.page = page, .umin = umin, .umax = umax};
    return true;
}

static bool local_flush_pair(local_t *loc)
{
    if (!loc->have_min || !loc->have_max) { return true; }
    uint16_t page = loc->min_page;
    if (loc->min_page && loc->max_page && loc->min_page != loc->max_page) { return false; }
    if (!page) { page = loc->max_page; }
    bool ok = true;
    if (!loc->in_delim || !loc->delim_used) {
        ok = local_append_range(loc, page, loc->min_val, loc->max_val);
        if (loc->in_delim) { loc->delim_used = true; }
    }
    loc->have_min = false;
    loc->have_max = false;
    return ok;
}

/* Resolves the (page, usage) of the idx-th element in a Variable Main item (HID 1.11 §6.2.2.8: when fewer usages
 * are listed than Report Count, the final usage repeats for the remaining elements). */
static bool local_usage_at(const local_t *loc, uint16_t fallback_page, uint32_t idx,
                           uint16_t *page_out, uint16_t *usage_out)
{
    if (loc->nranges == 0U) { return false; }
    uint32_t cur = 0;
    for (size_t r = 0; r < loc->nranges; r++) {
        uint32_t span = (uint32_t)loc->ranges[r].umax - (uint32_t)loc->ranges[r].umin + 1U;
        if (idx < cur + span) {
            *page_out = loc->ranges[r].page ? loc->ranges[r].page : fallback_page;
            *usage_out = (uint16_t)(loc->ranges[r].umin + (idx - cur));
            return true;
        }
        cur += span;
    }
    const local_range_t *last = &loc->ranges[loc->nranges - 1U];
    *page_out = last->page ? last->page : fallback_page;
    *usage_out = last->umax;
    return true;
}

static rid_cursor_t *find_or_add_rid(rid_cursor_t *rids, size_t *nrids, uint8_t id)
{
    for (size_t i = 0; i < *nrids; i++) {
        if (rids[i].id == id) { return &rids[i]; }
    }
    if (*nrids >= PARSE_RIDS_MAX) { return NULL; }
    rid_cursor_t *c = &rids[(*nrids)++];
    memset(c, 0, sizeof(*c));
    c->id = id;
    return c;
}

static bool map_record_input_rid(td_hogp_map_t *m, uint8_t report_id, uint8_t cap_bit)
{
    for (uint8_t i = 0; i < m->input_report_count; i++) {
        if (m->input_report_ids[i] == report_id) {
            m->input_report_caps[i] |= cap_bit;
            return true;
        }
    }
    if (m->input_report_count >= TD_HOGP_REPORTS_MAX) { return false; }
    m->input_report_ids[m->input_report_count] = report_id;
    m->input_report_caps[m->input_report_count] = cap_bit;
    m->input_report_count++;
    return true;
}

static bool map_add_field(td_hogp_map_t *m, const td_hogp_field_t *f, uint8_t cap_bit, bool is_input)
{
    if (m->field_count >= TD_HOGP_FIELDS_MAX) { return false; }
    m->fields[m->field_count++] = *f;
    m->caps |= cap_bit;
    if (is_input && !map_record_input_rid(m, f->report_id, cap_bit)) { return false; }
    return true;
}

/* Emits one coalesced 1-bit variable run on target_page (mods, NKRO bitmap, mouse buttons, or keyboard LEDs). */
static bool flush_bit_run(td_hogp_map_t *m, app_kind_t app, unsigned main_tag, uint8_t report_id,
                          uint16_t run_offset, uint16_t run_start, uint16_t run_len)
{
    if (run_len == 0U) { return true; }
    uint32_t run_end = (uint32_t)run_start + (uint32_t)run_len - 1U;
    td_hogp_field_t f = {
        .bit_offset = run_offset,
        .umin = run_start,
        .count = run_len,
        .report_id = report_id,
        .bit_size = 1U,
        .is_signed = false,
    };

    if (app == APP_KBD && main_tag == MAIN_INPUT) {
        if (run_end < 0x04U || run_start > 0xE7U) { return true; }  /* outside real keys and modifiers */
        if (run_start >= 0xE0U && run_end <= 0xE7U) {
            f.kind = (uint8_t)TD_HOGP_F_MODS;
        } else {
            f.kind = (uint8_t)TD_HOGP_F_KEYS_BITMAP;
        }
        return map_add_field(m, &f, TD_HOGP_CAP_KBD, true);
    }
    if (app == APP_KBD && main_tag == MAIN_OUTPUT) {
        if (run_end < 1U || run_start > 5U) { return true; }
        if ((m->caps & TD_HOGP_CAP_LED) && m->led_report_id != report_id) { return true; }
        f.kind = (uint8_t)TD_HOGP_F_LED;
        if (!(m->caps & TD_HOGP_CAP_LED)) { m->led_report_id = report_id; }
        return map_add_field(m, &f, TD_HOGP_CAP_LED, false);
    }
    if (app == APP_MOUSE && main_tag == MAIN_INPUT) {
        if (run_end < 1U || run_start > 8U) { return true; }
        f.kind = (uint8_t)TD_HOGP_F_BUTTONS;
        return map_add_field(m, &f, TD_HOGP_CAP_MOUSE, true);
    }
    return true;
}

/* Walks a 1-bit Variable item and coalesces consecutive usages on target_page into compact field entries. */
static bool extract_bit_runs(td_hogp_map_t *m, app_kind_t app, unsigned main_tag, uint16_t target_page,
                             const global_t *g, const local_t *loc, uint16_t bit_offset)
{
    bool in_run = false;
    uint16_t run_offset = 0;
    uint16_t run_start = 0;
    uint16_t run_len = 0;

    for (uint32_t k = 0; k < g->report_count; k++) {
        uint16_t up = 0, uv = 0;
        if (!local_usage_at(loc, g->usage_page, k, &up, &uv)) { break; }
        if (up == target_page) {
            if (in_run && (uint32_t)run_start + (uint32_t)run_len == (uint32_t)uv) {
                run_len++;
            } else {
                if (in_run && !flush_bit_run(m, app, main_tag, g->report_id, run_offset, run_start, run_len)) {
                    return false;
                }
                in_run = true;
                run_offset = (uint16_t)(bit_offset + k);
                run_start = uv;
                run_len = 1U;
            }
        } else if (in_run) {
            if (!flush_bit_run(m, app, main_tag, g->report_id, run_offset, run_start, run_len)) { return false; }
            in_run = false;
        }
    }
    if (in_run && !flush_bit_run(m, app, main_tag, g->report_id, run_offset, run_start, run_len)) { return false; }
    return true;
}

static bool extract_main_data(td_hogp_map_t *m, app_kind_t app, unsigned main_tag, uint32_t flags,
                              const global_t *g, const local_t *loc, uint16_t bit_offset)
{
    if ((flags & FLAG_CONST) || g->report_size == 0U || g->report_count == 0U) { return true; }
    bool is_var = (flags & FLAG_VAR) != 0U;
    bool is_rel = (flags & FLAG_REL) != 0U;

    if (app == APP_KBD && main_tag == MAIN_INPUT) {
        if (is_var && g->report_size == 1U) {
            return extract_bit_runs(m, app, main_tag, PAGE_KEYS, g, loc, bit_offset);
        }
        if (!is_var && g->report_size == 8U) {
            bool has_key_page = (loc->nranges == 0U && g->usage_page == PAGE_KEYS);
            for (size_t r = 0; r < loc->nranges; r++) {
                uint16_t ep = loc->ranges[r].page ? loc->ranges[r].page : g->usage_page;
                if (ep == PAGE_KEYS) {
                    has_key_page = true;
                    break;
                }
            }
            if (has_key_page) {
                td_hogp_field_t f = {
                    .bit_offset = bit_offset,
                    .umin = 0U,
                    .count = (uint16_t)g->report_count,
                    .report_id = g->report_id,
                    .kind = (uint8_t)TD_HOGP_F_KEYS_ARRAY,
                    .bit_size = 8U,
                    .is_signed = false,
                };
                return map_add_field(m, &f, TD_HOGP_CAP_KBD, true);
            }
        }
        return true;
    }

    if (app == APP_KBD && main_tag == MAIN_OUTPUT) {
        if (is_var && g->report_size == 1U) {
            return extract_bit_runs(m, app, main_tag, PAGE_LEDS, g, loc, bit_offset);
        }
        return true;
    }

    if (app == APP_MOUSE && main_tag == MAIN_INPUT && is_var) {
        if (g->report_size == 1U) {
            if (!extract_bit_runs(m, app, main_tag, PAGE_BUTTONS, g, loc, bit_offset)) { return false; }
        }
        if (is_rel && g->report_size <= 16U) {
            for (uint32_t k = 0; k < g->report_count; k++) {
                uint16_t up = 0, uv = 0;
                if (!local_usage_at(loc, g->usage_page, k, &up, &uv)) { break; }
                if (up != PAGE_DESKTOP) { continue; }
                uint8_t kind = 0;
                if (uv == USAGE_X) { kind = (uint8_t)TD_HOGP_F_REL_X; }
                else if (uv == USAGE_Y) { kind = (uint8_t)TD_HOGP_F_REL_Y; }
                else if (uv == USAGE_WHEEL) { kind = (uint8_t)TD_HOGP_F_REL_WHEEL; }
                if (!kind) { continue; }
                td_hogp_field_t f = {
                    .bit_offset = (uint16_t)(bit_offset + k * g->report_size),
                    .umin = uv,
                    .count = 1U,
                    .report_id = g->report_id,
                    .kind = kind,
                    .bit_size = (uint8_t)g->report_size,
                    .is_signed = g->lmin < 0,
                };
                if (!map_add_field(m, &f, TD_HOGP_CAP_MOUSE, true)) { return false; }
            }
        }
        return true;
    }

    return true;
}

static bool fail_map(td_hogp_map_t *out)
{
    memset(out, 0, sizeof(*out));
    return false;
}

bool td_hogp_parse_map(const uint8_t *raw, size_t len, td_hogp_map_t *out)
{
    if (!out) { return false; }
    memset(out, 0, sizeof(*out));
    if (!raw || len == 0U || len > TD_HOGP_MAP_MAX) { return false; }

    global_t g;
    global_t gstack[PARSE_STACK_MAX];
    unsigned sp = 0;
    local_t loc;
    app_kind_t cstack[PARSE_DEPTH_MAX];
    unsigned depth = 0;
    rid_cursor_t rids[PARSE_RIDS_MAX];
    size_t nrids = 0;

    memset(&g, 0, sizeof(g));
    local_reset(&loc);

    for (size_t i = 0; i < len;) {
        uint8_t prefix = raw[i];

        /* Long item (HID 1.11 §6.2.2.3): 0xFE, bDataSize, bLongItemTag, data[bDataSize]. */
        if (prefix == 0xFEU) {
            if (i + 3U > len) { return fail_map(out); }
            size_t dsize = raw[i + 1U];
            if (dsize > len - (i + 3U)) { return fail_map(out); }
            i += 3U + dsize;
            continue;
        }

        /* Short item (HID 1.11 §6.2.2.2): bSize 3 encodes 4 bytes. */
        size_t n = prefix & 3U;
        if (n == 3U) { n = 4U; }
        if (n > len - i - 1U) { return fail_map(out); }
        const uint8_t *p = raw + i + 1U;
        unsigned type = (prefix >> 2) & 3U;
        unsigned tag = prefix >> 4;
        uint32_t u = item_u32(p, n);

        if (type == ITEM_TYPE_MAIN) {
            if (loc.in_delim) { return fail_map(out); }  /* unclosed Delimiter */
            if (tag == MAIN_INPUT || tag == MAIN_OUTPUT || tag == MAIN_FEATURE) {
                unsigned kidx = (tag == MAIN_INPUT) ? 0U : (tag == MAIN_OUTPUT) ? 1U : 2U;
                rid_cursor_t *cur = find_or_add_rid(rids, &nrids, g.report_id);
                if (!cur) { return fail_map(out); }
                uint64_t bits = (uint64_t)g.report_size * (uint64_t)g.report_count;
                if (bits > 65535ULL || (uint64_t)cur->bits[kidx] + bits > 65535ULL) {
                    return fail_map(out);
                }
                uint16_t bit_offset = cur->bits[kidx];
                cur->bits[kidx] = (uint16_t)(bit_offset + bits);
                app_kind_t app = depth > 0U ? cstack[depth - 1U] : APP_NONE;
                if (!extract_main_data(out, app, tag, u, &g, &loc, bit_offset)) {
                    return fail_map(out);
                }
            } else if (tag == MAIN_COLLECTION) {
                if (depth >= PARSE_DEPTH_MAX) { return fail_map(out); }
                app_kind_t ak = depth > 0U ? cstack[depth - 1U] : APP_NONE;
                if (depth == 0U) {
                    ak = APP_OTHER;
                    if (u == COLL_APPLICATION && loc.nranges > 0U) {
                        uint16_t ap = loc.ranges[0].page ? loc.ranges[0].page : g.usage_page;
                        uint16_t au = loc.ranges[0].umin;
                        if (ap == PAGE_DESKTOP && (au == USAGE_KEYBOARD || au == USAGE_KEYPAD)) {
                            ak = APP_KBD;
                        } else if (ap == PAGE_DESKTOP && (au == USAGE_MOUSE || au == USAGE_POINTER)) {
                            ak = APP_MOUSE;
                        }
                    }
                }
                cstack[depth++] = ak;
            } else if (tag == MAIN_END_COLL) {
                if (depth == 0U) { return fail_map(out); }
                depth--;
            } else {
                return fail_map(out);
            }
            local_reset(&loc);  /* HID 1.11 §6.2.2.8: local items apply only to the next Main item */
        } else if (type == ITEM_TYPE_GLOBAL) {
            switch (tag) {
            case 0x0U: /* Usage Page */
                if (u > 0xFFFFU) { return fail_map(out); }
                g.usage_page = (uint16_t)u;
                break;
            case 0x1U: /* Logical Minimum */
                g.lmin = item_val(p, n, true);
                break;
            case 0x2U: /* Logical Maximum (signed iff lmin < 0 per HID 1.11 §5.8) */
                g.lmax = item_val(p, n, g.lmin < 0);
                break;
            case 0x3U: /* Physical Minimum */
            case 0x4U: /* Physical Maximum */
            case 0x5U: /* Unit Exponent */
            case 0x6U: /* Unit */
                break;
            case 0x7U: /* Report Size */
                if (u > 32U) { return fail_map(out); }
                g.report_size = u;
                break;
            case 0x8U: /* Report ID (HID 1.11 §6.2.2.7: 1..255; 0 is reserved/illegal) */
                if (u == 0U || u > 255U) { return fail_map(out); }
                g.report_id = (uint8_t)u;
                out->uses_report_ids = true;
                break;
            case 0x9U: /* Report Count */
                if (u > 65535U) { return fail_map(out); }
                g.report_count = u;
                break;
            case 0xAU: /* Push */
                if (sp >= PARSE_STACK_MAX) { return fail_map(out); }
                gstack[sp++] = g;
                break;
            case 0xBU: /* Pop */
                if (sp == 0U) { return fail_map(out); }
                g = gstack[--sp];
                break;
            default:
                return fail_map(out);
            }
        } else if (type == ITEM_TYPE_LOCAL) {
            switch (tag) {
            case 0x0U: { /* Usage (4-byte extended form carries page in high 16 bits, HID 1.11 §6.2.2.8) */
                uint16_t up = (n == 4U) ? (uint16_t)(u >> 16) : g.usage_page;
                uint16_t uv = (uint16_t)(u & 0xFFFFU);
                if (!loc.in_delim || !loc.delim_used) {
                    if (!local_append_range(&loc, up, uv, uv)) { return fail_map(out); }
                    if (loc.in_delim) { loc.delim_used = true; }
                }
                break;
            }
            case 0x1U: /* Usage Minimum */
                loc.min_page = (n == 4U) ? (uint16_t)(u >> 16) : g.usage_page;
                loc.min_val = (uint16_t)(u & 0xFFFFU);
                loc.have_min = true;
                if (!local_flush_pair(&loc)) { return fail_map(out); }
                break;
            case 0x2U: /* Usage Maximum */
                loc.max_page = (n == 4U) ? (uint16_t)(u >> 16) : g.usage_page;
                loc.max_val = (uint16_t)(u & 0xFFFFU);
                loc.have_max = true;
                if (!local_flush_pair(&loc)) { return fail_map(out); }
                break;
            case 0x3U: /* Designator Index */
            case 0x4U: /* Designator Minimum */
            case 0x5U: /* Designator Maximum */
            case 0x7U: /* String Index */
            case 0x8U: /* String Minimum */
            case 0x9U: /* String Maximum */
                break;
            case 0xAU: /* Delimiter (HID 1.11 §6.2.2.8: 1 opens set, 0 closes set) */
                if (u == 1U) {
                    if (loc.in_delim) { return fail_map(out); }
                    loc.in_delim = true;
                    loc.delim_used = false;
                } else if (u == 0U) {
                    if (!loc.in_delim) { return fail_map(out); }
                    loc.in_delim = false;
                    loc.delim_used = false;
                } else {
                    return fail_map(out);
                }
                break;
            default:
                return fail_map(out);
            }
        } else {
            return fail_map(out);
        }

        i += 1U + n;
    }

    if (depth != 0U || sp != 0U || loc.in_delim) { return fail_map(out); }
    if (!(out->caps & (TD_HOGP_CAP_KBD | TD_HOGP_CAP_MOUSE))) { return fail_map(out); }

    /* HID 1.11 §6.2.2.7: if any Report ID is declared, no report may have ID 0. */
    if (out->uses_report_ids) {
        for (size_t r = 0; r < nrids; r++) {
            if (rids[r].id == 0U && (rids[r].bits[0] || rids[r].bits[1] || rids[r].bits[2])) {
                return fail_map(out);
            }
        }
    }

    /* Compute final LED Output report byte length including any trailing constant padding bits. */
    if (out->caps & TD_HOGP_CAP_LED) {
        for (size_t r = 0; r < nrids; r++) {
            if (rids[r].id == out->led_report_id) {
                out->led_report_bytes = (uint16_t)((rids[r].bits[1] + 7U) / 8U);
                break;
            }
        }
    }

    return true;
}

/* ---- Boot-protocol map constructors (HID 1.11 Appendix B.1 / B.2) ---- */

void td_hogp_map_boot_kbd(td_hogp_map_t *out)
{
    if (!out) { return; }
    memset(out, 0, sizeof(*out));
    out->uses_report_ids = false;
    out->caps = TD_HOGP_CAP_KBD | TD_HOGP_CAP_LED;
    out->input_report_count = 1U;
    out->input_report_ids[0] = 0U;
    out->input_report_caps[0] = TD_HOGP_CAP_KBD;
    out->led_report_id = 0U;
    out->led_report_bytes = 1U;
    out->field_count = 3U;
    out->fields[0] = (td_hogp_field_t){
        .bit_offset = 0U, .umin = 0xE0U, .count = 8U, .report_id = 0U,
        .kind = (uint8_t)TD_HOGP_F_MODS, .bit_size = 1U, .is_signed = false,
    };
    out->fields[1] = (td_hogp_field_t){
        .bit_offset = 16U, .umin = 0U, .count = TD_HID_KEYS, .report_id = 0U,
        .kind = (uint8_t)TD_HOGP_F_KEYS_ARRAY, .bit_size = 8U, .is_signed = false,
    };
    out->fields[2] = (td_hogp_field_t){
        .bit_offset = 0U, .umin = 1U, .count = 5U, .report_id = 0U,
        .kind = (uint8_t)TD_HOGP_F_LED, .bit_size = 1U, .is_signed = false,
    };
}

void td_hogp_map_boot_mouse(td_hogp_map_t *out)
{
    if (!out) { return; }
    memset(out, 0, sizeof(*out));
    out->uses_report_ids = false;
    out->caps = TD_HOGP_CAP_MOUSE;
    out->input_report_count = 1U;
    out->input_report_ids[0] = 0U;
    out->input_report_caps[0] = TD_HOGP_CAP_MOUSE;
    out->field_count = 3U;
    out->fields[0] = (td_hogp_field_t){
        .bit_offset = 0U, .umin = 1U, .count = 3U, .report_id = 0U,
        .kind = (uint8_t)TD_HOGP_F_BUTTONS, .bit_size = 1U, .is_signed = false,
    };
    out->fields[1] = (td_hogp_field_t){
        .bit_offset = 8U, .umin = USAGE_X, .count = 1U, .report_id = 0U,
        .kind = (uint8_t)TD_HOGP_F_REL_X, .bit_size = 8U, .is_signed = true,
    };
    out->fields[2] = (td_hogp_field_t){
        .bit_offset = 16U, .umin = USAGE_Y, .count = 1U, .report_id = 0U,
        .kind = (uint8_t)TD_HOGP_F_REL_Y, .bit_size = 8U, .is_signed = true,
    };
}

bool td_hogp_map_has_input(const td_hogp_map_t *m, uint8_t report_id, uint8_t *caps_out)
{
    if (caps_out) { *caps_out = 0U; }
    if (!m) { return false; }
    for (uint8_t i = 0; i < m->input_report_count && i < TD_HOGP_REPORTS_MAX; i++) {
        if (m->input_report_ids[i] == report_id) {
            if (caps_out) { *caps_out = m->input_report_caps[i]; }
            return true;
        }
    }
    return false;
}

/* ---- Report decoding & LED packing (HOGP 1.0 §4.10) ---- */

static bool read_bit(const uint8_t *buf, size_t len, uint32_t bit_offset)
{
    size_t byte_idx = (size_t)(bit_offset >> 3U);
    if (byte_idx >= len) { return false; }
    return ((buf[byte_idx] >> (bit_offset & 7U)) & 1U) != 0U;
}

static bool read_bits(const uint8_t *buf, size_t len, uint32_t bit_offset, uint8_t bit_size, uint32_t *val_out)
{
    if (bit_size == 0U || bit_size > 16U) { return false; }
    size_t end_byte = (size_t)((bit_offset + (uint32_t)bit_size - 1U) >> 3U);
    if (end_byte >= len) { return false; }
    uint32_t v = 0;
    for (uint8_t b = 0; b < bit_size; b++) {
        uint32_t at = bit_offset + b;
        v |= (uint32_t)((buf[at >> 3U] >> (at & 7U)) & 1U) << b;
    }
    *val_out = v;
    return true;
}

static int32_t decode_axis(const uint8_t *buf, size_t len, uint32_t bit_offset, uint8_t bit_size, bool is_signed)
{
    uint32_t v = 0;
    if (!read_bits(buf, len, bit_offset, bit_size, &v)) { return 0; }
    if (is_signed && (v & (1U << (bit_size - 1U)))) {
        return (int32_t)v - (int32_t)(1U << bit_size);
    }
    return (int32_t)v;
}

static int32_t clamp_move(int64_t v)
{
    if (v > TD_HID_MOVE_MAX) { return TD_HID_MOVE_MAX; }
    if (v < -TD_HID_MOVE_MAX) { return -TD_HID_MOVE_MAX; }
    return (int32_t)v;
}

static void kbd_add_key(td_hid_kbd_t *kbd, uint8_t *nkeys, uint8_t usage)
{
    if (usage <= 0x03U || *nkeys >= TD_HID_KEYS) { return; }
    for (uint8_t i = 0; i < *nkeys; i++) {
        if (kbd->keys[i] == usage) { return; }
    }
    kbd->keys[(*nkeys)++] = usage;
}

bool td_hogp_decode(const td_hogp_map_t *map, uint8_t report_id, const uint8_t *payload, size_t len,
                    td_hogp_event_t *out)
{
    if (!out) { return false; }
    memset(out, 0, sizeof(*out));
    if (!map || !payload || len == 0U) { return false; }

    uint8_t nkeys = 0;
    bool saw_rollover = false;
    uint8_t raw_buttons = 0;
    int64_t dx = 0, dy = 0, wheel = 0;

    for (uint8_t i = 0; i < map->field_count && i < TD_HOGP_FIELDS_MAX; i++) {
        const td_hogp_field_t *f = &map->fields[i];
        if (f->report_id != report_id) { continue; }

        switch ((td_hogp_field_kind_t)f->kind) {
        case TD_HOGP_F_MODS:
            out->has_kbd = true;
            for (uint16_t b = 0; b < f->count; b++) {
                uint32_t at = (uint32_t)f->bit_offset + b;
                if ((size_t)(at >> 3U) >= len) { break; }
                if (read_bit(payload, len, at)) {
                    uint32_t u = (uint32_t)f->umin + b;
                    if (u >= 0xE0U && u <= 0xE7U) {
                        out->kbd.mods |= (uint8_t)(1U << (u - 0xE0U));
                    }
                }
            }
            break;

        case TD_HOGP_F_KEYS_ARRAY:
            out->has_kbd = true;
            for (uint16_t k = 0; k < f->count; k++) {
                uint32_t v = 0;
                if (!read_bits(payload, len, (uint32_t)f->bit_offset + (uint32_t)k * 8U, 8U, &v)) {
                    break;
                }
                if (v == 0x01U) {
                    saw_rollover = true;
                } else if (v >= 0xE0U && v <= 0xE7U) {
                    out->kbd.mods |= (uint8_t)(1U << (v - 0xE0U));
                } else if (v >= 0x04U && v <= 0xDFU) {
                    kbd_add_key(&out->kbd, &nkeys, (uint8_t)v);
                }
            }
            break;

        case TD_HOGP_F_KEYS_BITMAP:
            out->has_kbd = true;
            for (uint16_t b = 0; b < f->count; b++) {
                uint32_t at = (uint32_t)f->bit_offset + b;
                if ((size_t)(at >> 3U) >= len) { break; }
                if (!read_bit(payload, len, at)) { continue; }
                uint32_t u = (uint32_t)f->umin + b;
                if (u >= 0xE0U && u <= 0xE7U) {
                    out->kbd.mods |= (uint8_t)(1U << (u - 0xE0U));
                } else if (u >= 0x04U && u <= 0xDFU) {
                    kbd_add_key(&out->kbd, &nkeys, (uint8_t)u);
                }
            }
            break;

        case TD_HOGP_F_BUTTONS:
            out->has_mouse = true;
            for (uint16_t b = 0; b < f->count; b++) {
                uint32_t at = (uint32_t)f->bit_offset + b;
                if ((size_t)(at >> 3U) >= len) { break; }
                if (read_bit(payload, len, at)) {
                    uint32_t u = (uint32_t)f->umin + b;
                    if (u >= 1U && u <= 8U) {
                        raw_buttons |= (uint8_t)(1U << (u - 1U));
                    }
                }
            }
            break;

        case TD_HOGP_F_REL_X:
            out->has_mouse = true;
            dx += decode_axis(payload, len, f->bit_offset, f->bit_size, f->is_signed);
            break;

        case TD_HOGP_F_REL_Y:
            out->has_mouse = true;
            dy += decode_axis(payload, len, f->bit_offset, f->bit_size, f->is_signed);
            break;

        case TD_HOGP_F_REL_WHEEL:
            out->has_mouse = true;
            wheel += decode_axis(payload, len, f->bit_offset, f->bit_size, f->is_signed);
            break;

        case TD_HOGP_F_LED:
            /* Output field; ignored when decoding Input reports. */
            break;
        }
    }

    if (saw_rollover && nkeys == 0U) {
        out->kbd_rollover = true;
    }

    if (out->has_mouse) {
        out->buttons = raw_buttons & TD_HID_BUTTONS;
        out->dx = clamp_move(dx);
        out->dy = clamp_move(dy);
        out->wheel = clamp_move(wheel);
    }

    return out->has_kbd || out->has_mouse;
}

size_t td_hogp_pack_leds(const td_hogp_map_t *map, uint8_t usb_leds, uint8_t *out, size_t cap)
{
    if (!map || !out || !(map->caps & TD_HOGP_CAP_LED) || map->led_report_bytes == 0U ||
        cap < map->led_report_bytes) {
        return 0U;
    }
    memset(out, 0, map->led_report_bytes);
    for (uint8_t i = 0; i < map->field_count && i < TD_HOGP_FIELDS_MAX; i++) {
        const td_hogp_field_t *f = &map->fields[i];
        if (f->kind != (uint8_t)TD_HOGP_F_LED || f->report_id != map->led_report_id) { continue; }
        for (uint16_t b = 0; b < f->count; b++) {
            uint32_t u = (uint32_t)f->umin + b;
            if (u >= 1U && u <= 5U && (usb_leds & (1U << (u - 1U)))) {
                uint32_t at = (uint32_t)f->bit_offset + b;
                size_t byte_idx = (size_t)(at >> 3U);
                if (byte_idx < map->led_report_bytes) {
                    out[byte_idx] |= (uint8_t)(1U << (at & 7U));
                }
            }
        }
    }
    return map->led_report_bytes;
}

/* ---- Multi-slot mixer & security filter ---- */

void td_hogp_mixer_init(td_hogp_mixer_t *mx)
{
    if (!mx) { return; }
    memset(mx, 0, sizeof(*mx));
}

static void merge_kbd(const td_hogp_mixer_t *mx, td_hid_kbd_t *merged)
{
    memset(merged, 0, sizeof(*merged));
    uint8_t nkeys = 0;
    for (unsigned s = 0; s < TD_HOGP_SLOTS; s++) {
        if (!mx->slot_active[s]) { continue; }
        merged->mods |= mx->slot_kbd[s].mods;
        for (size_t k = 0; k < TD_HID_KEYS; k++) {
            kbd_add_key(merged, &nkeys, mx->slot_kbd[s].keys[k]);
        }
    }
}

static uint8_t merge_buttons(const td_hogp_mixer_t *mx)
{
    uint8_t buttons = 0;
    for (unsigned s = 0; s < TD_HOGP_SLOTS; s++) {
        if (mx->slot_active[s]) {
            buttons |= (uint8_t)(mx->slot_buttons[s] & TD_HID_BUTTONS);
        }
    }
    return buttons;
}

size_t td_hogp_mixer_input(td_hogp_mixer_t *mx, unsigned slot, bool authenticated, const td_hogp_event_t *ev,
                           td_hid_report_t *out, size_t cap)
{
    if (!mx || !ev || slot >= TD_HOGP_SLOTS) { return 0U; }
    if (!out) { cap = 0U; }
    size_t emitted = 0;

    if (ev->has_kbd) {
        if (!authenticated) {
            mx->kbd_blocked++;
        } else {
            mx->slot_active[slot] = true;
            if (ev->kbd_rollover) {
                /* HID Usage Tables §10 ErrorRollOver: keep previously held keys, update modifiers only. */
                mx->slot_kbd[slot].mods = ev->kbd.mods;
            } else {
                mx->slot_kbd[slot] = ev->kbd;
            }
            td_hid_kbd_t merged;
            merge_kbd(mx, &merged);
            if (memcmp(&merged, &mx->out_kbd, sizeof(merged)) != 0 && emitted < cap) {
                memset(&out[emitted], 0, sizeof(out[emitted]));
                out[emitted].kind = TD_HID_KEYBOARD;
                out[emitted].u.kbd = merged;
                emitted++;
                mx->out_kbd = merged;
            }
        }
    }

    if (ev->has_mouse) {
        mx->slot_active[slot] = true;
        mx->slot_buttons[slot] = (uint8_t)(ev->buttons & TD_HID_BUTTONS);
        uint8_t merged_buttons = merge_buttons(mx);
        int32_t dx = clamp_move(ev->dx);
        int32_t dy = clamp_move(ev->dy);
        int32_t wheel = clamp_move(ev->wheel);
        if (dx != 0 || dy != 0 || wheel != 0 || merged_buttons != mx->out_buttons) {
            size_t rem = cap - emitted;
            if (rem > 0U) {
                size_t n = 0;
                td_hid_err_t rc = td_hid_mouse_split(dx, dy, wheel, merged_buttons, out + emitted, rem, &n);
                if (rc == TD_HID_ERR_SPACE) {
                    int64_t lim = (int64_t)rem * (int64_t)TD_HID_STEP_MAX;
                    if (dx > lim) { dx = (int32_t)lim; } else if (dx < -lim) { dx = (int32_t)-lim; }
                    if (dy > lim) { dy = (int32_t)lim; } else if (dy < -lim) { dy = (int32_t)-lim; }
                    if (wheel > lim) { wheel = (int32_t)lim; } else if (wheel < -lim) { wheel = (int32_t)-lim; }
                    rc = td_hid_mouse_split(dx, dy, wheel, merged_buttons, out + emitted, rem, &n);
                }
                if (rc == TD_HID_OK) {
                    emitted += n;
                    mx->out_buttons = merged_buttons;
                }
            }
        }
    }

    return emitted;
}

size_t td_hogp_mixer_release_slot(td_hogp_mixer_t *mx, unsigned slot, td_hid_report_t *out, size_t cap)
{
    if (!mx || slot >= TD_HOGP_SLOTS) { return 0U; }
    if (!out) { cap = 0U; }

    mx->slot_active[slot] = false;
    memset(&mx->slot_kbd[slot], 0, sizeof(mx->slot_kbd[slot]));
    mx->slot_buttons[slot] = 0U;

    size_t emitted = 0;
    td_hid_kbd_t merged_kbd;
    merge_kbd(mx, &merged_kbd);
    if (memcmp(&merged_kbd, &mx->out_kbd, sizeof(merged_kbd)) != 0 && emitted < cap) {
        memset(&out[emitted], 0, sizeof(out[emitted]));
        out[emitted].kind = TD_HID_KEYBOARD;
        out[emitted].u.kbd = merged_kbd;
        emitted++;
        mx->out_kbd = merged_kbd;
    }

    uint8_t merged_buttons = merge_buttons(mx);
    if (merged_buttons != mx->out_buttons && emitted < cap) {
        memset(&out[emitted], 0, sizeof(out[emitted]));
        out[emitted].kind = TD_HID_MOUSE;
        out[emitted].u.mouse.buttons = merged_buttons;
        emitted++;
        mx->out_buttons = merged_buttons;
    }

    return emitted;
}

size_t td_hogp_mixer_release_all(td_hogp_mixer_t *mx, td_hid_report_t *out, size_t cap)
{
    if (!mx) { return 0U; }
    if (!out) { cap = 0U; }

    for (unsigned s = 0; s < TD_HOGP_SLOTS; s++) {
        mx->slot_active[s] = false;
        memset(&mx->slot_kbd[s], 0, sizeof(mx->slot_kbd[s]));
        mx->slot_buttons[s] = 0U;
    }

    size_t emitted = 0;
    td_hid_kbd_t zero_kbd;
    memset(&zero_kbd, 0, sizeof(zero_kbd));
    if (memcmp(&zero_kbd, &mx->out_kbd, sizeof(zero_kbd)) != 0) {
        if (emitted < cap) {
            memset(&out[emitted], 0, sizeof(out[emitted]));
            out[emitted].kind = TD_HID_KEYBOARD;
            emitted++;
        }
        mx->out_kbd = zero_kbd;
    }

    if (mx->out_buttons != 0U) {
        if (emitted < cap) {
            memset(&out[emitted], 0, sizeof(out[emitted]));
            out[emitted].kind = TD_HID_MOUSE;
            emitted++;
        }
        mx->out_buttons = 0U;
    }

    return emitted;
}
