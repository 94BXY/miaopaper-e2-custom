#pragma once
/* mp_custom.h — 定制四合一核心模块（四卡片桌面 / 原版手感背单词 / 静态省电音乐 / 3槽壁纸 / 5款时钟表盘）。
 *
 * 与模拟器 sim_os.js 1:1 对齐：
 *   - 主桌面：四卡片【单词】【小说】【音乐】【设置】
 *   - 背单词：看英想中 / 看中想英强反白区分 + 胶囊键发音 + 左右翻例句 + 点○/×揭晓解释 + 长按○/×改判 + 长按左键退出
 *   - 小说：10/12/14px 三档点阵字号 + 圆键下一页 / 叉键上一页 / 左右键调字号 / 胶囊键退出
 *   - 音乐：纯静态零动图省电黑胶界面（零逐秒刷屏）
 *   - 锁屏：3 张壁纸槽 + 5 款时钟表盘（极简大字 / 壁纸悬浮卡 / 复古电子表 / 国风书斋历 / 极客仪表盘）
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mp_ui.h"

/* ---------------- 定制界面状态（驻留 .bss，不占主任务栈） ---------------- */
typedef struct {
    /* 主桌面四卡片：0=单词 1=小说 2=音乐 3=设置 */
    uint8_t home_sel;

    /* 3 槽壁纸与 5 款时钟表盘 */
    uint8_t wp_preview_slot;     /* 0..2 */
    uint8_t clock_preview_style; /* 0..4 */
    uint8_t lock_show_time;      /* 锁屏下短按右键 -> 1 显示时间，超时或再按回壁纸 */
    uint32_t lock_time_until_ms; /* 自动切回壁纸的截止时间 */

    /* 背单词状态 */
    uint8_t vocab_book_sel;      /* 0..2=内置词书, 3=生词本 */
    uint8_t vocab_cur_book;
    uint8_t vocab_queue[32];     /* 存储全局词索引 (book<<4 | idx) */
    uint8_t vocab_queue_len;
    uint8_t vocab_queue_init;
    uint8_t vocab_queue_pos;
    uint8_t vocab_sub_page;      /* 0=主词卡, 1=例句1, 2=例句2 */
    uint8_t vocab_answered;      /* 0=未作答, 1=已揭晓答案 */
    uint8_t vocab_choice;        /* 0=none, 1=known, 2=wrong */
    uint8_t vocab_edited;        /* 0=初判, 1=长按改为认识, 2=长按改为不认识 */
    uint16_t vocab_known_cnt;
    uint16_t vocab_wrong_cnt;
    uint32_t vocab_mastered_mask;/* bit i = 全局第 i 词是否已掌握 */
    uint32_t vocab_wrong_mask;   /* bit i = 全局第 i 词是否在生词本 */

    /* 音乐播放器状态（纯静态零动图省电） */
    uint8_t music_sel;
    uint8_t music_idx;
    uint8_t music_playing;
    uint8_t music_volume;        /* 0..100, 步进 10 */
    uint8_t music_mode;          /* 0=列表循环 1=单曲循环 2=随机播放 */

    /* 工具箱 */
    uint8_t toolbox_sel;
    uint8_t clock_plain;         /* 1=隐藏时钟：纯表盘，无任何切换提示 */

    /* 番茄钟 */
    uint8_t pomo_focus_min;      /* 15/25/45/60 */
    uint8_t pomo_is_break;       /* 0=专注 1=休息 */
    uint8_t pomo_running;
    uint8_t pomo_done_cnt;       /* 已完成专注轮数 */
    uint16_t pomo_last_sec;      /* 上次显示的剩余秒，变化时触发局刷 */
    uint32_t pomo_remaining_ms;
    uint32_t pomo_last_tick_ms;

    /* 计算器 */
    uint8_t calc_row;
    uint8_t calc_col;
    uint8_t calc_has_acc;
    uint8_t calc_err;
    char calc_op;                /* '+','-','*','/' 或 0 */
    char calc_input[12];
    int64_t calc_acc;

    /* 锁屏前所在屏幕，用于长按右键解锁精准恢复 */
    uint8_t lock_prev_screen;
} mp_custom_state_t;

extern mp_custom_state_t mp_custom;

void mp_custom_init(void);
void mp_custom_rescan_media(void);

/* 5 款时间样式名称与壁纸槽名称 */
const char *mp_custom_clock_name(uint8_t style);
const char *mp_custom_font_label(uint8_t px);

/* 单词会话操作 */
bool mp_custom_vocab_start(uint8_t book_sel);
void mp_custom_vocab_commit_next(void);
uint8_t mp_custom_vocab_wrong_count(void);
uint8_t mp_custom_vocab_book_count(void);
const char *mp_custom_vocab_current_word(void);

/* 音乐曲目信息、播放与删除 */
uint8_t mp_custom_music_count(void);
void mp_custom_music_play_idx(uint8_t idx);
bool mp_custom_music_delete_idx(uint8_t idx);
void mp_custom_music_resume_restore(void);
void mp_custom_music_resume_save(void);
void mp_custom_wp_rotate(void);
bool mp_custom_vocab_delete_idx(uint8_t book_sel);

/* 渲染器（全部纯 C，写入 250x122 1bpp 逻辑帧 fb） */
void mp_custom_render_home(uint8_t *fb, const mp_ui_state_t *st, uint16_t book_count);
void mp_custom_render_vocab_books(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_render_vocab_study(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_render_vocab_summary(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_render_music_list(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_render_music_play(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_render_wp_setting(uint8_t *fb, const mp_ui_state_t *st,
                                 const uint8_t *slot_img, bool slot_valid);
void mp_custom_render_clock_setting(uint8_t *fb, const mp_ui_state_t *st,
                                    const uint8_t *wp_img, bool wp_valid);
void mp_custom_render_lock(uint8_t *fb, const mp_ui_state_t *st,
                           const uint8_t *wp_img, bool wp_valid);

/* 工具箱（主桌面进入）：单词 / 番茄钟 / 计算器 */
void mp_custom_render_toolbox(uint8_t *fb, const mp_ui_state_t *st);

/* 番茄钟 / 计算器（工具箱进入） */
void mp_custom_pomo_enter(void);
void mp_custom_pomo_key(uint8_t key, bool is_long);
bool mp_custom_pomo_tick(uint32_t now_ms);
void mp_custom_render_pomodoro(uint8_t *fb, const mp_ui_state_t *st);
void mp_custom_calc_enter(void);
void mp_custom_calc_key(uint8_t key, bool is_long);
void mp_custom_render_calculator(uint8_t *fb, const mp_ui_state_t *st);

/* 安全只读探测原厂槽与 /sdcard/bk（BLE 0x60..0x62，绝不写入任何字节） */
int mp_custom_ble_probe(uint8_t op, const uint8_t *data, uint8_t len,
                        uint8_t *resp, uint16_t resp_cap, uint16_t *resp_len);

/* 通用 SD 媒体上传会话（BLE 0x65..0x67 与 WiFi HTTP 共用，均须在 app 任务里调用）。
 * dir_id: 0=/sdcard/music 1=/sdcard/vocab 2=/sdcard/vocab_audio 3=/sdcard/mp/tts。
 * 返回 0 成功；非 0 为 mp_ble.h 的 MP_ST_*（0xFD 参数、0xFC SD 写失败、0xFE 无会话）。 */
int mp_custom_up_begin(uint8_t dir_id, uint32_t total, const char *name);
int mp_custom_up_write(const uint8_t *data, size_t len);
int mp_custom_up_end(uint32_t *written);
void mp_custom_up_abort(void);
