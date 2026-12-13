/* The `fm` commands' text side (main/fm_cmd.c), host only: wire names and paths, argument shapes, base64, CRC-32 and the
 * listing line. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "commands.h"
#include "fm_cmd.h"

static void names(void)
{
    char out[FM_NAME_MAX], back[FM_NAME_MAX];
    assert(fm_encode("Debian 13 netinst.iso", out, sizeof(out)) && !strcmp(out, "Debian|13|netinst.iso"));
    assert(fm_decode(out, back, sizeof(back)) && !strcmp(back, "Debian 13 netinst.iso"));
    assert(fm_encode("中文 名.txt", out, sizeof(out)) && !strcmp(out, "中文|名.txt"));  /* UTF-8 as it is */
    assert(!fm_encode("a|b", out, sizeof(out)) && !fm_decode("a b", out, sizeof(out)));
    assert(!fm_encode("", out, sizeof(out)) && !fm_decode("", out, sizeof(out)));
    char small[4];
    assert(fm_encode("a b", small, sizeof(small)) && !fm_encode("a bc", small, sizeof(small)));

    char rel[FM_PATH_MAX], wire[FM_PATH_MAX];
    assert(fm_abs_to_rel("/", rel, sizeof(rel)) && !strcmp(rel, ""));
    assert(fm_abs_to_rel("/images", rel, sizeof(rel)) && !strcmp(rel, "images"));
    assert(fm_abs_to_rel("/answers/My Set", rel, sizeof(rel)) && !strcmp(rel, "answers/My Set"));
    static const char *const bad[] = {"", "images", "//", "/images/", "/a//b", "/.", "/..", "/a/./b", "/a/../b"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) { assert(!fm_abs_to_rel(bad[i], rel, sizeof(rel))); }
    assert(fm_abs_to_rel("/a/.x/..y", rel, sizeof(rel)) && !strcmp(rel, "a/.x/..y"));  /* only "." and ".." refused */
    char longp[FM_PATH_MAX + 2];
    memset(longp, 'x', sizeof(longp) - 1);
    longp[0] = '/';
    longp[sizeof(longp) - 1] = 0;
    assert(!fm_abs_to_rel(longp, rel, sizeof(rel)));
    assert(fm_rel_to_wire("", wire, sizeof(wire)) && !strcmp(wire, "/"));
    assert(fm_rel_to_wire("answers/My Set", wire, sizeof(wire)) && !strcmp(wire, "/answers/My|Set"));
    assert(fm_join("", "x.iso", rel, sizeof(rel)) && !strcmp(rel, "x.iso"));
    assert(fm_join("images", "x y.iso", rel, sizeof(rel)) && !strcmp(rel, "images/x y.iso"));
    assert(!fm_join("images", "", rel, sizeof(rel)));
    puts("PASS fm names and paths: | for a space, absolute paths below /tdongle, no empty, . or .. component");
}

