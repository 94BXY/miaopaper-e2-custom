/* font_pack.c — 自动生成：4 套 GB2312 点阵字库按 64 字块 zlib 压缩存储。 */
#include "font_pack.h"

#include <string.h>

/* ------------------------------------------------------------------ *
 * 轻量 zlib/DEFLATE 解压器
 *
 * 不能用 ROM 的 tinfl_decompress_mem_to_mem：它会在调用者栈上分配
 * tinfl_decompressor（内含 32 KiB 字典），而主任务栈只有 8 KiB，首帧
 * 渲染汉字即栈溢出崩溃（表现为开机即重启、连续两次后被启动自检切回
 * 原厂槽）。这里用约 2 KiB 静态 Huffman 表直接解到 2 KiB 输出块，
 * 栈上只占几百字节。
 *
 * 限制（正好覆盖本项目字库块）：无预设字典；回指距离不超过当前输出
 * 长度（每个块独立压缩，最大 2048 B）；支持 stored / fixed / dynamic
 * 三种 DEFLATE 块。
 * ------------------------------------------------------------------ */
#define FP_MAXBITS 15

typedef struct {
    short count[FP_MAXBITS + 1];
    unsigned short symbol[288];
} fp_huff_t;

typedef struct {
    const uint8_t *src;
    size_t len;
    size_t pos;
    uint32_t bitbuf;
    int bitcnt;
    uint8_t *out;
    size_t cap;
    size_t outpos;
} fp_state_t;

static int fp_bits(fp_state_t *s, int need)
{
    uint32_t val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->pos >= s->len) {
            return -1;
        }
        val |= (uint32_t)s->src[s->pos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = val >> need;
    s->bitcnt -= need;
    return (int)(val & ((1u << need) - 1u));
}

static int fp_build(fp_huff_t *h, const uint8_t *lengths, int n)
{
    memset(h, 0, sizeof(*h));
    for (int i = 0; i < n; i++) {
        if (lengths[i] > FP_MAXBITS) {
            return -1;
        }
        h->count[lengths[i]]++;
    }
    h->count[0] = 0;
    unsigned short offs[FP_MAXBITS + 1];
    int sum = 0;
    for (int len = 1; len <= FP_MAXBITS; len++) {
        offs[len] = (unsigned short)sum;
        sum += h->count[len];
    }
    if (sum > 288) {
        return -1;
    }
    for (int i = 0; i < n; i++) {
        if (lengths[i]) {
            h->symbol[offs[lengths[i]]++] = (unsigned short)i;
        }
    }
    return 0;
}

