/* Installer answer disk (see td_answer.h): manifest checks, template rendering and a FAT12/16 volume computed
 * sector by sector. The volume keeps a compact entry table, a pool of names and copy source paths and the
 * rendered text; boot sector, FATs and directories are produced on demand, copied files are read through src. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "td_answer.h"

#define SECTOR 512U
#define ROOT_ENTRIES 512U
#define ROOT_SECTORS (ROOT_ENTRIES * 32U / SECTOR)
#define MIN_SECTORS 2048U            /* 1 MiB: the smallest volume */
#define FAT12_LIMIT 4085U            /* fewer clusters: FAT12 (Microsoft's rule) */
#define FAT12_GUARD_LO (FAT12_LIMIT - 16U)  /* 4069: fatgen103 p. 15 +/- 16 guard band */
#define FAT12_GUARD_HI (FAT12_LIMIT + 16U)  /* 4101 */
#define FAT16_LIMIT 65525U           /* fewer clusters: FAT16; more is refused */
#define FAT16_SAFE_MAX (FAT16_LIMIT - 17U)  /* 65508: stays outside 65525 +/- 16 */
#define CLUSTER_MAX 32768U
#define FAT_DATE 0x5C21U             /* 2026-01-01; every time field is 00:00:00 */
#define OUT_NAME_MAX 64U             /* one output path component, bytes */
#define JSON_DEPTH_MAX 4U            /* object > vars array > var object > choices array */
#define NO_PARENT 0xFFFFU

enum { ENT_DIR, ENT_TEXT, ENT_COPY };

/* One file or directory of the volume. Entries are in creation order (manifest order, name order inside copied
 * trees, implicit parents before their first child); clusters are handed out in the same order, so first never
 * decreases along the table and a cluster's owner is found by a forward scan. */
typedef struct {
    uint16_t parent;       /* index of the parent directory, NO_PARENT for the root */
    uint16_t name;         /* pool offset of the component name (NUL-terminated) */
    uint8_t name_len;
    uint8_t kind;          /* ENT_* */
    uint8_t lfn;           /* long name slots before the short entry */
    uint8_t short_name[11];
    uint32_t data;         /* ENT_TEXT: render offset; ENT_COPY: pool offset of the source path */
    uint32_t size;         /* files: bytes; directories: slots * 32 */
    uint32_t first;        /* first cluster, 0 when the entry has none */
    uint32_t clusters;
} ent_t;

struct td_answer_vol {
    td_answer_src_t src;   /* copied file data is read through this while the disk is read */
    uint32_t total;        /* sectors */
    uint32_t clusters;     /* data clusters of the volume (decides the FAT type) */
    uint32_t fat_sectors;  /* per FAT */
    uint32_t root_sector;
    uint32_t data_sector;
    uint32_t cluster_bytes;
    uint32_t serial;
    bool fat16;
    uint8_t label[11];
    uint16_t root_slots;
    uint16_t count;
    ent_t *ent;
    char *pool;
    uint32_t pool_len;
    uint8_t *text;
    uint32_t text_len;
};

static void wipe_bytes(void *p, size_t n)
{
    volatile uint8_t *vp = (volatile uint8_t *)p;
    while (n--) {
        *vp++ = 0;
    }
}

static void detail_set(char *detail, size_t n, const char *fmt, ...)
{
    va_list ap;
    if (!detail || !n) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(detail, n, fmt, ap);
    va_end(ap);
}

/* ---- character rules ------------------------------------------------------------------------------------------ */

