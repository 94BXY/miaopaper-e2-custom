/*
 * pie8.c — ESP32-S3 PIE(128-bit SIMD) 的 int8 点积内核。
 *
 * 用途：替换 q8base.h 里 dotpanel()/dotpair24() 的纯 C 实现。
 * 单条 ee.vmulas.s8.accx 一次做 16 对 int8 乘加，累加进 40 位 accx。
 *
 * 硬件限制：ee.vld.128.ip 要求地址 16 字节对齐，否则会崩。
 * 因此策略是：
 *   - x 向量每次调用只复制一次到对齐缓冲（k <= PIE8_WIN）；
 *   - 权重行如果本身 16 字节对齐就直接读，否则整行复制到对齐缓冲再算；
 *   - k 超过窗口或 k 异常小则退回标量，保证数值永远正确。
 * 所有路径的输出都是精确的 32 位整数和，和标量实现逐位相同（无舍入差异）。
 */
#include <string.h>
#include <stdint.h>
#include <stddef.h>

#include "pie8.h"

#define PIE8_WIN 512

static int8_t s_xbuf[PIE8_WIN + 16] __attribute__((aligned(16)));
static int8_t s_ybuf[PIE8_WIN + 16] __attribute__((aligned(16)));
static int8_t s_zbuf[PIE8_WIN + 16] __attribute__((aligned(16)));
static int8_t s_tbuf[PIE8_WIN + 16] __attribute__((aligned(16)));
static int8_t s_wbuf[PIE8_WIN + 16] __attribute__((aligned(16)));

static inline int aligned16(const void *p)
{
    return ((uintptr_t)p & 15u) == 0u;
}

/* 对齐输入的 16 字节块点积；k16 = 16 字节块的个数。实现在 pie8_asm.S。 */
extern int32_t pie8_dot16_asm(const int8_t *x, const int8_t *w, int blocks);

static int32_t dot16(const int8_t *x, const int8_t *w, uint32_t k16)
{
    if (k16 == 0u) {
        return 0;
    }
    return pie8_dot16_asm(x, w, (int)k16);
}

static int32_t dot_scalar(const int8_t *x, const int8_t *w, int k)
{
    int32_t acc = 0;
    for (int i = 0; i < k; i++) {
        acc += (int32_t)x[i] * (int32_t)w[i];
    }
    return acc;
}

/* xa 必须 16 字节对齐；w 任意。 */
static int32_t dot_row(const int8_t *xa, const int8_t *w, int k)
{
    const int k16 = k & ~15;
    int32_t acc;
    const int8_t *wp = w;

    if (!aligned16(w)) {
        memcpy(s_wbuf, w, (size_t)k);
        wp = s_wbuf;
    }
    acc = (k16 > 0) ? dot16(xa, wp, (uint32_t)(k16 >> 4)) : 0;
    for (int i = k16; i < k; i++) {
        acc += (int32_t)xa[i] * (int32_t)wp[i];
    }
    return acc;
}

/* 把 src 变成 16 字节对齐的只读视图（必要时复制到 dst）。 */
static const int8_t *align_view(const int8_t *src, int k, int8_t *dst)
{
    if (aligned16(src)) {
        return src;
    }
    memcpy(dst, src, (size_t)k);
    return dst;
}

int pie8_available(void)
{
    return 1;
}

int32_t pie8_dot(const int8_t *x, const int8_t *w, int k)
{
    const int8_t *xa;
    if (k <= 0) {
        return 0;
    }
    if (k > PIE8_WIN) {
        return dot_scalar(x, w, k);
    }
    xa = align_view(x, k, s_xbuf);
    return dot_row(xa, w, k);
}

/* 模型权重在 Flash 里是 C3 定点核的布局，不是行主序：一个面板 n 个输出、
 * k 个输入，按 4 个输入一组存放，组内字节序为 (输出, 组内输入)：
 *   src[(i>>2)*(4*n) + 4*j + (i&3)]
 * 这里按“行块”重排成行主序（每行 kp=(k+15)&~15 字节、16 字节对齐）放进
 * s_pack，再由 dot16 按行做 16 字节 SIMD 点积。每次只重排 PIE8_PACK_ROWS 行，
 * 缓冲只需 2 KB（原来整面板要 16 KB，在喵喵机上挤占了 BLE 的堆）。
 * s_pack 是静态缓冲，单线程调用。 */
