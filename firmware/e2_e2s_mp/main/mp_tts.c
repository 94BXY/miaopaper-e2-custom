/* mp_tts.c — LtVox 神经 TTS 朗读通道。
 *
 * 数据流：页文本（GB2312/ASCII）-> UTF-8 -> 合成任务（core1，ch8_say_utf8）
 *        -> 16 kHz 单声道 int16 环形缓冲 -> mp_audio_play_tts() 拉流到 I2S。
 *
 * 状态机（v33 重写，全部非阻塞）：
 *   - s_synth_gen：每次“换文本/停止”自增；sink 与 ring_pop 都按代号判定，旧合成
 *     一进 sink 就发现代号过期并立刻返回 1，引擎随即退出 —— app 任务不再等待
 *     合成任务（旧版 tts_halt 最多阻塞 4 s，导致按键/退出/变速全部迟钝）。
 *   - 页间无缝衔接：合成任务跑完当前页即置 s_synth_done；app 用
 *     mp_tts_take_page_synth_done() 取到后立刻 mp_tts_speak_next() 合成下一页，
 *     此时环里还剩最多 384 ms 尾音在播，音频任务/功放都不停，翻页不再“断一下”。
 *   - 整页读完（或失败）由 app 调 mp_tts_end_stream() 置 s_eos，环抽干后自然收尾。
 *   - 合成失败置 s_failed，app 用 mp_tts_take_failure() 取走并弹提示，
 *     不再出现“提示开始朗读、实际没声音且毫无提示”。
 *
 * 语速 0..5 只在 pull 侧重采样（每档 +1.5%，最高 1.075×；引擎实测 RTF≈0.90，
 * 产出约 1.11× 实时，再快会抽干环形缓冲），改语速即时生效、不需要重读本页。
 * 音色 0..2 通过在文本开头加 [01]/[02]/[03] 标签选择（引擎内置 3 个 spk）。
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "mp_audio.h"
#include "mp_ltvox.h"
#include "mp_page.h"
#include "mp_tts.h"

#include "mp_gb2312_tbl.inc"

#define TTS_RING_SAMPLES 12288u         /* 24 KB，768 ms 音频：给分句文本规划留出前瞻 */
#define TTS_TEXT_CAP     1536u          /* 一页约 100 字 -> UTF-8 + 分句换行（含 4 B 音色标签） */
#define TTS_CFG_PATH     "/sdcard/mp/ttscfg.bin"
#define TTS_DIAG_PATH    "/sdcard/mp/ttsdiag.txt"
/* 兜底分句上限（仅用于整段没有任何标点的超长句）：中文 ≈74 ms/字规划，
 * 环前瞻 768 ms 只能盖住 ~10 字；但为了不在词中间硬切，这里把上限放得很宽，
 * 让正常带标点的句子一律只在标点处断，宁可长句在标点处多停 ≤1 s。
 * 英文按空格断词是自然的，阈值取 16 字符（≈0.67 s < 环前瞻）。 */
#define TTS_CLAUSE_MAX   32u
#define TTS_EN_CLAUSE_MAX 16u
/* 跨页携带缓冲：本页末尾没以标点结束的半句存下来，拼到下一页开头一起合成，
 * 避免“每页最后一个字”被当成断句点。 */
#define TTS_CARRY_CAP    192u

typedef struct {
    uint32_t gen;
} tts_call_t;

static uint8_t s_speed = 4u;
static uint8_t s_voice = 0u;            /* 0..2 -> [01]..[03] */
static uint8_t s_volume = 70u;
static bool s_cfg_loaded;
static char s_err[48] = "";

/* 文本双缓冲：app 只写 stage，合成任务只在开始一次合成时把 stage 拷进 run。 */
static char s_text_stage[TTS_TEXT_CAP];
static size_t s_text_stage_len;
static char s_text_run[TTS_TEXT_CAP];
static size_t s_text_run_len;
static char s_carry[TTS_CARRY_CAP];     /* 上一页末尾未说完的半句（UTF-8，不含 '\n'） */
static size_t s_carry_len;
static volatile bool s_eos_tail;        /* 尾句补合成中：完成后再置 s_eos */

/* 注意：这里不再在音频任务里往 SD 写 PCM 转储文件。
 * 旧版 s_play_dump 在 app 任务（开/关）与音频任务（写/关）之间共用同一个 FILE*，
 * 停止/重播交错时会并发 fwrite/fclose，弄坏 stdio 状态甚至 FAT，表现为
 * “小说莫名其妙消失 / 读不到内置存储”。诊断只保留 mp_diag 文本日志。 */

