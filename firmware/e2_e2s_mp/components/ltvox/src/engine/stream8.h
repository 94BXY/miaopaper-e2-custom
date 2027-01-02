#ifndef CHOTU_STREAM_8_H
#define CHOTU_STREAM_8_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// Model and P8 bytes are little endian and 4-byte aligned. Provide an
// 8-byte aligned arena. The callback consumes samples synchronously and
// returns zero on success. Keep the external plan separate from the arena.
// Internally ch8_say_utf8 consumes its own disposable P8 prefix in place.
// Native mono PCM16 at 16000 Hz. Each callback receives 200 samples.
int ch8_sample_rate(void);
typedef int (*Ch8PcmSink)(void* user,const int16_t* pcm,int samples);
size_t ch8_stream_bytes(void);
int ch8_stream(const void* acoustic,size_t a_bytes,const void* vocoder,size_t v_bytes,
               const void* plan,size_t plan_bytes,void* arena,size_t room,
               Ch8PcmSink emit,void* user);
#ifdef __cplusplus
}
#endif
#endif
