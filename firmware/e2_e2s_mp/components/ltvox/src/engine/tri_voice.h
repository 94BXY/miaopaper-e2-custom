#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Call from the single synthesis task. Selects the voice for subsequent
// plans. An invalid id returns -1 without changing the previous selection.
int ch8_voice_select(unsigned id);
#if CH8_TRI_LIVE
// A live command has been taken. Offset counts mono PCM samples in
// this ch8_say call, including already generated, still queued audio.
// An identical id is acknowledged without restarting any work.
void ch8_voice_applied(unsigned id,unsigned offset);
unsigned ch8_voice_changes(void);
unsigned ch8_voice_offset(void);
// Internal front end to synthesis handoff. The borrowed text is valid
// only until the synchronous plan call returns.
void ch8_voice_reset(void);
void ch8_voice_context(const void* lex,size_t lex_bytes,const char* text,
                       size_t length,unsigned offset,unsigned command);
#endif

#ifdef __cplusplus
}
#endif
