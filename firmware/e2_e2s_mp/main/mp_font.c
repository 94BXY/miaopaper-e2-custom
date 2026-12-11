/* mp_font.c — Adafruit-GFX font renderer and HZK16 draw.
 *
 * font16.h/font8x16-era tables come from Miaopaper (MIT repository; the
 * generated font data itself has no separate license — internal builds only).
 * The UI/clock tables are generated from Inter (SIL OFL 1.1) by
 * tools/gen_ui_font.py; see main/fonts/NOTICE.md.
 */
#include "mp_font.h"

#include <stddef.h>
#include <string.h>

#include "gfx.h"
#include "mp_store.h"
#include "reader_cfg.h"
#include "text.h"

#ifndef PROGMEM
#define PROGMEM
#endif

#include "fonts/font16.h"
#include "fonts/font_ui16.h"
#include "fonts/font_num26.h"
#include "fonts/font_clock.h"
#include "fonts/font_small_ascii.h"

/* Adafruit-GFX 字体位图是**位连续**打包的：一个 glyph 的行与行之间不补齐到
 * 字节边界。gfx_blit1() 的契约是"每行 stride 字节"，直接传 (w+7)/8 会让
 * 宽度不是 8 的倍数的字形逐行错位（PORT_SPEC §4.8-1，时钟/ASCII 变噪声即此）。
 * 因此这里按 bit 递增贴图；gfx.h 的 stride 契约保持不变（HZK16 仍用 stride 2）。 */
static void blit_bits(uint8_t *fb, int x, int y, int w, int h,
                      const uint8_t *bits, int black)
{
    size_t bit = 0;
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++, bit++) {
            if (bits[bit >> 3] & (uint8_t)(0x80u >> (bit & 7))) {
                gfx_px(fb, x + i, y + j, black);
            }
        }
    }
}

/* 字形表实际项数 = last - first（font16.h 少最后一项，声明的 last 是 0x7E
 * 而表只到 0x7D；按 last 取会读表外）。新生成的 Inter 表按旧约定把 last
 * 写成“最后一个字形 + 1”，所以这里的算式同样适用。越界字节按空格的
 * xAdvance 前进、不绘制——与 mp_page.c 的 mp_ascii_adv() 同一规则。 */
static int gfx_adv(const GFXfont *font, unsigned c)
{
    if (!font || !font->glyph) {
        return 1;
    }
    int count = (int)font->last - (int)font->first;
    int idx = (int)c - (int)font->first;
    if (idx >= 0 && idx < count) {
        return font->glyph[idx].xAdvance;
    }
    int space = (int)' ' - (int)font->first;
    if (space >= 0 && space < count) {
        return font->glyph[space].xAdvance;
    }
    return 1;
}

static const GFXglyph *gfx_glyph(const GFXfont *font, unsigned c)
{
    if (!font || !font->glyph) {
        return NULL;
    }
    int count = (int)font->last - (int)font->first;
    int idx = (int)c - (int)font->first;
    if (idx < 0 || idx >= count) {
        return NULL;
    }
    return &font->glyph[idx];
}

int mp_gfx_width(const GFXfont *font, const char *s)
{
    if (!font || !s) {
        return 0;
    }
    int w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        w += gfx_adv(font, *p);
    }
    return w;
}

void mp_gfx_text(uint8_t *fb, const GFXfont *font, int x, int baseline,
                 const char *s)
{
    mp_gfx_text_color(fb, font, x, baseline, s, 1);
}

void mp_gfx_text_color(uint8_t *fb, const GFXfont *font, int x, int baseline,
                       const char *s, int black)
{
    if (!fb || !font || !s) {
        return;
    }
    int cx = x;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        const GFXglyph *g = gfx_glyph(font, *p);
        if (g && g->width && g->height) {
            blit_bits(fb, cx + g->xOffset, baseline + g->yOffset, g->width,
                      g->height, font->bitmap + g->bitmapOffset, black);
        }
        cx += gfx_adv(font, *p);
    }
}