static int fp_decode(fp_state_t *s, const fp_huff_t *h)
{
    int code = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= FP_MAXBITS; len++) {
        int b = fp_bits(s, 1);
        if (b < 0) {
            return -1;
        }
        code |= b;
        int count = h->count[len];
        if (code - count < first) {
            return h->symbol[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

int font_pack_inflate_raw(uint8_t *dst, size_t cap, const uint8_t *src, size_t src_len)
{
    if (!dst || !src || src_len < 6) {
        return -1;
    }
    if ((src[0] & 0x0fu) != 8u || src[1] & 0x20u) {
        return -1;                          /* 仅支持 deflate、无预设字典 */
    }
    if ((((unsigned)src[0] << 8) | src[1]) % 31u != 0u) {
        return -1;
    }

    fp_state_t s = { src, src_len, 2u, 0u, 0, dst, cap, 0u };
    static fp_huff_t lit;
    static fp_huff_t dist;
    static fp_huff_t clen;

    static const uint8_t order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    static const unsigned short lbase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t lext[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const unsigned short dbase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193,
        12289, 16385, 24577
    };
    static const uint8_t dext[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    int last = 0;
    do {
        int bfinal = fp_bits(&s, 1);
        int btype = fp_bits(&s, 2);
        if (bfinal < 0 || btype < 0 || btype == 3) {
            return -1;
        }
        if (btype == 0) {
            s.bitbuf = 0;
            s.bitcnt = 0;
            if (s.pos + 4u > s.len) {
                return -1;
            }
            unsigned len = (unsigned)s.src[s.pos] | ((unsigned)s.src[s.pos + 1] << 8);
            unsigned nlen = (unsigned)s.src[s.pos + 2] | ((unsigned)s.src[s.pos + 3] << 8);
            s.pos += 4u;
            if ((len ^ 0xFFFFu) != nlen || s.pos + len > s.len ||
                s.outpos + len > s.cap) {
                return -1;
            }
            memcpy(s.out + s.outpos, s.src + s.pos, len);
            s.pos += len;
            s.outpos += len;
        } else {
            if (btype == 1) {
                uint8_t lengths[288];
                for (int i = 0; i < 144; i++) lengths[i] = 8;
                for (int i = 144; i < 256; i++) lengths[i] = 9;
                for (int i = 256; i < 280; i++) lengths[i] = 7;
                for (int i = 280; i < 288; i++) lengths[i] = 8;
                if (fp_build(&lit, lengths, 288) != 0) {
                    return -1;
                }
                for (int i = 0; i < 32; i++) lengths[i] = 5;
                if (fp_build(&dist, lengths, 32) != 0) {
                    return -1;
                }
            } else {
                int nlen = fp_bits(&s, 5) + 257;
                int ndist = fp_bits(&s, 5) + 1;
                int ncode = fp_bits(&s, 4) + 4;
                if (nlen < 0 || ndist < 0 || ncode < 0 ||
                    nlen > 286 || ndist > 30) {
                    return -1;
                }
                uint8_t lengths[320];
                memset(lengths, 0, sizeof(lengths));
                for (int i = 0; i < ncode; i++) {
                    int v = fp_bits(&s, 3);
                    if (v < 0) {
                        return -1;
                    }
                    lengths[order[i]] = (uint8_t)v;
                }
                if (fp_build(&clen, lengths, 19) != 0) {
                    return -1;
                }
                int idx = 0;
                while (idx < nlen + ndist) {
                    int sym = fp_decode(&s, &clen);
                    if (sym < 0) {
                        return -1;
                    }
                    if (sym < 16) {
                        lengths[idx++] = (uint8_t)sym;
                    } else {
                        int rep;
                        uint8_t val = 0;
                        if (sym == 16) {
                            if (idx == 0) {
                                return -1;
                            }
                            val = lengths[idx - 1];
                            rep = fp_bits(&s, 2) + 3;
                        } else if (sym == 17) {
                            rep = fp_bits(&s, 3) + 3;
                        } else {
                            rep = fp_bits(&s, 7) + 11;
                        }
                        if (rep < 0 || idx + rep > nlen + ndist) {
                            return -1;
                        }
                        while (rep--) {
                            lengths[idx++] = val;
                        }
                    }
                }
                if (fp_build(&lit, lengths, nlen) != 0 ||
                    fp_build(&dist, lengths + nlen, ndist) != 0) {
                    return -1;
                }
            }

            for (;;) {
                int sym = fp_decode(&s, &lit);
                if (sym < 0) {
                    return -1;
                }
                if (sym < 256) {
                    if (s.outpos >= s.cap) {
                        return -1;
                    }
                    s.out[s.outpos++] = (uint8_t)sym;
                } else if (sym == 256) {
                    break;
                } else {
                    int li = sym - 257;
                    if (li >= 29) {
                        return -1;
                    }
                    int extra = fp_bits(&s, lext[li]);
                    if (extra < 0) {
                        return -1;
                    }
                    size_t mlen = (size_t)lbase[li] + (size_t)extra;
                    int dsym = fp_decode(&s, &dist);
                    if (dsym < 0 || dsym >= 30) {
                        return -1;
                    }
                    extra = fp_bits(&s, dext[dsym]);
                    if (extra < 0) {
                        return -1;
                    }
                    size_t d = (size_t)dbase[dsym] + (size_t)extra;
                    if (d == 0u || d > s.outpos || s.outpos + mlen > s.cap) {
                        return -1;
                    }
                    for (size_t k = 0; k < mlen; k++) {
                        s.out[s.outpos] = s.out[s.outpos - d];
                        s.outpos++;
                    }
                }
            }
        }
        last = bfinal;
    } while (!last);
    return (int)s.outpos;
}

#if defined(TEXT_ASSET_HZ_PACK)
extern const uint8_t hz10_z_start[] __asm__("_binary_hz10_z_start");
extern const uint8_t hz10_z_end[] __asm__("_binary_hz10_z_end");
static const uint32_t hz10_off[129] = {0, 269, 681, 1089, 1480, 1979, 2533, 3035, 3205, 3235, 3268, 3502, 3818, 4052, 4070, 4088, 4106, 4124, 4142, 4160, 4178, 4196, 4214, 4996, 5793, 6603, 7438, 8260, 9104, 9912, 10712, 11518, 12370, 13216, 14057, 14865, 15665, 16485, 17322, 18165, 18988, 19787, 20639, 21428, 22229, 23036, 23831, 24639, 25458, 26269, 27083, 27910, 28676, 29530, 30396, 31206, 32010, 32844, 33661, 34474, 35287, 36052, 36858, 37702, 38554, 39380, 40173, 40974, 41802, 42640, 43471, 44276, 45099, 45926, 46719, 47532, 48336, 49174, 50029, 50825, 51631, 52323, 52952, 53511, 54215, 54882, 55478, 56044, 56490, 56949, 57500, 58105, 58801, 59432, 60146, 60769, 61416, 61972, 62548, 63171, 63798, 64454, 65166, 65771, 66290, 66964, 67529, 68227, 68866, 69377, 69946, 70618, 71335, 71897, 72507, 72983, 73431, 74024, 74482, 75159, 75708, 76340, 76846, 77515, 78175, 78833, 79410, 80013, 80511};

extern const uint8_t hz12_z_start[] __asm__("_binary_hz12_z_start");
extern const uint8_t hz12_z_end[] __asm__("_binary_hz12_z_end");
static const uint32_t hz12_off[129] = {0, 536, 1073, 1704, 2284, 2875, 3482, 4012, 4503, 4797, 5277, 5556, 5877, 6076, 6096, 6116, 6136, 6156, 6176, 6196, 6216, 6236, 6256, 7308, 8353, 9460, 10557, 11642, 12781, 13891, 14950, 16021, 17161, 18238, 19325, 20395, 21423, 22492, 23592, 24637, 25714, 26725, 27843, 28874, 29950, 31019, 32068, 33149, 34255, 35370, 36447, 37522, 38524, 39637, 40773, 41867, 42926, 44023, 45106, 46174, 47252, 48258, 49319, 50428, 51567, 52669, 53738, 54815, 55883, 56984, 58077, 59135, 60240, 61328, 62404, 63451, 64508, 65596, 66703, 67734, 68811, 69718, 70675, 71627, 72599, 73706, 74706, 75693, 76431, 77306, 78241, 79287, 80316, 81263, 82222, 83186, 84247, 85160, 86115, 87119, 88190, 89217, 90244, 91354, 92442, 93516, 94477, 95565, 96610, 97674, 98626, 99718, 100737, 101813, 102806, 103762, 104818, 105925, 106936, 108027, 109021, 110015, 110875, 111933, 113009, 114124, 115123, 116206, 116996};

extern const uint8_t hz14_z_start[] __asm__("_binary_hz14_z_start");
extern const uint8_t hz14_z_end[] __asm__("_binary_hz14_z_end");
static const uint32_t hz14_off[129] = {0, 589, 1201, 1851, 2476, 3306, 4102, 4834, 5395, 5729, 6247, 6587, 6955, 7146, 7168, 7190, 7212, 7234, 7256, 7278, 7300, 7322, 7344, 8570, 9809, 11090, 12356, 13634, 14944, 16230, 17442, 18703, 20034, 21303, 22565, 23784, 25000, 26276, 27572, 28843, 30141, 31347, 32670, 33877, 35138, 36355, 37584, 38865, 40166, 41467, 42694, 43980, 45152, 46461, 47805, 49096, 50312, 51595, 52879, 54147, 55406, 56555, 57830, 59160, 60499, 61800, 63062, 64305, 65560, 66841, 68126, 69379, 70662, 71908, 73153, 74369, 75610, 76864, 78126, 79304, 80540, 81586, 82717, 83748, 84874, 86107, 87320, 88412, 89259, 90259, 91380, 92599, 93778, 95000, 96254, 97381, 98672, 99793, 100933, 102107, 103420, 104636, 105876, 107189, 108488, 109775, 110930, 112241, 113490, 114786, 115885, 117217, 118429, 119726, 120927, 122120, 123444, 124755, 126004, 127298, 128508, 129681, 130671, 131945, 133229, 134594, 135782, 137084, 138061};

extern const uint8_t hz16_z_start[] __asm__("_binary_hz16_z_start");
extern const uint8_t hz16_z_end[] __asm__("_binary_hz16_z_end");
static const uint32_t hz16_off[129] = {0, 710, 1455, 2266, 3021, 3801, 4578, 5168, 5808, 6228, 6837, 7274, 7633, 7816, 8501, 9303, 10129, 11385, 12154, 13408, 13990, 14054, 14077, 15508, 16999, 18559, 20065, 21586, 23142, 24668, 26123, 27626, 29159, 30630, 32112, 33559, 34991, 36481, 37989, 39474, 41008, 42421, 44002, 45419, 46897, 48341, 49836, 51357, 52905, 54434, 55935, 57434, 58869, 60440, 61989, 63478, 64921, 66426, 67944, 69429, 70904, 72246, 73751, 75303, 76879, 78418, 79899, 81340, 82830, 84343, 85872, 87348, 88876, 90341, 91818, 93240, 94703, 96194, 97702, 99079, 100549, 101789, 103130, 104406, 105801, 107310, 108758, 110099, 111123, 112322, 113671, 115122, 116530, 117951, 119390, 120696, 122204, 123528, 124831, 126215, 127744, 129170, 130549, 132050, 133573, 135098, 136473, 138044, 139504, 140987, 142297, 143881, 145300, 146835, 148207, 149615, 151202, 152703, 154172, 155660, 157058, 158543, 159720, 161167, 162693, 164306, 165697, 167205, 168339};

/* 运行期需要回填 data_len，因此放 DRAM（若为 const 会进 DROM 只读 Flash，写入即崩溃）。 */
static font_pack_t s_packs[] = {
    { .px = 10u, .data = hz10_z_start, .data_len = 0, .offsets = hz10_off, .blocks = 128u, .glyph_bytes = 20u },
    { .px = 12u, .data = hz12_z_start, .data_len = 0, .offsets = hz12_off, .blocks = 128u, .glyph_bytes = 24u },
    { .px = 14u, .data = hz14_z_start, .data_len = 0, .offsets = hz14_off, .blocks = 128u, .glyph_bytes = 28u },
    { .px = 16u, .data = hz16_z_start, .data_len = 0, .offsets = hz16_off, .blocks = 128u, .glyph_bytes = 32u },
};

const font_pack_t *font_pack_get(uint8_t px)
{
    for (size_t i = 0; i < sizeof(s_packs) / sizeof(s_packs[0]); i++) {
        if (s_packs[i].px != px) continue;
        font_pack_t *p = &s_packs[i];
        if (p->data_len == 0u) {
            size_t idx = i;
            if (idx == 0u) p->data_len = (size_t)(hz10_z_end - hz10_z_start);
            else if (idx == 1u) p->data_len = (size_t)(hz12_z_end - hz12_z_start);
            else if (idx == 2u) p->data_len = (size_t)(hz14_z_end - hz14_z_start);
            else p->data_len = (size_t)(hz16_z_end - hz16_z_start);
        }
        return p;
    }
    return NULL;
}
#else
const font_pack_t *font_pack_get(uint8_t px)
{
    (void)px;
    return NULL;
}
#endif
