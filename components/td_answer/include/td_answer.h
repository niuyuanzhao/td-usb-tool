/* Installer answer disk: a read-only FAT12/16 volume synthesized from an answer set on the card
 * (/tdongle/answers/<set>/answer.json, its templates and copied directories). Pure C and host-testable: the card
 * is reached only through td_answer_src_t, so the same code runs on the device (over td_store) and in the host
 * tests (over a directory).
 *
 * Nothing here knows an installer. The set names the files to write, where they go, the volume label and the
 * variables their templates use. Templates are rendered once, when the set is presented, into RAM; copied files
 * stay on the card and are read while the disk is read. Rendering and the volume layout are deterministic: the
 * same set and values always give the same bytes (fixed timestamps, serial and layout rules). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TD_ANSWER_MANIFEST_MAX 4096U   /* answer.json, bytes */
#define TD_ANSWER_TEMPLATE_MAX 16384U  /* one template file, bytes */
#define TD_ANSWER_RENDER_MAX 32768U    /* all rendered text of one volume together, bytes (RAM) */
#define TD_ANSWER_VARS_MAX 16U         /* variables per set */
#define TD_ANSWER_CHOICES_MAX 8U       /* choices per choice variable */
#define TD_ANSWER_CHOICE_MAX 24U       /* bytes per choice */
#define TD_ANSWER_FILES_MAX 32U        /* "files" entries in the manifest */
#define TD_ANSWER_ENTRIES_MAX 128U     /* output files and directories after copy expansion */
#define TD_ANSWER_KEY_MAX 24U          /* variable key, characters: [A-Za-z0-9_], starting with a letter */
#define TD_ANSWER_VALUE_MAX 128U       /* variable value, bytes */
#define TD_ANSWER_LABEL_MAX 11U        /* FAT volume label, bytes */
#define TD_ANSWER_NAME_MAX 47U         /* one path component on the card (the card's own limit) */
#define TD_ANSWER_PATH_MAX 191U        /* an output path or a source path, bytes */
#define TD_ANSWER_DEPTH_MAX 4U         /* directory levels below the set directory, copy included */
#define TD_ANSWER_COPY_FILES_MAX 64U   /* files copied from one set, all copy entries together */
#define TD_ANSWER_DETAIL_MAX 96U       /* a refusal's reason, for the status line */
#define TD_ANSWER_NUMBER_MAX 999999999UL  /* the largest bound of a number variable (9 digits) */

typedef enum {
    TD_ANSWER_VAR_TEXT,
    TD_ANSWER_VAR_SECRET,   /* never echoed: shown as set/unset only */
    TD_ANSWER_VAR_CHOICE,   /* one of the listed choices */
    TD_ANSWER_VAR_NUMBER    /* a whole number in [num_min, num_max], written in canonical decimal */
} td_answer_kind_t;

/* A number variable: the manifest gives "min" (default 0) and "max" (required) as JSON integers with
 * 0 <= min <= max <= TD_ANSWER_NUMBER_MAX and an optional integer "default" within them; "chars" and "choices" are
 * refused. Its value is canonical decimal: the digits 0-9 only, no sign or space, no leading zero except "0" itself,
 * at most 9 digits, within [min, max]. def holds the default in that form. */
typedef struct {
    char key[TD_ANSWER_KEY_MAX + 1];
    char label[48];
    char def[TD_ANSWER_VALUE_MAX + 1];           /* default value, when has_default */
    bool has_default;                            /* no default: the variable must be given a value */
    td_answer_kind_t kind;
    char chars[96];                              /* allowed characters; "" = printable ASCII except space */
    uint8_t max;                                 /* longest value, bytes (<= TD_ANSWER_VALUE_MAX); a number: the
                                                    digits of num_max */
    uint8_t choice_count;
    char choices[TD_ANSWER_CHOICES_MAX][TD_ANSWER_CHOICE_MAX + 1];
    uint32_t num_min;                            /* a number: the smallest value allowed (otherwise 0) */
    uint32_t num_max;                            /* a number: the largest value allowed (otherwise 0) */
} td_answer_var_t;

typedef enum {
    TD_ANSWER_FILE_TEMPLATE,  /* rendered from the set directory's file "source" into "path" */
    TD_ANSWER_FILE_COPY       /* "source" is a file or a directory copied as is into "path" */
} td_answer_file_kind_t;

typedef struct {
    td_answer_file_kind_t kind;
    char path[TD_ANSWER_PATH_MAX + 1];    /* on the answer disk, '/' separated, any FAT long name characters */
    char source[TD_ANSWER_PATH_MAX + 1];  /* relative to the set directory */
} td_answer_file_t;

