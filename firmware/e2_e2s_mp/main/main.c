/* main.c — e2s_mp boot wiring (PORT_SPEC §10.2).
 *
 * This file only initialises the platform and hands control to mp_app.c;
 * business logic, rendering and every post-boot mp_store_* call live there
 * (PORT_SPEC §10.1). Each init failure is logged and startup continues: a
 * missing panel, SD card or BLE stack must never take the keys, the storage
 * error page or the recovery entry down with it (P §11#8/#9).
 *
 * Hard rules honoured here:
 *   - no NVS / partition table / otadata / flash write happens in this file;
 *     the only writable tree is /sdcard/mp, and only mp_store writes it;
 *   - no device identity is logged: no MAC, SN, efuse or NVS contents
 *     (PORT_SPEC §0.2, docs/research/platform.md §11#5).
 */
#include <stdbool.h>
#include <stdint.h>

#include "esp_app_desc.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "sdkconfig.h"
#ifdef CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "reader_cfg.h"

#include "display.h"
#include "input.h"
#include "power.h"
#include "storage.h"

#include "mp_app.h"
#include "mp_ble.h"
#include "mp_clock_hw.h"
#include "mp_guard.h"
#include "mp_ltvox.h"
#include "mp_store.h"
#include "mp_tts.h"

static const char *TAG = "main";

typedef struct {
    SemaphoreHandle_t done;
    int power_rc;
    int display_rc;
} boot_par_ctx_t;

/* 并发冷启动初始化任务（运行在 Core 1）：与 Core 0 的 SD 挂载并行完成面板复位与 ADC 首采，
 * 完成后立即通知主任务并自删释放全部临时栈空间。 */
static void boot_par_task(void *arg)
{
    boot_par_ctx_t *ctx = (boot_par_ctx_t *)arg;
    ctx->display_rc = display_init();
    ctx->power_rc = power_init();
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

/* PORT_SPEC §10.2 spells the last step "mp_app_boot(); mp_app_run()";
 * mp_app.h exposes exactly those two (there is no mp_app_start symbol), so
 * the start step is this wrapper rather than a new public API. */
static void mp_app_start(bool known_no_xtal)
{
    mp_app_boot();  /* 立即投递首帧（scene_commit）启动物理全刷，并探测背光 */

    /* 利用墨水屏首帧物理全刷并行窗口完成慢时钟锁定与按需蓝牙启栈，不阻塞出字延迟。 */
    bool has_xtal32k = mp_clock_hw_finalize_slow_clk(known_no_xtal);
    mp_app_set_no_xtal32k(!has_xtal32k);

    if (mp_settings.ble_enabled) {
        int rc = mp_ble_start();
        if (rc != 0) {
            ESP_LOGE(TAG, "mp_ble_start: %d (continuing without BLE)", rc);
        } else {
            const power_status_t *p = power_get();
            if (p != NULL && p->valid) {
                mp_ble_publish_battery(p->percent, p->mv);
            }
        }
    } else {
        ESP_LOGI(TAG, "ble disabled by settings; radio stays off");
    }

#ifdef CONFIG_PM_ENABLE
    /* 冷启动全外设初始化与首帧提交完成、进入主循环前再开启 DFS 与自动轻睡，防止唤醒按键期撞上 REJECT 风暴。 */
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 40,
        .light_sleep_enable = true,
    };
    esp_err_t perr = esp_pm_configure(&pm_cfg);
    if (perr != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure: %s", esp_err_to_name(perr));
    }
#endif
    mp_app_run();   /* never returns; BLE drain + keys + 1 Hz tick live inside */
}