static bool is_alpha(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static char upper(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

/* Well-formed UTF-8 (no overlong forms, surrogates or code points past U+10FFFF) and no control characters. */
static bool text_ok(const char *s, size_t min, size_t max)
{
    size_t len = strlen(s);
    if (len < min || len > max) {
        return false;
    }
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)s[i];
        unsigned need;
        uint32_t cp;
        if (c < 0x20 || c == 0x7F) {
            return false;
        }
        if (c < 0x80) {
            i++;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
            cp = c & 0x1FU;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
            cp = c & 0x0FU;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
            cp = c & 0x07U;
        } else {
            return false;
        }
        if (len - i <= need) {
            return false;
        }
        for (unsigned k = 1; k <= need; k++) {
            unsigned char d = (unsigned char)s[i + k];
            if ((d & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (d & 0x3FU);
        }
        if ((need == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) ||
            (need == 3 && (cp < 0x10000 || cp > 0x10FFFF))) {
            return false;
        }
        i += need + 1U;
    }
    return true;
}

static bool key_ok(const char *s)
{
    size_t len = strlen(s);
    if (len < 1 || len > TD_ANSWER_KEY_MAX || !is_alpha(s[0])) {
        return false;
    }
    for (size_t i = 1; i < len; i++) {
        if (!is_alpha(s[i]) && !is_digit(s[i]) && s[i] != '_') {
            return false;
        }
    }
    return true;
}

/* The allowed-character spec of a variable as a 128-bit set: "X-Y" with X < Y is a range, a '-' first or last is
 * literal, everything printable ASCII. "" means printable ASCII except space. False for a malformed spec. */
static bool chars_set(const char *spec, uint32_t set[4])
{
    size_t len = strlen(spec);
    memset(set, 0, 4 * sizeof(set[0]));
    if (!len) {
        for (unsigned c = 0x21; c <= 0x7E; c++) {
            set[c >> 5] |= 1U << (c & 31U);
        }
        return true;
    }
    for (size_t i = 0; i < len; i++) {
        if (spec[i] < 0x20 || spec[i] > 0x7E) {
            return false;
        }
    }
    for (size_t i = 0; i < len;) {
        unsigned lo = (unsigned char)spec[i], hi = lo;
        if (i + 2 < len && spec[i + 1] == '-') {
            hi = (unsigned char)spec[i + 2];
            if (lo >= hi) {
                return false;
            }
            i += 3;
        } else {
            i++;
        }
        for (unsigned c = lo; c <= hi; c++) {
            set[c >> 5] |= 1U << (c & 31U);
        }
    }
    return true;
}

esp_err_t td_answer_check_value(const td_answer_var_t *var, const char *value, char *detail, size_t n)
{
    uint32_t set[4];
    size_t len;
    if (!var || !value) {
        detail_set(detail, n, "no variable or value");
        return ESP_ERR_INVALID_ARG;
    }
    len = strlen(value);
    if (!len) {
        detail_set(detail, n, "%s: empty", var->key);
        return ESP_ERR_INVALID_ARG;
    }
    if (var->kind == TD_ANSWER_VAR_NUMBER) {  /* canonical decimal: digits only, no leading zero but "0" itself */
        uint32_t x = 0;
        for (size_t i = 0; i < len; i++) {
            if (!is_digit(value[i])) {
                detail_set(detail, n, "%s: not a whole number", var->key);
                return ESP_ERR_INVALID_ARG;
            }
        }
        if (value[0] == '0' && len > 1) {
            detail_set(detail, n, "%s: not a whole number", var->key);
            return ESP_ERR_INVALID_ARG;
        }
        if (len > 9) {  /* past every bound (at most 999999999): no need to convert it */
            detail_set(detail, n, "%s: above %lu", var->key, (unsigned long)var->num_max);
            return ESP_ERR_INVALID_ARG;
        }
        for (size_t i = 0; i < len; i++) {
            x = x * 10U + (uint32_t)(value[i] - '0');
        }
        if (x < var->num_min) {
            detail_set(detail, n, "%s: below %lu", var->key, (unsigned long)var->num_min);
            return ESP_ERR_INVALID_ARG;
        }
        if (x > var->num_max) {
            detail_set(detail, n, "%s: above %lu", var->key, (unsigned long)var->num_max);
            return ESP_ERR_INVALID_ARG;
        }
        return ESP_OK;
    }
    if (len > var->max) {
        detail_set(detail, n, "%s: longer than %u bytes", var->key, (unsigned)var->max);
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)value[i];
        if (c < 0x20 || c == 0x7F) {
            detail_set(detail, n, "%s: control character at byte %u", var->key, (unsigned)i);
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (var->kind == TD_ANSWER_VAR_CHOICE) {
        for (unsigned i = 0; i < var->choice_count; i++) {
            if (!strcmp(value, var->choices[i])) {
                return ESP_OK;
            }
        }
        detail_set(detail, n, "%s: not one of the choices", var->key);
        return ESP_ERR_INVALID_ARG;
    }
    if (!chars_set(var->chars, set)) {
        detail_set(detail, n, "%s: bad chars spec", var->key);
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)value[i];
        if (c > 0x7F || !(set[c >> 5] & (1U << (c & 31U)))) {
            detail_set(detail, n, "%s: character not allowed at byte %u", var->key, (unsigned)i);
            return ESP_ERR_INVALID_ARG;
        }
    }
    return ESP_OK;
}

/* One output path component: printable ASCII except " * / : < > ? \ |, not "." or "..", no leading or trailing
 * space, no trailing dot, not a reserved device name (CON, NUL, COM1, ... with any extension). */
static bool out_component_ok(const char *s, size_t len)
{
    static const char *const reserved[] = {"CON", "PRN", "AUX", "NUL"};
    size_t base = 0;
    if (len < 1 || len > OUT_NAME_MAX || s[0] == ' ' || s[len - 1] == ' ' || s[len - 1] == '.') {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (s[i] < 0x20 || s[i] > 0x7E || strchr("\"*/:<>?\\|", s[i])) {
            return false;
        }
    }
    while (base < len && s[base] != '.') {
        base++;
    }
    while (base > 0 && s[base - 1] == ' ') {
        base--;
    }
    for (unsigned i = 0; i < 4; i++) {
        if (base == 3 && upper(s[0]) == reserved[i][0] && upper(s[1]) == reserved[i][1] &&
            upper(s[2]) == reserved[i][2]) {
            return false;
        }
    }
    if (base == 4 && s[3] >= '1' && s[3] <= '9' &&
        ((upper(s[0]) == 'C' && upper(s[1]) == 'O' && upper(s[2]) == 'M') ||
         (upper(s[0]) == 'L' && upper(s[1]) == 'P' && upper(s[2]) == 'T'))) {
        return false;
    }
    return true;
}

/* One source component, the card's rule: [A-Za-z0-9_.-], 1..47 characters, not starting with '.'. */
static bool src_component_ok(const char *s, size_t len)
{
    if (len < 1 || len > TD_ANSWER_NAME_MAX || s[0] == '.') {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (!is_alpha(s[i]) && !is_digit(s[i]) && s[i] != '_' && s[i] != '-' && s[i] != '.') {
            return false;
        }
    }
    return true;
}

/* A '/' separated path: at most TD_ANSWER_PATH_MAX bytes, at most TD_ANSWER_DEPTH_MAX directories plus the name,
 * every component passing ok. Writes why not into why. */
static bool path_ok(const char *p, bool output, const char **why)
{
    size_t total = strlen(p);
    unsigned parts = 0;
    *why = "empty";
    if (!total) {
        return false;
    }
    *why = "too long";
    if (total > TD_ANSWER_PATH_MAX) {
        return false;
    }
    for (const char *s = p;;) {
        const char *slash = strchr(s, '/');
        size_t len = slash ? (size_t)(slash - s) : strlen(s);
        if (!len) {
            *why = "empty component";
            return false;
        }
        if ((len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.')) {
            *why = len == 1 ? "'.' not allowed" : "'..' not allowed";
            return false;
        }
        if (output ? !out_component_ok(s, len) : !src_component_ok(s, len)) {
            *why = output ? "bad component (printable ASCII, no \"*:<>?\\|, no trailing dot or space)"
                          : "bad component ([A-Za-z0-9_.-], 1..47, no leading dot)";
            return false;
        }
        if (++parts > TD_ANSWER_DEPTH_MAX + 1U) {
            *why = "too deep";
            return false;
        }
        if (!slash) {
            break;
        }
        s = slash + 1;
    }
    return true;
}

/* ---- manifest ------------------------------------------------------------------------------------------------- */

/* Before cJSON sees the text: bounded nesting (the parser recurses per level) and no "\u0000" escape (cJSON would
 * cut the string there and the check would see a different value than the text holds). */
static bool json_prescan(const char *s, const char **why)
{
    bool string = false;
    unsigned depth = 0;
    for (; *s; s++) {
        if (string) {
            if (*s == '\\') {
                if (!s[1]) {
                    break;
                }
                if (s[1] == 'u' && !strncmp(s + 2, "0000", 4)) {
                    *why = "manifest: \\u0000 not allowed";
                    return false;
                }
                s++;
            } else if (*s == '"') {
                string = false;
            }
        } else if (*s == '"') {
            string = true;
        } else if (*s == '{' || *s == '[') {
            if (++depth > JSON_DEPTH_MAX) {
                *why = "manifest: nested too deep";
                return false;
            }
        } else if ((*s == '}' || *s == ']') && depth) {
            depth--;
        }
    }
    return true;
}

typedef struct {
    const char *name;
    const cJSON *item;
} field_t;

/* Sort an object's members into f by name. False (and the member's name in *bad) for an unknown or repeated one. */
static bool take_fields(const cJSON *obj, field_t *f, unsigned count, const char **bad)
{
    for (const cJSON *it = obj->child; it; it = it->next) {
        unsigned i;
        for (i = 0; i < count && strcmp(it->string, f[i].name); i++) {
        }
        if (i == count || f[i].item) {
            *bad = it->string;
            return false;
        }
        f[i].item = it;
    }
    return true;
}

static bool int_in(const cJSON *it, int lo, int hi, int *out)
{
    if (!cJSON_IsNumber(it) || it->valuedouble < lo || it->valuedouble > hi ||
        it->valuedouble != (double)(int)it->valuedouble) {
        return false;
    }
    *out = (int)it->valuedouble;
    return true;
}

#define REFUSE(...) do { detail_set(detail, n, __VA_ARGS__); return ESP_ERR_INVALID_ARG; } while (0)

/* A number variable's bounds and default (td_answer.h); "chars" and "choices" are not for it. */
static esp_err_t parse_number(const field_t *f, unsigned i, td_answer_var_t *v, char *detail, size_t n)
{
    int lo = 0, hi = 0, def = 0;
    if (f[7].item && !int_in(f[7].item, 0, (int)TD_ANSWER_NUMBER_MAX, &lo)) REFUSE("vars[%u].min: 0..999999999", i);
    if (!f[5].item) REFUSE("vars[%u].max: required for a number", i);
    if (!int_in(f[5].item, 0, (int)TD_ANSWER_NUMBER_MAX, &hi)) REFUSE("vars[%u].max: 0..999999999 for a number", i);
    if (hi < lo) REFUSE("vars[%u].max: below min", i);
    if (f[6].item) REFUSE("vars[%u].chars: not for a number", i);
    if (f[4].item) REFUSE("vars[%u].choices: only for a choice", i);
    v->num_min = (uint32_t)lo;
    v->num_max = (uint32_t)hi;
    v->max = 1;  /* the longest value in bytes: the digits of the upper bound */
    for (int x = hi; x >= 10; x /= 10) {
        v->max++;
    }
    if (f[2].item) {
        if (!int_in(f[2].item, lo, hi, &def)) REFUSE("vars[%u].default: a whole number in %d..%d", i, lo, hi);
        snprintf(v->def, sizeof(v->def), "%d", def);
        v->has_default = true;
    }
    return ESP_OK;
}

static esp_err_t parse_var(const cJSON *obj, unsigned i, td_answer_set_t *set, char *detail, size_t n)
{
    field_t f[] = {{"key", NULL}, {"label", NULL}, {"default", NULL}, {"kind", NULL}, {"choices", NULL},
                   {"max", NULL}, {"chars", NULL}, {"min", NULL}};
    td_answer_var_t *v = &set->vars[i];
    const char *bad = NULL;
    char why[TD_ANSWER_DETAIL_MAX];
    int max = 64;
    if (!cJSON_IsObject(obj)) REFUSE("vars[%u]: not an object", i);
    if (!take_fields(obj, f, 8, &bad)) REFUSE("vars[%u]: unknown or repeated key %.24s", i, bad);
    if (!cJSON_IsString(f[0].item) || !key_ok(f[0].item->valuestring)) {
        REFUSE("vars[%u].key: [A-Za-z][A-Za-z0-9_]{0,23}", i);
    }
    strcpy(v->key, f[0].item->valuestring);
    for (unsigned k = 0; k < i; k++) {
        if (!strcmp(set->vars[k].key, v->key)) REFUSE("vars[%u].key: %s repeated", i, v->key);
    }
    if (f[1].item) {
        if (!cJSON_IsString(f[1].item) || !text_ok(f[1].item->valuestring, 1, 47)) REFUSE("vars[%u].label: 1..47", i);
        strcpy(v->label, f[1].item->valuestring);
    } else {
        strcpy(v->label, v->key);
    }
    v->kind = TD_ANSWER_VAR_TEXT;
    if (f[3].item) {
        const char *k = cJSON_IsString(f[3].item) ? f[3].item->valuestring : "";
        if (!strcmp(k, "text")) {
            v->kind = TD_ANSWER_VAR_TEXT;
        } else if (!strcmp(k, "secret")) {
            v->kind = TD_ANSWER_VAR_SECRET;
        } else if (!strcmp(k, "choice")) {
            v->kind = TD_ANSWER_VAR_CHOICE;
        } else if (!strcmp(k, "number")) {
            v->kind = TD_ANSWER_VAR_NUMBER;
        } else {
            REFUSE("vars[%u].kind: text, secret, choice or number", i);
        }
    }
    if (v->kind == TD_ANSWER_VAR_NUMBER) {
        return parse_number(f, i, v, detail, n);
    }
    if (f[7].item) REFUSE("vars[%u].min: only for a number", i);
    if (f[5].item && !int_in(f[5].item, 1, (int)TD_ANSWER_VALUE_MAX, &max)) REFUSE("vars[%u].max: 1..128", i);
    v->max = (uint8_t)max;
    if (f[6].item) {
        uint32_t cs[4];
        if (v->kind == TD_ANSWER_VAR_CHOICE) REFUSE("vars[%u].chars: not for a choice", i);
        if (!cJSON_IsString(f[6].item) || !f[6].item->valuestring[0] || strlen(f[6].item->valuestring) > 95 ||
            !chars_set(f[6].item->valuestring, cs)) {
            REFUSE("vars[%u].chars: 1..95 printable ASCII, X-Y ranges with X<Y", i);
        }
        strcpy(v->chars, f[6].item->valuestring);
    }
    if (v->kind == TD_ANSWER_VAR_CHOICE) {
        const cJSON *c;
        if (!cJSON_IsArray(f[4].item)) REFUSE("vars[%u].choices: required for a choice", i);
        cJSON_ArrayForEach(c, f[4].item) {
            if (v->choice_count >= TD_ANSWER_CHOICES_MAX) REFUSE("vars[%u].choices: at most 8", i);
            if (!cJSON_IsString(c) || !text_ok(c->valuestring, 1, TD_ANSWER_CHOICE_MAX) ||
                strlen(c->valuestring) > v->max) {
                REFUSE("vars[%u].choices[%u]: 1..24 bytes, within max", i, (unsigned)v->choice_count);
            }
            strcpy(v->choices[v->choice_count++], c->valuestring);
        }
        if (!v->choice_count) REFUSE("vars[%u].choices: at least one", i);
    } else if (f[4].item) {
        REFUSE("vars[%u].choices: only for a choice", i);
    }
    if (f[2].item) {
        if (!cJSON_IsString(f[2].item)) REFUSE("vars[%u].default: not a string", i);
        if (td_answer_check_value(v, f[2].item->valuestring, why, sizeof(why)) != ESP_OK) {
            REFUSE("vars[%u].default: %s", i, why);
        }
        strcpy(v->def, f[2].item->valuestring);
        v->has_default = true;
    }
    return ESP_OK;
}

static esp_err_t parse_file(const cJSON *obj, unsigned i, td_answer_set_t *set, char *detail, size_t n)
{
    field_t f[] = {{"path", NULL}, {"template", NULL}, {"copy", NULL}};
    td_answer_file_t *file = &set->files[i];
    const char *bad = NULL, *why = NULL;
    const cJSON *src;
    if (!cJSON_IsObject(obj)) REFUSE("files[%u]: not an object", i);
    if (!take_fields(obj, f, 3, &bad)) REFUSE("files[%u]: unknown or repeated key %.24s", i, bad);
    if (!cJSON_IsString(f[0].item)) REFUSE("files[%u].path: required string", i);
    if (!path_ok(f[0].item->valuestring, true, &why)) REFUSE("files[%u].path: %s", i, why);
    if (!f[1].item == !f[2].item) REFUSE("files[%u]: exactly one of template and copy", i);
    src = f[1].item ? f[1].item : f[2].item;
    file->kind = f[1].item ? TD_ANSWER_FILE_TEMPLATE : TD_ANSWER_FILE_COPY;
    if (!cJSON_IsString(src)) REFUSE("files[%u].%s: not a string", i, f[1].item ? "template" : "copy");
    if (!path_ok(src->valuestring, false, &why)) REFUSE("files[%u].%s: %s", i, f[1].item ? "template" : "copy", why);
    strcpy(file->path, f[0].item->valuestring);
    strcpy(file->source, src->valuestring);
    return ESP_OK;
}

static esp_err_t parse_root(const cJSON *root, td_answer_set_t *set, char *detail, size_t n)
{
    field_t f[] = {{"name", NULL}, {"label", NULL}, {"image", NULL}, {"summary", NULL}, {"vars", NULL},
                   {"files", NULL}};
    field_t s[] = {{"target", NULL}, {"destructive", NULL}};
    const char *bad = NULL;
    const cJSON *it;
    esp_err_t err;
    if (!cJSON_IsObject(root)) REFUSE("manifest: not a JSON object");
    if (!take_fields(root, f, 6, &bad)) REFUSE("manifest: unknown or repeated key %.32s", bad);
    if (!cJSON_IsString(f[0].item) || !text_ok(f[0].item->valuestring, 1, 47)) REFUSE("name: 1..47 bytes");
    strcpy(set->name, f[0].item->valuestring);
    it = f[1].item;
    if (!cJSON_IsString(it) || !it->valuestring[0] || strlen(it->valuestring) > TD_ANSWER_LABEL_MAX) {
        REFUSE("label: 1..11 of A-Z 0-9 _ -");
    }
    for (const char *c = it->valuestring; *c; c++) {
        if (!(*c >= 'A' && *c <= 'Z') && !is_digit(*c) && *c != '_' && *c != '-') REFUSE("label: 1..11 of A-Z 0-9 _ -");
    }
    strcpy(set->label, it->valuestring);
    if (f[2].item) {
        if (!cJSON_IsString(f[2].item) || !text_ok(f[2].item->valuestring, 1, 47) ||
            strchr(f[2].item->valuestring, '/')) {
            REFUSE("image: 1..47 bytes, no '/'");
        }
        strcpy(set->image, f[2].item->valuestring);
    }
    if (!cJSON_IsObject(f[3].item)) REFUSE("summary: required object");
    if (!take_fields(f[3].item, s, 2, &bad)) REFUSE("summary: unknown or repeated key %.32s", bad);
    if (!cJSON_IsString(s[0].item) || !text_ok(s[0].item->valuestring, 1, 95)) REFUSE("summary.target: 1..95 bytes");
    if (!cJSON_IsString(s[1].item) || !text_ok(s[1].item->valuestring, 1, 159)) {
        REFUSE("summary.destructive: 1..159 bytes");
    }
    strcpy(set->target, s[0].item->valuestring);
    strcpy(set->destructive, s[1].item->valuestring);
    if (f[4].item) {
        if (!cJSON_IsArray(f[4].item)) REFUSE("vars: not an array");
        cJSON_ArrayForEach(it, f[4].item) {
            if (set->var_count >= TD_ANSWER_VARS_MAX) REFUSE("vars: at most 16");
            err = parse_var(it, set->var_count, set, detail, n);
            if (err != ESP_OK) {
                return err;
            }
            set->var_count++;
        }
    }
    if (!cJSON_IsArray(f[5].item)) REFUSE("files: required array");
    cJSON_ArrayForEach(it, f[5].item) {
        if (set->file_count >= TD_ANSWER_FILES_MAX) REFUSE("files: at most 32");
        err = parse_file(it, set->file_count, set, detail, n);
        if (err != ESP_OK) {
            return err;
        }
        set->file_count++;
    }
    if (!set->file_count) REFUSE("files: at least one");
    return ESP_OK;
}

esp_err_t td_answer_parse(const char *json, td_answer_set_t *set, char *detail, size_t n)
{
    const char *why = NULL;
    cJSON *root;
    esp_err_t err;
    size_t len;
    if (!json || !set) {
        detail_set(detail, n, "no manifest");
        return ESP_ERR_INVALID_ARG;
    }
    memset(set, 0, sizeof(*set));
    len = strlen(json);
    if (len > TD_ANSWER_MANIFEST_MAX) {
        detail_set(detail, n, "manifest: over %u bytes", TD_ANSWER_MANIFEST_MAX);
        return ESP_ERR_INVALID_SIZE;
    }
    if (!json_prescan(json, &why)) {
        detail_set(detail, n, "%s", why);
        return ESP_ERR_INVALID_ARG;
    }
    root = cJSON_ParseWithLengthOpts(json, len + 1, NULL, 1);
    if (!root) {
        detail_set(detail, n, "manifest: not valid JSON");
        return ESP_ERR_INVALID_ARG;
    }
    err = parse_root(root, set, detail, n);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        memset(set, 0, sizeof(*set));
    }
    return err;
}

/* ---- build: entries, copies, templates ------------------------------------------------------------------------ */

typedef struct {
    const td_answer_src_t *src;
    const td_answer_set_t *set;
    const char *val[TD_ANSWER_VARS_MAX];  /* the value of each variable (points into values or set) */
    ent_t *ent;                           /* TD_ANSWER_ENTRIES_MAX slots while building */
    unsigned count;
    char *pool;
    uint32_t pool_len, pool_cap;
    unsigned copied;
    uint8_t *text;
    uint32_t text_len;
    char spath[TD_ANSWER_PATH_MAX + 2];   /* the source path being copied, grown and cut per level */
    char opath[TD_ANSWER_PATH_MAX + 2];   /* the output path being copied */
    char *detail;
    size_t n;
} builder_t;

typedef struct {
    char name[TD_ANSWER_NAME_MAX + 1];
    bool is_dir;
    uint64_t size;
} item_t;

typedef struct {
    item_t *items;
    unsigned count, cap;
    bool bad, overflow, nomem;
} listing_t;

#define BREFUSE(err, ...) do { detail_set(b->detail, b->n, __VA_ARGS__); return (err); } while (0)

static esp_err_t pool_add(builder_t *b, const char *s, size_t len, uint32_t *at)
{
    if (b->pool_len + len + 1U > b->pool_cap) {
        uint32_t cap = b->pool_cap ? b->pool_cap : 512U;
        char *p;
        while (cap < b->pool_len + len + 1U) {
            cap *= 2U;
        }
        p = realloc(b->pool, cap);
        if (!p) BREFUSE(ESP_ERR_NO_MEM, "out of memory");
        b->pool = p;
        b->pool_cap = cap;
    }
    memcpy(b->pool + b->pool_len, s, len);
    b->pool[b->pool_len + len] = 0;
    *at = b->pool_len;
    b->pool_len += (uint32_t)len + 1U;
    return ESP_OK;
}

static unsigned count_parts(const char *p)
{
    unsigned parts = 1;
    for (; *p; p++) {
        parts += *p == '/';
    }
    return parts;
}

static bool same_ci(const char *a, const char *b, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (upper(a[i]) != upper(b[i])) {
            return false;
        }
    }
    return true;
}

/* The child of parent named name (case-insensitively), or -1. *exact: the spelling matches too. */
static int find_child(const builder_t *b, uint16_t parent, const char *name, size_t len, bool *exact)
{
    for (unsigned i = 0; i < b->count; i++) {
        const ent_t *e = &b->ent[i];
        if (e->parent == parent && e->name_len == len && same_ci(b->pool + e->name, name, len)) {
            *exact = !memcmp(b->pool + e->name, name, len);
            return (int)i;
        }
    }
    return -1;
}

/* Find or make the entry for one component under parent. A directory is shared when the spelling matches; any
 * other meeting of two names that FAT would treat as one is refused. */
static esp_err_t add_child(builder_t *b, uint16_t parent, const char *name, size_t len, uint8_t kind,
                           const char *path, uint16_t *out)
{
    bool exact = false;
    int at = find_child(b, parent, name, len, &exact);
    esp_err_t err;
    if (at >= 0) {
        if (!exact) BREFUSE(ESP_ERR_INVALID_ARG, "%.80s: names differ only in case", path);
        if (kind == ENT_DIR && b->ent[at].kind == ENT_DIR) {
            *out = (uint16_t)at;
            return ESP_OK;
        }
        if (kind == ENT_DIR || b->ent[at].kind == ENT_DIR) {
            BREFUSE(ESP_ERR_INVALID_ARG, "%.72s: both a file and a directory", path);
        }
        BREFUSE(ESP_ERR_INVALID_ARG, "%.80s: written twice", path);
    }
    if (b->count >= TD_ANSWER_ENTRIES_MAX) BREFUSE(ESP_ERR_INVALID_SIZE, "more than 128 files and directories");
    ent_t *e = &b->ent[b->count];
    memset(e, 0, sizeof(*e));
    uint32_t name_at;
    err = pool_add(b, name, len, &name_at);
    if (err != ESP_OK) {
        return err;
    }
    e->parent = parent;
    e->name = (uint16_t)name_at;
    e->name_len = (uint8_t)len;
    e->kind = kind;
    *out = (uint16_t)b->count++;
    return ESP_OK;
}

/* Every component of an output path; the parents become (or join) directories, the last one is of kind. */
static esp_err_t add_path(builder_t *b, const char *path, uint8_t kind, uint16_t *out)
{
    uint16_t parent = NO_PARENT;
    for (const char *s = path;;) {
        const char *slash = strchr(s, '/');
        size_t len = slash ? (size_t)(slash - s) : strlen(s);
        esp_err_t err = add_child(b, parent, s, len, slash ? ENT_DIR : kind, path, &parent);
        if (err != ESP_OK) {
            return err;
        }
        if (!slash) {
            *out = parent;
            return ESP_OK;
        }
        s = slash + 1;
    }
}

static void collect(void *arg, const char *name, bool is_dir, uint64_t size)
{
    listing_t *l = arg;
    size_t len = name ? strlen(name) : 0;
    if (l->overflow || l->nomem) {
        return;
    }
    if (!src_component_ok(name ? name : "", len)) {
        l->bad = true;
        return;
    }
    if (l->count >= TD_ANSWER_ENTRIES_MAX) {
        l->overflow = true;
        return;
    }
    if (l->count == l->cap) {
        unsigned cap = l->cap ? l->cap * 2U : 8U;
        item_t *p = realloc(l->items, cap * sizeof(*p));
        if (!p) {
            l->nomem = true;
            return;
        }
        l->items = p;
        l->cap = cap;
    }
    item_t *it = &l->items[l->count++];
    memcpy(it->name, name, len + 1U);
    it->is_dir = is_dir;
    it->size = size;
}

static esp_err_t add_copy_file(builder_t *b, uint16_t at, uint64_t size)
{
    uint32_t src_at;
    esp_err_t err;
    if (++b->copied > TD_ANSWER_COPY_FILES_MAX) BREFUSE(ESP_ERR_INVALID_SIZE, "more than 64 copied files");
    if (size > 0xFFFFFFFFULL) BREFUSE(ESP_ERR_INVALID_SIZE, "%.80s: over 4 GiB", b->spath);
    err = pool_add(b, b->spath, strlen(b->spath), &src_at);
    if (err != ESP_OK) {
        return err;
    }
    b->ent[at].data = src_at;
    b->ent[at].size = (uint32_t)size;
    return ESP_OK;
}

/* The contents of the source directory b->spath into the output directory dir (b->opath), in name order. */
static esp_err_t copy_dir(builder_t *b, uint16_t dir)
{
    listing_t l = {0};
    esp_err_t err = b->src->list(b->src->ctx, b->spath, collect, &l);
    size_t slen = strlen(b->spath), olen = strlen(b->opath);
    if (err == ESP_OK && l.nomem) {
        err = ESP_ERR_NO_MEM;
        detail_set(b->detail, b->n, "out of memory");
    } else if (err != ESP_OK) {
        detail_set(b->detail, b->n, "%.64s: card error 0x%x", b->spath, (unsigned)err);
    } else if (l.bad) {
        err = ESP_ERR_INVALID_ARG;
        detail_set(b->detail, b->n, "%.64s: a name breaks the card's rules", b->spath);
    } else if (l.overflow) {
        err = ESP_ERR_INVALID_SIZE;
        detail_set(b->detail, b->n, "more than 128 files and directories");
    }
    for (unsigned i = 1; i < l.count; i++) {  /* name order, whatever order the card listed */
        item_t t = l.items[i];
        unsigned k = i;
        for (; k > 0 && strcmp(l.items[k - 1].name, t.name) > 0; k--) {
            l.items[k] = l.items[k - 1];
        }
        l.items[k] = t;
    }
    for (unsigned i = 0; err == ESP_OK && i < l.count; i++) {
        const item_t *it = &l.items[i];
        size_t len = strlen(it->name);
        uint16_t at;
        if (slen + 1U + len > TD_ANSWER_PATH_MAX || olen + 1U + len > TD_ANSWER_PATH_MAX) {
            err = ESP_ERR_INVALID_ARG;
            detail_set(b->detail, b->n, "%.64s/%s: path too long", b->spath, it->name);
            break;
        }
        snprintf(b->spath + slen, sizeof(b->spath) - slen, "/%s", it->name);
        snprintf(b->opath + olen, sizeof(b->opath) - olen, "/%s", it->name);
        if (count_parts(b->spath) > TD_ANSWER_DEPTH_MAX + (it->is_dir ? 0U : 1U) ||
            count_parts(b->opath) > TD_ANSWER_DEPTH_MAX + (it->is_dir ? 0U : 1U)) {
            err = ESP_ERR_INVALID_ARG;
            detail_set(b->detail, b->n, "%.80s: too deep", b->spath);
        } else if (!out_component_ok(it->name, len)) {
            err = ESP_ERR_INVALID_ARG;
            detail_set(b->detail, b->n, "%.64s: name not allowed on the disk", b->spath);
        } else {
            err = add_child(b, dir, it->name, len, it->is_dir ? ENT_DIR : ENT_COPY, b->opath, &at);
            if (err == ESP_OK) {
                err = it->is_dir ? copy_dir(b, at) : add_copy_file(b, at, it->size);
            }
        }
        b->spath[slen] = 0;
        b->opath[olen] = 0;
    }
    free(l.items);
    return err;
}

static esp_err_t add_copy(builder_t *b, unsigned i)
{
    const td_answer_file_t *f = &b->set->files[i];
    bool is_dir = false;
    uint64_t size = 0;
    uint16_t at;
    esp_err_t err = b->src->stat(b->src->ctx, f->source, &is_dir, &size);
    if (err == ESP_ERR_NOT_FOUND) BREFUSE(err, "files[%u].copy: %.64s not found", i, f->source);
    if (err != ESP_OK) BREFUSE(err, "files[%u].copy: card error 0x%x", i, (unsigned)err);
    snprintf(b->spath, sizeof(b->spath), "%s", f->source);
    snprintf(b->opath, sizeof(b->opath), "%s", f->path);
    if (is_dir && (count_parts(f->source) > TD_ANSWER_DEPTH_MAX || count_parts(f->path) > TD_ANSWER_DEPTH_MAX)) {
        BREFUSE(ESP_ERR_INVALID_ARG, "files[%u]: directory too deep", i);
    }
    err = add_path(b, f->path, is_dir ? ENT_DIR : ENT_COPY, &at);
    if (err != ESP_OK) {
        return err;
    }
    return is_dir ? copy_dir(b, at) : add_copy_file(b, at, size);
}

typedef enum { ESC_NONE, ESC_XML, ESC_YAML, ESC_PRESEED, ESC_SH } esc_kind_t;

static uint32_t emit_escaped(esc_kind_t esc, const char *val, uint8_t *out)
{
    if (esc == ESC_NONE) {
        size_t n = strlen(val);
        if (out) {
            memcpy(out, val, n);
        }
        return (uint32_t)n;
    }
    uint32_t o = 0;
    for (const unsigned char *p = (const unsigned char *)val; *p; p++) {
        const char *rep = NULL;
        switch (esc) {
        case ESC_XML:
            if (*p == '&') {
                rep = "&amp;";
            } else if (*p == '<') {
                rep = "&lt;";
            } else if (*p == '>') {
                rep = "&gt;";
            } else if (*p == '"') {
                rep = "&quot;";
            } else if (*p == '\'') {
                rep = "&apos;";
            }
            break;
        case ESC_YAML:
            if (*p == '\\') {
                rep = "\\\\";
            } else if (*p == '"') {
                rep = "\\\"";
            }
            break;
        case ESC_PRESEED:
            if (*p == '\\') {
                rep = "\\\\";
            }
            break;
        case ESC_SH:
            if (*p == '\'') {
                rep = "'\\''";
            }
            break;
        default:
            break;
        }
        if (rep) {
            size_t rl = strlen(rep);
            if (out) {
                memcpy(out + o, rep, rl);
            }
            o += (uint32_t)rl;
        } else {
            if (out) {
                out[o] = *p;
            }
            o++;
        }
    }
    return o;
}

/* Render template t (name for the reason) into out, or only measure it when out is NULL. Supports {{key}} and
 * explicit escape filters {{key|xml}}, {{key|yaml}}, {{key|preseed}} and {{key|sh}}. */
static esp_err_t render(builder_t *b, const char *name, const uint8_t *t, uint32_t len, uint8_t *out,
                        uint32_t *out_len)
{
    uint32_t o = 0;
    for (uint32_t i = 0; i < len;) {
        if (t[i] != '{' || i + 1U >= len || t[i + 1] != '{') {
            if (out) {
                out[o] = t[i];
            }
            o++;
            i++;
            continue;
        }
        uint32_t k = i + 2U;
        if (k < len && is_alpha((char)t[k])) {
            for (k++; k < len && k - (i + 2U) <= TD_ANSWER_KEY_MAX &&
                 (is_alpha((char)t[k]) || is_digit((char)t[k]) || t[k] == '_'); k++) {
            }
        }
        uint32_t klen = k - (i + 2U);
        if (!klen || klen > TD_ANSWER_KEY_MAX) {
            BREFUSE(ESP_ERR_INVALID_ARG, "template %.48s: bad or unclosed '{{' at byte %u", name, (unsigned)i);
        }
        esc_kind_t esc = ESC_NONE;
        if (k < len && t[k] == '|') {
            uint32_t f0 = k + 1U, f = f0;
            while (f < len && f - f0 <= 16U && (is_alpha((char)t[f]) || is_digit((char)t[f]) || t[f] == '_')) {
                f++;
            }
            uint32_t flen = f - f0;
            if (!flen || flen > 16U || f + 1U >= len || t[f] != '}' || t[f + 1] != '}') {
                BREFUSE(ESP_ERR_INVALID_ARG, "template %.48s: bad or unclosed '{{' at byte %u", name, (unsigned)i);
            }
            if (flen == 3U && !memcmp(t + f0, "xml", 3)) {
                esc = ESC_XML;
            } else if (flen == 4U && !memcmp(t + f0, "yaml", 4)) {
                esc = ESC_YAML;
            } else if (flen == 7U && !memcmp(t + f0, "preseed", 7)) {
                esc = ESC_PRESEED;
            } else if (flen == 2U && !memcmp(t + f0, "sh", 2)) {
                esc = ESC_SH;
            } else {
                BREFUSE(ESP_ERR_INVALID_ARG, "template %.48s: unknown filter %.*s", name, (int)flen,
                        (const char *)t + f0);
            }
            k = f;
        } else if (k + 1U >= len || t[k] != '}' || t[k + 1] != '}') {
            BREFUSE(ESP_ERR_INVALID_ARG, "template %.48s: bad or unclosed '{{' at byte %u", name, (unsigned)i);
        }
        unsigned v;
        for (v = 0; v < b->set->var_count; v++) {
            if (strlen(b->set->vars[v].key) == klen && !memcmp(b->set->vars[v].key, t + i + 2U, klen)) {
                break;
            }
        }
        if (v == b->set->var_count) {
            BREFUSE(ESP_ERR_INVALID_ARG, "template %.48s: unknown key %.*s", name, (int)klen,
                    (const char *)t + i + 2U);
        }
        o += emit_escaped(esc, b->val[v], out ? out + o : NULL);
        i = k + 2U;
    }
    *out_len = o;
    return ESP_OK;
}

static esp_err_t read_template(builder_t *b, unsigned i, uint8_t **buf, uint32_t *len)
{
    const char *source = b->set->files[i].source;
    bool is_dir = false;
    uint64_t size = 0;
    esp_err_t err = b->src->stat(b->src->ctx, source, &is_dir, &size);
    *buf = NULL;
    if (err == ESP_ERR_NOT_FOUND) BREFUSE(err, "files[%u].template: %.64s not found", i, source);
    if (err != ESP_OK) BREFUSE(err, "files[%u].template: card error 0x%x", i, (unsigned)err);
    if (is_dir) BREFUSE(ESP_ERR_INVALID_ARG, "files[%u].template: %.64s is a directory", i, source);
    if (size > TD_ANSWER_TEMPLATE_MAX) BREFUSE(ESP_ERR_INVALID_SIZE, "template %.48s: over 16384 bytes", source);
    *len = (uint32_t)size;
    *buf = malloc(size ? (size_t)size : 1U);
    if (!*buf) BREFUSE(ESP_ERR_NO_MEM, "out of memory");
    err = size ? b->src->read(b->src->ctx, source, 0, *buf, (uint32_t)size) : ESP_OK;
    if (err != ESP_OK) {
        free(*buf);
        *buf = NULL;
        BREFUSE(err, "template %.48s: card error 0x%x", source, (unsigned)err);
    }
    return ESP_OK;
}

/* Single pass: read each template once, measure its rendered length, grow b->text (wiping any replaced buffer) and
 * render while the template is in RAM. */
static esp_err_t render_all(builder_t *b, const uint16_t *at)
{
    for (unsigned i = 0; i < b->set->file_count; i++) {
        uint8_t *t = NULL;
        uint32_t len = 0, rlen = 0;
        esp_err_t err;
        if (b->set->files[i].kind != TD_ANSWER_FILE_TEMPLATE) {
            continue;
        }
        err = read_template(b, i, &t, &len);
        if (err != ESP_OK) {
            return err;
        }
        err = render(b, b->set->files[i].source, t, len, NULL, &rlen);
        if (err == ESP_OK && rlen > TD_ANSWER_RENDER_MAX - b->text_len) {
            err = ESP_ERR_INVALID_SIZE;
            detail_set(b->detail, b->n, "rendered text over %u bytes", TD_ANSWER_RENDER_MAX);
        }
        if (err == ESP_OK) {
            uint32_t o = b->text_len;
            b->ent[at[i]].size = rlen;
            b->ent[at[i]].data = o;
            if (rlen) {
                uint32_t need = o + rlen;
                uint8_t *nb = malloc(need);
                if (!nb) {
                    err = ESP_ERR_NO_MEM;
                    detail_set(b->detail, b->n, "out of memory");
                } else {
                    if (o) {
                        memcpy(nb, b->text, o);
                        wipe_bytes(b->text, o);
                    }
                    free(b->text);
                    b->text = nb;
                    err = render(b, b->set->files[i].source, t, len, b->text + o, &rlen);
                    b->text_len = need;
                }
            }
        }
        free(t);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

static esp_err_t resolve_values(builder_t *b, const td_answer_values_t *values)
{
    char why[TD_ANSWER_DETAIL_MAX];
    for (unsigned v = 0; v < b->set->var_count; v++) {
        const td_answer_var_t *var = &b->set->vars[v];
        b->val[v] = var->has_default ? var->def : NULL;
        for (unsigned k = 0; values && k < values->count && k < TD_ANSWER_VARS_MAX; k++) {
            if (!strncmp(values->pairs[k].key, var->key, sizeof(values->pairs[k].key)) &&
                memchr(values->pairs[k].value, 0, sizeof(values->pairs[k].value))) {
                b->val[v] = values->pairs[k].value;
                break;
            }
        }
        if (!b->val[v]) BREFUSE(ESP_ERR_INVALID_ARG, "variable %s has no value", var->key);
        if (td_answer_check_value(var, b->val[v], why, sizeof(why)) != ESP_OK) {
            BREFUSE(ESP_ERR_INVALID_ARG, "%s", why);
        }
    }
    return ESP_OK;
}

/* ---- build: layout -------------------------------------------------------------------------------------------- */

static bool short_char(char c)
{
    return (c >= 'A' && c <= 'Z') || is_digit(c) || (c && strchr("$%'-_@~`!(){}^#&", c));
}

/* name as an 11-byte 8.3 entry name when it already is one: base 1..8, optional extension 1..3, short-name
 * characters only, after upper-casing when fold is set. */
static bool as_83(const char *name, size_t len, bool fold, uint8_t out[11])
{
    const char *dot = memchr(name, '.', len);
    size_t base = dot ? (size_t)(dot - name) : len, ext = dot ? len - base - 1U : 0;
    if (base < 1 || base > 8 || ext > 3 || (dot && (!ext || memchr(dot + 1, '.', ext)))) {
        return false;
    }
    memset(out, ' ', 11);
    for (size_t i = 0; i < len; i++) {
        char c = fold ? upper(name[i]) : name[i];
        if (i == base) {
            continue;
        }
        if (!short_char(c)) {
            return false;
        }
        out[i < base ? i : 8 + (i - base - 1U)] = (uint8_t)c;
    }
    return true;
}

/* Whether short is taken in directory d: by a literal 8.3 spelling (reserved for its owner), by a name already
 * given or by the volume label (root only). */
static bool short_used(const builder_t *b, uint16_t d, const uint8_t *s, const uint8_t *label)
{
    uint8_t cand[11];
    if (label && !memcmp(s, label, 11)) {
        return true;
    }
    for (unsigned i = 0; i < b->count; i++) {
        const ent_t *e = &b->ent[i];
        if (e->parent != d) {
            continue;
        }
        if ((e->short_name[0] && !memcmp(e->short_name, s, 11)) ||
            (as_83(b->pool + e->name, e->name_len, true, cand) && !memcmp(cand, s, 11))) {
            return true;
        }
    }
    return false;
}

/* Short names of one directory's children, Windows style: a name that upper-cases to a free 8.3 name keeps it;
 * any other gets the basis name (upper case, spaces and dots dropped up to the last dot, +,;=[] as '_', up to 8
 * characters before the last dot, up to 3 after the last) with the lowest free "~N" tail. A long name entry is written
 * for every name that differs from its short name. */
static void short_names(builder_t *b, uint16_t d, const uint8_t *label)
{
    for (unsigned i = 0; i < b->count; i++) {
        ent_t *e = &b->ent[i];
        const char *name = b->pool + e->name;
        uint8_t s[11];
        char shown[13];
        size_t at = 0;
        if (e->parent != d) {
            continue;
        }
        if (!as_83(name, e->name_len, true, s) || (label && !memcmp(s, label, 11))) {
            s[0] = 0;
        } else {
            for (unsigned k = 0; k < b->count; k++) {
                if (b->ent[k].parent == d && b->ent[k].short_name[0] && !memcmp(b->ent[k].short_name, s, 11)) {
                    s[0] = 0;
                }
            }
        }
        if (!s[0]) {
            char prim[9], ext[4];
            size_t pn = 0, xn = 0, start = 0;
            const char *last = NULL;
            while (start < e->name_len && (name[start] == '.' || name[start] == ' ')) {
                start++;
            }
            for (size_t k = start; k < e->name_len; k++) {
                if (name[k] == '.') {
                    last = name + k;
                }
            }
            size_t base_end = last ? (size_t)(last - name) : e->name_len;
            for (size_t k = start; k < base_end && pn < 8; k++) {
                if (name[k] == '.' || name[k] == ' ') {
                    continue;
                }
                prim[pn++] = strchr("+,;=[]", name[k]) ? '_' : upper(name[k]);
            }
            for (const char *c = last ? last + 1 : name + e->name_len; *c && c < name + e->name_len && xn < 3; c++) {
                if (*c != ' ') {
                    ext[xn++] = strchr("+,;=[]", *c) ? '_' : upper(*c);
                }
            }
            if (!pn) {
                prim[pn++] = '_';
            }
            for (unsigned tail = 1;; tail++) {
                char t[12];
                int tl = snprintf(t, sizeof(t), "~%u", tail);
                size_t keep = pn + (size_t)tl > 8 ? 8 - (size_t)tl : pn;
                memset(s, ' ', 11);
                memcpy(s, prim, keep);
                memcpy(s + keep, t, (size_t)tl);
                memcpy(s + 8, ext, xn);
                if (!short_used(b, d, s, label)) {
                    break;
                }
            }
        }
        memcpy(e->short_name, s, 11);
        for (unsigned k = 0; k < 8 && s[k] != ' '; k++) {
            shown[at++] = (char)s[k];
        }
        if (s[8] != ' ') {
            shown[at++] = '.';
            for (unsigned k = 8; k < 11 && s[k] != ' '; k++) {
                shown[at++] = (char)s[k];
            }
        }
        e->lfn = (at == e->name_len && !memcmp(shown, name, at)) ? 0 : (uint8_t)((e->name_len + 12U) / 13U);
    }
}

static uint32_t fnv(uint32_t h, const void *data, size_t len)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < len; i++) {
        h = (h ^ p[i]) * 16777619U;
    }
    return h;
}

/* Sectors per FAT, data start and total for a volume of n clusters of spc sectors, padded to at least 1 MiB.
 * Avoids the +/- 16 cluster guard band around 4085 (fatgen103 p. 15) so every FAT driver agrees on FAT12 vs FAT16. */
static void geometry(td_answer_vol_t *v, uint32_t n, uint32_t spc)
{
    for (;;) {
        if (n >= FAT12_GUARD_LO && n <= FAT12_GUARD_HI) {
            n = FAT12_GUARD_HI + 1U;
        }
        uint32_t fat_bytes = n >= FAT12_LIMIT ? (n + 2U) * 2U : ((n + 2U) * 3U + 1U) / 2U;
        v->fat_sectors = (fat_bytes + SECTOR - 1U) / SECTOR;
        v->root_sector = 1U + 2U * v->fat_sectors;
        v->data_sector = v->root_sector + ROOT_SECTORS;
        v->total = v->data_sector + n * spc;
        if (v->total >= MIN_SECTORS) {
            break;
        }
        n = (MIN_SECTORS - v->data_sector + spc - 1U) / spc;
    }
    v->clusters = n;
    v->fat16 = n >= FAT12_LIMIT;
    v->cluster_bytes = spc * SECTOR;
}

static esp_err_t layout(builder_t *b, td_answer_vol_t *v)
{
    uint32_t slots = 1;  /* the label */
    memset(v->label, ' ', 11);
    memcpy(v->label, b->set->label, strlen(b->set->label));
    short_names(b, NO_PARENT, v->label);
    for (unsigned i = 0; i < b->count; i++) {
        if (b->ent[i].kind == ENT_DIR) {
            short_names(b, (uint16_t)i, NULL);
        }
    }
    for (unsigned i = 0; i < b->count; i++) {
        const ent_t *e = &b->ent[i];
        if (e->parent == NO_PARENT) {
            slots += e->lfn + 1U;
        } else {
            b->ent[e->parent].size += (e->lfn + 1U) * 32U;
        }
        if (e->kind == ENT_DIR) {
            b->ent[i].size += 64U;  /* "." and ".." */
        }
    }
    if (slots > ROOT_ENTRIES) BREFUSE(ESP_ERR_INVALID_SIZE, "root directory needs %u of 512 entries", (unsigned)slots);
    v->root_slots = (uint16_t)slots;
    for (uint32_t cs = SECTOR;; cs *= 2U) {
        uint64_t need = 0;
        for (unsigned i = 0; i < b->count; i++) {
            need += ((uint64_t)b->ent[i].size + cs - 1U) / cs;
        }
        if (need <= FAT16_SAFE_MAX) {
            uint32_t next = 2;
            geometry(v, (uint32_t)need, cs / SECTOR);
            for (unsigned i = 0; i < b->count; i++) {
                ent_t *e = &b->ent[i];
                e->clusters = (uint32_t)(((uint64_t)e->size + cs - 1U) / cs);
                e->first = e->clusters ? next : 0;
                next += e->clusters;
            }
            break;
        }
        if (cs == CLUSTER_MAX) BREFUSE(ESP_ERR_INVALID_SIZE, "too large for FAT16");
    }
    uint32_t h = 2166136261U;
    uint8_t geo[13] = {v->fat16};
    memcpy(geo + 1, &v->total, 4);
    memcpy(geo + 5, &v->cluster_bytes, 4);
    memcpy(geo + 9, &v->clusters, 4);
    h = fnv(h, v->label, 11);
    h = fnv(h, geo, sizeof(geo));
    for (unsigned i = 0; i < b->count; i++) {
        const ent_t *e = &b->ent[i];
        uint8_t f[15] = {(uint8_t)e->kind, (uint8_t)(e->parent >> 8), (uint8_t)e->parent};
        memcpy(f + 3, &e->size, 4);
        memcpy(f + 7, &e->first, 4);
        memcpy(f + 11, &e->clusters, 4);
        h = fnv(h, f, sizeof(f));
        h = fnv(h, e->short_name, 11);
        h = fnv(h, b->pool + e->name, e->name_len);
        if (e->kind == ENT_COPY) {
            h = fnv(h, b->pool + e->data, strlen(b->pool + e->data));
        }
    }
    /* Hash non-secret keys/values and only the lengths of secrets so BS_VolID never reveals secret bytes. */
    for (unsigned i = 0; i < b->set->var_count; i++) {
        const td_answer_var_t *var = &b->set->vars[i];
        uint8_t kind = (uint8_t)var->kind;
        uint32_t vlen = (uint32_t)strlen(b->val[i]);
        h = fnv(h, &kind, 1);
        h = fnv(h, var->key, strlen(var->key) + 1U);
        h = fnv(h, &vlen, sizeof(vlen));
        if (var->kind != TD_ANSWER_VAR_SECRET) {
            h = fnv(h, b->val[i], vlen);
        }
    }
    v->serial = fnv(h, &b->text_len, sizeof(b->text_len));
    return ESP_OK;
}

esp_err_t td_answer_build(const td_answer_src_t *src, const td_answer_set_t *set, const td_answer_values_t *values,
                          td_answer_vol_t **out, char *detail, size_t n)
{
    builder_t *b;
    td_answer_vol_t *v = NULL;
    uint16_t at[TD_ANSWER_FILES_MAX];
    esp_err_t err = ESP_OK;
    if (out) {
        *out = NULL;
    }
    if (!src || !src->stat || !src->list || !src->read || !set || !out || !set->file_count ||
        set->file_count > TD_ANSWER_FILES_MAX || set->var_count > TD_ANSWER_VARS_MAX) {
        detail_set(detail, n, "bad arguments");
        return ESP_ERR_INVALID_ARG;
    }
    b = calloc(1, sizeof(*b));
    if (b) {
        b->ent = malloc(TD_ANSWER_ENTRIES_MAX * sizeof(ent_t));
    }
    if (!b || !b->ent) {
        free(b);
        detail_set(detail, n, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    b->src = src;
    b->set = set;
    b->detail = detail;
    b->n = n;
    err = resolve_values(b, values);
    for (unsigned i = 0; err == ESP_OK && i < set->file_count; i++) {
        if (set->files[i].kind == TD_ANSWER_FILE_TEMPLATE) {
            err = add_path(b, set->files[i].path, ENT_TEXT, &at[i]);
        } else {
            err = add_copy(b, i);
        }
    }
    if (err == ESP_OK) {
        err = render_all(b, at);
    }
    if (err == ESP_OK) {
        v = calloc(1, sizeof(*v));
        if (!v) {
            err = ESP_ERR_NO_MEM;
            detail_set(detail, n, "out of memory");
        }
    }
    if (err == ESP_OK) {
        err = layout(b, v);
    }
    if (err == ESP_OK) {
        v->ent = malloc(b->count * sizeof(ent_t));
        v->pool = malloc(b->pool_len ? b->pool_len : 1U);
        if (!v->ent || !v->pool) {
            err = ESP_ERR_NO_MEM;
            detail_set(detail, n, "out of memory");
        }
    }
    if (err == ESP_OK) {
        memcpy(v->ent, b->ent, b->count * sizeof(ent_t));
        memcpy(v->pool, b->pool, b->pool_len);
        v->count = (uint16_t)b->count;
        v->pool_len = b->pool_len;
        v->text = b->text;
        v->text_len = b->text_len;
        v->src = *src;
        b->text = NULL;
        b->text_len = 0;
        *out = v;
        v = NULL;
    }
    td_answer_free(v);
    if (b->text) {
        wipe_bytes(b->text, b->text_len);
    }
    free(b->text);
    free(b->pool);
    free(b->ent);
    wipe_bytes(b, sizeof(*b));
    free(b);
    return err;
}

void td_answer_free(td_answer_vol_t *v)
{
    if (v) {
        free(v->ent);
        free(v->pool);
        if (v->text) {
            wipe_bytes(v->text, v->text_len);
        }
        free(v->text);
        free(v);
    }
}

uint64_t td_answer_bytes(const td_answer_vol_t *v)
{
    return v ? (uint64_t)v->total * SECTOR : 0;
}

size_t td_answer_render_bytes(const td_answer_vol_t *v)
{
    return v ? v->text_len : 0;
}

/* ---- reading -------------------------------------------------------------------------------------------------- */

static void put16(uint8_t *p, uint32_t x)
{
    p[0] = (uint8_t)x;
    p[1] = (uint8_t)(x >> 8);
}

static void put32(uint8_t *p, uint32_t x)
{
    put16(p, x);
    put16(p + 2, x >> 16);
}

static void boot_sector(const td_answer_vol_t *v, uint8_t *s)
{
    memset(s, 0, SECTOR);
    memcpy(s, "\xEB\x3C\x90" "TDANSWER", 11);
    put16(s + 11, SECTOR);
    s[13] = (uint8_t)(v->cluster_bytes / SECTOR);
    put16(s + 14, 1);                  /* reserved sectors */
    s[16] = 2;                         /* FATs */
    put16(s + 17, ROOT_ENTRIES);
    if (v->total < 65536U) {
        put16(s + 19, v->total);
    } else {
        put32(s + 32, v->total);
    }
    s[21] = 0xF8;
    put16(s + 22, v->fat_sectors);
    put16(s + 24, 32);                 /* sectors per track and heads (matching make_samples.py); hidden sectors 0 */
    put16(s + 26, 64);
    s[36] = 0x80;
    s[38] = 0x29;
    put32(s + 39, v->serial);
    memcpy(s + 43, v->label, 11);
    memcpy(s + 54, v->fat16 ? "FAT16   " : "FAT12   ", 8);
    s[510] = 0x55;
    s[511] = 0xAA;
}

/* The owner of cluster c, scanning forward from *hint (entries hold ascending cluster runs). -1 when free. */
static int owner(const td_answer_vol_t *v, uint32_t c, unsigned *hint)
{
    if (*hint >= v->count || (v->ent[*hint].clusters && v->ent[*hint].first > c)) {
        *hint = 0;
    }
    while (*hint < v->count && (!v->ent[*hint].clusters || v->ent[*hint].first + v->ent[*hint].clusters <= c)) {
        (*hint)++;
    }
    return *hint < v->count && v->ent[*hint].first <= c ? (int)*hint : -1;
}

static uint32_t fat_value(const td_answer_vol_t *v, uint32_t c, unsigned *hint)
{
    uint32_t eoc = v->fat16 ? 0xFFFFU : 0xFFFU;
    int e;
    if (c < 2) {
        return c ? eoc : (eoc & ~7U);  /* entry 0: the media byte 0xF8 */
    }
    if (c >= v->clusters + 2U || (e = owner(v, c, hint)) < 0) {
        return 0;
    }
    return c == v->ent[e].first + v->ent[e].clusters - 1U ? eoc : c + 1U;
}

/* Bytes [off, off + n) of one FAT copy, walking clusters monotonically so owner() stays O(N). */
static void fat_bytes(const td_answer_vol_t *v, uint32_t off, uint8_t *buf, uint32_t n)
{
    unsigned hint = 0;
    uint32_t i = 0;
    if (v->fat16) {
        uint32_t c = off / 2U;
        if ((off & 1U) && i < n) {
            uint32_t x = fat_value(v, c++, &hint);
            buf[i++] = (uint8_t)(x >> 8);
        }
        while (i + 2U <= n) {
            uint32_t x = fat_value(v, c++, &hint);
            buf[i++] = (uint8_t)x;
            buf[i++] = (uint8_t)(x >> 8);
        }
        if (i < n) {
            uint32_t x = fat_value(v, c, &hint);
            buf[i++] = (uint8_t)x;
        }
        return;
    }
    uint32_t pair = off / 3U;
    uint32_t k = off % 3U;
    while (i < n) {
        uint32_t a = fat_value(v, pair * 2U, &hint);
        uint32_t b = fat_value(v, pair * 2U + 1U, &hint);
        uint8_t triple[3] = {
            (uint8_t)a,
            (uint8_t)(((a >> 8) & 0x0FU) | ((b & 0x0FU) << 4)),
            (uint8_t)(b >> 4),
        };
        while (k < 3U && i < n) {
            buf[i++] = triple[k++];
        }
        k = 0;
        pair++;
    }
}

static void short_entry(uint8_t *s, const uint8_t *name, uint8_t attr, uint32_t cluster, uint32_t size)
{
    memset(s, 0, 32);
    memcpy(s, name, 11);
    s[11] = attr;
    put16(s + 16, FAT_DATE);  /* created, accessed, written: 2026-01-01 00:00:00 */
    put16(s + 18, FAT_DATE);
    put16(s + 24, FAT_DATE);
    put16(s + 26, cluster);
    put32(s + 28, size);
}

static void lfn_entry(uint8_t *s, const ent_t *e, const char *name, unsigned ord)
{
    static const uint8_t at[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    uint8_t sum = 0;
    for (unsigned i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum & 1U) << 7) + (sum >> 1) + e->short_name[i]);
    }
    memset(s, 0, 32);
    s[0] = (uint8_t)(ord | (ord == e->lfn ? 0x40U : 0U));
    s[11] = 0x0F;
    s[13] = sum;
    for (unsigned k = 0; k < 13; k++) {
        unsigned i = (ord - 1U) * 13U + k;
        uint32_t u = i < e->name_len ? (uint8_t)name[i] : i == e->name_len ? 0 : 0xFFFFU;
        put16(s + at[k], u);
    }
}

/* Bytes [off, off + n) of directory d (NO_PARENT: the root); the buffer is already zero. */
static void dir_bytes(const td_answer_vol_t *v, uint16_t d, uint32_t off, uint8_t *buf, uint32_t n)
{
    uint32_t s0 = off / 32U, s1 = (off + n + 31U) / 32U, p = 0;
    uint8_t s[32];
#define EMIT() do { \
        if (p >= s0 && p < s1) { \
            uint32_t a = p * 32U > off ? p * 32U - off : 0, b0 = p * 32U > off ? 0 : off - p * 32U; \
            uint32_t m = 32U - b0 < n - a ? 32U - b0 : n - a; \
            memcpy(buf + a, s + b0, m); \
        } \
        p++; \
    } while (0)
    if (d == NO_PARENT) {
        short_entry(s, v->label, 0x08, 0, 0);
        put16(s + 16, 0);              /* fatgen103 p. 25: volume label sets only DIR_WrtDate */
        put16(s + 18, 0);
        EMIT();
    } else {
        short_entry(s, (const uint8_t *)".          ", 0x10, v->ent[d].first, 0);
        EMIT();
        uint16_t up = v->ent[d].parent;
        short_entry(s, (const uint8_t *)"..         ", 0x10, up == NO_PARENT ? 0 : v->ent[up].first, 0);
        EMIT();
    }
    for (unsigned i = 0; i < v->count && p < s1; i++) {
        const ent_t *e = &v->ent[i];
        if (e->parent != d) {
            continue;
        }
        if (p + e->lfn + 1U <= s0) {
            p += e->lfn + 1U;
            continue;
        }
        for (unsigned ord = e->lfn; ord >= 1 && p < s1; ord--) {
            lfn_entry(s, e, v->pool + e->name, ord);
            EMIT();
        }
        if (p < s1) {
            short_entry(s, e->short_name, e->kind == ENT_DIR ? 0x10 : 0x01, e->first,
                        e->kind == ENT_DIR ? 0 : e->size);
            EMIT();
        }
    }
#undef EMIT
}

