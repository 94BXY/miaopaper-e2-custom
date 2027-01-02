/* pie8.h — ESP32-S3 PIE int8 点积内核（见 pie8.c）。
 * 语义与 q8base.h 中的 dotpanel()/dotpair24() 完全一致：精确 32 位整数和。
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int pie8_available(void);

/* 单行点积：sum(x[i]*w[i]), i<k */
int32_t pie8_dot(const int8_t *x, const int8_t *w, int k);

/* a[j] = dot(x, w + j*k) */
void pie8_dotpanel(int32_t *a, const int8_t *x, const int8_t *w, int k, int n);

/* a[j] = dot(x, w + j*k); b[j] = dot(y, w + j*k) */
void pie8_dotpair(int32_t *a, int32_t *b,
                  const int8_t *x, const int8_t *y, const int8_t *w, int k, int n);

/* 4 帧共用一行权重：out[i*stride + j] = dot(xi, w + j*k), i=0..3。
 * 每行权重只从 flash 读一遍到对齐缓冲，再给 4 个输入向量复用。 */
void pie8_dotquad(int32_t *out, int stride,
                  const int8_t *x0, const int8_t *x1,
                  const int8_t *x2, const int8_t *x3,
                  const int8_t *w, int k, int n);

#ifdef __cplusplus
}
#endif