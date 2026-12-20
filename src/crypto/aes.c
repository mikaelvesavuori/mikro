#include "aes.h"
#include "common.h"
#include <string.h>

/* ───────────────────── GF(2^8) machinery ───────────────────── */
/* GF inverse via log/exp tables (built once, from generator 3) */
static uint8_t gf_log[256], gf_exp[512];
static int gf_ready = 0;
static void gf_init(void) {
    if (gf_ready) return;
    uint16_t x = 1;
    for (int i = 0; i < 255; i++) {
        gf_exp[i] = (uint8_t)x;
        gf_log[x] = (uint8_t)i;
        /* multiply by 3 (a primitive element): x*3 = x*2 ^ x */
        uint16_t x2 = (uint16_t)(x << 1);
        if (x2 & 0x100) x2 ^= 0x11b;
        x = (uint16_t)(x2 ^ x);
    }
    for (int i = 255; i < 512; i++) gf_exp[i] = gf_exp[i - 255];
    gf_ready = 1;
}
static uint8_t gf_inv(uint8_t a) {
    if (a == 0) return 0;
    gf_init();
    return gf_exp[255 - gf_log[a]];
}

/* the S-box: affine(0x63, inverse); computed once */
static uint8_t sbox[256], inv_sbox[256];
static int sbox_ready = 0;
static void sbox_init(void) {
    if (sbox_ready) return;
    for (int i = 0; i < 256; i++) {
        uint8_t b = gf_inv((uint8_t)i);
        uint8_t s = (uint8_t)(b ^ ((b << 1) | (b >> 7)) ^ ((b << 2) | (b >> 6)) ^
                              ((b << 3) | (b >> 5)) ^ ((b << 4) | (b >> 4)) ^ 0x63);
        sbox[i] = s;
    }
    for (int i = 0; i < 256; i++) inv_sbox[sbox[i]] = (uint8_t)i;
    sbox_ready = 1;
}

static uint8_t xtime(uint8_t a) { return (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1b : 0)); }

/* ───────────────────── AES-256 ───────────────────── */
#define AES256_NR 14

static void bytes_to_words(const uint8_t in[32], uint32_t w[8]) {
    for (int i = 0; i < 8; i++)
        w[i] = ((uint32_t)in[4 * i] << 24) | ((uint32_t)in[4 * i + 1] << 16) |
               ((uint32_t)in[4 * i + 2] << 8) | (uint32_t)in[4 * i + 3];
}
/* RotWord: rotate the word's bytes left by one (byte 0 -> byte 3) */
static uint32_t rot_word(uint32_t w) {
    return ((w << 8) | (w >> 24)) & 0xffffffffu;
}
/* SubWord: apply the S-box to each byte of the word */
static uint32_t sub_word(uint32_t w) {
    return ((uint32_t)sbox[(w >> 24) & 0xff] << 24) |
           ((uint32_t)sbox[(w >> 16) & 0xff] << 16) |
           ((uint32_t)sbox[(w >> 8) & 0xff] << 8) |
           ((uint32_t)sbox[w & 0xff]);
}

static const uint32_t rcon[7] = {0x01000000, 0x02000000, 0x04000000, 0x08000000,
                                 0x10000000, 0x20000000, 0x40000000};

void m_aes256_setkey(MAes256* aes, const uint8_t key[32]) {
    sbox_init();
    bytes_to_words(key, aes->rk);
    for (int i = 8; i < 60; i++) {
        uint32_t t = aes->rk[i - 1];
        if (i % 8 == 0) {
            t = sub_word(rot_word(t)) ^ rcon[i / 8 - 1];
        } else if (i % 8 == 4) {
            t = sub_word(t);
        }
        aes->rk[i] = aes->rk[i - 8] ^ t;
    }
}

/* state as 16 individual bytes; column-major: s[r + 4*c] = in[r + 4*c] */
static void sub_bytes(uint8_t s[16]) {
    for (int i = 0; i < 16; i++) s[i] = sbox[s[i]];
}
static void shift_rows(uint8_t s[16]) {
    uint8_t t[16];
    memcpy(t, s, 16);
    /* row r shifts left by r (column-major: s[r + 4c] = t[r + 4((c + r) & 3)]) */
    for (int r = 1; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            s[r + 4 * c] = t[r + 4 * ((c + r) & 3)];
        }
    }
}
static void mix_columns(uint8_t s[16]) {
    for (int c = 0; c < 4; c++) {
        uint8_t a0 = s[4 * c], a1 = s[4 * c + 1], a2 = s[4 * c + 2], a3 = s[4 * c + 3];
        uint8_t t = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
        uint8_t u = a0;
        s[4 * c] ^= (uint8_t)(t ^ xtime((uint8_t)(a0 ^ a1)));
        s[4 * c + 1] ^= (uint8_t)(t ^ xtime((uint8_t)(a1 ^ a2)));
        s[4 * c + 2] ^= (uint8_t)(t ^ xtime((uint8_t)(a2 ^ a3)));
        s[4 * c + 3] ^= (uint8_t)(t ^ xtime((uint8_t)(a3 ^ u)));
    }
}
static void add_round_key(uint8_t s[16], const uint32_t* rk, int round) {
    for (int c = 0; c < 4; c++) {
        uint32_t w = rk[round * 4 + c];
        s[4 * c] ^= (uint8_t)(w >> 24);
        s[4 * c + 1] ^= (uint8_t)(w >> 16);
        s[4 * c + 2] ^= (uint8_t)(w >> 8);
        s[4 * c + 3] ^= (uint8_t)(w);
    }
}

