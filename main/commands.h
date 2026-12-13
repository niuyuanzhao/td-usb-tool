/* Text command table shared by every control channel (USB CDC, Bluetooth). Pure C; host-tested. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef enum { COMMAND_ARG_NONE, COMMAND_ARG_REQUIRED, COMMAND_ARG_OPTIONAL } command_arg_t;
/* How a command's "#done" line echoes it (command_done_echo). */
typedef enum {
    COMMAND_ECHO_FULL,       /* the text whole */
    COMMAND_ECHO_TO_EQUALS,  /* with an '=': cut just after the first '=', then '*' ("answer set s root_password=*") */
    COMMAND_ECHO_WORDS,      /* its name (and subcommand), one space, '*' ("answer set *", "hid type *") */
    COMMAND_ECHO_DATA,       /* the text through its last space, then '*' ("fm put 3 4096 *"): the words that say what
                              * the line is, without the bulk data after them, which would only travel back again */
} command_echo_t;

/* Who may run a row. Every row runs from the USB console; over Bluetooth a LINK row runs for any connected phone (the
 * GATT permissions already require an encrypted, authenticated link), a BONDED row only for a phone that paired with
 * this dongle (bonded and MITM-authenticated), and a USB row never. */
typedef enum { CMD_PERM_USB, CMD_PERM_LINK, CMD_PERM_BONDED } command_perm_t;
/* Whether a command that came over USB (usb) or from a phone that is or is not bonded may run a row of perm. */
bool command_perm_ok(command_perm_t perm, bool usb, bool bonded_phone);
/* The refusal of a BONDED row to a phone that has not paired, "<name> [<sub>] ESP_ERR_NOT_ALLOWED detail=only from a
 * paired phone or the USB console" (sub NULL for a command row), into out (n bytes). A USB row over Bluetooth is
 * refused with "error USB only". */
void command_perm_refusal(const char *name, const char *sub, char *out, size_t n);

/* One row of the command table (main/commands.def). */
typedef struct {
    const char *name;
    command_arg_t arg;
    command_perm_t perm;           /* who may run it (command_perm_ok) */
    void (*run)(const char *arg);  /* arg is "" when absent */
    command_echo_t echo;
    bool subs;                     /* its first argument word names a subcommand (command_sub_t rows) */
} command_t;

/* One subcommand row: "<command> <name> [<arg>]". */
typedef struct {
    const char *command, *name;
    command_arg_t arg;                            /* NONE, REQUIRED or OPTIONAL */
    command_perm_t perm;                          /* checked once the subcommand is known, after its command's row */
    command_echo_t echo;
    void (*run)(const char *sub, const char *arg);  /* arg: the words after the subcommand, "" when absent */
} command_sub_t;

/* The subcommand row of command whose name is word[0..len), or NULL. */
const command_sub_t *command_sub_find(const command_sub_t *subs, size_t n, const char *command, const char *word,
                                      size_t len);

/* A command's bytes at most. Every reply ends with "#done <echo>" in one reply line of at most 159 bytes, and the
 * clients match that line (web/loader.html is kept in an iPhone Shortcut and cannot be changed with the firmware).
 * The echo is the command whole, except where it may carry a secret (command_done_echo). A longer command is
 * refused, and its "#done" carries only its first COMMAND_LINE_MAX bytes. */
#define COMMAND_LINE_MAX 153U
#define COMMAND_REPLY_MAX 159U  /* bytes of one reply line (USB CDC and Bluetooth lines hold 160 with the NUL) */
bool command_fits(const char *text);

/* The end line of the reply to text, "#done <echo>", into out (n bytes; COMMAND_REPLY_MAX + 1 holds every line, so
 * it is never cut). The command table (main/commands.def) gives every command and subcommand its echo mode; text
 * that names none of them may carry anything, so only its first word comes back. By the text's first word (up to the
 * first space):
 *   - not a command: the word whole when it is the whole text, else "<word> *" ("answr x=v" gives "answr *");
 *   - a TO_EQUALS command whose text holds an '=': cut just after the first '=', then '*'; "<name> *" when that would
 *     not fit one reply line ("answer *");
 *   - a command with subcommands: its next word (after any spaces) picks the row. None: the text whole ("hid"). Not a
 *     subcommand of it: "<name> *" ("hid tpye v" gives "hid *"). Else the subcommand's mode: FULL the text whole,
 *     WORDS "<name> <sub> *" ("hid type *");
 *   - any other command: FULL the text whole (its first COMMAND_LINE_MAX bytes), WORDS "<name> *".
 * A DATA row (a command or a subcommand) echoes the text through its last space, then '*' ("fm put 3 4096 *"); with no
 * space after its name (and subcommand), as WORDS.
 * tests/echo_cases.tsv holds the shared cases.
 *
 * The clients' rule: the echo equals the command, or it is P + "*" where the command starts with P. Every command
 * the firmware accepts is echoed that way. Only refused shapes may not be: text over COMMAND_LINE_MAX bytes, words
 * separated by more than one space ("answer  set s v" gives "answer set *"), and a subcommand with nothing after
 * it ("answer set" gives "answer set *"); no client sends these. */
void command_done_echo(const char *text, char *out, size_t n);

/* A name under /tdongle that a command names (an answer set directory, a script file): one path component by the
 * card's rules (td_store.h): 1-47 bytes of [A-Za-z0-9_.-], not starting with '.'. */
#define COMMAND_NAME_MAX 48U
bool command_name_ok(const char *name);

/* Overwrite memory that held a secret (an answer value, typed text) before it is freed or left. */
void command_wipe(void *p, size_t n);

/* text is "name" or "name <arg>" (one space, non-empty arg). Returns NULL for anything else.
 * *arg points into text, or at "" when there is no argument. */
const command_t *command_find(const command_t *table, size_t n, const char *text, const char **arg);

/* Optional "id=<id>" (guards against a selection changed meanwhile). There is no "force": a disk the host
 * holds is never switched. Returns false on anything else. id is "" when absent. */
bool command_activate_args(const char *arg, char *id, size_t id_size);

/* "<id>" or "<id> rw", the id encoded as below. Returns false on an empty/oversized/badly encoded id or any
 * other word (including "force"). */
bool command_mount_args(const char *arg, char *id, size_t id_size, bool *rw);

/* Image ids are filenames and may contain spaces, which the word-based lines cannot carry: in every reply and
 * argument an id is written with each ' ' as '|'. FAT and exFAT forbid '|' in a name, so the mapping is
 * one-to-one, and it keeps the length, so a line that fits the id fits the encoded id. encode returns false on
 * a '|' in the id; decode returns false on a raw space; both return false if out is too small. */
bool command_id_encode(const char *id, char *out, size_t out_size);
bool command_id_decode(const char *text, char *out, size_t out_size);
