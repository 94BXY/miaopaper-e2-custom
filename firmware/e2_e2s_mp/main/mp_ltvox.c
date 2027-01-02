/* mp_ltvox.c — LtVox 探针 v2：把 2.32 MB 模型放进 Flash 0x530000 映射区，
 * 在真机上实测纯 C 内核的实时率（RTF）与堆水位，结果直接画到墨水屏。
 *
 * v2 关键改动：引擎工作区（ch8_voice_bytes ≈ 91 KB）改成在 app_main 最开头、
 * 任何外设初始化之前一次性预留。v1 在外设全部起来之后再申请，此时堆已被
 * BT 控制器 / 显示 / SD 切成碎片，最大连续块只剩约 64 KB，93 KB 必然失败。
 *
 * 判定标准：RTF < 1 才能连续朗读；> 1 说明必须为 ESP32-S3 重写内积内核。
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "spi_flash_mmap.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/soc.h"
#include "soc/spi_mem_reg.h"

#include "display.h"
#include "mp_font.h"
#include "mp_ui.h"
#include "mp_store.h"
#include "mp_ble.h"
#include "mp_app.h"

#include "live8.h"
#include "stream8.h"
#include "text8.h"
#include "pie8.h"

#include "mp_guard.h"
#include "mp_ltvox.h"
#include "mp_tts.h"

static const char *TAG = "ltvox";

#define LTVOX_FLASH_ADDR  0x530000u
#define LTVOX_MAP_LEN     0x240000u      /* 36 × 64 KiB，覆盖 2,320,973 B blobs */
#define LTVOX_SD_PATH     "/sdcard/mp/tts/ltvox_hz_v1.bin"

#define CAPS_INT (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)

/* 这一版固件的测速标记；每次重新编译改这里，就会自动重测一次。 */
#define LTVOX_TAG  "v33-modelchk"

/* QIO 诊断：早期带宽探针（证明四线到底生效没有） */
static int g_fl_x10;

/* 软复位不清（RTC_NOINIT），用来数“这次供电里测速崩了几次”，掉电才清零。 */
#define BN_MAGIC 0x4C545642u
static RTC_NOINIT_ATTR uint32_t s_bn_magic;
static RTC_NOINIT_ATTR uint32_t s_bn_tries;
static RTC_NOINIT_ATTR uint32_t s_bn_tag;    /* tag 哈希：换固件才重置崩溃计数 */

/* 预留工作区之后至少要给系统留下这么多内部堆，否则宁可放弃测速。 */
/* 加入 WiFi/HTTPS/四套字库后，开机可用内部堆只剩约 80 KB（静态 DRAM 已占 244 KB），
 * 测速前停掉蓝牙（约 40 KB）后空闲约 120 KB，借走 91 KB 工作区只剩约 29 KB。
 * v25 实测运行期只剩约 9 KB 仍稳定，这里取 12 KB：既保住安全余量，
 * 又不会因为 32 KB 阈值把测速直接判成“预留失败”。 */
#define LTVOX_MIN_HEAP_KEEP  (12u * 1024u)

extern const uint8_t *ch8_acoustic, *ch8_acoustic_end;
extern const uint8_t *ch8_vocoder,  *ch8_vocoder_end;
extern const uint8_t *ch8_lex,      *ch8_lex_end;
/* 分段计时：由引擎内部累加（stream8.cpp / decoder_ring.inc） */
extern int64_t ch8_us_ac, ch8_us_vocnet, ch8_us_render;
extern int64_t ch8_us_proj, ch8_us_pr, ch8_us_blk, ch8_us_nrm, ch8_us_res;
extern int32_t ch8_nw[5];
extern long long ch8_us_dot;
extern const char ltvox_blob_magic[16];
extern size_t ltvox_blob_bytes(void);
extern void ltvox_bind_assets(const uint8_t *base);

static const char k_zh1[] = "从前有一座山，山里有一座庙，庙里住着一个老和尚和一个小和尚。";
static const char k_zh2[] =
    "老和尚给小和尚讲了一个故事：很久以前，有个人走在路上，忽然下起了大雨，"
    "他只好躲进路边的破房子里，一直等到雨停才继续赶路。";
static const char k_en1[] = "Keep the wings level and watch the horizon.";

static char s_txt[1024];
static size_t s_txt_len;

/* ---- 早期预留的引擎工作区 ---------------------------------------- */
static uint8_t *s_arena;
static size_t   s_arena_bytes;
static uint32_t s_boot_free, s_boot_big;   /* 预留前 */
static uint32_t s_rsv_free,  s_rsv_big;    /* 预留后 */

/* 模型映射长期保留：测速与朗读共用同一份映射，避免 36 页 MMU 重复占用。 */
static const uint8_t *s_model_map;
static spi_flash_mmap_handle_t s_model_mh;
static bool s_model_mapped;
/* 测速独占引擎工作区时置位，朗读侧看到就拒绝启动。 */
static volatile int s_bench_busy;
static TaskHandle_t s_bench_task;
static volatile int s_bench_stop;
static uint8_t *s_bench_temp_arena;   /* 测速临时借的工作区，测完释放 */
static void bench_task(void *arg);
static char s_prep_why[4];

static bool flash_magic_ok(const uint8_t *map);
static bool restore_from_sd(void);
static bool arena_ensure(void);

static const uint8_t *engine_map(void)
{
    if (s_model_mapped) {
        return s_model_map;
    }
    const void *map = NULL;
    spi_flash_mmap_handle_t mh = 0;
    if (spi_flash_mmap(LTVOX_FLASH_ADDR, LTVOX_MAP_LEN, SPI_FLASH_MMAP_DATA, &map, &mh) != ESP_OK || !map) {
        return NULL;
    }
    s_model_map = (const uint8_t *)map;
    s_model_mh = mh;
    s_model_mapped = true;
    return s_model_map;
}

static void engine_unmap(void)
{
    if (s_model_mapped) {
        spi_flash_munmap(s_model_mh);
        s_model_mapped = false;
    }
    s_model_map = NULL;
    s_model_mh = 0;
}

/* 朗读/测速共用：模型映射存在且魔数正确就绑定资源。
 * 模型被 OTA 覆盖时这里只拒绝朗读（回 -2），不自动回灌 ——
 * 回灌 2.25 MB 会长时间占住 Flash，统一放到设置页“测速”里手动执行。 */
static bool engine_prepare(void)
{
    s_prep_why[0] = '\0';
    if (!s_arena && !arena_ensure()) {
        strcpy(s_prep_why, "ar");
        return false;
    }
    const uint8_t *map = engine_map();
    if (!map) {
        strcpy(s_prep_why, "mm");
        return false;
    }
    if (!flash_magic_ok(map)) {
        strcpy(s_prep_why, "mg");
        return false;
    }
    ltvox_bind_assets(map);
    return true;
}

/* 朗读被拒时给出原因：ar=无工作区 mm=映射失败 mg=模型魔数不对 bs=测速占用 */
const char *mp_ltvox_prep_why(void)
{
    if (s_bench_busy) {
        return "bs";
    }
    return s_prep_why;
}

bool mp_ltvox_engine_ready(void)
{
    if (s_bench_busy) {
        return false;
    }
    return engine_prepare();
}

int mp_ltvox_say(const char *utf8, size_t len, Ch8PcmSink sink, void *user)
{
    if (!utf8 || !len || !sink) {
        return -1;
    }
    if (s_bench_busy || !engine_prepare()) {
        return -2;
    }
    Ch8Voice v = {
        ch8_acoustic, (size_t)(ch8_acoustic_end - ch8_acoustic),
        ch8_vocoder,  (size_t)(ch8_vocoder_end - ch8_vocoder),
        ch8_lex,      (size_t)(ch8_lex_end - ch8_lex),
    };
    return ch8_say_utf8(&v, utf8, len, 1, s_arena, s_arena_bytes, sink, user, NULL);
}

