/* The `fm` commands' text side (main.c runs them, the storage worker does the card work through td_fm.h): the wire form
 * of names and paths, the argument shapes, base64 (RFC 4648) and CRC-32, and the reply lines. Pure C; host-tested
 * (tests/test_fm_cmd.c). Every line built here fits one reply line (COMMAND_REPLY_MAX), and every command shape the
 * page sends fits one command line (COMMAND_LINE_MAX). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FM_NAME_MAX 101U   /* a name, decoded, in bytes + NUL: 100 bytes is what one listing line carries */
#define FM_CWD_MAX 148U    /* the current directory as written on the wire ("/answers/My|Set"), bytes + NUL, so that
                            * "fm cd <path>" fits one command line */
#define FM_PATH_MAX 264U   /* a path below /tdongle, decoded: the directory + '/' + a name, bytes + NUL */
#define FM_GET_MAX 16384U  /* the most bytes one `fm get` asks for */
#define FM_B64_LINE 152U   /* base64 characters in one `fm d` line: 114 bytes of the file */
#define FM_ID8_LEN 8U      /* an upload's id: the first 8 lowercase hex digits of the file's SHA-256 */

/* A name or path on the wire writes each ' ' as '|' (FAT and exFAT forbid '|' in a name, so it is one-to-one and keeps
 * the length). decode refuses a raw space, encode a '|'; both refuse an empty input and an out too small. */
bool fm_decode(const char *wire, char *out, size_t n);
bool fm_encode(const char *name, char *out, size_t n);

/* An absolute path below /tdongle, decoded ("/", "/images", "/answers/My Set"), as the path td_fm takes: "" for "/",
 * else without the leading '/' ("answers/My Set"). Refused: not starting with '/', an empty component ("//", a
 * trailing '/'), a "." or ".." component, more than FM_PATH_MAX - 1 bytes. The names themselves are checked by the
 * storage side (td_fm_name_ok), which says why. */
bool fm_abs_to_rel(const char *abs, char *rel, size_t n);
/* The other way: rel ("" or "a/b") as the absolute wire form ("/" or "/a/b", spaces as '|'). */
bool fm_rel_to_wire(const char *rel, char *out, size_t n);
/* The path of name in the directory rel ("" is /tdongle): "name" or "rel/name". */
bool fm_join(const char *rel, const char *name, char *out, size_t n);

/* Argument shapes, one per subcommand (the words after the subcommand). Names come back decoded. Numbers are plain
 * decimal (no sign, no leading zeros except "0", no overflow). */
/* `fm ls [all] [after=<name>]` */
bool fm_ls_args(const char *arg, bool *all, char *after, size_t n);
/* A single name: `fm stat|mkdir|rm|abort|sum <name>` */
bool fm_name_arg(const char *arg, char *name, size_t n);
/* `fm mv <name> <dst>`: dst is a name (rename in place, *dst_abs false) or an absolute path (*dst_abs true; dst is then
 * the td_fm path, as fm_abs_to_rel gives it). */
bool fm_mv_args(const char *arg, char *name, size_t nn, char *dst, size_t dn, bool *dst_abs);
/* `fm up <name> <size> <id8> [replace]` */
bool fm_up_args(const char *arg, char *name, size_t n, uint64_t *size, char id8[FM_ID8_LEN + 1], bool *replace);
/* `fm put <h> <off> <b64>`: *b64 points into arg (the rest of the line, not checked here). */
bool fm_put_args(const char *arg, uint32_t *handle, uint64_t *off, const char **b64);
/* `fm commit <h> <sha256> [t=<seconds>]`: the SHA-256 as 64 lowercase hex digits; t is local time in seconds since
 * 1970-01-01 (the file's modification time), *have_t false when absent. */
bool fm_commit_args(const char *arg, uint32_t *handle, uint8_t sha256[32], int64_t *t, bool *have_t);
/* `fm get <name> <off> <len>`: 1 <= len <= FM_GET_MAX. */
bool fm_get_args(const char *arg, char *name, size_t n, uint64_t *off, uint32_t *len);
/* `fm clock <seconds>`: local time in seconds since 1970-01-01, after 2000 and before 2107 (what FAT can stamp). */
bool fm_clock_args(const char *arg, int64_t *t);

/* Base64 (RFC 4648 section 4, the standard alphabet, padded). decode is strict: the length a multiple of 4, '=' only
 * as the last one or two characters, no other character, and the unused bits of the last group zero (section 3.5);
 * false on anything else or when the bytes do not fit cap. encode returns false if out (n bytes, NUL included) is too
 * small. */
bool fm_b64_decode(const char *in, size_t len, uint8_t *out, size_t cap, size_t *got);
bool fm_b64_encode(const uint8_t *in, size_t len, char *out, size_t n);
#define FM_B64_LEN(bytes) ((((bytes) + 2U) / 3U) * 4U)

/* CRC-32/ISO-HDLC (the zip/PNG CRC: reflected polynomial 0xEDB88320, init and final xor 0xFFFFFFFF), continued from
 * the CRC of the bytes before (0 for none), as zlib's crc32(). crc32("123456789") = 0xCBF43926. */
uint32_t fm_crc32(uint32_t crc, const uint8_t *p, size_t n);

/* One listing line, "fm e <kind> <size> <yyyymmddhhmm> <name>": kind 'f' a file, 'd' a directory, or for an upload
 * "u:<id8>:p" (partial; size is the bytes written for good) or "u:<id8>:k" (verified, waiting to be renamed). The
 * time is the FAT date and time (000000000000 when the date is 0). Returns false if the line would not fit out (n) or
 * one reply line, or the name cannot be written. */
bool fm_entry_line(char *out, size_t n, char kind, const char *id8, bool verified, uint64_t size, uint16_t fdate,
                   uint16_t ftime, const char *name);
/* 32 bytes as 64 lowercase hex digits (out: 65 bytes). */
void fm_hex(const uint8_t *in, size_t len, char *out);
