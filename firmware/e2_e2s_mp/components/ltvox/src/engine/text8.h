#ifndef CHOTU_TEXT8_H
#define CHOTU_TEXT8_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Allocation-free UTF-8 -> P8 adapter. Use the bundled trusted, unmodified LE lexicon.
 * text is one finite prosodic chunk. No terminating zero needed. Output is entirely in RAM.
 * For continuous text see live8.h. Both the scratch area and output must be 8-byte aligned. */
enum { CH8_TEXT_PHONES=256, CH8_TEXT_PARTS=24, CH8_TEXT_CP=192,
       CH8_PLAN_MAX=16+CH8_TEXT_PARTS*20+CH8_TEXT_PHONES*212 };
typedef struct Ch8TextStat {
    int phones, parts, spelled, unknown_han;
} Ch8TextStat;
size_t ch8_text_bytes(void);
/* style 0 bright, 1 natural, 2 clear, 3 joyful. Returns bytes used, or a negative code.
 * -1 arguments, -2 invalid UTF-8, -3 lexicon, -4 split required, -5 unsupported or empty,
 * -6 output too small. Unknown English words fall back to letter spelling. */
int ch8_text_plan(const void *lex,size_t lex_size,const char *text,size_t text_size,int style,
                  void *scratch,size_t scratch_size,void *output,size_t capacity,Ch8TextStat *stat);
#ifdef __cplusplus
}
#endif
#endif
