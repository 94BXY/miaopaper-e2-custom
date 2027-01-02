/* mp_guard.c — 启动自检自动回退保险（见 mp_guard.h）。 */
#include <stdint.h>
#include <stdbool.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "recovery.h"
#include "mp_guard.h"

static const char *TAG = "mp_guard";

#define GUARD_MAGIC   0x45324755u   /* "E2GU" */
#define GUARD_INV     0xA5C35A3Cu

typedef struct {
    uint32_t magic;
    uint32_t inv;
    uint32_t bad_boots;     /* 连续未健康启动次数 */
} mp_guard_rtc_t;

static RTC_NOINIT_ATTR mp_guard_rtc_t s_guard;

static int s_cur_bad;
static bool s_auto_recovered;
static bool s_boot_checked;

static void guard_reset(void)
{
    s_guard.magic = 0u;
    s_guard.inv = 0u;
    s_guard.bad_boots = 0u;
}

void mp_guard_boot_check(void)
{
    if (s_boot_checked) {
        return;
    }
    s_boot_checked = true;

    esp_reset_reason_t rr = esp_reset_reason();
    if (rr == ESP_RST_DEEPSLEEP) {
        /* 深睡唤醒：不计失败、不触发回退。 */
        return;
    }

    if (s_guard.magic != GUARD_MAGIC || s_guard.inv != GUARD_INV) {
        /* 首次上电或 RTC 域刚掉电：初始化计数。 */
        s_guard.magic = GUARD_MAGIC;
        s_guard.inv = GUARD_INV;
        s_guard.bad_boots = 0u;
    }

    uint32_t bad = s_guard.bad_boots;
    if (bad >= 2u) {
        /* 已连续两次没能健康进入主循环：自动切回原厂槽并重启。 */
        ESP_LOGW(TAG, "auto recovery: %u consecutive unhealthy boots (reset reason=%d)",
                 (unsigned)bad, (int)rr);
        /* 先清计数再提交，避免任何情况下重启后再次触发循环回退。 */
        guard_reset();
        s_cur_bad = 0;

        char detail[64];
        detail[0] = '\0';
        recovery_rc_t rc = recovery_stock_commit(detail, sizeof(detail));
        if (rc == RECOVERY_OK) {
            s_auto_recovered = true;
            ESP_LOGI(TAG, "auto recovery OK (%s); restarting into stock slot", detail);
            esp_restart();
        }
        ESP_LOGE(TAG, "auto recovery failed rc=%d (%s); continuing boot with custom firmware",
                 (int)rc, detail);
        return;   /* 提交失败：本次照常启动，不清零的循环已被上面 guard_reset 掐断 */
    }

    /* 本次启动先记一次未健康；进入主循环第一轮后会被 mp_guard_mark_healthy() 清零。 */
    s_guard.bad_boots = bad + 1u;
    s_cur_bad = (int)s_guard.bad_boots;
    ESP_LOGI(TAG, "boot guard: unhealthy count=%u (reset reason=%d)",
             (unsigned)s_guard.bad_boots, (int)rr);
}

void mp_guard_mark_healthy(void)
{
    if (s_guard.magic == GUARD_MAGIC && s_guard.inv == GUARD_INV && s_guard.bad_boots != 0u) {
        ESP_LOGI(TAG, "healthy boot reached: clearing guard counter (was %u)",
                 (unsigned)s_guard.bad_boots);
    }
    guard_reset();
    s_cur_bad = 0;
}

int mp_guard_bad_boots(void)
{
    return s_cur_bad;
}

bool mp_guard_auto_recovered(void)
{
    return s_auto_recovered;
}

/* ---- 启动自检看门狗 ---------------------------------------------- */

static void selftest_task(void *arg)
{
    unsigned seconds = (unsigned)(uintptr_t)arg;
    const unsigned ticks = seconds * 10u;
    for (unsigned i = 0; i < ticks; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (mp_guard_bad_boots() == 0) {
            /* 已进入主循环并清零计数 —— 本次启动健康，撤岗。 */
            vTaskDelete(NULL);
        }
    }
    ESP_LOGE(TAG, "selftest: no healthy main loop in %us -> force reset (bad_boots=%d)",
             seconds, mp_guard_bad_boots());
    esp_restart();
}

void mp_guard_arm_selftest(unsigned seconds)
{
    if (seconds == 0u) {
        return;
    }
    /* 高优先级：即使主流程卡在某个死循环里，只要调度器还在跑就一定能复位。 */
    if (xTaskCreatePinnedToCore(selftest_task, "guard_dog", 3072,
                                (void *)(uintptr_t)seconds, 10, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "selftest task create failed");
    }
}