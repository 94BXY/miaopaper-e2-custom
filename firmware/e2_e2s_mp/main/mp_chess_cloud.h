#pragma once
/* mp_chess_cloud.h — 联机象棋服务器通道（WiFi + HTTPS，自动匹配房间）。
 *
 * 设备读取 /sdcard/mp/wifi.txt 连接 2.4GHz WiFi，调用线上后端 /api/quick 自动
 * 匹配红黑双方，之后轮询 /api/state 并上报 /api/move、/api/restart。
 * 网络任务只收包并置事件，棋局状态更新在 app 任务（mp_chess_cloud_poll）。 */
#include <stdbool.h>
#include <stdint.h>

int mp_chess_cloud_start(void);
void mp_chess_cloud_stop(void);
bool mp_chess_cloud_busy(void);
uint8_t mp_chess_cloud_state(void);
uint8_t mp_chess_cloud_side(void);
const char *mp_chess_cloud_status_text(void);
int mp_chess_cloud_send_move(uint8_t from, uint8_t to);
int mp_chess_cloud_send_reset(void);
void mp_chess_cloud_poll(void);
