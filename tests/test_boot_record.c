/* The power-on image record (main/boot_record.c) over a fake store with nvs_get_str's length rules. Host only. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "boot_record.h"

static struct {
    char value[64];
    bool present;
    unsigned writes;
    esp_err_t fail_get, fail_set;
} st;

static esp_err_t get(void *ctx, char *out, size_t *len)
{
    (void)ctx;
    if (st.fail_get) { return st.fail_get; }
    if (!st.present) { return ESP_ERR_NOT_FOUND; }
    size_t need = strlen(st.value) + 1;  /* NVS counts the terminating NUL */
    if (need > *len) { *len = need; return ESP_ERR_INVALID_SIZE; }
    memcpy(out, st.value, need);
    *len = need;
    return ESP_OK;
}
static esp_err_t set(void *ctx, const char *value)
{
    (void)ctx;
    if (st.fail_set) { return st.fail_set; }
    strcpy(st.value, value);
    st.present = true;
    st.writes++;
    return ESP_OK;
}
static esp_err_t erase(void *ctx)
{
    (void)ctx;
    if (st.fail_set) { return st.fail_set; }
    st.present = false;
    st.writes++;
    return ESP_OK;
}
static const boot_store_t store = {get, set, erase, NULL};

int main(void)
{
    boot_record_t r;
    assert(boot_record_load(&store, &r) == ESP_OK && r.known && !r.id[0]);  /* nothing remembered */

    assert(boot_record_save(&store, &r, "debian 13 cd1.iso") == ESP_OK && st.writes == 1);
    assert(boot_record_load(&store, &r) == ESP_OK && !strcmp(r.id, "debian 13 cd1.iso"));
    assert(boot_record_save(&store, &r, "debian 13 cd1.iso") == ESP_OK && st.writes == 1);  /* unchanged: no write */
    puts("PASS boot record: remember, read back, an unchanged id costs no flash write");

    char longest[BOOT_ID_MAX], too_long[BOOT_ID_MAX + 1];
    memset(longest, 'x', BOOT_ID_MAX - 1); longest[BOOT_ID_MAX - 1] = 0;  /* 47 bytes, the longest image id */
    memset(too_long, 'x', BOOT_ID_MAX); too_long[BOOT_ID_MAX] = 0;
    assert(boot_record_save(&store, &r, longest) == ESP_OK);
    boot_record_t back;
    assert(boot_record_load(&store, &back) == ESP_OK && !strcmp(back.id, longest));  /* was lost before */
    unsigned writes = st.writes;
    assert(boot_record_save(&store, &r, too_long) == ESP_ERR_INVALID_SIZE && st.writes == writes);
    strcpy(st.value, too_long);  /* a value no image id can be: not used, and said so */
    assert(boot_record_load(&store, &back) == ESP_ERR_INVALID_SIZE && !back.known && !back.id[0]);
    puts("PASS boot record: a 47-byte id survives power-off; a longer one is refused or reported");

    st.value[0] = 'a'; st.value[1] = 0;
    assert(boot_record_load(&store, &r) == ESP_OK && !strcmp(r.id, "a"));
    assert(boot_record_save(&store, &r, NULL) == ESP_OK && !st.present);  /* forget */
    assert(boot_record_load(&store, &r) == ESP_OK && r.known && !r.id[0]);
    writes = st.writes;
    assert(boot_record_save(&store, &r, "") == ESP_OK && st.writes == writes);
    puts("PASS boot record: forget, and forgetting twice writes once");

    /* A failed read leaves the record unknown: the next save writes even if it looks unchanged. */
    st.present = true; strcpy(st.value, "old.iso");
    st.fail_get = 0x1101;  /* any NVS error */
    assert(boot_record_load(&store, &r) == 0x1101 && !r.known && !r.id[0]);
    st.fail_get = 0;
    writes = st.writes;
    assert(boot_record_save(&store, &r, "") == ESP_OK && st.writes == writes + 1 && !st.present);
    /* A failed write keeps the record as it was. */
    assert(boot_record_save(&store, &r, "a.iso") == ESP_OK);
    st.fail_set = 0x1102;
    assert(boot_record_save(&store, &r, "b.iso") == 0x1102 && !strcmp(r.id, "a.iso") && !strcmp(st.value, "a.iso"));
    st.fail_set = 0;
    puts("PASS boot record: read and write failures never leave the record and the store disagreeing");
    return 0;
}
