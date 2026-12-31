/* text_font.c — 8x16 ASCII 与 16x16 GB2312 字模绘制(DESIGN §5.1/§5.3)。
 *
 * - ASCII(0x20..0x7E)来自 font8x16.c:8x16,垂直偏移 READER_ASCII_DY;
 * - 非 ASCII 固定 16 px 步进:UTF-8 用 gb2312_map.bin 做 Unicode→区位正向
 *   二分查找,GBK 直接按双字节码算区位槽;再取 hz16_gb2312.bin 的 32 B 字模;
 * - GB2312 覆盖不到的字(含 733 个未分配区位)与解码失败画 16 px 空心框;
 * - tab = 32 px 空白(不画点);其余 <0x20 不占宽。
 * 资产由 CMakeLists 以 EMBED_FILES 嵌入;缺失时全部 CJK 画空心框并降级显示,
 * 不 assert(PC 单测用 text_assets_set_host() 注入文件内容)。
 */
#include <stddef.h>
#include <stdint.h>

#include "text.h"

#include <string.h>

#include "gfx.h"
#include "rc_common.h"

#include "text_internal.h"
#include "font_pack.h"

static const char *TAG = "text";

#if defined(TEXT_ASSET_HZ_PACK)
/* 压缩字库按 64 字块解压到 2 KiB 缓存；inflate 用 ESP32-S3 ROM 里的 miniz。 */
extern size_t tinfl_decompress_mem_to_mem(void *pOut_buf, size_t out_buf_len,
                                          const void *pSrc_buf, size_t src_buf_len,
                                          int flags);
#define TX_TINFL_ZLIB_HEADER 1
#define TX_PACK_BLOCK_GLYPHS 64u
static uint8_t s_pack_cache[TX_PACK_BLOCK_GLYPHS * 32u];
static uint8_t s_pack_cache_px;
static int16_t s_pack_cache_blk = -1;
#endif

/* ------------------------------------------------------------------ *
 * 资产状态
 * ------------------------------------------------------------------ */
static const uint8_t *s_hz10;
static size_t s_hz10_len;
static const uint8_t *s_hz12;
static size_t s_hz12_len;
static const uint8_t *s_hz14;
static size_t s_hz14_len;
static const uint8_t *s_hz16;
static size_t s_hz16_len;
static const uint8_t *s_map;
static size_t s_map_len;
static uint16_t s_map_count;
static bool s_assets_done;
static bool s_map_ok;

/* 区位槽是否有字(GB2312 只分配了 8178 个槽里的 7445 个) */
static uint8_t s_slot_valid[(TEXT_HZ16_SLOTS + 7u) / 8u];
static bool s_slot_valid_done;

static inline uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void slot_bits_build(void)
{
    if (s_slot_valid_done) {
        return;
    }
    s_slot_valid_done = true;
    memset(s_slot_valid, 0, sizeof(s_slot_valid));
    if (!s_map_ok) {
        return;
    }
    for (uint32_t i = 0; i < s_map_count; i++) {
        uint16_t slot = rd_u16(s_map + TEXT_MAP_HEADER_BYTES + (size_t)i * 4u + 2u);
        if (slot < TEXT_HZ16_SLOTS) {
            s_slot_valid[slot >> 3] |= (uint8_t)(1u << (slot & 7u));
        }
    }
}

static bool slot_is_valid(uint16_t slot)
{
    slot_bits_build();
    if (slot >= TEXT_HZ16_SLOTS) {
        return false;
    }
    return (s_slot_valid[slot >> 3] & (uint8_t)(1u << (slot & 7u))) != 0;
}

