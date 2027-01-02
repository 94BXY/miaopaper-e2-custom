/* mp_clock_hw.c — ESP32-S3 RTC 慢时钟自适应预热、热切换与诊断日志。 */
#include "mp_clock_hw.h"

#include <stdint.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_newlib.h"
#include "esp_private/esp_clk.h"
#include "esp_rtc_time.h"
#include "esp_timer.h"
#include "soc/rtc.h"

static const char *TAG = "mp_clock";

/* 对齐原厂 1.3.739（0x400=1024）的校准周期数。 */
#define MP_SLOW_CLK_CAL_CYCLES 1024u

static const char *slow_src_name(soc_rtc_slow_clk_src_t src)
{
    switch (src) {
    case SOC_RTC_SLOW_CLK_SRC_XTAL32K:
        return "XTAL32K";
    case SOC_RTC_SLOW_CLK_SRC_RC_FAST_D256:
        return "RC_FAST_D256";
    case SOC_RTC_SLOW_CLK_SRC_RC_SLOW:
        return "RC_SLOW";
    default:
        return "UNKNOWN";
    }
}

static uint32_t slow_freq_approx(soc_rtc_slow_clk_src_t src)
{
    switch (src) {
    case SOC_RTC_SLOW_CLK_SRC_XTAL32K:
        return SOC_CLK_XTAL32K_FREQ_APPROX;
    case SOC_RTC_SLOW_CLK_SRC_RC_FAST_D256:
        return SOC_CLK_RC_FAST_D256_FREQ_APPROX;
    default:
        return SOC_CLK_RC_SLOW_FREQ_APPROX;
    }
}

/* 在保持当前系统墙钟连续性的前提下原子切换 RTC 慢时钟源并重新校准。 */
static void switch_slow_clk_preserve_wall(soc_rtc_slow_clk_src_t new_src,
                                          uint32_t cal_cycles)
{
    struct timeval tv = {0};
    bool has_tv = (gettimeofday(&tv, NULL) == 0);
    int64_t t0_us = esp_timer_get_time();

    /* 按切换前旧校准因子先把已走过的硬件 ticks 结算进 s_rtc_timer_retain_mem。 */
    (void)esp_rtc_get_time_us();

    rtc_clk_slow_src_set(new_src);
    uint32_t new_cal = rtc_clk_cal(CLK_CAL_RTC_SLOW, cal_cycles);
    if (new_cal == 0u) {
        /* 异常兜底：若目标时钟源瞬时校准返回 0，退回 RC_SLOW 并用全周期重校，保证非零合法值。 */
        rtc_clk_slow_src_set(SOC_RTC_SLOW_CLK_SRC_RC_SLOW);
        new_cal = rtc_clk_cal(CLK_CAL_RTC_SLOW, MP_SLOW_CLK_CAL_CYCLES);
        if (new_cal == 0u) {
            new_cal = (uint32_t)(((1ULL << 19) * 1000000ULL) /
                                 SOC_CLK_RC_SLOW_FREQ_APPROX);
        }
    }
    esp_clk_slowclk_cal_set(new_cal);
    esp_set_time_from_rtc();

    if (has_tv) {
        int64_t dt_us = esp_timer_get_time() - t0_us;
        if (dt_us > 0) {
            int64_t total_us = (int64_t)tv.tv_usec + dt_us;
            tv.tv_sec += (time_t)(total_us / 1000000LL);
            tv.tv_usec = (suseconds_t)(total_us % 1000000LL);
        }
        (void)settimeofday(&tv, NULL);
    }
}

void mp_clock_hw_kick_xtal32k(void)
{
    if (rtc_clk_slow_src_get() != SOC_RTC_SLOW_CLK_SRC_XTAL32K &&
        !rtc_clk_32k_enabled()) {
        rtc_clk_32k_enable(true);
    }
}

