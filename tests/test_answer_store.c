/* main/answer_store.c: the NVS form of answer values, the reply/argument text encoding, and `answer show`. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "answer_store.h"

static void text_encoding(void)
{
    char enc[128], dec[128];
    static const char *const samples[] = {"plain", "a b|c%d", "中文 标签", "tab\there", "100% sure | yes", ""};
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
        assert(answer_text_encode(samples[i], enc, sizeof(enc)));
        assert(!strchr(enc, ' ') && !strchr(enc, '\t'));
        assert(answer_text_decode(enc, dec, sizeof(dec)) && !strcmp(dec, samples[i]));
    }
    assert(answer_text_encode("a b", enc, sizeof(enc)) && !strcmp(enc, "a|b"));
    assert(answer_text_encode("|%", enc, sizeof(enc)) && !strcmp(enc, "%7C%25"));
    assert(answer_text_decode("p%40ss%20w|d", dec, sizeof(dec)) && !strcmp(dec, "p@ss w d"));
    assert(!answer_text_decode("%G0", dec, sizeof(dec)) && !answer_text_decode("%4", dec, sizeof(dec)));
    assert(!answer_text_decode("x%00y", dec, sizeof(dec)));  /* a NUL would silently cut the value */
    assert(!answer_text_encode("abc", enc, 3) && answer_text_encode("abc", enc, 4));
    assert(!answer_text_decode("abc", dec, 3) && answer_text_decode("abc", dec, 4));
    assert(!answer_text_encode("|", enc, 3) && answer_text_encode("|", enc, 4));
    puts("PASS answer text: spaces as |, %/|/control escaped, UTF-8 raw, round trip, malformed and short buffers");
}

static void values(void)
{
    char key[16], other[16];
    answer_values_key("kickstart-oemdrv", key);
    answer_values_key("debian-preseed", other);
    assert(strlen(key) == 9 && key[0] == 'v' && strcmp(key, other));
    answer_values_key("kickstart-oemdrv", other);
    assert(!strcmp(key, other));  /* stable */

    td_answer_values_t v = {0}, back;
    assert(answer_values_put(&v, "hostname", "alma") && answer_values_put(&v, "root_password", "s3cr=t value"));
    assert(answer_values_put(&v, "hostname", "alma2") && v.count == 2 && !strcmp(answer_values_get(&v, "hostname"), "alma2"));
    assert(answer_values_put(&v, "missing", "") && v.count == 2);  /* removing nothing */
    char blob[ANSWER_VALUES_BLOB_MAX];
    size_t len = answer_values_encode("kickstart-oemdrv", &v, blob, sizeof(blob));
    assert(len && !memcmp(blob, "#kickstart-oemdrv\n", 18));
    assert(answer_values_decode("kickstart-oemdrv", blob, len, &back) && back.count == 2);
    assert(!strcmp(answer_values_get(&back, "root_password"), "s3cr=t value"));  /* split at the first '=' */
    assert(!answer_values_decode("debian-preseed", blob, len, &back) && back.count == 0);  /* another set's values */
    assert(!answer_values_decode("kickstart", blob, len, &back));                          /* a prefix is not the set */
    static const char *const bad[] = {"#s\nnovalue\n", "#s\n=x\n", "#s\nk=v", "#s\nk=v\nk=w\n", "#s\nk=a\tb\n",
                                      "s\nk=v\n", "#s"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(!answer_values_decode("s", bad[i], strlen(bad[i]), &back) && back.count == 0);
    }
    assert(answer_values_decode("s", "#s\n", 3, &back) && back.count == 0);  /* stored, but empty */
    assert(answer_values_put(&v, "hostname", "") && v.count == 1 && !answer_values_get(&v, "hostname"));
    char longkey[TD_ANSWER_KEY_MAX + 2], longvalue[TD_ANSWER_VALUE_MAX + 2];
    memset(longkey, 'k', sizeof(longkey) - 1); longkey[sizeof(longkey) - 1] = 0;
    memset(longvalue, 'v', sizeof(longvalue) - 1); longvalue[sizeof(longvalue) - 1] = 0;
    assert(!answer_values_put(&v, longkey, "x") && !answer_values_put(&v, "k", longvalue));
    td_answer_values_t full = {0};
    for (unsigned i = 0; i < TD_ANSWER_VARS_MAX; i++) {
        char k[8];
        snprintf(k, sizeof(k), "k%u", i);
        memset(longvalue, 'v', TD_ANSWER_VALUE_MAX); longvalue[TD_ANSWER_VALUE_MAX] = 0;
        assert(answer_values_put(&full, k, longvalue));
    }
    assert(!answer_values_put(&full, "one_more", "x"));
    len = answer_values_encode("a-set-id-of-forty-seven-characters-exactly-xxxx", &full, blob, sizeof(blob));
    assert(len && len < ANSWER_VALUES_BLOB_MAX);  /* the largest form fits the blob buffer */
    assert(!answer_values_encode("s", &full, blob, 100));
    puts("PASS answer values: hashed NVS key, stored form names its set, '=' in values, malformed refused, limits");
}

