#include "fm_cmd.h"
#include <stdio.h>
#include <string.h>
#include "commands.h"

/* One character for another, so the wire form is exactly as long as the name (as command_id_encode does). */
static bool swap(const char *in, char from, char to, char refuse, char *out, size_t n)
{
    size_t len = strlen(in);
    if (!len || len >= n) { return false; }
    for (size_t i = 0; i < len; i++) {
        if (in[i] == refuse) { return false; }
        out[i] = in[i] == from ? to : in[i];
    }
    out[len] = 0;
    return true;
}
bool fm_decode(const char *wire, char *out, size_t n) { return swap(wire, '|', ' ', ' ', out, n); }
bool fm_encode(const char *name, char *out, size_t n) { return swap(name, ' ', '|', '|', out, n); }

bool fm_abs_to_rel(const char *abs, char *rel, size_t n)
{
    size_t len = strlen(abs);
    if (!n || !len || abs[0] != '/' || len >= FM_PATH_MAX || len > n) { return false; }
    if (len == 1) { rel[0] = 0; return true; }
    const char *p = abs + 1;
    while (*p) {  /* every component non-empty, and neither "." nor ".." */
        size_t c = strcspn(p, "/");
        if (!c || (c == 1 && p[0] == '.') || (c == 2 && p[0] == '.' && p[1] == '.')) { return false; }
        p += c;
        if (*p == '/') {
            p++;
            if (!*p) { return false; }  /* a trailing '/' */
        }
    }
    memcpy(rel, abs + 1, len);  /* the NUL too */
    return true;
}

bool fm_rel_to_wire(const char *rel, char *out, size_t n)
{
    size_t len = strlen(rel);
    if (len + 2U > n) { return false; }
    out[0] = '/';
    if (!len) { out[1] = 0; return true; }
    return fm_encode(rel, out + 1, n - 1);
}

bool fm_join(const char *rel, const char *name, char *out, size_t n)
{
    int w = rel[0] ? snprintf(out, n, "%s/%s", rel, name) : snprintf(out, n, "%s", name);
    return name[0] && w > 0 && (size_t)w < n;
}

/* The next word of *s (up to a space) into out, decoded or as it is; *s moves past it and one space. Refuses an
 * empty word and two spaces in a row. */
static bool word(const char **s, char *out, size_t n, bool decode)
{
    const char *start = *s;
    size_t len = strcspn(start, " ");
    if (!len || len >= n) { return false; }
    char raw[COMMAND_LINE_MAX + 1U];
    if (len >= sizeof(raw)) { return false; }
    memcpy(raw, start, len);
    raw[len] = 0;
    *s = start + len;
    if (**s == ' ') {
        (*s)++;
        if (!**s || **s == ' ') { return false; }
    }
    if (!decode) {
        memcpy(out, raw, len + 1U);
        return true;
    }
    return fm_decode(raw, out, n);
}
/* A plain decimal number up to max (no sign, no leading zeros, no overflow). */
static bool number(const char *text, size_t len, uint64_t max, uint64_t *out)
{
    if (!len || len > 20 || (len > 1 && text[0] == '0')) { return false; }
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] < '0' || text[i] > '9') { return false; }
        unsigned d = (unsigned)(text[i] - '0');
        if (v > (max - d) / 10U) { return false; }
        v = v * 10U + d;
    }
    *out = v;
    return true;
}
static bool number_word(const char **s, uint64_t max, uint64_t *out)
{
    char w[24];
    if (!word(s, w, sizeof(w), false)) { return false; }
    return number(w, strlen(w), max, out);
}

bool fm_ls_args(const char *arg, bool *all, char *after, size_t n)
{
    *all = false;
    after[0] = 0;
    const char *s = arg;
    if (!*s) { return true; }
    if (!strcmp(s, "all")) {
        *all = true;
        return true;
    }
    if (!strncmp(s, "all ", 4)) {
        *all = true;
        s += 4;
    }
    if (strncmp(s, "after=", 6)) { return false; }
    s += 6;
    char w[FM_NAME_MAX];
    if (!word(&s, w, sizeof(w), true) || *s || strlen(w) >= n) { return false; }
    strcpy(after, w);
    return true;
}

