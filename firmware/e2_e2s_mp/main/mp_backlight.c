/* mp_backlight.c — AWINIC AW2023 背光驱动与策略（IDF v6 i2c_master）。 */
#include "mp_backlight.h"

#include <stdbool.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/rtc_io.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "sdkconfig.h"
#ifdef CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "mp_bl";

#define AW2023_ADDR7 0x45
#define AW2023_PIN_SDA 35
#define AW2023_PIN_SCL 18
#define AW2023_CLK_HZ 100000

#define AW2023_REG_RSTR 0x00
#define AW2023_REG_GCR1 0x01
#define AW2023_REG_GCR2 0x04
#define AW2023_REG_LCTR 0x30
#define AW2023_REG_LCFG0 0x31
#define AW2023_REG_PWM0 0x34

#define AW2023_RESET_MAGIC 0x55
#define AW2023_CHIP_ID 0x09
#define AW2023_STANDBY_MODE 0
#define AW2023_ACTIVE_MODE 1
#define AW2023_OUTPUT_CURRENT_5MA 2

/* 官方四档 PWM 查表（DROM 0x3C1A0184）。 */
static const uint8_t k_pwm_level[MP_BL_LEVEL_COUNT] = {0, 5, 20, 35};

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static uint8_t s_level;
static bool s_probed;
static bool s_supported;
static bool s_suspended;    /* 是否处于 STANDBY 待机熄灯态，防止 init() 误跳过重新上电 */
static bool s_hint_present; /* 跨深睡 RTC 记忆的硬件存在提示，仅 E2S 唤醒期间为 true */
#ifdef CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_bl_on_lock;  /* 背光常亮期间禁止自动轻睡 */
static esp_pm_lock_handle_t s_bl_io_lock;  /* 背光 I2C 通信期间禁止自动轻睡 */
static esp_pm_lock_handle_t s_bl_apb_lock; /* 背光 I2C 通信期间锁定 APB 满频防 400 kHz 抖动 */
static bool s_bl_on_held;
#endif

/* 懒初始化背光电源管理锁，确保开启亮灯与 I2C 访问期间不被自动轻睡或降频打断。 */
static void bl_pm_init(void)
{
#ifdef CONFIG_PM_ENABLE
    if (!s_bl_on_lock) {
        (void)esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "bl_on",
                                 &s_bl_on_lock);
    }
    if (!s_bl_io_lock) {
        (void)esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "bl_i2c",
                                 &s_bl_io_lock);
    }
    if (!s_bl_apb_lock) {
        (void)esp_pm_lock_create(ESP_PM_APB_FREQ_MAX, 0, "bl_apb",
                                 &s_bl_apb_lock);
    }
#endif
}

/* 获取背光 I2C 事务锁，防止读改写及软复位轮询中途进轻睡或降频导致失能。 */
static void bl_io_acquire(void)
{
#ifdef CONFIG_PM_ENABLE
    bl_pm_init();
    if (s_bl_io_lock) {
        (void)esp_pm_lock_acquire(s_bl_io_lock);
    }
    if (s_bl_apb_lock) {
        (void)esp_pm_lock_acquire(s_bl_apb_lock);
    }
#endif
}

/* 释放背光 I2C 事务锁。 */
static void bl_io_release(void)
{
#ifdef CONFIG_PM_ENABLE
    if (s_bl_apb_lock) {
        (void)esp_pm_lock_release(s_bl_apb_lock);
    }
    if (s_bl_io_lock) {
        (void)esp_pm_lock_release(s_bl_io_lock);
    }
#endif
}

/* 按背光点亮状态获取或释放常亮锁，关灯/待机时放锁恢复轻睡省电。 */
static void bl_hold_awake(bool hold)
{
#ifdef CONFIG_PM_ENABLE
    bl_pm_init();
    if (!s_bl_on_lock) {
        return;
    }
    if (hold && !s_bl_on_held) {
        if (esp_pm_lock_acquire(s_bl_on_lock) == ESP_OK) {
            s_bl_on_held = true;
        }
    } else if (!hold && s_bl_on_held) {
        (void)esp_pm_lock_release(s_bl_on_lock);
        s_bl_on_held = false;
    }
#else
    (void)hold;
#endif
}