/* Bytes [off, off + n) of the data area: whole runs of one entry per step, so a copied file's range is one read. */
static int data_bytes(td_answer_vol_t *v, uint64_t off, uint8_t *buf, uint32_t n)
{
    unsigned hint = 0;
    while (n) {
        uint32_t c = (uint32_t)(off / v->cluster_bytes) + 2U;
        int e = owner(v, c, &hint);
        uint64_t end;
        uint32_t m;
        if (e < 0) {  /* free clusters run to the end of the volume */
            memset(buf, 0, n);
            return 0;
        }
        const ent_t *x = &v->ent[e];
        uint64_t in = off - (uint64_t)(x->first - 2U) * v->cluster_bytes;
        end = (uint64_t)x->clusters * v->cluster_bytes;
        m = end - in < n ? (uint32_t)(end - in) : n;
        if (x->kind == ENT_DIR) {
            memset(buf, 0, m);
            dir_bytes(v, (uint16_t)e, (uint32_t)in, buf, m);
        } else if (in < x->size) {
            uint32_t k = x->size - in < m ? (uint32_t)(x->size - in) : m;
            if (x->kind == ENT_TEXT) {
                memcpy(buf, v->text + x->data + in, k);
            } else if (v->src.read(v->src.ctx, v->pool + x->data, in, buf, k) != ESP_OK) {
                return -1;
            }
            if (k < m) {
                memset(buf + k, 0, m - k);
            }
        } else {
            memset(buf, 0, m);
        }
        off += m;
        buf += m;
        n -= m;
    }
    return 0;
}