/* 音频环 24 KB 改成按需堆分配：原来放 BSS 常驻，导致内部堆只剩 121 KB，
 * 91 KB 引擎工作区 + 蓝牙约 50 KB 凑不到一起。现在朗读开始才申请、停止即释放。 */
static int16_t *s_ring;
static volatile uint32_t s_ring_w;
static volatile uint32_t s_ring_r;
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;

static bool ring_ensure(void)
{
    if (s_ring != NULL) {
        return true;
    }
    s_ring = (int16_t *)heap_caps_malloc((size_t)TTS_RING_SAMPLES * sizeof(int16_t),
                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_ring == NULL) {
        return false;
    }
    s_ring_w = 0;
    s_ring_r = 0;
    return true;
}

static void ring_free(void)
{
    if (s_ring != NULL) {
        heap_caps_free(s_ring);
        s_ring = NULL;
    }
    s_ring_w = 0;
    s_ring_r = 0;
}

static SemaphoreHandle_t s_req_sem;
static TaskHandle_t s_task;
static volatile uint32_t s_synth_gen;   /* 合成请求代号（环锁保护） */
static volatile bool s_running;         /* 合成任务正在 ch8_say_utf8 里 */
static volatile bool s_synth_done;      /* 当前代号的合成已返回 */
static volatile bool s_failed;          /* 当前页合成失败 */
static volatile bool s_eos;             /* 不会再有新音频：环播完即结束 */
static volatile bool s_stopped;         /* 已停止：ring_pop 不再等待 */
static volatile bool s_speaking;        /* 朗读中（合成或播放） */
static volatile bool s_page_taken;      /* 本页合成完成已上报给 app */
static volatile bool s_drained;         /* s_eos 且环已抽干，等 DMA 尾音播完 */
static volatile int64_t s_drained_us;
static volatile uint32_t s_play_gen;    /* 播放代号：旧 pull 看到变化立即退出 */
static uint32_t s_pull_gen;
static volatile uint32_t s_gap_cnt;     /* 播放中环被抽空的次数（诊断用） */
static volatile uint32_t s_gap_ms;      /* 抽空累计毫秒 */

void mp_tts_release_buffers(void)
{
    if (!s_speaking) {
        ring_free();
    }
}

/* pull 侧重采样状态（只有音频任务访问） */
static int16_t s_a, s_b;
static bool s_a_valid, s_b_valid;
static uint32_t s_pos;

/* ------------------------------------------------------------------ *
 * 配置（音量/音色）
 * ------------------------------------------------------------------ */

static void cfg_load(void)
{
    if (s_cfg_loaded) {
        return;
    }
    s_cfg_loaded = true;
    FILE *fp = fopen(TTS_CFG_PATH, "rb");
    if (fp) {
        uint8_t b[2];
        if (fread(b, 1, 2, fp) == 2) {
            if (b[0] <= 100u) s_volume = b[0];
            if (b[1] < 3u) s_voice = b[1];
        }
        fclose(fp);
    }
    mp_audio_set_volume(s_volume);
}

static void cfg_save(void)
{
    FILE *fp = fopen(TTS_CFG_PATH, "wb");
    if (!fp) {
        return;
    }
    uint8_t b[2] = { s_volume, s_voice };
    (void)fwrite(b, 1, 2, fp);
    fclose(fp);
}

uint8_t mp_tts_get_volume(void)
{
    cfg_load();
    return s_volume;
}

void mp_tts_set_volume(uint8_t vol_0_100)
{
    cfg_load();
    if (vol_0_100 > 100u) vol_0_100 = 100u;
    s_volume = vol_0_100;
    mp_audio_set_volume(s_volume);
    cfg_save();
}

uint8_t mp_tts_get_voice(void)
{
    cfg_load();
    return s_voice;
}

void mp_tts_set_voice(uint8_t voice)
{
    cfg_load();
    s_voice = (uint8_t)(voice % 3u);
    cfg_save();
}

/* ------------------------------------------------------------------ *
 * 文本构建
 * ------------------------------------------------------------------ */