void m_aes256_encrypt_block(const MAes256* aes, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    memcpy(s, in, 16);
    add_round_key(s, aes->rk, 0);
    for (int r = 1; r < AES256_NR; r++) {
        sub_bytes(s);
        shift_rows(s);
        mix_columns(s);
        add_round_key(s, aes->rk, r);
    }
    /* final round: no MixColumns */
    sub_bytes(s);
    shift_rows(s);
    add_round_key(s, aes->rk, AES256_NR);
    memcpy(out, s, 16);
}

/* ───────────────────── GHASH (GF 2^128) ─────────────────────
 * bit-by-bit multiplication, MSB first, reduction polynomial x^128+x^7+x^2+x+1 */
static void ghash_mul(const uint8_t X[16], const uint8_t Y[16], uint8_t out[16]) {
    uint8_t Z[16] = {0};
    uint8_t V[16];
    memcpy(V, Y, 16);
    for (int i = 0; i < 128; i++) {
        if ((X[i / 8] >> (7 - (i % 8))) & 1) {
            for (int j = 0; j < 16; j++) Z[j] ^= V[j];
        }
        uint8_t lsb = V[15] & 1;
        for (int j = 15; j > 0; j--) V[j] = (uint8_t)((V[j] >> 1) | (V[j - 1] << 7));
        V[0] >>= 1;
        if (lsb) V[0] ^= 0xe1; /* R = 11100001 */
    }
    memcpy(out, Z, 16);
}

void m_ghash(const uint8_t H[16], const uint8_t* data, size_t len, uint8_t out[16]) {
    uint8_t Y[16] = {0};
    uint8_t block[16];
    size_t i = 0;
    while (i + 16 <= len) {
        for (int j = 0; j < 16; j++) block[j] = (uint8_t)(Y[j] ^ data[i + j]);
        ghash_mul(block, H, Y);
        i += 16;
    }
    if (i < len) {
        memset(block, 0, 16);
        memcpy(block, data + i, len - i);
        for (int j = 0; j < 16; j++) block[j] = (uint8_t)(Y[j] ^ block[j]);
        ghash_mul(block, H, Y);
    }
    memcpy(out, Y, 16);
}

/* ───────────────────── GCM construction ───────────────────── */
void m_gcm_derive_h(MAes256* aes, uint8_t H[16]) {
    uint8_t zero[16] = {0};
    m_aes256_encrypt_block(aes, zero, H);
}
void m_gcm_j0(const uint8_t H[16], const uint8_t* iv, size_t ivlen, uint8_t J0[16]) {
    if (ivlen == 12) {
        memcpy(J0, iv, 12);
        J0[12] = 0; J0[13] = 0; J0[14] = 0; J0[15] = 1;
        return;
    }
    /* SP 800-38D §7.1: for any other IV length,
     * J0 = GHASH_H(IV || 0^s || [len(IV)]_64)
     * where s pads the IV up to a 128-bit boundary and [len(IV)]_64 is
     * the 64-bit big-endian bit length of the IV. */
    if (ivlen > (SIZE_MAX - 31))
        m_fatal("iv length overflow");
    size_t pad = (ivlen + 15) & ~(size_t)15;
    size_t total = pad + 16;
    uint8_t* in = malloc(total);
    if (!in) m_fatal("out of memory");
    memset(in, 0, total);
    memcpy(in, iv, ivlen);
    uint64_t bitlen = (uint64_t)ivlen * 8;
    for (int j = 0; j < 8; j++)
        in[pad + 8 + j] = (uint8_t)((bitlen >> (56 - 8 * j)) & 0xff);
    m_ghash(H, in, total, J0);
    free(in);
}
void m_gcm_inc32(uint8_t ctr[16]) {
    for (int i = 15; i >= 12; i--) {
        ctr[i] = (uint8_t)(ctr[i] + 1);
        if (ctr[i] != 0) break;
    }
}

/* GHASH of AAD(absent when NULL) || ct || the length block, then
 * tag = Y ^ AES_K(J0) */
