#include "scrypt.h"
#include "hash.h"

#include <stdlib.h>
#include <string.h>

/* ───────────────────── PBKDF2-HMAC-SHA256 ───────────────────── */
static void pbkdf2_sha256(const uint8_t* pw, size_t pwlen,
                          const uint8_t* salt, size_t saltlen,
                          uint32_t iterations,
                          uint8_t* out, size_t dklen) {
    uint8_t u[32], t[32];
    uint8_t block[4];
    uint32_t blockIndex = 1;
    size_t off = 0;
    while (off < dklen) {
        block[0] = (uint8_t)(blockIndex >> 24);
        block[1] = (uint8_t)(blockIndex >> 16);
        block[2] = (uint8_t)(blockIndex >> 8);
        block[3] = (uint8_t)(blockIndex);
        /* U1 = PRF(P, S || INT(i)) */
        {
            uint8_t ipad[64], opad[64];
            uint8_t keyblock[64];
            memset(keyblock, 0, 64);
            if (pwlen > 64) {
                m_sha256(pw, pwlen, keyblock);
            } else {
                memcpy(keyblock, pw, pwlen);
            }
            for (int i = 0; i < 64; i++) {
                ipad[i] = (uint8_t)(keyblock[i] ^ 0x36);
                opad[i] = (uint8_t)(keyblock[i] ^ 0x5c);
            }
            MSha256 ctx;
            m_sha256_init(&ctx);
            m_sha256_update(&ctx, ipad, 64);
            m_sha256_update(&ctx, salt, saltlen);
            m_sha256_update(&ctx, block, 4);
            m_sha256_final(&ctx, u);
            m_sha256_init(&ctx);
            m_sha256_update(&ctx, opad, 64);
            m_sha256_update(&ctx, u, 32);
            m_sha256_final(&ctx, u);
        }
        memcpy(t, u, 32);
        for (uint32_t i = 1; i < iterations; i++) {
            uint8_t ipad[64], opad[64];
            uint8_t keyblock[64];
            memset(keyblock, 0, 64);
            if (pwlen > 64) {
                m_sha256(pw, pwlen, keyblock);
            } else {
                memcpy(keyblock, pw, pwlen);
            }
            for (int j = 0; j < 64; j++) {
                ipad[j] = (uint8_t)(keyblock[j] ^ 0x36);
                opad[j] = (uint8_t)(keyblock[j] ^ 0x5c);
            }
            MSha256 ctx;
            m_sha256_init(&ctx);
            m_sha256_update(&ctx, ipad, 64);
            m_sha256_update(&ctx, u, 32);
            m_sha256_final(&ctx, u);
            m_sha256_init(&ctx);
            m_sha256_update(&ctx, opad, 64);
            m_sha256_update(&ctx, u, 32);
            m_sha256_final(&ctx, u);
            for (int j = 0; j < 32; j++) t[j] ^= u[j];
        }
        size_t take = dklen - off < 32 ? dklen - off : 32;
        memcpy(out + off, t, take);
        off += take;
        blockIndex++;
    }
}

/* ───────────────────── Salsa20/8 core ───────────────────── */
#define ROTL32(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
/* Salsa20 quarter-round (RFC 8439 §2.2 adapted to Salsa20's rotation chain):
 * y1 ^= rol(y0 + y3, 7); y2 ^= rol(y1 + y0, 9);
 * y3 ^= rol(y2 + y1, 13); y0 ^= rol(y3 + y2, 18); */
#define QR(y0, y1, y2, y3) \
    do { \
        y1 ^= ROTL32(y0 + y3, 7);  \
        y2 ^= ROTL32(y1 + y0, 9);  \
        y3 ^= ROTL32(y2 + y1, 13); \
        y0 ^= ROTL32(y3 + y2, 18); \
    } while (0)

