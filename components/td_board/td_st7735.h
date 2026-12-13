/* Private synchronous ST7735 adapter, owned exclusively by the UI task. */
#pragma once

#include <stdint.h>
#include "esp_err.h"

esp_err_t td_st7735_init(void);
esp_err_t td_st7735_row(int row, const char *text, uint16_t fg);
