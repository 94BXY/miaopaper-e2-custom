#pragma once
#include <stdint.h>
#include "esp_err.h"

// Producer task only. Never call these functions from a PCM or UART ISR.
void ch8_console_poll(void);
esp_err_t audio_stream_arm(void);
uint32_t audio_stream_minimum(void);
