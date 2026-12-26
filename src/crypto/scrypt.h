/*
 * scrypt (RFC 7914) with PBKDF2-HMAC-SHA256 — the parameters Node's
 * scryptSync uses by default (N = 2^14, r = 8, p = 1). Used by the
 * mikroauth token vault (scryptSync(password, "mikroauth-salt", 32)).
 * No allocation beyond the caller-owned output; the ROMix working set
 * (N * 128r bytes = 16 MiB) is malloc'd and freed per call.
 */
#ifndef MIKRO_SCRYPT_H
#define MIKRO_SCRYPT_H
#include <stddef.h>
#include <stdint.h>

/* N must be a power of two > 1. r and p are byte-granular block sizes p >= 1.
 * dkLen <= 64 * r * 32 (PBKDF2 limit). Returns 0 on success, -1 on bad
 * parameters/allocation. */
int m_scrypt(const uint8_t* password, size_t pwlen,
             const uint8_t* salt, size_t saltlen,
             uint64_t N, uint32_t r, uint32_t p,
             uint8_t* out, size_t dklen);

#endif
