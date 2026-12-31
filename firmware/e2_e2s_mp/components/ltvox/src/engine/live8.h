#ifndef CHOTU_LIVE8_H
#define CHOTU_LIVE8_H
#include "stream8.h"
#include "text8.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct Ch8Voice {
    const void* acoustic; size_t acoustic_size;
    const void* vocoder; size_t vocoder_size;
    const void* lexicon; size_t lexicon_size;
} Ch8Voice;
typedef struct Ch8Utterance {
    uint64_t samples, chunks, phones, parts, spelled;
    size_t consumed;  /* Original UTF-8 bytes, including voice tags. */
} Ch8Utterance;
/* 8-byte aligned scratch for one speaker. Excludes external DMA, task stack and assets. */
size_t ch8_voice_bytes(void);
/* Text is UTF-8, no NUL required. Synchronous computation with incremental output.
 * Voice blobs are trusted unmodified files. Read-only data and scratch must not overlap.
 * Callback receives mono PCM16 at ch8_sample_rate() Hz. Abort by returning nonzero. It must consume
 * or copy samples before returning. For async DMA use ch8_fifo_push in fifo8.h.
 * Return 0 success, -1..-6 per text8.h, or -11..-15 for an inference error
 * (-14 invalid model, -15 cancelled or sink failure). C3 FLOW also accepts
 * [01], [02], [03] before a phrase and returns -8 for an invalid voice tag.
 * Apply a default speaker before each independent call. Earlier audio may
 * have been emitted when a later clause fails. The optional stats count complete chunks.
 * Send additional complete phrases through the same persistent queue before draining. */
int ch8_say_utf8(const Ch8Voice* voice,const char* text,size_t size,int style,
                 void* scratch,size_t bytes,Ch8PcmSink output,void* user,Ch8Utterance* stat);
#ifdef __cplusplus
}
#endif
#endif