bool mp_clock_hw_finalize_slow_clk(bool skip_xtal_probe)
{
    soc_rtc_slow_clk_src_t cur = rtc_clk_slow_src_get();
    if (cur == SOC_RTC_SLOW_CLK_SRC_XTAL32K) {
        uint32_t cal = esp_clk_slowclk_cal_get();
        uint32_t hz = rtc_clk_freq_cal(cal);
        ESP_LOGI(TAG, "slow_clk=%s cal=%u freq=%uHz",
                 slow_src_name(cur), (unsigned)cal, (unsigned)hz);
        return true;
    }

    if (!skip_xtal_probe) {
        /* 冷启动预热后二次探测 32.768 kHz 外部晶振（需满足 IDF v6.1.1 ±500 ppm 校验）。 */
        if (!rtc_clk_32k_enabled()) {
            rtc_clk_32k_enable(true);
        }
        uint32_t cal_32k = rtc_clk_cal(CLK_CAL_32K_XTAL, MP_SLOW_CLK_CAL_CYCLES);
        if (cal_32k != 0u) {
            switch_slow_clk_preserve_wall(SOC_RTC_SLOW_CLK_SRC_XTAL32K,
                                          MP_SLOW_CLK_CAL_CYCLES);
            soc_rtc_slow_clk_src_t final_src = rtc_clk_slow_src_get();
            uint32_t cal = esp_clk_slowclk_cal_get();
            uint32_t hz = rtc_clk_freq_cal(cal);
            if (hz == 0u) {
                hz = slow_freq_approx(final_src);
            }
            ESP_LOGI(TAG, "slow_clk=%s (warm-locked) cal=%u freq=%uHz",
                     slow_src_name(final_src), (unsigned)cal, (unsigned)hz);
            return final_src == SOC_RTC_SLOW_CLK_SRC_XTAL32K;
        }
    }

    /* 确认硬件无外部 32k 晶振：关闭晶振起振驱动省电，改用稳压抗降频的 RC_FAST_D256。 */
    if (rtc_clk_32k_enabled()) {
        rtc_clk_32k_enable(false);
    }
    rtc_clk_8m_enable(true, true);
    switch_slow_clk_preserve_wall(SOC_RTC_SLOW_CLK_SRC_RC_FAST_D256,
                                  MP_SLOW_CLK_CAL_CYCLES);

    soc_rtc_slow_clk_src_t final_src = rtc_clk_slow_src_get();
    uint32_t cal = esp_clk_slowclk_cal_get();
    uint32_t hz = rtc_clk_freq_cal(cal);
    if (hz == 0u) {
        hz = slow_freq_approx(final_src);
    }
    ESP_LOGW(TAG, "32k XTAL absent%s; slow_clk=%s cal=%u freq=%uHz",
             skip_xtal_probe ? " (cached)" : "",
             slow_src_name(final_src), (unsigned)cal, (unsigned)hz);
    return false;
}

void mp_clock_hw_ensure_rc_fast_for_sleep(void)
{
    soc_rtc_slow_clk_src_t cur = rtc_clk_slow_src_get();
    if (cur == SOC_RTC_SLOW_CLK_SRC_XTAL32K ||
        cur == SOC_RTC_SLOW_CLK_SRC_RC_FAST_D256) {
        return;
    }
    rtc_clk_8m_enable(true, true);
    switch_slow_clk_preserve_wall(SOC_RTC_SLOW_CLK_SRC_RC_FAST_D256,
                                  MP_SLOW_CLK_CAL_CYCLES);
}

void mp_clock_hw_recalibrate(void)
{
    soc_rtc_slow_clk_src_t cur = rtc_clk_slow_src_get();
    if (cur == SOC_RTC_SLOW_CLK_SRC_XTAL32K) {
        return;   /* 外部晶振本身稳定，无需重校 */
    }
    uint32_t old_cal = esp_clk_slowclk_cal_get();
    uint32_t new_cal = rtc_clk_cal(CLK_CAL_RTC_SLOW, MP_SLOW_CLK_CAL_CYCLES);
    if (new_cal == 0u) {
        return;
    }
    /* 与旧校准偏差超过 25% 时再测一次，避免偶发测量毛刺把走时带偏。 */
    if (old_cal != 0u) {
        uint32_t tol = old_cal / 4u;
        if (new_cal > old_cal + tol || new_cal + tol < old_cal) {
            uint32_t retry = rtc_clk_cal(CLK_CAL_RTC_SLOW, MP_SLOW_CLK_CAL_CYCLES);
            if (retry == 0u) {
                return;
            }
            new_cal = retry;
        }
    }
    if (new_cal == old_cal) {
        return;
    }
    /* SOC_RTC_MEM_SUPPORTED 下会先用旧校准结算已走过的 ticks 再写入新值，墙钟保持连续。 */
    esp_clk_slowclk_cal_set(new_cal);
}