/* 查询当前是否正持有背光常亮防轻睡锁。 */
static bool bl_is_awake_held(void)
{
#ifdef CONFIG_PM_ENABLE
    return s_bl_on_held;
#else
    return false;
#endif
}

/* 解除背光 I2C 引脚可能残留的锁存并恢复数字 GPIO 默认态（含 RTC GPIO18）。 */
static void bl_pins_prepare_digital(void)
{
    (void)rtc_gpio_hold_dis((gpio_num_t)AW2023_PIN_SCL);
    (void)rtc_gpio_deinit((gpio_num_t)AW2023_PIN_SCL);
    (void)gpio_hold_dis((gpio_num_t)AW2023_PIN_SDA);
    (void)gpio_hold_dis((gpio_num_t)AW2023_PIN_SCL);
    (void)gpio_reset_pin((gpio_num_t)AW2023_PIN_SDA);
    (void)gpio_reset_pin((gpio_num_t)AW2023_PIN_SCL);
}

void mp_backlight_pins_float(void)
{
    bl_pins_prepare_digital();
    /* IDF i2c_common_deinit_pins() 与 gpio_reset_pin() 默认保留内部上拉，休眠前必须显式置浮空防倒灌。 */
    (void)gpio_set_pull_mode((gpio_num_t)AW2023_PIN_SDA, GPIO_FLOATING);
    (void)gpio_set_pull_mode((gpio_num_t)AW2023_PIN_SCL, GPIO_FLOATING);
}

/* 通过软件开漏 GPIO 发送 9 个 SCL 脉冲与 STOP 条件，解除可能卡死的 I2C 从机。 */
static void bl_i2c_bitbang_clear(void)
{
    bl_pins_prepare_digital();
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << AW2023_PIN_SDA) | (1ULL << AW2023_PIN_SCL),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    (void)gpio_config(&io);
    (void)gpio_set_level((gpio_num_t)AW2023_PIN_SDA, 1);
    (void)gpio_set_level((gpio_num_t)AW2023_PIN_SCL, 1);
    esp_rom_delay_us(10);

    for (int i = 0; i < 9; i++) {
        (void)gpio_set_level((gpio_num_t)AW2023_PIN_SCL, 0);
        esp_rom_delay_us(5);
        (void)gpio_set_level((gpio_num_t)AW2023_PIN_SCL, 1);
        esp_rom_delay_us(5);
    }

    (void)gpio_set_level((gpio_num_t)AW2023_PIN_SCL, 0);
    esp_rom_delay_us(5);
    (void)gpio_set_level((gpio_num_t)AW2023_PIN_SDA, 0);
    esp_rom_delay_us(5);
    (void)gpio_set_level((gpio_num_t)AW2023_PIN_SCL, 1);
    esp_rom_delay_us(5);
    (void)gpio_set_level((gpio_num_t)AW2023_PIN_SDA, 1);
    esp_rom_delay_us(10);

    bl_pins_prepare_digital();
}

static esp_err_t bus_open(void)
{
    if (s_bus) {
        return ESP_OK;
    }
    bl_pins_prepare_digital();
    i2c_master_bus_config_t cfg = {
        .i2c_port = -1,
        .sda_io_num = AW2023_PIN_SDA,
        .scl_io_num = AW2023_PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&cfg, &s_bus);
}

static esp_err_t dev_open(void)
{
    if (s_dev) {
        return ESP_OK;
    }
    esp_err_t err = bus_open();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2c bus open err=%s", esp_err_to_name(err));
        return err;
    }
    i2c_device_config_t dcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AW2023_ADDR7,
        .scl_speed_hz = AW2023_CLK_HZ,
    };
    err = i2c_master_bus_add_device(s_bus, &dcfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "aw2023 add dev err=%s", esp_err_to_name(err));
        s_dev = NULL;
    }
    return err;
}

