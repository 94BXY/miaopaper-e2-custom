/* mp_extra.c — 扩展应用组：工具（倒计时/秒表/万年历/设备信息/闹钟）、
 * 游戏（2048/推箱子/猜数字/扫雷/五子棋）、休闲（答案之书/抽签/掷硬币/掷骰子/
 * 猜谜语/脑筋急转弯）、诗书（名人名言/每日一句/唐诗宋词/历史上的今天）。
 *
 * 全部绘制到 250x122 1bpp 逻辑帧；状态集中在单一静态结构体，零动态分配。 */
#include "mp_extra.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef ESP_PLATFORM
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#endif

#include "gfx.h"
#include "input.h"
#include "mp_audio.h"
#include "mp_custom.h"
#include "mp_font.h"
#include "mp_store.h"
#include "mp_xiangqi.h"
#include "mp_net.h"
#include "mp_chess_net.h"
#include "mp_chess_cloud.h"
#include "rc_common.h"

#ifdef ESP_PLATFORM
#include "mp_ble.h"
#endif

#define GOMOKU_N 15
#define GOMOKU_CELLS (GOMOKU_N * GOMOKU_N)

/* ---------------- 状态 ---------------- */
typedef struct {
    uint8_t app;
    uint8_t sel;
    uint8_t sub;
    uint8_t run;
    uint32_t ms;
    uint32_t last_ms;
    uint32_t lap_ms;
    uint8_t preset;
    uint16_t year;
    uint8_t month, day;

    /* 2048 */
    uint16_t b[16];
    uint32_t score;
    uint8_t over;

    /* 推箱子 / 通用小地图 */
    uint8_t map[48];
    uint8_t px, py;

    /* 扫雷 */
    uint16_t mine[81];
    uint8_t cur_x, cur_y, opened, flag_mode;

    /* 五子棋（15x15 标准棋盘） */
    uint8_t go[GOMOKU_CELLS];
    uint8_t gx, gy, turn, gdone, gwin;

    /* 中国象棋 */
    xq_state_t xq;
    uint8_t xq_started;   /* 0=模式选择页 1=对局中 */
    uint8_t xq_dirty;     /* 远端走子后置 1，由 tick 触发重绘 */
    uint8_t xq_side_pref; /* 联机本机执子方预设：0/1=红 2=黑 */
    uint8_t xq_wifi;      /* 0=未启用 1=WiFi主机(红) 2=WiFi加入(黑) */

    /* 猜数字 */
    uint8_t gnum, guess, tries;

    /* 围棋（9x9） */
    uint8_t go_b[81];
    uint8_t go_prev[81];
    uint8_t go_turn, go_cx, go_cy;
    uint8_t go_done, go_passes, go_prev_ok;
    uint8_t go_cap_b, go_cap_w, go_sb, go_sw;

    /* 文本卡片 */
    uint8_t item;
    uint32_t seed;
} ex_state_t;

static ex_state_t ex;
static char s_weather[192];

static void weather_load(void)
{
    s_weather[0] = '\0';
    FILE *f = fopen("/sdcard/mp/weather.txt", "rb");
    if (!f) return;
    size_t n = fread(s_weather, 1, sizeof(s_weather) - 1u, f);
    fclose(f);
    s_weather[n] = '\0';
}

int mp_extra_weather_set(const uint8_t *data, uint16_t len)
{
    if (!data || len == 0u) return -1;
    size_t n = len;
    if (n > sizeof(s_weather) - 1u) n = sizeof(s_weather) - 1u;
    memcpy(s_weather, data, n);
    s_weather[n] = '\0';
    while (n > 0u && (s_weather[n - 1] == '\r' || s_weather[n - 1] == '\n')) {
        s_weather[--n] = '\0';
    }
    (void)mkdir("/sdcard/mp", 0775);
    FILE *f = fopen("/sdcard/mp/weather.txt", "wb");
    if (!f) return -1;
    (void)fwrite(s_weather, 1, n, f);
    fclose(f);
    return 0;
}

void mp_extra_invalidate(void)
{
    ex.xq_dirty = 1;
}

static uint32_t ex_rnd(void)
{
    uint32_t x = ex.seed ? ex.seed : 0x1234567u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    ex.seed = x;
    return x;
}

/* ---------------- 绘图辅助 ---------------- */
static void ex_status(uint8_t *fb, const mp_ui_state_t *st, const char *title)
{
    mp_utf8_draw_px(fb, 8, 3, title, 12, 150, 1);
    mp_ui_battery(fb, MP_BATT_X, MP_BATT_Y, st->battery, st->battery_valid, st->charging);
    gfx_hline(fb, 0, MP_FB_W - 1, MP_RULE_Y, 1);
}

static void ex_hint(uint8_t *fb, const char *s)
{
    gfx_hline(fb, 0, MP_FB_W - 1, 103, 1);
    mp_utf8_draw_center_px(fb, 107, s, 10, 1);
}

static int ex_utf8_step(const uint8_t *p, uint32_t *cp)
{
    if (p[0] < 0x80u) { *cp = p[0]; return 1; }
    if ((p[0] & 0xE0u) == 0xC0u && p[1]) {
        *cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
        return 2;
    }
    if ((p[0] & 0xF0u) == 0xE0u && p[1] && p[2]) {
        *cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) |
              (uint32_t)(p[2] & 0x3Fu);
        return 3;
    }
    *cp = '?';
    return 1;
}

static void ex_wrap(uint8_t *fb, int x, int y, const char *s, uint8_t px,
                    int max_w, int line_h, int max_lines, int black)
{
    if (!s || max_lines <= 0) return;
    const uint8_t *p = (const uint8_t *)s;
    int lines = 0;
    char lbuf[128];
    while (*p && lines < max_lines) {
        int li = 0, w = 0;
        while (*p) {
            if (*p == '\r') { p++; continue; }
            if (*p == '\n') { p++; break; }
            uint32_t cp = 0;
            int nb = ex_utf8_step(p, &cp);
            int adv = mp_mix_char_adv(cp, px);
            if (w + adv > max_w && li > 0) break;
            if (li + nb >= (int)sizeof(lbuf) - 1) break;
            memcpy(lbuf + li, p, (size_t)nb);
            li += nb;
            w += adv;
            p += nb;
        }
        lbuf[li] = '\0';
        mp_utf8_draw_px(fb, x, y + lines * line_h, lbuf, px, max_w, black);
        lines++;
    }
}

static int days_in_month(int y, int m)
{
    static const int d[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int leap = ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0));
    return d[(m - 1) % 12] + ((m == 2 && leap) ? 1 : 0);
}

/* 0=周日 .. 6=周六 */
static int weekday_sun(uint16_t y, int m, int d)
{
    if (m < 3) { m += 12; y--; }
    int k = y % 100, j = y / 100;
    int h = (d + (13 * (m + 1)) / 5 + k + k / 4 + j / 4 + 5 * j) % 7;
    return (h + 6) % 7;
}

/* ================================================================== *
 * 倒计时 / 秒表
 * ================================================================== */
static const uint8_t k_cd_presets[6] = {1, 3, 5, 10, 15, 30};

static void countdown_reset(void)
{
    ex.ms = (uint32_t)k_cd_presets[ex.preset % 6] * 60u * 1000u;
    ex.run = 0;
}

static void stopwatch_reset(void)
{
    ex.ms = 0;
    ex.lap_ms = 0;
    ex.run = 0;
}

/* ================================================================== *
 * 2048
 * ================================================================== */
static void g2048_spawn(void)
{
    int empty[16], n = 0;
    for (int i = 0; i < 16; i++) {
        if (ex.b[i] == 0) empty[n++] = i;
    }
    if (n == 0) return;
    int k = empty[ex_rnd() % (uint32_t)n];
    ex.b[k] = (ex_rnd() % 10u == 0u) ? 4u : 2u;
}

static void g2048_reset(void)
{
    memset(ex.b, 0, sizeof(ex.b));
    ex.score = 0;
    ex.over = 0;
    g2048_spawn();
    g2048_spawn();
}

static int g2048_slide(int dir)
{
    /* dir: 0 左 1 右 2 上 3 下 */
    int moved = 0;
    for (int line = 0; line < 4; line++) {
        uint16_t v[4];
        for (int i = 0; i < 4; i++) {
            int x, y;
            if (dir == 0) { x = i; y = line; }
            else if (dir == 1) { x = 3 - i; y = line; }
            else if (dir == 2) { x = line; y = i; }
            else { x = line; y = 3 - i; }
            v[i] = ex.b[y * 4 + x];
        }
        uint16_t fin[4] = {0, 0, 0, 0};
        uint8_t merged[4] = {0, 0, 0, 0};
        int fi = 0;
        for (int i = 0; i < 4; i++) {
            uint16_t x = v[i];
            if (x == 0) continue;
            if (fi > 0 && fin[fi - 1] == x && !merged[fi - 1]) {
                fin[fi - 1] = (uint16_t)(x * 2u);
                ex.score += fin[fi - 1];
                merged[fi - 1] = 1;
            } else {
                fin[fi] = x;
                merged[fi] = 0;
                fi++;
            }
        }
        for (int i = 0; i < 4; i++) {
            int x, y;
            if (dir == 0) { x = i; y = line; }
            else if (dir == 1) { x = 3 - i; y = line; }
            else if (dir == 2) { x = line; y = i; }
            else { x = line; y = 3 - i; }
            if (ex.b[y * 4 + x] != fin[i]) moved = 1;
            ex.b[y * 4 + x] = fin[i];
        }
    }
    return moved;
}

static int g2048_can_move(void)
{
    for (int i = 0; i < 16; i++) {
        if (ex.b[i] == 0) return 1;
        int x = i % 4, y = i / 4;
        if (x < 3 && ex.b[i] == ex.b[i + 1]) return 1;
        if (y < 3 && ex.b[i] == ex.b[i + 4]) return 1;
    }
    return 0;
}

static void g2048_move(int dir)
{
    if (ex.over) return;
    if (g2048_slide(dir)) {
        g2048_spawn();
        if (!g2048_can_move()) ex.over = 1;
    }
}

