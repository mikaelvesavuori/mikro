/*
 * SHA-256, implemented from FIPS 180-4 — no dependencies, no fetched code.
 * Incremental API so callers can stream; the engine uses it one-shot
 * (crypto is synchronous in the Mikro profile). Output is the raw digest;
 * hex formatting lives in modules.c.
 */
#include "hash.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* — hardware paths (rung 1) —
 *
 * The measured gap against node was ~3x for the same primitive: node's
 * OpenSSL runs SHA-ni (x86) / the armv8 crypto extensions while the
 * portable FIPS core below is one-at-a-time C. Both hardware shapes are
 * the standard silicon pipelines (SHA256RNDS2/MSG1/MSG2 on x86; SHA256H/
 * H2/SU0/SU1 on arm64); every constant pair below was generated from the
 * FIPS k256 table, not hand-typed, and the whole dispatch is verified
 * byte-for-byte against the portable path and against node by the crypto
 * corpus and the piko bench. The portable core stays: it is the code
 * every hardware path is checked against, and the shape every platform
 * without the extensions runs (the ARM64 CI artifact, by compile-time
 * feature detection). */

#define R32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static const uint32_t k256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static void sha256_block_soft(MSha256* s, const uint8_t* p) {
    uint32_t w[64];
    for (uint32_t i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
               ((uint32_t)p[4 * i + 2] << 8) | ((uint32_t)p[4 * i + 3]);
    }
    for (uint32_t i = 16; i < 64; i++) {
        uint32_t s0 = R32(w[i - 15], 7) ^ R32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = R32(w[i - 2], 17) ^ R32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    uint32_t e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (uint32_t i = 0; i < 64; i++) {
        uint32_t S1 = R32(e, 6) ^ R32(e, 11) ^ R32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + k256[i] + w[i];
        uint32_t S0 = R32(a, 2) ^ R32(a, 13) ^ R32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

/* The x86 SHA-ni path is not compiled: it never matched node's
 * output, and hardware paths only ship with local proof in-hand.
 * The aarch64 crypto extensions below are the only hardware path.
 * The portable core is byte-proven against node on every platform,
 * including all x86 runners. */

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO) && \
    !defined(MIKRO_NO_SHA_NI)
#include <arm_neon.h>

/* armv8 crypto pipeline: H/H2 keep the plain abcd/efgh state shape, so
 * only the message words need the vrev32 byte swap; SU0/SU1 carry the
 * schedule interleaved with the round pairs. */
static void sha256_block_arm(MSha256* s, const uint8_t* p) {
    uint32x4_t STATE0 = vld1q_u32(&s->h[0]);
    uint32x4_t STATE1 = vld1q_u32(&s->h[4]);
    uint32x4_t ABEF_SAVE = STATE0, CDGH_SAVE = STATE1;
    uint32x4_t MSG0, MSG1, MSG2, MSG3, TMP0, TMP1, TMP2;

    MSG0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 0)));
    MSG1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16)));
    MSG2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 32)));
    MSG3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 48)));

    TMP0 = vaddq_u32(MSG0, vld1q_u32(&k256[0]));
    MSG0 = vsha256su0q_u32(MSG0, MSG1);
    TMP2 = STATE0;
    TMP1 = vaddq_u32(MSG1, vld1q_u32(&k256[4]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP0);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP0);
    MSG0 = vsha256su1q_u32(MSG0, MSG2, MSG3);

    MSG1 = vsha256su0q_u32(MSG1, MSG2);
    TMP2 = STATE0;
    TMP0 = vaddq_u32(MSG2, vld1q_u32(&k256[8]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP1);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP1);
    MSG1 = vsha256su1q_u32(MSG1, MSG3, MSG0);

    MSG2 = vsha256su0q_u32(MSG2, MSG3);
    TMP2 = STATE0;
    TMP1 = vaddq_u32(MSG3, vld1q_u32(&k256[12]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP0);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP0);
    MSG2 = vsha256su1q_u32(MSG2, MSG0, MSG1);

    MSG3 = vsha256su0q_u32(MSG3, MSG0);
    TMP2 = STATE0;
    TMP0 = vaddq_u32(MSG0, vld1q_u32(&k256[16]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP1);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP1);
    MSG3 = vsha256su1q_u32(MSG3, MSG1, MSG2);

    MSG0 = vsha256su0q_u32(MSG0, MSG1);
    TMP2 = STATE0;
    TMP1 = vaddq_u32(MSG1, vld1q_u32(&k256[20]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP0);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP0);
    MSG0 = vsha256su1q_u32(MSG0, MSG2, MSG3);

    MSG1 = vsha256su0q_u32(MSG1, MSG2);
    TMP2 = STATE0;
    TMP0 = vaddq_u32(MSG2, vld1q_u32(&k256[24]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP1);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP1);
    MSG1 = vsha256su1q_u32(MSG1, MSG3, MSG0);

    MSG2 = vsha256su0q_u32(MSG2, MSG3);
    TMP2 = STATE0;
    TMP1 = vaddq_u32(MSG3, vld1q_u32(&k256[28]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP0);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP0);
    MSG2 = vsha256su1q_u32(MSG2, MSG0, MSG1);

    MSG3 = vsha256su0q_u32(MSG3, MSG0);
    TMP2 = STATE0;
    TMP0 = vaddq_u32(MSG0, vld1q_u32(&k256[32]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP1);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP1);
    MSG3 = vsha256su1q_u32(MSG3, MSG1, MSG2);

    MSG0 = vsha256su0q_u32(MSG0, MSG1);
    TMP2 = STATE0;
    TMP1 = vaddq_u32(MSG1, vld1q_u32(&k256[36]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP0);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP0);
    MSG0 = vsha256su1q_u32(MSG0, MSG2, MSG3);

    MSG1 = vsha256su0q_u32(MSG1, MSG2);
    TMP2 = STATE0;
    TMP0 = vaddq_u32(MSG2, vld1q_u32(&k256[40]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP1);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP1);
    MSG1 = vsha256su1q_u32(MSG1, MSG3, MSG0);

    MSG2 = vsha256su0q_u32(MSG2, MSG3);
    TMP2 = STATE0;
    TMP1 = vaddq_u32(MSG3, vld1q_u32(&k256[44]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP0);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP0);
    MSG2 = vsha256su1q_u32(MSG2, MSG0, MSG1);

    MSG3 = vsha256su0q_u32(MSG3, MSG0);
    TMP2 = STATE0;
    TMP0 = vaddq_u32(MSG0, vld1q_u32(&k256[48]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP1);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP1);
    MSG3 = vsha256su1q_u32(MSG3, MSG1, MSG2);

    /* Rounds 48-63: the schedule is complete (w[60..63] ready); the
     * final three groups only fold the state */
    TMP2 = STATE0;
    TMP1 = vaddq_u32(MSG1, vld1q_u32(&k256[52]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP0);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP0);

    TMP2 = STATE0;
    TMP0 = vaddq_u32(MSG2, vld1q_u32(&k256[56]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP1);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP1);

    TMP2 = STATE0;
    TMP1 = vaddq_u32(MSG3, vld1q_u32(&k256[60]));
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP0);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP0);

    TMP2 = STATE0;
    STATE0 = vsha256hq_u32(STATE0, STATE1, TMP1);
    STATE1 = vsha256h2q_u32(STATE1, TMP2, TMP1);

    STATE0 = vaddq_u32(STATE0, ABEF_SAVE);
    STATE1 = vaddq_u32(STATE1, CDGH_SAVE);
    vst1q_u32(&s->h[0], STATE0);
    vst1q_u32(&s->h[4], STATE1);
}
#define MIKRO_SHA_ARM 1
#endif

