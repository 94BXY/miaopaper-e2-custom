/* power_filter.c — 电池电量换算与防抖滤波（对齐原厂 battery_check 行为）。 */
#include "power_filter.h"

#include <string.h>

#include "rc_common.h"

#define MV_CLAMP_LO 2500
#define MV_CLAMP_HI 4500

uint8_t power_filter_raw_percent(int vbat_mv)
{
    int v = vbat_mv + POWER_BAT_OFFSET_MV;
    int pct = (v - POWER_BAT_EMPTY_MV) * 100 / POWER_BAT_SPAN_MV;
    return (uint8_t)rc_clamp(pct, 0, 100);
}

void power_filter_boot_init(power_filter_rtc_t *rtc, power_filter_run_t *run)
{
    if (run) {
        memset(run, 0, sizeof(*run));
        run->first_after_boot = true;
    }
    if (rtc && (rtc->magic != POWER_FILTER_RTC_MAGIC || !rtc->valid)) {
        memset(rtc, 0, sizeof(*rtc));
    }
}

bool power_filter_drop_pending(const power_filter_rtc_t *rtc)
{
    return rtc && rtc->magic == POWER_FILTER_RTC_MAGIC && rtc->valid &&
           rtc->drop_streak != 0u;
}

uint8_t power_filter_update(power_filter_rtc_t *rtc,
                            power_filter_run_t *run,
                            int vbat_mv,
                            bool charging,
                            uint64_t now_ms)
{
    (void)charging;
    (void)now_ms;

    uint8_t raw = power_filter_raw_percent(vbat_mv);
    if (!rtc || !run) {
        return raw;
    }

    /* 冷启动无历史：直接用当前电压对应的百分比建立基线（与原厂上电初值一致）。 */
    if (rtc->magic != POWER_FILTER_RTC_MAGIC || !rtc->valid) {
        rtc->magic = POWER_FILTER_RTC_MAGIC;
        rtc->valid = 1;
        rtc->vbat_mv = (uint16_t)rc_clamp(vbat_mv, MV_CLAMP_LO, MV_CLAMP_HI);
        rtc->disp_pct = raw;
        rtc->drop_streak = 0;
        run->first_after_boot = false;
        return rtc->disp_pct;
    }

    rtc->vbat_mv = (uint16_t)rc_clamp(vbat_mv, MV_CLAMP_LO, MV_CLAMP_HI);
    run->first_after_boot = false;

    if (raw >= rtc->disp_pct) {
        /* 电量回升/持平：立即接受并清零下跌计数（原厂 0x42063660）。 */
        rtc->disp_pct = raw;
        rtc->drop_streak = 0;
    } else if ((uint8_t)(rtc->disp_pct - raw) <= POWER_DROP_FAST_PCT) {
        /* 小幅回落（<= 9%）：立即接受（原厂 0x4206365a）。 */
        rtc->disp_pct = raw;
        rtc->drop_streak = 0;
    } else {
        /* 大幅下跌：累计确认，旧计数 > 16 才接受（原厂 low_cnt > 15 判定）。 */
        if (rtc->drop_streak < 255u) {
            rtc->drop_streak++;
        }
        if (rtc->drop_streak > POWER_DROP_CONFIRM_MAX) {
            rtc->disp_pct = raw;
            rtc->drop_streak = 0;
        }
    }
    return rtc->disp_pct;
}