static void add(const char *fmt, ...)
{
    if (s_txt_len + 128u >= sizeof(s_txt)) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s_txt + s_txt_len, sizeof(s_txt) - s_txt_len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        s_txt_len += (size_t)n;
        if (s_txt_len + 1u >= sizeof(s_txt)) {
            s_txt_len = sizeof(s_txt) - 2u;
        }
        s_txt[s_txt_len++] = '\n';   /* 追加换行，不覆盖本行最后一个字符 */
        s_txt[s_txt_len] = '\0';
    }
}

static int s_stage_n;

/* 每走一步就把阶段名刷到 /sdcard/mp/bench.txt（后续 dump_sd 会整体覆盖）。
 * 这样万一中途崩了，读回来的文件里最后一行就是出事的那一步。 */
static void stage(const char *name)
{
    /* 测速期间（手动触发后才走到这里）刷新一次活跃时间，防止跑到一半被自动锁屏打断；
     * 测速结束后不再强制续命，交给正常的锁屏/休眠策略。 */
    mp_app_state.last_input_ms = (uint32_t)(esp_timer_get_time() / 1000);
    FILE *fp = fopen("/sdcard/mp/bench.txt", s_stage_n == 0 ? "w" : "a");
    if (!fp) {
        return;
    }
    fprintf(fp, "st%d %s %lld\n", s_stage_n, name,
            (long long)(esp_timer_get_time() / 1000));
    fclose(fp);
    s_stage_n++;
}

/* 追加一行到 bench.txt（不截断）：用来留下开机走到哪一步的痕迹，
 * 万一设备又退回原厂槽，也能从 SD 卡上的 bench.txt 看出卡在哪。 */
static void trace(const char *fmt, ...)
{
    FILE *fp = fopen("/sdcard/mp/bench.txt", "a");
    if (!fp) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    fprintf(fp, "tr %lld ", (long long)(esp_timer_get_time() / 1000));
    vfprintf(fp, fmt, ap);
    va_end(ap);
    fputc('\n', fp);
    fclose(fp);
}

/* 把 s_txt 按行画到 250x122 屏上（12 px 字，最多 8 行）。帧缓冲临时向堆借，
 * 画完即还，省下 3.9 KB 常驻 RAM 给朗读通道。 */
static void draw_screen(void)
{
    uint8_t *fb = (uint8_t *)malloc(MP_FB_BYTES);
    if (!fb) {
        return;
    }
    mp_ui_clear(fb);
    int y = 1;
    const char *p = s_txt;
    for (int row = 0; row < 8 && *p; row++) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        if (n > 40u) {
            n = 40u;
        }
        char line[48];
        memcpy(line, p, n);
        line[n] = '\0';
        mp_utf8_draw_px(fb, 1, y, line, 12, MP_FB_W - 2, 1);
        y += 15;
        p = nl ? nl + 1 : p + n;
    }
    display_post(fb, DISPLAY_MODE_FULL);
    display_flush_wait(20000);
    free(fb);
}

static void dump_sd(void)
{
    FILE *fp = fopen("/sdcard/mp/bench.txt", "w");
    if (!fp) {
        ESP_LOGW(TAG, "cannot write /sdcard/mp/bench.txt");
        return;
    }
    fwrite(s_txt, 1, s_txt_len, fp);
    fclose(fp);
}

/* 魔数判定只认 mmap 这一条读法 —— 引擎实际就是从这条路径取权重的。
 * v19Q 的教训：先 mmap 了 0x530000，再用 esp_flash_read 去复读同一区域，
 * 读回来是 ffedecdf/dddfffff 这种乱码（屏上 "mg" 行），于是好好的模型被判成
 * 丢失，白擦写了 2.25 MB，回灌后校验又用同一条坏路径，最后 giveup 收场。 */
/* 模型包内部子块偏移（与 assets_bind.c 的布局一致）：
 *   +0x000000 外层头 "LTVOXS3v1"、+0x000010 声学 "LV16U002"、
 *   +0x0D3DFC 声码器 "N16V32V1"、+0x0F506C 三份 spk、+0x0FE964 词库 "CH8LEX01"。 */
#define LTVOX_OFF_AC   (16u)
#define LTVOX_OFF_VO   (16u + 867820u)
#define LTVOX_OFF_LEX  (16u + 867820u + 135792u + 3u * 12784u)

static bool flash_magic_ok(const uint8_t *map)
{
    if (!map) {
        return false;
    }
    if (memcmp(map, ltvox_blob_magic, sizeof(ltvox_blob_magic)) != 0) {
        return false;
    }
    /* 模型在 0x530000 与 OTA 暂存区（0x540000 起）重叠：刷完固件后外层魔数可能
     * 还在，但 0x540000 之后已被镜像覆盖（声学/声码器/词库全坏）。只查外层魔数
     * 会判成"模型完好"，引擎随即在 load() 失败（-14），表现就是朗读无声、页面
     * 连翻。这里把子块魔数一起核对，缺任何一块就整份从 SD 回灌。 */
    if (memcmp(map + LTVOX_OFF_AC, "LV16U002", 8) != 0) {
        return false;
    }
    if (memcmp(map + LTVOX_OFF_VO, "N16V32V1", 8) != 0) {
        return false;
    }
    if (memcmp(map + LTVOX_OFF_LEX, "CH8LEX01", 8) != 0) {
        return false;
    }
    return true;
}

static bool restore_from_sd(void)
{
    const size_t total = ltvox_blob_bytes();
    FILE *fp = fopen(LTVOX_SD_PATH, "rb");
    if (!fp) {
        add("!! 缺少模型文件");
        return false;
    }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if ((size_t)sz != total) {
        add("!! 模型大小不符 %ld", sz);
        fclose(fp);
        return false;
    }

    esp_err_t err = esp_flash_erase_region(NULL, LTVOX_FLASH_ADDR, LTVOX_MAP_LEN);
    if (!(err == ESP_OK || err == ESP_ERR_NOT_FOUND)) {
        add("!! 擦除失败 %d", (int)err);
        fclose(fp);
        return false;
    }

    uint8_t *buf = (uint8_t *)malloc(4096);
    if (!buf) { fclose(fp); return false; }
    size_t off = 0;
    bool ok = true;
    while (off < total) {
        size_t n = total - off;
        if (n > 4096u) n = 4096u;
        if (fread(buf, 1, n, fp) != n) { ok = false; break; }
        size_t w = (n + 3u) & ~3u;
        if (w > n) {
            memset(buf + n, 0xFF, w - n);   /* 补齐必须是擦除态，否则校验会差 */
        }
        if (esp_flash_write(NULL, buf, LTVOX_FLASH_ADDR + off, w) != ESP_OK) { ok = false; break; }
        off += n;
    }
    free(buf);
    fclose(fp);
    return ok;
}

/* ---- v23：驱动读 / mmap 读同址对拍 ------------------------------------
 * 背景：sdkconfig 曾同时写着 FLASHMODE_QIO=y 与 FLASHMODE="dio"，编译出的
 * esp_flash 驱动按四线发读命令，而 cache 由原厂 bootloader 配成双线 80 MHz，
 * 于是 esp_flash_read / esp_partition_read 读到半字节错位的乱码（v19Q/v20 的
 * “原厂槽没有 app 镜像”就是这么来的），而 mmap 一直是对的。
 * 改成纯 DIO 之后，两条读路径必须给出同一份字节，否则不许刷机。
 * 本函数只读，不擦不写，任何情况下都不会改动 flash 内容。 */
