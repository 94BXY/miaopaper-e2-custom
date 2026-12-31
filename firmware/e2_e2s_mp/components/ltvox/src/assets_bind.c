/* assets_bind.c - bind the LtVox model blobs to the flash mapping region.
 *
 * Blob layout (must match the PC packing script, 2,320,973 bytes total):
 *   +0x000000  16 B   "LTVOXS3v1" + zero padding
 *   +0x000010  867820 acoustic.shared
 *   +0x0D3DFC  135792 vocoder16.bin
 *   +0x0F506C   12784 01.spk
 *   +0x0F8380   12784 02.spk
 *   +0x0FB694   12784 03.spk
 *   +0x0FE964 1278993 speech16.lex
 */
#include <stddef.h>
#include <stdint.h>

#define AC_BYTES   867820u
#define VO_BYTES   135792u
#define SPK_BYTES   12784u
#define LEX_BYTES 1278993u
#define HDR_BYTES      16u

const char ltvox_blob_magic[16] = { 'L','T','V','O','X','S','3','v','1',0,0,0,0,0,0,0 };

const uint8_t *ch8_acoustic, *ch8_acoustic_end;
const uint8_t *ch8_vocoder,  *ch8_vocoder_end;
const uint8_t *ch8_lex,      *ch8_lex_end;
const uint8_t *ch8_speaker01, *ch8_speaker02, *ch8_speaker03;

extern void ch8_bind_speakers(const uint8_t *a, const uint8_t *b, const uint8_t *c);

size_t ltvox_blob_bytes(void)
{
    return HDR_BYTES + AC_BYTES + VO_BYTES + 3u * SPK_BYTES + LEX_BYTES;
}

void ltvox_bind_assets(const uint8_t *base)
{
    const uint8_t *p = base + HDR_BYTES;
    ch8_acoustic = p; ch8_acoustic_end = p + AC_BYTES; p += AC_BYTES;
    ch8_vocoder = p;  ch8_vocoder_end = p + VO_BYTES;  p += VO_BYTES;
    ch8_speaker01 = p;
    ch8_speaker02 = p + SPK_BYTES;
    ch8_speaker03 = p + 2u * SPK_BYTES;
    p += 3u * SPK_BYTES;
    ch8_lex = p; ch8_lex_end = p + LEX_BYTES;
    ch8_bind_speakers(ch8_speaker01, ch8_speaker02, ch8_speaker03);
}
