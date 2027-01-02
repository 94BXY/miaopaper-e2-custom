/* mp_audio.c — Paperang E2 ES8311 + I2S + Speaker PA 音频驱动与播放器。 */
#include "mp_audio.h"
#include "mp_tts.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#ifdef CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif

static const char *TAG = "mp_audio";

/* 实机原厂固件 @0x42079ee6 / @0x3c1a1cc8 / @0x4207a19b 提取的精确硬件引脚 */
#define MP_AUDIO_I2C_PORT    I2C_NUM_0
#define MP_AUDIO_I2C_SDA     35
#define MP_AUDIO_I2C_SCL     18
#define MP_AUDIO_ES8311_ADDR 0x18

#define MP_AUDIO_I2S_MCLK    GPIO_NUM_21
#define MP_AUDIO_I2S_BCLK    GPIO_NUM_17
#define MP_AUDIO_I2S_WS      GPIO_NUM_33
#define MP_AUDIO_I2S_DOUT    GPIO_NUM_38
/* 实机原厂 audio_init(@0x4207a19b) / audio_deinit(@0x4207a080) 精确确认：
 *   - GPIO37: 音频芯片供电开关（PMOS，低电平 0=通电，高电平 1=断电）
 *   - GPIO46: 扬声器功放 PA_EN（高电平 1=开功放，低电平 0=静音关闭） */
#define MP_AUDIO_PWR_GPIO    GPIO_NUM_37
#define MP_AUDIO_PA_GPIO     GPIO_NUM_46

typedef enum {
    AUD_CMD_NONE = 0,
    AUD_CMD_STOP,
    AUD_CMD_WAV,
    AUD_CMD_MELODY,
    AUD_CMD_CUE,
    AUD_CMD_TTS,
} aud_cmd_t;

static i2c_master_bus_handle_t s_i2c_bus;
static bool s_i2c_owned;
static i2c_master_dev_handle_t s_es_dev;
static i2s_chan_handle_t s_tx_chan;
static uint32_t s_cur_rate = 22050;
static bool s_inited;
static bool s_hw_ok;
static bool s_tx_enabled;
static volatile bool s_playing;
static volatile bool s_abort;
static uint8_t s_volume = 70;

static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static aud_cmd_t s_req_cmd;
static char s_req_path[128];
static uint8_t s_req_track;
static bool s_req_loop;
static mp_audio_tts_pull_t s_req_pull;
static void *s_req_ctx;
static uint32_t s_req_start_ms;
static volatile uint32_t s_pos_ms;
static volatile uint32_t s_dur_ms;

#ifdef CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_pm_lock;
static bool s_pm_held;
#endif

static void pm_acquire(void)
{
#ifdef CONFIG_PM_ENABLE
    if (!s_pm_lock) {
        (void)esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "mp_aud", &s_pm_lock);
    }
    if (s_pm_lock && !s_pm_held) {
        (void)esp_pm_lock_acquire(s_pm_lock);
        s_pm_held = true;
    }
#endif
}

static void pm_release(void)
{
#ifdef CONFIG_PM_ENABLE
    if (s_pm_lock && s_pm_held) {
        (void)esp_pm_lock_release(s_pm_lock);
        s_pm_held = false;
    }
#endif
}

static esp_err_t es_write(uint8_t reg, uint8_t val)
{
    if (!s_es_dev) return ESP_ERR_INVALID_STATE;
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_es_dev, buf, 2, 100);
}

static uint8_t vol_to_reg(uint8_t vol)
{
    if (vol == 0) return 0x00;
    if (vol > 100) vol = 100;
    /* ES8311 reg 0x32: 0x00=-95.5dB, 0xBF=0dB; 常用舒适区 0x78..0xBA */
    return (uint8_t)(0x70u + ((uint32_t)vol * (0xBAu - 0x70u)) / 100u);
}

static void codec_power(bool on)
{
    /* GPIO37 低电平通电，高电平断电 */
    gpio_set_level(MP_AUDIO_PWR_GPIO, on ? 0 : 1);
}