/* ================================================================== *
 * 推箱子（6 行 x 7 列）
 * ================================================================== */
static const char *const k_soko[6] = {
    "#######",
    "#  .  #",
    "# $#$ #",
    "# $@$ #",
    "#  .  #",
    "#######",
};

static void soko_reset(void)
{
    /* 0 空 1 墙 2 箱 3 目标 4 人 5 箱在目标 6 人在目标 */
    for (int y = 0; y < 6; y++) {
        for (int x = 0; x < 7; x++) {
            char c = k_soko[y][x];
            uint8_t v = 0;
            if (c == '#') v = 1;
            else if (c == '.') v = 3;
            else if (c == '$') v = 2;
            else if (c == '@') { v = 4; ex.px = (uint8_t)x; ex.py = (uint8_t)y; }
            ex.map[y * 7 + x] = v;
        }
    }
}

static int soko_done(void)
{
    for (int i = 0; i < 42; i++) {
        if (ex.map[i] == 2) return 0;
    }
    return 1;
}

static void soko_move(int dx, int dy)
{
    int nx = (int)ex.px + dx, ny = (int)ex.py + dy;
    if (nx < 0 || ny < 0 || nx >= 7 || ny >= 6) return;
    int ni = ny * 7 + nx;
    uint8_t t = ex.map[ni];
    if (t == 1) return;
    if (t == 2 || t == 5) {
        int bx = nx + dx, by = ny + dy;
        if (bx < 0 || by < 0 || bx >= 7 || by >= 6) return;
        int bi = by * 7 + bx;
        uint8_t bt = ex.map[bi];
        if (bt == 1 || bt == 2 || bt == 5) return;
        ex.map[bi] = (bt == 3) ? 5 : 2;
        ex.map[ni] = (t == 5) ? 3 : 0;   /* 箱子离开目标格则还原目标 */
    }
    uint8_t old = ex.map[ex.py * 7 + ex.px];
    ex.map[ex.py * 7 + ex.px] = (old == 6) ? 3 : 0;
    ex.px = (uint8_t)nx;
    ex.py = (uint8_t)ny;
    ex.map[ni] = (ex.map[ni] == 3) ? 6 : 4;
}

/* ================================================================== *
 * 扫雷 9x9 / 10 雷
 * ================================================================== */
#define MINES_W 9
#define MINES_H 9
#define MINES_N 10

static void mines_reset(void)
{
    memset(ex.mine, 0, sizeof(ex.mine));
    ex.cur_x = 4;
    ex.cur_y = 4;
    ex.opened = 0;
    ex.flag_mode = 0;
    ex.sub = 0;   /* 0 进行中 1 踩雷 2 胜利 */
}

static void mines_place(int avoid)
{
    int placed = 0;
    while (placed < MINES_N) {
        int k = (int)(ex_rnd() % (MINES_W * MINES_H));
        if (k == avoid) continue;
        if (ex.mine[k] & 0x8000u) continue;
        ex.mine[k] |= 0x8000u;
        placed++;
    }
    for (int y = 0; y < MINES_H; y++) {
        for (int x = 0; x < MINES_W; x++) {
            int cnt = 0;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (dx == 0 && dy == 0) continue;
                    int nx = x + dx, ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= MINES_W || ny >= MINES_H) continue;
                    if (ex.mine[ny * MINES_W + nx] & 0x8000u) cnt++;
                }
            }
            ex.mine[y * MINES_W + x] |= (uint16_t)cnt;
        }
    }
}

static void mines_reveal(int x, int y)
{
    int stack[81];
    int sp = 0;
    stack[sp++] = y * MINES_W + x;
    while (sp > 0) {
        int k = stack[--sp];
        uint16_t v = ex.mine[k];
        if (v & 0x4000u) continue;
        if (v & 0x2000u) continue;
        if (v & 0x8000u) {
            ex.mine[k] |= 0x4000u;
            ex.sub = 1;
            continue;
        }
        ex.mine[k] |= 0x4000u;
        ex.opened++;
        if ((v & 0x0Fu) == 0) {
            int cx = k % MINES_W, cy = k / MINES_W;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    int nx = cx + dx, ny = cy + dy;
                    if (nx < 0 || ny < 0 || nx >= MINES_W || ny >= MINES_H) continue;
                    if (dx == 0 && dy == 0) continue;
                    if (!(ex.mine[ny * MINES_W + nx] & 0x4000u)) {
                        stack[sp++] = ny * MINES_W + nx;
                    }
                }
            }
        }
    }
    if (ex.sub == 0 && ex.opened >= MINES_W * MINES_H - MINES_N) ex.sub = 2;
}

/* ================================================================== *
 * 五子棋 15x15（标准大棋盘，玩家黑先，简单 AI）
 * ================================================================== */
static void gomoku_reset(void)
{
    memset(ex.go, 0, sizeof(ex.go));
    ex.gx = 7;
    ex.gy = 7;
    ex.turn = 0;
    ex.gdone = 0;
    ex.gwin = 0;
}

static int gomoku_five(int x, int y, uint8_t c)
{
    static const int dirs[4][2] = {{1, 0}, {0, 1}, {1, 1}, {1, -1}};
    for (int d = 0; d < 4; d++) {
        int cnt = 1;
        for (int s = -1; s <= 1; s += 2) {
            for (int k = 1; k < 5; k++) {
                int nx = x + dirs[d][0] * k * s;
                int ny = y + dirs[d][1] * k * s;
                if (nx < 0 || ny < 0 || nx >= GOMOKU_N || ny >= GOMOKU_N) break;
                if (ex.go[ny * GOMOKU_N + nx] != c) break;
                cnt++;
            }
        }
        if (cnt >= 5) return 1;
    }
    return 0;
}

static int gomoku_score_at(int x, int y, uint8_t c)
{
    static const int dirs[4][2] = {{1, 0}, {0, 1}, {1, 1}, {1, -1}};
    int best = 0;
    for (int d = 0; d < 4; d++) {
        int cnt = 1;
        for (int s = -1; s <= 1; s += 2) {
            for (int k = 1; k < 5; k++) {
                int nx = x + dirs[d][0] * k * s;
                int ny = y + dirs[d][1] * k * s;
                if (nx < 0 || ny < 0 || nx >= GOMOKU_N || ny >= GOMOKU_N) break;
                if (ex.go[ny * GOMOKU_N + nx] != c) break;
                cnt++;
            }
        }
        if (cnt > best) best = cnt;
    }
    return best;
}

static void gomoku_ai(void)
{
    int bx = -1, by = -1, best = -1;
    for (int y = 0; y < GOMOKU_N; y++) {
        for (int x = 0; x < GOMOKU_N; x++) {
            if (ex.go[y * GOMOKU_N + x]) continue;
            int near = 0;
            for (int dy = -1; dy <= 1 && !near; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    int nx = x + dx, ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= GOMOKU_N || ny >= GOMOKU_N) continue;
                    if (ex.go[ny * GOMOKU_N + nx]) { near = 1; break; }
                }
            }
            if (!near) continue;
            int sc = gomoku_score_at(x, y, 2) * 10 + gomoku_score_at(x, y, 1) * 8 +
                     (int)(ex_rnd() % 3u);
            if (sc > best) { best = sc; bx = x; by = y; }
        }
    }
    if (bx < 0) {
        for (int i = 0; i < GOMOKU_CELLS; i++) {
            if (!ex.go[i]) { bx = i % GOMOKU_N; by = i / GOMOKU_N; break; }
        }
    }
    if (bx >= 0) {
        ex.go[by * GOMOKU_N + bx] = 2;
        if (gomoku_five(bx, by, 2)) {
            ex.gdone = 1;
            ex.gwin = 2;
        }
    }
}

/* ================================================================== *
 * 内容表：休闲 / 诗书
 * ================================================================== */
static const char *const k_answers[] = {
    "答案就在你心里", "再等等看", "值得一试", "顺其自然", "换个角度想想",
    "现在还不是时候", "勇敢去做吧", "保持耐心", "会有好结果", "别想太多",
    "相信你的直觉", "先休息一下",
};
static const char *const k_lots[] = {
    "上上签 · 心想事成", "上签 · 诸事顺遂", "中签 · 静待时机",
    "中签 · 稳中求进", "下签 · 宜守不宜攻", "上签 · 贵人相助",
};
static const char *const k_riddles[] = {
    "什么东西越洗越脏？|水",
    "什么车寸步难行？|风车",
    "什么书毛病最多？|医书",
    "什么门永远关不上？|球门",
    "什么东西有头无脚？|砖头",
    "什么河没有水？|银河",
};
static const char *const k_brain[] = {
    "什么东西越用越少？|时间",
    "什么动物天天熬夜？|熊猫",
    "什么帽子不能戴？|螺帽",
    "什么饼不能吃？|铁饼",
    "什么床不能睡？|河床",
    "什么笔不能写？|电笔",
};
static const char *const k_quotes[] = {
    "路漫漫其修远兮，吾将上下而求索。 —— 屈原",
    "纸上得来终觉浅，绝知此事要躬行。 —— 陆游",
    "天行健，君子以自强不息。 —— 《周易》",
    "读万卷书，行万里路。 —— 董其昌",
    "不积跬步，无以至千里。 —— 荀子",
    "知之者不如好之者，好之者不如乐之者。 —— 孔子",
    "业精于勤，荒于嬉。 —— 韩愈",
    "宝剑锋从磨砺出，梅花香自苦寒来。",
};
static const char *const k_daily[] = {
    "今天也要好好读书，慢慢来，比较快。",
    "把时间花在热爱的事情上，日子会发光。",
    "静下心来，听见自己内心的声音。",
    "所有的坚持，终将美好。",
    "少即是多，慢即是快。",
    "与其焦虑未来，不如专注当下。",
    "认真生活的人，运气都不会太差。",
    "愿你眼里有光，心中有暖。",
};
static const char *const k_poems[] = {
    "《静夜思》 李白|床前明月光，疑是地上霜。举头望明月，低头思故乡。",
    "《春晓》 孟浩然|春眠不觉晓，处处闻啼鸟。夜来风雨声，花落知多少。",
    "《登鹳雀楼》 王之涣|白日依山尽，黄河入海流。欲穷千里目，更上一层楼。",
    "《相思》 王维|红豆生南国，春来发几枝。愿君多采撷，此物最相思。",
    "《江雪》 柳宗元|千山鸟飞绝，万径人踪灭。孤舟蓑笠翁，独钓寒江雪。",
    "《悯农》 李绅|锄禾日当午，汗滴禾下土。谁知盘中餐，粒粒皆辛苦。",
    "《望庐山瀑布》 李白|日照香炉生紫烟，遥看瀑布挂前川。飞流直下三千尺，疑是银河落九天。",
};
static const char *const k_today[] = {
    "1969 年 · 人类首次登上月球",
    "1949 年 · 中华人民共和国成立",
    "1978 年 · 改革开放拉开序幕",
    "1903 年 · 莱特兄弟首次动力飞行",
    "1984 年 · 中国重返奥运赛场",
    "2003 年 · 中国首次载人航天飞行",
    "2008 年 · 北京奥运会开幕",
    "2016 年 · FAST 射电望远镜落成",
};