static void dev_close(void)
{
    if (!s_dev) {
        return;
    }
    esp_err_t err = i2c_master_bus_rm_device(s_dev);
    if (err != ESP_OK && s_bus) {
        /* IDF 在 bus->status <= I2C_STATUS_START 时拒绝删设备，先复位状态机再重试防端口泄漏。 */
        (void)i2c_master_bus_reset(s_bus);
        err = i2c_master_bus_rm_device(s_dev);
    }
    if (err == ESP_OK) {
        s_dev = NULL;
    } else {
        ESP_LOGW(TAG, "aw2023 rm dev err=%s", esp_err_to_name(err));
    }
}

static void bus_close(void)
{
    dev_close();
    if (s_dev) {
        ESP_LOGW(TAG, "i2c del bus skipped: device still attached");
        return;
    }
    if (s_bus) {
        esp_err_t err = i2c_del_master_bus(s_bus);
        if (err == ESP_OK) {
            s_bus = NULL;
            mp_backlight_pins_float();
        } else {
            ESP_LOGW(TAG, "i2c del bus err=%s", esp_err_to_name(err));
        }
    }
}

static esp_err_t reg_write(uint8_t reg, uint8_t val)
{
    if (!s_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[2] = {reg, val};
    esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "wr 0x%02x=0x%02x err=%s", reg, val, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t reg_read(uint8_t reg, uint8_t *out)
{
    if (!s_dev || !out) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, out, 1, 100);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "rd 0x%02x err=%s", reg, esp_err_to_name(err));
    }
    return err;
}

static uint8_t clamp_level(uint8_t level)
{
    return level > MP_BL_LEVEL_MAX ? MP_BL_LEVEL_MAX : level;
}

static uint8_t chip_id_get(void)
{
    uint8_t id = 0;
    if (reg_read(AW2023_REG_RSTR, &id) != ESP_OK) {
        return 0;
    }
    return id;
}

static uint8_t work_mode_get(void)
{
    uint8_t v = 0;
    if (reg_read(AW2023_REG_GCR1, &v) != ESP_OK) {
        return 0;
    }
    return (uint8_t)(v & 0x01u);
}

/* 读改写单字节寄存器，保留掩码外寄存器位并优先透传读取错误。 */
static esp_err_t reg_rmw(uint8_t reg, uint8_t mask, uint8_t bits)
{
    uint8_t v = 0;
    esp_err_t rd_err = reg_read(reg, &v);
    if (rd_err != ESP_OK) {
        v = 0;
    }
    v = (uint8_t)((v & (uint8_t)(~mask)) | (bits & mask));
    esp_err_t wr_err = reg_write(reg, v);
    return (rd_err != ESP_OK) ? rd_err : wr_err;
}

/* 保留首个非零错误码，避免按位或破坏标准 esp_err_t 数值。 */
static void bl_acc_err(esp_err_t *acc, esp_err_t err)
{
    if (*acc == ESP_OK && err != ESP_OK) {
        *acc = err;
    }
}

static esp_err_t work_mode_set(uint8_t mode)
{
    uint8_t bit = (mode == AW2023_ACTIVE_MODE) ? 0x01u : 0x00u;
    return reg_rmw(AW2023_REG_GCR1, 0x01u, bit);
}

static esp_err_t led0_turn_onoff(uint8_t on)
{
    return reg_rmw(AW2023_REG_LCTR, 0x01u, on ? 0x01u : 0x00u);
}

/* 清零高 4 位呼吸/淡出控制位并拉满低 4 位恒流，确保恒为手动常亮 PWM 模式。 */
static esp_err_t led0_current_set(uint8_t imax)
{
    (void)imax;
    return reg_write(AW2023_REG_LCFG0, 0x0Fu);
}