static void pa_enable(bool on)
{
    /* GPIO46 高电平开功放，低电平静音 */
    gpio_set_level(MP_AUDIO_PA_GPIO, on ? 1 : 0);
}

static esp_err_t es8311_setup(void)
{
    /* 严格对齐原厂 paperang_e2 ES8311 初始化 + 启动寄存器序列（Slave 模式，MCLK=256*fs，16-bit I2S） */
    static const uint8_t init_seq[][2] = {
        { 0x45, 0x00 }, /* GP */
        { 0x01, 0x3F }, /* CLK_MANAGER: MCLK from MCLK pin, all clocks on */
        { 0x02, 0x00 }, /* CLK_MANAGER2: pre_div=1, pre_multi=1 */
        { 0x03, 0x10 }, /* CLK_MANAGER3: fs_mode=0, adc_osr=0x10 */
        { 0x16, 0x24 }, /* ADC */
        { 0x04, 0x10 }, /* CLK_MANAGER4: dac_osr=0x10 */
        { 0x05, 0x00 }, /* CLK_MANAGER5: adc_div=1, dac_div=1 */
        { 0x06, 0x03 }, /* CLK_MANAGER6: bclk_div=4 (reg=3) */
        { 0x07, 0x00 }, /* CLK_MANAGER7: lrck_h=0 */
        { 0x08, 0xFF }, /* CLK_MANAGER8: lrck_l=0xFF (256 MCLK per LRCK) */
        { 0x0B, 0x00 }, /* SYSTEM */
        { 0x0C, 0x00 }, /* SYSTEM */
        { 0x10, 0x1F }, /* SYSTEM */
        { 0x11, 0x7F }, /* SYSTEM */
        { 0x00, 0x80 }, /* RESET: CSM power on, slave mode */
        { 0x01, 0x3F }, /* ensure clocks enabled after CSM on */
        { 0x09, 0x0C }, /* SDP_IN: 16-bit I2S standard, unmuted */
        { 0x0A, 0x4C }, /* SDP_OUT: 16-bit I2S, ADC out muted */
        { 0x17, 0xBF }, /* ADC volume */
        { 0x0E, 0x02 }, /* SYSTEM: enable analog PGA/DAC bias */
        { 0x12, 0x00 }, /* SYSTEM: power up DAC */
        { 0x13, 0x10 }, /* SYSTEM: enable HP/SPK output drive */
        { 0x14, 0x1A }, /* SYSTEM: analog input/output config */
        { 0x0D, 0x01 }, /* SYSTEM: power up analog */
        { 0x15, 0x40 }, /* SYSTEM: DAC ramp */
        { 0x1B, 0x0A }, /* ADC */
        { 0x1C, 0x6A }, /* ADC */
        { 0x37, 0x08 }, /* DAC EQ bypass */
        { 0x45, 0x00 }, /* GP */
        { 0x31, 0x00 }, /* DAC unmute */
    };
    for (size_t i = 0; i < sizeof(init_seq) / sizeof(init_seq[0]); i++) {
        esp_err_t err = es_write(init_seq[i][0], init_seq[i][1]);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "es8311 reg 0x%02x failed: %d", init_seq[i][0], (int)err);
            return err;
        }
    }
    (void)es_write(0x32, vol_to_reg(s_volume));
    return ESP_OK;
}

static bool i2s_set_rate(uint32_t rate)
{
    if (!s_tx_chan) return false;
    if (rate < 8000) rate = 8000;
    if (rate > 48000) rate = 48000;
    if (rate == s_cur_rate) return true;

    if (s_tx_enabled) {
        (void)i2s_channel_disable(s_tx_chan);
        s_tx_enabled = false;
    }
    i2s_std_clk_config_t clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    esp_err_t err = i2s_channel_reconfig_std_clock(s_tx_chan, &clk_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2s reconfig rate %u failed: %d", (unsigned)rate, (int)err);
        return false;
    }
    s_cur_rate = rate;
    return true;
}