typedef struct {
    char name[48];
    char label[TD_ANSWER_LABEL_MAX + 1];  /* volume label: upper case letters, digits, '_' or '-' */
    char image[48];                       /* the image id this set goes with, or "" */
    char target[96];                      /* summary: the disk the installer writes to */
    char destructive[160];                /* summary: what will be erased */
    unsigned var_count;
    td_answer_var_t vars[TD_ANSWER_VARS_MAX];
    unsigned file_count;
    td_answer_file_t files[TD_ANSWER_FILES_MAX];
} td_answer_set_t;

/* The values the user chose, by key. A key not listed takes the variable's default. */
typedef struct {
    char key[TD_ANSWER_KEY_MAX + 1];
    char value[TD_ANSWER_VALUE_MAX + 1];
} td_answer_pair_t;

typedef struct {
    unsigned count;
    td_answer_pair_t pairs[TD_ANSWER_VARS_MAX];
} td_answer_values_t;

/* Reading the set, through the card. rel is '/' separated and relative to the set directory; "" is the set
 * directory itself. Callers hold the card for the whole call (on the device: the Core-1 worker). */
typedef void (*td_answer_each_fn)(void *arg, const char *name, bool is_dir, uint64_t size);
typedef struct td_answer_src {
    void *ctx;
    /* Kind and size of one entry. ESP_ERR_NOT_FOUND when it does not exist. */
    esp_err_t (*stat)(void *ctx, const char *rel, bool *is_dir, uint64_t *size);
    /* Every non-hidden entry of a directory, in name order. */
    esp_err_t (*list)(void *ctx, const char *rel, td_answer_each_fn each, void *arg);
    /* Bytes [offset, offset + len) of a file; the caller asks only for bytes inside the file. */
    esp_err_t (*read)(void *ctx, const char *rel, uint64_t offset, uint8_t *buf, uint32_t len);
} td_answer_src_t;

/* Parse answer.json (json, NUL-terminated, at most TD_ANSWER_MANIFEST_MAX bytes) into set. Every field is
 * checked against the limits above: names, labels, key and value characters, lengths, choice lists, number bounds,
 * path components (no "..", no empty part, no characters FAT forbids) and copy sources. On refusal the reason goes
 * to detail and nothing else is kept. */
esp_err_t td_answer_parse(const char *json, td_answer_set_t *set, char *detail, size_t n);

/* Whether value obeys var's rules (length, characters, one of the choices; a number: canonical decimal within its
 * bounds); the same check td_answer_build makes, for storing a value before any build. The reason begins with the
 * key ("<key>: empty", a number's "<key>: not a whole number", "<key>: below <min>", "<key>: above <max>", ...) and
 * never holds the value (it may be a secret). */
esp_err_t td_answer_check_value(const td_answer_var_t *var, const char *value, char *detail, size_t n);

/* A volume built from one set and its values. Opaque: it holds the layout and the rendered text. */
typedef struct td_answer_vol td_answer_vol_t;

/* Render the templates (with the values, or the defaults; optional {{key|xml}}, {{key|yaml}}, {{key|preseed}} or
 * {{key|sh}} escape filters), lay out the volume and return it in *out. Refused with the reason in detail when a
 * required variable has no value, a value breaks its variable's rules, a template uses a key the set does not define,
 * an unknown filter or an unclosed "{{", a copy source is missing or too large, or the rendered text exceeds
 * TD_ANSWER_RENDER_MAX. Reads the templates and the copy directories through src; the caller frees the volume with
 * td_answer_free (which wipes the rendered text buffer before freeing it). */
esp_err_t td_answer_build(const td_answer_src_t *src, const td_answer_set_t *set, const td_answer_values_t *values,
                          td_answer_vol_t **out, char *detail, size_t n);

void td_answer_free(td_answer_vol_t *v);

/* Capacity of the volume in bytes: a multiple of 512. */
uint64_t td_answer_bytes(const td_answer_vol_t *v);

/* RAM held by the rendered text of this volume, bytes (the figure TD_ANSWER_RENDER_MAX limits). */
size_t td_answer_render_bytes(const td_answer_vol_t *v);

/* Fill buf with the volume's bytes [offset, offset + len). Bytes past the volume's content read as zero. Returns
 * 0, or -1 when the source failed for a copied file (the caller reports a medium error). */
int td_answer_read(td_answer_vol_t *v, uint64_t offset, uint8_t *buf, uint32_t len);

#ifdef __cplusplus
}
#endif
