#pragma once
/* ESP-IDF's GPIO HAL inline read, for host tests: the test supplies the level. */
#include <stdint.h>
typedef struct gpio_dev_s gpio_dev_t;
extern gpio_dev_t GPIO;
int gpio_ll_get_level(gpio_dev_t *hw, uint32_t gpio_num);