static size_t append_utf8(char *dst, size_t cap, size_t at, uint32_t cp)
{
    if (cp < 0x80u) {
        if (at + 1u < cap) dst[at++] = (char)cp;
    } else if (cp < 0x800u) {
        if (at + 2u < cap) {
            dst[at++] = (char)(0xC0u | (cp >> 6));
            dst[at++] = (char)(0x80u | (cp & 0x3Fu));
        }
    } else {
        if (at + 3u < cap) {
            dst[at++] = (char)(0xE0u | (cp >> 12));
            dst[at++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            dst[at++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
    return at;
}

static bool clause_punct(uint32_t cp)
{
    return cp == 0x3002u || cp == 0xFF0Cu || cp == 0xFF01u || cp == 0xFF1Fu ||
           cp == 0xFF1Bu || cp == 0xFF1Au || cp == 0x3001u || cp == 0xFF0Eu ||
           cp == 0x2026u || cp == 0x2014u ||
           cp == ',' || cp == '.' || cp == '!' || cp == '?' || cp == ';' || cp == ':';
}

/* 分句里是否至少有一个“可读字符”（汉字或 ASCII 字母数字）。
 * 只有标点/符号的分句（“……”“——”“”）引擎会返回 -5，必须在送引擎前剔掉。 */
static bool clause_readable(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp;
        if (c < 0x80u) {
            cp = c;
            i++;
        } else if ((c & 0xE0u) == 0xC0u && i + 1u < n) {
            cp = ((uint32_t)(c & 0x1Fu) << 6) | ((uint32_t)(uint8_t)s[i + 1u] & 0x3Fu);
            i += 2u;
        } else if ((c & 0xF0u) == 0xE0u && i + 2u < n) {
            cp = ((uint32_t)(c & 0x0Fu) << 12) |
                 (((uint32_t)(uint8_t)s[i + 1u] & 0x3Fu) << 6) |
                 ((uint32_t)(uint8_t)s[i + 2u] & 0x3Fu);
            i += 3u;
        } else {
            i++;
            continue;
        }
        if (cp >= 0x4E00u && cp <= 0x9FFFu) return true;
        if ((cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
            return true;
        }
    }
    return false;
}

/* 丢掉纯标点/符号分句（保留分句之间的 '\n' 结构）。 */
static size_t drop_unreadable(char *dst, size_t len)
{
    size_t r = 0, w = 0;
    while (r < len) {
        size_t s = r;
        while (r < len && dst[r] != '\n') {
            r++;
        }
        size_t e = r;
        if (clause_readable(dst + s, e - s)) {
            if (w != s) {
                memmove(dst + w, dst + s, e - s);
            }
            w += e - s;
            if (r < len) {
                dst[w++] = '\n';
            }
        }
        if (r < len) {
            r++;
        }
    }
    dst[w] = '\0';
    return w;
}

/* 把一页文本转成 UTF-8 并分句（'\n' 为句界）。
 * 断句原则：**只在标点后断**（。，！？；：、…—）——任何“按字数/虚词”切出来的
 * 断点都会落在词中间，听感上就是莫名其妙的断句。TTS_CLAUSE_MAX 只作为
 * “整段没有任何标点”时的兜底上限，防止单句规划时间过长把环形缓冲抽干。 */
static size_t build_text(const mp_page_t *page, uint8_t enc, char *dst, size_t cap)
{
    size_t at = 0;
    uint32_t since = 0;
    bool last_ascii_word = false;
    for (uint8_t li = 0; li < page->lines && at + 8u < cap; li++) {
        const uint8_t *line = page->raw[li];
        size_t n = strlen((const char *)line);
        while (n > 0u && (line[n - 1u] == ' ' || line[n - 1u] == '\t' ||
                          line[n - 1u] == '\r' || line[n - 1u] == '\n')) {
            n--;
        }
        if (n == 0u) {
            continue;
        }
        if (enc == MP_ENC_GB2312) {
            size_t i = 0;
            while (i < n && at + 6u < cap) {
                uint8_t b = line[i];
                uint32_t cp = 0;
                if (b < 0x80u) {
                    if (b == '\r') {
                        i++;
                        continue;
                    }
                    cp = b;
                    i++;
                } else if (b >= 0xA1u && i + 1u < n && line[i + 1u] >= 0xA1u) {
                    uint8_t hi = b, lo = line[i + 1u];
                    if (hi <= 0xF7u && lo <= 0xFEu) {
                        cp = k_gb2312_uni[(hi - 0xA1u) * 94u + (lo - 0xA1u)];
                    }
                    if (cp == 0u) cp = ' ';
                    i += 2u;
                    /* 扩展 A / 兼容汉字 / 非 BMP：引擎 decode 会直接返回 -5，
                     * 一个字符就能让整页朗读失败，这里直接跳过。 */
                    if ((cp >= 0x3400u && cp <= 0x4DBFu) || (cp >= 0xF900u && cp <= 0xFAFFu) ||
                        cp > 0xFFFFu) {
                        continue;
                    }
                } else {
                    i++;   /* 非法/截断字节丢弃 */
                    continue;
                }
                at = append_utf8(dst, cap, at, cp);
                since++;
                if (clause_punct(cp) || since >= TTS_CLAUSE_MAX) {
                    if (at + 1u < cap) dst[at++] = '\n';
                    since = 0;
                }
            }
        } else {
            for (size_t i = 0; i < n && at + 3u < cap; i++) {
                uint8_t b = line[i];
                if (b == '\r') {
                    continue;
                }
                if (b < 0x20u && b != '\n') {
                    dst[at++] = ' ';
                    continue;
                }
                if (b > 0x7Eu) {
                    continue;
                }
                dst[at++] = (char)b;
                bool word = (b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z') ||
                            (b >= 'a' && b <= 'z');
                if (b == ' ' && since >= TTS_EN_CLAUSE_MAX) {
                    dst[at - 1u] = '\n';
                    since = 0;
                    last_ascii_word = false;
                } else if (clause_punct(b)) {
                    if (at + 1u < cap) dst[at++] = '\n';
                    since = 0;
                    last_ascii_word = false;
                } else if (word) {
                    since++;
                    last_ascii_word = true;
                } else if (last_ascii_word) {
                    last_ascii_word = false;
                }
            }
        }
    }
    while (at > 0u && (dst[at - 1u] == '\n' || dst[at - 1u] == ' ')) {
        at--;
    }
    dst[at] = '\0';
    at = drop_unreadable(dst, at);
    while (at > 0u && (dst[at - 1u] == '\n' || dst[at - 1u] == ' ')) {
        at--;
    }
    dst[at] = '\0';
    return at;
}

/* 诊断日志（只读回读用）：/sdcard/mp/ttsdiag.txt，0x6B 整份拉回。
 * 合成任务/音频任务/app 任务都会调用，用互斥量串行化整段 开-写-关，
 * 避免多任务同时开关同一个文件造成日志行交错或 FILE 状态异常。 */
static SemaphoreHandle_t s_diag_mux;

void mp_diag(const char *fmt, ...)
{
    if (!s_diag_mux || xSemaphoreTake(s_diag_mux, pdMS_TO_TICKS(80)) != pdTRUE) {
        return;
    }
    FILE *fp = fopen(TTS_DIAG_PATH, "ab");
    if (fp) {
        long sz = ftell(fp);
        if (sz >= 0 && sz > 6000) {
            fclose(fp);
            fp = fopen(TTS_DIAG_PATH, "wb");
        }
    }
    if (fp) {
        va_list ap;
        va_start(ap, fmt);
        vfprintf(fp, fmt, ap);
        va_end(ap);
        fputc('\n', fp);
        fclose(fp);
    }
    xSemaphoreGive(s_diag_mux);
}

/* 生成 s_text_stage：4 B 音色标签 + 页文本。返回总长度（0 = 无文字）。 */
/* 文本最后一个字符是否是标点（用于判断页尾半句是否完整）。 */
static bool text_ends_punct(const char *s, size_t n)
{
    if (n == 0u) {
        return false;
    }
    size_t i = n;
    while (i > 1u && ((uint8_t)s[i - 1u] & 0xC0u) == 0x80u) {
        i--;
    }
    size_t k = i - 1u;                 /* 最后一个字符的起始字节 */
    uint8_t c = (uint8_t)s[k];
    uint32_t cp = c;
    size_t avail = n - k;
    if (c >= 0xF0u && avail >= 4u) {
        cp = ((uint32_t)(c & 0x07u) << 18) |
             (((uint32_t)(uint8_t)s[k + 1u] & 0x3Fu) << 12) |
             (((uint32_t)(uint8_t)s[k + 2u] & 0x3Fu) << 6) |
             ((uint32_t)(uint8_t)s[k + 3u] & 0x3Fu);
    } else if (c >= 0xE0u && avail >= 3u) {
        cp = ((uint32_t)(c & 0x0Fu) << 12) |
             (((uint32_t)(uint8_t)s[k + 1u] & 0x3Fu) << 6) |
             ((uint32_t)(uint8_t)s[k + 2u] & 0x3Fu);
    } else if (c >= 0xC0u && avail >= 2u) {
        cp = ((uint32_t)(c & 0x1Fu) << 6) | ((uint32_t)(uint8_t)s[k + 1u] & 0x3Fu);
    }
    return clause_punct(cp);
}

/* 把一页文本转成 UTF-8 分句并写入 stage（带 4 B 音色标签）。
 * cont=true（连续翻页）：先拼上上一页携带的半句，让跨页的整句一次合成；
 * 同时把本页末尾没说完的半句存进 s_carry，留给下一页。
 * cont=false（手动开读/重读/换音色）：丢弃旧半句。 */
static size_t stage_text(const mp_page_t *page, uint8_t enc, bool cont)
{
    char *dst = s_text_stage + 4u;
    size_t cap = sizeof(s_text_stage) - 4u;
    size_t at = 0;

    if (!cont) {
        s_carry_len = 0u;
    }
    if (s_carry_len > 0u && s_carry_len + 16u < cap) {
        memcpy(dst, s_carry, s_carry_len);
        at = s_carry_len;
        s_carry_len = 0u;
    }
    at += build_text(page, enc, dst + at, cap - at);
    while (at > 0u && (dst[at - 1u] == '\n' || dst[at - 1u] == ' ')) {
        at--;
    }
    dst[at] = '\0';

    if (at > 0u && !text_ends_punct(dst, at)) {
        /* 末尾半句没有标点收尾：截下来带到下一页，不在页尾硬断 */
        size_t k = at;
        while (k > 0u && dst[k - 1u] != '\n') {
            k--;
        }
        size_t tail = at - k;
        if (k > 0u && tail > 0u && tail <= TTS_CARRY_CAP) {
            memcpy(s_carry, dst + k, tail);
            s_carry_len = tail;
            at = k;
            while (at > 0u && (dst[at - 1u] == '\n' || dst[at - 1u] == ' ')) {
                at--;
            }
            dst[at] = '\0';
        }
    }

    if (at == 0u) {
        s_text_stage[0] = '\0';
        s_text_stage_len = 0;
        return 0;
    }
    s_text_stage[0] = '[';
    s_text_stage[1] = '0';
    s_text_stage[2] = (char)('1' + s_voice);
    s_text_stage[3] = ']';
    s_text_stage_len = at + 4u;
    return s_text_stage_len;
}

/* ------------------------------------------------------------------ *
 * 合成任务 / 环
 * ------------------------------------------------------------------ */

/* 合成任务 sink：把 PCM 写进环；环满时等待，代号过期立刻返回 1 让引擎退出。 */
static int tts_sink(void *user, const int16_t *pcm, int samples)
{
    const tts_call_t *call = (const tts_call_t *)user;
    int i = 0;
    while (i < samples) {
        size_t take = 0;
        taskENTER_CRITICAL(&s_ring_mux);
        if (call == NULL || call->gen != s_synth_gen) {
            taskEXIT_CRITICAL(&s_ring_mux);
            return 1;
        }
        uint32_t w = s_ring_w;
        uint32_t r = s_ring_r;
        uint32_t space = TTS_RING_SAMPLES - (w - r);
        take = (size_t)(samples - i);
        if (take > space) {
            take = space;
        }
        if (s_ring == NULL) {
            taskEXIT_CRITICAL(&s_ring_mux);
            return 1;
        }
        for (size_t k = 0; k < take; k++) {
            s_ring[(w + (uint32_t)k) % TTS_RING_SAMPLES] = pcm[i + (int)k];
        }
        s_ring_w = w + (uint32_t)take;
        taskEXIT_CRITICAL(&s_ring_mux);
        i += (int)take;
        if (i < samples) {
            vTaskDelay(pdMS_TO_TICKS(2));
        }
    }
    return 0;
}

static void tts_synth_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (xSemaphoreTake(s_req_sem, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        for (;;) {
            uint32_t gen;
            bool done;
            taskENTER_CRITICAL(&s_ring_mux);
            gen = s_synth_gen;
            done = s_synth_done;
            taskEXIT_CRITICAL(&s_ring_mux);
            if (gen == 0u || done) {
                break;                       /* 没有新请求 */
            }
            taskENTER_CRITICAL(&s_ring_mux);
            memcpy(s_text_run, s_text_stage, s_text_stage_len + 1u);
            s_text_run_len = s_text_stage_len;
            taskEXIT_CRITICAL(&s_ring_mux);

            tts_call_t call = { gen };
            s_running = true;
            int64_t t0 = esp_timer_get_time();
            int rc = mp_ltvox_say(s_text_run, s_text_run_len, tts_sink, &call);
            s_running = false;
            mp_diag("syn gen=%u rc=%d ms=%u len=%u gap=%u/%ums",
                    (unsigned)gen, rc, (unsigned)((esp_timer_get_time() - t0) / 1000),
                    (unsigned)s_text_run_len, (unsigned)s_gap_cnt, (unsigned)s_gap_ms);
            bool current;
            taskENTER_CRITICAL(&s_ring_mux);
            current = (gen == s_synth_gen);
            if (current) {
                s_synth_done = true;
            }
            taskEXIT_CRITICAL(&s_ring_mux);
            if (current) {
                if (rc == -5) {
                    /* 引擎“无内容可读”（纯符号/生僻字）：不当作失败，静默结束本页，
                     * 让 app 按正常流程翻到下一页，而不是弹“朗读失败(-5)”停住。 */
                } else if (rc < 0) {
                    if (rc == -2) {
                        snprintf(s_err, sizeof(s_err), "朗读引擎未就绪");
                    } else {
                        snprintf(s_err, sizeof(s_err), "朗读失败(%d)", rc);
                    }
                    s_failed = true;
                    s_eos = true;
                }
                /* 尾句补合成完成：这时才真正收尾，让环里音频播完 */
                taskENTER_CRITICAL(&s_ring_mux);
                if (s_eos_tail) {
                    s_eos_tail = false;
                    s_eos = true;
                }
                taskEXIT_CRITICAL(&s_ring_mux);
                break;
            }
            /* 被更新的请求/停止取代：本次已作废，不写状态；有新请求就接着跑 */
            if (!s_speaking) {
                break;
            }
        }
    }
}

static bool ring_pop(int16_t *v)
{
    int64_t wait_from = 0;
    for (;;) {
        bool ok = false;
        taskENTER_CRITICAL(&s_ring_mux);
        if (s_ring_r != s_ring_w && s_ring != NULL) {
            *v = s_ring[s_ring_r % TTS_RING_SAMPLES];
            s_ring_r++;
            ok = true;
        }
        taskEXIT_CRITICAL(&s_ring_mux);
        if (ok) {
            if (wait_from != 0) {
                int64_t d = esp_timer_get_time() - wait_from;
                if (d >= 20000) {          /* 只有 ≥20 ms 的断粮才算可听见的停顿 */
                    s_gap_cnt++;
                    s_gap_ms += (uint32_t)(d / 1000);
                }
            }
            return true;
        }
        if (s_stopped || s_eos) {
            return false;
        }
        if (wait_from == 0) {
            wait_from = esp_timer_get_time();
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}

/* mp_audio 拉流回调：从环取 16 kHz 单声道 PCM，按语速做线性插值重采样。 */
static int tts_pull(int16_t *out, size_t max_samples, void *ctx)
{
    const uint32_t gen = (uint32_t)(uintptr_t)ctx;
    if (gen != s_play_gen || s_stopped) {
        return 0;
    }
    if (s_pull_gen != gen) {
        s_pull_gen = gen;
        s_a_valid = false;
        s_b_valid = false;
        s_pos = 0;
    }
    uint32_t lvl = s_speed > 5u ? 5u : s_speed;
    /* 每档 +1.5%：0=1.000x … 5=1.075x。引擎实测 RTF≈0.90（产出约 1.11× 实时），
     * 档位上限必须留出余量，否则环形缓冲被抽干会断流。 */
    const uint32_t step = ((1000u + 15u * lvl) << 16) / 1000u;

    size_t n = 0;
    while (n < max_samples) {
        if (!s_a_valid) {
            if (!ring_pop(&s_a)) {
                break;
            }
            s_a_valid = true;
            s_b_valid = false;
            s_pos = 0;
        }
        if (!s_b_valid) {
            if (!ring_pop(&s_b)) {
                out[n++] = s_a;
                s_a_valid = false;
                break;
            }
            s_b_valid = true;
        }
        int32_t diff = (int32_t)s_b - (int32_t)s_a;
        int32_t v = (int32_t)s_a + (int32_t)(((int64_t)diff * (int64_t)s_pos) >> 16);
        out[n++] = (int16_t)v;
        s_pos += step;
        while (s_pos >= 65536u) {
            s_pos -= 65536u;
            s_a = s_b;
            s_b_valid = false;
            if (!ring_pop(&s_b)) {
                break;              /* 环暂时空了：下一轮从这里接着取 */
            }
            s_b_valid = true;
        }
    }
    if (n == 0u && gen == s_play_gen && !s_stopped && !s_drained) {
        s_drained = true;
        s_drained_us = esp_timer_get_time();
    }
    return (int)n;
}

static bool tts_task_create(void)
{
    if (s_task) {
        return true;
    }
    s_req_sem = xSemaphoreCreateBinary();
    if (!s_req_sem) {
        return false;
    }
    /* 优先级 2（低于输入扫描任务 3）：合成再忙也不饿死按键扫描，长按/退出才跟手。 */
    if (xTaskCreatePinnedToCore(tts_synth_task, "mp_tts", 12288, NULL, 2,
                                &s_task, 1) != pdPASS) {
        vSemaphoreDelete(s_req_sem);
        s_req_sem = NULL;
        s_task = NULL;
        return false;
    }
    return true;
}

/* 开机早期（外设初始化前）调用：趁堆还完整先把 12 KB 合成任务栈拿下来，
 * 避免被蓝牙/显示/SD 切碎后分配不到连续块。此时不碰模型与引擎。 */
void mp_tts_early_init(void)
{
    if (!s_diag_mux) {
        s_diag_mux = xSemaphoreCreateMutex();
    }
    (void)tts_task_create();
}

bool mp_tts_prepare(void)
{
    cfg_load();
    if (!mp_ltvox_engine_ready()) {
        mp_diag("prepare FAIL why=%s free=%u", mp_ltvox_prep_why(),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return false;
    }
    /* 朗读要用引擎工作区：请走还在等自动测速的 bench 任务，还回 12 KB 栈 */
    mp_ltvox_bench_suspend();
    if (!ring_ensure()) {
        snprintf(s_err, sizeof(s_err), "内存不足，无法朗读");
        mp_diag("prepare FAIL ring alloc");
        return false;
    }
    return tts_task_create();
}

/* 整页从头开始朗读（会立即停掉当前播放并丢弃环里旧音频）。 */
bool mp_tts_speak_page(const mp_page_t *page, uint8_t enc)
{
    if (!page || page->lines == 0u) {
        snprintf(s_err, sizeof(s_err), "本页没有可读文字");
        return false;
    }
    if (!mp_tts_prepare()) {
        const char *why = mp_ltvox_prep_why();
        if (why && why[0] == 'm' && why[1] == 'g') {
            /* 每次 OTA 都会覆盖 0x530000 起的语音模型区，测速里会从 SD 回灌 */
            snprintf(s_err, sizeof(s_err), "语音模型丢失，请测速恢复");
        } else {
            snprintf(s_err, sizeof(s_err), "朗读引擎未就绪(%s)", why);
        }
        return false;
    }
    if (stage_text(page, enc, false) == 0u) {
        snprintf(s_err, sizeof(s_err), "本页没有可读文字");
        return false;
    }

    s_err[0] = '\0';
    s_stopped = false;
    s_eos = false;
    s_eos_tail = false;
    s_failed = false;
    s_page_taken = false;
    s_drained = false;
    s_speaking = true;
    s_play_gen++;
    s_gap_cnt = 0;
    s_gap_ms = 0;
    uint32_t pgen = s_play_gen;

    taskENTER_CRITICAL(&s_ring_mux);
    s_ring_r = s_ring_w;                /* 丢弃旧音频 */
    s_synth_gen++;                      /* 叫停旧合成（sink 代号检查） */
    s_synth_done = false;
    taskEXIT_CRITICAL(&s_ring_mux);

    /* 不单独调 mp_audio_stop()：mp_audio_play_tts() 自己会置 abort 并覆盖命令，
     * 避免 STOP/TTS 两次通知叠在一起引起命令竞态。 */
    xSemaphoreGive(s_req_sem);
    bool aok = mp_audio_play_tts(tts_pull, (void *)(uintptr_t)pgen);
    mp_diag("speak gen=%u pgen=%u aok=%d len=%u vol=%u free=%u",
            (unsigned)s_synth_gen, (unsigned)pgen, aok ? 1 : 0,
            (unsigned)s_text_stage_len, (unsigned)s_volume,
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    if (!aok) {
        s_stopped = true;
        s_speaking = false;
        taskENTER_CRITICAL(&s_ring_mux);
        s_synth_gen++;
        taskEXIT_CRITICAL(&s_ring_mux);
        snprintf(s_err, sizeof(s_err), "音频不可用");
        return false;
    }
    return true;
}

/* 无缝衔接下一页：不停音频、不清环、不换代；环里尾音继续播，同时合成下一页。 */
bool mp_tts_speak_next(const mp_page_t *page, uint8_t enc)
{
    if (!page || page->lines == 0u) {
        snprintf(s_err, sizeof(s_err), "本页没有可读文字");
        return false;
    }
    if (!mp_tts_prepare()) {
        const char *why = mp_ltvox_prep_why();
        if (why && why[0] == 'm' && why[1] == 'g') {
            /* 每次 OTA 都会覆盖 0x530000 起的语音模型区，测速里会从 SD 回灌 */
            snprintf(s_err, sizeof(s_err), "语音模型丢失，请测速恢复");
        } else {
            snprintf(s_err, sizeof(s_err), "朗读引擎未就绪(%s)", why);
        }
        return false;
    }
    if (stage_text(page, enc, true) == 0u) {
        snprintf(s_err, sizeof(s_err), "本页没有可读文字");
        return false;
    }
    s_err[0] = '\0';
    s_eos = false;
    s_eos_tail = false;
    s_stopped = false;
    s_failed = false;
    s_page_taken = false;
    s_drained = false;
    s_speaking = true;
    taskENTER_CRITICAL(&s_ring_mux);
    s_synth_gen++;
    s_synth_done = false;
    taskEXIT_CRITICAL(&s_ring_mux);
    mp_diag("next gen=%u len=%u gap=%u/%ums",
            (unsigned)s_synth_gen, (unsigned)s_text_stage_len,
            (unsigned)s_gap_cnt, (unsigned)s_gap_ms);
    xSemaphoreGive(s_req_sem);
    if (!mp_audio_is_playing()) {
        /* 音频任务意外退出（极少数失败路径）：用同一播放代号重新拉起来 */
        (void)mp_audio_play_tts(tts_pull, (void *)(uintptr_t)s_play_gen);
    }
    return true;
}

/* 本页合成结束、后续不再有新页：让环里剩余音频自然播完。
 * 如果末尾还有跨页携带的半句（最后一页没以标点收尾），先把它补合成播完再收尾。 */
void mp_tts_end_stream(void)
{
    if (s_carry_len > 0u && s_speaking && !s_stopped && s_req_sem) {
        taskENTER_CRITICAL(&s_ring_mux);
        s_text_stage[0] = '[';
        s_text_stage[1] = '0';
        s_text_stage[2] = (char)('1' + s_voice);
        s_text_stage[3] = ']';
        memcpy(s_text_stage + 4u, s_carry, s_carry_len);
        s_text_stage[4u + s_carry_len] = '\0';
        s_text_stage_len = s_carry_len + 4u;
        s_carry_len = 0u;
        s_synth_gen++;
        s_synth_done = false;
        s_eos_tail = true;
        taskEXIT_CRITICAL(&s_ring_mux);
        xSemaphoreGive(s_req_sem);
        return;
    }
    s_carry_len = 0u;
    s_eos = true;
}

/* 立即停止朗读（关功放、丢环、叫停合成）；不等合成任务退出。 */
void mp_tts_stop(void)
{
    s_stopped = true;
    s_speaking = false;
    s_eos = false;
    s_eos_tail = false;
    s_carry_len = 0u;
    s_failed = false;
    s_page_taken = false;
    s_drained = false;
    s_play_gen++;
    taskENTER_CRITICAL(&s_ring_mux);
    s_ring_r = s_ring_w;
    s_synth_gen++;
    s_synth_done = false;
    taskEXIT_CRITICAL(&s_ring_mux);
    mp_diag("stop gap=%u/%ums", (unsigned)s_gap_cnt, (unsigned)s_gap_ms);
    mp_audio_stop();
    /* 音频任务已停，合成代号也已作废：把 24 KB 音频环还回堆 */
    ring_free();
}

bool mp_tts_is_speaking(void)
{
    return s_speaking && !s_eos;
}

bool mp_tts_take_page_synth_done(void)
{
    if (!s_speaking || s_page_taken || !s_synth_done || s_failed) {
        return false;
    }
    s_page_taken = true;
    return true;
}

bool mp_tts_take_failure(char *buf, size_t n)
{
    if (!s_failed) {
        return false;
    }
    s_failed = false;
    if (buf && n) {
        snprintf(buf, n, "%s", s_err[0] ? s_err : "朗读失败");
    }
    return true;
}

bool mp_tts_take_playback_finished(void)
{
    if (!s_eos || !s_drained || s_running) {
        return false;
    }
    /* 环抽干后再等 DMA 里约 160 ms 尾音播完。 */
    if (esp_timer_get_time() - s_drained_us < 160000) {
        return false;
    }
    s_eos = false;
    s_drained = false;
    s_speaking = false;
    return true;
}

const char *mp_tts_last_error(void)
{
    return s_err;
}

void mp_tts_set_speed(uint8_t level)
{
    s_speed = (level > 5u) ? 5u : level;
}

uint8_t mp_tts_get_speed(void)
{
    return s_speed;
}
