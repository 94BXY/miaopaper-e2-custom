#pragma once
/* mp_tts.h — 离线神经语音合成（LtVox，16 kHz/16 bit 单声道 PCM）朗读通道。
 *
 * 所有接口都是非阻塞的：合成在独立任务（core1）里跑，播放由 mp_audio 后台
 * 任务拉流；app 任务只在页间衔接时被轮询通知，不会被合成/停止卡住。
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mp_page.h"

/* 从本页开头朗读（立即停掉当前播放、丢弃旧音频）。返回 false 时 mp_tts_last_error() 有原因。 */
bool mp_tts_speak_page(const mp_page_t *page, uint8_t enc);

/* 无缝衔接下一页：不停音频/不清环，环里尾音继续播的同时合成新页。 */
bool mp_tts_speak_next(const mp_page_t *page, uint8_t enc);

/* 本页合成已结束、且没有下一页：让环里剩余音频自然播完后收尾。 */
void mp_tts_end_stream(void);

/* 立即停止当前朗读（关功放）。 */
void mp_tts_stop(void);

/* 是否正在朗读（合成或播放中；已 end_stream 进入尾音收尾时返回 false）。 */
bool mp_tts_is_speaking(void);

/* 当前页合成完成（一次性的，取走即清）；app 取到后决定下一页或 end_stream。 */
bool mp_tts_take_page_synth_done(void);

/* 合成任务异步失败（一次性的，取走即清）；取出后 app 应停止朗读并提示原因。 */
bool mp_tts_take_failure(char *buf, size_t n);

/* 尾音播完（end_stream 之后）；取走即清。 */
bool mp_tts_take_playback_finished(void);

/* 最近一次失败原因（简短中文，用于屏上提示）；成功时返回空串。 */
const char *mp_tts_last_error(void);

/* 语速档位 0..5（pull 侧线性插值重采样：0=1.000x，每档 +1.5%，5=1.075x；即时生效）。 */
void mp_tts_set_speed(uint8_t level);
uint8_t mp_tts_get_speed(void);

/* 音量 0..100 与音色 0..2（持久化到 /sdcard/mp/ttscfg.bin）。 */
uint8_t mp_tts_get_volume(void);
void mp_tts_set_volume(uint8_t vol_0_100);
uint8_t mp_tts_get_voice(void);
void mp_tts_set_voice(uint8_t voice);

/* 仅做语音数据就绪检查 + 创建引擎；mp_tts_speak_page 会按需自动调用。 */
bool mp_tts_prepare(void);

/* 开机早期（外设初始化前）预留合成任务栈；不碰模型/引擎。 */
void mp_tts_early_init(void);

/* 测速借 91 KB 工作区前调用：没在朗读就把 24 KB 音频环还回堆。 */
void mp_tts_release_buffers(void);

/* 朗读/音频链路诊断日志（追加写 /sdcard/mp/ttsdiag.txt，0x6B 可整份回读）。 */
void mp_diag(const char *fmt, ...);