void mp_hz_char(uint8_t *fb, uint8_t hi, uint8_t lo, int x, int y)
{
    mp_hz_char_color(fb, hi, lo, x, y, 1);
}

void mp_hz_char_color(uint8_t *fb, uint8_t hi, uint8_t lo, int x, int y,
                      int black)
{
    const uint8_t *g = text_hz16_glyph(hi, lo);
    if (!g) {
        /* 与 Miaopaper 的 draw_hz_char() 一致：没有字模就不画，仍前进 16 px。
         * 画空心框会让 GB2312 里的半角空格显示成方框（PORT_SPEC §4.8-2）。 */
        return;
    }
    for (int j = 0; j < 16; j++) {
        uint16_t row = (uint16_t)(((uint16_t)g[j * 2] << 8) | g[j * 2 + 1]);
        for (int i = 0; i < 16; i++) {
            if (row & (uint16_t)(0x8000u >> i)) {
                gfx_px(fb, x + i, y + j, black);
            }
        }
    }
}

int mp_text_width(const char *s, uint8_t enc)
{
    if (!s) {
        return 0;
    }
    if (enc == MP_ENC_GB2312) {
        int n = 0;
        for (const unsigned char *p = (const unsigned char *)s; *p;) {
            if (p[0] >= 0xA1 && p[1] >= 0xA1) {
                p += 2;
            } else if (*p == '\r' || *p == '\n') {
                p++;
                continue;
            } else {
                p++;
            }
            n += 16;
        }
        return n;
    }
    return mp_gfx_width(&Dialog_plain_16, s);
}

void mp_text_draw(uint8_t *fb, const char *s, uint8_t enc, int x, int baseline,
                  int max_w)
{
    mp_text_draw_color(fb, s, enc, x, baseline, max_w, 1);
}

void mp_text_draw_color(uint8_t *fb, const char *s, uint8_t enc, int x,
                        int baseline, int max_w, int black)
{
    if (!fb || !s) {
        return;
    }
    if (enc != MP_ENC_GB2312) {
        /* Clip to max_w using glyph advances, then draw with the GFX font. */
        char clipped[64];
        int ci = 0;
        int cx = 0;
        const GFXfont *font = &Dialog_plain_16;
        for (const unsigned char *p = (const unsigned char *)s; *p && ci < 63; p++) {
            int adv = gfx_adv(font, *p);
            if (max_w > 0 && cx + adv > max_w) {
                break;
            }
            clipped[ci++] = (char)*p;
            cx += adv;
        }
        clipped[ci] = '\0';
        mp_gfx_text_color(fb, font, x, baseline, clipped, black);
        return;
    }

    int cx = x;
    int y = baseline - 12;   /* HZK glyph top for a 16 px line with baseline 12 */
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        if (p[0] >= 0xA1 && p[1] >= 0xA1) {
            if (max_w > 0 && cx - x + 16 > max_w) {
                break;
            }
            mp_hz_char_color(fb, p[0], p[1], cx, y, black);
            cx += 16;
            p += 2;
        } else {
            unsigned c = *p++;
            if (c == '\r' || c == '\n') {
                continue;
            }
            if (c < 0x20 || c > 0x7E) {
                c = ' ';
            }
            if (max_w > 0 && cx - x + 16 > max_w) {
                break;
            }
            /* A3 zone = full-width ASCII in the HZK16 file. */
            mp_hz_char_color(fb, 0xA3, (uint8_t)(c + 0x80), cx, y, black);
            cx += 16;
        }
    }
}

/* 竖屏画布像素逆时针旋转 90 度写入横屏逻辑帧：lx = vy, ly = (READER_FB_H - 1) - vx。 */
static inline void rot90ccw_px(uint8_t *fb, int vx, int vy, int black)
{
    if (vx < 0 || vx >= READER_FB_H || vy < 0 || vy >= READER_FB_W) {
        return;
    }
    gfx_px(fb, vy, (READER_FB_H - 1) - vx, black);
}

