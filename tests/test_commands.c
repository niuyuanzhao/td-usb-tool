/* Command table matching and activate/mount arguments (main/commands.c), host only. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "commands.h"

static void run(const char *arg) { (void)arg; }
static const command_t table[] = {
    {"ping", COMMAND_ARG_NONE, CMD_PERM_LINK, run, COMMAND_ECHO_FULL, false},
    {"select", COMMAND_ARG_REQUIRED, CMD_PERM_LINK, run, COMMAND_ECHO_FULL, false},
    {"activate", COMMAND_ARG_OPTIONAL, CMD_PERM_LINK, run, COMMAND_ECHO_FULL, false},
    {"download", COMMAND_ARG_NONE, CMD_PERM_USB, run, COMMAND_ECHO_FULL, false},
};
#define N (sizeof(table) / sizeof(table[0]))

static const command_t *find(const char *text, const char **arg)
{
    *arg = "unset";
    return command_find(table, N, text, arg);
}
static void expect(const char *text, const char *name, const char *want_arg)
{
    const char *arg;
    const command_t *c = find(text, &arg);
    if (!name) { assert(!c && !strcmp(arg, "unset")); return; }
    assert(c && !strcmp(c->name, name) && !strcmp(arg, want_arg));
}
static void activate(const char *arg, bool ok, const char *id)
{
    char got[32] = "x";
    assert(command_activate_args(arg, got, sizeof(got)) == ok);
    if (ok) { assert(!strcmp(got, id)); }
}
static void mount(const char *arg, bool ok, const char *id, bool rw)
{
    bool r = !rw;
    char got[48] = "x";
    assert(command_mount_args(arg, got, sizeof(got), &r) == ok);
    if (ok) { assert(r == rw && !strcmp(got, id)); }
    else { assert(!got[0]); }
}

int main(int argc, char **argv)
{
    expect("ping", "ping", "");
    expect("ping x", NULL, NULL);       /* no argument allowed */
    expect("pingx", NULL, NULL);        /* names match whole words only */
    expect("pin", NULL, NULL);
    expect("select demo-a", "select", "demo-a");
    expect("select", NULL, NULL);       /* required argument missing */
    expect("select ", NULL, NULL);      /* empty argument */
    expect("activate", "activate", "");
    expect("activate id=demo-b", "activate", "id=demo-b");
    expect("", NULL, NULL);
    expect(" ping", NULL, NULL);
    const char *arg;
    assert(find("download", &arg)->perm == CMD_PERM_USB && find("ping", &arg)->perm == CMD_PERM_LINK);
    puts("PASS command table: whole-word names, argument rules, permission column");

    /* Who may run a row: the USB console every row; a phone LINK rows, and BONDED rows once it has paired. */
    static const struct { command_perm_t perm; bool usb, bonded, ok; } perms[] = {
        {CMD_PERM_USB, true, false, true},     {CMD_PERM_USB, false, false, false},    {CMD_PERM_USB, false, true, false},
        {CMD_PERM_LINK, true, false, true},    {CMD_PERM_LINK, false, false, true},    {CMD_PERM_LINK, false, true, true},
        {CMD_PERM_BONDED, true, false, true},  {CMD_PERM_BONDED, false, false, false}, {CMD_PERM_BONDED, false, true, true},
    };
    for (size_t i = 0; i < sizeof(perms) / sizeof(perms[0]); i++) {
        assert(command_perm_ok(perms[i].perm, perms[i].usb, perms[i].bonded) == perms[i].ok);
    }
    char refusal[COMMAND_REPLY_MAX + 1];
    command_perm_refusal("hid", "run", refusal, sizeof(refusal));  /* byte for byte the text hid run always gave */
    assert(!strcmp(refusal, "hid run ESP_ERR_NOT_ALLOWED detail=only from a paired phone or the USB console"));
    command_perm_refusal("reader", NULL, refusal, sizeof(refusal));
    assert(!strcmp(refusal, "reader ESP_ERR_NOT_ALLOWED detail=only from a paired phone or the USB console"));
    puts("PASS permissions: USB runs every row, a phone LINK rows and BONDED rows only once paired; one refusal text");

    char line[COMMAND_REPLY_MAX + 8];
    memset(line, 'a', sizeof(line));
    line[COMMAND_LINE_MAX] = 0;
    assert(command_fits(line) && command_fits(""));
    line[COMMAND_LINE_MAX] = 'a';
    line[COMMAND_LINE_MAX + 1] = 0;
    assert(!command_fits(line));
    char done[COMMAND_REPLY_MAX + 1];  /* the reply buffer: what run_command echoes always fits it whole */
    int w = snprintf(done, sizeof(done), "#done %.*s", (int)COMMAND_LINE_MAX, line);
    assert(w == (int)(6 + COMMAND_LINE_MAX) && (size_t)w <= COMMAND_REPLY_MAX);
    puts("PASS command length: at most 153 bytes, so a #done line echoes the command whole in one reply line");

    activate("", true, "");
    activate("id=demo-a", true, "demo-a");
    activate("force", false, "");                 /* no override: a held disk is never switched */
    activate("force id=demo-a", false, "");
    activate("id=demo-a force", false, "");
    activate("id=a id=b", false, "");
    activate("id=", false, "");
    activate("id=a ", false, "");
    activate("id=0123456789012345678901234567890", true, "0123456789012345678901234567890");
    activate("id=01234567890123456789012345678901", false, ""); /* 32 chars do not fit */
    puts("PASS activate arguments: only id=<id>, and no force");

    mount("boot.iso", true, "boot.iso", false);
    mount("scratch.img rw", true, "scratch.img", true);
    mount("profile:demo-a", true, "profile:demo-a", false);
    mount("scratch.img force", false, "", false);  /* no override */
    mount("scratch.img rw force", false, "", false);
    mount("", false, "", false);
    mount("a.img rw rw", false, "", false);
    mount("a.img ro", false, "", false);
    mount("a.img  rw", false, "", false);          /* double space */
    mount("a.img rw ", false, "", false);          /* trailing space */
    mount(" a.img", false, "", false);             /* empty id */
    char longest[48];
    memset(longest, 'x', 47); longest[47] = 0;
    mount(longest, true, longest, false);          /* 47 characters fit a 48-byte id */
    char too_long[49];
    memset(too_long, 'x', 48); too_long[48] = 0;
    mount(too_long, false, "", false);
    mount("Win11|24H2.iso rw", true, "Win11 24H2.iso", true);   /* a filename with a space */
    mount("100%.img", true, "100%.img", false);                  /* nothing else is encoded */
    mount("|lead.iso", true, " lead.iso", false);
    char spaced[48], spaces[48];
    memset(spaced, '|', 43); memcpy(&spaced[43], ".iso", 5);
    memset(spaces, ' ', 43); memcpy(&spaces[43], ".iso", 5);
    mount(spaced, true, spaces, false);                          /* 47 characters still fit, encoded or not */
    puts("PASS mount arguments: <id> or <id> rw, and no force");

    char enc[64], dec[48];
    assert(command_id_encode("debian 13 netinst.iso", enc, sizeof(enc)) && !strcmp(enc, "debian|13|netinst.iso"));
    assert(command_id_decode(enc, dec, sizeof(dec)) && !strcmp(dec, "debian 13 netinst.iso"));
    assert(command_id_encode("50% off.img", enc, sizeof(enc)) && !strcmp(enc, "50%|off.img"));
    assert(command_id_encode("plain.iso", enc, sizeof(enc)) && !strcmp(enc, "plain.iso"));
    assert(command_id_decode("", dec, sizeof(dec)) && !dec[0]);
    assert(!command_id_decode("a b", dec, sizeof(dec)));        /* raw space */
    assert(!command_id_encode("a|b", enc, sizeof(enc)));        /* not a FAT/exFAT name, so not an id */
    char small[4];
    assert(command_id_encode("a b", small, sizeof(small)) && !command_id_encode("a bc", small, sizeof(small)));
    assert(command_id_decode("a|b", small, sizeof(small)) && !command_id_decode("abcd", small, sizeof(small)));
    for (unsigned c = 32; c < 256; c++) {  /* round trip for every byte a name may hold */
        char id[4] = {'x', (char)c, 'y', 0}, e[4], d[4];
        if (c == '|' || c == 127) { continue; }
        assert(command_id_encode(id, e, sizeof(e)) && !strchr(e, ' ') && strlen(e) == 3 &&
               command_id_decode(e, d, sizeof(d)) && !strcmp(d, id));
    }
    puts("PASS image id encoding: space as |, same length, one-to-one, bounds");

    /* The #done line: an answer value never comes back. Placeholder values only ('v' marks a value byte). */
    char out[COMMAND_REPLY_MAX + 1];
    command_done_echo("answer set debian-preseed-test root_password=vv=vv|v v%41", out, sizeof(out));
    assert(!strcmp(out, "#done answer set debian-preseed-test root_password=*"));  /* '=' and spaces in the value */
    command_done_echo("answer set debian-preseed-test hostname=", out, sizeof(out));
    assert(!strcmp(out, "#done answer set debian-preseed-test hostname=*"));      /* an empty value */
    command_done_echo("answer set debian-preseed-test vvv", out, sizeof(out));
    assert(!strcmp(out, "#done answer set *"));                                   /* no '=' */
    command_done_echo("answer set ", out, sizeof(out));
    assert(!strcmp(out, "#done answer set *"));
    command_done_echo("answer set s  k=v", out, sizeof(out));
    assert(!strcmp(out, "#done answer set s  k=*"));
    /* Misspelt answer commands that the firmware still parses, or refuses, never echo a value either. */
    command_done_echo("answer  set s k=vv", out, sizeof(out));
    assert(!strcmp(out, "#done answer  set s k=*"));
    command_done_echo("answer sets s k=vv", out, sizeof(out));
    assert(!strcmp(out, "#done answer sets s k=*"));
    command_done_echo("answer setx k=vv", out, sizeof(out));
    assert(!strcmp(out, "#done answer setx k=*"));
    command_done_echo("answer  set s vvv", out, sizeof(out));
    assert(!strcmp(out, "#done answer set *"));
    command_done_echo("answer set", out, sizeof(out));
    assert(!strcmp(out, "#done answer set *"));
    command_done_echo("answer settings", out, sizeof(out));  /* a misspelt subcommand: only the command's name */
    assert(!strcmp(out, "#done answer *"));
    static const char *const unchanged[] = {"ping", "status", "answer show debian-preseed-test",
                                            "answer on debian-preseed-test", "answer off", "answers after=a",
                                            "activate id=demo=a", "mount Win11|24H2.iso rw", "answer", ""};
    for (size_t i = 0; i < sizeof(unchanged) / sizeof(unchanged[0]); i++) {
        char want[COMMAND_REPLY_MAX + 1];
        snprintf(want, sizeof(want), "#done %s", unchanged[i]);
        command_done_echo(unchanged[i], out, sizeof(out));
        assert(!strcmp(out, want));
    }
    /* Every length and every place of the first '=': the line fits one reply line, and no value byte is copied. */
    char cmd[COMMAND_LINE_MAX + 48];
    for (size_t len = 11; len < sizeof(cmd); len++) {
        for (size_t at = 10; at < len; at++) {  /* at == 10: no '=' at all */
            memcpy(cmd, "answer set ", 11);
            memset(cmd + 11, 'k', len - 11);
            if (at > 10) { memset(cmd + at, 'v', len - at); cmd[at] = '='; }
            cmd[len] = 0;
            command_done_echo(cmd, out, sizeof(out));
            assert(strlen(out) <= COMMAND_REPLY_MAX && !strchr(out, 'v'));
            char want[sizeof(cmd) + 8];
            if (at > 10 && at + 2 <= COMMAND_LINE_MAX) { snprintf(want, sizeof(want), "#done %.*s*", (int)at + 1, cmd); }
            else if (at > 10) { snprintf(want, sizeof(want), "#done answer *"); }  /* the cut form would not fit */
            else { snprintf(want, sizeof(want), "#done answer set *"); }
            assert(!strcmp(out, want));
        }
    }
    memset(cmd, 'a', sizeof(cmd) - 1);  /* any other command: its first COMMAND_LINE_MAX bytes, as before */
    cmd[sizeof(cmd) - 1] = 0;
    command_done_echo(cmd, out, sizeof(out));
    assert(strlen(out) == 6 + COMMAND_LINE_MAX && strlen(out) <= COMMAND_REPLY_MAX && !strncmp(out + 6, cmd, COMMAND_LINE_MAX));
    char tiny[8];
    command_done_echo("answer set s k=vvvv", tiny, sizeof(tiny));
    assert(!strcmp(tiny, "#done a"));  /* a short buffer cuts the line, never past it */
    puts("PASS #done echo: any answer command cut after its first '=' plus '*', 'answer set *' without one (misspellings "
         "too), a misspelt subcommand 'answer *', others unchanged, always one reply line");

    /* A DATA row (fm put): the words through the last space, never a byte of the data. Placeholder data ('v'). */
    command_done_echo("fm put 3 4096 vvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvv==", out, sizeof(out));
    assert(!strcmp(out, "#done fm put 3 4096 *"));
    command_done_echo("fm put", out, sizeof(out));
    assert(!strcmp(out, "#done fm put *"));                   /* no space after the subcommand: as WORDS */
    command_done_echo("fm put vvvv", out, sizeof(out));
    assert(!strcmp(out, "#done fm put *"));                   /* the only word after it is data */
    memcpy(cmd, "fm put 1 0 ", 11);                           /* a whole line of data: still one reply line */
    memset(cmd + 11, 'v', COMMAND_LINE_MAX - 11);
    cmd[COMMAND_LINE_MAX] = 0;
    command_done_echo(cmd, out, sizeof(out));
    assert(!strcmp(out, "#done fm put 1 0 *") && strlen(out) <= COMMAND_REPLY_MAX);
    puts("PASS #done echo DATA: through the last space plus '*', as WORDS without one, no data byte");

    /* The shared cases (tests/echo_cases.tsv), and the clients' one rule on each: echo == command, or P + "*" with the
     * command starting with P. */
    assert(argc == 2);
    FILE *f = fopen(argv[1], "r");
    assert(f);
    char row[512];
    unsigned cases = 0;
    while (fgets(row, sizeof(row), f)) {
        size_t len = strlen(row);
        assert(len && row[len - 1] == '\n');
        row[--len] = 0;
        if (row[0] == '#') { continue; }
        char *tab = strchr(row, '\t');
        assert(tab && !strchr(tab + 1, '\t'));
        *tab = 0;
        const char *command = row, *echo = tab + 1;
        command_done_echo(command, out, sizeof(out));
        assert(!strncmp(out, "#done ", 6) && !strcmp(out + 6, echo) && strlen(out) <= COMMAND_REPLY_MAX);
        size_t el = strlen(echo);
        bool same = !strcmp(echo, command);
        bool prefix = el && echo[el - 1] == '*' && !strncmp(command, echo, el - 1);
        assert(same || prefix);
        if (!same) { assert(!strchr(echo, 'v') && !strstr(echo, "secret")); }  /* no value byte comes back */
        cases++;
    }
    fclose(f);
    assert(cases >= 30);
    /* Shapes the firmware refuses, so no client sends them: these echoes do not follow the clients' rule, and still
     * carry no value byte. */
    static const char *const refused[][2] = {
        {"answer  set s vvv", "#done answer set *"}, {"answer set", "#done answer set *"},
        {"hid type", "#done hid type *"},         {"hid key", "#done hid key *"},
        {"hid  key  vv", "#done hid key *"}, {"hid  type vv", "#done hid type *"},
        {"hid  tpye vv", "#done hid *"},
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        command_done_echo(refused[i][0], out, sizeof(out));
        assert(!strcmp(out, refused[i][1]));
    }
    printf("PASS #done echo table: %u shared cases in tests/echo_cases.tsv, each the command or P* with P its prefix\n",
           cases);

    static const command_sub_t subs[] = {{"hid", "run", COMMAND_ARG_REQUIRED, CMD_PERM_LINK, COMMAND_ECHO_FULL, NULL},
                                         {"answer", "run", COMMAND_ARG_NONE, CMD_PERM_LINK, COMMAND_ECHO_WORDS, NULL}};
    assert(command_sub_find(subs, 2, "answer", "run x", 3) == &subs[1] && command_sub_find(subs, 2, "hid", "run", 3) ==
           &subs[0] && !command_sub_find(subs, 2, "hid", "ru", 2) && !command_sub_find(subs, 2, "boot", "run", 3));
    puts("PASS subcommand rows: found by command and whole word");

    static const char *const names_ok[] = {"a", "hello.ds", "Debian_13-netinst.ds", "x.y.z",
                                           "01234567890123456789012345678901234567890123456"};
    static const char *const names_bad[] = {"", ".hidden.ds", "a b.ds", "a/b.ds", "..", "a\\b", "a|b.ds", "naïve.ds",
                                            "012345678901234567890123456789012345678901234567"};
    for (size_t i = 0; i < sizeof(names_ok) / sizeof(names_ok[0]); i++) { assert(command_name_ok(names_ok[i])); }
    for (size_t i = 0; i < sizeof(names_bad) / sizeof(names_bad[0]); i++) { assert(!command_name_ok(names_bad[i])); }
    assert(!command_name_ok(NULL));
    char secret[8] = "vvvvvvv";
    command_wipe(secret, sizeof(secret));
    for (size_t i = 0; i < sizeof(secret); i++) { assert(!secret[i]); }
    puts("PASS names under /tdongle: 1-47 bytes of [A-Za-z0-9_.-], no leading dot; wipe clears");
    return 0;
}
