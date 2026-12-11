#pragma once
/* ESP-IDF SPI Flash 芯片驱动接口（本机模拟器桩头）。 */
#include <stdbool.h>
#include <stdint.h>

#include "esp_flash_chips/esp_flash_types.h"

typedef struct {
    uint32_t idle_timeout;
    uint32_t chip_erase_timeout;
    uint32_t block_erase_timeout;
    uint32_t sector_erase_timeout;
    uint32_t page_program_timeout;
} flash_chip_op_timeout_t;

struct spi_flash_chip_t {
    const char *name;
    const flash_chip_op_timeout_t *timeout;
    esp_err_t (*erase_sector)(esp_flash_t *chip, uint32_t sector_address);
    esp_err_t (*erase_block)(esp_flash_t *chip, uint32_t block_address);
    uint32_t sector_size;
    uint32_t block_erase_size;
    esp_err_t (*set_chip_write_protect)(esp_flash_t *chip, bool chip_write_protect);
    esp_err_t (*read)(esp_flash_t *chip, void *buffer, uint32_t address, uint32_t length);
    esp_err_t (*write)(esp_flash_t *chip, const void *buffer, uint32_t address, uint32_t length);
    esp_err_t (*wait_idle)(esp_flash_t *chip, uint32_t timeout_us);
};