static bool audio_start_output(uint32_t rate)
{
    if (!s_hw_ok || !s_tx_chan) return false;
    pm_acquire();
    if (!i2s_set_rate(rate)) {
        mp_diag("aud start setrate fail rate=%u", (unsigned)rate);
        pm_release();
        return false;
    }
    if (!s_tx_enabled) {
        esp_err_t e = i2s_channel_enable(s_tx_chan);
        if (e != ESP_OK) {
            /* 极端情况下通道状态与 s_tx_enabled 不一致：先 disable 再 enable 一次 */
            (void)i2s_channel_disable(s_tx_chan);
            e = i2s_channel_enable(s_tx_chan);
        }
        if (e != ESP_OK) {
            mp_diag("aud start enable fail=%d", (int)e);
            pm_release();
            return false;
        }
        s_tx_enabled = true;
    }
    /* 每次起播都把 ES8311 整份寄存器重写一遍：停播时写的软静音/音量 0 不能只靠
     * 两条 unmute 恢复（曾出现停止后再次朗读彻底无声）。 */
    esp_err_t se = es8311_setup();
    if (se != ESP_OK) {
        mp_diag("aud start es8311 fail=%d", (int)se);
    }
    (void)es_write(0x31, 0x00);
    (void)es_write(0x32, vol_to_reg(s_volume));
    vTaskDelay(pdMS_TO_TICKS(15));
    (void)gpio_set_direction(MP_AUDIO_PA_GPIO, GPIO_MODE_OUTPUT);
    pa_enable(true);
    vTaskDelay(pdMS_TO_TICKS(15));
    mp_diag("aud start rate=%u en=%d se=%d vol=%u pa=%d",
            (unsigned)rate, s_tx_enabled ? 1 : 0, (int)se, (unsigned)s_volume,
            (int)gpio_get_level(MP_AUDIO_PA_GPIO));
    return true;
}

static void audio_stop_output(void)
{
    pa_enable(false);
    vTaskDelay(pdMS_TO_TICKS(10));
    if (s_es_dev) {
        (void)es_write(0x32, 0x00);
        (void)es_write(0x31, 0x60); /* soft mute */
    }
    if (s_tx_chan && s_tx_enabled) {
        (void)i2s_channel_disable(s_tx_chan);
        s_tx_enabled = false;
    }
    pm_release();
}

/* 温和八音盒音符合成器（22050 Hz 立体声 16-bit PCM，无须外部音频文件即可直接试音） */
typedef struct {
    uint16_t freq_hz;
    uint16_t dur_ms;
} note_t;

static void play_notes(const note_t *notes, size_t count, bool loop)
{
    const uint32_t sr = 22050;
    if (!audio_start_output(sr)) return;

    int16_t buf[512]; /* 256 stereo frames */
    do {
        for (size_t i = 0; i < count && !s_abort; i++) {
            uint32_t total = (sr * notes[i].dur_ms) / 1000u;
            float freq = (float)notes[i].freq_hz;
            float phase = 0.0f;
            float inc = (freq > 0.0f) ? (6.2831853f * freq / (float)sr) : 0.0f;
            uint32_t done = 0;
            while (done < total && !s_abort) {
                uint32_t chunk = total - done;
                if (chunk > 256) chunk = 256;
                for (uint32_t j = 0; j < chunk; j++) {
                    int16_t sample = 0;
                    if (freq > 0.0f) {
                        uint32_t pos = done + j;
                        /* 柔和包络：10ms 起音 + 指数衰减，模拟清澈八音盒 */
                        float env = 1.0f;
                        if (pos < 220) {
                            env = (float)pos / 220.0f;
                        } else {
                            float rem = 1.0f - (float)pos / (float)(total + 1u);
                            env = rem * rem;
                        }
                        float s = sinf(phase) * 0.75f + sinf(phase * 2.0f) * 0.25f;
                        sample = (int16_t)(s * env * 14000.0f);
                        phase += inc;
                        if (phase > 6.2831853f) phase -= 6.2831853f;
                    }
                    buf[j * 2]     = sample;
                    buf[j * 2 + 1] = sample;
                }
                size_t written = 0;
                (void)i2s_channel_write(s_tx_chan, buf, chunk * 4u, &written, pdMS_TO_TICKS(200));
                done += chunk;
            }
        }
    } while (loop && !s_abort);

    audio_stop_output();
}

