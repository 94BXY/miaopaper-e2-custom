#pragma once
/* mp_xiangqi.h — 中国象棋规则内核（9 列 × 10 行，纯 C、零动态分配）。
 *
 * 棋盘索引 idx = y * 9 + x；y=0 为黑方底线（顶部），y=9 为红方底线（底部）。
 * 棋子编码：0 空；side * 8 + type，side=1 红方（下方，先走），side=2 黑方（上方）；
 * type: 1=车 2=马 3=象/相 4=士/仕 5=将/帅 6=炮 7=兵/卒。 */
#include <stdbool.h>
#include <stdint.h>

#define XQ_W 9
#define XQ_H 10
#define XQ_N (XQ_W * XQ_H)

typedef struct {
    uint8_t b[XQ_N];
    uint8_t turn;      /* 1=红方 2=黑方 */
    uint8_t cx, cy;    /* 光标 */
    uint8_t sel;       /* 1=已选中棋子 */
    uint8_t sx, sy;    /* 选中棋子坐标 */
    uint8_t done;      /* 1=已分胜负 */
    uint8_t win;       /* 获胜方 1/2 */
    uint8_t check;     /* 1=当前走棋方被将军 */
    uint8_t mode;      /* 0=本地双人 1=联机（本机与远端各执一方） */
    uint8_t side;      /* 联机模式下本机执子方：1=红 2=黑（本地模式忽略） */
} xq_state_t;

static inline uint8_t xq_side(uint8_t v) { return (uint8_t)(v >> 3); }
static inline uint8_t xq_type(uint8_t v) { return (uint8_t)(v & 7u); }
static inline uint8_t xq_make(uint8_t side, uint8_t type) { return (uint8_t)((side << 3) | type); }

void xq_reset(xq_state_t *s, uint8_t mode);

/* 判断 (fx,fy) -> (tx,ty) 是否合法（含走子后己方将帅不被将军）。 */
bool xq_legal_move(const xq_state_t *s, int fx, int fy, int tx, int ty);

/* 执行一步合法走子：成功返回 0 并更新 turn/check/done/win；
 * 非法返回 -2；已结束返回 -1。 */
int xq_apply_move(xq_state_t *s, int fx, int fy, int tx, int ty);

/* 当前走棋方是否被将军。 */
bool xq_in_check(const xq_state_t *s, int side);
