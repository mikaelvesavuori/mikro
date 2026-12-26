#ifndef MIKRO_SHA1_H
#define MIKRO_SHA1_H

#include <stdint.h>

/* FIPS 180-4 SHA-1 — present for exactly one caller: the WebSocket
 * upgrade handshake (RFC 6455 mandates SHA-1 for Sec-WebSocket-Accept).
 * Nothing else in the profile uses SHA-1 (weak primitive; createHash
 * serves sha256/md5 and refuses sha1 by design). */

typedef struct {
    uint32_t h[5];
    uint64_t bitlen;
    uint8_t block[64];
    uint32_t blockLen;
} MSha1;

void m_sha1_init(MSha1* ctx);
void m_sha1_update(MSha1* ctx, const void* data, uint64_t len);
void m_sha1_final(MSha1* ctx, uint8_t* out); /* 20 bytes */
void m_sha1(const void* data, uint64_t len, uint8_t* out);

#endif
