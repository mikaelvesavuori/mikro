/*
 * AES-256 (FIPS-197) + GHASH (SP 800-38D) + the GCM (NIST SP 800-38D)
 * one-shot modes the mikroauth token vault needs. The S-box is derived at
 * first use from GF(2^8) arithmetic — no transcribed tables anywhere.
 * No external dependencies; key material is caller-owned.
 */
#ifndef MIKRO_AES_H
#define MIKRO_AES_H
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t rk[60]; /* round keys: 14 rounds + 1 initial = 60 words */
} MAes256;

void m_aes256_setkey(MAes256* aes, const uint8_t key[32]);
void m_aes256_encrypt_block(const MAes256* aes, const uint8_t in[16], uint8_t out[16]);

/* GHASH over (possibly empty) AAD, ciphertext, and the length block —
 * the exact authentication function of GCM. All lengths handled inside. */
void m_ghash(const uint8_t H[16], const uint8_t* data, size_t len, uint8_t out[16]);

/* GCM helpers. The IV is any length >= 1 (Node-true): the 96-bit IV
 * takes the direct J0 = IV || 0_32 || 1 path; any other length derives
 * J0 by GHASH per SP 800-38D §7.1. */
void m_gcm_derive_h(MAes256* aes, uint8_t H[16]);
void m_gcm_j0(const uint8_t H[16], const uint8_t* iv, size_t ivlen, uint8_t J0[16]);
void m_gcm_inc32(uint8_t ctr[16]);

/* GHASH(AAD || ct || lenblock) ^ AES_K(J0) — the GCM tag. The AAD may
 * be absent (NULL / aadLen == 0): the length block then carries 0,
 * which is exactly the no-AAD tag. */
void m_gcm_tag(MAes256* aes, const uint8_t H[16], const uint8_t J0[16],
               const uint8_t* aad, size_t aadLen,
               const uint8_t* ct, size_t ctLen, uint8_t tag[16]);

/* one-shot aead for the engine's cipher objects */
int m_gcm_seal(const uint8_t key[32], const uint8_t* iv, size_t ivlen,
               const uint8_t* plaintext, size_t len,
               uint8_t* out_ct, uint8_t tag[16]);
int m_gcm_open(const uint8_t key[32], const uint8_t* iv, size_t ivlen,
               const uint8_t* ciphertext, size_t len,
               const uint8_t tag[16], uint8_t* out_pt);

#endif
