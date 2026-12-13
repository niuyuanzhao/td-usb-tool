/* The image LUN 0 presents at power-on, remembered in NVS. Pure C over a three-call key/value interface so the
 * rules are host-tested; main/profiles.c binds it to the "tdongle"/"boot_image" NVS string. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define BOOT_ID_MAX 48  /* = TD_IMAGE_ID_MAX: an image id of up to 47 bytes */

typedef struct {
    /* nvs_get_str semantics: *len is the buffer size in, the stored length including the NUL out. Returns
     * ESP_ERR_NOT_FOUND when nothing is stored, ESP_ERR_INVALID_SIZE when the value does not fit. */
    esp_err_t (*get)(void *ctx, char *out, size_t *len);
    esp_err_t (*set)(void *ctx, const char *value);  /* store and commit */
    esp_err_t (*erase)(void *ctx);                   /* remove and commit; nothing stored is not an error */
    void *ctx;
} boot_store_t;

typedef struct {
    char id[BOOT_ID_MAX];  /* "" = nothing remembered: power-on presents the built-in disk */
    bool known;            /* id matches the store (false after a failed read: the next save always writes) */
} boot_record_t;

/* Read the record. On an error r->id is "" and r->known false. */
esp_err_t boot_record_load(const boot_store_t *s, boot_record_t *r);

/* Remember id (NULL or "" forgets). Writes only when the value changes, so repeated mounts of the same image
 * cost no flash; r is updated only when the store accepted the change. */
esp_err_t boot_record_save(const boot_store_t *s, boot_record_t *r, const char *id);
