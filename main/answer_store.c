#include "answer_store.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t fnv1a(const char *s)
{
    uint32_t h = 2166136261U;
    for (; *s; s++) {
        h ^= (uint8_t)*s;
        h *= 16777619U;
    }
    return h;
}

void answer_values_key(const char *set_id, char key[16])
{
    snprintf(key, 16, "v%08lx", (unsigned long)fnv1a(set_id));
}

size_t answer_values_encode(const char *set_id, const td_answer_values_t *v, char *out, size_t n)
{
    int w = snprintf(out, n, "#%s\n", set_id);
    if (w < 0 || (size_t)w >= n) { return 0; }
    size_t at = (size_t)w;
    for (unsigned i = 0; i < v->count; i++) {
        w = snprintf(out + at, n - at, "%s=%s\n", v->pairs[i].key, v->pairs[i].value);
        if (w < 0 || (size_t)w >= n - at) { return 0; }
        at += (size_t)w;
    }
    return at;
}

static bool plain(const char *s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x20U || c == 0x7FU) { return false; }
    }
    return true;
}

bool answer_values_decode(const char *set_id, const char *blob, size_t len, td_answer_values_t *v)
{
    memset(v, 0, sizeof(*v));
    size_t id_len = strlen(set_id);
    if (len < id_len + 2U || blob[0] != '#' || memcmp(blob + 1, set_id, id_len) || blob[1 + id_len] != '\n') {
        return false;
    }
    for (size_t at = id_len + 2U; at < len;) {
        const char *line = blob + at;
        const char *nl = memchr(line, '\n', len - at);
        const char *eq = nl ? memchr(line, '=', (size_t)(nl - line)) : NULL;
        size_t key_len = eq ? (size_t)(eq - line) : 0, value_len = eq ? (size_t)(nl - eq - 1) : 0;
        if (!eq || !key_len || key_len > TD_ANSWER_KEY_MAX || value_len > TD_ANSWER_VALUE_MAX ||
            v->count >= TD_ANSWER_VARS_MAX || !plain(line, (size_t)(nl - line))) {
            memset(v, 0, sizeof(*v));
            return false;
        }
        td_answer_pair_t *p = &v->pairs[v->count];
        memcpy(p->key, line, key_len);
        p->key[key_len] = 0;
        memcpy(p->value, eq + 1, value_len);
        p->value[value_len] = 0;
        for (unsigned i = 0; i < v->count; i++) {
            if (!strcmp(v->pairs[i].key, p->key)) {  /* one value per key: anything else was not written by us */
                memset(v, 0, sizeof(*v));
                return false;
            }
        }
        v->count++;
        at += (size_t)(nl - line) + 1U;
    }
    return true;
}

bool answer_values_put(td_answer_values_t *v, const char *key, const char *value)
{
    size_t key_len = strlen(key), value_len = strlen(value);
    if (!key_len || key_len > TD_ANSWER_KEY_MAX || value_len > TD_ANSWER_VALUE_MAX) { return false; }
    for (unsigned i = 0; i < v->count; i++) {
        if (strcmp(v->pairs[i].key, key)) { continue; }
        if (!value_len) {
            memmove(&v->pairs[i], &v->pairs[i + 1], (v->count - i - 1U) * sizeof(v->pairs[0]));
            v->count--;
            memset(&v->pairs[v->count], 0, sizeof(v->pairs[0]));
        } else {
            memcpy(v->pairs[i].value, value, value_len + 1U);
        }
        return true;
    }
    if (!value_len) { return true; }  /* nothing stored, nothing to remove */
    if (v->count >= TD_ANSWER_VARS_MAX) { return false; }
    memcpy(v->pairs[v->count].key, key, key_len + 1U);
    memcpy(v->pairs[v->count].value, value, value_len + 1U);
    v->count++;
    return true;
}

const char *answer_values_get(const td_answer_values_t *v, const char *key)
{
    for (unsigned i = 0; i < v->count; i++) {
        if (!strcmp(v->pairs[i].key, key)) { return v->pairs[i].value; }
    }
    return NULL;
}

bool answer_text_encode(const char *in, char *out, size_t n)
{
    size_t at = 0;
    if (!n) { return false; }
    for (const uint8_t *p = (const uint8_t *)in; *p; p++) {
        char piece[4];
        size_t k = 1;
        if (*p == ' ') {
            piece[0] = '|';
        } else if (*p == '%' || *p == '|' || *p < 0x20U || *p == 0x7FU) {
            snprintf(piece, sizeof(piece), "%%%02X", *p);
            k = 3;
        } else {
            piece[0] = (char)*p;
        }
        if (at + k >= n) { return false; }
        memcpy(out + at, piece, k);
        at += k;
    }
    out[at] = 0;
    return true;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    return -1;
}