/* 校验 gb2312_map.bin 头(magic/版本/长度/CRC)。失败只降级,不 assert。 */
static void map_validate(void)
{
    s_map_ok = false;
    s_slot_valid_done = false;
    s_map_count = 0;

    if (!s_map || s_map_len < TEXT_MAP_HEADER_BYTES) {
        TX_LOGW(TAG, "gb2312_map.bin missing: CJK drawn as hollow boxes");
        return;
    }
    if (s_map[0] != TEXT_MAP_MAGIC0 || s_map[1] != TEXT_MAP_MAGIC1 ||
        s_map[2] != TEXT_MAP_MAGIC2 || s_map[3] != TEXT_MAP_MAGIC3) {
        TX_LOGE(TAG, "gb2312_map.bin bad magic");
        return;
    }
    uint16_t count = rd_u16(s_map + 4);
    uint16_t ver = rd_u16(s_map + 6);
    if ((size_t)count * TEXT_MAP_ENTRY_BYTES + TEXT_MAP_HEADER_BYTES != s_map_len) {
        TX_LOGE(TAG, "gb2312_map.bin size mismatch: %u entries, %u B",
                (unsigned)count, (unsigned)s_map_len);
        return;
    }
    uint32_t crc = rd_u32(s_map + 8);
    uint32_t calc = rc_crc32_ieee(s_map + TEXT_MAP_HEADER_BYTES,
                                  (size_t)count * TEXT_MAP_ENTRY_BYTES);
    if (crc != calc) {
        TX_LOGE(TAG, "gb2312_map.bin crc mismatch: %08lx != %08lx",
                (unsigned long)crc, (unsigned long)calc);
        return;
    }
    if (ver != TEXT_MAP_VERSION) {
        TX_LOGW(TAG, "gb2312_map.bin version %u (expected %u)",
                (unsigned)ver, (unsigned)TEXT_MAP_VERSION);
    }
    bool font_ok = (s_hz16 != NULL && s_hz16_len >= TEXT_HZ16_BYTES);
#if defined(TEXT_ASSET_HZ_PACK)
    font_ok = font_ok || (font_pack_get(16u) != NULL);
#endif
    if (!font_ok) {
        TX_LOGW(TAG, "hz16 font missing or short: %u B", (unsigned)s_hz16_len);
        return;
    }
    s_map_count = count;
    s_map_ok = true;
    TX_LOGI(TAG, "font assets ok: %u map entries, hz16 %u B",
            (unsigned)s_map_count, (unsigned)s_hz16_len);
}

static void ensure_assets(void)
{
    if (s_assets_done) {
        return;
    }
    s_assets_done = true;
    /* 两份资产各自独立:只取 CMake 实际嵌入的那份,缺失的一份降级为
     * "查不到字模"(CJK 画空心框),不会引用不存在的 _binary_* 符号。 */
#if defined(TEXT_ASSET_HZ10_EMBEDDED)
    s_hz10 = hz10_gb2312_start;
    s_hz10_len = (size_t)(hz10_gb2312_end - hz10_gb2312_start);
#endif
#if defined(TEXT_ASSET_HZ12_EMBEDDED)
    s_hz12 = hz12_gb2312_start;
    s_hz12_len = (size_t)(hz12_gb2312_end - hz12_gb2312_start);
#endif
#if defined(TEXT_ASSET_HZ14_EMBEDDED)
    s_hz14 = hz14_gb2312_start;
    s_hz14_len = (size_t)(hz14_gb2312_end - hz14_gb2312_start);
#endif
#if defined(TEXT_ASSET_HZ16_EMBEDDED)
    s_hz16 = hz16_gb2312_start;
    s_hz16_len = (size_t)(hz16_gb2312_end - hz16_gb2312_start);
#else
    TX_LOGW(TAG, "hz16_gb2312.bin not embedded: run tools/gen_hz16.py");
#endif
#if defined(TEXT_ASSET_MAP_EMBEDDED)
    s_map = gb2312_map_start;
    s_map_len = (size_t)(gb2312_map_end - gb2312_map_start);
#else
    TX_LOGW(TAG, "gb2312_map.bin not embedded: run tools/gen_gb2312_map.py");
#endif
    map_validate();
}

#ifdef TEXT_HOST_BUILD
void text_assets_set_host(const uint8_t *hz16, size_t hz16_len,
                          const uint8_t *map, size_t map_len)
{
    s_hz16 = hz16;
    s_hz16_len = hz16_len;
    s_map = map;
    s_map_len = map_len;
    s_assets_done = true;
    map_validate();
}
#endif

bool tx_font_assets_ok(void)
{
    ensure_assets();
    bool font_ok = (s_hz16 != NULL && s_hz16_len >= TEXT_HZ16_BYTES);
#if defined(TEXT_ASSET_HZ_PACK)
    font_ok = font_ok || (font_pack_get(16u) != NULL);
#endif
    return s_map_ok && font_ok;
}

/* Unicode → 区位槽(条目按 Unicode 升序,二分查找)。 */
static bool map_lookup(uint32_t cp, uint16_t *slot)
{
    if (!s_map_ok || cp > 0xFFFFu) {
        return false;
    }
    int lo = 0;
    int hi = (int)s_map_count - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        const uint8_t *e = s_map + TEXT_MAP_HEADER_BYTES + (size_t)mid * 4u;
        uint16_t u = rd_u16(e);
        if (u == (uint16_t)cp) {
            uint16_t s = rd_u16(e + 2u);
            if (s >= TEXT_HZ16_SLOTS) {
                return false;
            }
            *slot = s;
            return true;
        }
        if (u < (uint16_t)cp) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return false;
}