static void salsa20_8(const uint8_t in[64], uint8_t out[64]) {
    uint32_t x[16], z[16];
    for (int i = 0; i < 16; i++) {
        x[i] = ((uint32_t)in[4 * i]) | ((uint32_t)in[4 * i + 1] << 8) |
               ((uint32_t)in[4 * i + 2] << 16) | ((uint32_t)in[4 * i + 3] << 24);
        z[i] = x[i];
    }
    for (int round = 0; round < 4; round++) { /* 8 rounds = 4 double rounds */
        /* column round */
        QR(x[0], x[4], x[8], x[12]); QR(x[5], x[9], x[13], x[1]); QR(x[10], x[14], x[2], x[6]); QR(x[15], x[3], x[7], x[11]);
        /* row round */
        QR(x[0], x[1], x[2], x[3]);  QR(x[5], x[6], x[7], x[4]);  QR(x[10], x[11], x[8], x[9]); QR(x[15], x[12], x[13], x[14]);
    }
    for (int i = 0; i < 16; i++) {
        uint32_t v = z[i] + x[i];
        out[4 * i] = (uint8_t)(v & 0xff);
        out[4 * i + 1] = (uint8_t)((v >> 8) & 0xff);
        out[4 * i + 2] = (uint8_t)((v >> 16) & 0xff);
        out[4 * i + 3] = (uint8_t)((v >> 24) & 0xff);
    }
}

/* BlockMix with Salsa20/8: B is 2r 64-byte blocks; output Y = X_even || X_odd */
static int block_mix(uint8_t* b, uint32_t r) {
    uint8_t x[64];
    uint8_t* y = malloc((size_t)128 * r);
    if (!y) return -1;
    memcpy(x, b + (size_t)(2 * r - 1) * 64, 64);
    for (uint32_t i = 0; i < 2 * r; i++) {
        uint8_t xored[64];
        for (int j = 0; j < 64; j++) xored[j] = (uint8_t)(x[j] ^ b[(size_t)i * 64 + j]);
        salsa20_8(xored, x);
        memcpy(y + (size_t)i * 64, x, 64);
    }
    for (uint32_t i = 0; i < r; i++) {
        memcpy(b + (size_t)i * 64, y + (size_t)(2 * i) * 64, 64);
        memcpy(b + (size_t)(r + i) * 64, y + (size_t)(2 * i + 1) * 64, 64);
    }
    free(y);
    return 0;
}

/* ROMix: N iterations of BlockMix over a 128r-byte block, with N-entry
 * random-access table V */
static int romix(uint8_t* block, uint32_t r, uint64_t N) {
    size_t blockSize = (size_t)128 * r;
    uint8_t* v = malloc(blockSize * N);
    if (!v) return -1;
    uint8_t* x = malloc(blockSize);
    if (!x) { free(v); return -1; }
    memcpy(x, block, blockSize);
    for (uint64_t i = 0; i < N; i++) {
        memcpy(v + i * blockSize, x, blockSize);
        if (block_mix(x, r) != 0) { free(v); free(x); return -1; }
    }
    for (uint64_t i = 0; i < N; i++) {
        /* Integerify(X) = the LE32 of the first 4 bytes of the last
         * 64-byte block (RFC 7914 §5), not of X itself */
        size_t off = (size_t)(2 * r - 1) * 64;
        uint64_t j = ((uint32_t)x[off] | ((uint32_t)x[off + 1] << 8) |
                      ((uint32_t)x[off + 2] << 16) |
                      ((uint32_t)x[off + 3] << 24)) & (N - 1);
        for (size_t k = 0; k < blockSize; k++) x[k] ^= v[j * blockSize + k];
        if (block_mix(x, r) != 0) { free(v); free(x); return -1; }
    }
    memcpy(block, x, blockSize);
    free(v);
    free(x);
    return 0;
}

int m_scrypt(const uint8_t* password, size_t pwlen,
             const uint8_t* salt, size_t saltlen,
             uint64_t N, uint32_t r, uint32_t p,
             uint8_t* out, size_t dklen) {
    if (N < 2 || (N & (N - 1)) != 0) return -1;   /* must be a power of two */
    if (r < 1 || p < 1) return -1;
    if (r > 256 || p > 16) return -1;              /* slice sanity bound */
    if (dklen == 0 || dklen > 1024) return -1;
    size_t blockSize = (size_t)128 * r;
    uint8_t* b = malloc(blockSize * p);
    if (!b) return -1;
    pbkdf2_sha256(password, pwlen, salt, saltlen, 1, b, blockSize * p);
    for (uint32_t i = 0; i < p; i++) {
        if (romix(b + (size_t)i * blockSize, r, N) != 0) {
            free(b);
            return -1;
        }
    }
    pbkdf2_sha256(password, pwlen, b, blockSize * p, 1, out, dklen);
    /* scrub the working buffer before it dies */
    memset(b, 0, blockSize * p);
    free(b);
    return 0;
}
