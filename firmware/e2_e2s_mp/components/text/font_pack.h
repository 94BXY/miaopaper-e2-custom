#pragma once
/* font_pack.h — 压缩点阵字库包访问接口。 */
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t px;
    const uint8_t *data;
    size_t data_len;
    const uint32_t *offsets;   /* blocks + 1 个偏移（相对于 data） */
    uint16_t blocks;
    uint16_t glyph_bytes;
} font_pack_t;

/* 返回指定 px(10/12/14/16) 的压缩字库；未启用或不存在返回 NULL。 */
const font_pack_t *font_pack_get(uint8_t px);

/* 轻量 zlib 解压（无预设字典、距离不超过已输出长度）；成功返回解压字节数，失败 -1。 */
int font_pack_inflate_raw(uint8_t *dst, size_t cap, const uint8_t *src, size_t src_len);
