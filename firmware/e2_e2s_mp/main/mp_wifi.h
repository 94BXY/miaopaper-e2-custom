#pragma once
/* mp_wifi.h — 按需 WiFi SoftAP + HTTP 上传通道（与 BLE 上传二选一，刷机仍走 BLE）。
 *
 * 生命周期：
 *   - 默认不开启，不占射频与内存；
 *   - App 通过 BLE 0x6D cmd=1 请求开启 -> 启动 SoftAP（SSID/密码固定，IP 192.168.4.1:80）；
 *   - App 通过 HTTP 上传书/字库/锁屏图/媒体（音乐、词书、词书音频、TTS 模型）/对时；
 *   - 无 HTTP 活动满 MP_WIFI_IDLE_TIMEOUT_MS 自动关闭，或 BLE 0x6D cmd=2 立即关闭。
 *
 * 线程模型：HTTP 服务器在自己的任务里收包，所有 SD/mp_store 写入都通过
 * mp_wifi_call() 投递给 app 任务执行（mp_wifi_poll() 在 mp_app_run 主循环里调用），
 * 保证 mp_store 仍然单任务访问。mp_wifi_stop()/mp_wifi_tick()/mp_wifi_ble_ctrl()
 * 只能在 app 任务里调用。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mp_ble.h"

#define MP_WIFI_OP_CTRL 0x6Du

#define MP_WIFI_SSID "MPP_E2S-AP"
#define MP_WIFI_PASS "12345678"
#define MP_WIFI_IP0 192
#define MP_WIFI_IP1 168
#define MP_WIFI_IP2 4
#define MP_WIFI_IP3 1
#define MP_WIFI_PORT 80

/* 无 HTTP 请求满 3 分钟自动关闭 SoftAP（上传中的每个分片都会续期）。 */
#define MP_WIFI_IDLE_TIMEOUT_MS 180000u

/* 通知 app 任务有新 HTTP 请求等待处理（由 mp_app_boot 设置）。 */
void mp_wifi_set_wake_cb(void (*cb)(void));

/* 在 app 任务主循环里每轮调用：执行 HTTP 任务投递过来的 SD 写入任务。 */
void mp_wifi_poll(void);

/* 开启/关闭 SoftAP + HTTP 服务（app 任务上下文；start 失败返回非 0）。 */
int mp_wifi_start(void);
void mp_wifi_stop(void);
bool mp_wifi_running(void);

/* app 任务每秒调用：空闲超时自动关闭。 */
void mp_wifi_tick(uint32_t now_ms);

/* BLE 0x6D 控制包处理（app 任务上下文，内部用 mp_ble_notify 回包）：
 *   data[0] = 0 查询 / 1 开启 / 2 关闭
 *   回包：[0x6D][st][running][ip4][port u16 BE][ssid_len][ssid][pw_len][pw] */
void mp_wifi_ble_ctrl(const mp_ble_req_t *req);
