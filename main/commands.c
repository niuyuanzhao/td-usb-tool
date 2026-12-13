#include "commands.h"
#include <stdio.h>
#include <string.h>
#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"  /* the firmware's build conditions for commands.def (the host tests have none) */
#endif
#endif

_Static_assert(sizeof("#done ") - 1U + COMMAND_LINE_MAX <= COMMAND_REPLY_MAX, "a command's #done line fits one reply line");

bool command_fits(const char *text) { return strlen(text) <= COMMAND_LINE_MAX; }

bool command_perm_ok(command_perm_t perm, bool usb, bool bonded_phone)
{
    return usb || perm == CMD_PERM_LINK || (perm == CMD_PERM_BONDED && bonded_phone);
}
void command_perm_refusal(const char *name, const char *sub, char *out, size_t n)
{
    snprintf(out, n, "%s%s%s ESP_ERR_NOT_ALLOWED detail=only from a paired phone or the USB console", name,
             sub ? " " : "", sub ? sub : "");
}

/* The table's names and echo modes (main/commands.def); main.c binds the handlers to the same rows. */
static const command_t s_table[] = {
#define COMMAND(name, arg, perm, handler, echo, subs) {name, arg, perm, NULL, echo, subs},
#define SUB(command, name, arg, perm, echo, handler)
#include "commands.def"
#undef COMMAND
#undef SUB
};
static const command_sub_t s_subs[] = {
#define COMMAND(name, arg, perm, handler, echo, subs)
#define SUB(command, name, arg, perm, echo, handler) {command, name, arg, perm, echo, NULL},
#include "commands.def"
#undef COMMAND
#undef SUB
};

const command_sub_t *command_sub_find(const command_sub_t *subs, size_t n, const char *command, const char *word,
                                      size_t len)
{
    for (size_t i = 0; i < n; i++) {
        if (!strcmp(subs[i].command, command) && strlen(subs[i].name) == len && !strncmp(subs[i].name, word, len)) {
            return &subs[i];
        }
    }
    return NULL;
}

void command_done_echo(const char *text, char *out, size_t n)
{
    if (!n) { return; }
    size_t len = strcspn(text, " ");
    const command_t *c = NULL;
    for (size_t i = 0; i < sizeof(s_table) / sizeof(s_table[0]) && !c; i++) {
        if (strlen(s_table[i].name) == len && !strncmp(s_table[i].name, text, len)) { c = &s_table[i]; }
    }
    if (!c) {  /* not a command: its words may be anything */
        if (!text[len]) { snprintf(out, n, "#done %.*s", (int)COMMAND_LINE_MAX, text); }
        else { snprintf(out, n, "#done %.*s *", (int)(len < COMMAND_LINE_MAX - 2U ? len : COMMAND_LINE_MAX - 2U), text); }
        return;
    }
    const char *eq = c->echo == COMMAND_ECHO_TO_EQUALS ? strchr(text, '=') : NULL;
    if (eq) {
        /* Only the bytes through the first '=' are copied, so no byte of a value can reach out, however it is cut. */
        size_t keep = (size_t)(eq - text) + 1U;
        if (keep + 1U <= COMMAND_LINE_MAX) { snprintf(out, n, "#done %.*s*", (int)keep, text); }
        else { snprintf(out, n, "#done %s *", c->name); }
        return;
    }
    command_echo_t how = c->echo == COMMAND_ECHO_TO_EQUALS ? COMMAND_ECHO_FULL : c->echo;
    const command_sub_t *sub = NULL;
    const char *after = text + len;  /* where the words of the row's own argument start */
    if (c->subs) {
        const char *word = text + len;
        while (*word == ' ') { word++; }
        size_t wl = strcspn(word, " ");
        if (wl && !(sub = command_sub_find(s_subs, sizeof(s_subs) / sizeof(s_subs[0]), c->name, word, wl))) {
            snprintf(out, n, "#done %s *", c->name);  /* a misspelt subcommand: its words may be anything */
            return;
        }
        if (sub) {
            how = sub->echo;
            after = word + wl;
        }
    }
    if (how == COMMAND_ECHO_DATA) {
        /* Through the last space after the row's name: never a byte of the data after it. */
        const char *last = strrchr(text, ' ');
        if (last && last >= after && (size_t)(last - text) + 2U <= COMMAND_LINE_MAX) {
            snprintf(out, n, "#done %.*s*", (int)(last - text) + 1, text);
            return;
        }
        how = COMMAND_ECHO_WORDS;
    }
    if (how == COMMAND_ECHO_WORDS) {
        if (sub) { snprintf(out, n, "#done %s %s *", c->name, sub->name); }
        else { snprintf(out, n, "#done %s *", c->name); }
        return;
    }
    snprintf(out, n, "#done %.*s", (int)COMMAND_LINE_MAX, text);
}

bool command_name_ok(const char *name)
{
    size_t len = name ? strlen(name) : 0;
    if (!len || len >= COMMAND_NAME_MAX || name[0] == '.') { return false; }
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
              c == '.')) {
            return false;
        }
    }
    return true;
}

void command_wipe(void *p, size_t n)
{
    volatile unsigned char *b = p;
    while (n--) { *b++ = 0; }
}

const command_t *command_find(const command_t *table, size_t n, const char *text, const char **arg)
{
    const char *space = strchr(text, ' ');
    size_t len = space ? (size_t)(space - text) : strlen(text);
    const char *rest = space ? space + 1 : "";
    if (space && !rest[0]) { return NULL; }
    for (size_t i = 0; i < n; i++) {
        const command_t *c = &table[i];
        if (strlen(c->name) != len || strncmp(c->name, text, len)) { continue; }
        if ((space && c->arg == COMMAND_ARG_NONE) || (!space && c->arg == COMMAND_ARG_REQUIRED)) { return NULL; }
        *arg = rest;
        return c;
    }
    return NULL;
}

bool command_activate_args(const char *arg, char *id, size_t id_size)
{
    id[0] = 0;
    if (!*arg) { return true; }
    size_t len = strlen(arg);
    if (len <= 3 || strncmp(arg, "id=", 3) || len - 3 >= id_size || strchr(arg, ' ')) { return false; }
    memcpy(id, arg + 3, len - 3);
    id[len - 3] = 0;
    return true;
}

bool command_mount_args(const char *arg, char *id, size_t id_size, bool *rw)
{
    *rw = false;
    id[0] = 0;
    const char *end = strchr(arg, ' ');
    size_t len = end ? (size_t)(end - arg) : strlen(arg);
    char word[160];
    if (!len || len >= sizeof(word)) { return false; }
    if (end && strcmp(end, " rw")) { return false; }
    memcpy(word, arg, len);
    word[len] = 0;
    if (!command_id_decode(word, id, id_size)) { id[0] = 0; return false; }
    *rw = end != NULL;
    return true;
}

/* One character for another, so an encoded id is exactly as long as the id. */
static bool id_swap(const char *in, char from, char to, char refuse, char *out, size_t out_size)
{
    size_t len = strlen(in);
    if (len >= out_size) { return false; }
    for (size_t i = 0; i < len; i++) {
        if (in[i] == refuse) { return false; }
        out[i] = in[i] == from ? to : in[i];
    }
    out[len] = 0;
    return true;
}
bool command_id_encode(const char *id, char *out, size_t out_size) { return id_swap(id, ' ', '|', '|', out, out_size); }
bool command_id_decode(const char *text, char *out, size_t out_size) { return id_swap(text, '|', ' ', ' ', out, out_size); }