static void args(void)
{
    bool all;
    char after[FM_NAME_MAX], name[FM_NAME_MAX], dst[FM_PATH_MAX], id8[FM_ID8_LEN + 1];
    assert(fm_ls_args("", &all, after, sizeof(after)) && !all && !after[0]);
    assert(fm_ls_args("all", &all, after, sizeof(after)) && all && !after[0]);
    assert(fm_ls_args("after=My|Disk.img", &all, after, sizeof(after)) && !all && !strcmp(after, "My Disk.img"));
    assert(fm_ls_args("all after=x", &all, after, sizeof(after)) && all && !strcmp(after, "x"));
    static const char *const ls_bad[] = {"al", "all ", "after=", "after=a b", "all after=x y", "x", "after=x all",
                                         "all  after=x"};
    for (size_t i = 0; i < sizeof(ls_bad) / sizeof(ls_bad[0]); i++) {
        assert(!fm_ls_args(ls_bad[i], &all, after, sizeof(after)));
    }

    assert(fm_name_arg("My|Disk.img", name, sizeof(name)) && !strcmp(name, "My Disk.img"));
    assert(!fm_name_arg("a b", name, sizeof(name)) && !fm_name_arg("", name, sizeof(name)));

    bool abs;
    assert(fm_mv_args("a.iso b.iso", name, sizeof(name), dst, sizeof(dst), &abs) && !abs && !strcmp(dst, "b.iso"));
    assert(fm_mv_args("a|b.iso /images/c|d.iso", name, sizeof(name), dst, sizeof(dst), &abs) && abs &&
           !strcmp(name, "a b.iso") && !strcmp(dst, "images/c d.iso"));
    assert(fm_mv_args("a.iso /", name, sizeof(name), dst, sizeof(dst), &abs) && abs && !strcmp(dst, ""));
    assert(!fm_mv_args("a.iso x/y", name, sizeof(name), dst, sizeof(dst), &abs));  /* relative paths: not a name */
    assert(!fm_mv_args("a.iso", name, sizeof(name), dst, sizeof(dst), &abs));
    assert(!fm_mv_args("a.iso b c", name, sizeof(name), dst, sizeof(dst), &abs));

    uint64_t size, off;
    bool replace;
    assert(fm_up_args("boot.iso 1048576 1a2b3c4d", name, sizeof(name), &size, id8, &replace) && size == 1048576 &&
           !strcmp(id8, "1a2b3c4d") && !replace);
    assert(fm_up_args("a|b 0 00000000 replace", name, sizeof(name), &size, id8, &replace) && !strcmp(name, "a b") &&
           !size && replace);
    static const char *const up_bad[] = {"x 1 1A2B3C4D", "x 1 1a2b3c4", "x 1 1a2b3c4dd", "x 01 1a2b3c4d",
                                         "x -1 1a2b3c4d", "x 1 1a2b3c4d force", "x 18446744073709551616 1a2b3c4d",
                                         "x 1a2b3c4d"};
    for (size_t i = 0; i < sizeof(up_bad) / sizeof(up_bad[0]); i++) {
        assert(!fm_up_args(up_bad[i], name, sizeof(name), &size, id8, &replace));
    }
    assert(fm_up_args("x 18446744073709551615 1a2b3c4d", name, sizeof(name), &size, id8, &replace) &&
           size == UINT64_MAX);

    uint32_t h;
    const char *b64;
    assert(fm_put_args("3 4096 QUJD", &h, &off, &b64) && h == 3 && off == 4096 && !strcmp(b64, "QUJD"));
    assert(!fm_put_args("3 4096", &h, &off, &b64) && !fm_put_args("3 4096 QU JD", &h, &off, &b64));
    assert(!fm_put_args("4294967296 0 QUJD", &h, &off, &b64));

    uint8_t sha[32];
    int64_t t;
    bool have_t;
    char hex[65];
    memset(hex, 'a', 64);
    hex[64] = 0;
    char line[200];
    snprintf(line, sizeof(line), "7 %s", hex);
    assert(fm_commit_args(line, &h, sha, &t, &have_t) && h == 7 && sha[0] == 0xAA && !have_t);
    snprintf(line, sizeof(line), "7 %s t=1765500000", hex);
    assert(fm_commit_args(line, &h, sha, &t, &have_t) && have_t && t == 1765500000);
    snprintf(line, sizeof(line), "7 %.63s", hex);
    assert(!fm_commit_args(line, &h, sha, &t, &have_t));
    hex[5] = 'A';
    snprintf(line, sizeof(line), "7 %s", hex);
    assert(!fm_commit_args(line, &h, sha, &t, &have_t));  /* lowercase only */

    uint32_t len;
    assert(fm_get_args("a.iso 114 16384", name, sizeof(name), &off, &len) && off == 114 && len == 16384);
    assert(!fm_get_args("a.iso 0 16385", name, sizeof(name), &off, &len) && !fm_get_args("a.iso 0 0", name,
           sizeof(name), &off, &len));

    assert(fm_clock_args("1765500000", &t) && t == 1765500000);
    assert(!fm_clock_args("0", &t) && !fm_clock_args("946684799", &t) && !fm_clock_args("4354732800", &t));
    puts("PASS fm arguments: every subcommand's shape, decimal numbers without sign or leading zeros, bounds");
}