bool fm_name_arg(const char *arg, char *name, size_t n)
{
    const char *s = arg;
    return word(&s, name, n, true) && !*s;
}

bool fm_mv_args(const char *arg, char *name, size_t nn, char *dst, size_t dn, bool *dst_abs)
{
    const char *s = arg;
    char d[FM_PATH_MAX];
    if (!word(&s, name, nn, true) || !word(&s, d, sizeof(d), true) || *s) { return false; }
    *dst_abs = d[0] == '/';
    if (*dst_abs) { return fm_abs_to_rel(d, dst, dn); }
    if (strchr(d, '/') || strlen(d) >= dn) { return false; }  /* a name in place, or an absolute path */
    strcpy(dst, d);
    return true;
}

static bool hex_digit(char c, unsigned *v)
{
    if (c >= '0' && c <= '9') { *v = (unsigned)(c - '0'); return true; }
    if (c >= 'a' && c <= 'f') { *v = (unsigned)(c - 'a' + 10); return true; }
    return false;  /* lowercase only: one spelling for one id */
}

bool fm_up_args(const char *arg, char *name, size_t n, uint64_t *size, char id8[FM_ID8_LEN + 1], bool *replace)
{
    const char *s = arg;
    char id[FM_ID8_LEN + 2];
    *replace = false;
    if (!word(&s, name, n, true) || !number_word(&s, UINT64_MAX, size) || !word(&s, id, sizeof(id), false)) {
        return false;
    }
    if (strlen(id) != FM_ID8_LEN) { return false; }
    for (unsigned i = 0; i < FM_ID8_LEN; i++) {
        unsigned v;
        if (!hex_digit(id[i], &v)) { return false; }
    }
    memcpy(id8, id, FM_ID8_LEN + 1);
    if (!*s) { return true; }
    if (strcmp(s, "replace")) { return false; }
    *replace = true;
    return true;
}

bool fm_put_args(const char *arg, uint32_t *handle, uint64_t *off, const char **b64)
{
    const char *s = arg;
    uint64_t h;
    if (!number_word(&s, UINT32_MAX, &h) || !number_word(&s, UINT64_MAX, off) || !*s || strchr(s, ' ')) {
        return false;
    }
    *handle = (uint32_t)h;
    *b64 = s;
    return true;
}

bool fm_commit_args(const char *arg, uint32_t *handle, uint8_t sha256[32], int64_t *t, bool *have_t)
{
    const char *s = arg;
    uint64_t h;
    char hex[66];
    *have_t = false;
    *t = 0;
    if (!number_word(&s, UINT32_MAX, &h) || !word(&s, hex, sizeof(hex), false) || strlen(hex) != 64) { return false; }
    for (unsigned i = 0; i < 32; i++) {
        unsigned hi, lo;
        if (!hex_digit(hex[2 * i], &hi) || !hex_digit(hex[2 * i + 1], &lo)) { return false; }
        sha256[i] = (uint8_t)(hi << 4 | lo);
    }
    *handle = (uint32_t)h;
    if (!*s) { return true; }
    if (strncmp(s, "t=", 2)) { return false; }
    uint64_t v;
    if (!number(s + 2, strlen(s + 2), INT64_MAX, &v)) { return false; }
    *t = (int64_t)v;
    *have_t = true;
    return true;
}

bool fm_get_args(const char *arg, char *name, size_t n, uint64_t *off, uint32_t *len)
{
    const char *s = arg;
    uint64_t l;
    if (!word(&s, name, n, true) || !number_word(&s, UINT64_MAX, off) || !number_word(&s, FM_GET_MAX, &l) || *s ||
        !l) {
        return false;
    }
    *len = (uint32_t)l;
    return true;
}

