#pragma once
/* power_filter.h — 电池电量换算与防抖滤波（对齐原厂 battery_check 行为）。
 *
 * 原厂反编译结论（paperang_e2_patched.bin）：
 *   1) 采样：5 次 ADC 校准值取 mV 后 ×2 得到电池电压，去掉 1 个最高与 1 个最低，
 *      剩余 3 次取均值；
 *   2) 换算：pct = clamp((vbat_mv - 3500) * 100 / 600, 0, 100)，无额外电压补偿；
 *   3) 防抖：新值 >= 旧值立即接受；下跌 <= 9% 立即接受；下跌 > 9% 时由 RTC 持久化
 *      计数器累计，连续超过 16 次才接受（原厂一次采样内最多重试 11 轮）。
 *      充电状态不参与百分比换算（原厂只用来抑制低电告警）。
 */
#include <stdbool.h>
#include <stdint.h>

#define POWER_FILTER_RTC_MAGIC     0x50574232u /* "PWB2" */

#define POWER_BAT_EMPTY_MV         3500        /* 0% 基准电池电压 (mV) */
#define POWER_BAT_SPAN_MV          600         /* 3500..4100 mV 映射 0..100% */
#define POWER_BAT_OFFSET_MV        0           /* 原厂无固定电压补偿 */

#define POWER_DROP_FAST_PCT        9u          /* 单次下跌超过该值进入确认计数 */
#define POWER_DROP_CONFIRM_MAX     16u         /* 连续下跌确认次数上限（超过才接受） */
#define POWER_CRIT_RAW_PCT         3u          /* 低电保护快速下探原始阈值 (%) */

/* 跨深睡持久化的电量滤波状态（放置于 RTC_DATA_ATTR）。 */
typedef struct {
    uint32_t magic;
    uint16_t vbat_mv;        /* 最近一次电池电压 (mV) */
    uint8_t disp_pct;        /* 对外显示的电量百分比 (0..100) */
    uint8_t drop_streak;     /* 连续大幅下跌确认计数（对应原厂 low_cnt） */
    uint8_t valid;           /* 1 = 状态有效 */
} power_filter_rtc_t;

/* 单次开机周期内的易失运行时上下文（冷启动/深睡唤醒时清零）。 */
typedef struct {
    bool first_after_boot;   /* 本次开机后尚未完成首次采样 */
} power_filter_run_t;

/* 按原厂线性公式将电池电压 (mV) 换算为 0..100%。 */
uint8_t power_filter_raw_percent(int vbat_mv);

/* 开机初始化运行期上下文，并在 RTC 状态无效时复位持久化状态。 */
void power_filter_boot_init(power_filter_rtc_t *rtc, power_filter_run_t *run);

/* 喂入一次有效电池电压 (mV)，返回显示电量 (0..100)。 */
uint8_t power_filter_update(power_filter_rtc_t *rtc,
                            power_filter_run_t *run,
                            int vbat_mv,
                            bool charging,
                            uint64_t now_ms);

/* 当前是否处于“大幅下跌待确认”状态（原厂此时会在同一采样周期内重试 ADC）。 */
bool power_filter_drop_pending(const power_filter_rtc_t *rtc);