static void play_builtin_melody(uint8_t idx, bool loop)
{
    /* 4 首柔和经典旋律片段 */
    static const note_t m0[] = { /* River Flows in You 风格 */
        {880, 260}, {831, 260}, {880, 260}, {831, 260}, {880, 260}, {659, 260}, {880, 260}, {587, 520},
        {440, 260}, {554, 260}, {659, 260}, {880, 520}, {740, 260}, {659, 260}, {587, 520}, {0, 300},
    };
    static const note_t m1[] = { /* Canon in D 风格 */
        {740, 420}, {659, 420}, {587, 420}, {554, 420}, {494, 420}, {440, 420}, {494, 420}, {554, 420},
        {587, 210}, {659, 210}, {740, 210}, {880, 210}, {740, 420}, {659, 420}, {587, 600}, {0, 280},
    };
    static const note_t m2[] = { /* Summer 轻快风格 */
        {523, 240}, {659, 240}, {784, 240}, {659, 240}, {587, 360}, {523, 240}, {440, 480},
        {523, 240}, {587, 240}, {659, 240}, {784, 360}, {880, 240}, {784, 480}, {0, 280},
    };
    static const note_t m3[] = { /* Rainy Lofi 舒缓和弦分解 */
        {392, 380}, {494, 380}, {587, 380}, {740, 520}, {659, 380}, {587, 380}, {494, 520},
        {330, 380}, {440, 380}, {523, 380}, {659, 520}, {587, 380}, {494, 600}, {0, 320},
    };
    switch (idx & 3u) {
    case 0: play_notes(m0, sizeof(m0) / sizeof(m0[0]), loop); break;
    case 1: play_notes(m1, sizeof(m1) / sizeof(m1[0]), loop); break;
    case 2: play_notes(m2, sizeof(m2) / sizeof(m2[0]), loop); break;
    default: play_notes(m3, sizeof(m3) / sizeof(m3[0]), loop); break;
    }
}

