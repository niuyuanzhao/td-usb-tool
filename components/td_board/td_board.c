#include <stdbool.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#include "td_board.h"
#include "td_st7735.h"

#define LED_DATA GPIO_NUM_40
#define LED_CLK GPIO_NUM_39

static const char *TAG = "td_board";
static bool s_io_ready;
static bool s_ready;
static bool s_row_error_reported;
static bool s_led_valid;
static uint8_t s_led_r;
static uint8_t s_led_g;
static uint8_t s_led_b;

static void led_byte(uint8_t value)
{
    for (int bit = 7; bit >= 0; --bit) {
        gpio_set_level(LED_DATA, (value >> bit) & 1);
        esp_rom_delay_us(1);
        gpio_set_level(LED_CLK, 1);
        esp_rom_delay_us(1);
        gpio_set_level(LED_CLK, 0);
    }
}

void td_board_led(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_io_ready) {
        return;
    }
    if (s_led_valid && s_led_r == r && s_led_g == g && s_led_b == b) {
        return;
    }
    /* One APA102: 32 zero start bits, 111 + brightness, BGR, 32 end bits.
     * Global brightness 1/31 keeps full-scale input deliberately dim. */
    for (int i = 0; i < 4; ++i) {
        led_byte(0x00);
    }
    led_byte(0xe1);
    led_byte(b);
    led_byte(g);
    led_byte(r);
    for (int i = 0; i < 4; ++i) {
        led_byte(0xff);
    }
    gpio_set_level(LED_DATA, 0);
    s_led_r = r;
    s_led_g = g;
    s_led_b = b;
    s_led_valid = true;
}

#define BOOT_BUTTON GPIO_NUM_0

td_board_press_t td_board_button_event(uint32_t *ms)
{
    static bool configured, down;
    static int64_t since;
    if (ms) { *ms = 0; }
    if (!configured) {
        /* Direction and pull only, never gpio_config(): that also rewrites the pin's interrupt, and td_usb's HID
         * emergency stop keeps a falling-edge interrupt on this pin (td_usb_hid_install_button). */
        configured = gpio_set_direction(BOOT_BUTTON, GPIO_MODE_INPUT) == ESP_OK &&
                     gpio_set_pull_mode(BOOT_BUTTON, GPIO_PULLUP_ONLY) == ESP_OK;
        if (!configured) { return TD_BOARD_PRESS_NONE; }
    }
    bool now = gpio_get_level(BOOT_BUTTON) == 0;  /* pressed pulls it low */
    int64_t t = esp_timer_get_time();
    if (now && !down) { down = true; since = t; }
    if (!now && down) {
        down = false;
        int64_t held = (t - since) / 1000;
        uint32_t held_ms = held > (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)held;
        if (ms) { *ms = held_ms; }
        return td_board_press_class(held_ms);
    }
    return TD_BOARD_PRESS_NONE;
}

esp_err_t td_board_init(void)
{
    gpio_config_t led = {
        .pin_bit_mask = (1ULL << LED_DATA) | (1ULL << LED_CLK),
        .mode = GPIO_MODE_OUTPUT,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err;

    if (s_ready) {
        return ESP_OK;
    }
    if (!s_io_ready) {
        err = gpio_config(&led);
        if (err != ESP_OK) {
            return err;
        }
        err = gpio_set_level(LED_CLK, 0);
        if (err != ESP_OK) {
            return err;
        }
        err = gpio_set_level(LED_DATA, 0);
        if (err != ESP_OK) {
            return err;
        }
        s_led_valid = false;
        s_led_r = 0;
        s_led_g = 0;
        s_led_b = 0;
        s_io_ready = true;
        td_board_led(0, 0, 0);
    }
    err = td_st7735_init();
    if (err == ESP_OK) {
        s_ready = true;
    }
    return err;
}

void td_board_row(int row, const char *text, uint16_t fg)
{
    if (!s_ready || row < 0 || row >= TD_BOARD_ROWS) {
        return;
    }
    esp_err_t err = td_st7735_row(row, text, fg);
    if (err != ESP_OK && !s_row_error_reported) {
        /* Void public API: report a transport failure once, not every frame. */
        s_row_error_reported = true;
        ESP_LOGE(TAG, "LCD row transfer failed: %s", esp_err_to_name(err));
    }
}