static bool read_path_probe(const uint8_t *map)
{
    uint8_t dr[8] = { 0 };
    esp_err_t em = esp_flash_read(NULL, dr, LTVOX_FLASH_ADDR, sizeof(dr));
    bool ok_model = (em == ESP_OK) && memcmp(map, dr, sizeof(dr)) == 0;
    add("mm %02x%02x%02x%02x %02x%02x%02x%02x",
        map[0], map[1], map[2], map[3], map[4], map[5], map[6], map[7]);
    add("dr %02x%02x%02x%02x %02x%02x%02x%02x e%d",
        dr[0], dr[1], dr[2], dr[3], dr[4], dr[5], dr[6], dr[7], (int)em);

    /* 另一槽（0x200000）的头 1 字节：原厂槽应为 0xE9，两条读法必须一致。
     * 这一项直接检验“设备内恢复原厂槽”那条链路的前提。 */
    uint8_t sm = 0, sd = 0;
    const void *sp = NULL;
    spi_flash_mmap_handle_t sh = 0;
    if (spi_flash_mmap(0x200000u, 0x10000u, SPI_FLASH_MMAP_DATA, &sp, &sh) == ESP_OK && sp) {
        sm = *(const uint8_t *)sp;
        spi_flash_munmap(sh);
    }
    esp_err_t es = esp_flash_read(NULL, &sd, 0x200000u, 1);
    bool ok_stock = (es == ESP_OK) && (sm == sd);
    add("stk mm%02x dr%02x e%d", sm, sd, (int)es);
    add("read %s", (ok_model && ok_stock) ? "OK" : "BAD");
    return ok_model && ok_stock;
}

static uint32_t g_samples;

/* ---- 音频内容自检（v32）---------------------------------------------
 * 测速只数样本数，从不看样本值。结果就是“合成跑完、RTF 达标，但声音是错的”
 * 一直没被发现。这里按 0.25 s 一段累计 RMS、峰值、过零率，并在解码帧送出
 * 前统计帧向量是否恒定 —— 单音/静音/噪声/正常语音四类可以直接区分。 */
#define PCM_SEG 4000u            /* 0.25 s @ 16 kHz */
static struct {
    uint32_t total;
    uint32_t n[8], zc[8];
    int64_t sq[8];
    int16_t mx[8];
} s_pcm;

static uint32_t s_fr_n, s_fr_dup;
static int16_t s_fr_prev[3];
static int s_fr_prev_ok;
static int32_t s_fr_v0_min, s_fr_v0_max, s_fr_v1_min, s_fr_v1_max;

void ch8_dbg_frame(const void *v)
{
    const int16_t *p = (const int16_t *)v;
    if (s_fr_n == 0u) {
        s_fr_v0_min = s_fr_v0_max = p[0];
        s_fr_v1_min = s_fr_v1_max = p[1];
    } else {
        if (p[0] < s_fr_v0_min) s_fr_v0_min = p[0];
        if (p[0] > s_fr_v0_max) s_fr_v0_max = p[0];
        if (p[1] < s_fr_v1_min) s_fr_v1_min = p[1];
        if (p[1] > s_fr_v1_max) s_fr_v1_max = p[1];
    }
    if (s_fr_prev_ok && p[0] == s_fr_prev[0] && p[1] == s_fr_prev[1] && p[2] == s_fr_prev[2]) {
        s_fr_dup++;
    }
    s_fr_prev[0] = p[0];
    s_fr_prev[1] = p[1];
    s_fr_prev[2] = p[2];
    s_fr_prev_ok = 1;
    s_fr_n++;
}

static void pcm_reset(void)
{
    memset(&s_pcm, 0, sizeof(s_pcm));
    g_samples = 0;
    s_fr_n = s_fr_dup = 0;
    s_fr_prev_ok = 0;
}

/* 测速时把前 2 秒 PCM 原样落盘：/sdcard/mp/ttsdump.raw（0x69 可整份回读）。
 * 用途：把“设备上引擎真正产出的波形”拿到 PC 上分析，把“引擎错”和
 * “播放链路错（采样率/断流）”彻底分开。 */
static FILE *s_dump_fp;
static uint32_t s_dump_left;

static int sink_cb(void *user, const int16_t *pcm, int samples)
{
    (void)user;
    if (s_dump_fp != NULL && s_dump_left > 0u) {
        uint32_t n = (uint32_t)samples;
        if (n > s_dump_left) {
            n = s_dump_left;
        }
        (void)fwrite(pcm, sizeof(int16_t), n, s_dump_fp);
        s_dump_left -= n;
    }
    for (int i = 0; i < samples; i++) {
        uint32_t idx = s_pcm.total / PCM_SEG;
        if (idx >= 8u) {
            break;
        }
        int16_t s = pcm[i];
        int32_t a = s < 0 ? -(int32_t)s : (int32_t)s;
        if (a > s_pcm.mx[idx]) s_pcm.mx[idx] = (int16_t)a;
        s_pcm.sq[idx] += (int64_t)s * s;
        if (i > 0 && ((s < 0) != (pcm[i - 1] < 0))) s_pcm.zc[idx]++;
        s_pcm.n[idx]++;
        s_pcm.total++;
    }
    g_samples += (uint32_t)samples;
    return 0;
}