/* ---- answer show ---- */
static char lines[64][ANSWER_REPLY_MAX + 1];
static unsigned line_count;
static void collect(void *ctx, const char *text)
{
    (void)ctx;
    assert(strlen(text) <= ANSWER_REPLY_MAX && strchr(text, ' '));  /* words, with spaces only between them */
    assert(line_count < 64);
    strcpy(lines[line_count++], text);
}
/* Reassemble one field from its "<head>=" line and any "<head>+=" lines, decoded. */
static bool field_text(const char *head, char *out, size_t n)
{
    char enc[1024] = "";
    char first[96], more[96];
    snprintf(first, sizeof(first), "%s=", head);
    snprintf(more, sizeof(more), "%s+=", head);
    bool found = false;
    for (unsigned i = 0; i < line_count; i++) {
        if (!strncmp(lines[i], first, strlen(first))) { strcat(enc, lines[i] + strlen(first)); found = true; }
        else if (found && !strncmp(lines[i], more, strlen(more))) { strcat(enc, lines[i] + strlen(more)); }
    }
    return found && answer_text_decode(enc, out, n);
}

static void show(void)
{
    static td_answer_set_t s;
    memset(&s, 0, sizeof(s));
    strcpy(s.name, "Kickstart 自动安装");
    strcpy(s.label, "OEMDRV");
    strcpy(s.image, "Alma Linux 10.iso");
    strcpy(s.target, "the first disk (sda or nvme0n1)");
    /* 159 bytes with spaces, a % and UTF-8: too long for one line once encoded. */
    char destructive[160];
    snprintf(destructive, sizeof(destructive), "%s", "erases every partition on the target disk, 100% of it; ");
    while (strlen(destructive) < 150) { strcat(destructive, "数据 "); }
    strcpy(s.destructive, destructive);
    s.file_count = 2;
    s.var_count = 3;
    td_answer_var_t *host = &s.vars[0], *pw = &s.vars[1], *fs = &s.vars[2];
    strcpy(host->key, "hostname"); strcpy(host->label, "Host name"); strcpy(host->def, "alma");
    host->has_default = true; host->kind = TD_ANSWER_VAR_TEXT; strcpy(host->chars, "a-z0-9-"); host->max = 63;
    strcpy(pw->key, "root_password"); strcpy(pw->label, "Root password"); pw->kind = TD_ANSWER_VAR_SECRET;
    pw->max = 64; strcpy(pw->def, "manifest-default-secret"); pw->has_default = true;
    strcpy(fs->key, "fs"); strcpy(fs->label, "File system"); fs->kind = TD_ANSWER_VAR_CHOICE; fs->max = 8;
    fs->choice_count = 2; strcpy(fs->choices[0], "xfs"); strcpy(fs->choices[1], "ext4");
    td_answer_values_t v = {0};
    assert(answer_values_put(&v, "hostname", "web 01") && answer_values_put(&v, "root_password", "hunter2-SECRET"));

    line_count = 0;
    answer_show_lines("kickstart-oemdrv", &s, &v, collect, NULL);
    assert(!strcmp(lines[0], "answer set=kickstart-oemdrv label=OEMDRV vars=3 files=2"));
    char text[512];
    assert(field_text("answer name", text, sizeof(text)) && !strcmp(text, s.name));
    assert(field_text("answer image", text, sizeof(text)) && !strcmp(text, s.image));
    assert(field_text("answer target", text, sizeof(text)) && !strcmp(text, s.target));
    assert(field_text("answer destructive", text, sizeof(text)) && !strcmp(text, s.destructive));
    bool continued = false;
    for (unsigned i = 0; i < line_count; i++) { continued |= !strncmp(lines[i], "answer destructive+=", 20); }
    assert(continued);
    assert(field_text("answer var=hostname value", text, sizeof(text)) && !strcmp(text, "web 01"));
    assert(field_text("answer var=hostname default", text, sizeof(text)) && !strcmp(text, "alma"));
    assert(field_text("answer var=hostname chars", text, sizeof(text)) && !strcmp(text, "a-z0-9-"));
    assert(field_text("answer var=fs choice", text, sizeof(text)));
    unsigned choices = 0;
    for (unsigned i = 0; i < line_count; i++) { choices += !strncmp(lines[i], "answer var=fs choice=", 21); }
    assert(choices == 2);
    bool pw_line = false;
    for (unsigned i = 0; i < line_count; i++) {
        assert(!strstr(lines[i], "hunter2") && !strstr(lines[i], "manifest-default-secret"));  /* never echoed */
        assert(strncmp(lines[i], "answer var=root_password value", 30) && strncmp(lines[i], "answer var=root_password default", 32));
        pw_line |= !strcmp(lines[i], "answer var=root_password kind=secret required=0 set=1 max=64");
    }
    assert(pw_line);
    assert(field_text("answer var=fs label", text, sizeof(text)) && !strcmp(text, "File system"));
    puts("PASS answer show: summary, variables, continuation lines within 159 bytes, secrets never written");
}

