/*
 * ST7735 power/gamma table adapted from Xinyuan-LilyGO/T-Dongle-S3,
 * commit 03d51691e70271aeb988d0d1d930650595176736,
 * examples/lcd/bsp_lcd/esp_lcd_st7735.c and esp_lcd_st7735.h.
 * https://raw.githubusercontent.com/Xinyuan-LilyGO/T-Dongle-S3/03d51691e70271aeb988d0d1d930650595176736/examples/lcd/bsp_lcd/esp_lcd_st7735.c
 * https://raw.githubusercontent.com/Xinyuan-LilyGO/T-Dongle-S3/03d51691e70271aeb988d0d1d930650595176736/LICENSE
 * Copyright (c) 2022 Xinyuan-LilyGO. SPDX-License-Identifier: MIT
 * See LICENSE.lilygo, copied from that commit's root LICENSE.
 *
 * Direct synchronous ESP-IDF 5.5 SPI adapter: no esp_lcd, LVGL, or framebuffer.
 * Correct reset/sleep-out delays and no dummy arguments on zero-argument cmds.
 */
#include <stdbool.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "td_board.h"
#include "td_font.h"
#include "td_st7735.h"

#define LCD_WIDTH 160
#define LCD_HEIGHT 80
#define LCD_X_GAP 1
#define LCD_Y_GAP 26
#define LCD_MOSI GPIO_NUM_3
#define LCD_CLK GPIO_NUM_5
#define LCD_CS GPIO_NUM_4
#define LCD_DC GPIO_NUM_2
#define LCD_RST GPIO_NUM_1
#define LCD_BL GPIO_NUM_38

#define LCD_CASET 0x2a
#define LCD_RASET 0x2b
#define LCD_RAMWR 0x2c

/* MADCTL = BGR (0x08), swap XY (0x20), mirror(false,true) (0x80). */
#define LCD_MADCTL 0xa8

_Static_assert(TD_BOARD_COLUMNS * 5 == LCD_WIDTH, "font columns must fit LCD");
_Static_assert(TD_BOARD_ROWS * 8 == LCD_HEIGHT, "font rows must fit LCD");

typedef struct {
    uint8_t cmd;
    uint8_t count;
    uint16_t delay_ms;
    uint8_t data[16];
} lcd_init_t;

static const lcd_init_t s_init[] = {
    {0x01, 0, 150, {0}},                       /* SWRESET */
    {0x11, 0, 120, {0}},                       /* SLPOUT */
    {0xb1, 3, 0, {0x05, 0x3a, 0x3a}},
    {0xb2, 3, 0, {0x05, 0x3a, 0x3a}},
    {0xb3, 6, 0, {0x05, 0x3a, 0x3a, 0x05, 0x3a, 0x3a}},
    {0xb4, 1, 0, {0x03}},
    {0xc0, 3, 0, {0x62, 0x02, 0x04}},
    {0xc1, 1, 0, {0xc0}},
    {0xc2, 2, 0, {0x0d, 0x00}},
    {0xc3, 2, 0, {0x8d, 0x6a}},
    {0xc4, 2, 0, {0x8d, 0xee}},
    {0xc5, 1, 0, {0x0e}},
    {0x21, 0, 0, {0}},                         /* INVON */
    {0x3a, 1, 0, {0x05}},                      /* RGB565 */
    {0x36, 1, 0, {LCD_MADCTL}},
    {0xe0, 16, 0, {0x10, 0x0e, 0x02, 0x03, 0x0e, 0x07, 0x02, 0x07,
                    0x0a, 0x12, 0x27, 0x37, 0x00, 0x0d, 0x0e, 0x10}},
    {0xe1, 16, 0, {0x10, 0x0e, 0x03, 0x03, 0x0f, 0x06, 0x02, 0x08,
                    0x0a, 0x13, 0x26, 0x36, 0x00, 0x0d, 0x0e, 0x10}},
    {0x13, 0, 10, {0}},                        /* NORON */
    {0x29, 0, 100, {0}},                       /* DISPON */
};