void app_main(void)
{
    /* 外设初始化前优先判断深睡唤醒长按防误触，短按误触立刻原样继续深睡。 */
    mp_app_early_wake_check();

    /* 启动自检保险：非深睡唤醒且已连续 2 次未健康进入主循环 -> 自动切回原厂槽并重启。 */
    mp_guard_boot_check();

    /* 卡死也算一次未健康启动：90 秒还没走到主循环第一轮就强制复位，
     * 让上面那套“连续 2 次 -> 自动回退原厂固件”对 hang 同样成立。
     * （原为 40 秒；开机要回灌 2.25 MB 模型时主循环会被 Flash 擦写拖慢，
     * 40 秒会把“慢启动”误判成坏启动，连续两次就把设备退回原厂槽。） */
    mp_guard_arm_selftest(90);

    /* 仅在未知硬件是否焊装 32.768 kHz 晶振时预使能起振；已知无晶振板卡跨深睡跳过等待。 */
    bool known_no_xtal = mp_app_known_no_xtal32k();
    if (!known_no_xtal) {
        mp_clock_hw_kick_xtal32k();
    }

    /* 仅输出镜像头版本与构建日期，不输出任何设备身份信息（PORT_SPEC §0.2）。 */
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "miaopaper_e2_e2s %s  build %s %s  IDF %s  target %s",
             app->version, app->date, app->time,
             esp_get_idf_version(), CONFIG_IDF_TARGET);

    /* PORT_SPEC §6.7: unconditional, and before mp_store_init()/mp_ble_start().
     * mp_settings is a zero-initialised global; when the SD fails to mount,
     * mp_store_init() never loads it, and a zeroed ble_enabled would silently
     * disable BLE exactly when the user needs the web tool to recover. */
    mp_settings_defaults();
    mp_stats_defaults();

    /* 原厂 bootloader 若开了 OTA 回退校验，新槽首次启动会被标成“待验证”，
     * 不在本次启动里确认就会在下次复位被回滚回原厂槽。本固件不需要回退保护，
     * 启动即确认；bootloader 未开该功能时此调用为空操作。 */
    (void)esp_ota_mark_app_valid_cancel_rollback();

    /* 测速固件：在任何外设初始化之前抢下引擎工作区（约 91 KB 连续堆），
     * 否则 BT/显示/SD 起来后堆被切碎，最大连续块只剩约 64 KB。 */
    mp_ltvox_reserve();
    /* 朗读合成任务栈也在堆还完整时先拿下来（12 KB 连续块） */
    mp_tts_early_init();

    /* 1) 启动 Core 1 并发执行 display_init + power_init，与 Core 0 的 SD 挂载+加载重迭耗时；
     *    任一资源分配失败时自动退回同步串行初始化。 */
    boot_par_ctx_t par = {0};
    par.done = xSemaphoreCreateBinary();
    bool par_started = false;
    if (par.done != NULL) {
        if (xTaskCreatePinnedToCore(boot_par_task, "boot_par", 4096, &par, 4, NULL, 1) == pdPASS) {
            par_started = true;
        }
    }

    /* 2) storage — a failure is not fatal (P §11#8): no "please insert card",
     * the app shows the storage error page and keeps keys/BLE/recovery alive. */
    int rc = storage_init();
    uint8_t storage_ok = (rc == ST_OK && storage_sd_ok()) ? 1u : 0u;
    if (!storage_ok) {
        ESP_LOGE(TAG, "storage_init: %d (%s) (continuing without SD)", rc,
                 storage_last_error());
    }

    /* 3) mp_store — only on a mounted volume; mp_store_* must not be called
     * otherwise (PORT_SPEC §6.7, docs/research/platform.md §12-B6). */
    if (storage_ok) {
        int mrc = mp_store_init();
        if (mrc != 0) {
            storage_ok = 0;
            ESP_LOGE(TAG, "mp_store_init: %d (%s) (continuing; storage error page)",
                     mrc, mp_store_error());
        } else {
            mp_app_mark_store_ready();
        }
    } else {
        ESP_LOGW(TAG, "mp_store_init skipped: no mounted volume");
    }
    /* Written before mp_app_run() starts; after that the app task owns the
     * struct (PORT_SPEC §10.1 exception 1). */
    mp_app_state.storage_ok = storage_ok;

    /* 4) 等待 Core 1 的 display + power 汇合，确保后续 input_init() 与之零中断服务并发竞争。 */
    if (par_started) {
        (void)xSemaphoreTake(par.done, portMAX_DELAY);
    } else {
        par.display_rc = display_init();
        par.power_rc = power_init();
    }
    if (par.done != NULL) {
        vSemaphoreDelete(par.done);
    }
    if (par.power_rc != 0) {
        ESP_LOGE(TAG, "power_init: %d (continuing; battery reading invalid)", par.power_rc);
    }
    bool ready = display_ready();
    bool display_ok = (par.display_rc == 0) && ready;
    if (!display_ok) {
        ESP_LOGE(TAG, "display_init: %d (ready=%d) (continuing; panel output off)",
                 par.display_rc, ready ? 1 : 0);
    }

    /* 5) input — 5 keys, 20 ms poll, 1.0 s long press (READER_KEY_LONG_MS). */
    rc = input_init();
    if (rc != 0) {
        ESP_LOGE(TAG, "input_init: %d (continuing; keys unavailable)", rc);
    }

    ESP_LOGI(TAG, "init done: storage=%u display=%u free_heap=%u",
             (unsigned)storage_ok, display_ok ? 1u : 0u,
             (unsigned)esp_get_free_heap_size());
    ESP_LOGI(TAG, "failures above are non-fatal (PORT_SPEC §0.2)");

    /* 测速与模型回灌改为只在设置页手动触发（不再开机自动跑）：
     * 开机路径越短越好，避免 2.25 MB 回灌把启动拖慢。 */
    mp_app_start(known_no_xtal);
}