#define ARR_N(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ================================================================== *
 * 进入与按键
 * ================================================================== */
static void go_reset(void);

void mp_extra_exit(void)
{
    mp_chess_link_stop();
    mp_chess_cloud_stop();
}

void mp_extra_enter(uint8_t app_id)
{
    mp_chess_link_stop();
    mp_chess_cloud_stop();
    memset(&ex, 0, sizeof(ex));
    ex.app = app_id % MP_EX_COUNT;
    ex.seed = rc_now_ms() | 1u;
    ex.last_ms = rc_now_ms();
    switch (ex.app) {
    case MP_EX_COUNTDOWN:
        ex.preset = 1;
        countdown_reset();
        break;
    case MP_EX_STOPWATCH:
        stopwatch_reset();
        break;
    case MP_EX_CALENDAR:
        ex.year = 0;
        break;
    case MP_EX_ALARM:
        ex.sel = 0;
        break;
    case MP_EX_2048:
        g2048_reset();
        break;
    case MP_EX_SOKOBAN:
        soko_reset();
        break;
    case MP_EX_GUESS:
        ex.gnum = (uint8_t)(1u + ex_rnd() % 100u);
        ex.guess = 50;
        ex.tries = 0;
        ex.sub = 0;
        break;
    case MP_EX_MINES:
        mines_reset();
        break;
    case MP_EX_GOMOKU:
        gomoku_reset();
        break;
    case MP_EX_XIANGQI:
        ex.sub = 0;
        ex.xq_started = 0;
        ex.xq_dirty = 0;
        ex.xq_side_pref = 1;
        ex.xq_wifi = 0;
        xq_reset(&ex.xq, 0);
        break;
    case MP_EX_WEATHER:
        weather_load();
        ex.item = 0;
        mp_net_request_sync(false);
        break;
    case MP_EX_GO:
        go_reset();
        break;
    case MP_EX_COIN:
        ex.sub = 0;
        break;
    case MP_EX_DICE:
        ex.sub = 0;
        break;
    default:
        ex.item = 0;
        ex.sub = 0;
        break;
    }
}

static void ex_sel_step(int delta, int count)
{
    if (count <= 0) return;
    ex.item = (uint8_t)(((int)ex.item + delta + count * 4) % count);
    ex.sub = 0;
}

/* ================================================================== *
 * 围棋（9x9 本地双人：提子 / 禁自杀 / 简单劫 / 虚手 / 数子）
 * ================================================================== */
#define GO_N 9
#define GO_CELLS (GO_N * GO_N)

static void go_reset(void)
{
    memset(ex.go_b, 0, sizeof(ex.go_b));
    memset(ex.go_prev, 0, sizeof(ex.go_prev));
    ex.go_turn = 1;          /* 1=黑 2=白，黑先 */
    ex.go_cx = 4;
    ex.go_cy = 4;
    ex.go_done = 0;
    ex.go_passes = 0;
    ex.go_prev_ok = 0;
    ex.go_cap_b = 0;
    ex.go_cap_w = 0;
    ex.go_sb = 0;
    ex.go_sw = 0;
}

static int go_group_liberties(const uint8_t *b, int start, uint8_t *seen,
                              uint8_t *cells, int *n_out)
{
    uint8_t color = b[start];
    int head = 0, tail = 0;
    cells[tail++] = (uint8_t)start;
    seen[start] = 1;
    int libs = 0;
    static const int dx[4] = {1, -1, 0, 0};
    static const int dy[4] = {0, 0, 1, -1};
    while (head < tail) {
        int idx = cells[head++];
        int x = idx % GO_N, y = idx / GO_N;
        for (int k = 0; k < 4; k++) {
            int nx = x + dx[k], ny = y + dy[k];
            if (nx < 0 || nx >= GO_N || ny < 0 || ny >= GO_N) continue;
            int ni = ny * GO_N + nx;
            if (!b[ni]) {
                libs++;
            } else if (b[ni] == color && !seen[ni]) {
                seen[ni] = 1;
                cells[tail++] = (uint8_t)ni;
            }
        }
    }
    if (n_out) *n_out = tail;
    return libs;
}

static int go_place(int x, int y)
{
    if (ex.go_done) return 0;
    int idx = y * GO_N + x;
    if (ex.go_b[idx]) return 0;
    uint8_t tmp[GO_CELLS];
    memcpy(tmp, ex.go_b, GO_CELLS);
    tmp[idx] = ex.go_turn;
    int enemy = (ex.go_turn == 1) ? 2 : 1;
    uint8_t seen[GO_CELLS];
    uint8_t cells[GO_CELLS];
    int n = 0;
    int captured = 0;
    static const int dx[4] = {1, -1, 0, 0};
    static const int dy[4] = {0, 0, 1, -1};
    for (int k = 0; k < 4; k++) {
        int nx = x + dx[k], ny = y + dy[k];
        if (nx < 0 || nx >= GO_N || ny < 0 || ny >= GO_N) continue;
        int ni = ny * GO_N + nx;
        if (tmp[ni] != enemy) continue;
        memset(seen, 0, sizeof(seen));
        int libs = go_group_liberties(tmp, ni, seen, cells, &n);
        if (libs == 0) {
            for (int i = 0; i < n; i++) {
                tmp[cells[i]] = 0;
                captured++;
            }
        }
    }
    memset(seen, 0, sizeof(seen));
    if (go_group_liberties(tmp, idx, seen, cells, &n) == 0) {
        return 0;                /* 禁自杀 */
    }
    if (ex.go_prev_ok && memcmp(tmp, ex.go_prev, GO_CELLS) == 0) {
        return 0;                /* 简单劫 */
    }
    memcpy(ex.go_prev, ex.go_b, GO_CELLS);
    ex.go_prev_ok = 1;
    memcpy(ex.go_b, tmp, GO_CELLS);
    if (captured > 0) {
        if (ex.go_turn == 1) {
            ex.go_cap_b = (uint8_t)(ex.go_cap_b + captured);
        } else {
            ex.go_cap_w = (uint8_t)(ex.go_cap_w + captured);
        }
    }
    ex.go_passes = 0;
    ex.go_turn = (uint8_t)enemy;
    return 1;
}

static void go_score(void)
{
    int sb = 0, sw = 0;
    uint8_t seen[GO_CELLS];
    memset(seen, 0, sizeof(seen));
    for (int i = 0; i < GO_CELLS; i++) {
        if (ex.go_b[i] == 1) sb++;
        else if (ex.go_b[i] == 2) sw++;
    }
    for (int i = 0; i < GO_CELLS; i++) {
        if (ex.go_b[i] || seen[i]) continue;
        uint8_t cells[GO_CELLS];
        int head = 0, tail = 0;
        cells[tail++] = (uint8_t)i;
        seen[i] = 1;
        int tb = 0, tw = 0;
        static const int dx[4] = {1, -1, 0, 0};
        static const int dy[4] = {0, 0, 1, -1};
        while (head < tail) {
            int idx = cells[head++];
            int x = idx % GO_N, y = idx / GO_N;
            for (int k = 0; k < 4; k++) {
                int nx = x + dx[k], ny = y + dy[k];
                if (nx < 0 || nx >= GO_N || ny < 0 || ny >= GO_N) continue;
                int ni = ny * GO_N + nx;
                if (ex.go_b[ni] == 0) {
                    if (!seen[ni]) {
                        seen[ni] = 1;
                        cells[tail++] = (uint8_t)ni;
                    }
                } else if (ex.go_b[ni] == 1) {
                    tb = 1;
                } else {
                    tw = 1;
                }
            }
        }
        if (tb && !tw) sb += tail;
        else if (tw && !tb) sw += tail;
    }
    ex.go_sb = (uint8_t)sb;
    ex.go_sw = (uint8_t)sw;
}

static void go_pass(void)
{
    if (ex.go_done) return;
    ex.go_passes++;
    ex.go_prev_ok = 0;
    if (ex.go_passes >= 2u) {
        ex.go_done = 1;
        go_score();
    } else {
        ex.go_turn = (ex.go_turn == 1u) ? 2u : 1u;
    }
}