static void blit_bits_rot90ccw(uint8_t *fb, int vx, int vy, int w, int h,
                               const uint8_t *bits, int black)
{
    size_t bit = 0;
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++, bit++) {
            if (bits[bit >> 3] & (uint8_t)(0x80u >> (bit & 7))) {
                rot90ccw_px(fb, vx + i, vy + j, black);
            }
        }
    }
}

static void hz_char_rot90ccw(uint8_t *fb, uint8_t hi, uint8_t lo, int vx, int vy,
                             int black)
{
    const uint8_t *g = text_hz16_glyph(hi, lo);
    if (!g) {
        return;
    }
    for (int j = 0; j < 16; j++) {
        uint16_t row = (uint16_t)(((uint16_t)g[j * 2] << 8) | g[j * 2 + 1]);
        for (int i = 0; i < 16; i++) {
            if (row & (uint16_t)(0x8000u >> i)) {
                rot90ccw_px(fb, vx + i, vy + j, black);
            }
        }
    }
}

void mp_gfx_text_rot90ccw(uint8_t *fb, const GFXfont *font, int vx,
                          int vbaseline, const char *s, int black)
{
    if (!fb || !font || !s) {
        return;
    }
    int cvx = vx;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        const GFXglyph *g = gfx_glyph(font, *p);
        if (g && g->width && g->height) {
            blit_bits_rot90ccw(fb, cvx + g->xOffset, vbaseline + g->yOffset,
                               g->width, g->height,
                               font->bitmap + g->bitmapOffset, black);
        }
        cvx += gfx_adv(font, *p);
    }
}

void mp_text_draw_rot90ccw(uint8_t *fb, const char *s, uint8_t enc, int vx,
                           int vbaseline, int max_w)
{
    if (!fb || !s) {
        return;
    }
    if (enc != MP_ENC_GB2312) {
        char clipped[81];
        int ci = 0;
        int cvx = 0;
        const GFXfont *font = &Dialog_plain_16;
        for (const unsigned char *p = (const unsigned char *)s;
             *p && ci < (int)(sizeof(clipped) - 1); p++) {
            if (*p == '\r' || *p == '\n') {
                continue;
            }
            int adv = gfx_adv(font, *p);
            if (max_w > 0 && cvx + adv > max_w) {
                break;
            }
            clipped[ci++] = (char)*p;
            cvx += adv;
        }
        clipped[ci] = '\0';
        mp_gfx_text_rot90ccw(fb, font, vx, vbaseline, clipped, 1);
        return;
    }

    int cvx = vx;
    int vy = vbaseline - 12;
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        if (p[0] >= 0xA1 && p[1] >= 0xA1) {
            if (max_w > 0 && cvx - vx + 16 > max_w) {
                break;
            }
            hz_char_rot90ccw(fb, p[0], p[1], cvx, vy, 1);
            cvx += 16;
            p += 2;
        } else {
            unsigned c = *p++;
            if (c == '\r' || c == '\n') {
                continue;
            }
            if (c < 0x20 || c > 0x7E) {
                c = ' ';
            }
            if (max_w > 0 && cvx - vx + 16 > max_w) {
                break;
            }
            hz_char_rot90ccw(fb, 0xA3, (uint8_t)(c + 0x80), cvx, vy, 1);
            cvx += 16;
        }
    }
}

/* ================================================================== *
 * 多字号点阵渲染器 (10 / 12 / 14 / 16 px + 20/24 px 2x 锐利放大 ASCII)
 * ================================================================== */
static inline void plot_px_opt(uint8_t *fb, int x, int y, int black, int rot90)
{
    if (rot90) {
        rot90ccw_px(fb, x, y, black);
    } else {
        gfx_px(fb, x, y, black);
    }
}

