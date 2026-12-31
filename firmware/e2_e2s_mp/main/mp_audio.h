#pragma once
/* mp_audio.h — Paperang E2 实机 ES8311 + I2S + 功放 PA 音频驱动。
 *
 * 硬件引脚（实机原厂 paperang_e2 固件反汇编 100% 确认）：
 *   - I2C0 (与 E2S 背光 AW2023 共用总线): SDA=GPIO35, SCL=GPIO18, ES8311 7-bit addr=0x18
 *   - I2S0: MCLK=GPIO21, BCLK=GPIO17, WS=GPIO33, DOUT=GPIO38, DIN=-1 (MCLK=256*fs)
 *   - Speaker PA_EN: GPIO37 (高电平开功放，空闲拉低省电)
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 懒初始化音频子系统（安全可重复调用；硬件不存在时静默降级不崩溃） */
bool mp_audio_init(void);

/* 播放 SD 卡 16-bit PCM WAV / IMA4 文件（非阻塞，后台任务播放） */
bool mp_audio_play_wav(const char *path, bool loop);
/* 从指定毫秒位置开始播放（音乐断点续播） */
bool mp_audio_play_wav_at(const char *path, bool loop, uint32_t start_ms);
/* 当前曲目播放进度（毫秒）与总时长（毫秒）；无曲目时为 0 */
uint32_t mp_audio_pos_ms(void);
uint32_t mp_audio_dur_ms(void);

/* 播放内置 4 首轻音乐八音盒合成曲目（0..3，非阻塞，支持单曲/列表循环） */
bool mp_audio_play_melody(uint8_t track_idx, bool loop);

/* 单词发音：优先尝试 /sdcard/vocab_audio/<word>.wav，否则播清脆双音提示音 */
void mp_audio_play_word(const char *word);

/* 暂停 / 停止（立刻关 PA_EN 功放并释放 PM 锁，零待机耗电） */
void mp_audio_stop(void);

/* 设置音量 0..100 */
void mp_audio_set_volume(uint8_t vol_0_100);

/* 查询当前是否正在播放 */
bool mp_audio_is_playing(void);

/* 朗读通道：拉流式播放 16 kHz 单声道 int16 PCM（回调返回本次实产样本数，<=0 结束）。
 * pull 在 mp_audio 后台任务里执行；mp_audio_stop() 可中止。 */
typedef int (*mp_audio_tts_pull_t)(int16_t *out, size_t max_samples, void *ctx);
bool mp_audio_play_tts(mp_audio_tts_pull_t pull, void *ctx);

/* 深睡前彻底关闭功放与 I2S */
void mp_audio_shutdown(void);