bool answer_text_decode(const char *in, char *out, size_t n)
{
    size_t at = 0;
    if (!n) { return false; }
    for (const char *p = in; *p; p++) {
        char c = *p;
        if (c == '|') {
            c = ' ';
        } else if (c == '%') {
            int hi = hex_value(p[1]), lo = hi < 0 ? -1 : hex_value(p[2]);
            if (lo < 0 || (hi == 0 && lo == 0)) { return false; }  /* a NUL would cut the text short unseen */
            c = (char)(hi * 16 + lo);
            p += 2;
        }
        if (at + 1U >= n) { return false; }
        out[at++] = c;
    }
    out[at] = 0;
    return true;
}

/* ---- answer show ---- */

typedef struct {
    void (*line)(void *ctx, const char *text);
    void *ctx;
} sink_t;

/* Bytes of the token starting at s: an escape, a whole UTF-8 character, or one byte; never past the end. */
static size_t token_len(const char *s)
{
    uint8_t c = (uint8_t)s[0];
    size_t k = c == '%' ? 3U : c >= 0xF0U ? 4U : c >= 0xE0U ? 3U : c >= 0xC0U ? 2U : 1U;
    for (size_t i = 1; i < k; i++) {
        if (!s[i]) { return i; }
    }
    return k;
}

/* One text field over as many lines as it needs: "<head>=<text>", then "<head>+=<more>". */
static void field(const sink_t *k, const char *head, const char *text)
{
    char enc[3U * 160U + 1U];  /* the longest field (159 bytes) with every byte escaped */
    if (!answer_text_encode(text, enc, sizeof(enc))) { enc[0] = 0; }
    size_t total = strlen(enc), at = 0;
    bool first = true;
    do {
        char line[ANSWER_REPLY_MAX + 1U];
        int w = snprintf(line, sizeof(line), "%s%s", head, first ? "=" : "+=");
        size_t room = ANSWER_REPLY_MAX - (size_t)w, take = 0;
        while (at + take < total) {
            size_t t = token_len(enc + at + take);
            if (take + t > room) { break; }
            take += t;
        }
        memcpy(line + w, enc + at, take);
        line[(size_t)w + take] = 0;
        k->line(k->ctx, line);
        if (!take) { break; }  /* a head too long for any token: never loop without progress */
        at += take;
        first = false;
    } while (at < total);
}

static const char *kind_name(td_answer_kind_t kind)
{
    return kind == TD_ANSWER_VAR_SECRET ? "secret" : kind == TD_ANSWER_VAR_CHOICE ? "choice"
         : kind == TD_ANSWER_VAR_NUMBER ? "number" : "text";
}

void answer_show_lines(const char *set_id, const td_answer_set_t *s, const td_answer_values_t *v,
                       void (*line)(void *ctx, const char *text), void *ctx)
{
    const sink_t k = {line, ctx};
    char text[ANSWER_REPLY_MAX + 1U], head[64];
    snprintf(text, sizeof(text), "answer set=%s label=%s vars=%u files=%u", set_id, s->label, s->var_count,
             s->file_count);
    line(ctx, text);
    field(&k, "answer name", s->name);
    field(&k, "answer image", s->image);
    field(&k, "answer target", s->target);
    field(&k, "answer destructive", s->destructive);
    for (unsigned i = 0; i < s->var_count; i++) {
        const td_answer_var_t *var = &s->vars[i];
        bool secret = var->kind == TD_ANSWER_VAR_SECRET;
        const char *stored = answer_values_get(v, var->key);
        if (var->kind == TD_ANSWER_VAR_NUMBER) {  /* the numeric bounds, not a byte limit */
            snprintf(text, sizeof(text), "answer var=%s kind=number required=%d set=%d min=%lu max=%lu", var->key,
                     !var->has_default, stored != NULL, (unsigned long)var->num_min, (unsigned long)var->num_max);
        } else {
            snprintf(text, sizeof(text), "answer var=%s kind=%s required=%d set=%d max=%u", var->key,
                     kind_name(var->kind), !var->has_default, stored != NULL, var->max);
        }
        line(ctx, text);
        snprintf(head, sizeof(head), "answer var=%s label", var->key);
        field(&k, head, var->label);
        if (var->chars[0]) {
            snprintf(head, sizeof(head), "answer var=%s chars", var->key);
            field(&k, head, var->chars);
        }
        if (var->has_default && !secret) {
            snprintf(head, sizeof(head), "answer var=%s default", var->key);
            field(&k, head, var->def);
        }
        if (stored && !secret) {
            snprintf(head, sizeof(head), "answer var=%s value", var->key);
            field(&k, head, stored);
        }
        for (unsigned c = 0; c < var->choice_count; c++) {
            snprintf(head, sizeof(head), "answer var=%s choice", var->key);
            field(&k, head, var->choices[c]);
        }
    }
}