void mp_extra_key(uint8_t key, bool is_long)
{
    (void)is_long;
    switch (ex.app) {
    case MP_EX_COUNTDOWN:
        if (key == KEY_PREV || key == KEY_NEXT) {
            ex.preset = (uint8_t)((ex.preset + (key == KEY_NEXT ? 1 : 5)) % 6);
            countdown_reset();
        } else if (key == KEY_OK) {
            ex.run = ex.run ? 0u : 1u;
            ex.last_ms = rc_now_ms();
        } else if (key == KEY_MENU) {
            countdown_reset();
        }
        break;
    case MP_EX_STOPWATCH:
        if (key == KEY_OK) {
            ex.run = ex.run ? 0u : 1u;
            ex.last_ms = rc_now_ms();
        } else if (key == KEY_MENU) {
            stopwatch_reset();
        } else if (key == KEY_FUNC) {
            ex.lap_ms = ex.ms;
        }
        break;
    case MP_EX_CALENDAR:
        if (key == KEY_PREV) {
            if (ex.month <= 1) { ex.month = 12; ex.year = (uint16_t)(ex.year - 1); }
            else ex.month--;
        } else if (key == KEY_NEXT) {
            if (ex.month >= 12) { ex.month = 1; ex.year = (uint16_t)(ex.year + 1); }
            else ex.month++;
        } else if (key == KEY_OK) {
            ex.year = 0; /* 回到今天（由 st 填充） */
        }
        break;
    case MP_EX_ALARM:
        if (key == KEY_PREV) ex.sel = (uint8_t)((ex.sel + 2u) % 3u);
        else if (key == KEY_NEXT) ex.sel = (uint8_t)((ex.sel + 1u) % 3u);
        else if (key == KEY_OK) {
            if (ex.sel == 0) mp_settings.alarm_hour = (uint8_t)((mp_settings.alarm_hour + 1u) % 24u);
            else if (ex.sel == 1) mp_settings.alarm_min = (uint8_t)((mp_settings.alarm_min + 1u) % 60u);
            else mp_settings.alarm_enabled = mp_settings.alarm_enabled ? 0u : 1u;
        } else if (key == KEY_MENU) {
            if (ex.sel == 0) mp_settings.alarm_hour = (uint8_t)((mp_settings.alarm_hour + 23u) % 24u);
            else if (ex.sel == 1) mp_settings.alarm_min = (uint8_t)((mp_settings.alarm_min + 59u) % 60u);
            else mp_settings.alarm_enabled = mp_settings.alarm_enabled ? 0u : 1u;
        } else if (key == KEY_FUNC) {
            (void)mp_settings_save();
        }
        if (key == KEY_PREV || key == KEY_NEXT || key == KEY_OK ||
            key == KEY_MENU || key == KEY_FUNC) {
            (void)mp_settings_save();
        }
        break;
    case MP_EX_2048:
        if (key == KEY_PREV) g2048_move(0);
        else if (key == KEY_NEXT) g2048_move(1);
        else if (key == KEY_OK) g2048_move(2);
        else if (key == KEY_MENU) g2048_move(3);
        else if (key == KEY_FUNC) g2048_reset();
        break;
    case MP_EX_SOKOBAN:
        if (key == KEY_PREV) soko_move(-1, 0);
        else if (key == KEY_NEXT) soko_move(1, 0);
        else if (key == KEY_OK) soko_move(0, -1);
        else if (key == KEY_MENU) soko_move(0, 1);
        else if (key == KEY_FUNC) soko_reset();
        break;
    case MP_EX_GUESS:
        if (key == KEY_PREV) ex.guess = (uint8_t)(ex.guess > 1 ? ex.guess - 1 : 1);
        else if (key == KEY_NEXT) ex.guess = (uint8_t)(ex.guess < 100 ? ex.guess + 1 : 100);
        else if (key == KEY_OK && ex.sub == 0) {
            ex.tries++;
            if (ex.guess == ex.gnum) ex.sub = 1;
            else if (ex.guess < ex.gnum) ex.sub = 2;
            else ex.sub = 3;
        } else if (key == KEY_MENU) {
            ex.gnum = (uint8_t)(1u + ex_rnd() % 100u);
            ex.guess = 50;
            ex.tries = 0;
            ex.sub = 0;
        }
        break;
    case MP_EX_MINES:
        if (key == KEY_PREV) ex.cur_x = (uint8_t)((ex.cur_x + MINES_W - 1) % MINES_W);
        else if (key == KEY_NEXT) ex.cur_x = (uint8_t)((ex.cur_x + 1) % MINES_W);
        else if (key == KEY_MENU) ex.cur_y = (uint8_t)((ex.cur_y + 1) % MINES_H);
        else if (key == KEY_FUNC) ex.flag_mode = ex.flag_mode ? 0u : 1u;
        else if (key == KEY_OK && ex.sub == 0) {
            int k = ex.cur_y * MINES_W + ex.cur_x;
            if (ex.flag_mode) {
                if (!(ex.mine[k] & 0x4000u)) ex.mine[k] ^= 0x2000u;
            } else if (!(ex.mine[k] & 0x2000u) && !(ex.mine[k] & 0x4000u)) {
                if (ex.opened == 0 && (ex.mine[k] & 0x0Fu) == 0) {
                    int any = 0;
                    for (int i = 0; i < 81; i++) if (ex.mine[i] & 0x8000u) any = 1;
                    if (!any) mines_place(k);
                }
                mines_reveal(ex.cur_x, ex.cur_y);
            }
        }
        break;
    case MP_EX_GOMOKU:
        if (ex.gdone) {
            if (key == KEY_FUNC) gomoku_reset();
            break;
        }
        if (key == KEY_PREV) ex.gx = (uint8_t)((ex.gx + GOMOKU_N - 1) % GOMOKU_N);
        else if (key == KEY_NEXT) ex.gx = (uint8_t)((ex.gx + 1) % GOMOKU_N);
        else if (key == KEY_MENU) ex.gy = (uint8_t)((ex.gy + 1) % GOMOKU_N);
        else if (key == KEY_FUNC) gomoku_reset();
        else if (key == KEY_OK && ex.turn == 0) {
            int k = ex.gy * GOMOKU_N + ex.gx;
            if (ex.go[k] == 0) {
                ex.go[k] = 1;
                if (gomoku_five(ex.gx, ex.gy, 1)) {
                    ex.gdone = 1;
                    ex.gwin = 1;
                } else {
                    gomoku_ai();
                }
            }
        }
        break;
    case MP_EX_XIANGQI:
        if (!ex.xq_started) {
            if (key == KEY_PREV) {
                ex.sub = (uint8_t)((ex.sub + 3u) % 4u);
            } else if (key == KEY_NEXT || key == KEY_MENU) {
                ex.sub = (uint8_t)((ex.sub + 1u) % 4u);
            } else if (key == KEY_OK) {
                if (ex.sub == 0u) {
                    ex.xq_wifi = 0;
                    xq_reset(&ex.xq, 0);
                } else if (ex.sub == 3u) {
                    ex.xq_wifi = 3;
                    xq_reset(&ex.xq, 1u);
                    ex.xq.side = 1u;
                    (void)mp_chess_cloud_start();
                } else {
                    ex.xq_wifi = ex.sub;         /* 1=主机(红) 2=加入(黑) */
                    xq_reset(&ex.xq, 1u);
                    ex.xq.side = (ex.sub == 1u) ? 1u : 2u;
                    if (ex.xq.side == 2u) {
                        ex.xq.cx = 4;
                        ex.xq.cy = 2;
                    }
                    (void)mp_chess_link_start((ex.sub == 1u) ? 0u : 1u);
                }
                ex.xq_started = 1;
                ex.xq_dirty = 1;
            }
            break;
        }
        /* 键位：◀左 ▶右 ○上 ×下 ▭落子/选子，长按 ▭ 重开，长按 × 退出。 */
        if ((key == KEY_FUNC && is_long) || (ex.xq.done && key == KEY_FUNC && !is_long)) {
            if (ex.xq.mode == 1u) {
                mp_extra_chess_reset_online();
                if (ex.xq_wifi == 3u) {
                    (void)mp_chess_cloud_send_reset();
                } else if (ex.xq_wifi) {
                    (void)mp_chess_link_send_reset();
                }
            } else {
                xq_reset(&ex.xq, 0);
            }
            ex.xq_dirty = 1;
            break;
        }
        if (ex.xq.done) {
            break;
        }
        bool my_turn = (ex.xq.mode != 1u) || (ex.xq.turn == ex.xq.side);
        if (ex.xq.mode == 1u && ex.xq_wifi == 3u && mp_chess_cloud_state() != 3u) {
            my_turn = false;
        } else if (ex.xq.mode == 1u && ex.xq_wifi && ex.xq_wifi != 3u &&
                   mp_chess_link_state() != 3u) {
            my_turn = false;
        }
        bool flip = (ex.xq.mode == 1u) && (ex.xq.side == 2u);
        if (key == KEY_PREV) {
            ex.xq.cx = (uint8_t)((ex.xq.cx + (flip ? 1 : XQ_W - 1)) % XQ_W);
        } else if (key == KEY_NEXT) {
            ex.xq.cx = (uint8_t)((ex.xq.cx + (flip ? XQ_W - 1 : 1)) % XQ_W);
        } else if (key == KEY_OK) {
            ex.xq.cy = (uint8_t)((ex.xq.cy + (flip ? 1 : XQ_H - 1)) % XQ_H);
        } else if (key == KEY_MENU) {
            ex.xq.cy = (uint8_t)((ex.xq.cy + (flip ? XQ_H - 1 : 1)) % XQ_H);
        } else if (key == KEY_FUNC && my_turn) {
            int idx = ex.xq.cy * XQ_W + ex.xq.cx;
            uint8_t v = ex.xq.b[idx];
            if (!ex.xq.sel) {
                if (v && xq_side(v) == ex.xq.turn) {
                    ex.xq.sel = 1;
                    ex.xq.sx = ex.xq.cx;
                    ex.xq.sy = ex.xq.cy;
                }
            } else if (ex.xq.cx == ex.xq.sx && ex.xq.cy == ex.xq.sy) {
                ex.xq.sel = 0;
            } else if (v && xq_side(v) == ex.xq.turn) {
                ex.xq.sx = ex.xq.cx;
                ex.xq.sy = ex.xq.cy;
            } else {
                int fx = ex.xq.sx, fy = ex.xq.sy;
                int tx = ex.xq.cx, ty = ex.xq.cy;
                uint8_t mover = ex.xq.turn;
                if (xq_apply_move(&ex.xq, fx, fy, tx, ty) == 0) {
                    ex.xq.sel = 0;
                    if (ex.xq.mode == 1u && mover == ex.xq.side) {
                        uint8_t from_i = (uint8_t)(fy * XQ_W + fx);
                        uint8_t to_i = (uint8_t)(ty * XQ_W + tx);
                        if (ex.xq_wifi == 3u) {
                            (void)mp_chess_cloud_send_move(from_i, to_i);
                        } else if (ex.xq_wifi) {
                            (void)mp_chess_link_send_move(from_i, to_i);
                        } else {
#ifdef ESP_PLATFORM
                            uint8_t p[3] = {0x7B, from_i, to_i};
                            (void)mp_ble_notify(p, sizeof(p));
#endif
                        }
                    }
                }
            }
        }
        break;
    case MP_EX_GO:
        /* 键位：◀▶左右 ○上 ×下 ▭落子，长按○停一手，长按▭重开。 */
        if (key == KEY_FUNC && is_long) {
            go_reset();
            break;
        }
        if (ex.go_done) {
            if (key == KEY_FUNC) go_reset();
            break;
        }
        if (key == KEY_OK && is_long) {
            go_pass();
            break;
        }
        if (key == KEY_PREV) {
            ex.go_cx = (uint8_t)((ex.go_cx + GO_N - 1) % GO_N);
        } else if (key == KEY_NEXT) {
            ex.go_cx = (uint8_t)((ex.go_cx + 1) % GO_N);
        } else if (key == KEY_OK) {
            ex.go_cy = (uint8_t)((ex.go_cy + GO_N - 1) % GO_N);
        } else if (key == KEY_MENU) {
            ex.go_cy = (uint8_t)((ex.go_cy + 1) % GO_N);
        } else if (key == KEY_FUNC) {
            (void)go_place(ex.go_cx, ex.go_cy);
        }
        break;
    case MP_EX_COIN:
        if (key == KEY_OK || key == KEY_FUNC) ex.sub = (uint8_t)(1u + ex_rnd() % 2u);
        break;
    case MP_EX_DICE:
        if (key == KEY_OK || key == KEY_FUNC) ex.sub = (uint8_t)(1u + ex_rnd() % 6u);
        break;
    case MP_EX_RIDDLE:
        if (key == KEY_PREV) ex_sel_step(-1, ARR_N(k_riddles));
        else if (key == KEY_NEXT) ex_sel_step(1, ARR_N(k_riddles));
        else if (key == KEY_OK) ex.sub = ex.sub ? 0u : 1u;
        break;
    case MP_EX_BRAIN:
        if (key == KEY_PREV) ex_sel_step(-1, ARR_N(k_brain));
        else if (key == KEY_NEXT) ex_sel_step(1, ARR_N(k_brain));
        else if (key == KEY_OK) ex.sub = ex.sub ? 0u : 1u;
        break;
    case MP_EX_ANSWER:
        if (key == KEY_OK || key == KEY_FUNC) ex.item = (uint8_t)(ex_rnd() % ARR_N(k_answers));
        else if (key == KEY_PREV) ex_sel_step(-1, ARR_N(k_answers));
        else if (key == KEY_NEXT) ex_sel_step(1, ARR_N(k_answers));
        break;
    case MP_EX_LOTS:
        if (key == KEY_OK || key == KEY_FUNC) ex.item = (uint8_t)(ex_rnd() % ARR_N(k_lots));
        else if (key == KEY_PREV) ex_sel_step(-1, ARR_N(k_lots));
        else if (key == KEY_NEXT) ex_sel_step(1, ARR_N(k_lots));
        break;
    case MP_EX_QUOTES:
        if (key == KEY_PREV) ex_sel_step(-1, ARR_N(k_quotes));
        else if (key == KEY_NEXT) ex_sel_step(1, ARR_N(k_quotes));
        break;
    case MP_EX_DAILY:
        if (key == KEY_PREV) ex_sel_step(-1, ARR_N(k_daily));
        else if (key == KEY_NEXT) ex_sel_step(1, ARR_N(k_daily));
        break;
    case MP_EX_POEM:
        if (key == KEY_PREV) ex_sel_step(-1, ARR_N(k_poems));
        else if (key == KEY_NEXT) ex_sel_step(1, ARR_N(k_poems));
        break;
    case MP_EX_TODAY:
        if (key == KEY_PREV) ex_sel_step(-1, ARR_N(k_today));
        else if (key == KEY_NEXT) ex_sel_step(1, ARR_N(k_today));
        break;
    default:
        break;
    }
}

