#pragma once
#include "live8.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Supply 1..capacity raw bytes, 0 at the true end of input, or a negative
 * value on transport failure. UTF-8 sequences may be split across reads.
 * Wait for actual data rather than reporting an empty read on a timeout. */
typedef int (*Ch8Read)(void *context, char *dst, size_t capacity);
enum { CH8_READ_ERROR = -7, CH8_TAG_ERROR = -8 };
/* Preflight one complete text line. Voice commands without text belong to
 * the UART layer. Numeric brackets are reserved for [01], [02] and [03]. */
int ch8_validate_tags(const char *text, size_t size);
/* Optional console hook. Return and clear a pending 1..3 selection, or 0.
 * Called by the producer at plan boundaries and, with CH8_TRI_LIVE,
 * safe decoder boundaries. Never called by the PWM ISR. */
unsigned ch8_voice_pending(void);
/* Same style, arena, callback and status semantics as ch8_say_utf8().
 * Stats count raw bytes (including tags), not expanded program terms.
 * On errors the source may have read ahead of the last complete plan.
 * The source and sink must not reuse the arena during a synthesis call.
 * A transport error returns CH8_READ_ERROR. Earlier PCM can already have
 * been delivered, just as with a later invalid text span. */
int ch8_say_source(const Ch8Voice *voice, Ch8Read read, void *context, int style,
                   void *scratch, size_t bytes, Ch8PcmSink output, void *user,
                   Ch8Utterance *stats);

#ifdef __cplusplus
}
#endif
