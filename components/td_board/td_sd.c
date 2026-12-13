#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/sdmmc_host.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/sdmmc_ll.h"
#include "sd_protocol_defs.h"
#include "sdmmc_cmd.h"

#include "td_board.h"
#include "td_sd.h"

/* Timeouts, all in milliseconds:
 * - SD_PROBE_TIMEOUT_MS: empty-socket presence check (CMD0/CMD55 at 400 kHz).
 * - SD_INIT_TIMEOUT_MS: host.command_timeout_ms during sdmmc_card_init() only.
 *   Each card init command is bounded by it; ESP-IDF's own ACMD41 and
 *   ready-wait loops are not (see td_sd.h, td_sd_recover).
 * - After init, host.command_timeout_ms = 0 so ESP-IDF's per-command defaults
 *   apply (1000 for reads/normal commands, 5000 for writes). The old fixed 100
 *   overrode both and broke real microSD GC pauses and writes.
 * - SD_DATA_TIMEOUT_MS: hardware TMOUT.DATA after init. ESP-IDF hardcodes 100 ms
 *   in sdmmc_host_set_data_timeout(); the driver never switches slots here, so
 *   that value is not reapplied. 500 ms at 20 MHz = 10,000,000 cycles, under the
 *   24-bit field maximum (16,777,215). */
#define SD_PROBE_TIMEOUT_MS      100U
#define SD_INIT_TIMEOUT_MS       500U
#define SD_STOP_TIMEOUT_MS       250U
#define SD_STATUS_TIMEOUT_MS     100U
#define SD_STATUS_POLL_BUDGET_MS 250U
#define SD_DATA_TIMEOUT_MS       500U
#define SD_RECOVER_SETTLE_MS     10U
#define SD_BOUNCE_BYTES          4096U
#define SD_BOUNCE_SECTORS        (SD_BOUNCE_BYTES / 512U)

/* SD Physical Layer Specification Table 4-42 CURRENT_STATE values that need
 * CMD12 (STOP_TRANSMISSION) to return to TRAN (4). PRG (7) completes on its
 * own and is waited out via bounded CMD13 polling. */
#define SD_STATE_DATA            5U
#define SD_STATE_RCV             6U

struct td_sd {
    sdmmc_card_t card;
    TaskHandle_t owner;
    bool active;
    bool host_up;
    bool slot_up;
};

/* One owner covers probe and filesystem sessions. Never hold this spinlock
 * across card commands; other callers fail rather than waiting on an SD task. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_busy;
static struct td_sd s_sd;

static bool session_enter(void)
{
    bool enter;
    portENTER_CRITICAL(&s_lock);
    enter = !s_busy;
    if (enter) {
        s_busy = true;
    }
    portEXIT_CRITICAL(&s_lock);
    return enter;
}

static void session_leave(void)
{
    portENTER_CRITICAL(&s_lock);
    s_busy = false;
    portEXIT_CRITICAL(&s_lock);
}

static bool session_valid(const td_sd_t *sd)
{
    return sd == &s_sd && sd->active &&
           sd->owner == xTaskGetCurrentTaskHandle();
}

static void set_detail(char *detail, size_t n, const char *where, esp_err_t err)
{
    if (n) {
        snprintf(detail, n, "%s: %s", where, esp_err_to_name(err));
    }
}

static void sd_fill_configs(sdmmc_host_t *host, sdmmc_slot_config_t *slot)
{
    *host = (sdmmc_host_t)SDMMC_HOST_DEFAULT();
    *slot = (sdmmc_slot_config_t)SDMMC_SLOT_CONFIG_DEFAULT();

    host->flags = SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_4BIT |
                  SDMMC_HOST_FLAG_DEINIT_ARG;
    host->max_freq_khz = SDMMC_FREQ_DEFAULT;
    host->command_timeout_ms = SD_INIT_TIMEOUT_MS;

    slot->clk = GPIO_NUM_12;
    slot->cmd = GPIO_NUM_16;
    slot->d0 = GPIO_NUM_14;
    slot->d1 = GPIO_NUM_17;
    slot->d2 = GPIO_NUM_21;
    slot->d3 = GPIO_NUM_18;
    slot->width = 4;
    slot->flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    /* gpio_cd/wp remain NC. Real board pullups are still required. */
}

