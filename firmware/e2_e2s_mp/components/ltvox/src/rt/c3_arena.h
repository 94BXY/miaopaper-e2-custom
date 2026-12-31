#pragma once
#include <stdint.h>
#include "stream8.h"
#ifdef CH8_C3_FLOW
#include "c3_flow_arena.h"
#else

// The first phase consumes the input plan. The second reuses its storage.
enum {
    C3_FRAMES = 320, C3_HOP = 200, C3_PCM_BYTES = C3_FRAMES*C3_HOP*2,
    C3_WORK_BYTES = 82000, C3_BANK_BYTES = 168*256, C3_VOC_BYTES = 60*1024,
    C3_WORK_OFFSET = C3_VOC_BYTES-C3_BANK_BYTES,
    C3_FRAME_BASE = C3_PCM_BYTES-C3_FRAMES*78,
};
#ifdef __cplusplus
extern "C" {
#endif
extern uint8_t ch8_wide_buf[];
extern uint8_t ch8_voc_buf[];
extern int ch8_overflow;
extern int64_t ch8_acoustic_us;
void ch8_service(void);
void ch8_preload(const void *data, unsigned bytes);
void ch8_stage_begin(void);
int ch8_stage_plan(const void* acoustic,size_t a_bytes,const void* vocoder,size_t v_bytes,
                   const void* plan,size_t plan_bytes,void* arena,size_t room,
                   Ch8PcmSink emit,void* user);
int ch8_stage_end(void);
#ifdef __cplusplus
}
#endif
#endif
