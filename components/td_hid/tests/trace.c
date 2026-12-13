/* trace: compile a DuckyScript file with td_hid and print the report sequence it produces (host tool).
 *
 *     trace SCRIPT.ds
 *
 * The script runs on an ideal clock that starts at 0 ms (td_hid_dry: every step is taken exactly at the wake time
 * the stepper asks for). Output, one line per report, then two summary lines:
 *
 *     <ms> <report bytes as lower-case hex, no separators>
 *     ...
 *     reports <count> ms <time the run ends>
 *     hash <8 lower-case hex digits>
 *
 * Reports are printed in report protocol, as the firmware sends them to a host that uses report protocol: a keyboard
 * report is 9 bytes, report ID 1 then modifiers, 0 and six keycodes (example: "0 010200040000000000" is SHIFT+a at
 * 0 ms).
 *
 * The hash is FNV-1a 32-bit: start at the offset basis 0x811c9dc5 and, for every report byte in the order printed
 * (all bytes of the first report, then all of the second, ...; no separators, no times), XOR the byte into the hash
 * and multiply by the prime 0x01000193 modulo 2^32. The firmware's "hid dry <name>" prints the same hash for the
 * same script, because both call td_hid_dry(). This tool also computes the hash on its own from the bytes it prints
 * and fails if the two differ.
 *
 * Exit status: 0 printed, 1 script refused (the reason on stderr, with the line number), 2 usage or file error,
 * 3 internal mismatch. */
#include <stdio.h>
#include <string.h>

#include "td_hid.h"

typedef struct {
    uint32_t hash;
} printer_t;

static void print_report(void *ctx, uint32_t ms, const uint8_t *bytes, size_t len)
{
    printer_t *p = ctx;
    printf("%lu ", (unsigned long)ms);
    for (size_t i = 0; i < len; i++) {
        printf("%02x", bytes[i]);
        p->hash ^= bytes[i];
        p->hash *= 0x01000193U;
    }
    printf("\n");
}

int main(int argc, char **argv)
{
    static char text[TD_HID_SCRIPT_MAX + 1U];
    static td_hid_op_t ops[TD_HID_OPS_MAX];
    if (argc != 2) {
        fprintf(stderr, "usage: trace SCRIPT.ds\n");
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "trace: cannot open %s\n", argv[1]);
        return 2;
    }
    size_t len = fread(text, 1, sizeof(text), f);  /* one byte more than allowed: an over-long script is refused */
    int bad = ferror(f);
    fclose(f);
    if (bad) {
        fprintf(stderr, "trace: cannot read %s\n", argv[1]);
        return 2;
    }
    size_t count = 0;
    td_hid_error_t err;
    td_hid_err_t rc = td_hid_parse(text, len, ops, TD_HID_OPS_MAX, &count, &err);
    if (rc != TD_HID_OK) {
        fprintf(stderr, "refused line %lu: %s: %s\n", (unsigned long)err.line, td_hid_err_name(rc), err.detail);
        return 1;
    }
    printer_t p = {0x811c9dc5U};
    uint32_t reports = 0, ms = 0;
    uint32_t hash = td_hid_dry(ops, count, print_report, &p, &reports, &ms);
    printf("reports %lu ms %lu\n", (unsigned long)reports, (unsigned long)ms);
    printf("hash %08lx\n", (unsigned long)hash);
    if (hash != p.hash) {
        fprintf(stderr, "trace: hash mismatch: core %08lx, printed bytes %08lx\n", (unsigned long)hash,
                (unsigned long)p.hash);
        return 3;
    }
    return 0;
}
