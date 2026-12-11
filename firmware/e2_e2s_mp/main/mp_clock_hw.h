#pragma once
/* mp_clock_hw.h — ESP32-S3 RTC 慢时钟自适应预热与切换（独立于 POSIX 模拟器）。 */
#include <stdbool.h>

/* 在外设并发初始化之前预使能外部 32.768 kHz 晶振，利用 SD/屏幕初始化期间自然稳定起振。 */
void mp_clock_hw_kick_xtal32k(void);

/* 在首帧上屏并行窗口后完成慢时钟最终锁定：
 *   - skip_xtal_probe 为 true 表示跨深睡已确认硬件无外部 32k 晶振，直接跳过
 *     105 ms 晶振超时探测，关闭起振驱动并精校 RC_FAST_D256；
 *   - 否则若冷启动已锁或二次探测通过 ±500 ppm 校验，切换/保持 XTAL32K 并返回 true；
 *     若仍无起振信号，确认无外部 32k 晶振后切至 RC_FAST_D256（启用休眠 NODROP 稳压），返回 false。 */
bool mp_clock_hw_finalize_slow_clk(bool skip_xtal_probe);

/* 深睡短按误触立刻回深睡且已知无外部 32k 晶振时调用：确保休眠前切换回 RC_FAST_D256。 */
void mp_clock_hw_ensure_rc_fast_for_sleep(void);
