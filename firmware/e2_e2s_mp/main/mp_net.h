#pragma once
/* mp_net.h — 设备 WiFi STA 联网：自动对时（SNTP）+ 获取今日天气（Open-Meteo）。
 *
 * 配置通过 BLE 0x7D 写入 /sdcard/mp/wifi.txt（ssid/pass/lat/lon/city/tz），
 * 之后设备在开机、进入「今日天气」或保存配置时自动连接该 WiFi 并更新。
 * 网络操作在独立任务中执行，SD 写入与系统时间更新回到 app 任务（mp_net_poll）。 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 保存 BLE 0x7D 下发的 WiFi/位置配置并触发一次联网同步。
 * 返回 0 成功，-1 参数/保存失败。 */
int mp_net_save_config(const uint8_t *data, uint16_t len);

/* 请求一次联网同步（force=false 时 60 秒内不重复触发）。仅 app 任务调用。 */
void mp_net_request_sync(bool force);

/* app 任务主循环调用：开机自动同步调度与挂起请求处理。 */
void mp_net_tick(uint32_t now_ms);

/* app 任务主循环调用：消费网络任务结果（更新时间、保存天气、刷新界面）。 */
void mp_net_poll(void);

/* 当前是否有联网同步任务在进行或挂起。 */
bool mp_net_busy(void);

/* 当前联网状态文案（UTF-8，用于天气页与网页提示）。 */
const char *mp_net_status_text(void);

/* BLE 0x7E：扫描附近 2.4 GHz WiFi，按信号强度返回换行分隔的 SSID 列表。
 * 返回 0 成功（out 为 UTF-8 文本），-1 失败或当前 WiFi 通道被占用。仅 app 任务调用。 */
int mp_net_scan_ssids(char *out, size_t cap);
