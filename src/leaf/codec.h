/*
 * Byte <-> text codecs shared by the Buffer tier and node:crypto.
 * No allocation beyond the returned buffer; caller frees.
 */
#ifndef MIKRO_CODEC_H
#define MIKRO_CODEC_H
#include <stddef.h>
#include <stdint.h>

/* base64 (url_safe: '-'/'_' alphabet, no padding) and standard base64
 * ('+/' alphabet, '=' padding) */
void b64_encode(const uint8_t* bytes, size_t len, int url_safe, char* out); /* out >= 4*ceil(len/3)+1 */
size_t b64_encode_len(size_t len);
/* decodes; on failure returns (size_t)-1. Lenient on interior whitespace
 * and padding, like Node (ignores chars outside the alphabet). */
size_t b64_decode(const char* in, size_t len, int url_safe, uint8_t* out); /* out >= len*3/4+3 */
size_t b64_decode_maxlen(size_t len);

void hex_encode(const uint8_t* bytes, size_t len, char* out); /* out >= 2*len+1 */
/* strict: exactly 2 hex digits per byte; odd length or bad digit fails */
int hex_decode(const char* in, size_t len, uint8_t* out); /* returns count or -1 */

#endif
