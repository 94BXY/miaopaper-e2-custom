/* s3_port.cpp — ESP32-S3 侧的板级胶水。
 *
 * 上游把这几样东西写在 main/main.c 里（那是 C3 的板级文件，我们不用）：
 *   ch8_wide_buf / ch8_voc_buf   引擎工作区里两块被反复复用的暂存区
 *   ch8_overflow / ch8_acoustic_us  溢出标志与声学耗时统计
 *   ch8_service()   长任务里定期让出 CPU（否则 BLE/空闲任务会被饿死）
 *   ch8_preload()   C3 的 cache 预取提示；S3 没有对应硬件，留空
 *   ch8_flow_stage() 上游用来给“起播时机”记账，我们这边由应用自己做，留空
 *
 * 与上游的唯一差别：ch8_voc_buf 只保留 FlowHead（W=20 时 20*39*4 = 3,120 B）。
 * 上游的 RenderTables（damp/win/pulse 共 6.7 KB）不再拷进 RAM —— v25 的
 * 声码器就是直接读 flash 里的这几张表，速度相同；面板缓存（cache_panel）
 * 在 S3 上未启用，也不需要这块空间。这样静态占用从 13,824 B 降到 3,120 B，
 * 把开机堆从 198 KB 拉回约 209 KB（v25 是 212 KB）。
 */
#include <stdint.h>
#include <stddef.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "c3_arena.h"

uint8_t *ch8_wide_buf = nullptr;
alignas(16) uint8_t ch8_voc_buf[3120];   /* sizeof(FlowHead) at CH8_WIDE_FRAMES=20 */
int ch8_overflow = 0;
int64_t ch8_acoustic_us = 0;
/* 运行时内核开关：0 = PIE（出厂行为），1 = 纯 C 标量点积。
 * 只有测试台会改它，喵喵机固件里恒为 0。 */
int ch8_force_c = 0;

/* C3 用 cache_hal_preload 把下一块权重面板提前拉进 cache。S3 的
 * cache 没有预取接口，这里保持函数存在但不做事（调用方仍按原逻辑走）。 */
void ch8_preload(const void *data, unsigned bytes)
{
    (void)data;
    (void)bytes;
}

/* 上游用这个钩子记录“语言段长度 / 声码器批次”来算起播预填量。
 * 我们的播放侧由 mp_audio 自己管，这里先留空，需要时再加计时。 */
void ch8_flow_stage(int kind, int n)
{
    (void)kind;
    (void)n;
}

/* 每 500 ms 让出一个 tick：合成的循环可能连续跑几秒，
 * 不让出的话 BLE 协议栈和空闲任务在单核上会被拖住。 */
void ch8_service(void)
{
    static int64_t last_yield;
    const int64_t t = esp_timer_get_time();
    if (t - last_yield >= 500000) {
        vTaskDelay(1);
        last_yield = t;
    }
}