static void play_word_cue(void)
{
    static const note_t cue[] = {
        {659, 90}, {880, 140},
    };
    play_notes(cue, 2, false);
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static const int8_t k_ima_idx_tbl[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

static const int16_t k_ima_step_tbl[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

static inline int16_t ima_decode_nibble(uint8_t nibble, int32_t *pred, int32_t *idx)
{
    int32_t step = k_ima_step_tbl[*idx];
    int32_t diff = step >> 3;
    if (nibble & 1) diff += step >> 2;
    if (nibble & 2) diff += step >> 1;
    if (nibble & 4) diff += step;
    if (nibble & 8) *pred -= diff;
    else            *pred += diff;
    if (*pred > 32767)  *pred = 32767;
    if (*pred < -32768) *pred = -32768;
    *idx += k_ima_idx_tbl[nibble & 15];
    if (*idx < 0)  *idx = 0;
    if (*idx > 88) *idx = 88;
    return (int16_t)(*pred);
}

/* 静态音频解码缓冲（避免在 mp_audio_task 栈上分配 2KB+ 导致 SD 播放栈溢出） */
static uint8_t s_ima_in_buf[256];
static int16_t s_aud_out_buf[1024]; /* 512 stereo frames */
static int16_t s_wav_in_buf[512];

static bool play_ima4_file(FILE *fp, const uint8_t hdr[16], bool loop)
{
    uint32_t rate = rd_le32(hdr + 4);
    if (rate < 8000 || rate > 48000) rate = 16000;
    if (!audio_start_output(rate)) {
        fclose(fp);
        return false;
    }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    uint32_t data_bytes = (fsz > 16) ? (uint32_t)(fsz - 16) : 0u;
    s_dur_ms = (uint32_t)(((uint64_t)data_bytes * 4u * 1000u) / rate);
    uint32_t skip = (uint32_t)(((uint64_t)s_req_start_ms * rate) / 4000u);
    if (skip > data_bytes) skip = 0;
    bool first = true;
    do {
        uint32_t off_bytes = first ? skip : 0u;
        first = false;
        fseek(fp, (long)(16u + off_bytes), SEEK_SET);
        int32_t pred = 0, idx = 0;
        uint32_t done_bytes = off_bytes;
        while (!s_abort) {
            size_t got = fread(s_ima_in_buf, 1, sizeof(s_ima_in_buf), fp);
            if (got == 0) break;
            done_bytes += (uint32_t)got;
            s_pos_ms = (uint32_t)(((uint64_t)done_bytes * 4u * 1000u) / rate);
            size_t oi = 0;
            for (size_t i = 0; i < got; i++) {
                uint8_t b = s_ima_in_buf[i];
                int16_t s0 = ima_decode_nibble((uint8_t)(b & 0x0Fu), &pred, &idx);
                int16_t s1 = ima_decode_nibble((uint8_t)((b >> 4) & 0x0Fu), &pred, &idx);
                s_aud_out_buf[oi++] = s0;
                s_aud_out_buf[oi++] = s0;
                s_aud_out_buf[oi++] = s1;
                s_aud_out_buf[oi++] = s1;
            }
            size_t written = 0;
            (void)i2s_channel_write(s_tx_chan, s_aud_out_buf, oi * 2u, &written, pdMS_TO_TICKS(200));
        }
    } while (loop && !s_abort);
    audio_stop_output();
    fclose(fp);
    return true;
}

static bool play_wav_file(const char *path, bool loop)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;

    uint8_t hdr[16];
    if (fread(hdr, 1, 16, fp) != 16) {
        fclose(fp);
        return false;
    }
    if (memcmp(hdr, "IMA4", 4) == 0) {
        return play_ima4_file(fp, hdr, loop);
    }
    fseek(fp, 12, SEEK_SET);
    if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(fp);
        return false;
    }

    uint16_t channels = 1, bits = 16;
    uint32_t rate = 16000, data_off = 0, data_len = 0;
    while (!feof(fp)) {
        uint8_t ck[8];
        if (fread(ck, 1, 8, fp) != 8) break;
        uint32_t cksz = rd_le32(ck + 4);
        if (memcmp(ck, "fmt ", 4) == 0 && cksz >= 16) {
            uint8_t fmt[16];
            if (fread(fmt, 1, 16, fp) != 16) break;
            channels = rd_le16(fmt + 2);
            rate     = rd_le32(fmt + 4);
            bits     = rd_le16(fmt + 14);
            if (cksz > 16) fseek(fp, (long)(cksz - 16), SEEK_CUR);
        } else if (memcmp(ck, "data", 4) == 0) {
            data_off = (uint32_t)ftell(fp);
            data_len = cksz;
            break;
        } else {
            fseek(fp, (long)(cksz + (cksz & 1u)), SEEK_CUR);
        }
    }

    if (data_off == 0 || data_len == 0 || bits != 16 || (channels != 1 && channels != 2)) {
        fclose(fp);
        return false;
    }

    if (!audio_start_output(rate)) {
        fclose(fp);
        return false;
    }

    uint32_t bps = (uint32_t)channels * 2u;
    uint32_t frames = data_len / bps;
    s_dur_ms = (uint32_t)(((uint64_t)frames * 1000u) / rate);
    uint32_t skip = (uint32_t)(((uint64_t)s_req_start_ms * rate) / 1000u);
    if (skip >= frames) skip = 0;
    skip *= bps;
    bool first = true;
    do {
        uint32_t start = first ? skip : 0u;
        first = false;
        fseek(fp, (long)(data_off + start), SEEK_SET);
        uint32_t rem = data_len - start;
        uint32_t done = start;
        while (rem > 0 && !s_abort) {
            uint32_t want = (channels == 1) ? 512u : 1024u;
            if (want > rem) want = rem;
            size_t got = fread(s_wav_in_buf, 1, want, fp);
            if (got == 0) break;
            rem -= (uint32_t)got;
            done += (uint32_t)got;
            s_pos_ms = (uint32_t)(((uint64_t)(done / bps) * 1000u) / rate);

            size_t written = 0;
            if (channels == 2) {
                (void)i2s_channel_write(s_tx_chan, s_wav_in_buf, got, &written, pdMS_TO_TICKS(200));
            } else {
                size_t samples = got / 2u;
                for (size_t i = 0; i < samples; i++) {
                    s_aud_out_buf[i * 2]     = s_wav_in_buf[i];
                    s_aud_out_buf[i * 2 + 1] = s_wav_in_buf[i];
                }
                (void)i2s_channel_write(s_tx_chan, s_aud_out_buf, samples * 4u, &written, pdMS_TO_TICKS(200));
            }
        }
    } while (loop && !s_abort);

    audio_stop_output();
    fclose(fp);
    return true;
}

/* TTS 朗读通道：16 kHz 单声道 int16 → 复制为立体声写 I2S。退出条件：回调返回 <=0 或 s_abort。 */
static void play_tts_stream(mp_audio_tts_pull_t pull, void *ctx)
{
    if (!pull) return;
    if (!audio_start_output(16000)) return;
    uint32_t first_n = 0xFFFFFFFFu;
    uint32_t chunks = 0;
    int64_t t_first = esp_timer_get_time();
    while (!s_abort) {
        int n = pull(s_wav_in_buf, 512, ctx);
        if (chunks == 0u) first_n = (n > 0) ? (uint32_t)n : 0u;
        if (n <= 0) break;
        chunks++;
        size_t m = (size_t)n;
        for (size_t i = 0; i < m; i++) {
            s_aud_out_buf[i * 2]     = s_wav_in_buf[i];
            s_aud_out_buf[i * 2 + 1] = s_wav_in_buf[i];
        }
        size_t written = 0;
        (void)i2s_channel_write(s_tx_chan, s_aud_out_buf, m * 4u, &written, pdMS_TO_TICKS(200));
    }
    /* 等 DMA 队列里最后约 192 ms 的音频播完再关功放，避免末字被切掉。 */
    if (!s_abort) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    audio_stop_output();
    mp_diag("aud end abort=%d chunks=%u first=%d ms=%u ctx=%u",
            s_abort ? 1 : 0, (unsigned)chunks,
            (int)(first_n == 0xFFFFFFFFu ? -1 : (int)first_n),
            (unsigned)((esp_timer_get_time() - t_first) / 1000),
            (unsigned)(uintptr_t)ctx);
}

static void mp_audio_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        aud_cmd_t cmd = AUD_CMD_NONE;
        char path[128] = {0};
        uint8_t track = 0;
        bool loop = false;
        mp_audio_tts_pull_t pull = NULL;
        void *pull_ctx = NULL;
        uint32_t start_ms = 0;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        cmd = s_req_cmd;
        s_req_cmd = AUD_CMD_NONE;
        snprintf(path, sizeof(path), "%s", s_req_path);
        track = s_req_track;
        loop = s_req_loop;
        pull = s_req_pull;
        pull_ctx = s_req_ctx;
        start_ms = s_req_start_ms;
        s_req_start_ms = 0;
        s_abort = false;
        xSemaphoreGive(s_lock);

        if (cmd == AUD_CMD_STOP || cmd == AUD_CMD_NONE) {
            s_playing = false;
            continue;
        }

        s_playing = true;
        s_pos_ms = start_ms;
        s_dur_ms = 0;
        s_req_start_ms = start_ms;
        mp_diag("aud cmd=%d pull=%d", (int)cmd, pull != NULL ? 1 : 0);
        if (cmd == AUD_CMD_WAV) {
            if (!play_wav_file(path, loop) && !s_abort) {
                play_word_cue();
            }
        } else if (cmd == AUD_CMD_MELODY) {
            play_builtin_melody(track, loop);
        } else if (cmd == AUD_CMD_TTS) {
            play_tts_stream(pull, pull_ctx);
        } else if (cmd == AUD_CMD_CUE) {
            if (path[0] == '\0' || !play_wav_file(path, false)) {
                play_word_cue();
            }
        }
        s_playing = false;
    }
}