bool mp_extra_tick(uint32_t now_ms)
{
    if (ex.app == MP_EX_XIANGQI && ex.xq_started && ex.xq.mode == 1u &&
        ex.xq_wifi == 3u) {
        uint8_t cs = mp_chess_cloud_side();
        if (cs && cs != ex.xq.side) {
            uint8_t side = cs;
            xq_reset(&ex.xq, 1u);
            ex.xq.side = side;
            if (side == 2u) {
                ex.xq.cx = 4;
                ex.xq.cy = 2;
            }
            ex.xq_dirty = 1;
        }
    }

    if (ex.xq_dirty) {
        ex.xq_dirty = 0;
        return true;
    }
    if (!ex.run) {
        ex.last_ms = now_ms;
        return false;
    }
    uint32_t dt = now_ms - ex.last_ms;
    ex.last_ms = now_ms;
    if (ex.app == MP_EX_COUNTDOWN) {
        if (dt >= ex.ms) {
            ex.ms = 0;
            ex.run = 0;
            (void)mp_audio_play_melody(0, false);
        } else {
            ex.ms -= dt;
        }
        return true;
    }
    if (ex.app == MP_EX_STOPWATCH) {
        ex.ms += dt;
        return true;
    }
    return false;
}

bool mp_extra_busy(void)
{
    if (ex.run && (ex.app == MP_EX_COUNTDOWN || ex.app == MP_EX_STOPWATCH)) {
        return true;
    }
    if (ex.app == MP_EX_XIANGQI && ex.xq_started && ex.xq.mode == 1u) {
        return true;                 /* 联机对局期间保持唤醒，避免 WiFi 掉线 */
    }
    return false;
}

static int chess_remote_apply(uint8_t from, uint8_t to)
{
    if (ex.app != MP_EX_XIANGQI || !ex.xq_started || ex.xq.mode != 1u) {
        return 2;
    }
    uint8_t remote = (ex.xq.side == 1u) ? 2u : 1u;
    if (ex.xq.done || ex.xq.turn != remote || from >= XQ_N || to >= XQ_N) {
        return 1;
    }
    int fx = from % XQ_W, fy = from / XQ_W;
    int tx = to % XQ_W, ty = to / XQ_W;
    if (xq_apply_move(&ex.xq, fx, fy, tx, ty) != 0) {
        return 1;
    }
    ex.xq.sel = 0;
    ex.xq_dirty = 1;
    return 0;
}

int mp_extra_chess_remote(uint8_t from, uint8_t to)
{
    if (ex.xq_wifi != 0u) {
        return 1;                    /* WiFi 直连对局只接受设备通道走子 */
    }
    return chess_remote_apply(from, to);
}

int mp_extra_chess_remote_net(uint8_t from, uint8_t to)
{
    return chess_remote_apply(from, to);
}

void mp_extra_chess_reset_online(void)
{
    if (ex.app != MP_EX_XIANGQI || !ex.xq_started || ex.xq.mode != 1u) {
        return;
    }
    uint8_t side = ex.xq.side;
    xq_reset(&ex.xq, 1u);
    ex.xq.side = side;
    if (side == 2u) {
        ex.xq.cx = 4;
        ex.xq.cy = 2;
    }
    ex.xq_dirty = 1;
}

int mp_extra_chess_set_side(uint8_t side)
{
    if (side != 1u && side != 2u) {
        return 1;
    }
    if (ex.app != MP_EX_XIANGQI) {
        return 2;
    }
    if (ex.xq_wifi != 0u) {
        return 2;                    /* WiFi 直连由主机/加入决定执子方 */
    }
    ex.xq_side_pref = side;
    if (!ex.xq_started || ex.xq.mode != 1u) {
        return 0;              /* 尚未开始联机对局：记住执子方，开始后生效 */
    }
    xq_reset(&ex.xq, 1u);
    ex.xq.side = side;
    if (side == 2u) {
        ex.xq.cx = 4;
        ex.xq.cy = 2;
    }
    ex.xq.sel = 0;
    ex.xq_dirty = 1;
    return 0;
}

/* ================================================================== *
 * 渲染
 * ================================================================== */
static void render_countdown(uint8_t *fb, const mp_ui_state_t *st)
{
    ex_status(fb, st, "倒计时");
    uint32_t sec = (ex.ms + 999u) / 1000u;
    char t[16];
    snprintf(t, sizeof(t), "%02u:%02u", (unsigned)(sec / 60u), (unsigned)(sec % 60u));
    mp_utf8_draw_center_px(fb, 28, t, 24, 1);
    char info[32];
    snprintf(info, sizeof(info), "预设 %u 分钟 · %s",
             (unsigned)k_cd_presets[ex.preset % 6], ex.run ? "运行中" : "已暂停");
    mp_utf8_draw_center_px(fb, 62, info, 12, 1);
    ex_hint(fb, "[◀▶]预设  [○]启停  [×]重置  长按[×]返回");
}

static void render_stopwatch(uint8_t *fb, const mp_ui_state_t *st)
{
    ex_status(fb, st, "秒表");
    uint32_t cs = (ex.ms / 10u) % 100u;
    uint32_t sec = ex.ms / 1000u;
    char t[20];
    snprintf(t, sizeof(t), "%02u:%02u.%02u",
             (unsigned)(sec / 60u), (unsigned)(sec % 60u), (unsigned)cs);
    mp_utf8_draw_center_px(fb, 28, t, 24, 1);
    char lap[24];
    snprintf(lap, sizeof(lap), "计次 %02u:%02u.%02u",
             (unsigned)((ex.lap_ms / 1000u) / 60u),
             (unsigned)((ex.lap_ms / 1000u) % 60u),
             (unsigned)((ex.lap_ms / 10u) % 100u));
    mp_utf8_draw_center_px(fb, 62, lap, 12, 1);
    ex_hint(fb, "[○]启停  [×]清零  [▭]计次  长按[×]返回");
}