static void base64(void)
{
    /* RFC 4648 section 10 test vectors. */
    static const char *const vec[][2] = {{"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"},
                                         {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"}};
    for (size_t i = 0; i < sizeof(vec) / sizeof(vec[0]); i++) {
        char enc[16];
        uint8_t dec[16];
        size_t got;
        assert(fm_b64_encode((const uint8_t *)vec[i][0], strlen(vec[i][0]), enc, sizeof(enc)) && !strcmp(enc, vec[i][1]));
        assert(fm_b64_decode(vec[i][1], strlen(vec[i][1]), dec, sizeof(dec), &got) && got == strlen(vec[i][0]) &&
               !memcmp(dec, vec[i][0], got));
    }
    uint8_t out[8];
    size_t got;
    static const char *const bad[] = {"Zg=", "Zg", "Z===", "=Zg=", "Zg==Zg==", "Zh==", "Zm9=", "Zm 9", "Zm9v\n",
                                      "Zm-v", "Zm_v"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(!fm_b64_decode(bad[i], strlen(bad[i]), out, sizeof(out), &got));
    }
    assert(!fm_b64_decode("Zm9vYmFy", 8, out, 5, &got));  /* does not fit */
    char tight[5];
    assert(fm_b64_encode((const uint8_t *)"foo", 3, tight, sizeof(tight)) && !fm_b64_encode((const uint8_t *)"foo", 3,
           tight, 4));
    srand(1);
    for (int r = 0; r < 2000; r++) {  /* round trip at every length a put or a d line carries */
        uint8_t data[120], back[120];
        char enc[FM_B64_LEN(120) + 1];
        size_t n = (size_t)(r % 121);
        for (size_t i = 0; i < n; i++) { data[i] = (uint8_t)rand(); }
        assert(fm_b64_encode(data, n, enc, sizeof(enc)) && strlen(enc) == FM_B64_LEN(n));
        assert(fm_b64_decode(enc, strlen(enc), back, sizeof(back), &got) && got == n && !memcmp(back, data, n));
    }
    puts("PASS base64: RFC 4648 section 10 vectors, strict padding and alphabet, zero pad bits, round trip");
}

static void crc(void)
{
    assert(fm_crc32(0, (const uint8_t *)"123456789", 9) == 0xCBF43926U);  /* the CRC catalogue's check value */
    assert(fm_crc32(0, NULL, 0) == 0);
    uint32_t a = fm_crc32(0, (const uint8_t *)"1234", 4);
    assert(fm_crc32(a, (const uint8_t *)"56789", 5) == 0xCBF43926U);  /* continued, as zlib's crc32() */
    puts("PASS CRC-32/ISO-HDLC: check value CBF43926, continued in pieces");
}

static void lines(void)
{
    char line[COMMAND_REPLY_MAX + 32];
    /* 2026-12-12 15:30:08: FAT date ((2026-1980)<<9 | 12<<5 | 12), time (15<<11 | 30<<5 | 4). */
    uint16_t d = (uint16_t)((46U << 9) | (12U << 5) | 12U), t = (uint16_t)((15U << 11) | (30U << 5) | 4U);
    assert(fm_entry_line(line, sizeof(line), 'f', NULL, false, 1048576, d, t, "Debian 13.iso") &&
           !strcmp(line, "fm e f 1048576 202612121530 Debian|13.iso"));
    assert(fm_entry_line(line, sizeof(line), 'd', NULL, false, 0, 0, 0, "images") &&
           !strcmp(line, "fm e d 0 000000000000 images"));
    assert(fm_entry_line(line, sizeof(line), 'u', "1a2b3c4d", false, 4096, d, t, "boot.iso") &&
           !strcmp(line, "fm e u:1a2b3c4d:p 4096 202612121530 boot.iso"));
    assert(fm_entry_line(line, sizeof(line), 'u', "1a2b3c4d", true, 4096, d, t, "boot.iso") &&
           !strcmp(line, "fm e u:1a2b3c4d:k 4096 202612121530 boot.iso"));
    /* The longest name with the widest fields still fits one reply line. */
    char longest[FM_NAME_MAX];
    memset(longest, 'n', FM_NAME_MAX - 1);
    longest[FM_NAME_MAX - 1] = 0;
    assert(fm_entry_line(line, sizeof(line), 'u', "ffffffff", true, UINT64_MAX, 0xFFFF, 0xFFFF, longest) &&
           strlen(line) <= COMMAND_REPLY_MAX);
    char too_long[FM_NAME_MAX + 1];
    memset(too_long, 'n', FM_NAME_MAX);
    too_long[FM_NAME_MAX] = 0;
    assert(!fm_entry_line(line, sizeof(line), 'f', NULL, false, 1, d, t, too_long));
    assert(!fm_entry_line(line, sizeof(line), 'f', NULL, false, 1, d, t, "a|b"));
    char hex[65];
    uint8_t bytes[32];
    for (unsigned i = 0; i < 32; i++) { bytes[i] = (uint8_t)(i * 9); }
    fm_hex(bytes, 32, hex);
    assert(strlen(hex) == 64 && !strncmp(hex, "0009121b", 8));
    /* A put line of the page: "fm put <h> <off> <b64>" with the largest handle and offset still leaves room for data. */
    char put[COMMAND_LINE_MAX + 1];
    int head = snprintf(put, sizeof(put), "fm put %u %llu ", 4294967295U, (unsigned long long)UINT64_MAX);
    assert(head > 0 && COMMAND_LINE_MAX - (unsigned)head >= 100);
    puts("PASS fm lines: listing line format and FAT time, longest name fits one reply line, room in a put line");
}

int main(void)
{
    names();
    args();
    base64();
    crc();
    lines();
    return 0;
}
