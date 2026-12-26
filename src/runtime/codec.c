#include "codec.h"
#include <string.h>

size_t b64_encode_len(size_t len) { return 4 * ((len + 2) / 3) + 1; }
size_t b64_decode_maxlen(size_t len) { return (len / 4) * 3 + 3; }

void b64_encode(const uint8_t* bytes, size_t len, int url_safe, char* out) {
    static const char* alphaStd = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static const char* alphaUrl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char* A = url_safe ? alphaUrl : alphaStd;
    size_t o = 0, i = 0;
    while (i + 3 <= len) {
        uint32_t n = ((uint32_t)bytes[i] << 16) | ((uint32_t)bytes[i + 1] << 8) | bytes[i + 2];
        out[o++] = A[(n >> 18) & 63];
        out[o++] = A[(n >> 12) & 63];
        out[o++] = A[(n >> 6) & 63];
        out[o++] = A[n & 63];
        i += 3;
    }
    if (i < len) {
        int have2 = (i + 1 < len);
        uint32_t n = (uint32_t)bytes[i] << 16;
        if (have2) n |= (uint32_t)bytes[i + 1] << 8;
        out[o++] = A[(n >> 18) & 63];
        out[o++] = A[(n >> 12) & 63];
        if (have2) {
            out[o++] = A[(n >> 6) & 63];
            if (!url_safe) out[o++] = '=';
        } else if (!url_safe) {
            out[o++] = '=';
            out[o++] = '=';
        }
    }
    out[o] = '\0';
}

static int b64_rev(int c, int url_safe) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (!url_safe) {
        if (c == '+') return 62;
        if (c == '/') return 63;
    } else {
        if (c == '-') return 62;
        if (c == '_') return 63;
    }
    return -1;
}

size_t b64_decode(const char* in, size_t len, int url_safe, uint8_t* out) {
    uint32_t acc = 0;
    int nbits = 0;
    size_t o = 0, i = 0;
    while (i < len) {
        int c = (unsigned char)in[i++];
        if (c == '=' || c == '\0') continue; /* padding is meaningless */
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue; /* Node ignores ws */
        int v = b64_rev(c, url_safe);
        if (url_safe && v < 0) v = b64_rev(c, 0); /* be liberal */
        if (!url_safe && v < 0) v = b64_rev(c, 1);
        if (v < 0) continue; /* Node ignores out-of-alphabet chars */
        acc = (acc << 6) | (uint32_t)v;
        nbits += 6;
        if (nbits >= 8) {
            nbits -= 8;
            out[o++] = (uint8_t)((acc >> nbits) & 0xff);
        }
    }
    return o;
}

void hex_encode(const uint8_t* bytes, size_t len, char* out) {
    static const char* hex = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[2 * i] = hex[bytes[i] >> 4];
        out[2 * i + 1] = hex[bytes[i] & 0x0f];
    }
    out[2 * len] = '\0';
}

static int hex_val(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int hex_decode(const char* in, size_t len, uint8_t* out) {
    if (len % 2 != 0) return -1;
    for (size_t i = 0; i < len; i += 2) {
        int hi = hex_val((unsigned char)in[i]);
        int lo = hex_val((unsigned char)in[i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i / 2] = (uint8_t)((hi << 4) | lo);
    }
    return (int)(len / 2);
}