static void render_calendar(uint8_t *fb, const mp_ui_state_t *st)
{
    if (ex.year == 0) {
        ex.year = st->year ? st->year : 2026;
        ex.month = (st->month >= 1 && st->month <= 12) ? st->month : 1;
        ex.day = (st->day >= 1 && st->day <= 31) ? st->day : 1;
    }
    char hd[32];
    snprintf(hd, sizeof(hd), "%04u年%02u月", (unsigned)ex.year, (unsigned)ex.month);
    ex_status(fb, st, hd);
    static const char *const k_wk[7] = {"日", "一", "二", "三", "四", "五", "六"};
    const int x0 = 8, y0 = 22, cw = 33, ch = 13;
    for (int i = 0; i < 7; i++) {
        mp_utf8_draw_px(fb, x0 + i * cw + 10, y0, k_wk[i], 10, cw, 1);
    }
    int first = weekday_sun(ex.year, ex.month, 1);
    int dim = days_in_month(ex.year, ex.month);
    for (int d = 1; d <= dim; d++) {
        int pos = first + d - 1;
        int col = pos % 7, row = pos / 7;
        int x = x0 + col * cw, y = y0 + 14 + row * ch;
        bool today = (ex.year == st->year && ex.month == st->month && d == st->day);
        char ds[16];
        snprintf(ds, sizeof(ds), "%2d", d);
        if (today) {
            gfx_rect(fb, x + 3, y, 22, 12, 1);
            mp_utf8_draw_px(fb, x + 6, y + 1, ds, 10, 22, 0);
        } else {
            mp_utf8_draw_px(fb, x + 6, y + 1, ds, 10, 22, 1);
        }
    }
    ex_hint(fb, "[◀▶]换月  [○]今天  长按[×]返回");
}

static void render_devinfo(uint8_t *fb, const mp_ui_state_t *st)
{
    ex_status(fb, st, "设备信息");
    char l1[48], l2[48], l3[48], l4[48];
    const char *ver = "unknown";
    uint32_t heap = 0, freeb = 0;
#ifdef ESP_PLATFORM
    const esp_app_desc_t *ad = esp_app_get_description();
    if (ad) ver = ad->version;
    heap = (uint32_t)esp_get_free_heap_size();
    uint64_t total = 0, free_sd = 0;
    if (esp_vfs_fat_info("/sdcard", &total, &free_sd) == ESP_OK) freeb = (uint32_t)(free_sd / 1024u);
#endif
    snprintf(l1, sizeof(l1), "固件版本: %s", ver);
    snprintf(l2, sizeof(l2), "电量: %u%%  %s", (unsigned)st->battery,
             st->charging ? "充电中" : "电池供电");
    snprintf(l3, sizeof(l3), "可用内存: %u KB", (unsigned)(heap / 1024u));
    snprintf(l4, sizeof(l4), "SD 可用: %u MB", (unsigned)(freeb / 1024u));
    mp_utf8_draw_px(fb, 10, 26, l1, 12, 230, 1);
    mp_utf8_draw_px(fb, 10, 46, l2, 12, 230, 1);
    mp_utf8_draw_px(fb, 10, 66, l3, 12, 230, 1);
    mp_utf8_draw_px(fb, 10, 86, l4, 12, 230, 1);
    ex_hint(fb, "长按[×]返回");
}

static void render_alarm(uint8_t *fb, const mp_ui_state_t *st)
{
    ex_status(fb, st, "闹钟");
    char t[12];
    snprintf(t, sizeof(t), "%02u:%02u", (unsigned)mp_settings.alarm_hour,
             (unsigned)mp_settings.alarm_min);
    mp_utf8_draw_center_px(fb, 24, t, 24, 1);
    char info[40];
    snprintf(info, sizeof(info), "%s · 深睡到点唤醒",
             mp_settings.alarm_enabled ? "已开启" : "已关闭");
    mp_utf8_draw_center_px(fb, 58, info, 12, 1);
    static const char *const k_f[3] = {"时", "分", "开关"};
    for (int i = 0; i < 3; i++) {
        int x = 40 + i * 60;
        if (ex.sel == (uint8_t)i) {
            gfx_rect(fb, x - 6, 78, 52, 16, 1);
            mp_utf8_draw_px(fb, x, 80, k_f[i], 12, 44, 0);
        } else {
            mp_utf8_draw_px(fb, x, 80, k_f[i], 12, 44, 1);
        }
    }
    ex_hint(fb, "[◀▶]选择 [○]加 [×]减 自动保存");
}

static void render_2048(uint8_t *fb, const mp_ui_state_t *st)
{
    ex_status(fb, st, "2048");
    const int x0 = 8, y0 = 20, cs = 20;
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++) {
            uint16_t v = ex.b[y * 4 + x];
            int px = x0 + x * cs, py = y0 + y * cs;
            if (v) {
                gfx_rect(fb, px + 1, py + 1, cs - 2, cs - 2, 1);
                gfx_rect(fb, px + 3, py + 3, cs - 6, cs - 6, 0);
                char s[8];
                snprintf(s, sizeof(s), "%u", (unsigned)v);
                int tw = mp_utf8_width_px(s, 10);
                mp_utf8_draw_px(fb, px + (cs - tw) / 2, py + 5, s, 10, cs - 2, 1);
            } else {
                gfx_frame(fb, px + 1, py + 1, cs - 2, cs - 2, 1);
            }
        }
    }
    char sc[24];
    snprintf(sc, sizeof(sc), "分数");
    mp_utf8_draw_px(fb, 96, 26, sc, 12, 60, 1);
    snprintf(sc, sizeof(sc), "%u", (unsigned)ex.score);
    mp_utf8_draw_px(fb, 96, 46, sc, 16, 120, 1);
    if (ex.over) {
        mp_utf8_draw_px(fb, 96, 72, "游戏结束", 12, 120, 1);
    } else {
        mp_utf8_draw_px(fb, 96, 72, "[▭]重开", 12, 120, 1);
    }
    ex_hint(fb, "[◀▶]左右 [○]上 [×]下  [▭]重开");
}

static void render_sokoban(uint8_t *fb, const mp_ui_state_t *st)
{
    ex_status(fb, st, "推箱子");
    const int x0 = 8, y0 = 19, cs = 14;
    for (int y = 0; y < 6; y++) {
        for (int x = 0; x < 7; x++) {
            uint8_t v = ex.map[y * 7 + x];
            int px = x0 + x * cs, py = y0 + y * cs;
            if (v == 1) {
                gfx_rect(fb, px, py, cs - 1, cs - 1, 1);
            } else if (v == 2 || v == 5) {
                gfx_frame(fb, px + 2, py + 2, cs - 5, cs - 5, 1);
                if (v == 5) gfx_rect(fb, px + 5, py + 5, cs - 11, cs - 11, 1);
            } else if (v == 3) {
                gfx_rect(fb, px + 5, py + 5, 4, 4, 1);
            } else if (v == 4 || v == 6) {
                gfx_rect(fb, px + 3, py + 3, cs - 7, cs - 7, 1);
                if (v == 6) gfx_rect(fb, px + 6, py + 6, 3, 3, 0);
            }
        }
    }
    if (soko_done()) {
        mp_utf8_draw_center_px(fb, 80, "过关！[▭]再来", 16, 1);
    }
    ex_hint(fb, "[◀▶]左右 [○]上 [×]下  [▭]重来");
}

static void render_guess(uint8_t *fb, const mp_ui_state_t *st)
{
    ex_status(fb, st, "猜数字");
    char s[32];
    snprintf(s, sizeof(s), "%u", (unsigned)ex.guess);
    mp_utf8_draw_center_px(fb, 26, s, 24, 1);
    if (ex.sub == 1) {
        mp_utf8_draw_center_px(fb, 58, "猜对了！", 12, 1);
    } else if (ex.sub == 2) {
        mp_utf8_draw_center_px(fb, 58, "太小了，再大一点", 12, 1);
    } else if (ex.sub == 3) {
        mp_utf8_draw_center_px(fb, 58, "太大了，再小一点", 12, 1);
    } else {
        snprintf(s, sizeof(s), "范围 1-100 · 第 %u 次", (unsigned)ex.tries + 1u);
        mp_utf8_draw_center_px(fb, 58, s, 12, 1);
    }
    ex_hint(fb, "[◀▶]调整  [○]确定  [×]重开");
}

static void render_mines(uint8_t *fb, const mp_ui_state_t *st)
{
    ex_status(fb, st, "扫雷");
    const int x0 = 8, y0 = 19, cs = 10;
    for (int y = 0; y < MINES_H; y++) {
        for (int x = 0; x < MINES_W; x++) {
            uint16_t v = ex.mine[y * MINES_W + x];
            int px = x0 + x * cs, py = y0 + y * cs;
            gfx_frame(fb, px, py, cs - 1, cs - 1, 1);
            if (v & 0x4000u) {
                if (v & 0x8000u) {
                    gfx_rect(fb, px + 2, py + 2, cs - 5, cs - 5, 1);
                } else if (v & 0x0Fu) {
                    char s[4];
                    snprintf(s, sizeof(s), "%u", (unsigned)(v & 0x0Fu));
                    mp_utf8_draw_px(fb, px + 2, py, s, 10, cs, 1);
                }
            } else if (v & 0x2000u) {
                gfx_rect(fb, px + 3, py + 2, 3, 5, 1);
            }
            if (x == ex.cur_x && y == ex.cur_y) {
                gfx_frame(fb, px - 1, py - 1, cs + 1, cs + 1, 1);
                gfx_rect(fb, px, py, 1, 1, 1);
            }
        }
    }
    char info[40];
    const char *stt = (ex.sub == 1) ? "踩雷" : (ex.sub == 2) ? "胜利" : (ex.flag_mode ? "标记" : "翻开");
    snprintf(info, sizeof(info), "%s", stt);
    mp_utf8_draw_px(fb, 104, 24, info, 12, 120, 1);
    snprintf(info, sizeof(info), "已开 %u", (unsigned)ex.opened);
    mp_utf8_draw_px(fb, 104, 44, info, 12, 120, 1);
    mp_utf8_draw_px(fb, 104, 64, "[▭]切模式", 10, 120, 1);
    ex_hint(fb, "[◀▶]横 [×]竖 [○]操作 [▭]标记");
}

