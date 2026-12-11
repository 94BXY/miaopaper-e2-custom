#pragma once
/* ESP-IDF SPI Flash 接口（本机模拟器桩头）。 */
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct spi_flash_chip_t spi_flash_chip_t;

typedef struct esp_flash_os_functions_t {
    esp_err_t (*start)(void *arg, uint32_t flags);
    esp_err_t (*end)(void *arg);
    esp_err_t (*region_protected)(void *arg, size_t start_addr, size_t size);
    esp_err_t (*delay_us)(void *arg, uint32_t us);
    void *(*get_temp_buffer)(void *arg, size_t reqest_size, size_t *out_size);
    void (*release_temp_buffer)(void *arg, void *temp_buf);
    esp_err_t (*check_yield)(void *arg, uint32_t chip_status, uint32_t *out_request);
    esp_err_t (*yield)(void *arg, uint32_t *out_status);
} esp_flash_os_functions_t;

typedef struct esp_flash_t {
    const spi_flash_chip_t *chip_drv;
    const esp_flash_os_functions_t *os_func;
    void *os_func_data;
    uint32_t size;
} esp_flash_t;

extern esp_flash_t *esp_flash_default_chip;

esp_err_t esp_flash_get_size(esp_flash_t *chip, uint32_t *out_size);
esp_err_t esp_flash_get_physical_size(esp_flash_t *chip, uint32_t *flash_size);
esp_err_t esp_flash_read(esp_flash_t *chip, void *buffer, uint32_t address, uint32_t length);
esp_err_t esp_flash_write(esp_flash_t *chip, const void *buffer, uint32_t address, uint32_t length);
esp_err_t esp_flash_erase_region(esp_flash_t *chip, uint32_t start, uint32_t len);