bool fm_clock_args(const char *arg, int64_t *t)
{
    uint64_t v;
    /* 2000-01-01 .. 2107-12-31: inside what a FAT date holds (1980..2107), and later than any real clock that never
     * was set (an unset phone clock reports 1970). */
    if (!number(arg, strlen(arg), 4354732799ULL, &v) || v < 946684800ULL) { return false; }
    *t = (int64_t)v;
    return true;
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static int b64_value(char c)
{
    if (c >= 'A' && c <= 'Z') { return c - 'A'; }
    if (c >= 'a' && c <= 'z') { return c - 'a' + 26; }
    if (c >= '0' && c <= '9') { return c - '0' + 52; }
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}
bool fm_b64_decode(const char *in, size_t len, uint8_t *out, size_t cap, size_t *got)
{
    *got = 0;
    if (len % 4U) { return false; }
    size_t w = 0;
    for (size_t i = 0; i < len; i += 4) {
        int v[4];
        unsigned pad = 0;
        for (unsigned k = 0; k < 4; k++) {
            char c = in[i + k];
            if (c == '=') {
                /* only in the last group, as its last one or two characters */
                if (i + 4 != len || k < 2 || (k == 2 && in[i + 3] != '=')) { return false; }
                v[k] = 0;
                pad++;
            } else {
                if (pad) { return false; }
                if ((v[k] = b64_value(c)) < 0) { return false; }
            }
        }
        uint32_t bits = (uint32_t)v[0] << 18 | (uint32_t)v[1] << 12 | (uint32_t)v[2] << 6 | (uint32_t)v[3];
        if ((pad == 2 && (bits & 0xFFFFU)) || (pad == 1 && (bits & 0xFFU))) { return false; }  /* RFC 4648 3.5 */
        unsigned bytes = 3U - pad;
        if (w + bytes > cap) { return false; }
        out[w++] = (uint8_t)(bits >> 16);
        if (bytes > 1) { out[w++] = (uint8_t)(bits >> 8); }
        if (bytes > 2) { out[w++] = (uint8_t)bits; }
    }
    *got = w;
    return true;
}
bool fm_b64_encode(const uint8_t *in, size_t len, char *out, size_t n)
{
    if (FM_B64_LEN(len) + 1U > n) { return false; }
    size_t w = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t bits = (uint32_t)in[i] << 16;
        if (i + 1 < len) { bits |= (uint32_t)in[i + 1] << 8; }
        if (i + 2 < len) { bits |= in[i + 2]; }
        out[w++] = B64[bits >> 18 & 63U];
        out[w++] = B64[bits >> 12 & 63U];
        out[w++] = i + 1 < len ? B64[bits >> 6 & 63U] : '=';
        out[w++] = i + 2 < len ? B64[bits & 63U] : '=';
    }
    out[w] = 0;
    return true;
}

uint32_t fm_crc32(uint32_t crc, const uint8_t *p, size_t n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (unsigned k = 0; k < 8; k++) { crc = crc & 1U ? crc >> 1 ^ 0xEDB88320U : crc >> 1; }
    }
    return ~crc;
}

bool fm_entry_line(char *out, size_t n, char kind, const char *id8, bool verified, uint64_t size, uint16_t fdate,
                   uint16_t ftime, const char *name)
{
    char enc[FM_NAME_MAX], k[16], when[16];
    if (strlen(name) >= FM_NAME_MAX || !fm_encode(name, enc, sizeof(enc))) { return false; }
    if (kind == 'u') { snprintf(k, sizeof(k), "u:%.8s:%c", id8, verified ? 'k' : 'p'); }
    else { snprintf(k, sizeof(k), "%c", kind); }
    if (!fdate) { strcpy(when, "000000000000"); }
    else {
        snprintf(when, sizeof(when), "%04u%02u%02u%02u%02u", 1980U + (fdate >> 9), fdate >> 5 & 15U, fdate & 31U,
                 ftime >> 11, ftime >> 5 & 63U);
    }
    int w = snprintf(out, n, "fm e %s %llu %s %s", k, (unsigned long long)size, when, enc);
    return w > 0 && (size_t)w < n && (size_t)w <= COMMAND_REPLY_MAX;
}

void fm_hex(const uint8_t *in, size_t len, char *out)
{
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[2 * i] = H[in[i] >> 4];
        out[2 * i + 1] = H[in[i] & 15U];
    }
    out[2 * len] = 0;
}
