/* Math.cbrt — ported from V8's fdlibm-derived cbrt (the exact code
 * shipped in the node binary that pins this runtime's corpus; V8
 * 13.6, deps/v8/src/base/ieee754.cc), because the system libcbrt is
 * ULP-variable across libms — glibc returns 3.0000000000000004 for
 * cbrt(27) where musl/darwin/V8 return exact 3.0 — and node's
 * byte-exact output is corpus-pinned, so the runtime ships the same
 * scalar node itself runs. Fuzz-verified: 20k-value print-parity.
 *
 * The method (per the original header): a bit-trick 5-bit seed
 * (exponent/3 + bias constants B1/B2), a degree-4 polynomial
 * refinement to 23 bits, a round-away masking step, one Newton
 * iteration to 53 bits with error < 0.667 ulps.
 *
 * The original is adapted from fdlibm (http://www.netlib.org/fdlibm):
 * ====================================================
 * Copyright (C) 1993 by Sun Microsystems, Inc. All rights reserved.
 * Developed at SunSoft, a Sun Microsystems, Inc. business.
 * Permission to use, copy, modify, and distribute this
 * software is freely granted, provided that this notice
 * is preserved.
 * ====================================================
 * and modified significantly by Google Inc. (Copyright 2016 the V8
 * project authors; BSD-style license per V8's LICENSE file).
 * Ported to C11 for Mikro; behavior preserved bit-for-bit.
 */

#include <stdint.h>
#include <string.h>

typedef union {
    double d;
    uint64_t u;
} Dbits;

double mikro_cbrt(double x) {
    /* B1 = (1023-1023/3-0.03306235651)*2**20,
     * B2 = (1023-1023/3-54/3-0.03306235651)*2**20 */
    static const uint32_t
        B1 = 715094163,
        B2 = 696219795;

    /* |1/cbrt(x) - p(x)| < 2**-23.5 (~[-7.93e-8, 7.929e-8]) */
    static const double
        P0 = 1.87595182427177009643,  /* 0x3FFE03E6, 0x0F61E692 */
        P1 = -1.88497979543377169875,  /* 0xBFFE28E0, 0x92F02420 */
        P2 = 1.621429720105354466140,   /* 0x3FF9F160, 0x4A49D6C2 */
        P3 = -0.758397934778766047437, /* 0xBFE844CB, 0xBEE751D9 */
        P4 = 0.145996192886612446982;  /* 0x3FC2B000, 0xD4E4EDD7 */

    Dbits xb;
    xb.d = x;
    uint32_t hx = (uint32_t)(xb.u >> 32);
    uint32_t low = (uint32_t)xb.u;
    uint32_t sign = hx & 0x80000000u; /* sign = sign(x) */
    hx ^= sign;
    if (hx >= 0x7FF00000u) return x + x; /* cbrt(NaN, inf) is itself */

    double r, s, t = 0.0, w;

    /* Rough cbrt to 5 bits:
     * cbrt(2^e*(1+m)) ~= 2^(e/3)*(1+(e%3+m)/3)
     * with integer division of the biased exponent bits, minus the
     * 0.03306235651 bias baked into B1/B2. */
    if (hx < 0x00100000u) {             /* zero or subnormal? */
        if ((hx | low) == 0u) return x; /* cbrt(0) is itself */
        Dbits tb;
        tb.u = (uint64_t)0x43500000u << 32; /* t = 2^54 */
        t = tb.d * x;                       /* scale up to normal */
        tb.d = t;                            /* re-read the scaled bits */
        uint32_t high = (uint32_t)(tb.u >> 32);
        tb.u = ((uint64_t)(sign | ((high & 0x7FFFFFFFu) / 3u + B2))) << 32;
        t = tb.d;
    } else {
        Dbits tb;
        tb.u = ((uint64_t)(sign | (hx / 3u + B1))) << 32;
        t = tb.d;
    }

    /* New cbrt to 23 bits:
     * cbrt(x) = t*cbrt(x/t^3) ~= t*P(t^3/x)
     * where P(r) approximates 1/cbrt(r) to 2^-23.5 for |r-1| < 1/10;
     * the 5-bit seed put t within 1/32 of the root. */
    r = (t * t) * (t / x);
    t = t * ((P0 + r * (P1 + r * P2)) + ((r * r) * r) * (P3 + r * P4));

    /* Round t away from zero to 23 bits (the Newton step below needs
     * the rounded seed's error bound: ~2 23-bit ulps) */
    Dbits tb2;
    tb2.d = t;
    tb2.u = (tb2.u + 0x80000000ULL) & 0xFFFFFFFFC0000000ULL;
    t = tb2.d;

    /* one Newton step to 53 bits, error < 0.667 ulps */
    s = t * t;             /* t*t is exact */
    r = x / s;             /* error <= 0.5 ulps; |r| < |t| */
    w = t + t;             /* t+t is exact */
    r = (r - t) / (w + r); /* r-t exact; w+r ~= 3*t */
    t = t + t * r;         /* error <= 0.5 + 0.5/3 + epsilon */

    return t;
}
