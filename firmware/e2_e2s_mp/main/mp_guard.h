/* mp_guard.h — 启动自检自动回退保险。
 *
 * 规则：非深睡唤醒的每次启动计一次“未健康启动”；若上一轮已经连续 2 次
 * 没能走到主循环第一轮（panic / WDT / 卡死在初始化），本次启动即自动调用
 * recovery_stock_commit() 把 otadata 切回原厂槽并重启，无需人工按键。
 *
 * 状态存 RTC_NOINIT（软复位/看门狗复位保留、掉电清零），带魔数校验：
 *   - 正常进入主循环第一轮后立刻清零；
 *   - 自动回退提交成功后同样清零再重启，所以之后重新刷自制固件不会
 *     继承旧的失败计数；
 *   - 提交失败（原厂槽无效/写失败）也清零并继续本次启动，绝不循环重启；
 *   - 深睡唤醒（ESP_RST_DEEPSLEEP）不计数也不触发。
 */
#pragma once
#include <stdbool.h>

/* app_main 在 mp_app_early_wake_check() 之后尽早调用。可能不返回（自动回退后重启）。 */
void mp_guard_boot_check(void);

/* mp_app_run 第一轮循环末尾调用：标记本次启动健康并清零计数。幂等。 */
void mp_guard_mark_healthy(void);

/* 诊断：当前累计的连续未健康启动次数（0..2）；深睡唤醒/初始化前返回 0。 */
int mp_guard_bad_boots(void);

/* 诊断：本次启动是否由保险触发并成功切回了原厂槽（重启前为 true，通常只留在日志里）。 */
bool mp_guard_auto_recovered(void);

/* 启动自检看门狗：在 mp_guard_boot_check() 之后立刻调用。
 * 若 seconds 秒内没有走到 mp_guard_mark_healthy()（主循环第一轮），就强制 esp_restart()。
 * 作用：把“卡死不动”也变成一次“未健康启动”，让上面那套连续 2 次自动回退原厂槽的
 * 机制对 hang（而不只是 panic）同样生效。健康后自动退出，永远不再干预。 */
void mp_guard_arm_selftest(unsigned seconds);