#define PIE8_PACK_ROWS 4
#define PIE8_PACK_MAX  (PIE8_PACK_ROWS * PIE8_WIN)

static int8_t s_pack[PIE8_PACK_MAX] __attribute__((aligned(16)));

/* 把面板 src（n 行）里的第 j0..j0+cnt-1 行重排进 s_pack；返回行宽 kp，0=失败。 */
static int pack_rows(const int8_t *src, int k, int n, int j0, int cnt)
{
    const int kp = (k + 15) & ~15;
    if (n <= 0 || k <= 0 || cnt <= 0 || cnt > PIE8_PACK_ROWS || kp > PIE8_WIN) {
        return 0;
    }
    const int g = k >> 2;
    if (((uintptr_t)src & 3u) == 0u) {
        for (int jj = 0; jj < cnt; jj++) {
            const int j = j0 + jj;
            uint32_t *d = (uint32_t *)(s_pack + (size_t)jj * (size_t)kp);
            const uint32_t *s = (const uint32_t *)src + j;
            for (int t = 0; t < g; t++) {
                d[t] = s[(size_t)t * (size_t)n];
            }
        }
    } else {
        for (int jj = 0; jj < cnt; jj++) {
            const int j = j0 + jj;
            int8_t *d = s_pack + (size_t)jj * (size_t)kp;
            for (int t = 0; t < g; t++) {
                const int8_t *s = src + (size_t)t * (size_t)(4 * n) + (size_t)4 * j;
                d[4 * t + 0] = s[0];
                d[4 * t + 1] = s[1];
                d[4 * t + 2] = s[2];
                d[4 * t + 3] = s[3];
            }
        }
    }
    for (int i = g * 4; i < k; i++) {
        const int8_t *p = src + (size_t)(i >> 2) * (size_t)(4 * n) + (i & 3);
        for (int jj = 0; jj < cnt; jj++) {
            s_pack[(size_t)jj * (size_t)kp + i] = p[(size_t)4 * (j0 + jj)];
        }
    }
    return kp;
}

static int32_t panel_scalar(const int8_t *x, const int8_t *w, int k, int n, int j)
{
    int32_t acc = 0;
    const int g = k >> 2;
    for (int t = 0; t < g; t++) {
        const int8_t *p = w + (size_t)t * (size_t)(4 * n) + (size_t)4 * j;
        acc += (int32_t)x[4 * t + 0] * (int32_t)p[0];
        acc += (int32_t)x[4 * t + 1] * (int32_t)p[1];
        acc += (int32_t)x[4 * t + 2] * (int32_t)p[2];
        acc += (int32_t)x[4 * t + 3] * (int32_t)p[3];
    }
    for (int i = g * 4; i < k; i++) {
        acc += (int32_t)x[i] * (int32_t)w[(size_t)(i >> 2) * (size_t)(4 * n) + (size_t)4 * j + (i & 3)];
    }
    return acc;
}

/* 行在 s_pack 里 16 字节对齐，直接 dot16 + 标量尾巴。 */
static int32_t dot_row_aligned(const int8_t *xa, const int8_t *row, int k)
{
    const int k16 = k & ~15;
    int32_t acc = (k16 > 0) ? dot16(xa, row, (uint32_t)(k16 >> 4)) : 0;
    for (int i = k16; i < k; i++) {
        acc += (int32_t)xa[i] * (int32_t)row[i];
    }
    return acc;
}

void pie8_dotpanel(int32_t *a, const int8_t *x, const int8_t *w, int k, int n)
{
    if (k <= 0 || k > PIE8_WIN || n <= 0) {
        for (int j = 0; j < n; j++) {
            a[j] = (k > 0) ? panel_scalar(x, w, k, n, j) : 0;
        }
        return;
    }
    const int8_t *xa = align_view(x, k, s_xbuf);
    for (int j0 = 0; j0 < n; j0 += PIE8_PACK_ROWS) {
        const int cnt = (n - j0 < PIE8_PACK_ROWS) ? (n - j0) : PIE8_PACK_ROWS;
        const int kp = pack_rows(w, k, n, j0, cnt);
        if (!kp) {
            for (int jj = 0; jj < cnt; jj++) {
                a[j0 + jj] = panel_scalar(x, w, k, n, j0 + jj);
            }
            continue;
        }
        for (int jj = 0; jj < cnt; jj++) {
            a[j0 + jj] = dot_row_aligned(xa, s_pack + (size_t)jj * (size_t)kp, k);
        }
    }
}