static void sd_configure_data_timeout(const sdmmc_card_t *card)
{
    uint32_t freq_khz = card->real_freq_khz > 0
                            ? (uint32_t)card->real_freq_khz
                            : SDMMC_FREQ_DEFAULT;
    uint64_t cycles = (uint64_t)SD_DATA_TIMEOUT_MS * freq_khz;
    if (cycles > 0xFFFFFFULL) {
        cycles = 0xFFFFFFULL;
    }
    sdmmc_ll_set_data_timeout(SDMMC_LL_GET_HW(0), (uint32_t)cycles);
}

static esp_err_t sd_validate_card(const sdmmc_card_t *card)
{
    if (!card->is_mem || card->is_mmc ||
        card->csd.capacity <= 0 || card->csd.sector_size != 512 ||
        card->log_bus_width != 2 || card->ssr.cur_bus_width == 0) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static bool sd_same_card(const sdmmc_card_t *a, const sdmmc_card_t *b)
{
    return a->csd.capacity == b->csd.capacity &&
           a->csd.sector_size == b->csd.sector_size &&
           (a->ocr & SD_OCR_SDHC_CAP) == (b->ocr & SD_OCR_SDHC_CAP) &&
           a->cid.mfg_id == b->cid.mfg_id &&
           a->cid.oem_id == b->cid.oem_id &&
           a->cid.serial == b->cid.serial &&
           a->cid.date == b->cid.date &&
           a->cid.revision == b->cid.revision &&
           memcmp(a->cid.name, b->cid.name, sizeof(a->cid.name)) == 0;
}

/* No CD switch is wired. CMD55 at 400 kHz bounds an empty-socket probe before
 * IDF OCR negotiation. CMD0/CMD55 affect only volatile protocol state. */
static esp_err_t sd_presence(int slot)
{
    sdmmc_command_t idle = {
        .opcode = MMC_GO_IDLE_STATE,
        .flags = SCF_CMD_BC | SCF_RSP_R0,
        .timeout_ms = SD_PROBE_TIMEOUT_MS,
    };
    sdmmc_command_t app = {
        .opcode = MMC_APP_CMD,
        .flags = SCF_CMD_AC | SCF_RSP_R1,
        .timeout_ms = SD_PROBE_TIMEOUT_MS,
    };
    esp_err_t err = sdmmc_host_do_transaction(slot, &idle);
    if (err == ESP_OK) {
        err = idle.error;
    }
    if (err != ESP_OK) {
        return err;
    }
    TickType_t ticks = pdMS_TO_TICKS(20);
    vTaskDelay(ticks ? ticks : 1);
    err = sdmmc_host_do_transaction(slot, &app);
    if (err == ESP_OK) {
        err = app.error;
    }
    if (err == ESP_OK && !(MMC_R1(app.response) & MMC_R1_APP_CMD)) {
        err = ESP_ERR_NOT_SUPPORTED;
    }
    if (err == ESP_OK) {
        /* Clear the card's APP_CMD latch before sdmmc_card_init() sends CMD52. */
        sdmmc_command_t reset = {
            .opcode = MMC_GO_IDLE_STATE,
            .flags = SCF_CMD_BC | SCF_RSP_R0,
            .timeout_ms = SD_PROBE_TIMEOUT_MS,
        };
        err = sdmmc_host_do_transaction(slot, &reset);
        if (err == ESP_OK) {
            err = reset.error;
        }
    }
    return err;
}

/* Issue CMD13 (SEND_STATUS) with an explicit bounded timeout. */
static esp_err_t sd_send_status(const sdmmc_card_t *card, uint32_t *status_out)
{
    sdmmc_command_t cmd = {
        .opcode = MMC_SEND_STATUS,
        .arg = MMC_ARG_RCA(card->rca),
        .flags = SCF_CMD_AC | SCF_RSP_R1,
        .timeout_ms = SD_STATUS_TIMEOUT_MS,
    };
    esp_err_t err = sdmmc_host_do_transaction(card->host.slot, &cmd);
    if (err == ESP_OK) {
        err = cmd.error;
    }
    if (err == ESP_OK && status_out) {
        *status_out = MMC_R1(cmd.response);
    }
    return err;
}

/* Issue CMD12 (STOP_TRANSMISSION, R1b) with a bounded timeout to return a card
 * stuck in DATA/RCV/PRG state back to TRAN after a failed or aborted transfer. */
static esp_err_t sd_send_stop(const sdmmc_card_t *card)
{
    sdmmc_command_t stop = {
        .opcode = MMC_STOP_TRANSMISSION,
        .arg = 0,
        .flags = SCF_CMD_AC | SCF_RSP_R1B | SCF_WAIT_BUSY,
        .timeout_ms = SD_STOP_TIMEOUT_MS,
    };
    esp_err_t err = sdmmc_host_do_transaction(card->host.slot, &stop);
    if (err == ESP_OK) {
        err = stop.error;
    }
    return err;
}

/* Reset the SDMMC peripheral FIFO and wait for any pending DMA/FIFO reset
 * to finish. ESP-IDF's handle_event() calls sdmmc_host_dma_stop() on software
 * timeout without resetting the FIFO or waiting for dma_reset to self-clear. */
static void sd_reset_fifo(void)
{
    sdmmc_dev_t *hw = SDMMC_LL_GET_HW(0);
    sdmmc_ll_reset_fifo(hw);
    int64_t start = esp_timer_get_time();
    int64_t spin_until = start + 100LL;
    int64_t deadline = start + 5000LL;
    while (!sdmmc_ll_is_fifo_reset_done(hw) || !sdmmc_ll_is_dma_reset_done(hw)) {
        int64_t now = esp_timer_get_time();
        if (now >= deadline) {
            break;
        }
        if (now >= spin_until) {
            vTaskDelay(1);
        }
    }
}

static bool sd_buf_dma_ready(const void *buf, size_t len)
{
    if (!buf || !len || ((uintptr_t)buf & 3U) != 0) {
        return false;
    }
    uintptr_t start = (uintptr_t)buf;
    uintptr_t end = start + (len - 1U);
    if (end < start) {
        return false;
    }
    return esp_ptr_dma_capable((const void *)start) &&
           esp_ptr_dma_capable((const void *)end);
}

static uint8_t *sd_alloc_bounce(size_t count, size_t *chunk_sectors_out)
{
    size_t chunk = (count < SD_BOUNCE_SECTORS) ? count : SD_BOUNCE_SECTORS;
    uint8_t *buf = heap_caps_malloc(chunk * 512U,
                                    MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf && chunk > 1U) {
        chunk = 1U;
        buf = heap_caps_malloc(512U, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    }
    *chunk_sectors_out = chunk;
    return buf;
}

/* Recover card protocol state after a failed read/write transaction.
 * ESP-IDF's sdmmc_read_sectors_dma() / sdmmc_write_sectors_dma() stop DMA on
 * timeout or data error without issuing CMD12, which can leave the card in
 * DATA/RCV state after a multi-block CMD18/CMD25 transfer. Send CMD12 when
 * needed and poll CMD13 (bounded) until the card is back in TRAN and ready. */
static void sd_recover_after_io_error(const sdmmc_card_t *card, esp_err_t io_err,
                                      bool multi_block)
{
    bool is_bus_err = (io_err == ESP_ERR_TIMEOUT ||
                       io_err == ESP_ERR_INVALID_CRC ||
                       io_err == ESP_ERR_INVALID_RESPONSE ||
                       io_err == ESP_FAIL);
    if (!is_bus_err) {
        return;
    }

    uint32_t status = 0;
    bool sent_stop = false;

    /* On a timeout, reset the FIFO first (IDF's handle_event() stops DMA on
     * software timeout without resetting the FIFO) so the DW-MMC CIU is not
     * draining stale FIFO data during CMD12. For multi-block timeouts, issue
     * CMD12 immediately: in DW-MMC hardware CMD12 sets stop_abort_cmd=1 and
     * wait_complete=0, aborting a stalled CIU data FSM without blocking on
     * CMD13's wait_complete=1. */
    if (io_err == ESP_ERR_TIMEOUT) {
        sd_reset_fifo();
        if (multi_block) {
            (void)sd_send_stop(card);
            sent_stop = true;
        }
    }

    int64_t deadline = esp_timer_get_time() +
                       (int64_t)SD_STATUS_POLL_BUDGET_MS * 1000LL;
    unsigned cmd13_fails = 0;
    unsigned cmd12_retries = 0;
    for (;;) {
        esp_err_t st_err = sd_send_status(card, &status);
        if (st_err == ESP_OK) {
            cmd13_fails = 0;
            uint32_t state = MMC_R1_CURRENT_STATE_STATUS(status);
            if (state == MMC_R1_CURRENT_STATE_TRAN &&
                (status & MMC_R1_READY_FOR_DATA)) {
                return;
            }
            if ((state == SD_STATE_DATA || state == SD_STATE_RCV) &&
                cmd12_retries < 2U) {
                sd_reset_fifo();
                (void)sd_send_stop(card);
                sent_stop = true;
                cmd12_retries++;
            }
        } else {
            if (!sent_stop && cmd12_retries < 2U) {
                sd_reset_fifo();
                (void)sd_send_stop(card);
                sent_stop = true;
                cmd12_retries++;
            }
            if (++cmd13_fails >= 3U) {
                return;
            }
        }
        if (esp_timer_get_time() >= deadline) {
            return;
        }
        TickType_t d = pdMS_TO_TICKS(2);
        vTaskDelay(d ? d : 1);
    }
}

/* Tear down the SDMMC slot and host. Prefer sdmmc_host_deinit_slot() when the
 * slot was initialized so IDF's num_of_init_slots and active_slot_num are
 * properly reset; fall back to sdmmc_host_deinit() only when host_init
 * succeeded but init_slot failed. */
static esp_err_t sd_teardown(bool *host_up, bool *slot_up)
{
    esp_err_t err = ESP_OK;
    if (*slot_up) {
        *slot_up = false;
        *host_up = false;
        err = sdmmc_host_deinit_slot(SDMMC_HOST_SLOT_1);
    } else if (*host_up) {
        *host_up = false;
        err = sdmmc_host_deinit();
    }
    return err;
}

/* Bring up host + slot + card into out_card, with runtime timeouts configured.
 * Caller handles teardown on failure using *host_owned_out and *slot_owned_out. */
static esp_err_t sd_bring_up(sdmmc_card_t *out_card, const char **where_out,
                             bool *host_owned_out, bool *slot_owned_out)
{
    sdmmc_host_t host;
    sdmmc_slot_config_t slot;
    esp_err_t err;

    sd_fill_configs(&host, &slot);

    *where_out = "SD host";
    err = sdmmc_host_init();
    if (err != ESP_OK) {
        return err;
    }
    *host_owned_out = true;

    *where_out = "SD slot";
    err = sdmmc_host_init_slot(host.slot, &slot);
    if (err != ESP_OK) {
        return err;
    }
    *slot_owned_out = true;

    *where_out = "SD no response or unsupported";
    err = sd_presence(host.slot);
    if (err != ESP_OK) {
        return err;
    }

    *where_out = "SD init";
    err = sdmmc_card_init(&host, out_card);
    if (err != ESP_OK) {
        return err;
    }

    err = sd_validate_card(out_card);
    if (err != ESP_OK) {
        *where_out = "SD 4-bit/512-byte card required";
        return err;
    }

    /* Switch from bounded init timeout to ESP-IDF's per-command defaults
     * (1000 ms for reads/normal commands, 5000 ms for writes) and widen
     * hardware TMOUT.DATA from IDF's hardcoded 100 ms to SD_DATA_TIMEOUT_MS. */
    out_card->host.command_timeout_ms = 0;
    sd_configure_data_timeout(out_card);
    return ESP_OK;
}

esp_err_t td_sd_open(td_sd_t **out, char *detail, size_t n)
{
    sdmmc_host_state_t state;
    const char *where = "SD host";
    bool host_owned = false;
    bool slot_owned = false;
    esp_err_t err;

    if (out) {
        *out = NULL;
    }
    if (!out || (n && !detail)) {
        if (detail && n) {
            set_detail(detail, n, "SD arguments", ESP_ERR_INVALID_ARG);
        }
        return ESP_ERR_INVALID_ARG;
    }
    if (n) {
        detail[0] = '\0';
    }
    if (!session_enter()) {
        set_detail(detail, n, "SD busy", ESP_ERR_INVALID_STATE);
        return ESP_ERR_INVALID_STATE;
    }
    memset(&s_sd, 0, sizeof(s_sd));
    err = sdmmc_host_get_state(&state);
    if (err != ESP_OK) {
        goto fail;
    }
    if (state.host_initialized) {
        /* Never deinitialize a host owned by another component. */
        err = ESP_ERR_INVALID_STATE;
        where = "SD host already owned";
        goto fail;
    }

    err = sd_bring_up(&s_sd.card, &where, &host_owned, &slot_owned);
    if (err != ESP_OK) {
        goto fail;
    }

    s_sd.owner = xTaskGetCurrentTaskHandle();
    s_sd.active = true;
    s_sd.host_up = true;
    s_sd.slot_up = true;
    *out = &s_sd;
    return ESP_OK;

fail:
    /* No ALLOC_ALIGNED_BUF was requested, so no retained DMA allocation. */
    (void)sd_teardown(&host_owned, &slot_owned);
    memset(&s_sd, 0, sizeof(s_sd));
    set_detail(detail, n, where, err);
    session_leave();
    return err;
}

esp_err_t td_sd_recover(td_sd_t *sd)
{
    sdmmc_card_t new_card;
    const char *where = "SD recover";
    bool host_owned = false;
    bool slot_owned = false;
    esp_err_t err;

    if (!session_valid(sd)) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Tear down the existing host/slot cleanly (tolerating a prior failed
     * recovery that already left the host deinitialized). */
    (void)sd_teardown(&sd->host_up, &sd->slot_up);

    TickType_t settle = pdMS_TO_TICKS(SD_RECOVER_SETTLE_MS);
    vTaskDelay(settle ? settle : 1);

    memset(&new_card, 0, sizeof(new_card));
    err = sd_bring_up(&new_card, &where, &host_owned, &slot_owned);
    if (err != ESP_OK) {
        (void)sd_teardown(&host_owned, &slot_owned);
        return err;
    }

    /* Refuse silent media swap: extent maps and FatFs state belong to the
     * originally opened card. */
    if (!sd_same_card(&sd->card, &new_card)) {
        (void)sd_teardown(&host_owned, &slot_owned);
        return ESP_ERR_INVALID_STATE;
    }

    sd->card = new_card;
    sd->host_up = true;
    sd->slot_up = true;
    return ESP_OK;
}

bool td_sd_is_up(const td_sd_t *sd)
{
    return session_valid(sd) && sd->host_up;
}

uint64_t td_sd_sector_count(const td_sd_t *sd)
{
    return session_valid(sd) ? (uint64_t)sd->card.csd.capacity : 0;
}

esp_err_t td_sd_cardread(td_sd_t *sd, uint64_t sector, void *dst, size_t count)
{
    uint64_t capacity;
    esp_err_t err;

    if (!session_valid(sd) || !sd->host_up) {
        return ESP_ERR_INVALID_STATE;
    }
    capacity = td_sd_sector_count(sd);
    if (!dst || !count || sector >= capacity || count > capacity - sector ||
        sector > SIZE_MAX || count > SIZE_MAX / 512U) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Fast path: word-aligned internal DMA RAM goes straight to DMA.
     * IDF 5.5 checks pointer alignment but not DMA accessibility in its fast
     * path, so anything outside internal DMA RAM (or unaligned) bounces
     * through a bounded 4 KiB internal DMA buffer. */
    if (sd_buf_dma_ready(dst, count * 512U)) {
        err = sdmmc_read_sectors(&sd->card, dst, (size_t)sector, count);
        if (err != ESP_OK) {
            sd_recover_after_io_error(&sd->card, err, count > 1U);
        }
        return err;
    }

    size_t chunk_sectors = 0;
    uint8_t *bounce = sd_alloc_bounce(count, &chunk_sectors);
    if (!bounce) {
        return ESP_ERR_NO_MEM;
    }
    err = ESP_OK;
    uint8_t *out = (uint8_t *)dst;
    for (size_t at = 0; at < count; at += chunk_sectors) {
        size_t sectors = (count - at < chunk_sectors)
                             ? (count - at)
                             : chunk_sectors;
        err = sdmmc_read_sectors(&sd->card, bounce, (size_t)sector + at, sectors);
        if (err != ESP_OK) {
            sd_recover_after_io_error(&sd->card, err, sectors > 1U);
            break;
        }
        memcpy(out + at * 512U, bounce, sectors * 512U);
    }
    heap_caps_free(bounce);
    return err;
}

esp_err_t td_sd_close(td_sd_t *sd)
{
    esp_err_t err;

    if (!session_valid(sd)) {
        return ESP_ERR_INVALID_STATE;
    }
    sd->active = false;
    err = sd_teardown(&sd->host_up, &sd->slot_up);
    memset(&s_sd, 0, sizeof(s_sd));
    session_leave();
    return err;
}

esp_err_t td_board_sd_probe(uint64_t *bytes, char *detail, size_t n)
{
    td_sd_t *sd = NULL;
    esp_err_t err;
    if (bytes) {
        *bytes = 0;
    }
    if (!bytes || (n && !detail)) {
        if (detail && n) {
            set_detail(detail, n, "SD arguments", ESP_ERR_INVALID_ARG);
        }
        return ESP_ERR_INVALID_ARG;
    }
    err = td_sd_open(&sd, detail, n);
    if (err != ESP_OK) {
        return err;
    }
    *bytes = td_sd_sector_count(sd) * UINT64_C(512);
    if (n) {
        char name[sizeof(sd->card.cid.name) + 1];
        size_t i;
        for (i = 0; i < sizeof(sd->card.cid.name) && sd->card.cid.name[i]; ++i) {
            unsigned char ch = (unsigned char)sd->card.cid.name[i];
            name[i] = (ch >= 0x20 && ch <= 0x7e) ? (char)ch : '?';
        }
        name[i] = '\0';
        snprintf(detail, n, "%s %.8s 4-bit %d kHz RO",
                 (sd->card.ocr & SD_OCR_SDHC_CAP) ? "SDHC/XC" : "SDSC",
                 name, sd->card.real_freq_khz);
    }
    err = td_sd_close(sd);
    if (err != ESP_OK) {
        *bytes = 0;
        set_detail(detail, n, "SD deinit", err);
    }
    return err;
}

#if !defined(TD_RECOVERY_ONLY) || defined(TD_PROFILE_SEED)
esp_err_t td_sd_cardwrite(td_sd_t *sd, uint64_t sector, const void *src, size_t count)
{
    uint64_t capacity;
    esp_err_t err;

    if (!session_valid(sd) || !sd->host_up) {
        return ESP_ERR_INVALID_STATE;
    }
    capacity = td_sd_sector_count(sd);
    if (!src || !count || sector >= capacity || count > capacity - sector ||
        sector > SIZE_MAX || count > SIZE_MAX / 512U) {
        return ESP_ERR_INVALID_ARG;
    }
    /* IDF 5.5 checks pointer alignment, not DMA accessibility, in its fast path: a flash pointer (the seed
     * blobs) would be handed to the DMA engine and write zeros. Internal DMA RAM, word aligned (TinyUSB's
     * endpoint buffer for streamed images), goes straight to the card; anything else is copied through
     * internal DMA RAM in bounded 4 KiB chunks. */
    if (sd_buf_dma_ready(src, count * 512U)) {
        err = sdmmc_write_sectors(&sd->card, src, (size_t)sector, count);
        if (err != ESP_OK) {
            sd_recover_after_io_error(&sd->card, err, count > 1U);
        }
        return err;
    }
    size_t chunk_sectors = 0;
    uint8_t *bounce = sd_alloc_bounce(count, &chunk_sectors);
    if (!bounce) {
        return ESP_ERR_NO_MEM;
    }
    err = ESP_OK;
    const uint8_t *data = (const uint8_t *)src;
    for (size_t at = 0; at < count; at += chunk_sectors) {
        size_t sectors = (count - at < chunk_sectors)
                             ? (count - at)
                             : chunk_sectors;
        memcpy(bounce, data + at * 512U, sectors * 512U);
        err = sdmmc_write_sectors(&sd->card, bounce, (size_t)sector + at, sectors);
        if (err != ESP_OK) {
            sd_recover_after_io_error(&sd->card, err, sectors > 1U);
            break;
        }
    }
    heap_caps_free(bounce);
    return err;
}
#endif

#ifdef TD_PROFILE_SEED
esp_err_t td_sd_seedwrite(td_sd_t *sd, uint64_t sector, const void *src, size_t count)
{
    return td_sd_cardwrite(sd, sector, src, count);
}
#endif