static void draw_fixed_ascii_px(uint8_t *fb, uint8_t code, uint8_t px,
                                int x, int y, int black, int rot90)
{
    if (code < 0x20u || code > 0x7Eu) {
        code = ' ';
    }
    int idx = (int)code - 0x20;
    if (px == 16u) {
        const GFXglyph *g = gfx_glyph(&Inter_UI_16, code);
        if (g && g->width && g->height) {
            if (rot90) {
                blit_bits_rot90ccw(fb, x + g->xOffset, y + 13 + g->yOffset,
                                   g->width, g->height,
                                   Inter_UI_16.bitmap + g->bitmapOffset, black);
            } else {
                blit_bits(fb, x + g->xOffset, y + 13 + g->yOffset,
                          g->width, g->height,
                          Inter_UI_16.bitmap + g->bitmapOffset, black);
            }
        }
        return;
    }
    if (px == 20u || px == 24u) {
        /* 2x 整数倍放大 5x10 或 6x12，单词大标题零额外字库体积且锐利！ */
        int bw = (px == 20u) ? 5 : 6;
        int bh = (px == 20u) ? 10 : 12;
        const uint8_t *rows = (px == 20u) ? k_ascii_5x10[idx] : k_ascii_6x12[idx];
        for (int r = 0; r < bh; r++) {
            uint8_t bits = rows[r];
            for (int c = 0; c < bw; c++) {
                if (bits & (uint8_t)(1u << (bw - 1 - c))) {
                    plot_px_opt(fb, x + c * 2,     y + r * 2,     black, rot90);
                    plot_px_opt(fb, x + c * 2 + 1, y + r * 2,     black, rot90);
                    plot_px_opt(fb, x + c * 2,     y + r * 2 + 1, black, rot90);
                    plot_px_opt(fb, x + c * 2 + 1, y + r * 2 + 1, black, rot90);
                }
            }
        }
        return;
    }

    int w = (px == 10u) ? 5 : (px == 12u) ? 6 : 7;
    int h = (px == 10u) ? 10 : (px == 12u) ? 12 : 14;
    const uint8_t *rows = (px == 10u) ? k_ascii_5x10[idx]
                        : (px == 12u) ? k_ascii_6x12[idx]
                                      : k_ascii_7x14[idx];
    for (int r = 0; r < h; r++) {
        uint8_t bits = rows[r];
        for (int c = 0; c < w; c++) {
            if (bits & (uint8_t)(1u << (w - 1 - c))) {
                plot_px_opt(fb, x + c, y + r, black, rot90);
            }
        }
    }
}

static void draw_hz_px(uint8_t *fb, uint8_t px, uint8_t hi, uint8_t lo,
                       int x, int y, int black, int rot90)
{
    uint8_t qpx = (px == 10u || px == 12u || px == 14u) ? px : 16u;
    const uint8_t *g = text_hz_glyph(qpx, hi, lo);
    if (!g) {
        return;
    }
    for (int r = 0; r < (int)qpx; r++) {
        uint16_t row = (uint16_t)(((uint16_t)g[r * 2] << 8) | g[r * 2 + 1]);
        for (int c = 0; c < (int)qpx; c++) {
            if (row & (uint16_t)(0x8000u >> c)) {
                plot_px_opt(fb, x + c, y + r, black, rot90);
            }
        }
    }
}

int mp_mix_char_adv(uint32_t cp, uint8_t px)
{
    if (cp < 0x80u) {
        if (px == 16u) return gfx_adv(&Inter_UI_16, (unsigned)cp);
        if (px == 10u) return 6;   /* 5 + 1 tracking */
        if (px == 12u) return 6;
        if (px == 14u) return 7;
        if (px == 20u) return 11;  /* 10 + 1 */
        if (px == 24u) return 12;
        return 8;
    }
    if (px == 10u) return 11;      /* 10 + 1 tracking */
    if (px == 12u) return 12;
    if (px == 14u) return 15;      /* 14 + 1 tracking */
    return 16;
}