void pie8_dotpair(int32_t *a, int32_t *b,
                  const int8_t *x, const int8_t *y, const int8_t *w, int k, int n)
{
    if (k <= 0 || k > PIE8_WIN || n <= 0) {
        for (int j = 0; j < n; j++) {
            a[j] = (k > 0) ? panel_scalar(x, w, k, n, j) : 0;
            b[j] = (k > 0) ? panel_scalar(y, w, k, n, j) : 0;
        }
        return;
    }
    const int8_t *xa = align_view(x, k, s_xbuf);
    const int8_t *ya = align_view(y, k, s_ybuf);
    for (int j0 = 0; j0 < n; j0 += PIE8_PACK_ROWS) {
        const int cnt = (n - j0 < PIE8_PACK_ROWS) ? (n - j0) : PIE8_PACK_ROWS;
        const int kp = pack_rows(w, k, n, j0, cnt);
        if (!kp) {
            for (int jj = 0; jj < cnt; jj++) {
                a[j0 + jj] = panel_scalar(x, w, k, n, j0 + jj);
                b[j0 + jj] = panel_scalar(y, w, k, n, j0 + jj);
            }
            continue;
        }
        for (int jj = 0; jj < cnt; jj++) {
            const int8_t *row = s_pack + (size_t)jj * (size_t)kp;
            a[j0 + jj] = dot_row_aligned(xa, row, k);
            b[j0 + jj] = dot_row_aligned(ya, row, k);
        }
    }
}

/* 4 帧共享一个面板：按行块重排一次，4 个点积都从 RAM 里的行主序副本读。
 * 与 4 次 pie8_dotpanel 的结果逐位相同（同为精确 int32 累加，无舍入）。 */
void pie8_dotquad(int32_t *out, int stride,
                  const int8_t *x0, const int8_t *x1,
                  const int8_t *x2, const int8_t *x3,
                  const int8_t *w, int k, int n)
{
    if (k <= 0 || k > PIE8_WIN || n <= 0) {
        for (int j = 0; j < n; j++) {
            out[0 * stride + j] = (k > 0) ? panel_scalar(x0, w, k, n, j) : 0;
            out[1 * stride + j] = (k > 0) ? panel_scalar(x1, w, k, n, j) : 0;
            out[2 * stride + j] = (k > 0) ? panel_scalar(x2, w, k, n, j) : 0;
            out[3 * stride + j] = (k > 0) ? panel_scalar(x3, w, k, n, j) : 0;
        }
        return;
    }
    const int8_t *xa0 = align_view(x0, k, s_xbuf);
    const int8_t *xa1 = align_view(x1, k, s_ybuf);
    const int8_t *xa2 = align_view(x2, k, s_zbuf);
    const int8_t *xa3 = align_view(x3, k, s_tbuf);
    for (int j0 = 0; j0 < n; j0 += PIE8_PACK_ROWS) {
        const int cnt = (n - j0 < PIE8_PACK_ROWS) ? (n - j0) : PIE8_PACK_ROWS;
        const int kp = pack_rows(w, k, n, j0, cnt);
        if (!kp) {
            for (int jj = 0; jj < cnt; jj++) {
                const int j = j0 + jj;
                out[0 * stride + j] = panel_scalar(x0, w, k, n, j);
                out[1 * stride + j] = panel_scalar(x1, w, k, n, j);
                out[2 * stride + j] = panel_scalar(x2, w, k, n, j);
                out[3 * stride + j] = panel_scalar(x3, w, k, n, j);
            }
            continue;
        }
        for (int jj = 0; jj < cnt; jj++) {
            const int j = j0 + jj;
            const int8_t *row = s_pack + (size_t)jj * (size_t)kp;
            out[0 * stride + j] = dot_row_aligned(xa0, row, k);
            out[1 * stride + j] = dot_row_aligned(xa1, row, k);
            out[2 * stride + j] = dot_row_aligned(xa2, row, k);
            out[3 * stride + j] = dot_row_aligned(xa3, row, k);
        }
    }
}