static spi_device_handle_t s_spi;
static bool s_bus_owned;
static bool s_ready;
/* Internal DMA-capable RAM. Returned to the CPU after every sync transaction. */
static DMA_ATTR uint8_t s_line[LCD_WIDTH * 2];
/* Row-level dirty cache: skip SPI traffic when a row's text and color are unchanged. */
static char s_row_text[TD_BOARD_ROWS][TD_BOARD_COLUMNS + 1];
static uint16_t s_row_fg[TD_BOARD_ROWS];
static bool s_row_valid[TD_BOARD_ROWS];

static void row_cache_clear(void)
{
    memset(s_row_valid, 0, sizeof(s_row_valid));
    memset(s_row_fg, 0, sizeof(s_row_fg));
    memset(s_row_text, 0, sizeof(s_row_text));
}

static void delay_ms(unsigned ms)
{
    TickType_t ticks = pdMS_TO_TICKS(ms);
    vTaskDelay(ticks ? ticks : 1);
}

static esp_err_t lcd_tx(bool data, const void *bytes, size_t count)
{
    spi_transaction_t tx = {0};
    esp_err_t err;

    if (!count) {
        return ESP_OK;
    }
    err = gpio_set_level(LCD_DC, data ? 1 : 0);
    if (err != ESP_OK) {
        return err;
    }
    tx.length = count * 8;
    if (count <= sizeof(tx.tx_data)) {
        tx.flags = SPI_TRANS_USE_TXDATA;
        memcpy(tx.tx_data, bytes, count);
    } else {
        tx.tx_buffer = bytes;
    }
    /* No queued or outstanding transactions; bytes may be reused on return. */
    return spi_device_polling_transmit(s_spi, &tx);
}

static esp_err_t lcd_cmd(uint8_t cmd, const void *data, size_t count)
{
    esp_err_t err = lcd_tx(false, &cmd, 1);
    return err == ESP_OK ? lcd_tx(true, data, count) : err;
}

/* Set a full-width GRAM write window [y_start..y_end] and issue RAMWR so
 * subsequent lcd_tx(true, ...) calls stream scanlines sequentially. */
static esp_err_t lcd_begin_window(int y_start, int y_end)
{
    uint16_t x0 = LCD_X_GAP;
    uint16_t x1 = LCD_X_GAP + LCD_WIDTH - 1;
    uint16_t y0 = LCD_Y_GAP + y_start;
    uint16_t y1 = LCD_Y_GAP + y_end;
    uint8_t xs[] = {x0 >> 8, x0 & 0xff, x1 >> 8, x1 & 0xff};
    uint8_t ys[] = {y0 >> 8, y0 & 0xff, y1 >> 8, y1 & 0xff};
    uint8_t ramwr = LCD_RAMWR;
    esp_err_t err = lcd_cmd(LCD_CASET, xs, sizeof(xs));
    if (err == ESP_OK) {
        err = lcd_cmd(LCD_RASET, ys, sizeof(ys));
    }
    if (err == ESP_OK) {
        err = lcd_tx(false, &ramwr, 1);
    }
    return err;
}

static void lcd_cleanup(void)
{
    s_ready = false;
    row_cache_clear();
    gpio_set_level(LCD_BL, 1);
    gpio_set_level(LCD_RST, 0);
    if (s_spi) {
        spi_bus_remove_device(s_spi);
        s_spi = NULL;
    }
    if (s_bus_owned) {
        spi_bus_free(SPI2_HOST);
        s_bus_owned = false;
    }
}

