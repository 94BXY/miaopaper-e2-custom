#pragma once
/* mp_extra.h — 扩展应用组（工具 / 游戏 / 休闲 / 诗书 / 闹钟）。
 *
 * 全部复用同一屏幕 MP_SCREEN_EXTRA：mp_app 只负责进入、转发按键与调用渲染，
 * 各小应用的状态与绘制集中在 mp_extra.c，避免污染主状态机。 */
#include <stdbool.h>
#include <stdint.h>

#include "mp_ui.h"

typedef enum {
    MP_EX_COUNTDOWN = 0,  /* 倒计时 */
    MP_EX_STOPWATCH,      /* 秒表 */
    MP_EX_CALENDAR,       /* 万年历 */
    MP_EX_DEVINFO,        /* 设备信息 */
    MP_EX_ALARM,          /* 闹钟 */
    MP_EX_2048,           /* 2048 */
    MP_EX_SOKOBAN,        /* 推箱子 */
    MP_EX_GUESS,          /* 猜数字 */
    MP_EX_MINES,          /* 扫雷 */
    MP_EX_GOMOKU,         /* 五子棋（15x15） */
    MP_EX_XIANGQI,        /* 中国象棋（本地双人 / 联机） */
    MP_EX_ANSWER,         /* 答案之书 */
    MP_EX_LOTS,           /* 抽签 */
    MP_EX_COIN,           /* 掷硬币 */
    MP_EX_DICE,           /* 掷骰子 */
    MP_EX_RIDDLE,         /* 猜谜语 */
    MP_EX_BRAIN,          /* 脑筋急转弯 */
    MP_EX_QUOTES,         /* 名人名言 */
    MP_EX_DAILY,          /* 每日一句 */
    MP_EX_POEM,           /* 唐诗宋词 */
    MP_EX_TODAY,          /* 历史上的今天 */
    MP_EX_WEATHER,        /* 今日天气（手机推送） */
    MP_EX_GO,             /* 围棋（9x9 本地双人） */
    MP_EX_COUNT
} mp_extra_app_t;

/* 进入某个扩展应用（app_id 取 mp_extra_app_t）。 */
void mp_extra_enter(uint8_t app_id);

/* 按键转发：key 为 input.h 的 KEY_*，is_long 表示长按。 */
void mp_extra_key(uint8_t key, bool is_long);

/* 周期 tick（倒计时/秒表刷新）；返回 true 表示界面需要重绘。 */
bool mp_extra_tick(uint32_t now_ms);

/* 渲染当前扩展应用到 250x122 逻辑帧。 */
void mp_extra_render(uint8_t *fb, const mp_ui_state_t *st);

/* 当前是否在倒计时/秒表/联机象棋对局中（用于阻止深睡）。 */
bool mp_extra_busy(void);

/* 联机象棋：应用远端（对方）走子。返回 0 成功，1 非法/非对局，2 未在联机模式。 */
int mp_extra_chess_remote(uint8_t from, uint8_t to);

/* 同上，供设备 WiFi 直连通道调用（不受手机桥接模式限制）。 */
int mp_extra_chess_remote_net(uint8_t from, uint8_t to);

/* WiFi 直连对局重开（保持执子方，重置棋盘）。 */
void mp_extra_chess_reset_online(void);

/* 退出扩展应用时清理（关闭 WiFi 直连通道）。 */
void mp_extra_exit(void);

/* 联机象棋：设置本机执子方（1=红 2=黑）并重置棋局。返回 0 成功，1 参数错误，2 未在联机模式。 */
int mp_extra_chess_set_side(uint8_t side);

/* 今日天气：手机通过 BLE 0x7C 推送 UTF-8 文本并落盘；返回 0 成功，-1 失败。 */
int mp_extra_weather_set(const uint8_t *data, uint16_t len);

/* 标记扩展应用界面需要重绘（如 WiFi 联网更新天气后）。 */
void mp_extra_invalidate(void);
