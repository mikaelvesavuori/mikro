#ifndef MIKRO_HASH_H
#define MIKRO_HASH_H

#include <stdint.h>

/* FIPS 180-4 SHA-256. Incremental, no allocations, no locking.
 * Contexts are plain structs the caller owns; the engine uses the
 * one-shot wrapper for the measured `createHash("sha256")` path. */

typedef struct {
    uint32_t h[8];
    uint64_t bitlen;
    uint8_t block[64];
    uint32_t blockLen;
} MSha256;

void m_sha256_init(MSha256* ctx);
void m_sha256_update(MSha256* ctx, const void* data, uint64_t len);
void m_sha256_final(MSha256* ctx, uint8_t* out); /* 32 bytes */
void m_sha256(const void* data, uint64_t len, uint8_t* out);

#endif

typedef struct MMd5 {
    uint32_t a, b, c, d;
    uint64_t bitlen;
    uint8_t block[64];
    uint32_t blockLen;
} MMd5;

void m_md5_init(MMd5* ctx);
void m_md5_update(MMd5* ctx, const void* data, uint64_t len);
void m_md5_final(MMd5* ctx, uint8_t* out);
void m_md5(const void* data, uint64_t len, uint8_t* out);