bool mp_audio_init(void)
{
    if (s_inited) return s_hw_ok;
    s_inited = true;

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        s_inited = false;
        return false;
    }

    /* 1) 音频电源 GPIO37 (低电平通电) + 扬声器功放 GPIO46 (高电平开功放) */
    gpio_config_t pwr_cfg = {
        .pin_bit_mask = (1ULL << MP_AUDIO_PWR_GPIO) | (1ULL << MP_AUDIO_PA_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    (void)gpio_config(&pwr_cfg);
    pa_enable(false);
    codec_power(true);
    vTaskDelay(pdMS_TO_TICKS(25)); /* 等待 ES8311 供电稳定后再做 I2C 通信 */

    /* 2) I2C0 (SDA=35, SCL=18): 若背光已建总线则复用，否则新建 */
    esp_err_t err = i2c_master_get_bus_handle(MP_AUDIO_I2C_PORT, &s_i2c_bus);
    if (err != ESP_OK || !s_i2c_bus) {
        i2c_master_bus_config_t bus_cfg = {
            .i2c_port = MP_AUDIO_I2C_PORT,
            .sda_io_num = MP_AUDIO_I2C_SDA,
            .scl_io_num = MP_AUDIO_I2C_SCL,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        err = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "i2c bus init failed: %d", (int)err);
            goto fail;
        }
        s_i2c_owned = true;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = MP_AUDIO_ES8311_ADDR,
        .scl_speed_hz = 100000,
    };
    err = i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_es_dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "es8311 add dev failed: %d", (int)err);
        s_es_dev = NULL;
        goto fail;
    }

    /* 3) I2S0 (MCLK=21, BCLK=17, WS=33, DOUT=38) */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    /* 6 x 256 帧 DMA（16 kHz 立体声约 96 ms 缓冲）+ mp_tts 环 128 ms，够 TTS 不断流且省 6 KB 堆 */
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 256;
    err = i2s_new_channel(&chan_cfg, &s_tx_chan, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2s_new_channel failed: %d", (int)err);
        s_tx_chan = NULL;
        goto fail;
    }
    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(22050),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = MP_AUDIO_I2S_MCLK,
            .bclk = MP_AUDIO_I2S_BCLK,
            .ws   = MP_AUDIO_I2S_WS,
            .dout = MP_AUDIO_I2S_DOUT,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    err = i2s_channel_init_std_mode(s_tx_chan, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2s_channel_init_std_mode failed: %d", (int)err);
        goto fail;
    }
    s_cur_rate = 22050;

    /* 4) ES8311 寄存器初始化 */
    err = es8311_setup();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "es8311 not responding on 0x18");
        goto fail;
    }
    (void)es_write(0x32, 0x00);
    (void)es_write(0x31, 0x60);

    if (xTaskCreate(mp_audio_task, "mp_audio", 5120, NULL, 6, &s_task) != pdPASS) {
        ESP_LOGW(TAG, "create mp_audio task failed");
        s_task = NULL;
        goto fail;
    }

    s_hw_ok = true;
    ESP_LOGI(TAG, "ES8311 + I2S + PWR(GPIO37=0) + PA(GPIO46=1) ready");
    return true;