static esp_err_t global_current_set(uint8_t sel)
{
    /* 与原厂驱动保持一致：低 2 位始终拉满为 3（仅由 PWM 控制亮度）。 */
    return reg_rmw(AW2023_REG_GCR2, 0x03u, (uint8_t)((sel & 0x03u) | 0x03u));
}

static bool soft_reset_ready(void)
{
    if (reg_write(AW2023_REG_RSTR, AW2023_RESET_MAGIC) != ESP_OK) {
        ESP_LOGW(TAG, "aw2023 reset write failed");
    }
    for (int i = 0; i < 5; i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
        if (chip_id_get() == AW2023_CHIP_ID) {
            return true;
        }
    }
    ESP_LOGW(TAG, "aw2023 chip id probe failed");
    return false;
}

/* 彻底释放 I2C 控制器并以软件 9-SCL + STOP 解卡总线，规避 S3 硬件清线假成功缺陷。 */
static void bl_bus_recover(void)
{
    bus_close();
    if (!s_bus) {
        bl_i2c_bitbang_clear();
    } else {
        (void)i2c_master_bus_reset(s_bus);
    }
    vTaskDelay(pdMS_TO_TICKS(5));
}

/* 探测 0x45 REG 0x00 芯片 ID：避开 0-byte probe；仅在 ACK 成功或已知 E2S 跨深睡时允许软复位恢复。 */
static bool probe_chip_rounds(int max_rounds, bool allow_bitbang)
{
    uint8_t last_id = 0;
    esp_err_t last_rd_err = ESP_ERR_NOT_FOUND;
    bool got_ack = false;

    for (int round = 0; round < max_rounds; round++) {
        if (round > 0 && allow_bitbang) {
            bl_bus_recover();
        }
        if (dev_open() == ESP_OK) {
            for (int i = 0; i < 2; i++) {
                uint8_t id = 0;
                last_rd_err = reg_read(AW2023_REG_RSTR, &id);
                if (last_rd_err == ESP_OK) {
                    got_ack = true;
                    last_id = id;
                    if (id == AW2023_CHIP_ID) {
                        dev_close();
                        ESP_LOGI(TAG, "aw2023 detected (id=0x%02x); backlight enabled (E2S mode)",
                                 AW2023_CHIP_ID);
                        return true;
                    }
                    break;
                }
                if (i == 0) {
                    vTaskDelay(pdMS_TO_TICKS(5));
                }
            }
            /* 严格守住不对 E2 盲写红线：仅确认读到 ACK 或 RTC 已记为 E2S 才允许软复位。 */
            if ((got_ack || s_hint_present) && soft_reset_ready()) {
                dev_close();
                ESP_LOGI(TAG, "aw2023 recovered (id=0x%02x); backlight enabled (E2S mode)",
                         AW2023_CHIP_ID);
                return true;
            }
            dev_close();
        }

        bus_close();
        if (round + 1 < max_rounds) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    if (!got_ack) {
        ESP_LOGI(TAG, "aw2023 read 0x%02x miss (%s); backlight disabled (E2 mode)",
                 AW2023_ADDR7, esp_err_to_name(last_rd_err));
    } else {
        ESP_LOGW(TAG, "aw2023 id mismatch (0x%02x); backlight disabled",
                 (unsigned)last_id);
    }
    return false;
}

static bool probe_chip(void)
{
    return probe_chip_rounds(s_hint_present ? 3 : 2, true);
}

static esp_err_t bl_apply_hw(uint8_t lv, bool force_reset)
{
    esp_err_t err = dev_open();
    if (err != ESP_OK) {
        dev_close();
        return err;
    }

    if (lv == 0) {
        /* 关灯不能只写 PWM=0，必须关闭 LED0 使能、清 PWM 并切入 STANDBY。 */
        bl_acc_err(&err, led0_turn_onoff(0));
        bl_acc_err(&err, reg_write(AW2023_REG_PWM0, 0));
        bl_acc_err(&err, led0_current_set(0));
        bl_acc_err(&err, global_current_set(AW2023_OUTPUT_CURRENT_5MA));
        bl_acc_err(&err, work_mode_set(AW2023_STANDBY_MODE));
        dev_close();
        return err;
    }

    if (force_reset || work_mode_get() != AW2023_ACTIVE_MODE) {
        if (!soft_reset_ready()) {
            dev_close();
            return ESP_FAIL;
        }
        esp_err_t mode_err = work_mode_set(AW2023_ACTIVE_MODE);
        bl_acc_err(&err, mode_err);
        if (mode_err == ESP_OK) {
            /* 退出 STANDBY 进入 ACTIVE 后留出内部基准与振荡器起振稳定时间。 */
            esp_rom_delay_us(1000);
        }
    }
    bl_acc_err(&err, global_current_set(AW2023_OUTPUT_CURRENT_5MA));
    bl_acc_err(&err, led0_current_set(15));
    bl_acc_err(&err, reg_write(AW2023_REG_PWM0, k_pwm_level[lv]));
    bl_acc_err(&err, led0_turn_onoff(1));
    dev_close();
    return err;
}

static esp_err_t bl_suspend_hw(void)
{
    esp_err_t err = dev_open();
    if (err != ESP_OK) {
        dev_close();
        return err;
    }
    /* 与 bl_apply_hw(0) 及原厂 backlight_brightness_set(0) 序列完全对齐。 */
    bl_acc_err(&err, led0_turn_onoff(0));
    bl_acc_err(&err, reg_write(AW2023_REG_PWM0, 0));
    bl_acc_err(&err, led0_current_set(0));
    bl_acc_err(&err, global_current_set(AW2023_OUTPUT_CURRENT_5MA));
    bl_acc_err(&err, work_mode_set(AW2023_STANDBY_MODE));
    dev_close();
    return err;
}

/* 核实 AW2023 硬件寄存器当前是否确实处于 ACTIVE 且 LED0 点亮状态。 */
static bool bl_verify_hw_lit(void)
{
    if (dev_open() != ESP_OK) {
        dev_close();
        return false;
    }
    uint8_t gcr1 = 0;
    uint8_t lctr = 0;
    bool ok = (reg_read(AW2023_REG_GCR1, &gcr1) == ESP_OK) &&
              (reg_read(AW2023_REG_LCTR, &lctr) == ESP_OK) &&
              ((gcr1 & 0x01u) == AW2023_ACTIVE_MODE) &&
              ((lctr & 0x01u) == 0x01u);
    dev_close();
    return ok;
}

void mp_backlight_hint_present(bool present)
{
    s_hint_present = present;
}

int mp_backlight_set(uint8_t level)
{
    if (!s_supported) {
        s_level = 0;
        s_suspended = true;
        bl_io_acquire();
        bus_close();
        bl_io_release();
        bl_hold_awake(false);
        return -1;
    }

    uint8_t lv = clamp_level(level);

    bl_io_acquire();
    bool force_reset = (lv > 0u) ? s_suspended : false;
    esp_err_t err = bl_apply_hw(lv, force_reset);
    for (int retry = 0; err != ESP_OK && retry < 2; retry++) {
        ESP_LOGW(TAG, "backlight lv=%u err=%d, recovering i2c bus (%d/2)",
                 (unsigned)lv, (int)err, retry + 1);
        bl_bus_recover();
        err = bl_apply_hw(lv, lv > 0u);
    }

    if (lv == 0u) {
        /* 关灯进 STANDBY 后无条件关闭 I2C 总线，确保 s_bus!=NULL 必持轻睡锁。 */
        bus_close();
        s_level = 0;
        s_suspended = true;
        bl_hold_awake(false);
        bl_io_release();
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "backlight off (standby)");
            return 0;
        }
        ESP_LOGW(TAG, "backlight off err=%d", (int)err);
        return -1;
    }

    if (err != ESP_OK) {
        if (!bl_is_awake_held() || s_suspended) {
            bus_close();
        }
        bl_io_release();
        ESP_LOGW(TAG, "backlight level=%u err=%d", (unsigned)lv, (int)err);
        return -1;
    }

    s_level = lv;
    s_suspended = false;
    /* 先持常亮防轻睡锁，再释放 IO 事务锁，确保期间绝不进入自动轻睡。 */
    bl_hold_awake(true);
    bl_io_release();
    ESP_LOGI(TAG, "backlight level=%u pwm=%u", (unsigned)lv,
             (unsigned)k_pwm_level[lv]);
    return 0;
}

