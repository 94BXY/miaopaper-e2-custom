/* mp_xiangqi.c — 中国象棋规则内核实现。 */
#include "mp_xiangqi.h"

#include <string.h>

static bool on_board(int x, int y)
{
    return x >= 0 && x < XQ_W && y >= 0 && y < XQ_H;
}

static bool in_palace(int x, int y, int side)
{
    if (x < 3 || x > 5) return false;
    if (side == 1) return y >= 7 && y <= 9;
    return y >= 0 && y <= 2;
}

static bool path_clear(const xq_state_t *s, int fx, int fy, int tx, int ty, int *between)
{
    int dx = (tx > fx) ? 1 : (tx < fx) ? -1 : 0;
    int dy = (ty > fy) ? 1 : (ty < fy) ? -1 : 0;
    int x = fx + dx, y = fy + dy;
    int n = 0;
    while (x != tx || y != ty) {
        if (s->b[y * XQ_W + x]) n++;
        x += dx;
        y += dy;
    }
    if (between) *between = n;
    return n == 0;
}

/* 只检查棋子走法几何与吃子规则，不检查走后是否被将军。 */
static bool can_move_basic(const xq_state_t *s, int fx, int fy, int tx, int ty)
{
    if (!on_board(fx, fy) || !on_board(tx, ty)) return false;
    if (fx == tx && fy == ty) return false;
    uint8_t v = s->b[fy * XQ_W + fx];
    if (!v) return false;
    int side = xq_side(v);
    int type = xq_type(v);
    uint8_t dst = s->b[ty * XQ_W + tx];
    if (dst && xq_side(dst) == side) return false;

    int dx = tx - fx, dy = ty - fy;
    int adx = dx < 0 ? -dx : dx;
    int ady = dy < 0 ? -dy : dy;

    switch (type) {
    case 1: /* 车 */
        if (dx != 0 && dy != 0) return false;
        return path_clear(s, fx, fy, tx, ty, NULL);
    case 2: { /* 马 */
        if (!((adx == 1 && ady == 2) || (adx == 2 && ady == 1))) return false;
        int lx = fx + (adx == 2 ? (dx > 0 ? 1 : -1) : 0);
        int ly = fy + (ady == 2 ? (dy > 0 ? 1 : -1) : 0);
        return s->b[ly * XQ_W + lx] == 0;
    }
    case 3: { /* 象 / 相 */
        if (adx != 2 || ady != 2) return false;
        if (s->b[(fy + dy / 2) * XQ_W + (fx + dx / 2)] != 0) return false;
        if (side == 1) return ty >= 5;   /* 红方不过河 */
        return ty <= 4;                  /* 黑方不过河 */
    }
    case 4: /* 士 / 仕 */
        if (adx != 1 || ady != 1) return false;
        return in_palace(tx, ty, side);
    case 5: { /* 将 / 帅 */
        if (adx + ady == 1) {
            return in_palace(tx, ty, side);
        }
        /* 飞将：同列且中间无子，可直接吃对方将帅 */
        if (dx == 0 && dst && xq_side(dst) != side && xq_type(dst) == 5) {
            return path_clear(s, fx, fy, tx, ty, NULL);
        }
        return false;
    }
    case 6: { /* 炮 */
        if (dx != 0 && dy != 0) return false;
        int between = 0;
        path_clear(s, fx, fy, tx, ty, &between);
        if (!dst) return between == 0;
        return between == 1;
    }
    case 7: { /* 兵 / 卒 */
        if (side == 1) {
            if (dx == 0 && dy == -1) return true;
            return fy <= 4 && dy == 0 && adx == 1;
        }
        if (dx == 0 && dy == 1) return true;
        return fy >= 5 && dy == 0 && adx == 1;
    }
    default:
        return false;
    }
}

static int find_general(const xq_state_t *s, int side)
{
    uint8_t target = xq_make((uint8_t)side, 5u);
    for (int i = 0; i < XQ_N; i++) {
        if (s->b[i] == target) return i;
    }
    return -1;
}

bool xq_in_check(const xq_state_t *s, int side)
{
    int gi = find_general(s, side);
    if (gi < 0) return true;
    int gx = gi % XQ_W, gy = gi / XQ_W;
    int enemy = (side == 1) ? 2 : 1;
    for (int i = 0; i < XQ_N; i++) {
        uint8_t v = s->b[i];
        if (!v || xq_side(v) != enemy) continue;
        int x = i % XQ_W, y = i / XQ_W;
        if (can_move_basic(s, x, y, gx, gy)) return true;
    }
    return false;
}

bool xq_legal_move(const xq_state_t *s, int fx, int fy, int tx, int ty)
{
    if (s->done) return false;
    if (!on_board(fx, fy) || !on_board(tx, ty)) return false;
    uint8_t v = s->b[fy * XQ_W + fx];
    if (!v || xq_side(v) != s->turn) return false;
    if (!can_move_basic(s, fx, fy, tx, ty)) return false;
    xq_state_t tmp = *s;
    tmp.b[ty * XQ_W + tx] = v;
    tmp.b[fy * XQ_W + fx] = 0;
    return !xq_in_check(&tmp, s->turn);
}

int xq_apply_move(xq_state_t *s, int fx, int fy, int tx, int ty)
{
    if (s->done) return -1;
    if (!xq_legal_move(s, fx, fy, tx, ty)) return -2;
    uint8_t v = s->b[fy * XQ_W + fx];
    uint8_t cap = s->b[ty * XQ_W + tx];
    s->b[ty * XQ_W + tx] = v;
    s->b[fy * XQ_W + fx] = 0;
    if (cap && xq_type(cap) == 5u) {
        s->done = 1;
        s->win = s->turn;
        s->check = 0;
        return 0;
    }
    s->turn = (uint8_t)((s->turn == 1u) ? 2u : 1u);
    s->check = xq_in_check(s, s->turn) ? 1u : 0u;
    return 0;
}

void xq_reset(xq_state_t *s, uint8_t mode)
{
    memset(s, 0, sizeof(*s));
    s->mode = mode;
    s->side = 1;             /* 联机默认本机执红，可由 0x79 切换 */
    s->turn = 1;             /* 红先 */
    s->cx = 4;
    s->cy = 7;

    static const uint8_t top[9] = { 1, 2, 3, 4, 5, 4, 3, 2, 1 };
    for (int x = 0; x < XQ_W; x++) {
        s->b[0 * XQ_W + x] = xq_make(2, top[x]);
        s->b[9 * XQ_W + x] = xq_make(1, top[x]);
    }
    s->b[2 * XQ_W + 1] = xq_make(2, 6);
    s->b[2 * XQ_W + 7] = xq_make(2, 6);
    s->b[7 * XQ_W + 1] = xq_make(1, 6);
    s->b[7 * XQ_W + 7] = xq_make(1, 6);
    for (int x = 0; x < XQ_W; x += 2) {
        s->b[3 * XQ_W + x] = xq_make(2, 7);
        s->b[6 * XQ_W + x] = xq_make(1, 7);
    }
}