static void render_gomoku(uint8_t *fb, const mp_ui_state_t *st)
{
    (void)st;
    /* 全屏棋盘：15×15 占满屏高（112px），居中显示，状态放左右边距。 */
    const int x0 = 69, y0 = 5, cs = 8;
    for (int i = 0; i < GOMOKU_N; i++) {
        gfx_vline(fb, x0 + i * cs, y0, y0 + (GOMOKU_N - 1) * cs, 1);
        gfx_hline(fb, x0, x0 + (GOMOKU_N - 1) * cs, y0 + i * cs, 1);
    }
    for (int y = 0; y < GOMOKU_N; y++) {
        for (int x = 0; x < GOMOKU_N; x++) {
            uint8_t v = ex.go[y * GOMOKU_N + x];
            int px = x0 + x * cs, py = y0 + y * cs;
            if (v == 1) {
                gfx_rect(fb, px - 2, py - 2, 5, 5, 1);
            } else if (v == 2) {
                gfx_rect(fb, px - 2, py - 2, 5, 5, 0);
                gfx_frame(fb, px - 2, py - 2, 5, 5, 1);
            }
        }
    }
    gfx_frame(fb, x0 + ex.gx * cs - 4, y0 + ex.gy * cs - 4, 9, 9, 1);
    mp_utf8_draw_px(fb, 4, 6, "五子棋", 12, 64, 1);
    mp_utf8_draw_px(fb, 4, 24, "15x15", 10, 64, 1);
    if (ex.gdone) {
        mp_utf8_draw_px(fb, 4, 42, ex.gwin == 1 ? "你赢了" : "AI胜", 12, 64, 1);
    } else {
        mp_utf8_draw_px(fb, 4, 42, "轮到你", 12, 64, 1);
    }
    mp_utf8_draw_px(fb, 183, 8, "[◀▶]横", 10, 64, 1);
    mp_utf8_draw_px(fb, 183, 24, "[×]竖", 10, 64, 1);
    mp_utf8_draw_px(fb, 183, 40, "[○]落子", 10, 64, 1);
    mp_utf8_draw_px(fb, 183, 56, "[▭]重开", 10, 64, 1);
    mp_utf8_draw_px(fb, 183, 78, "长按×", 10, 64, 1);
    mp_utf8_draw_px(fb, 183, 92, "退出", 10, 64, 1);
}

static const char *const k_xq_red[8] = {
    "", "车", "马", "相", "仕", "帅", "炮", "兵"
};
static const char *const k_xq_black[8] = {
    "", "车", "马", "象", "士", "将", "炮", "卒"
};

static void xq_diag(uint8_t *fb, int xa, int ya, int xb, int yb)
{
    int dx = xb - xa, dy = yb - ya;
    int steps = (dx < 0 ? -dx : dx);
    int ady = (dy < 0 ? -dy : dy);
    if (ady > steps) steps = ady;
    if (steps == 0) {
        gfx_px(fb, xa, ya, 1);
        return;
    }
    for (int i = 0; i <= steps; i++) {
        gfx_px(fb, xa + dx * i / steps, ya + dy * i / steps, 1);
    }
}

static void render_xiangqi(uint8_t *fb, const mp_ui_state_t *st)
{
    if (!ex.xq_started) {
        ex_status(fb, st, "中国象棋");
        /* 模式选择页 */
        static const char *const k_mode_title[4] = {
            "本地双人", "WiFi 主机(红)", "WiFi 加入(黑)", "服务器联机"
        };
        static const char *const k_mode_sub[4] = {
            "同机轮流", "开热点等对方", "连主机热点", "自动匹配对手"
        };
        for (int i = 0; i < 4; i++) {
            int y = 14 + i * 22;
            bool sel = (ex.sub == (uint8_t)i);
            if (sel) {
                gfx_rect(fb, 12, y, 226, 20, 1);
            } else {
                gfx_frame(fb, 12, y, 226, 20, 1);
            }
            int fg = sel ? 0 : 1;
            mp_utf8_draw_px(fb, 20, y + 4, k_mode_title[i], 12, 100, fg);
            mp_utf8_draw_px(fb, 142, y + 5, k_mode_sub[i], 10, 92, fg);
        }
        ex_hint(fb, "[◀▶]选择 [○]开始 长按[×]退出");
        return;
    }

    const bool flip = (ex.xq.mode == 1u) && (ex.xq.side == 2u);
    /* 全屏棋盘：12px 格距，占满 122px 屏高，水平居中，状态放左右边距。 */
    const int x0 = 77, y0 = 7, cs = 12;
    for (int i = 0; i < XQ_H; i++) {
        gfx_hline(fb, x0, x0 + (XQ_W - 1) * cs, y0 + i * cs, 1);
    }
    for (int i = 0; i < XQ_W; i++) {
        int x = x0 + i * cs;
        if (i == 0 || i == XQ_W - 1) {
            gfx_vline(fb, x, y0, y0 + (XQ_H - 1) * cs, 1);
        } else {
            gfx_vline(fb, x, y0, y0 + 4 * cs, 1);
            gfx_vline(fb, x, y0 + 5 * cs, y0 + (XQ_H - 1) * cs, 1);
        }
    }
    xq_diag(fb, x0 + 3 * cs, y0, x0 + 5 * cs, y0 + 2 * cs);
    xq_diag(fb, x0 + 5 * cs, y0, x0 + 3 * cs, y0 + 2 * cs);
    xq_diag(fb, x0 + 3 * cs, y0 + 7 * cs, x0 + 5 * cs, y0 + 9 * cs);
    xq_diag(fb, x0 + 5 * cs, y0 + 7 * cs, x0 + 3 * cs, y0 + 9 * cs);
    mp_utf8_draw_px(fb, x0 + cs + 2, y0 + 4 * cs + 1, "楚河", 10, 24, 1);
    mp_utf8_draw_px(fb, x0 + 6 * cs - 2, y0 + 4 * cs + 1, "汉界", 10, 24, 1);
    for (int y = 0; y < XQ_H; y++) {
        for (int x = 0; x < XQ_W; x++) {
            uint8_t v = ex.xq.b[y * XQ_W + x];
            if (!v) continue;
            int dx = flip ? (XQ_W - 1 - x) : x;
            int dy = flip ? (XQ_H - 1 - y) : y;
            int px = x0 + dx * cs - 6, py = y0 + dy * cs - 6;
            int side = xq_side(v);
            int type = xq_type(v);
            if (side == 1) {
                gfx_rect(fb, px, py, 12, 12, 1);
                mp_utf8_draw_px(fb, px, py, k_xq_red[type & 7], 12, 12, 0);
            } else {
                gfx_rect(fb, px, py, 12, 12, 0);
                mp_utf8_draw_px(fb, px, py, k_xq_black[type & 7], 12, 12, 1);
            }
        }
    }
    if (ex.xq.sel) {
        int dx = flip ? (XQ_W - 1 - ex.xq.sx) : ex.xq.sx;
        int dy = flip ? (XQ_H - 1 - ex.xq.sy) : ex.xq.sy;
        gfx_frame(fb, x0 + dx * cs - 7, y0 + dy * cs - 7, 14, 14, 1);
    }
    {
        int dx = flip ? (XQ_W - 1 - ex.xq.cx) : ex.xq.cx;
        int dy = flip ? (XQ_H - 1 - ex.xq.cy) : ex.xq.cy;
        gfx_frame(fb, x0 + dx * cs - 6, y0 + dy * cs - 6, 12, 12, 1);
    }

    /* 左右边距信息栏 */
    mp_utf8_draw_px(fb, 4, 6, "象棋", 12, 68, 1);
    if (ex.xq.done) {
        mp_utf8_draw_px(fb, 4, 26, ex.xq.win == 1 ? "红方胜" : "黑方胜", 12, 68, 1);
        mp_utf8_draw_px(fb, 4, 48, "[▭]再来", 10, 68, 1);
        mp_utf8_draw_px(fb, 4, 64, "长按×退出", 10, 68, 1);
    } else {
        const char *who;
        if (ex.xq.mode) {
            who = (ex.xq.turn == ex.xq.side)
                      ? ((ex.xq.turn == 1u) ? "红方你" : "黑方你")
                      : ((ex.xq.turn == 1u) ? "红远端" : "黑远端");
        } else {
            who = (ex.xq.turn == 1u) ? "红方走" : "黑方走";
        }
        mp_utf8_draw_px(fb, 4, 26, who, 12, 68, 1);
        if (ex.xq.check) {
            mp_utf8_draw_px(fb, 4, 44, "将军!", 12, 68, 1);
        } else if (ex.xq.sel) {
            uint8_t v = ex.xq.b[ex.xq.sy * XQ_W + ex.xq.sx];
            const char *nm = (xq_side(v) == 1) ? k_xq_red[xq_type(v) & 7]
                                               : k_xq_black[xq_type(v) & 7];
            mp_utf8_draw_px(fb, 4, 44, nm, 12, 68, 1);
        }
        const char *line3;
        if (ex.xq.mode) {
            line3 = (ex.xq_wifi == 3u) ? mp_chess_cloud_status_text()
                  : ex.xq_wifi ? mp_chess_link_status_text()
                               : (ex.xq.side == 1u ? "联机红" : "联机黑");
        } else {
            line3 = "本地双人";
        }
        mp_utf8_draw_px(fb, 4, 62, line3, 10, 68, 1);
        mp_utf8_draw_px(fb, 4, 78, "长按▭重开", 10, 68, 1);
        mp_utf8_draw_px(fb, 4, 94, "长按×退出", 10, 68, 1);
    }
    mp_utf8_draw_px(fb, 180, 8, "[◀▶]左右", 10, 68, 1);
    mp_utf8_draw_px(fb, 180, 24, "[○]上", 10, 68, 1);
    mp_utf8_draw_px(fb, 180, 40, "[×]下", 10, 68, 1);
    mp_utf8_draw_px(fb, 180, 56, "[▭]落子", 10, 68, 1);
    mp_utf8_draw_px(fb, 180, 72, "[▭]选子", 10, 68, 1);
}