int td_answer_read(td_answer_vol_t *v, uint64_t offset, uint8_t *buf, uint32_t len)
{
    if (!v || (!buf && len)) {
        return -1;
    }
    while (len) {
        uint64_t fat0 = SECTOR, root = (uint64_t)v->root_sector * SECTOR, data = (uint64_t)v->data_sector * SECTOR;
        uint64_t end = (uint64_t)v->total * SECTOR;
        uint32_t m;
        if (offset < fat0) {
            uint8_t s[SECTOR];
            boot_sector(v, s);
            m = fat0 - offset < len ? (uint32_t)(fat0 - offset) : len;
            memcpy(buf, s + offset, m);
        } else if (offset < root) {
            uint64_t fat_len = (uint64_t)v->fat_sectors * SECTOR, in = (offset - fat0) % fat_len;
            m = fat_len - in < len ? (uint32_t)(fat_len - in) : len;
            fat_bytes(v, (uint32_t)in, buf, m);
        } else if (offset < data) {
            m = data - offset < len ? (uint32_t)(data - offset) : len;
            memset(buf, 0, m);
            dir_bytes(v, NO_PARENT, (uint32_t)(offset - root), buf, m);
        } else if (offset < end) {
            m = end - offset < len ? (uint32_t)(end - offset) : len;
            if (data_bytes(v, offset - data, buf, m)) {
                return -1;
            }
        } else {
            memset(buf, 0, len);
            return 0;
        }
        offset += m;
        buf += m;
        len -= m;
    }
    return 0;
}