static const uint8_t *glyph_for_slot_px(uint8_t px, uint16_t slot)
{
    if (slot >= TEXT_HZ16_SLOTS) {
        return NULL;
    }
#if defined(TEXT_ASSET_HZ_PACK)
    const font_pack_t *pk = font_pack_get(px);
    if (pk != NULL) {
        uint16_t blk = (uint16_t)(slot / TX_PACK_BLOCK_GLYPHS);
        uint16_t in_blk = (uint16_t)(slot % TX_PACK_BLOCK_GLYPHS);
        if (blk >= pk->blocks) {
            return NULL;
        }
        if (s_pack_cache_px != px || s_pack_cache_blk != (int16_t)blk) {
            uint32_t off0 = pk->offsets[blk];
            uint32_t off1 = pk->offsets[blk + 1u];
            uint16_t g0 = (uint16_t)(blk * TX_PACK_BLOCK_GLYPHS);
            uint16_t ng = (uint16_t)(TEXT_HZ16_SLOTS - g0);
            if (ng > TX_PACK_BLOCK_GLYPHS) {
                ng = TX_PACK_BLOCK_GLYPHS;
            }
            size_t raw_len = (size_t)ng * pk->glyph_bytes;
            if (raw_len > sizeof(s_pack_cache) || off1 <= off0 ||
                off1 > pk->data_len) {
                return NULL;
            }
            size_t got = tinfl_decompress_mem_to_mem(s_pack_cache, raw_len,
                                                     pk->data + off0, off1 - off0,
                                                     TX_TINFL_ZLIB_HEADER);
            if (got == (size_t)-1 || got != raw_len) {
                s_pack_cache_blk = -1;
                return NULL;
            }
            s_pack_cache_px = px;
            s_pack_cache_blk = (int16_t)blk;
        }
        return s_pack_cache + (size_t)in_blk * pk->glyph_bytes;
    }
#endif
    /* 兼容路径：未启用压缩包时使用直接嵌入的原始字库（PC 单测 / 旧资产）。 */
    const uint8_t *table = s_hz16;
    size_t table_len = s_hz16_len;
    size_t glyph_bytes = 32u;
    if (px == 10u && s_hz10) {
        table = s_hz10;
        table_len = s_hz10_len;
        glyph_bytes = 20u;
    } else if (px == 12u && s_hz12) {
        table = s_hz12;
        table_len = s_hz12_len;
        glyph_bytes = 24u;
    } else if (px == 14u && s_hz14) {
        table = s_hz14;
        table_len = s_hz14_len;
        glyph_bytes = 28u;
    }
    if (!table) {
        return NULL;
    }
    size_t off = (size_t)slot * glyph_bytes;
    if (off + glyph_bytes > table_len) {
        return NULL;
    }
    return table + off;
}

static const uint8_t *glyph_for_slot(uint16_t slot)
{
    return glyph_for_slot_px(16u, slot);
}

/* ------------------------------------------------------------------ *
 * 绘制
 * ------------------------------------------------------------------ */
/* 1bpp MSB-first 位图贴到逻辑帧;bit=1 处按 black 置黑(1)或置白(0)。
 * 与 gfx_blit1 的区别:支持 black=0(反显菜单行用白字)。 */
static void blit_glyph(uint8_t *fb, int x, int y, int w, int h,
                       const uint8_t *bits, int stride, int black)
{
    if (!fb || !bits || w <= 0 || h <= 0 || stride <= 0) {
        return;
    }
    for (int j = 0; j < h; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= READER_FB_H) {
            continue;
        }
        const uint8_t *row = bits + (size_t)j * (size_t)stride;
        for (int i = 0; i < w; i++) {
            if (!(row[i >> 3] & (uint8_t)(0x80u >> (i & 7)))) {
                continue;
            }
            int xx = x + i;
            if (xx < 0 || xx >= READER_FB_W) {
                continue;
            }
            uint8_t mask = (uint8_t)(0x80u >> (xx & 7));
            uint8_t *p = &fb[yy * READER_FB_ROW_BYTES + (xx >> 3)];
            if (black) {
                *p &= (uint8_t)~mask;
            } else {
                *p |= mask;
            }
        }
    }
}