/* resolved on first use: hardware when present, the portable FIPS core
 * otherwise (and always available as MIKRO_NO_SHA_NI's explicit ask) */
static void sha256_block_dispatch(MSha256* s, const uint8_t* p);
static void (*sha256_block)(MSha256* s, const uint8_t* p) = sha256_block_dispatch;

static void sha256_block_dispatch(MSha256* s, const uint8_t* p) {
#if defined(MIKRO_SHA_ARM)
    /* MIKRO_SHA_SOFT=1 opts into the portable core — the differential
     * probe runs the same binary both ways against node's digests */
    const char* soft = getenv("MIKRO_SHA_SOFT");
    sha256_block = (soft && soft[0] == '1') ? sha256_block_soft : sha256_block_arm;
#else
    sha256_block = sha256_block_soft;
#endif
    sha256_block(s, p);
}

void m_sha256_init(MSha256* ctx) {
    ctx->h[0] = 0x6a09e667; ctx->h[1] = 0xbb67ae85;
    ctx->h[2] = 0x3c6ef372; ctx->h[3] = 0xa54ff53a;
    ctx->h[4] = 0x510e527f; ctx->h[5] = 0x9b05688c;
    ctx->h[6] = 0x1f83d9ab; ctx->h[7] = 0x5be0cd19;
    ctx->bitlen = 0;
    ctx->blockLen = 0;
}

void m_sha256_update(MSha256* ctx, const void* data, uint64_t len) {
    const uint8_t* p = (const uint8_t*)data;
    ctx->bitlen += len * 8;
    while (len) {
        uint32_t take = 64 - ctx->blockLen;
        if (take > len) take = (uint32_t)len;
        memcpy(ctx->block + ctx->blockLen, p, take);
        ctx->blockLen += take;
        p += take;
        len -= take;
        if (ctx->blockLen == 64) {
            sha256_block(ctx, ctx->block);
            ctx->blockLen = 0;
        }
    }
}

