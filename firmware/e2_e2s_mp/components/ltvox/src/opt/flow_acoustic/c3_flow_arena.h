#pragma once
#include <stdint.h>
#include "stream8.h"
#ifndef CH8_FLOW_FIRST_VOC
#define CH8_FLOW_FIRST_VOC 4
#endif
#if CH8_FLOW_FIRST_VOC < 1 || CH8_FLOW_FIRST_VOC > 16
#error CH8_FLOW_FIRST_VOC must be between 1 and 16
#endif

// Single producer. The PCM ring is separate. After the token bank, the
// transient region holds either Wide + AcousticTemp, or the two vocoder
// workspaces. Persistent lookahead and Stream are beyond both layouts.
enum {
    C3_HOP = 200,
    C3_BANK_BYTES = 168*256,
    C3_WORK_OFFSET = 3*144*32,
#if defined(CH8_S3_PIE) && !defined(CH8_VOC_WIDE)
    /* S3：声码器不走 wide（VocScratch::Wide 在 Xtensa 上要 49 KB，放不进
     * 这台机器的堆预算），暂存区只放声学 Wide + AcousticTemp。
     * CH8_WIDE_FRAMES=20 时 sizeof(Wide)=21900，+AcousticTemp 1608 = 23508；
     * 非 wide VocScratch=26060，所以暂存区由 VocScratch 决定，取 16 对齐的 26064。
     * 这样 arena = 43008 + (26064+2656) + 17200 = 88928 B，比 v25 的 93292 还小。 */
    C3_VOC_OFFSET = 0,
    C3_FLOW_SCRATCH = 26064,
    C3_WIDE_BYTES = C3_FLOW_SCRATCH + 2656,
    C3_WORK_BYTES = C3_BANK_BYTES + C3_WIDE_BYTES + 17232
#else
    C3_VOC_OFFSET = 56720,  // RV32 VocScratch::Wide rounded to 16 bytes
#ifdef CH8_FLOW_REUSE
    C3_FLOW_SCRATCH = C3_VOC_OFFSET + 20960,
#else
    C3_FLOW_SCRATCH = 100832 + 1616,
#endif
    C3_WIDE_BYTES = C3_FLOW_SCRATCH + 2656,
    C3_WORK_BYTES = C3_BANK_BYTES + C3_WIDE_BYTES + 17232
#endif
};
#ifdef __cplusplus
extern "C" {
#endif
extern uint8_t* ch8_wide_buf;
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
// 0 and 1 bracket a vocoder batch of n output frames. 2 starts a P8 chunk
// with n language spans. 7 reports the duration of the just-encoded span.
// 8 gives the number of phones across the upcoming plan, before event 2.
void ch8_flow_stage(int kind,int n);
#ifdef __cplusplus
}
#endif
