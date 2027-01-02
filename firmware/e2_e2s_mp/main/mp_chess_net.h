#pragma once
/* mp_chess_net.h — 两台喵喵机 WiFi 直连象棋通道（无需手机/路由器）。
 *
 * 主机（执红）开启热点 MPP-E2-CHESS 并监听 TCP 33333；加入方（执黑）连接该热点
 * 并连到 192.168.4.1:33333。连接后双方交换走子（0x01 from to）与重开（0x02）。
 * 网络任务只收包并置事件，棋局状态更新在 app 任务（mp_chess_link_poll）。 */
#include <stdbool.h>
#include <stdint.h>

/* 启动直连：role 0=主机(红) 1=加入(黑)。返回 0 成功，-1 失败/忙。 */
int mp_chess_link_start(uint8_t role);

/* 停止直连并关闭热点/连接（app 任务上下文）。 */
void mp_chess_link_stop(void);

/* 当前是否已启动连接任务（用于阻止与天气联网/上传热点并发）。 */
bool mp_chess_link_busy(void);

/* 连接状态：0 空闲，1 启动中，2 等待对方/正在连接，3 已连接，4 失败/断开。 */
uint8_t mp_chess_link_state(void);

/* 状态文案（UTF-8）。 */
const char *mp_chess_link_status_text(void);

/* 发送一步走子/重开请求（已连接时有效）。返回 0 成功，-1 失败。 */
int mp_chess_link_send_move(uint8_t from, uint8_t to);
int mp_chess_link_send_reset(void);

/* app 任务主循环调用：消费收到的远端走子/重开事件并刷新界面。 */
void mp_chess_link_poll(void);