esp_err_t td_st7735_init(void)
{
    esp_err_t err;
    gpio_config_t gpio = {
        .pin_bit_mask = (1ULL << LCD_DC) | (1ULL << LCD_RST) | (1ULL << LCD_BL),
        .mode = GPIO_MODE_OUTPUT,
    };
    spi_bus_config_t bus = {
        .mosi_io_num = LCD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = LCD_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .data4_io_num = -1,
        .data5_io_num = -1,
        .data6_io_num = -1,
        .data7_io_num = -1,
        .max_transfer_sz = sizeof(s_line),
    };
    spi_device_interface_config_t device = {
        .clock_speed_hz = 26 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = LCD_CS,
        .queue_size = 1,
        .flags = SPI_DEVICE_HALFDUPLEX,
    };

    if (s_ready) {
        return ESP_OK;
    }
    row_cache_clear();
    /* BL is active low. Preload its latch before enabling the output. */
    err = gpio_set_level(LCD_BL, 1);
    if (err != ESP_OK) {
        return err;
    }
    err = gpio_config(&gpio);
    if (err != ESP_OK) {
        return err;
    }
    err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        return err;
    }
    s_bus_owned = true;
    err = spi_bus_add_device(SPI2_HOST, &device, &s_spi);
    if (err != ESP_OK) {
        goto fail;
    }
    err = gpio_set_level(LCD_RST, 0);
    if (err != ESP_OK) {
        goto fail;
    }
    delay_ms(10);
    err = gpio_set_level(LCD_RST, 1);
    if (err != ESP_OK) {
        goto fail;
    }
    delay_ms(120);
    for (size_t i = 0; i < sizeof(s_init) / sizeof(s_init[0]); ++i) {
        err = lcd_cmd(s_init[i].cmd, s_init[i].data, s_init[i].count);
        if (err != ESP_OK) {
            goto fail;
        }
        if (s_init[i].delay_ms) {
            delay_ms(s_init[i].delay_ms);
        }
    }
    /* Clear all 80 scanlines in one GRAM window before turning on the backlight. */
    memset(s_line, 0, sizeof(s_line));
    err = lcd_begin_window(0, LCD_HEIGHT - 1);
    if (err != ESP_OK) {
        goto fail;
    }
    for (int y = 0; y < LCD_HEIGHT; ++y) {
        err = lcd_tx(true, s_line, sizeof(s_line));
        if (err != ESP_OK) {
            goto fail;
        }
    }
    err = gpio_set_level(LCD_BL, 0);
    if (err != ESP_OK) {
        goto fail;
    }
    s_ready = true;
    return ESP_OK;

fail:
    lcd_cleanup();
    return err;
}

esp_err_t td_st7735_row(int row, const char *text, uint16_t fg)
{
    const td_font_t *font = &td_font_spleen_5x8;
    const uint8_t *glyphs[TD_BOARD_COLUMNS];
    char norm[TD_BOARD_COLUMNS + 1];
    bool end = text == NULL;
    esp_err_t err;

    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (row < 0 || row >= TD_BOARD_ROWS) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int col = 0; col < TD_BOARD_COLUMNS; ++col) {
        unsigned char ch = ' ';
        if (!end) {
            ch = (unsigned char)text[col];
            if (ch == '\0') {
                end = true;
                ch = ' ';
            }
        }
        norm[col] = (char)ch;
    }
    norm[TD_BOARD_COLUMNS] = '\0';

    if (s_row_valid[row] && s_row_fg[row] == fg &&
        strcmp(s_row_text[row], norm) == 0) {
        return ESP_OK;
    }

    for (int col = 0; col < TD_BOARD_COLUMNS; ++col) {
        glyphs[col] = td_font_glyph(font, (unsigned char)norm[col]);
    }

    int y0 = row * font->height;
    err = lcd_begin_window(y0, y0 + font->height - 1);
    if (err != ESP_OK) {
        s_row_valid[row] = false;
        return err;
    }
    for (int y = 0; y < font->height; ++y) {
        size_t out = 0;
        for (int col = 0; col < TD_BOARD_COLUMNS; ++col) {
            uint8_t bits = glyphs[col][y];
            for (int x = 0; x < font->width; ++x) {
                uint16_t pixel = (bits & (0x80U >> x)) ? fg : 0;
                s_line[out++] = pixel >> 8;
                s_line[out++] = pixel & 0xff;
            }
        }
        err = lcd_tx(true, s_line, sizeof(s_line));
        if (err != ESP_OK) {
            s_row_valid[row] = false;
            return err;
        }
    }
    memcpy(s_row_text[row], norm, sizeof(norm));
    s_row_fg[row] = fg;
    s_row_valid[row] = true;
    return ESP_OK;
}