static int utf8_next_cp(const uint8_t *s, uint32_t *out_cp)
{
    uint8_t b0 = s[0];
    if (b0 < 0x80u) {
        *out_cp = b0;
        return 1;
    }
    if ((b0 & 0xE0u) == 0xC0u && (s[1] & 0xC0u) == 0x80u) {
        *out_cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(s[1] & 0x3Fu);
        return 2;
    }
    if ((b0 & 0xF0u) == 0xE0u && (s[1] & 0xC0u) == 0x80u && (s[2] & 0xC0u) == 0x80u) {
        *out_cp = ((uint32_t)(b0 & 0x0Fu) << 12) | ((uint32_t)(s[1] & 0x3Fu) << 6) |
                  (uint32_t)(s[2] & 0x3Fu);
        return 3;
    }
    if ((b0 & 0xF8u) == 0xF0u && (s[1] & 0xC0u) == 0x80u &&
        (s[2] & 0xC0u) == 0x80u && (s[3] & 0xC0u) == 0x80u) {
        *out_cp = ((uint32_t)(b0 & 0x07u) << 18) | ((uint32_t)(s[1] & 0x3Fu) << 12) |
                  ((uint32_t)(s[2] & 0x3Fu) << 6) | (uint32_t)(s[3] & 0x3Fu);
        return 4;
    }
    *out_cp = '?';
    return 1;
}

int mp_utf8_width_px(const char *utf8, uint8_t px)
{
    if (!utf8) return 0;
    int w = 0;
    const uint8_t *p = (const uint8_t *)utf8;
    while (*p) {
        uint32_t cp = 0;
        p += utf8_next_cp(p, &cp);
        if (cp == '\r' || cp == '\n') continue;
        w += mp_mix_char_adv(cp, px);
    }
    return w;
}

/* 内置 10x9 高清键帽与 UI 符号点阵（GB2312 未收录 ◀ ▶ ▭ ♪ 等符号，统一直接绘制）。 */
static int draw_builtin_symbol_px(uint8_t *fb, uint32_t cp, uint8_t px,
                                  int x, int y_top, int black)
{
    static const uint16_t k_sym_left[9] = {
        0x010, 0x030, 0x070, 0x0F0, 0x1F0, 0x0F0, 0x070, 0x030, 0x010
    };
    static const uint16_t k_sym_right[9] = {
        0x100, 0x180, 0x1C0, 0x1E0, 0x1F0, 0x1E0, 0x1C0, 0x180, 0x100
    };
    static const uint16_t k_sym_capsule[9] = {
        0x000, 0x000, 0x1FE, 0x201, 0x201, 0x201, 0x1FE, 0x000, 0x000
    };
    static const uint16_t k_sym_circle[9] = {
        0x070, 0x18C, 0x104, 0x202, 0x202, 0x202, 0x104, 0x18C, 0x070
    };
    static const uint16_t k_sym_cross[9] = {
        0x000, 0x104, 0x18C, 0x0D8, 0x070, 0x0D8, 0x18C, 0x104, 0x000
    };
    static const uint16_t k_sym_dot[9] = {
        0x000, 0x070, 0x0F8, 0x1FC, 0x1FC, 0x1FC, 0x0F8, 0x070, 0x000
    };
    static const uint16_t k_sym_star[9] = {
        0x040, 0x040, 0x0E0, 0x3FE, 0x1FC, 0x0F8, 0x1DC, 0x306, 0x000
    };
    static const uint16_t k_sym_note[9] = {
        0x01E, 0x012, 0x012, 0x012, 0x012, 0x072, 0x0F6, 0x0F7, 0x063
    };
    static const uint16_t k_sym_arrow_r[9] = {
        0x000, 0x010, 0x018, 0x3FC, 0x3FE, 0x3FC, 0x018, 0x010, 0x000
    };
    const uint16_t *rows = NULL;
    switch (cp) {
    case 0x25C0u: rows = k_sym_left; break;     /* ◀ */
    case 0x25B6u: rows = k_sym_right; break;    /* ▶ */
    case 0x25ADu: rows = k_sym_capsule; break;  /* ▭ */
    case 0x25CBu: rows = k_sym_circle; break;   /* ○ */
    case 0x00D7u: rows = k_sym_cross; break;    /* × */
    case 0x25CFu: rows = k_sym_dot; break;      /* ● */
    case 0x2605u: rows = k_sym_star; break;     /* ★ */
    case 0x266Au: rows = k_sym_note; break;     /* ♪ */
    case 0x2192u: rows = k_sym_arrow_r; break;  /* → */
    default: return 0;
    }
    int yo = (px > 9u) ? ((int)px - 9) / 2 : 0;
    for (int r = 0; r < 9; r++) {
        uint16_t bits = rows[r];
        for (int c = 0; c < 10; c++) {
            if (bits & (uint16_t)(0x200u >> c)) {
                gfx_px(fb, x + c, y_top + yo + r, black);
            }
        }
    }
    return 1;
}