int mp_backlight_init(uint8_t level)
{
    uint8_t lv = clamp_level(level);
    if (s_probed && s_supported && lv > 0u && lv == s_level && !s_suspended) {
        bl_io_acquire();
        bool hw_lit = bl_verify_hw_lit();
        if (hw_lit) {
            /* 硬件确仍处于 ACTIVE 点亮态：仅补齐常亮锁，跳过冗余软复位防闪烁。 */
            bl_hold_awake(true);
            bl_io_release();
            return 0;
        }
        /* 外设初始化期间若发生复位或掉电：回收旧总线后回退完整重亮流程。 */
        bus_close();
        bl_io_release();
        s_suspended = true;
    }
    if (!s_probed) {
        bl_io_acquire();
        bool ok = probe_chip();
        if (!ok) {
            bus_close();
        }
        bl_io_release();
        s_probed = true;
        if (!ok && s_hint_present) {
            /* 已知 E2S 跨深睡唤醒遭遇瞬态探测失败时保留背光界面与快捷手势，禁止降级为 E2。 */
            ESP_LOGW(TAG, "aw2023 probe failed on known E2S; keeping backlight UI enabled for retry");
            s_supported = true;
            s_level = 0;
            s_suspended = true;
            return -1;
        }
        s_supported = ok;
    }
    if (!s_supported) {
        s_level = 0;
        s_suspended = true;
        return -1;
    }
    return mp_backlight_set(lv);
}