int tx_draw_line(uint8_t *fb, int x, int y, const uint8_t *s, size_t len,
                 int max_w, int black, text_enc_t enc)
{
    if (!fb || !s) {
        return 0;
    }
    ensure_assets();

    const bool gbk = (enc == TEXT_ENC_GBK);
    int cx = x;
    int limit = (max_w > 0) ? x + max_w : READER_FB_W;
    size_t i = 0;

    while (i < len) {
        uint32_t cp = 0xFFFD;
        int nb = 1;
        bool pair = false;

        if (gbk) {
            if (s[i] < 0x80u) {
                cp = s[i];
                nb = 1;
            } else if (i + 1u < len && tx_gbk_lead_ok(s[i]) && tx_gbk_trail_ok(s[i + 1u])) {
                cp = TX_GBK_CP(s[i], s[i + 1u]);
                nb = 2;
                pair = true;
            }
        } else {
            int l = tx_utf8_seq_len(s[i]);
            if (l > 0 && i + (size_t)l <= len && tx_utf8_check(s + i, l, &cp)) {
                nb = l;
            }
        }

        int w = tx_char_width(cp);
        if (w == 0) {                       /* 其余控制字符:不占宽 */
            i += (size_t)nb;
            continue;
        }
        if (cx + w > limit) {
            break;
        }
        if (cp == (uint32_t)'\t') {         /* tab = 4 空格宽,不画点 */
            cx += w;
            i += (size_t)nb;
            continue;
        }

        if (cp < 0x80u) {
            const uint8_t *g = font8x16_glyph((unsigned char)cp);
            blit_glyph(fb, cx, y + READER_ASCII_DY, READER_CHAR_W_ASCII, 16, g, 1, black);
        } else {
            const uint8_t *g = NULL;
            if (pair) {
                uint8_t hi = TX_GBK_HI(cp);
                uint8_t lo = TX_GBK_LO(cp);
                if (hi >= 0xA1u && hi <= 0xF7u && lo >= 0xA1u && lo <= 0xFEu) {
                    uint16_t slot = (uint16_t)TEXT_HZ16_SLOT(hi, lo);
                    if (slot_is_valid(slot)) {
                        g = glyph_for_slot(slot);
                    }
                }
            } else {
                uint16_t slot;
                if (map_lookup(cp, &slot)) {
                    g = glyph_for_slot(slot);
                }
            }
            if (g) {
                /* 16 行 × 2 B 大端,MSB 最左,bit=1 墨 */
                blit_glyph(fb, cx, y, READER_CHAR_W_CJK, 16, g, 2, black);
            } else {
                /* GB2312 覆盖不到 / 解码失败:16 px 空心框(DESIGN §5.2) */
                gfx_frame(fb, cx, y, READER_CHAR_W_CJK, READER_CHAR_W_CJK, black);
            }
        }
        cx += w;
        i += (size_t)nb;
    }
    return cx - x;
}

int text_draw_line(uint8_t *fb, int x, int y, const char *utf8, int max_w, int black)
{
    if (!fb || !utf8) {
        return 0;
    }
    return tx_draw_line(fb, x, y, (const uint8_t *)utf8, strlen(utf8), max_w,
                        black, TEXT_ENC_UTF8);
}

int text_measure(const char *utf8)
{
    if (!utf8) {
        return 0;
    }
    size_t len = strlen(utf8);
    size_t i = 0;
    int w = 0;
    while (i < len) {
        uint32_t cp = 0xFFFD;
        int l = tx_utf8_seq_len((uint8_t)utf8[i]);
        if (l > 0 && i + (size_t)l <= len &&
            tx_utf8_check((const uint8_t *)utf8 + i, l, &cp)) {
            i += (size_t)l;
        } else {
            cp = 0xFFFD;
            i += 1u;
        }
        w += tx_char_width(cp);
    }
    return w;
}

/* Miaopaper 兼容层:按 GB2312 区位直接取 32 B 字模。 */
const uint8_t *text_hz16_glyph(uint8_t hi, uint8_t lo)
{
    return text_hz_glyph(16u, hi, lo);
}

const uint8_t *text_hz_glyph(uint8_t px, uint8_t hi, uint8_t lo)
{
    ensure_assets();
    if (hi < 0xA1u || hi > 0xF7u || lo < 0xA1u || lo > 0xFEu) {
        return NULL;
    }
    uint16_t slot = (uint16_t)(((uint16_t)hi - 0xA1u) * TEXT_HZ16_COLS +
                               ((uint16_t)lo - 0xA1u));
    if (!slot_is_valid(slot)) {
        return NULL;
    }
    if (px != 10u && px != 12u && px != 14u && px != 16u) {
        px = 16u;
    }
    const uint8_t *g = glyph_for_slot_px(px, slot);
    if (g == NULL && px != 16u) {
        g = glyph_for_slot_px(16u, slot);
    }
    return g;
}

int text_utf8_to_gb2312(uint32_t cp, uint8_t *hi, uint8_t *lo)
{
    ensure_assets();
    uint16_t slot = 0;
    if (!map_lookup(cp, &slot)) {
        return 0;
    }
    if (hi) {
        *hi = (uint8_t)(0xA1u + (slot / TEXT_HZ16_COLS));
    }
    if (lo) {
        *lo = (uint8_t)(0xA1u + (slot % TEXT_HZ16_COLS));
    }
    return 1;
}