fail:
    /* 初始化可能因为内存暂时紧张（蓝牙/引擎工作区占用）失败。不能把失败锁死成
     * “音频不可用”：清掉半成品，下次朗读再重试一次。 */
    if (s_tx_chan) {
        (void)i2s_del_channel(s_tx_chan);
        s_tx_chan = NULL;
    }
    if (s_es_dev && s_i2c_bus) {
        (void)i2c_master_bus_rm_device(s_es_dev);
        s_es_dev = NULL;
    }
    s_tx_enabled = false;
    s_hw_ok = false;
    s_inited = false;
    return false;
}

static void dispatch_cmd_start(aud_cmd_t cmd, const char *path, uint8_t track, bool loop, uint32_t start_ms)
{
    if (!mp_audio_init() || !s_task) return;
    s_abort = true;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_req_start_ms = start_ms;
    s_req_cmd = cmd;
    if (path) {
        snprintf(s_req_path, sizeof(s_req_path), "%s", path);
    } else {
        s_req_path[0] = '\0';
    }
    s_req_track = track;
    s_req_loop = loop;
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
}

static void dispatch_cmd(aud_cmd_t cmd, const char *path, uint8_t track, bool loop)
{
    dispatch_cmd_start(cmd, path, track, loop, 0);
}

bool mp_audio_play_wav(const char *path, bool loop)
{
    return mp_audio_play_wav_at(path, loop, 0);
}

