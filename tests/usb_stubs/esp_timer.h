#pragma once
/* ESP-IDF's esp_timer clock, for host tests: the test supplies the time. */
#include <stdint.h>
int64_t esp_timer_get_time(void);
