#include "boot_record.h"
#include <string.h>

esp_err_t boot_record_load(const boot_store_t *s, boot_record_t *r)
{
    size_t len = sizeof(r->id);
    memset(r, 0, sizeof(*r));
    esp_err_t err = s->get(s->ctx, r->id, &len);
    if (err == ESP_ERR_NOT_FOUND) {
        r->id[0] = 0;
        r->known = true;
        return ESP_OK;
    }
    if (err != ESP_OK || len == 0 || len > sizeof(r->id) || r->id[len - 1] != 0) {
        memset(r, 0, sizeof(*r));
        return err != ESP_OK ? err : ESP_ERR_INVALID_SIZE;
    }
    r->known = true;
    return ESP_OK;
}

esp_err_t boot_record_save(const boot_store_t *s, boot_record_t *r, const char *id)
{
    if (!id) { id = ""; }
    size_t len = strlen(id);
    if (len >= sizeof(r->id)) { return ESP_ERR_INVALID_SIZE; }
    if (r->known && !strcmp(r->id, id)) { return ESP_OK; }
    esp_err_t err = len ? s->set(s->ctx, id) : s->erase(s->ctx);
    if (err != ESP_OK) { return err; }
    memcpy(r->id, id, len + 1);
    r->known = true;
    return ESP_OK;
}