bool mp_audio_play_wav_at(const char *path, bool loop, uint32_t start_ms)
{
    if (!path || !path[0]) return false;
    dispatch_cmd_start(AUD_CMD_WAV, path, 0, loop, start_ms);
    return s_hw_ok;
}

uint32_t mp_audio_pos_ms(void)
{
    return s_pos_ms;
}

uint32_t mp_audio_dur_ms(void)
{
    return s_dur_ms;
}

bool mp_audio_play_tts(mp_audio_tts_pull_t pull, void *ctx)
{
    if (!pull || !mp_audio_init() || !s_task) return false;
    s_abort = true;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_req_cmd = AUD_CMD_TTS;
    s_req_pull = pull;
    s_req_ctx = ctx;
    s_req_path[0] = '\0';
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
    return true;
}

bool mp_audio_play_melody(uint8_t track_idx, bool loop)
{
    dispatch_cmd(AUD_CMD_MELODY, NULL, track_idx, loop);
    return s_hw_ok;
}

void mp_audio_play_word(const char *word)
{
    char path[128] = {0};
    if (word && word[0]) {
        char low[48];
        size_t j = 0;
        for (size_t i = 0; word[i] && j + 1 < sizeof(low); i++) {
            unsigned char c = (unsigned char)word[i];
            if (isalnum(c)) low[j++] = (char)tolower(c);
        }
        low[j] = '\0';
        if (low[0]) {
            snprintf(path, sizeof(path), "/sdcard/vocab_audio/%s.wav", low);
        }
    }
    dispatch_cmd(AUD_CMD_CUE, path, 0, false);
}

void mp_audio_stop(void)
{
    if (!s_inited || !s_task) return;
    s_abort = true;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_req_cmd = AUD_CMD_STOP;
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_task);
}

void mp_audio_set_volume(uint8_t vol_0_100)
{
    if (vol_0_100 > 100) vol_0_100 = 100;
    s_volume = vol_0_100;
    if (s_hw_ok && s_es_dev && s_playing) {
        (void)es_write(0x32, vol_to_reg(s_volume));
    }
}

bool mp_audio_is_playing(void)
{
    return s_playing;
}

void mp_audio_shutdown(void)
{
    if (!s_inited) return;
    s_abort = true;
    vTaskDelay(pdMS_TO_TICKS(30));
    audio_stop_output();
    codec_power(false); /* 深睡前拉高 GPIO37 彻底断电省电 */
    if (s_i2c_owned && s_i2c_bus) {
        (void)s_i2c_owned;
    }
}