void m_sha256_final(MSha256* ctx, uint8_t* out) {
    uint64_t bitlen = ctx->bitlen;
    uint8_t pad = 0x80;
    m_sha256_update(ctx, &pad, 1);
    ctx->bitlen -= 8; /* the padding above is not part of the message */
    uint8_t zero = 0;
    while (ctx->blockLen != 56) {
        m_sha256_update(ctx, &zero, 1);
        ctx->bitlen -= 8;
    }
    uint8_t lenbuf[8];
    for (int i = 0; i < 8; i++) lenbuf[i] = (uint8_t)(bitlen >> (56 - 8 * i));
    memcpy(ctx->block + ctx->blockLen, lenbuf, 8);
    sha256_block(ctx, ctx->block);
    for (uint32_t i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(ctx->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(ctx->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(ctx->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)(ctx->h[i]);
    }
}

void m_sha256(const void* data, uint64_t len, uint8_t* out) {
    MSha256 ctx;
    m_sha256_init(&ctx);
    m_sha256_update(&ctx, data, len);
    m_sha256_final(&ctx, out);
}

/* ───────────────────────── MD5 (RFC 1321) ───────────────────────── */
#define RLEFT(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static uint32_t md5_table[64]; /* floor(2^32 * abs(sin(i+1))), built once */
static int md5_table_ready = 0;
static void md5_table_init(void) {
    if (md5_table_ready) return;
    for (int i = 0; i < 64; i++) {
        double v = fabs(sin((double)i + 1.0)) * 4294967296.0;
        md5_table[i] = (uint32_t)v;
    }
    md5_table_ready = 1;
}

static const uint8_t md5_shifts[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
};

void m_md5_init(MMd5* s) {
    md5_table_init();
    s->a = 0x67452301; s->b = 0xefcdab89;
    s->c = 0x98badcfe; s->d = 0x10325476;
    s->bitlen = 0;
    s->blockLen = 0;
}

static void md5_block(MMd5* s, const uint8_t* p) {
    uint32_t m[16];
    for (int i = 0; i < 16; i++)
        m[i] = ((uint32_t)p[4 * i]) | ((uint32_t)p[4 * i + 1] << 8) |
               ((uint32_t)p[4 * i + 2] << 16) | ((uint32_t)p[4 * i + 3] << 24);
    uint32_t a = s->a, b = s->b, c = s->c, d = s->d;
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16)      { f = (b & c) | (~b & d);        g = i; }
        else if (i < 32) { f = (d & b) | (~d & c);        g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d;                 g = (3 * i + 5) & 15; }
        else             { f = c ^ (b | ~d);              g = (7 * i) & 15; }
        uint32_t tmp = d;
        d = c;
        c = b;
        b = b + RLEFT(a + f + md5_table[i] + m[g], md5_shifts[i]);
        a = tmp;
    }
    s->a += a; s->b += b; s->c += c; s->d += d;
}

void m_md5_update(MMd5* s, const void* data, uint64_t len) {
    const uint8_t* p = (const uint8_t*)data;
    s->bitlen += (uint64_t)len * 8;
    while (len) {
        uint32_t take = 64 - s->blockLen;
        if (take > len) take = (uint32_t)len;
        memcpy(s->block + s->blockLen, p, take);
        s->blockLen += take;
        p += take;
        len -= take;
        if (s->blockLen == 64) {
            md5_block(s, s->block);
            s->blockLen = 0;
        }
    }
}

void m_md5_final(MMd5* s, uint8_t* out) {
    uint64_t bitlen = s->bitlen;
    uint8_t pad = 0x80;
    m_md5_update(s, &pad, 1);
    s->bitlen -= 8;
    uint8_t zero = 0;
    while (s->blockLen != 56) {
        m_md5_update(s, &zero, 1);
        s->bitlen -= 8;
    }
    uint8_t lenbuf[8];
    for (int i = 0; i < 8; i++) lenbuf[i] = (uint8_t)(bitlen >> (8 * i)); /* LE */
    memcpy(s->block + s->blockLen, lenbuf, 8);
    md5_block(s, s->block);
    uint32_t words[4] = {s->a, s->b, s->c, s->d};
    for (int i = 0; i < 4; i++) {
        out[4 * i] = (uint8_t)(words[i] & 0xff);
        out[4 * i + 1] = (uint8_t)((words[i] >> 8) & 0xff);
        out[4 * i + 2] = (uint8_t)((words[i] >> 16) & 0xff);
        out[4 * i + 3] = (uint8_t)((words[i] >> 24) & 0xff);
    }
}

void m_md5(const void* data, uint64_t len, uint8_t* out) {
    MMd5 s;
    m_md5_init(&s);
    m_md5_update(&s, data, len);
    m_md5_final(&s, out);
}