/* Number variables: numeric min and max on the kind line, no chars= line, default and value as digits. */
static void show_number(void)
{
    static td_answer_set_t s;
    memset(&s, 0, sizeof(s));
    strcpy(s.name, "Windows autounattend");
    strcpy(s.label, "UNATTEND");
    strcpy(s.target, "DiskID");
    strcpy(s.destructive, "the disk with that DiskID");
    s.file_count = 2;
    s.var_count = 3;
    td_answer_var_t *disk = &s.vars[0], *count = &s.vars[1], *top = &s.vars[2];
    strcpy(disk->key, "disk_id"); strcpy(disk->label, "Disk to wipe: DiskID (0 = first disk)");
    disk->kind = TD_ANSWER_VAR_NUMBER; disk->num_min = 0; disk->num_max = 99; disk->max = 2;
    strcpy(count->key, "logon_count"); strcpy(count->label, "Logons"); count->kind = TD_ANSWER_VAR_NUMBER;
    count->num_min = 1; count->num_max = 9; count->max = 1; strcpy(count->def, "1"); count->has_default = true;
    strcpy(top->key, "big"); strcpy(top->label, "Big"); top->kind = TD_ANSWER_VAR_NUMBER;
    top->num_min = 999999999; top->num_max = 999999999; top->max = 9; strcpy(top->def, "999999999");
    top->has_default = true;
    td_answer_values_t v = {0};
    assert(answer_values_put(&v, "disk_id", "0"));

    line_count = 0;
    answer_show_lines("windows-autounattend", &s, &v, collect, NULL);
    static const char *const want[] = {
        "answer set=windows-autounattend label=UNATTEND vars=3 files=2",
        "answer name=Windows|autounattend",
        "answer image=",
        "answer target=DiskID",
        "answer destructive=the|disk|with|that|DiskID",
        "answer var=disk_id kind=number required=1 set=1 min=0 max=99",
        "answer var=disk_id label=Disk|to|wipe:|DiskID|(0|=|first|disk)",
        "answer var=disk_id value=0",
        "answer var=logon_count kind=number required=0 set=0 min=1 max=9",
        "answer var=logon_count label=Logons",
        "answer var=logon_count default=1",
        "answer var=big kind=number required=0 set=0 min=999999999 max=999999999",
        "answer var=big label=Big",
        "answer var=big default=999999999",
    };
    assert(line_count == sizeof(want) / sizeof(want[0]));
    for (unsigned i = 0; i < line_count; i++) {
        if (strcmp(lines[i], want[i])) { fprintf(stderr, "line %u: '%s' expected '%s'\n", i, lines[i], want[i]); }
        assert(!strcmp(lines[i], want[i]));
        assert(!strstr(lines[i], " chars="));
    }
    puts("PASS answer show number: kind=number with numeric min/max, no chars line, default and value as digits");
}

int main(void)
{
    text_encoding();
    values();
    show();
    show_number();
    return 0;
}