/* RMS 用整数平方根，避免引入浮点：返回 sqrt(sq/n)。 */
static uint32_t isqrt32(uint32_t v)
{
    uint32_t r = 0, bit = 1u << 30;
    while (bit > v) {
        bit >>= 2;
    }
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

static void add_pcm(const char *tg, int rc)
{
    add("A%s rc%d fr%u dup%u", tg, rc, (unsigned)s_fr_n, (unsigned)s_fr_dup);
    add("B%s v0 %d..%d v1 %d..%d", tg, (int)s_fr_v0_min, (int)s_fr_v0_max,
        (int)s_fr_v1_min, (int)s_fr_v1_max);
    uint32_t rm[4] = { 0 }, pk[4] = { 0 }, zc[4] = { 0 };
    for (uint32_t i = 0; i < 4u; i++) {
        if (s_pcm.n[i]) {
            rm[i] = isqrt32((uint32_t)(s_pcm.sq[i] / (int64_t)s_pcm.n[i]));
            zc[i] = s_pcm.zc[i] * 100u / s_pcm.n[i];
        }
        pk[i] = (uint32_t)s_pcm.mx[i];
    }
    add("C%s rms %u %u %u %u", tg, (unsigned)rm[0], (unsigned)rm[1],
        (unsigned)rm[2], (unsigned)rm[3]);
    add("E%s pk %u %u %u %u zc %u %u %u %u", tg, (unsigned)pk[0], (unsigned)pk[1],
        (unsigned)pk[2], (unsigned)pk[3], (unsigned)zc[0], (unsigned)zc[1],
        (unsigned)zc[2], (unsigned)zc[3]);
}

typedef struct {
    int rc;
    int64_t synth_us;
    int64_t audio_us;
    int64_t ac_us;      /* 声学编码器（batch_step24 + project/prepare） */
    int64_t voc_us;     /* 声码器网络 */
    int64_t render_us;  /* ISTFT / 重叠相加 */
    int64_t proj_us;    /* ac 内：文本/风格投影 select+project+prepare */
    int64_t pr_us;      /* ac 内：相对位置投影 project_relative */
    int64_t blk_us;     /* ac 内：解码块循环（各 block 残差） */
    int64_t nrm_us;     /* blk 内：逐帧 normalize */
    int64_t dot_us;     /* 残差里的点积（PIE）时间 */
} bench_result_t;

static bench_result_t bench_one(const Ch8Voice *v, uint8_t *arena, size_t bytes,
                                const char *text, size_t len)
{
    bench_result_t r = {};
    pcm_reset();
    ch8_us_ac = ch8_us_vocnet = ch8_us_render = 0;
    ch8_us_proj = ch8_us_pr = ch8_us_blk = 0;
    ch8_us_nrm = ch8_us_res = 0;
    ch8_us_dot = 0;
    int64_t t0 = esp_timer_get_time();
    r.rc = ch8_say_utf8(v, text, len, 1, arena, bytes, sink_cb, NULL, NULL);
    r.synth_us = esp_timer_get_time() - t0;
    r.audio_us = (int64_t)g_samples * 1000000 / 16000;
#ifdef CH8_C3_FLOW
    /* Flow/Wide 路径：ch8_acoustic_us = 总耗时 - 声码器耗时（含文本前端、声学解码、
     * 渲染）；ch8_us_vocnet = 声码器耗时（run_flow 含 ISTFT/重叠相加）。
     * 旧的 ch8_us_ac / proj / pr / blk / nrm 只有非 Flow 路径才累加。 */
    r.ac_us = ch8_acoustic_us;
    r.voc_us = ch8_us_vocnet;
    r.render_us = 0;
    r.proj_us = ch8_us_proj;
    r.pr_us = 0;
    r.blk_us = 0;
    r.nrm_us = 0;
    r.dot_us = (int64_t)ch8_us_dot;
#else
    r.ac_us = ch8_us_ac;
    r.voc_us = ch8_us_vocnet;
    r.render_us = ch8_us_render;
    r.proj_us = ch8_us_proj;
    r.pr_us = ch8_us_pr;
    r.blk_us = ch8_us_blk;
    r.nrm_us = ch8_us_nrm;
    r.dot_us = (int64_t)ch8_us_dot;
#endif
    return r;
}

static void report(const char *tag, bench_result_t r)
{
    /* RTF 用千分位整数打印，避免浮点带来的不确定性。
     * 屏幕很窄，一句占三行：rtf / ac+voc+render / ac 内部三段。 */
    int rtf_milli = (r.audio_us > 0) ? (int)((r.synth_us * 1000) / r.audio_us) : 0;
    /* x = ac 里未被三段计时覆盖的部分（理论上应为 0，用来验证计时自洽） */
    int64_t x = r.ac_us - r.proj_us - r.pr_us - r.blk_us;
    if (x < 0) x = 0;
    add("%s %d.%02d a%u x%u v%u", tag, rtf_milli / 1000, (rtf_milli % 1000) / 10,
        (unsigned)(r.ac_us / 1000), (unsigned)(x / 1000),
        (unsigned)(r.voc_us / 1000));
    add_pcm(tag, r.rc);
    int64_t rem = r.blk_us > r.nrm_us ? (r.blk_us - r.nrm_us) : 0;   /* 负数别再被 %u 打成 42 亿 */
    add("p%u j%u n%u o%u", (unsigned)(r.proj_us / 1000), (unsigned)(r.pr_us / 1000),
        (unsigned)(r.nrm_us / 1000), (unsigned)(rem / 1000));
    ESP_LOGI(TAG, "%s rc=%d synth_us=%lld audio_us=%lld rtf=%d.%03d", tag, r.rc,
             (long long)r.synth_us, (long long)r.audio_us,
             rtf_milli / 1000, rtf_milli % 1000);
}

/* 在任何外设初始化之前调用：此时堆还是一整块，91 KB 才拿得到。 */
void mp_ltvox_reserve(void)
{
    s_boot_free = (uint32_t)heap_caps_get_free_size(CAPS_INT);
    s_boot_big  = (uint32_t)heap_caps_get_largest_free_block(CAPS_INT);
    s_arena_bytes = ch8_voice_bytes();
    s_arena = (uint8_t *)heap_caps_aligned_alloc(16, s_arena_bytes, CAPS_INT);
    s_rsv_free = (uint32_t)heap_caps_get_free_size(CAPS_INT);
    s_rsv_big  = (uint32_t)heap_caps_get_largest_free_block(CAPS_INT);

    /* 安全阀：工作区不能把后面 BLE + 显示 + SD 的堆挤干。
     * 一旦余量不足就立刻退还，宁可这次不测速，也绝不能让蓝牙起不来
     * （蓝牙起不来 = 没有 OTA 通道，违反“任何固件都必须留一条远程后路”）。 */
    if (s_arena != NULL && s_rsv_free < LTVOX_MIN_HEAP_KEEP) {
        ESP_LOGW(TAG, "arena %u B would leave only %u B free (<%u) -> released",
                 (unsigned)s_arena_bytes, (unsigned)s_rsv_free,
                 (unsigned)LTVOX_MIN_HEAP_KEEP);
        heap_caps_free(s_arena);
        s_arena = NULL;
        s_rsv_free = (uint32_t)heap_caps_get_free_size(CAPS_INT);
        s_rsv_big  = (uint32_t)heap_caps_get_largest_free_block(CAPS_INT);
    }

    ESP_LOGW(TAG, "reserve arena=%u ok=%d boot(free=%u big=%u) after(free=%u big=%u)",
             (unsigned)s_arena_bytes, s_arena ? 1 : 0,
             (unsigned)s_boot_free, (unsigned)s_boot_big,
             (unsigned)s_rsv_free, (unsigned)s_rsv_big);
}

/* 蓝牙起不来时调用：把引擎工作区还给堆，让 BLE 协议栈有内存可用。
 * 91 KB 工作区常驻会把 BLE 的堆（约 60 KB）挤掉，表现为“设置里蓝牙是开着的、
 * 但手机完全搜不到、要反复开关才有一次能开” —— 远程后路比朗读重要，
 * 所以这里一律让工作区先退。下次朗读/测速需要时再自己抢回来。 */
void mp_ltvox_drop_arena(void)
{
    if (s_arena == NULL) {
        return;
    }
    heap_caps_free(s_arena);
    s_arena = NULL;
    s_rsv_free = (uint32_t)heap_caps_get_free_size(CAPS_INT);
    s_rsv_big  = (uint32_t)heap_caps_get_largest_free_block(CAPS_INT);
    ESP_LOGW(TAG, "arena dropped for ble (free=%u big=%u)",
             (unsigned)s_rsv_free, (unsigned)s_rsv_big);
}

/* 工作区不在手上时尝试补回来（朗读/测速都走这里）。 */
static bool arena_ensure(void)
{
    if (s_arena != NULL) {
        return true;
    }
    uint8_t *a = (uint8_t *)heap_caps_aligned_alloc(16, s_arena_bytes, CAPS_INT);
    if (a == NULL) {
        return false;
    }
    if ((uint32_t)heap_caps_get_free_size(CAPS_INT) < LTVOX_MIN_HEAP_KEEP) {
        /* 补回来后余量仍然太少：与其把蓝牙饿死，不如还回去。 */
        heap_caps_free(a);
        ESP_LOGW(TAG, "arena retry rejected: free too low");
        return false;
    }
    s_arena = a;
    s_rsv_free = (uint32_t)heap_caps_get_free_size(CAPS_INT);
    s_rsv_big  = (uint32_t)heap_caps_get_largest_free_block(CAPS_INT);
    ESP_LOGW(TAG, "arena re-acquired %u B (free=%u)", (unsigned)s_arena_bytes,
             (unsigned)s_rsv_free);
    return true;
}

/* ---- PIE 内核自检 + 微基准 ----------------------------------------
 * 先证明 pie8 的输出和纯 C 逐位相同，再比较两者速度。
 * 只要 bad != 0，这次测出来的速度就没有意义（说明内核算错了）。 */
static int s_pie_bad;
static int s_pie_speed;      /* 标量耗时 / PIE 耗时 × 100 */
static int32_t s_pr[4];      /* 四组已知答案的探针结果 */

/* 四组常量输入，答案事先算好，用来看 PIE 到底错在哪儿：
 *   p1 = 全 1  × 全 1   → 16
 *   p2 = 全 127 × 全 127 → 127*127*16 = 258064
 *   p3 = 全 1  × 全 -1  → -16
 *   p4 = [1..16]×[1..16] → 1496
 * 只要 p1 对、p3 错，就是符号处理问题；四个都不对，就是读回/累加器问题。 */
static void pie_probe(void)
{
    static int8_t xb[16] __attribute__((aligned(16)));
    static int8_t wb[16] __attribute__((aligned(16)));

    for (int i = 0; i < 16; i++) { xb[i] = 1;   wb[i] = 1;   }
    s_pr[0] = pie8_dot(xb, wb, 16);
    for (int i = 0; i < 16; i++) { xb[i] = 127; wb[i] = 127; }
    s_pr[1] = pie8_dot(xb, wb, 16);
    for (int i = 0; i < 16; i++) { xb[i] = 1;   wb[i] = -1;  }
    s_pr[2] = pie8_dot(xb, wb, 16);
    for (int i = 0; i < 16; i++) { xb[i] = (int8_t)(i + 1); wb[i] = (int8_t)(i + 1); }
    s_pr[3] = pie8_dot(xb, wb, 16);
    ESP_LOGW(TAG, "pie probe %d %d %d %d", (int)s_pr[0], (int)s_pr[1],
             (int)s_pr[2], (int)s_pr[3]);
}

/* 按 Flash 里的 C3 布局造权重（与 pie8.c 的 pack_panel 输入格式一致）：
 *   w[(i>>2)*(4*n) + 4*j + (i&3)] = 第 j 行第 i 列
 * 参考答案另外用 wr() 从逻辑矩阵直接取，避免用同一套布局公式自我验证。 */
static void pie_build_w(int8_t *w, int k, int n, int seed)
{
    for (int j = 0; j < n; j++) {
        for (int i = 0; i < k; i++) {
            const int8_t v = (int8_t)((i * 29 + j * 37 + seed * 13) ^ 0x5A);
            w[(size_t)(i >> 2) * (size_t)(4 * n) + (size_t)4 * j + (i & 3)] = v;
        }
    }
}

static inline int8_t pie_w_at(const int8_t *w, int j, int i, int n)
{
    return w[(size_t)(i >> 2) * (size_t)(4 * n) + (size_t)4 * j + (i & 3)];
}

/* 内核自检：dotpanel / dotpair / dotquad 三条 PIE 路径全测（生产朗读走 dotquad）。 */
static int s_bad_panel, s_bad_pair, s_bad_quad;

static void pie_selfcheck(void)
{
    enum { KMAX = 256, NMAX = 32 };
    static const int ks[] = { 16, 64, 140, 240 };
    static const int ns[] = { 4, 32 };
    s_pie_bad = 0;
    s_pie_speed = 0;
    s_bad_panel = s_bad_pair = s_bad_quad = 0;

    int8_t *xa = (int8_t *)malloc(KMAX + 16);
    int8_t *ya = (int8_t *)malloc(KMAX + 16);
    int8_t *zb = (int8_t *)malloc(KMAX + 16);
    int8_t *tb = (int8_t *)malloc(KMAX + 16);
    int8_t *wa = (int8_t *)malloc((size_t)NMAX * KMAX + 64);
    int32_t *out = (int32_t *)malloc(sizeof(int32_t) * 4 * NMAX);
    if (!xa || !ya || !zb || !tb || !wa || !out) {
        add("!! pie 自检内存不足");
        free(xa); free(ya); free(zb); free(tb); free(wa); free(out);
        return;
    }

    for (unsigned ki = 0; ki < sizeof(ks) / sizeof(ks[0]); ki++) {
        const int k = ks[ki];
        for (unsigned ni = 0; ni < sizeof(ns) / sizeof(ns[0]); ni++) {
            const int n = ns[ni];
            /* ox：输入错位；ow：权重错位（覆盖 4 字节对齐与不对齐两条 pack 路径） */
            for (int ox = 0; ox < 2; ox++) {
                for (int ow = 0; ow < 2; ow++) {
                    int8_t *x = xa + ox, *y = ya + ox, *z = zb + ox, *t = tb + ox;
                    int8_t *w = wa + ow;
                    for (int i = 0; i < KMAX; i++) {
                        x[i] = (int8_t)(i * 37 + ox * 11);
                        y[i] = (int8_t)(i * 53 + 7);
                        z[i] = (int8_t)(i * 17 + 3);
                        t[i] = (int8_t)(i * 91 + 5);
                    }
                    pie_build_w(w, k, n, ox + ow);

                    /* 参考答案（独立标量循环） */
                    int32_t rf[4][NMAX];
                    for (int j = 0; j < n; j++) {
                        int32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
                        for (int i = 0; i < k; i++) {
                            const int32_t wv = (int32_t)pie_w_at(w, j, i, n);
                            s0 += (int32_t)x[i] * wv;
                            s1 += (int32_t)y[i] * wv;
                            s2 += (int32_t)z[i] * wv;
                            s3 += (int32_t)t[i] * wv;
                        }
                        rf[0][j] = s0; rf[1][j] = s1; rf[2][j] = s2; rf[3][j] = s3;
                    }

                    int32_t pa[NMAX], pb[NMAX];
                    pie8_dotpanel(pa, x, w, k, n);
                    for (int j = 0; j < n; j++) {
                        if (pa[j] != rf[0][j]) { s_bad_panel++; }
                    }
                    /* dotpair：a 出 x 的点积、b 出 y 的点积，两者都从各自的输入算 */
                    pie8_dotpair(pb, pa, x, y, w, k, n);
                    for (int j = 0; j < n; j++) {
                        if (pb[j] != rf[0][j]) { s_bad_pair++; }
                        if (pa[j] != rf[1][j]) { s_bad_pair++; }
                    }
                    /* dotquad：4 帧共享一个面板（生产路径） */
                    pie8_dotquad(out, n, x, y, z, t, w, k, n);
                    for (int j = 0; j < n; j++) {
                        if (out[0 * n + j] != rf[0][j]) { s_bad_quad++; }
                        if (out[1 * n + j] != rf[1][j]) { s_bad_quad++; }
                        if (out[2 * n + j] != rf[2][j]) { s_bad_quad++; }
                        if (out[3 * n + j] != rf[3][j]) { s_bad_quad++; }
                    }
                }
            }
        }
    }
    s_pie_bad = s_bad_panel + s_bad_pair + s_bad_quad;

    /* 微基准：n=32、k=240 的点积板（和真实层同一形状量级） */
    {
        volatile int32_t sink = 0;
        const int k = 240, n = 32, reps = 200;
        int8_t *x = xa, *w = wa;
        int32_t a[NMAX];
        pie_build_w(w, k, n, 1);
        int64_t t0 = esp_timer_get_time();
        for (int r = 0; r < reps; r++) {
            for (int j = 0; j < n; j++) {
                int32_t s = 0;
                for (int i = 0; i < k; i++) {
                    s += (int32_t)x[i] * (int32_t)pie_w_at(w, j, i, n);
                }
                a[j] = s;
            }
            sink += a[0];
        }
        int64_t t1 = esp_timer_get_time();
        for (int r = 0; r < reps; r++) {
            pie8_dotpanel(a, x, w, k, n);
            sink += a[1];
        }
        int64_t t2 = esp_timer_get_time();
        if (t2 > t1 && (t1 - t0) > 0) {
            s_pie_speed = (int)(((t1 - t0) * 100) / (t2 - t1));
        }
    }

    free(xa); free(ya); free(zb); free(tb); free(wa); free(out);
    ESP_LOGW(TAG, "pie selfcheck bad=%d (p%d q%d r%d) speed=%d%%", s_pie_bad,
             s_bad_panel, s_bad_pair, s_bad_quad, s_pie_speed);
}


/* ---- v25：RAM 副本 vs flash 映射 的同形状点积板计时（只读，绝不写 flash）
 *
 * v24 把“4 帧共用一遍权重”改成 memcpy 到 s_wbuf 再算 4 次，结果只快 5%。
 * 说明第二遍读本来就被 32 KB D-cache 吸收了，真实权重流量已经是 1×。
 * 那剩下的 4.9 s 到底是 PIE 内核的固定开销，还是 DIO 80 MHz 的带宽上限？
 * 这里把两件事分开量：同一块映射区按行顺序往后扫（每次都是冷数据，
 * 737 KB 远大于 D-cache，不可能被吸收），RAM 侧用同样大小的缓冲反复用。
 * 两边算同样多的面板、同样的行宽，耗时直接可比：
 *   df >> dz  → 瓶颈是 flash 带宽，方向是减少每帧权重流量（多帧共享权重）；
 *   df ≈  dz  → 瓶颈在 PIE 调用循环本身（entry/ee.zero.accx/rsync/retw），
 *               方向是重写内核（一次调用算多行、合并累加器）。
 * 另外把 k=240 与 k=128 都量一遍：若 dz128 明显大于 dz240 的一半，
 * 说明每行调用的固定开销已经不可忽略。 */
static int s_dz_ms[2], s_df_ms[2];

static void dot_mb(const uint8_t *map)
{
    static const int ks[2] = { 240, 128 };    /* 行宽：真实解码层就在这一档 */
    enum { N = 32, P = 96 };                  /* 32 行一块，96 块 */
    const size_t panel_bytes = (size_t)240 * N;
    int8_t *ram_raw = (int8_t *)malloc(panel_bytes + 16);
    int8_t *x_raw = (int8_t *)malloc(240 + 16);
    /* PIE 的 vld.128 要求 16 字节对齐；RAM 侧必须走对齐快路径，
     * 否则会掉进“整行 memcpy 到 s_wbuf”的分支，量出来的就不是 RAM 速度了。 */
    int8_t *ram = ram_raw ? (int8_t *)(((uintptr_t)ram_raw + 15u) & ~(uintptr_t)15u) : NULL;
    int8_t *x = x_raw ? (int8_t *)(((uintptr_t)x_raw + 15u) & ~(uintptr_t)15u) : NULL;
    if (!ram || !x) {
        free(ram_raw);
        free(x_raw);
        return;
    }
    for (int i = 0; i < 240; i++) {
        x[i] = (int8_t)(i * 37 + 11);
    }

    const uint8_t *fp = map + 0x8000u;        /* 跳过模型头，从权重区起扫 */
    const uint8_t *fend = map + LTVOX_MAP_LEN;
    int32_t a[N];
    volatile int32_t sink = 0;

    for (int t = 0; t < 2; t++) {
        const int k = ks[t];
        memcpy(ram, fp, panel_bytes);         /* RAM 侧先备一份同样多的字节 */

        int64_t t0 = esp_timer_get_time();
        for (int p = 0; p < P; p++) {
            pie8_dotpanel(a, x, ram, k, N);
            sink += a[0];
        }
        int64_t t1 = esp_timer_get_time();
        const uint8_t *cur = fp;
        for (int p = 0; p < P; p++) {
            if (cur + panel_bytes > fend) {
                cur = fp;
            }
            pie8_dotpanel(a, x, (const int8_t *)cur, k, N);
            cur += panel_bytes;
            sink += a[1];
        }
        int64_t t2 = esp_timer_get_time();
        s_dz_ms[t] = (int)((t1 - t0) / 1000);
        s_df_ms[t] = (int)((t2 - t1) / 1000);
    }
    (void)sink;
    free(ram_raw);
    free(x_raw);
    ESP_LOGW(TAG, "dot mb dz240=%d df240=%d dz128=%d df128=%d",
             s_dz_ms[0], s_df_ms[0], s_dz_ms[1], s_df_ms[1]);
}

/* 一次完整的测速流程。由 bench_task 在“设置页点测速”后调用。
 * 所有提前结束的分支只 return，任务本身不退出，方便反复点。 */
static void bench_once(void)
{

    /* 不再等蓝牙空闲：测速跑在独立任务里，OTA 的 0x50 应答在主循环中照常处理，
     * 所以“跑测速”和“随时能再刷机”并不冲突。以前那层等待只会在设备
     * 残留假连接时把测速永久卡死（v9/v10 就卡在这里），删掉。 */

    /* 崩溃保护：软复位不清 RTC 内存，连崩两次本轮就放弃，
     * 设备保持健康（蓝牙、UI、OTA 全在），绝不进崩溃循环。
     * 但换了构建（tag 变了）要给新固件重新两次机会，否则被上一版的
     * 崩溃计数锁死，白等一轮。 */
    if (s_bn_magic != BN_MAGIC) {
        s_bn_magic = BN_MAGIC;
        s_bn_tries = 0;
        s_bn_tag = 0;
    }
    uint32_t tag_h = 2166136261u;
    for (const char *p = LTVOX_TAG; *p; p++) {
        tag_h = (tag_h ^ (uint32_t)(uint8_t)*p) * 16777619u;
    }
    if (s_bn_tag != tag_h) {
        s_bn_tag = tag_h;
        s_bn_tries = 0;
    }
    if (s_bn_tries >= 2u) {
        add("LTVOX v8 bench crashed x2");
        add("skipped, OTA still ok");
        draw_screen();
        return;
    }
    s_bn_tries++;

    s_txt[0] = '\0';
    s_txt_len = 0;

    stage("start");
    trace("bench go rst=%d bad=%d", (int)esp_reset_reason(), mp_guard_bad_boots());
    add("LTVOX v29 arena=%d rst=%d", s_arena ? 1 : 0, (int)esp_reset_reason());
    add("boot f=%u b=%u", (unsigned)(s_boot_free / 1024), (unsigned)(s_boot_big / 1024));
    add("now  f=%u b=%u", (unsigned)(heap_caps_get_free_size(CAPS_INT) / 1024),
        (unsigned)(heap_caps_get_largest_free_block(CAPS_INT) / 1024));

    /* 内核自检先跑：bad 必须是 0，否则一律不碰引擎。 */
    stage("probe");
    pie_probe();
    stage("selfcheck");
    pie_selfcheck();
    add("pie bad=%d spd=%d%%", s_pie_bad, s_pie_speed);
    add("bp%d bq%d br%d", s_bad_panel, s_bad_pair, s_bad_quad);
    add("p1=%d p2=%d p3=%d p4=%d", (int)s_pr[0], (int)s_pr[1], (int)s_pr[2], (int)s_pr[3]);
    if (s_pie_bad != 0) {
        add("PIE mismatch, stop");
        draw_screen();
        dump_sd();
        return;
    }
    /* 内核没问题就先把这部分结果落盘：后面任何一步崩了也留得下证据 */
    dump_sd();
    stage("saved");
    /* 先亮一屏：万一后面三句跑到一半崩了，屏幕停在这里就能证明
     * 自检已通过、崩在引擎阶段。 */
    add("benching 3 lines...");
    draw_screen();

    /* ---- v18q：QIO 是否真生效的三条硬证据 ----------------------------
     * 上次 v18 直接把“magic 不对”当成模型丢了，顺手擦了 2.25 MB ，
     * 这次先取证再动手：
     *   ① esp_flash_read（走 SPI 驱动，单线读命令）与 mmap（走数据缓存、
     *      四线读）各取模型头 8 字节，两者不一致说明驱动层读的东西不同；
     *   ② 直接读 SPI_MEM_CTRL 寄存器，缓存到底切没切到 QIO 一目了然；
     *   ③ 顺序读带宽（同 v15 口径）——QIO 生效应从 15.3 翻到 28~35。 */
    stage("mmap");
    const void *map = engine_map();
    if (!map) {
        add("!! mmap 失败");
        draw_screen();
        dump_sd();
        return;
    }

    s_txt[0] = '\0';
    s_txt_len = 0;
    add("LTVOX v32 rst=%d", (int)esp_reset_reason());
    {
        const uint8_t *mp8 = (const uint8_t *)map;
        add("mm %02x%02x%02x%02x %02x%02x%02x%02x",
            mp8[0], mp8[1], mp8[2], mp8[3], mp8[4], mp8[5], mp8[6], mp8[7]);
/* 缓存读模式位：Q=四线 D=双线 -=都不是（SPI0 与 SPI1 各一份，两个寄存器都打出来） */
        const uint32_t c0 = (uint32_t)REG_READ(SPI_MEM_CTRL_REG(0));
        const uint32_t c1 = (uint32_t)REG_READ(SPI_MEM_CTRL_REG(1));
        add("c%c%c %08x %08x",
            (c0 & SPI_MEM_FREAD_QIO) ? 'Q' : ((c0 & SPI_MEM_FREAD_DIO) ? 'D' : '-'),
            (c1 & SPI_MEM_FREAD_QIO) ? 'Q' : ((c1 & SPI_MEM_FREAD_DIO) ? 'D' : '-'),
            (unsigned)c0, (unsigned)c1);
        const size_t flen = LTVOX_MAP_LEN < (1u << 20) ? (size_t)LTVOX_MAP_LEN : (1u << 20);
        volatile uint8_t sum = 0;
        const int64_t ft0 = esp_timer_get_time();
        for (size_t i = 0; i < flen; i += 32u) {
            sum = (uint8_t)(sum ^ mp8[i]);
        }
        const int64_t fdt = esp_timer_get_time() - ft0;
        (void)sum;
        g_fl_x10 = fdt > 0 ? (int)((int64_t)flen * 10 / fdt) : 0;
        add("fl0 %d.%d t%ums", g_fl_x10 / 10, g_fl_x10 % 10, (unsigned)(fdt / 1000));
    }
    add("pie bad=%d spd=%d", s_pie_bad, s_pie_speed);
    add("p1=%d p2=%d p3=%d p4=%d", (int)s_pr[0], (int)s_pr[1], (int)s_pr[2], (int)s_pr[3]);
    add("magic %s", flash_magic_ok((const uint8_t *)map) ? "ok" : "BAD");
    dump_sd();
    draw_screen();                  /* 先把证据亮出来：后面回灌卡死也拍得到 */
    stage("diag_drawn");

    stage("magic");
    if (!flash_magic_ok((const uint8_t *)map)) {
        /* 走到这里的唯一含金量是“mmap 读出的头不是模型魔数”，也就是模型真没了
         * （典型场景：蓝牙 OTA 把 0x540000 暂存区覆盖成了镜像本体）。
         * 回灌前必须解除映射：擦写一块正在被 mmap 的区域，回读一定是脏的。 */
        stage("restore");
        (void)read_path_probe((const uint8_t *)map);
        engine_unmap();
        map = NULL;
        bool rok = restore_from_sd();
        map = engine_map();
        bool ok2 = (map != NULL) && flash_magic_ok((const uint8_t *)map);
        add("回灌=%d 校验=%d", rok ? 1 : 0, ok2 ? 1 : 0);
        draw_screen();
        dump_sd();
        if (!ok2) {
            stage("giveup");
            return;                 /* 屏幕留着上面那屏，别再擦别处 */
        }
    }
    stage("dotmb");
    dot_mb((const uint8_t *)map);       /* 只读：RAM 版 vs flash 版点积板计时 */
    stage("bind");
    ltvox_bind_assets((const uint8_t *)map);

    uint8_t *arena = s_arena;
    stage("arena");
    if (!arena) {
        /* 先把朗读音频环（24 KB）等可回收缓冲还回堆，再借 91 KB 连续工作区 */
        void mp_tts_release_buffers(void);
        mp_tts_release_buffers();
        arena = (uint8_t *)heap_caps_aligned_alloc(16, s_arena_bytes, CAPS_INT);
        if (arena && (uint32_t)heap_caps_get_free_size(CAPS_INT) < LTVOX_MIN_HEAP_KEEP) {
            /* 借走之后余量不足：继续测速会把 FatFs/蓝牙/SD 的堆吃干，
             * 写文件半途失败会把 FAT 和书库目录弄坏（小说消失的根因）。
             * 宁可这次不测，也要把工作区还回去。 */
            ESP_LOGW(TAG, "bench arena refused: free after borrow %u < %u",
                     (unsigned)heap_caps_get_free_size(CAPS_INT),
                     (unsigned)LTVOX_MIN_HEAP_KEEP);
            heap_caps_free(arena);
            arena = NULL;
        }
        if (arena) {
            /* 只借用：测速结束立刻还回堆。工作区常驻会把 BLE 的堆挤干，
             * 表现为“测速后蓝牙开关打不开、搜不到”。朗读需要时 arena_ensure 会再抢。 */
            s_bench_temp_arena = arena;
            ESP_LOGW(TAG, "arena borrowed %u B (free=%u)", (unsigned)s_arena_bytes,
                     (unsigned)heap_caps_get_free_size(CAPS_INT));
        } else {
            /* 预留失败：把最关键的堆数字压进 8 行屏，拍一张照就能算出缺口。 */
            s_txt[0] = '\0';
            s_txt_len = 0;
            add("LTVOX v32 wide20 FAIL");
            add("arena %uK ok0", (unsigned)(s_arena_bytes / 1024));
            add("boot f%uK b%uK", (unsigned)(s_boot_free / 1024),
                (unsigned)(s_boot_big / 1024));
            add("rsv  f%uK b%uK", (unsigned)(s_rsv_free / 1024),
                (unsigned)(s_rsv_big / 1024));
            add("now  f%uK b%uK",
                (unsigned)(heap_caps_get_free_size(CAPS_INT) / 1024),
                (unsigned)(heap_caps_get_largest_free_block(CAPS_INT) / 1024));
            add("pie bad=%d spd=%d", s_pie_bad, s_pie_speed);
            add("magic %s", flash_magic_ok((const uint8_t *)map) ? "ok" : "BAD");
            add("!! 预留失败 二次=0");
            draw_screen();
            dump_sd();
            return;
        }
    }

    Ch8Voice v = {
        ch8_acoustic, (size_t)(ch8_acoustic_end - ch8_acoustic),
        ch8_vocoder,  (size_t)(ch8_vocoder_end - ch8_vocoder),
        ch8_lex,      (size_t)(ch8_lex_end - ch8_lex),
    };

    ch8_nw[0] = ch8_nw[1] = ch8_nw[2] = ch8_nw[3] = ch8_nw[4] = 0;
    stage("zh1");
    s_dump_fp = fopen("/sdcard/mp/ttsdump.raw", "wb");
    s_dump_left = 16000u * 2u;          /* 前 2 秒（16000 Hz × 2 B） */
    bench_result_t r1 = bench_one(&v, arena, s_arena_bytes, k_zh1, sizeof(k_zh1) - 1u);
    if (s_dump_fp != NULL) {
        fclose(s_dump_fp);
        s_dump_fp = NULL;
        s_dump_left = 0;
    }
    stage("zh2");
    bench_result_t r2 = bench_one(&v, arena, s_arena_bytes, k_zh2, sizeof(k_zh2) - 1u);
    stage("en1");
    bench_result_t r3 = bench_one(&v, arena, s_arena_bytes, k_en1, sizeof(k_en1) - 1u);
    stage("report");

    /* flash 顺序读带宽探针：按 32 B（一条数据缓存行）取 1 字节，读 1 MB 映射区。
     * 解码器的权重每帧都要从 flash 重新流一遍，这个数字直接决定 ac 的下限。 */
    int fl_mbs_x10 = 0;
    {
        const uint8_t *fp = (const uint8_t *)map;
        size_t flen = LTVOX_MAP_LEN < (1u << 20) ? (size_t)LTVOX_MAP_LEN : (1u << 20);
        volatile uint8_t sum = 0;
        const int64_t ft0 = esp_timer_get_time();
        for (size_t i = 0; i < flen; i += 32) sum = (uint8_t)(sum ^ fp[i]);
        const int64_t fdt = esp_timer_get_time() - ft0;
        (void)sum;
        fl_mbs_x10 = fdt > 0 ? (int)((int64_t)flen * 10 / fdt) : 0;
    }
    /* 结果放最前面：屏幕上永远先出现最关键的三句数据，
     * 崩溃/超时都还能靠一张照片拿到。 */
    s_txt[0] = '\0';
    s_txt_len = 0;
    add("v32 pie%d spd%d", s_pie_bad, s_pie_speed);
    /* dz = 同一块权重放 RAM 的耗时，df = 从 flash 映射顺序扫的耗时（都是 ms，
     * 96 块 32 行；两边读的字节数完全相同）。比值就是这次要的答案。 */
    add("dz240 %d df240 %d", s_dz_ms[0], s_df_ms[0]);
    report("zh1", r1);
    report("zh2", r2);

    /* 瓶颈占比：以最长一句 zh2 为准，ac=声学编码器 vc=声码器 rd=渲染 */
    {
        const int64_t acc = r2.ac_us + r2.voc_us + r2.render_us;
        int pa = acc > 0 ? (int)(r2.ac_us * 100 / acc) : 0;
        int pv = acc > 0 ? (int)(r2.voc_us * 100 / acc) : 0;
        int pr = acc > 0 ? (int)(r2.render_us * 100 / acc) : 0;
        add("mix ac%d vc%d rd%d", pa, pv, pr);
    }

    /* en1 与堆余量只进文件，屏幕留给 zh1/zh2 的 ac 分解 */
    /* d = zh1 残差里点积花的毫秒，o-d = 残差剩余（finish/pack/normalize 等） */
    add("fl%d.%d d%u e%u",
        fl_mbs_x10 / 10, fl_mbs_x10 % 10,
        (unsigned)(r1.dot_us / 1000),
        (unsigned)((r1.blk_us - r1.dot_us) / 1000));
    add("nw 1:%d 2:%d 4:%d", (int)ch8_nw[1], (int)ch8_nw[2], (int)ch8_nw[4]);
    add("k128 dz%d df%d", s_dz_ms[1], s_df_ms[1]);

    /* 以下只进 /sdcard/mp/bench.txt（屏幕只有 8 行）。单位 ms；
     * tx = 文本前端（词典/分词/韵律）= 总时长减去三段之和。 */
    {
        const bench_result_t *rs[3] = { &r1, &r2, &r3 };
        const char *tg[3] = { "zh1", "zh2", "en1" };
        for (int i = 0; i < 3; i++) {
            const bench_result_t *r = rs[i];
            int64_t acc = r->ac_us + r->voc_us + r->render_us;
            add("D%d %s ac=%d vc=%d rd=%d tx=%d rtfmil=%d sm=%d",
                i + 1, tg[i],
                (int)(r->ac_us / 1000), (int)(r->voc_us / 1000),
                (int)(r->render_us / 1000),
                (int)((r->synth_us - acc) / 1000),
                (int)(r->audio_us > 0 ? (r->synth_us * 1000 / r->audio_us) : 0),
                (int)(r->audio_us / 1000 * 16));
            ESP_LOGI(TAG, "%s ac=%lld vc=%lld rd=%lld tx=%lld", tg[i],
                     (long long)r->ac_us, (long long)r->voc_us,
                     (long long)r->render_us, (long long)(r->synth_us - acc));
        }
    }

    draw_screen();
    dump_sd();
    s_bn_tries = 0u;
    /* 测速结束，立刻把引擎工作区还给朗读通道：这块墨水屏断电也留影，
     * 结果会一直在屏上，没必要靠“占用引擎 60 秒”来保住画面
     * （之前就是这 60 秒让用户点朗读一律报“引擎未就绪”）。 */
    s_bench_busy = 0;
    ESP_LOGI(TAG, "bench done");
    return;
}

/* 测速任务是否仍在（蓝牙恢复要避开这段时间，免得两边抢内存）。 */
bool mp_ltvox_bench_running(void)
{
    return s_bench_task != NULL;
}

/* 设置页“测速”被按下时调用：置位即可，真正的活由常驻任务干。 */
static volatile int s_bench_go;

void mp_ltvox_bench_force(void)
{
    s_bn_tries = 0;      /* 手动触发一律给全新机会 */
    __atomic_store_n(&s_bench_go, 1, __ATOMIC_RELEASE);
    if (!s_bench_task) {
        s_bench_stop = 0;
        if (xTaskCreatePinnedToCore(bench_task, "ltvox", 12288, NULL, 3, &s_bench_task, 1) != pdPASS) {
            s_bench_task = NULL;
            ESP_LOGE(TAG, "bench task create failed");
        }
    } else {
        xTaskNotifyGive(s_bench_task);
    }
}

/* 朗读通道要用引擎工作区时调用：把还在等自动测速的 bench 任务请走，还回 12 KB 栈。 */
void mp_ltvox_bench_suspend(void)
{
    if (!s_bench_task || s_bench_busy) {
        return;
    }
    s_bench_stop = 1;
    xTaskNotifyGive(s_bench_task);
    for (uint32_t t = 0; t < 1000u && s_bench_task; t += 5u) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

/* 测速任务（独立的 core1 任务）：只在设置页点“测速”时创建。
 *   开机不再自动测速、也不再自动回灌模型，全部由用户手动触发：
 *   bench_once() 里先核对模型魔数，坏了就从 SD 回灌（第一次测速顺便做），
 *   模型完好就不再回灌。测完即退出，把 12 KB 栈还给系统。 */
static void bench_task(void *arg)
{
    (void)arg;

    for (;;) {
        if (s_bench_stop) {
            s_bench_task = NULL;
            vTaskDelete(NULL);
        }
        if (__atomic_exchange_n(&s_bench_go, 0, __ATOMIC_ACQ_REL)) {
            if (mp_tts_is_speaking()) {
                /* 正在朗读：工作区被占用，把请求放回去稍后再跑。 */
                __atomic_store_n(&s_bench_go, 1, __ATOMIC_RELEASE);
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }
            s_bench_busy = 1;
            bench_once();
            if (s_bench_temp_arena != NULL) {
                heap_caps_free(s_bench_temp_arena);
                s_bench_temp_arena = NULL;
                ESP_LOGW(TAG, "arena returned (free=%u)",
                         (unsigned)heap_caps_get_free_size(CAPS_INT));
            }
            s_bench_busy = 0;
            s_bench_task = NULL;
            vTaskDelete(NULL);
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/* 后台启动测速：立即返回，绝不影响 mp_app_run()（BLE OTA + UI）的启动。 */
void mp_ltvox_bench_start(void)
{
    if (s_bench_task) {
        return;
    }
    s_bench_stop = 0;
    if (xTaskCreatePinnedToCore(bench_task, "ltvox", 12288, NULL, 3, &s_bench_task, 1) != pdPASS) {
        s_bench_task = NULL;
        ESP_LOGE(TAG, "bench task create failed (skipped)");
    }
}