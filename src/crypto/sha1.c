/* FIPS 180-4 SHA-1 — compact, allocation-free. See sha1.h. */
#include "sha1.h"
#include <string.h>

#define ROTL32(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static uint32_t load_be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void store_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static void sha1_block(MSha1* ctx, const uint8_t* blk) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) w[i] = load_be32(blk + (size_t)i * 4);
    for (int i = 16; i < 80; i++)
        w[i] = ROTL32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = ctx->h[0], b = ctx->h[1], c = ctx->h[2],
             d = ctx->h[3], e = ctx->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5a827999; }
        else if (i < 40) { f = b ^ c ^ d;            k = 0x6ed9eba1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
        else             { f = b ^ c ^ d;            k = 0xca62c1d6; }
        uint32_t tmp = ROTL32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = ROTL32(b, 30); b = a; a = tmp;
    }
    ctx->h[0] += a; ctx->h[1] += b; ctx->h[2] += c; ctx->h[3] += d; ctx->h[4] += e;
}

void m_sha1_init(MSha1* ctx) {
    ctx->h[0] = 0x67452301; ctx->h[1] = 0xefcdab89; ctx->h[2] = 0x98badcfe;
    ctx->h[3] = 0x10325476; ctx->h[4] = 0xc3d2e1f0;
    ctx->bitlen = 0; ctx->blockLen = 0;
}

void m_sha1_update(MSha1* ctx, const void* data, uint64_t len) {
    const uint8_t* p = (const uint8_t*)data;
    ctx->bitlen += len * 8;
    if (ctx->blockLen > 0) {
        uint32_t need = 64 - ctx->blockLen;
        if (need > len) need = (uint32_t)len;
        memcpy(ctx->block + ctx->blockLen, p, need);
        ctx->blockLen += need; p += need; len -= need;
        if (ctx->blockLen == 64) { sha1_block(ctx, ctx->block); ctx->blockLen = 0; }
    }
    while (len >= 64) { sha1_block(ctx, p); p += 64; len -= 64; }
    if (len > 0) { memcpy(ctx->block, p, len); ctx->blockLen = (uint32_t)len; }
}

void m_sha1_final(MSha1* ctx, uint8_t* out) {
    ctx->block[ctx->blockLen++] = 0x80;
    if (ctx->blockLen > 56) {
        memset(ctx->block + ctx->blockLen, 0, 64 - ctx->blockLen);
        sha1_block(ctx, ctx->block);
        ctx->blockLen = 0;
    }
    memset(ctx->block + ctx->blockLen, 0, 56 - ctx->blockLen);
    store_be32(ctx->block + 56, (uint32_t)(ctx->bitlen >> 32));
    store_be32(ctx->block + 60, (uint32_t)ctx->bitlen);
    sha1_block(ctx, ctx->block);
    for (int i = 0; i < 5; i++) store_be32(out + (size_t)i * 4, ctx->h[i]);
}

void m_sha1(const void* data, uint64_t len, uint8_t* out) {
    MSha1 ctx;
    m_sha1_init(&ctx);
    m_sha1_update(&ctx, data, len);
    m_sha1_final(&ctx, out);
}
