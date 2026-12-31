#pragma once
/* mp_ltvox.h — LtVox 神经 TTS 探针：上电自检模型、实测 RTF 与堆水位并上屏。
 * 仅供测速固件使用，不进正式版。 */
#include <stdbool.h>
#include <stddef.h>

#include "stream8.h"

/* 在 app_main 最开头、任何外设初始化之前预留引擎工作区（约 91 KB 连续堆）。 */
void mp_ltvox_reserve(void);

/* 后台启动探针：立即返回，8 秒后再跑（先让正常固件把 BLE 和 UI 拉起来），
 * 把 3 段基准的 RTF 画到墨水屏并写 /sdcard/mp/bench.txt。
 * 任何一步失败都只记录并退出，绝不阻塞主流程、绝不永占主任务。 */
void mp_ltvox_bench_start(void);

/* 设置页点测速时调用：置位后由测速任务执行一次完整测速（任务不在则重建）。 */
void mp_ltvox_bench_force(void);

/* 朗读开始前调用：请走尚未开始的测速任务，归还任务栈。 */
void mp_ltvox_bench_suspend(void);

/* 朗读引擎：确保模型已映射/绑定且工作区可用（正在测速时返回 false）。 */
bool mp_ltvox_engine_ready(void);

/* 上一次引擎未就绪的原因码（ar/mm/mg/bs），供界面提示使用。 */
const char *mp_ltvox_prep_why(void);

/* 用已绑定引擎同步合成一段 UTF-8 文本，PCM 逐块交给 sink（返回非 0 中止）。
 * 返回 0 成功；-2 引擎未就绪/忙；其余为引擎错误码。 */
int mp_ltvox_say(const char *utf8, size_t len, Ch8PcmSink sink, void *user);

/* 蓝牙起不来时调用：把引擎工作区还给堆，优先保证远程 OTA 通道可用。 */
void mp_ltvox_drop_arena(void);

/* 测速任务是否还在跑（蓝牙恢复要避开，避免和测速抢内存）。 */
bool mp_ltvox_bench_running(void);
