#pragma once
/* ESP-IDF ROM 延时函数桩头（本机模拟器）。 */
#include <stdint.h>

static inline void esp_rom_delay_us(uint32_t us)
{
    (void)us;
}