bool mp_backlight_supported(void)
{
    return s_supported;
}

void mp_backlight_suspend(void)
{
    if (!s_probed) {
        bl_io_acquire();
        s_supported = probe_chip();
        s_probed = true;
        if (!s_supported) {
            bus_close();
        }
        bl_io_release();
    }
    if (!s_supported) {
        bl_hold_awake(false);
        return;
    }
    if (s_suspended && s_level == 0u && s_bus == NULL) {
        /* 锁屏前本已关灯待机并关闭总线：跳过冗余 I2C 重开，仅确保引脚浮空并放锁。 */
        mp_backlight_pins_float();
        bl_hold_awake(false);
        return;
    }
    bl_io_acquire();
    esp_err_t err = bl_suspend_hw();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "backlight suspend err=%d, recovering i2c bus", (int)err);
        bl_bus_recover();
        (void)bl_suspend_hw();
    }
    /* 浅锁屏进自动轻睡前必须关闭 I2C 总线，规避引脚隔离与控制器挂死。 */
    bus_close();
    s_suspended = true;
    /* 锁屏前无条件释放常亮锁，恢复完整轻睡/深睡功耗控制。 */
    bl_hold_awake(false);
    bl_io_release();
}

void mp_backlight_deep_sleep(void)
{
    if (s_probed && s_supported && s_suspended && s_bus == NULL) {
        /* lock() 阶段已成功让 AW2023 进入 STANDBY 并销毁总线，仅兜底浮空引脚后跳过重复 I2C 扰动。 */
        mp_backlight_pins_float();
        bl_hold_awake(false);
        return;
    }
    mp_backlight_suspend();
    s_suspended = true;
    bl_io_acquire();
    bus_close();
    bl_io_release();
}

uint8_t mp_backlight_level(void)
{
    return s_level;
}