void m_gcm_tag(MAes256* aes, const uint8_t H[16], const uint8_t J0[16],
               const uint8_t* aad, size_t aadLen,
               const uint8_t* ct, size_t ctLen, uint8_t tag[16]) {
    uint8_t Y[16] = {0};
    uint8_t block[16];
    size_t i = 0;
    while (i + 16 <= aadLen) {
        for (int j = 0; j < 16; j++) block[j] = (uint8_t)(Y[j] ^ aad[i + j]);
        ghash_mul(block, H, Y);
        i += 16;
    }
    if (i < aadLen) {
        memset(block, 0, 16);
        memcpy(block, aad + i, aadLen - i);
        for (int j = 0; j < 16; j++) block[j] = (uint8_t)(Y[j] ^ block[j]);
        ghash_mul(block, H, Y);
    }
    i = 0;
    while (i + 16 <= ctLen) {
        for (int j = 0; j < 16; j++) block[j] = (uint8_t)(Y[j] ^ ct[i + j]);
        ghash_mul(block, H, Y);
        i += 16;
    }
    if (i < ctLen) {
        memset(block, 0, 16);
        memcpy(block, ct + i, ctLen - i);
        for (int j = 0; j < 16; j++) block[j] = (uint8_t)(Y[j] ^ block[j]);
        ghash_mul(block, H, Y);
    }
    /* length block: [len(AAD)*8 | len(ct)*8] as two 8-byte big-endian */
    memset(block, 0, 16);
    uint64_t aBits = (uint64_t)aadLen * 8;
    uint64_t cBits = (uint64_t)ctLen * 8;
    for (int j = 0; j < 8; j++) {
        block[j] = (uint8_t)((aBits >> (56 - 8 * j)) & 0xff);
        block[8 + j] = (uint8_t)((cBits >> (56 - 8 * j)) & 0xff);
    }
    for (int j = 0; j < 16; j++) block[j] = (uint8_t)(Y[j] ^ block[j]);
    ghash_mul(block, H, Y);
    uint8_t ej0[16];
    m_aes256_encrypt_block(aes, J0, ej0);
    for (int j = 0; j < 16; j++) tag[j] = (uint8_t)(Y[j] ^ ej0[j]);
}

int m_gcm_seal(const uint8_t key[32], const uint8_t* iv, size_t ivlen,
               const uint8_t* plaintext, size_t len,
               uint8_t* out_ct, uint8_t tag[16]) {
    MAes256 aes;
    m_aes256_setkey(&aes, key);
    uint8_t H[16], J0[16], ctr[16], ks[16];
    m_gcm_derive_h(&aes, H);
    m_gcm_j0(H, iv, ivlen, J0);
    memcpy(ctr, J0, 16);
    m_gcm_inc32(ctr);
    size_t i = 0;
    while (i + 16 <= len) {
        m_aes256_encrypt_block(&aes, ctr, ks);
        for (int j = 0; j < 16; j++) out_ct[i + j] = (uint8_t)(plaintext[i + j] ^ ks[j]);
        m_gcm_inc32(ctr);
        i += 16;
    }
    if (i < len) {
        size_t rem = len - i;
        m_aes256_encrypt_block(&aes, ctr, ks);
        for (size_t j = 0; j < rem; j++) out_ct[i + j] = (uint8_t)(plaintext[i + j] ^ ks[j]);
    }
    m_gcm_tag(&aes, H, J0, NULL, 0, out_ct, len, tag);
    return 0;
}

int m_gcm_open(const uint8_t key[32], const uint8_t* iv, size_t ivlen,
               const uint8_t* ciphertext, size_t len,
               const uint8_t tag[16], uint8_t* out_pt) {
    MAes256 aes;
    m_aes256_setkey(&aes, key);
    uint8_t H[16], J0[16], ctr[16], ks[16];
    m_gcm_derive_h(&aes, H);
    m_gcm_j0(H, iv, ivlen, J0);
    memcpy(ctr, J0, 16);
    m_gcm_inc32(ctr);
    /* verify first — no plaintext leaves before the tag checks out */
    uint8_t computed[16];
    m_gcm_tag(&aes, H, J0, NULL, 0, ciphertext, len, computed);
    uint8_t diff = 0;
    for (int j = 0; j < 16; j++) diff |= (uint8_t)(computed[j] ^ tag[j]);
    if (diff != 0) return -1;
    size_t i = 0;
    while (i + 16 <= len) {
        m_aes256_encrypt_block(&aes, ctr, ks);
        for (int j = 0; j < 16; j++) out_pt[i + j] = (uint8_t)(ciphertext[i + j] ^ ks[j]);
        m_gcm_inc32(ctr);
        i += 16;
    }
    if (i < len) {
        size_t rem = len - i;
        m_aes256_encrypt_block(&aes, ctr, ks);
        for (size_t j = 0; j < rem; j++) out_pt[i + j] = (uint8_t)(ciphertext[i + j] ^ ks[j]);
    }
    return 0;
}