static void render_go(uint8_t *fb, const mp_ui_state_t *st)
{
    (void)st;
    /* 全屏棋盘：9×9 占满屏高（104px），居中显示，状态放左右边距。 */
    const int x0 = 73, y0 = 9, cs = 13;
    for (int i = 0; i < GO_N; i++) {
        gfx_hline(fb, x0, x0 + (GO_N - 1) * cs, y0 + i * cs, 1);
        gfx_vline(fb, x0 + i * cs, y0, y0 + (GO_N - 1) * cs, 1);
    }
    static const uint8_t stars[5][2] = {{2, 2}, {6, 2}, {4, 4}, {2, 6}, {6, 6}};
    for (int i = 0; i < 5; i++) {
        gfx_rect(fb, x0 + stars[i][0] * cs - 1, y0 + stars[i][1] * cs - 1, 3, 3, 1);
    }
    for (int y = 0; y < GO_N; y++) {
        for (int x = 0; x < GO_N; x++) {
            uint8_t v = ex.go_b[y * GO_N + x];
            if (!v) continue;
            int px = x0 + x * cs - 5, py = y0 + y * cs - 5;
            if (v == 1) {
                gfx_rect(fb, px, py, 10, 10, 1);
            } else {
                gfx_rect(fb, px, py, 10, 10, 0);
                gfx_frame(fb, px, py, 10, 10, 1);
            }
        }
    }
    gfx_frame(fb, x0 + ex.go_cx * cs - 6, y0 + ex.go_cy * cs - 6, 12, 12, 1);

    mp_utf8_draw_px(fb, 4, 6, "围棋", 12, 66, 1);
    mp_utf8_draw_px(fb, 4, 24, "9x9", 10, 66, 1);
    if (ex.go_done) {
        const char *res = (ex.go_sb > ex.go_sw) ? "黑胜"
                        : (ex.go_sw > ex.go_sb) ? "白胜" : "和棋";
        mp_utf8_draw_px(fb, 4, 40, res, 12, 66, 1);
        char sc[24];
        snprintf(sc, sizeof(sc), "黑%u 白%u", (unsigned)ex.go_sb, (unsigned)ex.go_sw);
        mp_utf8_draw_px(fb, 4, 58, sc, 10, 66, 1);
        mp_utf8_draw_px(fb, 4, 76, "[▭]再来", 10, 66, 1);
        mp_utf8_draw_px(fb, 4, 92, "长按×退出", 10, 66, 1);
    } else {
        mp_utf8_draw_px(fb, 4, 40, ex.go_turn == 1u ? "黑方走" : "白方走", 12, 66, 1);
        char cap[24];
        snprintf(cap, sizeof(cap), "提 黑%u 白%u", (unsigned)ex.go_cap_b,
                 (unsigned)ex.go_cap_w);
        mp_utf8_draw_px(fb, 4, 58, cap, 10, 66, 1);
        mp_utf8_draw_px(fb, 4, 74, "长按○停一手", 10, 66, 1);
        mp_utf8_draw_px(fb, 4, 90, "长按▭重开", 10, 66, 1);
    }
    mp_utf8_draw_px(fb, 181, 6, "[◀▶]左右", 10, 66, 1);
    mp_utf8_draw_px(fb, 181, 21, "[○]上", 10, 66, 1);
    mp_utf8_draw_px(fb, 181, 36, "[×]下", 10, 66, 1);
    mp_utf8_draw_px(fb, 181, 51, "[▭]落子", 10, 66, 1);
    mp_utf8_draw_px(fb, 181, 66, "长按×退出", 10, 66, 1);
}

static void render_card(uint8_t *fb, const mp_ui_state_t *st, const char *title,
                        const char *text)
{
    ex_status(fb, st, title);
    ex_wrap(fb, 10, 26, text, 16, 230, 22, 4, 1);
}

static void render_extra(uint8_t *fb, const mp_ui_state_t *st)
{
    switch (ex.app) {
    case MP_EX_COUNTDOWN: render_countdown(fb, st); break;
    case MP_EX_STOPWATCH: render_stopwatch(fb, st); break;
    case MP_EX_CALENDAR: render_calendar(fb, st); break;
    case MP_EX_DEVINFO: render_devinfo(fb, st); break;
    case MP_EX_ALARM: render_alarm(fb, st); break;
    case MP_EX_2048: render_2048(fb, st); break;
    case MP_EX_SOKOBAN: render_sokoban(fb, st); break;
    case MP_EX_GUESS: render_guess(fb, st); break;
    case MP_EX_MINES: render_mines(fb, st); break;
    case MP_EX_GOMOKU: render_gomoku(fb, st); break;
    case MP_EX_XIANGQI: render_xiangqi(fb, st); break;
    case MP_EX_GO: render_go(fb, st); break;
    case MP_EX_ANSWER: {
        char idx[32];
        snprintf(idx, sizeof(idx), "答案之书 %u/%u",
                 (unsigned)(ex.item % ARR_N(k_answers)) + 1u, (unsigned)ARR_N(k_answers));
        render_card(fb, st, "答案之书", k_answers[ex.item % ARR_N(k_answers)]);
        mp_utf8_draw_px(fb, 10, 86, idx, 10, 230, 1);
        ex_hint(fb, "[○]随机  [◀▶]翻页  长按[×]返回");
        break;
    }
    case MP_EX_LOTS: {
        render_card(fb, st, "抽签", k_lots[ex.item % ARR_N(k_lots)]);
        char idx[24];
        snprintf(idx, sizeof(idx), "%u/%u",
                 (unsigned)(ex.item % ARR_N(k_lots)) + 1u, (unsigned)ARR_N(k_lots));
        mp_utf8_draw_px(fb, 10, 86, idx, 10, 230, 1);
        ex_hint(fb, "[○]抽签  [◀▶]翻页  长按[×]返回");
        break;
    }
    case MP_EX_COIN: {
        ex_status(fb, st, "掷硬币");
        const char *r = (ex.sub == 0) ? "按 ○ 开始" : (ex.sub == 1 ? "正面" : "反面");
        mp_utf8_draw_center_px(fb, 34, r, 24, 1);
        ex_hint(fb, "[○]再掷一次  长按[×]返回");
        break;
    }
    case MP_EX_DICE: {
        ex_status(fb, st, "掷骰子");
        char r[16];
        if (ex.sub == 0) snprintf(r, sizeof(r), "按 ○ 开始");
        else snprintf(r, sizeof(r), "%u 点", (unsigned)ex.sub);
        mp_utf8_draw_center_px(fb, 34, r, 24, 1);
        ex_hint(fb, "[○]再掷一次  长按[×]返回");
        break;
    }
    case MP_EX_RIDDLE:
    case MP_EX_BRAIN: {
        const char *src = (ex.app == MP_EX_RIDDLE)
                              ? k_riddles[ex.item % ARR_N(k_riddles)]
                              : k_brain[ex.item % ARR_N(k_brain)];
        const char *bar = strchr(src, '|');
        char q[96];
        size_t ql = bar ? (size_t)(bar - src) : strlen(src);
        if (ql >= sizeof(q)) ql = sizeof(q) - 1;
        memcpy(q, src, ql);
        q[ql] = '\0';
        ex_status(fb, st, ex.app == MP_EX_RIDDLE ? "猜谜语" : "脑筋急转弯");
        ex_wrap(fb, 10, 26, q, 16, 230, 22, 3, 1);
        if (ex.sub && bar) {
            char a[64];
            snprintf(a, sizeof(a), "答案：%s", bar + 1);
            ex_wrap(fb, 10, 76, a, 12, 230, 16, 2, 1);
        }
        ex_hint(fb, "[◀▶]换题  [○]看答案  长按[×]返回");
        break;
    }
    case MP_EX_QUOTES:
        render_card(fb, st, "名人名言", k_quotes[ex.item % ARR_N(k_quotes)]);
        ex_hint(fb, "[◀▶]翻页  长按[×]返回");
        break;
    case MP_EX_DAILY:
        render_card(fb, st, "每日一句", k_daily[ex.item % ARR_N(k_daily)]);
        ex_hint(fb, "[◀▶]翻页  长按[×]返回");
        break;
    case MP_EX_POEM: {
        const char *src = k_poems[ex.item % ARR_N(k_poems)];
        const char *bar = strchr(src, '|');
        char t[64];
        size_t tl = bar ? (size_t)(bar - src) : strlen(src);
        if (tl >= sizeof(t)) tl = sizeof(t) - 1;
        memcpy(t, src, tl);
        t[tl] = '\0';
        ex_status(fb, st, t);
        ex_wrap(fb, 10, 26, bar ? bar + 1 : src, 16, 230, 22, 4, 1);
        ex_hint(fb, "[◀▶]翻页  长按[×]返回");
        break;
    }
    case MP_EX_TODAY:
        render_card(fb, st, "历史上的今天", k_today[ex.item % ARR_N(k_today)]);
        ex_hint(fb, "[◀▶]翻页  长按[×]返回");
        break;
    case MP_EX_WEATHER: {
        render_card(fb, st, "今日天气",
                    s_weather[0] ? s_weather : "尚未同步天气\n网页客户端设置 WiFi 后自动获取");
        const char *ns = mp_net_status_text();
        if (ns && ns[0]) {
            mp_utf8_draw_px(fb, 10, 86, ns, 10, 230, 1);
        }
        ex_hint(fb, "自动联网更新  长按[×]返回");
        break;
    }
    default:
        break;
    }
}

void mp_extra_render(uint8_t *fb, const mp_ui_state_t *st)
{
    render_extra(fb, st);
}