int mp_utf8_draw_px(uint8_t *fb, int x, int y_top, const char *utf8,
                    uint8_t px, int max_w, int black)
{
    if (!fb || !utf8) return 0;
    int cx = x;
    int limit = (max_w > 0) ? (x + max_w) : READER_FB_W;
    const uint8_t *p = (const uint8_t *)utf8;
    while (*p) {
        uint32_t cp = 0;
        p += utf8_next_cp(p, &cp);
        if (cp == '\r' || cp == '\n') continue;
        int adv = mp_mix_char_adv(cp, px);
        if (cx + adv > limit) break;
        if (cp < 0x80u) {
            draw_fixed_ascii_px(fb, (uint8_t)cp, px, cx, y_top, black, 0);
        } else if (!draw_builtin_symbol_px(fb, cp, px, cx, y_top, black)) {
            uint8_t hi = 0, lo = 0;
            if (text_utf8_to_gb2312(cp, &hi, &lo)) {
                draw_hz_px(fb, px, hi, lo, cx, y_top, black, 0);
            }
        }
        cx += adv;
    }
    return cx - x;
}

void mp_utf8_draw_center_px(uint8_t *fb, int y_top, const char *utf8,
                            uint8_t px, int black)
{
    if (!fb || !utf8) return;
    int w = mp_utf8_width_px(utf8, px);
    int x = (READER_FB_W - w) / 2;
    if (x < 2) x = 2;
    mp_utf8_draw_px(fb, x, y_top, utf8, px, READER_FB_W - x, black);
}

void mp_text_draw_px(uint8_t *fb, const char *s, uint8_t enc, uint8_t px,
                     int x, int y_top, int max_w, int black, int rot90)
{
    if (!fb || !s) return;
    int cx = x;
    int limit = (max_w > 0) ? (x + max_w) : (rot90 ? READER_FB_H : READER_FB_W);
    const uint8_t *p = (const uint8_t *)s;
    if (enc == MP_ENC_GB2312) {
        while (*p) {
            if (p[0] == '\r' || p[0] == '\n') { p++; continue; }
            if (p[0] >= 0xA1u && p[1] >= 0xA1u) {
                int adv = mp_mix_char_adv(0x4E00u, px);
                if (cx + adv > limit) break;
                draw_hz_px(fb, px, p[0], p[1], cx, y_top, black, rot90);
                cx += adv;
                p += 2;
            } else {
                uint8_t c = *p++;
                if (c < 0x20u || c > 0x7Eu) c = ' ';
                int adv = mp_mix_char_adv(c, px);
                if (cx + adv > limit) break;
                draw_fixed_ascii_px(fb, c, px, cx, y_top, black, rot90);
                cx += adv;
            }
        }
    } else {
        while (*p) {
            uint8_t c = *p++;
            if (c == '\r' || c == '\n') continue;
            if (c < 0x20u || c > 0x7Eu) c = ' ';
            int adv = mp_mix_char_adv(c, px);
            if (cx + adv > limit) break;
            draw_fixed_ascii_px(fb, c, px, cx, y_top, black, rot90);
            cx += adv;
        }
    }
}
