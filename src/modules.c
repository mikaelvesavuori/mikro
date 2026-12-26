/*
 * node:* builtin module implementations — the exact measured surface, on
 * POSIX semantics. Single-threaded sync I/O throughout (the runtime's
 * natural mode); fs/promises functions settle their promises inline and
 * behave exactly like the sync variants. FileHandle is a plain object with
 * native methods (write / writeFile / sync / close) over a hidden `fd`
 * slot; Dirent likewise (name + isFile()/isDirectory()). No encodings
 * beyond utf8; every unsupported flag or digest spelling is a hard
 * RangeError at parse time — never a silent wrong answer.
 */
#if defined(__APPLE__)
/* Darwin's mkdtemp/getgrouplist live outside the strict POSIX subset
 * _POSIX_C_SOURCE gates; the _DARWIN_C_SOURCE full profile has them */
#define _DARWIN_C_SOURCE 1
#endif
#include "modules.h"
#include "hash.h"
#include "aes.h"
#include "scrypt.h"
#include "net.h"
#include "fetch.h"
#include "dns.h"
#include "codec.h"
#include "host.h"
#include "object.h"
#include "gc.h"
#include "gc.h"
#include "value.h"
#include "vm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <stdarg.h>
#include <math.h>

#define MIKRO_PATH_MAX 4095 /* engine's POSIX path bound; longer is a RangeError */

/* BSD d_type values — <dirent.h> with -std=c11 may hide the macros;
 * these match both macOS and Linux layouts */
#define MIKRO_DT_UNKNOWN 0
#define MIKRO_DT_DIR 4
#define MIKRO_DT_REG 8

/* — small helpers — */

static int str_is(const MString* s, const char* lit) {
    return s && m_string_eq_ascii((MString*)s, lit);
}

static MValue hidden_key(const char* s) {
    return m_ptr_value(m_string_new(s, (uint32_t)strlen(s)));
}

/* bytes of a string or Buffer argument */
/* a ring of borrowed byte views: string inputs encode to UTF-8 that
 * outlives the native call doing the crypto/fs work; the ring bounds
 * the oldest held scratch at 8 entries */
static char* sArgScratch[8];
static int sArgRot;
static char* data_scratch(const MString* s, uint64_t* len) {
    free(sArgScratch[sArgRot]);
    uint32_t n = 0;
    char* v = m_string_utf8((MString*)s, &n);
    sArgScratch[sArgRot] = v;
    sArgRot = (sArgRot + 1) % 8;
    *len = n;
    return v;
}

static void data_arg(VM* vm, MValue v, const uint8_t** bytes, uint64_t* len,
                     const char* what) {
    if (m_is_string(v)) {
        MString* s = m_as_string(v);
        *bytes = (const uint8_t*)data_scratch(s, len);
        return;
    }
    if (m_is_buffer(v)) {
        /* Buffer payloads live in byte-string mode: one byte per unit.
         * The ring packs the bytes out for POSIX — the string branch's
         * 8-entry bound holds both populations. */
        MBuffer* b = m_as_buffer(v);
        free(sArgScratch[sArgRot]);
        uint8_t* p = malloc(b->data->len ? b->data->len : 1);
        if (!p) m_fatal("out of memory");
        for (uint32_t i = 0; i < b->data->len; i++)
            p[i] = (uint8_t)b->data->units[i];
        sArgScratch[sArgRot] = (char*)p;
        sArgRot = (sArgRot + 1) % 8;
        *bytes = p;
        *len = b->data->len;
        return;
    }
    if (m_is_ta_source(v)) {
        uint32_t n32 = 0;
        uint8_t* p = m_bytes_of_ta(v, &n32);
        free(sArgScratch[sArgRot]);
        sArgScratch[sArgRot] = (char*)p;
        sArgRot = (sArgRot + 1) % 8;
        *bytes = p;
        *len = n32;
        return;
    }
    m_throw_named(vm, "TypeError", "%s must be a string, Buffer or TypedArray", what);
}

/* a borrowed, NUL-terminated copy of a string value. Engine strings are
 * not guaranteed NUL-terminated at `len` — and POSIX wants a C string. */
static char* path_copy(VM* vm, MString* s) {
    if (s->len > MIKRO_PATH_MAX)
        m_throw_named(vm, "RangeError",
                      "path exceeds the Mikro profile bound (%d bytes)", MIKRO_PATH_MAX);
    /* POSIX paths: the UTF-8 boundary of the 16-bit string world */
    char* p = m_str_utf8dup(s);
    if (strlen(p) > (size_t)MIKRO_PATH_MAX) {
        free(p);
        m_throw_named(vm, "RangeError",
                      "path exceeds the Mikro profile bound (%d bytes)", MIKRO_PATH_MAX);
    }
    return p; /* caller frees */
}

/* fs errors carry `.code` — the bundle's getErrorCode() reads it */
static MValue make_fs_error(VM* vm, const char* code, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    MValue e = m_error_value(vm, "Error", buf);
    MObject* o = m_as_obj(e);
    m_object_set(o, hidden_key("code"),
                 m_ptr_value(m_string_new(code, (uint32_t)strlen(code))));
    return e;
}

static MValue promise_settled(VM* vm, MValue v) {
    MPromise* p = m_promise_new();
    m_promise_settle(vm, p, 1, v);
    return m_promise_value(p);
}

static MValue fs_rejection(VM* vm, const char* code, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    MValue reason = make_fs_error(vm, code, "%s", buf);
    MPromise* p = m_promise_new();
    m_promise_settle(vm, p, 2, reason);
    return m_promise_value(p);
}

/* — crypto: createHash/createHmac — sha256 and md5 (the measured surface),
 * plus randomBytes/randomFillSync. HMAC pads are XORs of the (hashed, when
 * longer than the block) key with 0x36/0x5c; both algorithms have a
 * 64-byte block, so a single 64-byte key block serves either. */

#define HASH_SHA256 0
#define HASH_MD5 1

struct MHash {
    GcNode gc;
    uint8_t algo;   /* HASH_SHA256 | HASH_MD5 */
    uint8_t isHmac;
    uint8_t finalized; /* digest() is one-shot (node: ERR_CRYPTO_HASH_FINALIZED) */
    MSha256 s256, outer256;
    MMd5 md5, outerMd5;
    uint8_t outerPad[64]; /* opad, applied at digest() time for HMAC */
};

static uint32_t hash_digest_len(uint8_t algo) { return algo == HASH_MD5 ? 16 : 32; }

static void hash_inner_init(MHash* h) {
    if (h->algo == HASH_MD5) m_md5_init(&h->md5); else m_sha256_init(&h->s256);
}
static void hash_outer_init(MHash* h) {
    if (h->algo == HASH_MD5) m_md5_init(&h->outerMd5); else m_sha256_init(&h->outer256);
    if (h->isHmac) {
        if (h->algo == HASH_MD5) m_md5_update(&h->outerMd5, h->outerPad, 64);
        else m_sha256_update(&h->outer256, h->outerPad, 64);
    }
}
static void hash_update_state(MHash* h, int outer, const void* data, uint64_t len) {
    if (outer) {
        if (h->algo == HASH_MD5) m_md5_update(&h->outerMd5, data, len);
        else m_sha256_update(&h->outer256, data, len);
    } else {
        if (h->algo == HASH_MD5) m_md5_update(&h->md5, data, len);
        else m_sha256_update(&h->s256, data, len);
    }
}
static void hash_final_state(MHash* h, int outer, uint8_t* out) {
    if (outer) {
        if (h->algo == HASH_MD5) m_md5_final(&h->outerMd5, out);
        else m_sha256_final(&h->outer256, out);
    } else {
        if (h->algo == HASH_MD5) m_md5_final(&h->md5, out);
        else m_sha256_final(&h->s256, out);
    }
}

static void to_hex(const uint8_t* bytes, uint64_t n, char* out) {
    static const char* hex = "0123456789abcdef";
    for (uint64_t i = 0; i < n; i++) {
        out[2 * i] = hex[bytes[i] >> 4];
        out[2 * i + 1] = hex[bytes[i] & 0x0f];
    }
    out[2 * n] = '\0';
}

static uint8_t hash_algo_from_name(VM* vm, const char* what, MString* algo) {
    (void)what;
    if (str_is(algo, "sha256")) return HASH_SHA256;
    if (str_is(algo, "md5")) return HASH_MD5;
    char* av = m_str_utf8dup((MString*)algo);
    m_throw_named(vm, "RangeError",
                  "Digest method not supported: '%s' "
                  "(sha256, md5 in the measured slice)", av);
}

static MHash* m_hash_new(uint8_t algo) {
    MHash* h = gc_alloc(GC_HASH, sizeof *h);
    h->algo = algo;
    h->isHmac = 0;
    h->finalized = 0;
    memset(h->outerPad, 0, 64);
    hash_inner_init(h);
    return h;
}

static MValue native_create_hash(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "crypto.createHash requires an algorithm");
    MString* algo = (MString*)m_as_ptr(args[0]);
    return m_hash_value(m_hash_new(hash_algo_from_name(vm, "createHash", algo)));
}

/* read a key argument (string or Buffer) and normalize into a 64-byte
 * block: hashed first when longer than the block, zero-padded otherwise */
static void key_block(VM* vm, MValue keyArg, uint8_t out[64], uint8_t algo) {
    const uint8_t* bytes;
    uint64_t len;
    memset(out, 0, 64);
    data_arg(vm, keyArg, &bytes, &len, "key");
    if (len > 64) {
        uint8_t digest[32];
        if (algo == HASH_MD5) m_md5(bytes, len, digest);
        else m_sha256(bytes, len, digest);
        memcpy(out, digest, hash_digest_len(algo));
        return;
    }
    memcpy(out, bytes, (size_t)len);
}

static MValue native_create_hmac(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "crypto.createHmac requires (algorithm, key)");
    MString* algo = (MString*)m_as_ptr(args[0]);
    uint8_t a = hash_algo_from_name(vm, "createHmac", algo);
    MHash* h = m_hash_new(a);
    h->isHmac = 1;
    uint8_t kblock[64];
    key_block(vm, args[1], kblock, a);
    uint8_t ipad[64];
    for (int i = 0; i < 64; i++) {
        h->outerPad[i] = (uint8_t)(kblock[i] ^ 0x5c);
        ipad[i] = (uint8_t)(kblock[i] ^ 0x36);
    }
    hash_update_state(h, 0, ipad, 64);
    return m_hash_value(h);
}

static MValue native_hash_update(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_hash(thisv))
        m_throw_named(vm, "TypeError",
                      "Hash.prototype.update called on incompatible receiver");
    if (argc == 0) return thisv;
    const uint8_t* bytes;
    uint64_t len;
    MHash* h = m_as_hash(thisv);
    if (h->finalized)
        m_throw_named(vm, "Error", "Digest already called");
    data_arg(vm, args[0], &bytes, &len, "Hash.prototype.update input");
    hash_update_state(h, 0, bytes, len);
    return thisv;
}

static MValue native_hash_digest(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_hash(thisv))
        m_throw_named(vm, "TypeError",
                      "Hash.prototype.digest called on incompatible receiver");
    MHash* h = m_as_hash(thisv);
    if (h->finalized)
        m_throw_named(vm, "Error", "Digest already called");
    h->finalized = 1; /* one-shot: the inner and outer states finish here */
    uint8_t out[32];
    uint32_t dlen = hash_digest_len(h->algo);
    hash_final_state(h, 0, out);
    if (h->isHmac) {
        /* outer: opad || inner_digest */
        hash_outer_init(h);
        hash_update_state(h, 1, out, dlen);
        hash_final_state(h, 1, out);
    }
    const char* enc = NULL;
    char* encBuf = NULL; /* the encoding's UTF-8 scratch; freed at exits */
    uint32_t elen = 0;
    if (argc >= 1 && args[0] != M_UNDEFINED) {
        if (!m_is_string(args[0]))
            m_throw_named(vm, "TypeError", "Hash.prototype.digest expects an encoding");
        encBuf = m_str_utf8dup((MString*)m_as_ptr(args[0]));
        enc = encBuf;
        elen = strlen(encBuf);
    }
    if (!enc) {
        /* no encoding: the raw digest as a Buffer */
        return m_buffer_value(m_buffer_new(m_string_latin1((const char*)out, dlen)));
    }
    /* enc is a decoded-scratch C string below: freed at every exit */
    if (elen == 3 && memcmp(enc, "hex", 3) == 0) {
        char hex[65];
        to_hex(out, dlen, hex);
        free(encBuf);
        return m_ptr_value(m_string_new(hex, dlen * 2));
    }
    if ((elen == 6 && memcmp(enc, "base64", 6) == 0) ||
        (elen == 9 && memcmp(enc, "base64url", 9) == 0)) {
        char* tmp = malloc(b64_encode_len(dlen));
        if (!tmp) m_fatal("out of memory");
        b64_encode(out, dlen, elen == 9, tmp);
        MValue r = m_ptr_value(m_string_new(tmp, (uint32_t)strlen(tmp)));
        free(tmp);
        free(encBuf);
        return r;
    }
    /* node's 'binary'/'latin1' pair —
     * the cooked latin1 byte-string ('binary' is the legacy alias;
     * node: digest('binary') === digest('latin1')) */
    if ((elen == 6 && memcmp(enc, "binary", 6) == 0) ||
        (elen == 6 && memcmp(enc, "latin1", 6) == 0)) {
        MValue r = m_ptr_value(m_string_latin1((const char*)out, dlen));
        free(encBuf);
        return r;
    }
    m_throw_named(vm, "RangeError",
                  "Digest encoding not supported: '%.*s' "
                  "(hex, base64, base64url)",
                  (int)elen, enc);
}

/* — randomBytes / randomFillSync (measured) — */
static int fill_urandom(uint8_t* buf, size_t len) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, buf + off, len - off);
        if (n <= 0) { close(fd); return -1; }
        off += (size_t)n;
    }
    close(fd);
    return 0;
}
static MValue native_random_bytes(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1) m_throw_named(vm, "TypeError", "crypto.randomBytes requires a size");
    double d = m_to_number_value(vm, args[0]);
    if (isnan(d) || d < 0 || d != trunc(d) || d > 64.0 * 1024.0 * 1024.0)
        m_throw_named(vm, "RangeError",
                      "crypto.randomBytes size must be an integer in [0, 64MB]");
    uint32_t n = (uint32_t)d;
    uint8_t* buf = malloc(n + 1);
    if (!buf) m_fatal("out of memory");
    if (n > 0 && fill_urandom(buf, n) != 0) {
        free(buf);
        m_throw_named(vm, "Error", "crypto.randomBytes: /dev/urandom failed");
    }
    MValue r = m_buffer_value(m_buffer_new(m_string_latin1((const char*)buf, n)));
    free(buf);
    return r;
}
/* urandom into a byte-string payload: fill a byte scratch, scatter the
 * bytes back one per unit (units are not a packed byte array) */
static int fill_urandom_units(MString* data) {
    if (data->len == 0) return 0;
    uint8_t* tmp = malloc(data->len);
    if (!tmp) m_fatal("out of memory");
    int r = fill_urandom(tmp, data->len);
    if (r == 0)
        for (uint32_t i = 0; i < data->len; i++)
            data->units[i] = (uint16_t)tmp[i];
    free(tmp);
    return r;
}

static MValue native_random_fill_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc >= 1 && m_is_typedarray(args[0])) {
        MTypedArray* t = m_as_typedarray(args[0]);
        size_t n = m_ta_byte_length(t);
        if (n > 0 && fill_urandom(t->buf->bytes + t->byteOffset, n) != 0)
            m_throw_named(vm, "Error", "crypto.randomFillSync: /dev/urandom failed");
        return args[0];
    }
    if (argc < 1 || !m_is_buffer(args[0]))
        m_throw_named(vm, "TypeError",
                      "crypto.randomFillSync requires a Buffer or TypedArray");
    MBuffer* b = m_as_buffer(args[0]);
    if (b->data->len > 0 && fill_urandom_units(b->data) != 0)
        m_throw_named(vm, "Error", "crypto.randomFillSync: /dev/urandom failed");
    return args[0];
}
/* webcrypto face (node:crypto named export): takes a typed array —
 * byte-backed by the Buffer value here — fills it in place, returns it.
 * Node's 65536-byte quota applies (the bundles fill far less). */
static MValue native_get_random_values(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc >= 1 && m_is_typedarray(args[0])) {
        MTypedArray* t = m_as_typedarray(args[0]);
        size_t n = m_ta_byte_length(t);
        if (n > 65536)
            m_throw_named(vm, "RangeError",
                          "crypto.getRandomValues: quota exceeded (65536 bytes max)");
        if (n > 0 && fill_urandom(t->buf->bytes + t->byteOffset, n) != 0)
            m_throw_named(vm, "Error",
                          "crypto.getRandomValues: /dev/urandom failed");
        return args[0];
    }
    if (argc < 1 || !m_is_buffer(args[0]))
        m_throw_named(vm, "TypeError",
                      "crypto.getRandomValues requires a TypedArray");
    MBuffer* b = m_as_buffer(args[0]);
    if (b->data->len > 65536)
        m_throw_named(vm, "RangeError",
                      "crypto.getRandomValues: quota exceeded (65536 bytes max)");
    if (b->data->len > 0 && fill_urandom_units(b->data) != 0)
        m_throw_named(vm, "Error", "crypto.getRandomValues: /dev/urandom failed");
    return args[0];
}


/* ───────────────────── ciphers (aes-256-gcm — the measured vault) ───────────────────── */
struct MCipher {
    GcNode gc;
    int encrypt;             /* 1 = cipher, 0 = decipher */
    MAes256 aes;
    uint8_t H[16], J0[16], ctr[16];
    uint8_t partial[16];     /* unprocessed partial block */
    uint32_t partialLen;
    uint8_t* ct;             /* every ciphertext byte, for the tag */
    size_t ctLen, ctCap;
    uint8_t* aad;            /* setAAD payload, NULL when unset */
    size_t aadLen;
    uint8_t tag[16];         /* decipher: the expected tag (setAuthTag) */
    int hasTag;
    int finalized;
    uint8_t* pending;        /* decipher only: plaintext withheld until the
                                tag verifies in final() — update() releases
                                nothing before authentication */
    size_t pendingLen, pendingCap;
};

static void ct_append(MCipher* c, const uint8_t* bytes, size_t n) {
    if (c->ctLen + n > c->ctCap) {
        size_t ncap = (c->ctCap ? c->ctCap : 64);
        while (ncap < c->ctLen + n) ncap *= 2;
        uint8_t* grown = realloc(c->ct, ncap);
        if (!grown) m_fatal("out of memory");
        c->ct = grown;
        c->ctCap = ncap;
    }
    memcpy(c->ct + c->ctLen, bytes, n);
    c->ctLen += n;
}

static MCipher* cipher_this(VM* vm, MValue thisv, const char* who) {
    if (!m_is_cipher(thisv))
        m_throw_named(vm, "TypeError", "%s called on a non-cipher receiver", who);
    return m_as_cipher(thisv);
}

static MValue m_cipher_new(VM* vm, int encrypt, const uint8_t key[32], const uint8_t* iv, size_t ivlen) {
    (void)vm;
    MCipher* c = gc_alloc(GC_CIPHER, sizeof *c);
    /* zero only the payload: the GcNode header (next/type/mark/size) is
     * gc_alloc's — a blanket memset wipes the header and breaks the
     * node chain */
    memset((char*)c + sizeof(GcNode), 0, sizeof *c - sizeof(GcNode));
    c->encrypt = encrypt;
    m_aes256_setkey(&c->aes, key);
    m_gcm_derive_h(&c->aes, c->H);
    m_gcm_j0(c->H, iv, ivlen, c->J0);
    memcpy(c->ctr, c->J0, 16);
    m_gcm_inc32(c->ctr);
    c->ct = malloc(64);
    if (!c->ct) m_fatal("out of memory");
    c->ctCap = 64;
    return m_cipher_value(c);
}

/* read a string-or-Buffer argument into fresh bytes; encoding for strings */
static uint8_t* data_arg_enc(VM* vm, MValue v, const char* encp, uint64_t* lenOut,
                             const char* what) {
    if (m_is_buffer(v)) {
        MBuffer* b = m_as_buffer(v);
        uint8_t* p = malloc(b->data->len ? b->data->len : 1);
        if (!p) m_fatal("out of memory");
        for (uint32_t i = 0; i < b->data->len; i++) p[i] = (uint8_t)b->data->units[i];
        *lenOut = b->data->len;
        return p;
    }
    if (m_is_ta_source(v)) {
        uint32_t n32 = 0;
        uint8_t* p = m_bytes_of_ta(v, &n32);
        *lenOut = n32;
        return p;
    }
    if (!m_is_string(v))
        m_throw_named(vm, "TypeError", "%s must be a string, Buffer, TypedArray, DataView or ArrayBuffer", what);
    MString* s = (MString*)m_as_ptr(v);
    if (!encp || (strlen(encp) == 4 && memcmp(encp, "utf8", 4) == 0) ||
        (strlen(encp) == 5 && memcmp(encp, "utf-8", 5) == 0)) {
        uint32_t n = 0;
        char* utf8 = m_string_utf8(s, &n); /* the utf8 encoding: node truth */
        uint8_t* p = malloc(n ? n : 1);
        if (!p) m_fatal("out of memory");
        memcpy(p, utf8, n);
        free(utf8);
        *lenOut = n;
        return p;
    }
    if (strlen(encp) == 3 && memcmp(encp, "hex", 3) == 0) {
        char* hexScratch = m_str_utf8dup(s);
        uint8_t* p = malloc(strlen(hexScratch) / 2 + 1);
        if (!p) { free(hexScratch); m_fatal("out of memory"); }
        int n = hex_decode(hexScratch, strlen(hexScratch), p);
        free(hexScratch);
        if (n < 0) { free(p); m_throw_named(vm, "RangeError", "%s: invalid hex string", what); }
        *lenOut = (uint64_t)n;
        return p;
    }
    size_t elen = strlen(encp);
    int url = (elen == 9 && memcmp(encp, "base64url", 9) == 0);
    if (url || (elen == 6 && memcmp(encp, "base64", 6) == 0)) {
        char* b64Scratch = m_str_utf8dup(s);
        size_t maxn = b64_decode_maxlen(strlen(b64Scratch));
        uint8_t* p = malloc(maxn + 1);
        if (!p) { free(b64Scratch); m_fatal("out of memory"); }
        size_t n = b64_decode(b64Scratch, strlen(b64Scratch), url, p);
        free(b64Scratch);
        *lenOut = n;
        return p;
    }
    m_throw_named(vm, "RangeError", "Unknown encoding: '%s'", encp);
}

static MValue enc_out(VM* vm, const uint8_t* bytes, size_t len, const char* enc) {
    if (!enc || (strlen(enc) == 4 && memcmp(enc, "utf8", 4) == 0) ||
        (strlen(enc) == 5 && memcmp(enc, "utf-8", 5) == 0))
        return m_ptr_value(m_string_new((const char*)bytes, (uint32_t)len));
    if (strlen(enc) == 3 && memcmp(enc, "hex", 3) == 0) {
        char* tmp = malloc(len * 2 + 1);
        if (!tmp) m_fatal("out of memory");
        hex_encode(bytes, len, tmp);
        MValue r = m_ptr_value(m_string_new(tmp, (uint32_t)(len * 2)));
        free(tmp);
        return r;
    }
    size_t elen = strlen(enc);
    int url = (elen == 9 && memcmp(enc, "base64url", 9) == 0);
    if (url || (elen == 6 && memcmp(enc, "base64", 6) == 0)) {
        char* tmp = malloc(b64_encode_len(len));
        if (!tmp) m_fatal("out of memory");
        b64_encode(bytes, len, url, tmp);
        MValue r = m_ptr_value(m_string_new(tmp, (uint32_t)strlen(tmp)));
        free(tmp);
        return r;
    }
    m_throw_named(vm, "RangeError", "Unknown encoding: '%s'", enc);
}

static MValue native_cipher_update(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MCipher* c = cipher_this(vm, thisv, "Cipher.prototype.update");
    if (argc < 1) m_throw_named(vm, "TypeError", "Cipher.prototype.update requires data");
    const char* inEnc = NULL;
    if (argc >= 2 && args[1] != M_UNDEFINED) {
        if (!m_is_string(args[1]))
            m_throw_named(vm, "TypeError", "Cipher.prototype.update: encoding must be a string");
        inEnc = m_str_utf8dup(m_as_string(args[1])); /* freed after data_arg_enc */
    }
    uint64_t inLen;
    uint8_t* in = data_arg_enc(vm, args[0], inEnc, &inLen, "Cipher.prototype.update data");
    free((void*)inEnc);
    inEnc = NULL;
    uint8_t* out = malloc((size_t)inLen + 16);
    if (!out) { free(in); m_fatal("out of memory"); }
    size_t produced = 0, i = 0;
    while (c->partialLen + (inLen - i) >= 16) {
        uint8_t block[16];
        size_t fromPartial = c->partialLen;
        memcpy(block, c->partial, fromPartial);
        size_t need = 16 - fromPartial;
        memcpy(block + fromPartial, in + i, need);
        i += need;
        uint8_t ks[16], ctblk[16];
        m_aes256_encrypt_block(&c->aes, c->ctr, ks);
        for (int j = 0; j < 16; j++) ctblk[j] = (uint8_t)(block[j] ^ ks[j]);
        /* GHASH runs over the ciphertext: out on encrypt, in on decrypt */
        ct_append(c, c->encrypt ? ctblk : block, 16);
        if (c->encrypt) {
            memcpy(out + produced, ctblk, 16);
            produced += 16;
        } else {
            /* decipher: never release plaintext before the tag verifies
             * in final() — update() yields an empty result */
            if (c->pendingLen + 16 > c->pendingCap) {
                size_t ncap = (c->pendingCap ? c->pendingCap : 128);
                while (ncap < c->pendingLen + 16) ncap *= 2;
                uint8_t* grown = realloc(c->pending, ncap);
                if (!grown) m_fatal("out of memory");
                c->pending = grown;
                c->pendingCap = ncap;
            }
            memcpy(c->pending + c->pendingLen, ctblk, 16);
            c->pendingLen += 16;
        }
        m_gcm_inc32(c->ctr);
        c->partialLen = 0;
    }
    if (i < inLen) {
        memcpy(c->partial + c->partialLen, in + i, (size_t)(inLen - i));
        c->partialLen += (uint32_t)(inLen - i);
    }
    free(in);
    const char* outEnc = NULL;
    if (argc >= 3 && args[2] != M_UNDEFINED) {
        if (!m_is_string(args[2]))
            m_throw_named(vm, "TypeError", "Cipher.prototype.update: output encoding must be a string");
        outEnc = m_str_utf8dup(m_as_string(args[2])); /* freed below */
    }
    if (outEnc) {
        MValue r = enc_out(vm, out, produced, outEnc);
        free((void*)outEnc);
        free(out);
        return r;
    }
    MValue r = m_buffer_value(m_buffer_new(m_string_latin1((const char*)out, (uint32_t)produced)));
    free(out);
    return r;
}

static MValue native_cipher_final(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MCipher* c = cipher_this(vm, thisv, "Cipher.prototype.final");
    if (c->finalized)
        m_throw_named(vm, "Error", "final() called twice");
    c->finalized = 1;
    /* the deferred partial block: compute its output bytes, account them
     * to GHASH (ct on encrypt, ct on decrypt), emit them — but for the
     * decrypt path only after the tag verifies (no plaintext leaves
     * before authentication). */
    uint8_t outTail[16];
    uint32_t outTailLen = 0;
    if (c->partialLen > 0) {
        uint8_t ks[16], block[16];
        m_aes256_encrypt_block(&c->aes, c->ctr, ks);
        memcpy(block, c->partial, c->partialLen);
        outTailLen = c->partialLen;
        if (c->encrypt) {
            for (uint32_t j = 0; j < outTailLen; j++) outTail[j] = (uint8_t)(block[j] ^ ks[j]);
            ct_append(c, outTail, outTailLen);
        } else {
            ct_append(c, block, outTailLen);   /* GHASH runs over the ciphertext */
            for (uint32_t j = 0; j < outTailLen; j++) outTail[j] = (uint8_t)(block[j] ^ ks[j]);
        }
        c->partialLen = 0;
    }
    if (!c->encrypt) {
        if (!c->hasTag)
            m_throw_named(vm, "Error", "Unsupported state or unable to authenticate data");
        uint8_t computed[16];
        m_gcm_tag(&c->aes, c->H, c->J0, c->aad, c->aadLen, c->ct, c->ctLen, computed);
        uint8_t diff = 0;
        for (int j = 0; j < 16; j++) diff |= (uint8_t)(computed[j] ^ c->tag[j]);
        if (diff != 0)
            m_throw_named(vm, "Error", "Unsupported state or unable to authenticate data");
        /* tag verified: release withheld plaintext — the full blocks
         * accumulated by update(), then the partial tail */
        size_t total = c->pendingLen + outTailLen;
        uint8_t* allo = malloc(total ? total : 1);
        if (!allo) m_fatal("out of memory");
        if (c->pendingLen) memcpy(allo, c->pending, c->pendingLen);
        if (outTailLen) memcpy(allo + c->pendingLen, outTail, outTailLen);
        c->pendingLen = 0;
        MValue r2 = m_buffer_value(m_buffer_new(m_string_latin1((const char*)allo, total)));
        free(allo);
        return r2;
    }
    return m_buffer_value(m_buffer_new(m_string_latin1((const char*)outTail, outTailLen)));
}

static MValue native_cipher_get_auth_tag(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MCipher* c = cipher_this(vm, thisv, "Cipher.prototype.getAuthTag");
    if (!c->encrypt) {
        if (!c->hasTag)
            m_throw_named(vm, "Error", "Unsupported state or unable to authenticate data");
        return m_buffer_value(m_buffer_new(m_string_latin1((const char*)c->tag, 16)));
    }
    if (!c->finalized)
        m_throw_named(vm, "Error", "Unsupported state or unable to authenticate data");
    uint8_t computed[16];
    m_gcm_tag(&c->aes, c->H, c->J0, c->aad, c->aadLen, c->ct, c->ctLen, computed);
    return m_buffer_value(m_buffer_new(m_string_latin1((const char*)computed, 16)));
}

static MValue native_cipher_set_auth_tag(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MCipher* c = cipher_this(vm, thisv, "Decipher.prototype.setAuthTag");
    if (c->encrypt)
        m_throw_named(vm, "Error", "Unsupported state or unable to authenticate data");
    if (c->finalized)
        m_throw_named(vm, "Error", "Unsupported state or unable to authenticate data");
    if (c->hasTag)
        m_throw_named(vm, "Error", "setAuthTag() called more than once");
    if (argc < 1 || !m_is_ta_source(args[0]))
        m_throw_named(vm, "TypeError",
                      "Decipher.prototype.setAuthTag requires a Buffer or TypedArray");
    uint32_t tagl = 0;
    uint8_t* tagb = m_bytes_of_ta(args[0], &tagl);
    if (tagl != 16) {
        free(tagb);
        /* node-true: TypeError ERR_CRYPTO_INVALID_AUTH_TAG, same text */
        m_throw_named(vm, "TypeError", "Invalid authentication tag length: %u", tagl);
    }
    for (int i = 0; i < 16; i++) c->tag[i] = tagb[i];
    free(tagb);
    c->hasTag = 1;
    return thisv;
}

/* cipher.setAAD(buffer[, options]) — the GCM additional-authenticated-
 * data input. Node-true acceptance set: string (utf8), Buffer,
 * TypedArray, DataView or ArrayBuffer (data_arg_enc's utf8 arm rides
 * the exact same faces). options is accepted and ignored (plaintextLength
 * is the CCM option). May be called any number of times before the
 * first byte flows; a repeated call APPENDS to the AAD stream (node-true:
 * the tag authenticates the concatenation). Once data has flowed (or the
 * object is finalized) the state refuses, node-true: a plain Error
 * "Invalid state for operation setAAD". The AAD is folded into the tag
 * by m_gcm_tag — it never touches the keystream. */
static MValue native_cipher_set_aad(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MCipher* c = cipher_this(vm, thisv, "Cipher.prototype.setAAD");
    if (c->ctLen > 0 || c->partialLen > 0 || c->finalized)
        m_throw_named(vm, "Error", "Invalid state for operation setAAD");
    if (argc < 1)
        m_throw_named(vm, "TypeError", "Cipher.prototype.setAAD requires an argument");
    uint64_t alen = 0;
    uint8_t* a = data_arg_enc(vm, args[0], "utf8", &alen, "The \"aadbuf\" argument");
    /* node-true: a second pre-data setAAD APPENDS to the AAD stream
     * (the tag authenticates "first" ++ "second"), it does not replace */
    uint8_t* grown = malloc(c->aadLen + (size_t)alen ? c->aadLen + (size_t)alen : 1);
    if (!grown) { free(a); m_fatal("out of memory"); }
    if (c->aad) memcpy(grown, c->aad, c->aadLen);
    memcpy(grown + c->aadLen, a, (size_t)alen);
    free(c->aad);
    free(a);
    c->aad = grown;
    c->aadLen += (size_t)alen;
    return thisv;
}

static MValue native_create_cipheriv(VM* vm, MValue thisv, MValue* args, uint32_t argc,
                                     int encrypt) {
    (void)thisv;
    if (argc < 3) m_throw_named(vm, "TypeError",
        "crypto.%s requires (algorithm, key, iv)",
        encrypt ? "createCipheriv" : "createDecipheriv");
    if (!m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "crypto.%s: algorithm must be a string",
                      encrypt ? "createCipheriv" : "createDecipheriv");
    MString* algo = (MString*)m_as_ptr(args[0]);
    if (!str_is(algo, "aes-256-gcm")) {
        char* av2 = m_str_utf8dup(algo);
        m_throw_named(vm, "RangeError", "Unknown cipher: '%s' (the profile cipher is aes-256-gcm)", av2);
    }
    uint64_t klen, ivlen;
    uint8_t* key = data_arg_enc(vm, args[1], "utf8", &klen, "key");
    uint8_t* iv = data_arg_enc(vm, args[2], "utf8", &ivlen, "iv");
    if (klen != 32) {
        free(key); free(iv);
        m_throw_named(vm, "RangeError", "Invalid key length");
    }
    /* Node-true: any IV length >= 1 — 96 bits takes the direct path,
     * anything else derives J0 by GHASH (SP 800-38D §7.1). A zero-length
     * IV is a TypeError, as Node throws. */
    if (ivlen < 1) {
        free(key); free(iv);
        m_throw_named(vm, "TypeError", "Invalid iv length");
    }
    MValue r = m_cipher_new(vm, encrypt, key, iv, (size_t)ivlen);
    free(key); free(iv);
    return r;
}
static MValue native_create_cipheriv_impl(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return native_create_cipheriv(vm, thisv, args, argc, 1);
}
static MValue native_create_decipheriv_impl(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    return native_create_cipheriv(vm, thisv, args, argc, 0);
}

static MValue native_scrypt_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 3) m_throw_named(vm, "TypeError", "crypto.scryptSync requires (password, salt, keylen)");
    /* Order matters: every step that can run user JS (valueOf / getters)
     * happens BEFORE the data_arg ring pointers are taken — a data_arg
     * call made from inside one of those coercions would free/overwrite
     * the ring slots these pointers borrow. Nothing JS-shaped may run
     * between the two data_arg calls and m_scrypt. */
    double d = m_to_number_value(vm, args[2]);
    if (isnan(d) || d < 1 || d != trunc(d) || d > 1024)
        m_throw_named(vm, "RangeError", "crypto.scryptSync keylen must be an integer in [1, 1024]");
    uint64_t dklen64 = (uint64_t)d;
    uint64_t N = 16384, r = 8, p = 1;
    if (argc >= 4 && m_is_obj(args[3])) {
        MObject* o = m_as_obj(args[3]);
        MValue nv, rv, pv;
        nv = m_object_get(o, m_ptr_value(m_string_new("N", 1)));
        rv = m_object_get(o, m_ptr_value(m_string_new("r", 1)));
        pv = m_object_get(o, m_ptr_value(m_string_new("p", 1)));
        if (nv != M_UNDEFINED) {
            double nd = m_to_number_value(vm, nv);
            if (isnan(nd) || nd < 2 || nd != trunc(nd)) goto bad_opts;
            N = (uint64_t)nd;
            if ((N & (N - 1)) != 0 || N > (1ULL << 20)) goto bad_opts;
        }
        if (rv != M_UNDEFINED) {
            double rd = m_to_number_value(vm, rv);
            if (isnan(rd) || rd < 1 || rd > 256 || rd != trunc(rd)) goto bad_opts;
            r = (uint64_t)rd;
        }
        if (pv != M_UNDEFINED) {
            double pd = m_to_number_value(vm, pv);
            if (isnan(pd) || pd < 1 || pd > 16 || pd != trunc(pd)) goto bad_opts;
            p = (uint64_t)pd;
        }
        if (N * r * 128 > 64ULL * 1024 * 1024) goto bad_opts;
    }
    /* nothing user-controlled past this line until m_scrypt returns */
    const uint8_t* pw;
    uint64_t pwlen, saltlen;
    data_arg(vm, args[0], &pw, &pwlen, "password");
    const uint8_t* salt;
    data_arg(vm, args[1], &salt, &saltlen, "salt");
    {
        uint8_t* out = malloc((size_t)dklen64);
        if (!out) m_fatal("out of memory");
        if (m_scrypt(pw, (size_t)pwlen, salt, (size_t)saltlen, N, (uint32_t)r,
                     (uint32_t)p, out, (size_t)dklen64) != 0) {
            free(out);
            m_throw_named(vm, "Error", "crypto.scryptSync: scrypt failed");
        }
        MValue r2 = m_buffer_value(m_buffer_new(m_string_latin1((const char*)out, (uint32_t)dklen64)));
        free(out);
        return r2;
    }
bad_opts:
    m_throw_named(vm, "RangeError", "crypto.scryptSync: invalid scrypt options");
}

/* — Dirent: a plain object (name + isFile()/isDirectory()) — */

static MObject* sDirentProto = NULL;
static MObject* sStatProto = NULL;

static MObject* two_method_proto(VM* vm, MRegId seg, const char* m1, const char* m2) {
    MObject* proto = m_object_new();
    uint32_t base = m_registry_offset(seg, 0);
    const char* names[] = {m1, m2};
    for (uint32_t i = 0; i < 2; i++) {
        MFn* fn = m_native_fn_at(vm, base + i);
        m_native_fn_set_name(fn, names[i]);
        m_object_set(proto, hidden_key(names[i]), m_fn_value(fn));
    }
    return proto;
}

static MObject* dirent_object(VM* vm, uint8_t dtype, MString* name) {
    if (!sDirentProto) sDirentProto = two_method_proto(vm, MREG_DIRENT, "isFile", "isDirectory");
    MObject* o = m_object_new();
    o->proto = sDirentProto;
    m_object_set(o, hidden_key("name"), m_ptr_value(name));
    m_object_set(o, hidden_key("\x01" "dtype"), m_number_value((double)dtype));
    return o;
}

static MValue native_dirent_is_file(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "isFile called on incompatible receiver");
    MValue d = m_object_get(m_as_obj(thisv), hidden_key("\x01" "dtype"));
    return m_is_number(d) && (uint32_t)m_as_double(d) == MIKRO_DT_REG ? M_TRUE : M_FALSE;
}

static MValue native_dirent_is_directory(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "isDirectory called on incompatible receiver");
    MValue d = m_object_get(m_as_obj(thisv), hidden_key("\x01" "dtype"));
    return m_is_number(d) && (uint32_t)m_as_double(d) == MIKRO_DT_DIR ? M_TRUE : M_FALSE;
}

/* — stat result: a plain object (size/mtimeMs + isFile()/isDirectory()) — */

/* node's mtimeMs is fractional; st_mtime is whole seconds, so read the
 * nanosecond field both platforms offer instead (macOS st_mtimespec,
 * Linux st_mtim) — otherwise two writes in the same second look like
 * the same file to mtime validators (ETag). */
static double stat_mtime_ms(const struct stat* st) {
#if defined(__APPLE__)
    const struct timespec* ts = &st->st_mtimespec;
#else
    const struct timespec* ts = &st->st_mtim;
#endif
    return (double)ts->tv_sec * 1000.0 + (double)ts->tv_nsec / 1e6;
}

static MObject* stat_object(VM* vm, const struct stat* st) {
    if (!sStatProto) sStatProto = two_method_proto(vm, MREG_STAT, "isFile", "isDirectory");
    MObject* o = m_object_new();
    o->proto = sStatProto;
    uint8_t dtype = S_ISDIR(st->st_mode) ? MIKRO_DT_DIR
                  : S_ISREG(st->st_mode) ? MIKRO_DT_REG : MIKRO_DT_UNKNOWN;
    m_object_set(o, hidden_key("\x01" "dtype"), m_number_value((double)dtype));
    m_object_set(o, hidden_key("size"), m_number_value((double)st->st_size));
    m_object_set(o, hidden_key("mtimeMs"), m_number_value(stat_mtime_ms(st)));
    m_object_set(o, hidden_key("mode"), m_number_value((double)st->st_mode));
    return o;
}

static MValue native_stat_is_file(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "isFile called on incompatible receiver");
    MValue d = m_object_get(m_as_obj(thisv), hidden_key("\x01" "dtype"));
    return m_is_number(d) && (uint32_t)m_as_double(d) == MIKRO_DT_REG ? M_TRUE : M_FALSE;
}

static MValue native_stat_is_directory(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "isDirectory called on incompatible receiver");
    MValue d = m_object_get(m_as_obj(thisv), hidden_key("\x01" "dtype"));
    return m_is_number(d) && (uint32_t)m_as_double(d) == MIKRO_DT_DIR ? M_TRUE : M_FALSE;
}

/* hidden_key() returns MValue strings; for object property names that is
 * what m_object_set/get expect, so the public property names above go
 * through hidden_key too — only engine-internal keys start with \x01 */

static MValue read_file_bytes(VM* vm, const char* path, uint8_t** out,
                              uint64_t* outLen);

/* — shared fs helpers —
 * The sync tier and the fs/promises tier pivot on these so the two lanes
 * cannot drift: same behavior, same errors, one place. */

static MArray* fs_readdir_list(VM* vm, const char* path, int withFileTypes,
                               int* errOut) {
    DIR* d = opendir(path);
    if (!d) {
        *errOut = errno;
        return NULL;
    }
    MArray* out = m_array_new();
    uint32_t n = 0;
    for (;;) {
        struct dirent* e = readdir(d);
        if (!e) break;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (withFileTypes) {
            char child[MIKRO_PATH_MAX + 1];
            uint8_t dtype = MIKRO_DT_UNKNOWN;
            if (snprintf(child, sizeof child, "%s/%s", path, e->d_name) <
                (int)sizeof child) {
                struct stat st;
                if (lstat(child, &st) == 0)
                    dtype = S_ISDIR(st.st_mode) ? MIKRO_DT_DIR
                          : S_ISREG(st.st_mode) ? MIKRO_DT_REG
                                                 : MIKRO_DT_UNKNOWN;
            }
            m_array_set(out, n++,
                        m_obj_value(dirent_object(vm, dtype,
                                                  m_string_new(e->d_name,
                                                               (uint32_t)strlen(e->d_name)))));
        } else {
            m_array_set(out, n++,
                        m_ptr_value(m_string_new(e->d_name,
                                                 (uint32_t)strlen(e->d_name))));
        }
    }
    closedir(d);
    *errOut = 0;
    return out;
}

/* node:fs-style rm, errno-flavored so both lanes can wrap it their own
 * way (sync throws, promises reject). force swallows lstat failure. */
static int fs_rm_impl(const char* path, int recursive, int force) {
    struct stat st;
    if (lstat(path, &st) != 0)
        return force ? 0 : -1; /* ENOENT */
    if (S_ISDIR(st.st_mode)) {
        if (!recursive) {
            errno = EISDIR;
            return -1;
        }
        DIR* d = opendir(path);
        if (d) {
            for (;;) {
                struct dirent* e = readdir(d);
                if (!e) break;
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                    continue;
                char child[MIKRO_PATH_MAX + 1];
                int w = snprintf(child, sizeof child, "%s/%s", path, e->d_name);
                if (w < 0 || (size_t)w >= sizeof child) {
                    closedir(d);
                    errno = ENAMETOOLONG;
                    return -1;
                }
                if (fs_rm_impl(child, recursive, force) != 0) {
                    closedir(d);
                    return -1;
                }
            }
            closedir(d);
        }
        if (rmdir(path) != 0 && !force)
            return -1;
        return 0;
    }
    if (unlink(path) != 0 && !force)
        return -1;
    return 0;
}

/* map an errno to the stable error code the bundle's getErrorCode() reads */
static const char* fs_code_for_errno(int err) {
    switch (err) {
        case ENOENT: return "ENOENT";
        case EISDIR: return "EISDIR";
        case ENOTDIR: return "ENOTDIR";
        case EACCES: return "EACCES";
        case EPERM: return "EPERM";
        case ENAMETOOLONG: return "ENAMETOOLONG";
        case EEXIST: return "EEXIST";
        case ENOSPC: return "ENOSPC";
        case EBADF: return "EBADF";
        case EINVAL: return "EINVAL";
        default: return "EIO";
    }
}

/* node flags: 'w' (default, truncate), 'a' (append), 'wx'/'ax'
 * (exclusive create). Anything else is a loud TypeError — never a
 * silent truncation. Returns NULL on I/O failure with *errOut set. */
static FILE* fs_fopen_flag(VM* vm, const char* p, const char* flag,
                           mode_t createMode, int* errOut) {
    int append = 0, excl = 0;
    if (flag) {
        if (!strcmp(flag, "w") || !strcmp(flag, "w+")) {
            append = 0; excl = 0;
        } else if (!strcmp(flag, "a") || !strcmp(flag, "a+")) {
            append = 1; excl = 0;
        } else if (!strcmp(flag, "wx") || !strcmp(flag, "ax")) {
            append = strcmp(flag, "ax") == 0;
            excl = 1;
        } else {
            m_throw_named(vm, "TypeError",
                          "Unsupported flag '%s' (Mikro profile supports 'w', 'a', 'wx', 'ax')",
                          flag);
        }
    }
    int flags = O_WRONLY | O_CREAT;
    if (excl)
        flags |= O_EXCL | (append ? O_APPEND : 0);
    else if (append)
        flags |= O_APPEND;
    else
        flags |= O_TRUNC;
    int fd = open(p, flags, createMode);
    if (fd < 0) {
        *errOut = errno;
        return NULL;
    }
    FILE* f = fdopen(fd, append ? "ab" : "wb");
    if (!f) {
        int e = errno;
        close(fd);
        *errOut = e;
        return NULL;
    }
    *errOut = 0;
    return f;
}

/* node option's optional { flag } bag → C string or NULL (caller owns) */
static const char* fs_flag_arg(int argc, MValue* args) {
    if (argc < 3 || !m_is_obj(args[2])) return NULL;
    MValue f = m_object_get(m_as_obj(args[2]), hidden_key("flag"));
    if (!m_is_string(f)) return NULL;
    return m_str_utf8dup((MString*)m_as_ptr(f));
}

/* chmod mode: a number (0o755) or an octal string ('755', '0o755') —
 * node parses string modes as octal; anything else is a TypeError. */
static mode_t fs_parse_mode(VM* vm, MValue v) {
    if (m_is_number(v)) return (mode_t)llround(m_as_double(v));
    if (m_is_string(v)) {
        char* s = m_str_utf8dup((MString*)m_as_ptr(v));
        const char* p = s;
        if (p[0] == '0' && (p[1] == 'o' || p[1] == 'O')) p += 2;
        char* end = NULL;
        unsigned long m = strtoul(p, &end, 8);
        if (end == p || (end && *end && !(*end == ' ' || *end == '\n'))) {
            free(s);
            m_throw_named(vm, "TypeError", "mode string must be octal (e.g. '755')");
        }
        free(s);
        return (mode_t)m;
    }
    m_throw_named(vm, "TypeError", "mode must be a number or an octal string");
    return 0; /* unreachable */
}

/* options-bag { mode } → mode_t, falling back to dflt. Node applies the
 * mode only at creation; the caller passes it to open/mkdir, which is
 * exactly where it binds. A present-but-invalid mode is a TypeError,
 * same as chmodSync's parse law. */
static mode_t fs_mode_arg(VM* vm, int argc, MValue* args, uint32_t idx,
                          mode_t dflt) {
    if (argc <= (int)idx || !m_is_obj(args[idx])) return dflt;
    MValue v = m_object_get(m_as_obj(args[idx]), hidden_key("mode"));
    if (v == M_UNDEFINED || v == M_NULL) return dflt;
    return fs_parse_mode(vm, v);
}

/* copy one regular file. M_UNDEFINED on success, otherwise a ready
 * error object with `.code` (the bundle's getErrorCode() reads it).
 * excl → fail with EEXIST when dest exists. */
static MValue fs_copy_file(VM* vm, const char* src, const char* dest,
                           int excl) {
    struct stat st;
    if (stat(src, &st) != 0)
        return make_fs_error(vm, fs_code_for_errno(errno),
                             "copyfile '%s' -> '%s' failed", src, dest);
    if (!S_ISREG(st.st_mode))
        return make_fs_error(vm, S_ISDIR(st.st_mode) ? "EISDIR" : "EINVAL",
                             "copyfile '%s': not a regular file", src);
    uint8_t* buf = NULL;
    uint64_t n = 0;
    MValue err = read_file_bytes(vm, src, &buf, &n);
    if (m_is_obj(err)) return err; /* already a proper error object */
    int fd = open(dest, O_WRONLY | O_CREAT | (excl ? O_EXCL : O_TRUNC), 0666);
    if (fd < 0) {
        int e = errno;
        free(buf);
        return make_fs_error(vm, fs_code_for_errno(e),
                             "copyfile '%s' -> '%s' failed", src, dest);
    }
    ssize_t w = write(fd, buf, (size_t)n);
    int writeErr = w < 0 ? errno : 0;
    close(fd);
    free(buf);
    if (w < 0)
        return make_fs_error(vm, fs_code_for_errno(writeErr),
                             "copyfile '%s' -> '%s' failed", src, dest);
    return M_UNDEFINED;
}

/* — sync fs — */

static MValue native_fs_exists_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "existsSync expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    int rc = access(p, F_OK);
    free(p);
    return rc == 0 ? M_TRUE : M_FALSE;
}

static int mkdir_p(const char* path, mode_t mode) {
    char* buf = strdup(path);
    if (!buf) m_fatal("out of memory");
    size_t len = strlen(buf);
    if (len && buf[len - 1] == '/') buf[len - 1] = '\0';
    for (char* p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, mode) != 0 && errno != EEXIST) {
                int err = errno;
                free(buf);
                errno = err;
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(buf, mode) != 0 && errno != EEXIST) {
        int err = errno;
        free(buf);
        errno = err;
        return -1;
    }
    free(buf);
    return 0;
}

static MValue native_fs_mkdir_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "mkdirSync expects a path");
    int recursive = 0;
    if (argc >= 2 && m_is_obj(args[1])) {
        MValue r = m_object_get(m_as_obj(args[1]), hidden_key("recursive"));
        recursive = (r == M_TRUE);
    }
    mode_t mode = fs_mode_arg(vm, argc, args, 1, 0755);
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    int rc = recursive ? mkdir_p(p, mode) : mkdir(p, mode);
    int err = errno;
    if (rc != 0) {
        MValue e = make_fs_error(vm, err == EEXIST ? "EEXIST" : "ENOENT",
                                 "mkdir '%s' failed", p);
        free(p);
        m_throw(vm, e);
    }
    free(p);
    return M_UNDEFINED;
}

static MValue native_fs_readdir_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "readdirSync expects a path");
    int withFileTypes = 0;
    if (argc >= 2 && m_is_obj(args[1])) {
        MValue r = m_object_get(m_as_obj(args[1]), hidden_key("withFileTypes"));
        withFileTypes = (r == M_TRUE);
    }
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    int err = 0;
    MArray* out = fs_readdir_list(vm, p, withFileTypes, &err);
    if (!out) {
        const char* code = fs_code_for_errno(err);
        MValue e = make_fs_error(vm, code, "scandir '%s' failed", p);
        free(p);
        m_throw(vm, e);
    }
    free(p);
    return m_arr_value(out);
}

static MValue read_file_bytes(VM* vm, const char* path, uint8_t** out, uint64_t* outLen) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        int err = errno;
        *out = NULL;
        *outLen = 0;
        return make_fs_error(vm, err == ENOENT ? "ENOENT" : "EACCES",
                             "cannot open '%s'", path);
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        *out = NULL;
        *outLen = 0;
        return make_fs_error(vm, "EINVAL", "cannot seek '%s'", path);
    }
    long size = ftell(f);
    rewind(f);
    uint8_t* buf = malloc((size_t)size + 1);
    if (!buf) m_fatal("out of memory");
    size_t n = fread(buf, 1, (size_t)size, f);
    fclose(f);
    *out = buf;
    *outLen = (uint64_t)n;
    return M_UNDEFINED; /* sentinel: ok (never an object) */
}

static MValue native_fs_read_file_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "readFileSync expects a path");
    int utf8 = 0;
    if (argc >= 2 && m_is_string(args[1])) {
        MString* enc = (MString*)m_as_ptr(args[1]);
        if (!str_is(enc, "utf8") && !str_is(enc, "utf-8"))
            m_throw_named(vm, "RangeError", "Only utf8 encoding is in the Mikro profile");
        utf8 = 1;
    }
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    uint8_t* buf = NULL;
    uint64_t n = 0;
    MValue err = read_file_bytes(vm, p, &buf, &n);
    free(p);
    if (m_is_obj(err)) /* an error object came back instead of bytes */
        m_throw(vm, err);
    if (utf8) {
        MString* s = m_string_new((const char*)buf, (uint32_t)n);
        free(buf);
        return m_ptr_value(s);
    }
    MValue r = m_buffer_value(m_buffer_new(m_string_latin1((const char*)buf, (uint32_t)n)));
    free(buf);
    return r;
}

static MValue native_fs_write_file_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "writeFileSync expects a path and data");
    const uint8_t* bytes;
    uint64_t len;
    data_arg(vm, args[1], &bytes, &len, "writeFileSync data");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    const char* flag = fs_flag_arg(argc, args);
    mode_t createMode = fs_mode_arg(vm, argc, args, 2, 0666);
    int err = 0;
    FILE* f = fs_fopen_flag(vm, p, flag, createMode, &err);
    free((char*)flag);
    if (!f) {
        MValue e = make_fs_error(vm, fs_code_for_errno(err),
                                 "cannot open '%s' for writing", p);
        free(p);
        m_throw(vm, e);
    }
    fwrite(bytes, 1, len, f);
    fclose(f);
    free(p);
    return M_UNDEFINED;
}

static MValue native_fs_rm_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "rmSync expects a path");
    int recursive = 0, force = 0;
    if (argc >= 2 && m_is_obj(args[1])) {
        MObject* opts = m_as_obj(args[1]);
        if (m_object_get(opts, hidden_key("recursive")) == M_TRUE) recursive = 1;
        if (m_object_get(opts, hidden_key("force")) == M_TRUE) force = 1;
    }
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    if (fs_rm_impl(p, recursive, force) != 0) {
        int err = errno;
        MValue e = make_fs_error(vm, fs_code_for_errno(err), "rm '%s' failed", p);
        free(p);
        m_throw(vm, e);
    }
    free(p);
    return M_UNDEFINED;
}

static MValue native_fs_unlink_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "unlinkSync expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    if (unlink(p) != 0) {
        int err = errno;
        MValue e = make_fs_error(vm, fs_code_for_errno(err),
                                 "unlink '%s' failed", p);
        free(p);
        m_throw(vm, e);
    }
    free(p);
    return M_UNDEFINED;
}

static MValue native_fs_access_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "accessSync expects a path");
    int mode = F_OK;
    if (argc >= 2 && m_is_number(args[1]))
        mode = (int)llround(m_as_double(args[1]));
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    if (access(p, mode) != 0) {
        int err = errno;
        MValue e = make_fs_error(vm, fs_code_for_errno(err),
                                 "access '%s' failed", p);
        free(p);
        m_throw(vm, e);
    }
    free(p);
    return M_UNDEFINED;
}

static MValue native_fs_chmod_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "chmodSync expects a path and a mode");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    mode_t mode = fs_parse_mode(vm, args[1]);
    if (chmod(p, mode) != 0) {
        int err = errno;
        MValue e = make_fs_error(vm, fs_code_for_errno(err),
                                 "chmod '%s' failed", p);
        free(p);
        m_throw(vm, e);
    }
    free(p);
    return M_UNDEFINED;
}

static MValue native_fs_rename_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]) || !m_is_string(args[1]))
        m_throw_named(vm, "TypeError", "renameSync expects oldPath and newPath");
    char* from = path_copy(vm, (MString*)m_as_ptr(args[0]));
    char* to = path_copy(vm, (MString*)m_as_ptr(args[1]));
    if (rename(from, to) != 0) {
        int err = errno;
        MValue e = make_fs_error(vm, fs_code_for_errno(err),
                                 "rename '%s' to '%s' failed", from, to);
        free(from);
        free(to);
        m_throw(vm, e);
    }
    free(from);
    free(to);
    return M_UNDEFINED;
}

static MValue native_fs_copy_file_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]) || !m_is_string(args[1]))
        m_throw_named(vm, "TypeError", "copyFileSync expects src and dest");
    int excl = 0;
    if (argc >= 3 && m_is_number(args[2]))
        excl = ((int)llround(m_as_double(args[2])) & 1) ? 1 : 0; /* COPYFILE_EXCL */
    char* src = path_copy(vm, (MString*)m_as_ptr(args[0]));
    char* dest = path_copy(vm, (MString*)m_as_ptr(args[1]));
    MValue err = fs_copy_file(vm, src, dest, excl);
    free(src);
    free(dest);
    if (m_is_obj(err)) m_throw(vm, err);
    return M_UNDEFINED;
}

static MValue native_fs_append_file_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "appendFileSync expects a path and data");
    const uint8_t* bytes;
    uint64_t len;
    data_arg(vm, args[1], &bytes, &len, "appendFileSync data");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    mode_t createMode = fs_mode_arg(vm, argc, args, 2, 0666);
    int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, createMode);
    if (fd < 0) {
        int err = errno;
        MValue e = make_fs_error(vm, fs_code_for_errno(err),
                                 "cannot open '%s' for appending", p);
        free(p);
        m_throw(vm, e);
    }
    ssize_t w = write(fd, bytes, (size_t)len);
    int werr = w < 0 ? errno : 0;
    close(fd);
    free(p);
    if (w < 0)
        m_throw(vm, make_fs_error(vm, fs_code_for_errno(werr),
                                  "append '%s' failed", "file"));
    return M_UNDEFINED;
}

static MValue native_fs_stat_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "statSync expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    struct stat st;
    if (stat(p, &st) != 0) {
        int err = errno;
        MValue e = make_fs_error(vm, err == ENOENT ? "ENOENT" : "EACCES",
                                 "stat '%s' failed", p);
        free(p);
        m_throw(vm, e);
    }
    free(p);
    return m_obj_value(stat_object(vm, &st));
}

/* — fs/promises (synchronous I/O, settled promises) —
 * Contract: promises even for sync work; failures are rejections carrying
 * .code — never synchronous throws (the bundle relies on `.catch()` on
 * these promises, e.g. `unlink(p).catch(() => void 0)`). */

static MValue native_fsp_readdir(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "readdir expects a path");
    int withFileTypes = 0;
    if (argc >= 2 && m_is_obj(args[1]))
        withFileTypes = (m_object_get(m_as_obj(args[1]),
                                      hidden_key("withFileTypes")) == M_TRUE);
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    int err = 0;
    MArray* out = fs_readdir_list(vm, p, withFileTypes, &err);
    free(p);
    if (!out)
        return fs_rejection(vm, fs_code_for_errno(err), "scandir failed");
    return promise_settled(vm, m_arr_value(out));
}

static MValue native_fsp_rm(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "rm expects a path");
    int recursive = 0, force = 0;
    if (argc >= 2 && m_is_obj(args[1])) {
        MObject* opts = m_as_obj(args[1]);
        recursive = (m_object_get(opts, hidden_key("recursive")) == M_TRUE);
        force = (m_object_get(opts, hidden_key("force")) == M_TRUE);
    }
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    int rc = fs_rm_impl(p, recursive, force);
    int err = errno;
    free(p);
    if (rc != 0)
        return fs_rejection(vm, fs_code_for_errno(err), "rm failed");
    return promise_settled(vm, M_UNDEFINED);
}

static MValue native_fsp_append_file(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "appendFile expects a path and data");
    const uint8_t* bytes;
    uint64_t len;
    data_arg(vm, args[1], &bytes, &len, "appendFile data");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    mode_t createMode = fs_mode_arg(vm, argc, args, 2, 0666);
    int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, createMode);
    if (fd < 0) {
        int err = errno;
        free(p);
        return fs_rejection(vm, fs_code_for_errno(err), "cannot open for appending");
    }
    ssize_t w = write(fd, bytes, (size_t)len);
    int werr = w < 0 ? errno : 0;
    close(fd);
    free(p);
    if (w < 0)
        return fs_rejection(vm, fs_code_for_errno(werr), "append failed");
    return promise_settled(vm, M_UNDEFINED);
}

static MValue native_fsp_access(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "access expects a path");
    int mode = F_OK;
    if (argc >= 2 && m_is_number(args[1]))
        mode = (int)llround(m_as_double(args[1]));
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    if (access(p, mode) != 0) {
        int err = errno;
        free(p);
        return fs_rejection(vm, fs_code_for_errno(err), "access failed");
    }
    free(p);
    return promise_settled(vm, M_UNDEFINED);
}

static MValue native_fsp_chmod(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "chmod expects a path and a mode");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    mode_t mode = fs_parse_mode(vm, args[1]);
    if (chmod(p, mode) != 0) {
        int err = errno;
        free(p);
        return fs_rejection(vm, fs_code_for_errno(err), "chmod failed");
    }
    free(p);
    return promise_settled(vm, M_UNDEFINED);
}

static MValue native_fsp_copy_file(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]) || !m_is_string(args[1]))
        m_throw_named(vm, "TypeError", "copyFile expects src and dest");
    int excl = 0;
    if (argc >= 3 && m_is_number(args[2]))
        excl = ((int)llround(m_as_double(args[2])) & 1) ? 1 : 0; /* COPYFILE_EXCL */
    char* src = path_copy(vm, (MString*)m_as_ptr(args[0]));
    char* dest = path_copy(vm, (MString*)m_as_ptr(args[1]));
    MValue err = fs_copy_file(vm, src, dest, excl);
    free(src);
    free(dest);
    if (m_is_obj(err)) {
        MPromise* pr = m_promise_new();
        m_promise_settle(vm, pr, 2, err);
        return m_promise_value(pr);
    }
    return promise_settled(vm, M_UNDEFINED);
}

static MObject* sHandleProto = NULL;

static void ensure_handle_proto(VM* vm) {
    if (sHandleProto) return;
    sHandleProto = m_object_new();
    uint32_t base = m_registry_offset(MREG_HANDLE, 0);
    const char* names[] = {"write", "writeFile", "sync", "close", "read", "stat"};
    for (uint32_t i = 0; i < 6; i++) {
        MFn* fn = m_native_fn_at(vm, base + i);
        m_native_fn_set_name(fn, names[i]);
        m_object_set(sHandleProto, hidden_key(names[i]), m_fn_value(fn));
    }
}

static MValue filehandle_object(VM* vm, int fd) {
    ensure_handle_proto(vm);
    MObject* o = m_object_new();
    o->proto = sHandleProto;
    m_object_set(o, hidden_key("\x01" "fd"), m_number_value((double)fd));
    return m_obj_value(o);
}

static int handle_fd(VM* vm, MValue thisv, const char* what) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError", "%s called on incompatible receiver", what);
    MValue d = m_object_get(m_as_obj(thisv), hidden_key("\x01" "fd"));
    if (!m_is_number(d))
        m_throw_named(vm, "TypeError", "%s called on incompatible receiver", what);
    return (int)m_as_double(d);
}

static int handle_set_fd(VM* vm, MValue thisv, int fd) {
    (void)vm;
    if (!m_is_obj(thisv)) return -1;
    m_object_set(m_as_obj(thisv), hidden_key("\x01" "fd"), m_number_value((double)fd));
    return 0;
}

static MValue native_fsp_open(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "open expects a path");
    int flags = O_RDONLY;
    if (argc >= 2 && m_is_string(args[1])) {
        MString* f = (MString*)m_as_ptr(args[1]);
        if (str_is(f, "r")) flags = O_RDONLY;
        else if (str_is(f, "r+")) flags = O_RDWR;
        else if (str_is(f, "w")) flags = O_WRONLY | O_CREAT | O_TRUNC;
        else if (str_is(f, "wx")) flags = O_WRONLY | O_CREAT | O_EXCL;
        else
            m_throw_named(vm, "RangeError",
                          "Unsupported open flags '%.*s' (r, r+, w, wx in the Mikro profile)",
                          m_str_utf8dup(f));
    }
    mode_t mode = 0666;
    if (argc >= 3 && (m_is_number(args[2]) || m_is_string(args[2])))
        mode = fs_parse_mode(vm, args[2]);
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    int fd = open(p, flags, mode);
    if (fd < 0) {
        int err = errno;
        MValue r = fs_rejection(vm, err == EEXIST ? "EEXIST"
                                  : err == ENOENT ? "ENOENT" : "EACCES",
                                err == EEXIST ? "file already exists, open '%s'"
                                              : "cannot open '%s'",
                                p);
        free(p);
        return r;
    }
    free(p);
    return promise_settled(vm, filehandle_object(vm, fd));
}

static MValue native_fsp_read_file(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "readFile expects a path");
    int utf8 = 0;
    if (argc >= 2 && m_is_string(args[1])) {
        MString* enc = (MString*)m_as_ptr(args[1]);
        if (!str_is(enc, "utf8") && !str_is(enc, "utf-8"))
            m_throw_named(vm, "RangeError", "Only utf8 encoding is in the Mikro profile");
        utf8 = 1;
    }
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    uint8_t* buf = NULL;
    uint64_t n = 0;
    MValue err = read_file_bytes(vm, p, &buf, &n);
    free(p);
    if (m_is_obj(err)) {
        MPromise* pr = m_promise_new();
        m_promise_settle(vm, pr, 2, err);
        return m_promise_value(pr);
    }
    if (utf8) {
        MString* s = m_string_new((const char*)buf, (uint32_t)n);
        free(buf);
        return promise_settled(vm, m_ptr_value(s));
    }
    MValue r = promise_settled(vm,
                               m_buffer_value(m_buffer_new(m_string_latin1((const char*)buf, (uint32_t)n))));
    free(buf);
    return r;
}

static MValue native_fsp_write_file(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "writeFile expects a path and data");
    const uint8_t* bytes;
    uint64_t len;
    data_arg(vm, args[1], &bytes, &len, "writeFile data");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    const char* flag = fs_flag_arg(argc, args);
    mode_t createMode = fs_mode_arg(vm, argc, args, 2, 0666);
    int err = 0;
    FILE* f = fs_fopen_flag(vm, p, flag, createMode, &err);
    free((char*)flag);
    if (!f) {
        MValue r = fs_rejection(vm, fs_code_for_errno(err),
                                "cannot open for writing");
        free(p);
        return r;
    }
    fwrite(bytes, 1, len, f);
    fclose(f);
    free(p);
    return promise_settled(vm, M_UNDEFINED);
}

static MValue native_fsp_rename(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]) || !m_is_string(args[1]))
        m_throw_named(vm, "TypeError", "rename expects oldPath and newPath");
    char* from = path_copy(vm, (MString*)m_as_ptr(args[0]));
    char* to = path_copy(vm, (MString*)m_as_ptr(args[1]));
    if (rename(from, to) != 0) {
        int err = errno;
        MValue r = fs_rejection(vm, err == ENOENT ? "ENOENT" : "EACCES",
                                "rename '%s' to '%s' failed", from, to);
        free(from);
        free(to);
        return r;
    }
    free(from);
    free(to);
    return promise_settled(vm, M_UNDEFINED);
}

static MValue native_fsp_unlink(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "unlink expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    if (unlink(p) != 0) {
        int err = errno;
        MValue r = fs_rejection(vm, err == ENOENT ? "ENOENT" : "EACCES",
                                "unlink '%s' failed", p);
        free(p);
        return r;
    }
    free(p);
    return promise_settled(vm, M_UNDEFINED);
}

static MValue native_fsp_mkdir(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "mkdir expects a path");
    int recursive = 0;
    if (argc >= 2 && m_is_obj(args[1]))
        recursive = (m_object_get(m_as_obj(args[1]), hidden_key("recursive")) == M_TRUE);
    mode_t mode = fs_mode_arg(vm, argc, args, 1, 0755);
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    int rc = recursive ? mkdir_p(p, mode) : mkdir(p, mode);
    if (rc != 0) {
        int err = errno;
        MValue r = fs_rejection(vm, err == EEXIST ? "EEXIST" : "ENOENT",
                                "mkdir '%s' failed", p);
        free(p);
        return r;
    }
    free(p);
    return promise_settled(vm, M_UNDEFINED);
}

static MValue native_fsp_stat(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "stat expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    struct stat st;
    if (stat(p, &st) != 0) {
        int err = errno;
        MValue r = fs_rejection(vm, err == ENOENT ? "ENOENT" : "EACCES",
                                "stat '%s' failed", p);
        free(p);
        return r;
    }
    free(p);
    return promise_settled(vm, m_obj_value(stat_object(vm, &st)));
}

/* — FileHandle natives — */

/* node's `{ bytesRead, buffer }` / `{ bytesWritten, buffer }` shape;
 * `buffer` is always the caller's own argument, like Node */
static MValue handle_rw_result(VM* vm, const char* countKey, double n,
                               MValue buffer) {
    (void)vm;
    MObject* o = m_object_new();
    m_object_set(o, hidden_key(countKey), m_number_value(n));
    m_object_set(o, hidden_key("buffer"), buffer);
    return m_obj_value(o);
}

static MValue native_handle_read(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    int fd = handle_fd(vm, thisv, "read");
    if (fd < 0) return fs_rejection(vm, "EIO", "file handle is closed");
    if (argc < 1 || !m_is_buffer(args[0]))
        m_throw_named(vm, "TypeError",
                      "read expects a Buffer as the first argument (Mikro profile bound)");
    MBuffer* buf = m_as_buffer(args[0]);
    int64_t offset = m_is_number(args[1]) ? (int64_t)llround(m_as_double(args[1])) : 0;
    int64_t length = argc >= 3 && m_is_number(args[2])
        ? (int64_t)llround(m_as_double(args[2]))
        : (int64_t)buf->data->len - offset;
    int64_t position = argc >= 4 && m_is_number(args[3])
        ? (int64_t)llround(m_as_double(args[3])) : -1;
    if (offset < 0 || length < 0 || offset + length > (int64_t)buf->data->len)
        m_throw_named(vm, "RangeError",
                      "offset and length are outside the buffer bounds");
    if (length == 0)
        return promise_settled(vm, handle_rw_result(vm, "bytesRead", 0, args[0]));
    uint8_t* tmp = malloc((size_t)length);
    if (!tmp) m_fatal("out of memory");
    ssize_t n = position >= 0 ? pread(fd, tmp, (size_t)length, (off_t)position)
                              : read(fd, tmp, (size_t)length);
    int err = errno;
    if (n < 0) {
        free(tmp);
        return fs_rejection(vm, fs_code_for_errno(err), "read failed (%d)", err);
    }
    for (ssize_t i = 0; i < n; i++) buf->data->units[offset + i] = tmp[i];
    free(tmp);
    return promise_settled(vm, handle_rw_result(vm, "bytesRead", (double)n, args[0]));
}

/* node's `write`: Buffer form `write(buffer[, offset[, length[, position]]])`
 * and string form `write(string[, position[, encoding]])` — positional
 * writes via pwrite; omitted/null position rides the fd offset */
static MValue native_handle_write(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    int fd = handle_fd(vm, thisv, "write");
    if (fd < 0) return fs_rejection(vm, "EIO", "file handle is closed");
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "write expects a buffer or string as the first argument");
    if (m_is_string(args[0])) {
        /* string form: (string[, position[, encoding]]) */
        int64_t position = argc >= 2 && m_is_number(args[1])
            ? (int64_t)llround(m_as_double(args[1])) : -1;
        if (argc >= 3 && m_is_string(args[2])) {
            MString* enc = (MString*)m_as_ptr(args[2]);
            if (!str_is(enc, "utf8"))
                m_throw_named(vm, "TypeError",
                              "write: encoding must be 'utf8' in the Mikro profile");
        }
        const uint8_t* bytes;
        uint64_t len;
        data_arg(vm, args[0], &bytes, &len, "write string");
        uint8_t* tmp = malloc(len ? (size_t)len : 1);
        if (!tmp) m_fatal("out of memory");
        memcpy(tmp, bytes, len);
        ssize_t n = position >= 0 ? pwrite(fd, tmp, (size_t)len, (off_t)position)
                                  : write(fd, tmp, (size_t)len);
        int err = errno;
        free(tmp);
        if (n < 0)
            return fs_rejection(vm, fs_code_for_errno(err), "write failed (%d)", err);
        return promise_settled(vm, handle_rw_result(vm, "bytesWritten", (double)n, args[0]));
    }
    if (!m_is_ta_source(args[0]))
        m_throw_named(vm, "TypeError",
                      "write: data must be a string, Buffer or TypedArray");
    uint32_t blen = 0;
    uint8_t* copy = m_bytes_of_ta(args[0], &blen); /* caller frees */
    int64_t offset = m_is_number(args[1]) ? (int64_t)llround(m_as_double(args[1])) : 0;
    int64_t length = argc >= 3 && m_is_number(args[2])
        ? (int64_t)llround(m_as_double(args[2]))
        : (int64_t)blen - offset;
    int64_t position = argc >= 4 && m_is_number(args[3])
        ? (int64_t)llround(m_as_double(args[3])) : -1;
    if (offset < 0 || length < 0 || offset + length > (int64_t)blen) {
        free(copy);
        m_throw_named(vm, "RangeError",
                      "offset and length are outside the buffer bounds");
    }
    ssize_t n = position >= 0 ? pwrite(fd, copy + offset, (size_t)length, (off_t)position)
                              : write(fd, copy + offset, (size_t)length);
    int err = errno;
    free(copy);
    if (n < 0)
        return fs_rejection(vm, fs_code_for_errno(err), "write failed (%d)", err);
    return promise_settled(vm, handle_rw_result(vm, "bytesWritten", (double)n, args[0]));
}

static MValue native_handle_stat(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    int fd = handle_fd(vm, thisv, "stat");
    if (fd < 0) return fs_rejection(vm, "EIO", "file handle is closed");
    struct stat st;
    if (fstat(fd, &st) != 0)
        return fs_rejection(vm, fs_code_for_errno(errno), "stat failed (%d)", errno);
    return promise_settled(vm, m_obj_value(stat_object(vm, &st)));
}

static MValue native_handle_write_file(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    int fd = handle_fd(vm, thisv, "writeFile");
    if (fd < 0) return fs_rejection(vm, "EIO", "file handle is closed");
    if (argc == 0)
        m_throw_named(vm, "TypeError", "writeFile expects data (string or Buffer)");
    const uint8_t* bytes;
    uint64_t len;
    data_arg(vm, args[0], &bytes, &len, "writeFile data");
    ssize_t w = write(fd, bytes, (size_t)len);
    if (w < 0)
        return fs_rejection(vm, "EIO", "write failed");
    return promise_settled(vm, M_UNDEFINED);
}

static MValue native_handle_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    int fd = handle_fd(vm, thisv, "sync");
    if (fd < 0) return fs_rejection(vm, "EIO", "file handle is closed");
    if (fsync(fd) != 0)
        return fs_rejection(vm, "EIO", "fsync failed");
    return promise_settled(vm, M_UNDEFINED);
}

static MValue native_handle_close(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    int fd = handle_fd(vm, thisv, "close");
    if (fd < 0) return promise_settled(vm, M_UNDEFINED);
    handle_set_fd(vm, thisv, -1);
    if (close(fd) != 0)
        return fs_rejection(vm, "EIO", "close failed");
    return promise_settled(vm, M_UNDEFINED);
}

/* — path (POSIX) — */

/* split p into "/"-separated components; returns the count */
static uint32_t split_components(const char* p, const char** segs, uint32_t* lens, uint32_t max) {
    uint32_t n = 0;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* start = p;
        while (*p && *p != '/') p++;
        if (n < max) {
            segs[n] = start;
            lens[n] = (uint32_t)(p - start);
            n++;
        }
    }
    return n;
}

/* POSIX normalize: collapse dup slashes, '.', '..' (kept for relative
 * paths, dropped above root for absolute paths), preserve trailing
 * slash. Returns a fresh MString. */
static MString* path_normalize_posix(VM* vm, MString* src) {
    char* buf = path_copy(vm, src);
    int absolute = buf[0] == '/';
    int trailing = strlen(buf) > 0 && buf[strlen(buf) - 1] == '/';
    const char* segs[512];
    uint32_t lens[512];
    uint32_t total = split_components(buf, segs, lens, 512);
    const char* out_segs[512];
    uint32_t out_lens[512];
    uint32_t top = 0;
    for (uint32_t k = 0; k < total; k++) {
        if (lens[k] == 1 && segs[k][0] == '.') continue;
        int isdd = (lens[k] == 2 && memcmp(segs[k], "..", 2) == 0);
        if (isdd) {
            if (top > 0 && !(out_lens[top - 1] == 2 && out_segs[top - 1][0] == '.'
                             && out_segs[top - 1][1] == '.')) {
                top--; /* absorb into the previous component */
                continue;
            }
            if (absolute) continue; /* .. above root: dropped (POSIX) */
        }
        out_segs[top] = segs[k];
        out_lens[top] = lens[k];
        top++;
    }
    char out[8192];
    uint32_t j = 0;
    if (absolute) out[j++] = '/';
    if (top == 0 && !absolute) {
        memcpy(out, ".", 1);
        j = 1;
    }
    for (uint32_t k = 0; k < top; k++) {
        if (k && out[j - 1] != '/') out[j++] = '/';
        if (j + out_lens[k] >= sizeof out)
            m_throw_named(vm, "RangeError", "path too long");
        memcpy(out + j, out_segs[k], out_lens[k]);
        j += out_lens[k];
        out[j] = '\0';
    }
    if (trailing && j && out[j - 1] != '/') out[j++] = '/';
    MString* r = m_string_new(out, j);
    free(buf);
    return r;
}

static MValue native_path_join(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    char acc[8192];
    uint32_t j = 0;
    for (uint32_t a = 0; a < argc; a++) {
        if (!m_is_string(args[a])) {
            if (getenv("MIKRO_ERRPOS")) {
                MString* shown = m_value_string(args[a]);
                m_throw_named(vm, "TypeError",
                              "path.join expects string segments (arg #%u was '%s')",
                              a + 1, m_str_utf8dup(shown));
            }
            m_throw_named(vm, "TypeError", "path.join expects string segments");
        }
        MString* s = (MString*)m_as_ptr(args[a]);
        if (s->len == 0) continue;
        if (j && acc[j - 1] != '/') {
            if (j < sizeof acc - 1) acc[j++] = '/';
            acc[j] = '\0';
        }
        char* seg = m_str_utf8dup(s); /* POSIX paths: the UTF-8 boundary */
        size_t sn = strlen(seg);
        if (j + sn >= sizeof acc) {
            free(seg);
            m_throw_named(vm, "RangeError", "path too long");
        }
        memcpy(acc + j, seg, sn);
        j += (uint32_t)sn;
        acc[j] = '\0';
        free(seg);
    }
    if (j == 0) {
        acc[0] = '.';
        acc[1] = '\0';
        j = 1;
    }
    MString* joined = m_string_new(acc, j);
    MString* norm = path_normalize_posix(vm, joined);
    return m_ptr_value(norm);
}

static MValue native_path_resolve(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    char out[8192];
    uint32_t j = 0;
    /* start from cwd, unless an absolute segment resets it */
    char cwd[MIKRO_PATH_MAX + 1];
    if (getcwd(cwd, sizeof cwd) == NULL) {
        memcpy(cwd, "/", 2);
    }
    memcpy(out, cwd, strlen(cwd) + 1);
    j = (uint32_t)strlen(cwd);
    for (uint32_t a = 0; a < argc; a++) {
        if (!m_is_string(args[a]))
            m_throw_named(vm, "TypeError", "path.resolve expects string segments");
        MString* s = (MString*)m_as_ptr(args[a]);
        if (s->len == 0) continue;
        char* seg = m_str_utf8dup(s); /* POSIX paths: the UTF-8 boundary */
        size_t sn = strlen(seg);
        if (seg[0] == '/') {
            memcpy(out, seg, sn);
            j = (uint32_t)sn;
            out[j] = '\0';
            free(seg);
            continue;
        }
        if (j && out[j - 1] != '/') out[j++] = '/';
        if (j + sn >= sizeof out) {
            free(seg);
            m_throw_named(vm, "RangeError", "path too long");
        }
        memcpy(out + j, seg, sn);
        j += (uint32_t)sn;
        out[j] = '\0';
        free(seg);
    }
    MString* joined = m_string_new(out, j);
    MString* norm = path_normalize_posix(vm, joined);
    return m_ptr_value(norm);
}

static MValue native_path_dirname(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "path.dirname expects a path");
    MString* s = (MString*)m_as_ptr(args[0]);
    char* p = path_copy(vm, s);
    char* slash = strrchr(p, '/');
    MString* r;
    if (!slash) r = m_string_new(".", 1);
    else if (slash == p) r = m_string_new("/", 1);
    else {
        while (slash > p && slash[-1] == '/') slash--; /* trailing slashes */
        if (slash == p) slash = p + 1;
        *slash = '\0';
        r = m_string_new(p, (uint32_t)strlen(p));
    }
    free(p);
    return m_ptr_value(r);
}

static MValue native_path_extname(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "path.extname expects a path");
    MString* s = (MString*)m_as_ptr(args[0]);
    char* p = path_copy(vm, s);
    const char* base = strrchr(p, '/');
    base = base ? base + 1 : p;
    const char* dot = strrchr(base, '.');
    if (!dot || dot == base) {
        free(p);
        return m_ptr_value(m_string_new("", 0));
    }
    MString* r = m_string_new(dot, (uint32_t)strlen(dot));
    free(p);
    return m_ptr_value(r);
}

/* node posix law, probed: basename strips trailing slashes, then the
 * final segment; an `ext` suffix strips plainly (no dot law), an exact
 * `ext === segment` strips the whole segment (node returns ""). '/' → "". */
static MValue native_path_basename(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "path.basename expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    size_t n = strlen(p);
    while (n > 0 && p[n - 1] == '/') p[--n] = '\0';
    char* seg = strrchr(p, '/');
    seg = seg ? seg + 1 : p;
    if (argc >= 2 && m_is_string(args[1])) {
        char* ext = path_copy(vm, (MString*)m_as_ptr(args[1]));
        size_t sl = strlen(seg), el = strlen(ext);
        if (el > 0 && sl >= el && !strcmp(seg + sl - el, ext))
            seg[sl - el] = '\0';
        free(ext);
    }
    MString* r = m_string_new(seg, (uint32_t)strlen(seg));
    free(p);
    return m_ptr_value(r);
}

/* node posix parse, probed: root is '/' iff absolute; trailing slashes
 * trim; dir excludes the trailing slash (root-only stays root); base is
 * the final segment; ext is the last '.' with index > 0 (else ''). */
static MValue native_path_parse(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "path.parse expects a path");
    char* s = path_copy(vm, (MString*)m_as_ptr(args[0]));
    size_t total = strlen(s);
    const char* root = (total > 0 && s[0] == '/') ? "/" : "";
    size_t end = total;
    while (end > (root[0] ? 1u : 0u) && s[end - 1] == '/') end--;
    char* trimmed = malloc(end + 1);
    if (!trimmed) m_fatal("out of memory");
    memcpy(trimmed, s, end);
    trimmed[end] = '\0';
    char* slash = strrchr(trimmed, '/');
    size_t segStart = slash ? (size_t)(slash - trimmed) + 1 : 0;
    const char* base = trimmed + segStart;
    /* dir: up to segStart, minus a trailing '/', floored at root */
    char* dir = malloc(segStart + 1);
    if (!dir) m_fatal("out of memory");
    memcpy(dir, trimmed, segStart);
    dir[segStart] = '\0';
    size_t dl = strlen(dir);
    size_t rootLen = root[0] ? 1 : 0;
    while (dl > rootLen && dir[dl - 1] == '/') dir[--dl] = '\0';
    char* dot = strrchr(base, '.');
    MString* extS = NULL;
    if (dot && dot != base)
        extS = m_string_new(dot, (uint32_t)strlen(dot));
    MObject* o = m_object_new();
    m_object_set(o, m_ptr_value(m_string_new("root", 4)),
                 m_ptr_value(m_string_new(root, (uint32_t)strlen(root))));
    m_object_set(o, m_ptr_value(m_string_new("dir", 3)),
                 m_ptr_value(m_string_new(dir, (uint32_t)strlen(dir))));
    m_object_set(o, m_ptr_value(m_string_new("base", 4)),
                 m_ptr_value(m_string_new(base, (uint32_t)strlen(base))));
    if (extS) {
        m_object_set(o, m_ptr_value(m_string_new("ext", 3)), m_ptr_value(extS));
    } else {
        m_object_set(o, m_ptr_value(m_string_new("ext", 3)),
                     m_ptr_value(m_string_new("", 0)));
    }
    size_t nameLen = dot && dot != base ? (size_t)(dot - base) : strlen(base);
    m_object_set(o, m_ptr_value(m_string_new("name", 4)),
                 m_ptr_value(m_string_new(base, (uint32_t)nameLen)));
    free(dir);
    free(trimmed);
    free(s);
    return m_obj_value(o);
}

/* node posix format, probed to 10 shapes: base = base, else name+ext
 * (only when one of them is present); dir = dir, else root; with no base
 * component, a bare root returns verbatim, a bare dir returns dir + '/'
 * (dir === '' returns ''); otherwise dir + '/' + base; dir === '' returns
 * base alone. */
static MValue native_path_format(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_obj(args[0]))
        m_throw_named(vm, "TypeError", "path.format expects an object");
    MObject* o = m_as_obj(args[0]);
    MValue rv = m_object_get(o, m_ptr_value(m_string_new("root", 4)));
    MValue dv = m_object_get(o, m_ptr_value(m_string_new("dir", 3)));
    MValue bv = m_object_get(o, m_ptr_value(m_string_new("base", 4)));
    MValue nv = m_object_get(o, m_ptr_value(m_string_new("name", 4)));
    MValue ev = m_object_get(o, m_ptr_value(m_string_new("ext", 3)));
    char* dir = NULL;
    if (m_is_string(dv)) dir = path_copy(vm, (MString*)m_as_ptr(dv));
    else if (m_is_string(rv)) dir = path_copy(vm, (MString*)m_as_ptr(rv));
    else dir = strdup("");
    if (!dir) m_fatal("out of memory");
    char* base = NULL;
    if (m_is_string(bv)) {
        base = path_copy(vm, (MString*)m_as_ptr(bv));
    } else if (m_is_string(nv) || m_is_string(ev)) {
        char* nm = m_is_string(nv) ? path_copy(vm, (MString*)m_as_ptr(nv)) : strdup("");
        char* ex = m_is_string(ev) ? path_copy(vm, (MString*)m_as_ptr(ev)) : strdup("");
        size_t n = strlen(nm) + strlen(ex);
        base = malloc(n + 1);
        if (!base) m_fatal("out of memory");
        snprintf(base, n + 1, "%s%s", nm, ex);
        free(nm);
        free(ex);
    }
    char* out;
    if (!base) {
        if (!m_is_string(dv)) out = strdup(dir);        /* bare root: verbatim */
        else if (dir[0] == '\0') out = strdup("");
        else {
            size_t n = strlen(dir);
            out = malloc(n + 2);
            if (!out) m_fatal("out of memory");
            memcpy(out, dir, n);
            out[n] = '/';
            out[n + 1] = '\0';
        }
    } else if (dir[0] == '\0') {
        out = strdup(base);
    } else if (!m_is_string(dv)) {
        /* bare root: dir + base, no separator (node:
         * {root:'/r', name:'n'} → '/rn'; {root:'/', base:'x'} → '/x') */
        size_t n = strlen(dir) + strlen(base);
        out = malloc(n + 1);
        if (!out) m_fatal("out of memory");
        snprintf(out, n + 1, "%s%s", dir, base);
    } else {
        size_t n = strlen(dir) + 1 + strlen(base);
        out = malloc(n + 1);
        if (!out) m_fatal("out of memory");
        snprintf(out, n + 1, "%s/%s", dir, base);
    }
    MString* r = m_string_new(out, (uint32_t)strlen(out));
    free(out);
    free(dir);
    free(base);
    return m_ptr_value(r);
}

static MValue native_path_relative(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]) || !m_is_string(args[1]))
        m_throw_named(vm, "TypeError", "path.relative expects from and to");
    /* both sides resolved against cwd, normalized, then walked by components */
    MValue fv = native_path_resolve(vm, thisv, &args[0], 1);
    MValue tv = native_path_resolve(vm, thisv, &args[1], 1);
    MString* f = (MString*)m_as_ptr(fv);
    MString* t = (MString*)m_as_ptr(tv);
    char fbuf[MIKRO_PATH_MAX + 1], tbuf[MIKRO_PATH_MAX + 1];
    {
        char* fu = m_str_utf8dup(f);
        snprintf(fbuf, sizeof fbuf, "%s", fu);
        free(fu);
        char* tu = m_str_utf8dup(t);
        snprintf(tbuf, sizeof tbuf, "%s", tu);
        free(tu);
    }
    const char* fsegs[512];
    const char* tsegs[512];
    uint32_t flins[512], tlins[512];
    uint32_t fn = split_components(fbuf, fsegs, flins, 512);
    uint32_t tn = split_components(tbuf, tsegs, tlins, 512);
    uint32_t common = 0;
    while (common < fn && common < tn &&
           flins[common] == tlins[common] &&
           memcmp(fsegs[common], tsegs[common], flins[common]) == 0)
        common++;
    char out[8192];
    uint32_t j = 0;
    for (uint32_t k = common; k < fn; k++) {
        memcpy(out + j, "../", 3);
        j += 3;
    }
    for (uint32_t k = common; k < tn; k++) {
        if (k > common) out[j++] = '/';
        memcpy(out + j, tsegs[k], tlins[k]);
        j += tlins[k];
    }
    if (j == 0) { memcpy(out, ".", 1); j = 1; }
    /* strip the trailing '/' left by the "../" run when tn == common */
    else if (tn == common && j >= 3 && out[j - 1] == '/') j--;
    return m_ptr_value(m_string_new(out, j));
}

static MValue native_path_is_absolute(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "path.isAbsolute expects a path");
    MString* s = (MString*)m_as_ptr(args[0]);
    return s->len > 0 && s->units[0] == '/' ? M_TRUE : M_FALSE;
}

static MValue native_path_normalize(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "path.normalize expects a path");
    MString* s = (MString*)m_as_ptr(args[0]);
    return m_ptr_value(path_normalize_posix(vm, s));
}

/* — the fd-level face (0.1.7) —
 * openSync/readSync/writeSync/closeSync/fstatSync, realpathSync/
 * lstatSync/mkdtempSync/symlinkSync/readlinkSync, plus the fs/promises
 * twins. POSIX semantics; node's call shapes; errors carry node's codes
 * (make_fs_error) — never a bare crash. */

/* 'r'|'r+'|'w'|'wx' — the Mikro profile subset; a number flag passes
 * through as-is (node accepts fs.constants-style numeric flags) */
static int fs_parse_open_flags(VM* vm, MValue v, const char* what) {
    if (m_is_number(v)) return (int)llround(m_as_double(v));
    if (!m_is_string(v))
        m_throw_named(vm, "TypeError", "%s flags must be a string or a number", what);
    MString* f = (MString*)m_as_ptr(v);
    if (str_is(f, "r")) return O_RDONLY;
    if (str_is(f, "r+")) return O_RDWR;
    if (str_is(f, "w")) return O_WRONLY | O_CREAT | O_TRUNC;
    if (str_is(f, "wx")) return O_WRONLY | O_CREAT | O_EXCL;
    char* fs = m_str_utf8dup(f);
    m_throw_named(vm, "RangeError",
                  "Unsupported %s flags '%s' (Mikro profile supports r, r+, w, wx)",
                  what, fs);
    return O_RDONLY; /* unreachable */
}

static MValue native_fs_open_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "openSync expects a path");
    int flags = argc >= 2 ? fs_parse_open_flags(vm, args[1], "openSync") : O_RDONLY;
    mode_t mode = fs_mode_arg(vm, argc, args, 2, 0666);
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    int fd = open(p, flags, mode);
    int err = errno;
    if (fd < 0) {
        free(p);
        m_throw(vm, make_fs_error(vm, fs_code_for_errno(err), "open failed (%d)", err));
    }
    free(p);
    return m_number_value((double)fd);
}

static MValue native_fs_read_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 3 || !m_is_number(args[0]) || !m_is_buffer(args[1]))
        m_throw_named(vm, "TypeError",
                      "readSync expects (fd, buffer, offset[, length[, position]])");
    int fd = (int)llround(m_as_double(args[0]));
    MBuffer* buf = m_as_buffer(args[1]);
    int64_t offset = m_is_number(args[2]) ? (int64_t)llround(m_as_double(args[2])) : 0;
    int64_t length = argc >= 4 && m_is_number(args[3])
        ? (int64_t)llround(m_as_double(args[3]))
        : (int64_t)buf->data->len - offset;
    int64_t position = argc >= 5 && m_is_number(args[4])
        ? (int64_t)llround(m_as_double(args[4])) : -1;
    if (offset < 0 || length < 0 || offset + length > (int64_t)buf->data->len)
        m_throw_named(vm, "RangeError",
                      "offset and length are outside the buffer bounds");
    if (length == 0) return m_number_value(0);
    uint8_t* tmp = malloc((size_t)length);
    if (!tmp) m_fatal("out of memory");
    ssize_t n = position >= 0 ? pread(fd, tmp, (size_t)length, (off_t)position)
                              : read(fd, tmp, (size_t)length);
    int err = errno;
    if (n < 0) { free(tmp); m_throw(vm, make_fs_error(vm, fs_code_for_errno(err), "read failed (%d)", err)); }
    for (ssize_t i = 0; i < n; i++) buf->data->units[offset + i] = tmp[i];
    free(tmp);
    return m_number_value((double)n);
}

static MValue native_fs_write_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 2 || !m_is_number(args[0]))
        m_throw_named(vm, "TypeError", "writeSync expects (fd, string|Buffer[, ...])");
    int fd = (int)llround(m_as_double(args[0]));
    const uint8_t* bytes = NULL;
    uint64_t len = 0;
    int64_t position = argc >= 3 && m_is_number(args[2])
        ? (int64_t)llround(m_as_double(args[2])) : -1;
    if (m_is_string(args[1])) {
        /* string form: (fd, string[, position[, encoding]]) */
        data_arg(vm, args[1], &bytes, &len, "writeSync string");
        if (argc >= 4 && m_is_string(args[3])) {
            MString* enc = (MString*)m_as_ptr(args[3]);
            if (!str_is(enc, "utf8"))
                m_throw_named(vm, "TypeError",
                              "writeSync: encoding must be 'utf8' in the Mikro profile");
        }
        uint8_t* tmp = malloc(len ? (size_t)len : 1);
        if (!tmp) m_fatal("out of memory");
        memcpy(tmp, bytes, len);
        ssize_t n = position >= 0 ? pwrite(fd, tmp, (size_t)len, (off_t)position)
                                  : write(fd, tmp, (size_t)len);
        int err = errno;
        free(tmp);
        if (n < 0) m_throw(vm, make_fs_error(vm, fs_code_for_errno(err), "write failed (%d)", err));
        return m_number_value((double)n);
    }
    if (!m_is_buffer(args[1]))
        m_throw_named(vm, "TypeError", "writeSync: data must be a string or a Buffer");
    MBuffer* buf = m_as_buffer(args[1]);
    int64_t offset = argc >= 3 && m_is_number(args[2])
        ? (int64_t)llround(m_as_double(args[2])) : 0;
    int64_t length = argc >= 4 && m_is_number(args[3])
        ? (int64_t)llround(m_as_double(args[3]))
        : (int64_t)buf->data->len - offset;
    position = argc >= 5 && m_is_number(args[4])
        ? (int64_t)llround(m_as_double(args[4])) : -1;
    if (offset < 0 || length < 0 || offset + length > (int64_t)buf->data->len)
        m_throw_named(vm, "RangeError",
                      "offset and length are outside the buffer bounds");
    uint8_t* tmp = malloc(length ? (size_t)length : 1);
    if (!tmp) m_fatal("out of memory");
    for (int64_t i = 0; i < length; i++) tmp[i] = (uint8_t)buf->data->units[offset + i];
    ssize_t n = position >= 0 ? pwrite(fd, tmp, (size_t)length, (off_t)position)
                              : write(fd, tmp, (size_t)length);
    int err = errno;
    free(tmp);
    if (n < 0) m_throw(vm, make_fs_error(vm, fs_code_for_errno(err), "write failed (%d)", err));
    return m_number_value((double)n);
}

static MValue native_fs_close_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 1 || !m_is_number(args[0]))
        m_throw_named(vm, "TypeError", "closeSync expects a file descriptor");
    int fd = (int)llround(m_as_double(args[0]));
    if (close(fd) != 0)
        m_throw(vm, make_fs_error(vm, fs_code_for_errno(errno), "close failed (%d)", errno));
    return M_UNDEFINED;
}

static MValue native_fs_fstat_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1 || !m_is_number(args[0]))
        m_throw_named(vm, "TypeError", "fstatSync expects a file descriptor");
    struct stat st;
    if (fstat((int)llround(m_as_double(args[0])), &st) != 0)
        m_throw(vm, make_fs_error(vm, fs_code_for_errno(errno), "fstat failed (%d)", errno));
    return m_obj_value(stat_object(vm, &st));
}

static MValue native_fs_realpath_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "realpathSync expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    char* resolved = realpath(p, NULL);
    int err = errno;
    free(p);
    if (!resolved)
        m_throw(vm, make_fs_error(vm, fs_code_for_errno(err), "realpath failed (%d)", err));
    MValue r = m_ptr_value(m_string_new(resolved, (uint32_t)strlen(resolved)));
    free(resolved);
    return r;
}

static MValue native_fs_lstat_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "lstatSync expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    struct stat st;
    if (lstat(p, &st) != 0) {
        int err = errno;
        free(p);
        m_throw(vm, make_fs_error(vm, fs_code_for_errno(err), "lstat failed (%d)", err));
    }
    free(p);
    return m_obj_value(stat_object(vm, &st));
}

static MValue native_fs_mkdtemp_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "mkdtempSync expects a prefix");
    char* prefix = m_str_utf8dup((MString*)m_as_ptr(args[0]));
    size_t n = strlen(prefix);
    char* tmpl = malloc(n + 7);
    if (!tmpl) m_fatal("out of memory");
    memcpy(tmpl, prefix, n);
    memcpy(tmpl + n, "XXXXXX", 7);
    free(prefix);
    char* ret = mkdtemp(tmpl);
    int err = errno;
    if (!ret) {
        free(tmpl);
        m_throw(vm, make_fs_error(vm, fs_code_for_errno(err), "mkdtemp failed (%d)", err));
    }
    MValue r = m_ptr_value(m_string_new(ret, (uint32_t)strlen(ret)));
    free(tmpl);
    return r;
}

static MValue native_fs_symlink_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]) || !m_is_string(args[1]))
        m_throw_named(vm, "TypeError", "symlinkSync expects (target, path[, type])");
    char* target = path_copy(vm, (MString*)m_as_ptr(args[0]));
    char* path = path_copy(vm, (MString*)m_as_ptr(args[1]));
    int rc = symlink(target, path); /* 'type' is a no-op on POSIX */
    int err = errno;
    free(target);
    free(path);
    if (rc != 0)
        m_throw(vm, make_fs_error(vm, fs_code_for_errno(err), "symlink failed (%d)", err));
    return M_UNDEFINED;
}

static MValue native_fs_readlink_sync(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError", "readlinkSync expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    size_t size = 256;
    for (;;) {
        char* buf = malloc(size);
        if (!buf) m_fatal("out of memory");
        ssize_t n = readlink(p, buf, size - 1);
        int err = errno;
        if (n < 0) { free(buf); free(p); m_throw(vm, make_fs_error(vm, fs_code_for_errno(err), "readlink failed (%d)", err)); }
        if ((size_t)n < size - 1) {
            buf[n] = '\0';
            MValue r = m_ptr_value(m_string_new(buf, (uint32_t)n));
            free(buf);
            free(p);
            return r;
        }
        free(buf);
        if (size >= (size_t)1 << 20) { free(p); m_throw(vm, make_fs_error(vm, "EINVAL", "readlink: target too long")); }
        size *= 4;
    }
}

/* — fs/promises twins (settled promises; Promise.all-friendly) — */
static MValue native_fsp_realpath(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        return fs_rejection(vm, "EINVAL", "realpath expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    char* resolved = realpath(p, NULL);
    int err = errno;
    free(p);
    if (!resolved) return fs_rejection(vm, fs_code_for_errno(err), "realpath failed");
    MValue r = promise_settled(vm, m_ptr_value(m_string_new(resolved, (uint32_t)strlen(resolved))));
    free(resolved);
    return r;
}
static MValue native_fsp_lstat(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        return fs_rejection(vm, "EINVAL", "lstat expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    struct stat st;
    if (lstat(p, &st) != 0) {
        int err = errno;
        free(p);
        return fs_rejection(vm, fs_code_for_errno(err), "lstat failed");
    }
    free(p);
    return promise_settled(vm, m_obj_value(stat_object(vm, &st)));
}
static MValue native_fsp_mkdtemp(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        return fs_rejection(vm, "EINVAL", "mkdtemp expects a prefix");
    char* prefix = m_str_utf8dup((MString*)m_as_ptr(args[0]));
    size_t n = strlen(prefix);
    char* tmpl = malloc(n + 7);
    if (!tmpl) m_fatal("out of memory");
    memcpy(tmpl, prefix, n);
    memcpy(tmpl + n, "XXXXXX", 7);
    free(prefix);
    char* ret = mkdtemp(tmpl);
    int err = errno;
    if (!ret) { free(tmpl); return fs_rejection(vm, fs_code_for_errno(err), "mkdtemp failed"); }
    MValue r = promise_settled(vm, m_ptr_value(m_string_new(ret, (uint32_t)strlen(ret))));
    free(tmpl);
    return r;
}
static MValue native_fsp_symlink(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2 || !m_is_string(args[0]) || !m_is_string(args[1]))
        return fs_rejection(vm, "EINVAL", "symlink expects (target, path[, type])");
    char* target = path_copy(vm, (MString*)m_as_ptr(args[0]));
    char* path = path_copy(vm, (MString*)m_as_ptr(args[1]));
    int rc = symlink(target, path); /* 'type' is a no-op on POSIX */
    int err = errno;
    free(target);
    free(path);
    if (rc != 0) return fs_rejection(vm, fs_code_for_errno(err), "symlink failed");
    return promise_settled(vm, M_UNDEFINED);
}
static MValue native_fsp_readlink(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || !m_is_string(args[0]))
        return fs_rejection(vm, "EINVAL", "readlink expects a path");
    char* p = path_copy(vm, (MString*)m_as_ptr(args[0]));
    size_t size = 256;
    for (;;) {
        char* buf = malloc(size);
        if (!buf) m_fatal("out of memory");
        ssize_t n = readlink(p, buf, size - 1);
        int err = errno;
        if (n < 0) { free(buf); free(p); return fs_rejection(vm, fs_code_for_errno(err), "readlink failed"); }
        if ((size_t)n < size - 1) {
            buf[n] = '\0';
            MValue r = promise_settled(vm, m_ptr_value(m_string_new(buf, (uint32_t)n)));
            free(buf);
            free(p);
            return r;
        }
        free(buf);
        if (size >= (size_t)1 << 20) { free(p); return fs_rejection(vm, "EINVAL", "readlink target too long"); }
        size *= 4;
    }
}

/* — registry tables + module namespaces — */

static const MNativeEntry kFsNatives[] = {
    {"existsSync", native_fs_exists_sync},
    {"mkdirSync", native_fs_mkdir_sync},
    {"readdirSync", native_fs_readdir_sync},
    {"readFileSync", native_fs_read_file_sync},
    {"writeFileSync", native_fs_write_file_sync},
    {"rmSync", native_fs_rm_sync},
    {"statSync", native_fs_stat_sync},
    {"unlinkSync", native_fs_unlink_sync},
    {"accessSync", native_fs_access_sync},
    {"chmodSync", native_fs_chmod_sync},
    {"renameSync", native_fs_rename_sync},
    {"copyFileSync", native_fs_copy_file_sync},
    {"appendFileSync", native_fs_append_file_sync},
    {"openSync", native_fs_open_sync},
    {"readSync", native_fs_read_sync},
    {"writeSync", native_fs_write_sync},
    {"closeSync", native_fs_close_sync},
    {"fstatSync", native_fs_fstat_sync},
    {"realpathSync", native_fs_realpath_sync},
    {"lstatSync", native_fs_lstat_sync},
    {"mkdtempSync", native_fs_mkdtemp_sync},
    {"symlinkSync", native_fs_symlink_sync},
    {"readlinkSync", native_fs_readlink_sync},
};

static const MNativeEntry kFsPromisesNatives[] = {
    {"open", native_fsp_open},
    {"readFile", native_fsp_read_file},
    {"writeFile", native_fsp_write_file},
    {"rename", native_fsp_rename},
    {"unlink", native_fsp_unlink},
    {"mkdir", native_fsp_mkdir},
    {"stat", native_fsp_stat},
    {"readdir", native_fsp_readdir},
    {"rm", native_fsp_rm},
    {"appendFile", native_fsp_append_file},
    {"access", native_fsp_access},
    {"chmod", native_fsp_chmod},
    {"copyFile", native_fsp_copy_file},
    {"realpath", native_fsp_realpath},
    {"lstat", native_fsp_lstat},
    {"mkdtemp", native_fsp_mkdtemp},
    {"symlink", native_fsp_symlink},
    {"readlink", native_fsp_readlink},
};

static const MNativeEntry kPathNatives[] = {
    {"join", native_path_join},
    {"resolve", native_path_resolve},
    {"dirname", native_path_dirname},
    {"extname", native_path_extname},
    {"relative", native_path_relative},
    {"isAbsolute", native_path_is_absolute},
    {"normalize", native_path_normalize},
    {"basename", native_path_basename},
    {"parse", native_path_parse},
    {"format", native_path_format},
};

static const MNativeEntry kCipherMethodsNatives[] = {
    {"update", native_cipher_update},
    {"final", native_cipher_final},
    {"getAuthTag", native_cipher_get_auth_tag},
    {"setAuthTag", native_cipher_set_auth_tag},
    {"setAAD", native_cipher_set_aad},
};

/* crypto.timingSafeEqual — the
 * constant-time byte comparison (demand: every HMAC-verify package in
 * the suite calls it; node's refusal text for mismatched lengths
 * probed). Buffers and Uint8Arrays share the buffer kind (the
 * documented same-kind deviation) */
static MValue native_timing_safe_equal(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)thisv;
    if (argc < 2 || !m_is_ta_source(args[0]) || !m_is_ta_source(args[1]))
        m_throw_named(vm, "TypeError",
                      "crypto.timingSafeEqual requires two "
                      "TypedArray or Buffer arguments");
    uint32_t an = 0, bn = 0;
    uint8_t* ab = m_bytes_of_ta(args[0], &an);
    uint8_t* bb = m_bytes_of_ta(args[1], &bn);
    if (an != bn) {
        free(ab); free(bb);
        m_throw_named(vm, "TypeError",
                      "Input buffers must have the same byte length");
    }
    unsigned diff = 0;
    for (uint32_t i = 0; i < an; i++)
        diff |= (unsigned)(ab[i] ^ bb[i]);
    free(ab); free(bb);
    return diff == 0 ? M_TRUE : M_FALSE;
}

/* crypto.randomUUID — the RFC-4122 v4
 * mint (16 random bytes, the version/variant bits set); every logging
 * and tracing package stamps its output rows with it */
static MValue native_random_uuid(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    (void)vm; (void)thisv; (void)args; (void)argc;
    unsigned char b[16];
    FILE* ur = fopen("/dev/urandom", "rb");
    if (!ur) m_fatal("crypto.randomUUID: /dev/urandom failed");
    if (fread(b, 1, 16, ur) != 16) m_fatal("crypto.randomUUID: short read");
    fclose(ur);
    b[6] = (unsigned char)((b[6] & 0x0f) | 0x40); /* version 4 */
    b[8] = (unsigned char)((b[8] & 0x3f) | 0x80); /* variant 10x */
    char out[37];
    static const char hx[] = "0123456789abcdef";
    int o = 0;
    for (int i = 0; i < 16; i++) {
        out[o++] = hx[b[i] >> 4];
        out[o++] = hx[b[i] & 15];
        if (i == 3 || i == 5 || i == 7 || i == 9) out[o++] = '-';
    }
    out[36] = '\0';
    return m_ptr_value(m_string_new(out, 36));
}

static const MNativeEntry kCryptoNatives[] = {
    {"createHash", native_create_hash},
    {"createHmac", native_create_hmac},
    {"randomBytes", native_random_bytes},
    {"randomFillSync", native_random_fill_sync},
    {"getRandomValues", native_get_random_values},
    {"createCipheriv", native_create_cipheriv_impl},
    {"createDecipheriv", native_create_decipheriv_impl},
    {"scryptSync", native_scrypt_sync},
    {"timingSafeEqual", native_timing_safe_equal},
    {"randomUUID", native_random_uuid},
};

static const MNativeEntry kHashNatives[] = {
    {"update", native_hash_update},
    {"digest", native_hash_digest},
};

static const MNativeEntry kDirentNatives[] = {
    {"isFile", native_dirent_is_file},
    {"isDirectory", native_dirent_is_directory},
};

static const MNativeEntry kHandleNatives[] = {
    {"write", native_handle_write},
    {"writeFile", native_handle_write_file},
    {"sync", native_handle_sync},
    {"close", native_handle_close},
    {"read", native_handle_read},
    {"stat", native_handle_stat},
};

static const MNativeEntry kStatNatives[] = {
    {"isFile", native_stat_is_file},
    {"isDirectory", native_stat_is_directory},
};

const MNativeEntry* m_fs_natives(uint32_t* count) {
    *count = sizeof kFsNatives / sizeof kFsNatives[0];
    return kFsNatives;
}
const MNativeEntry* m_fs_promises_natives(uint32_t* count) {
    *count = sizeof kFsPromisesNatives / sizeof kFsPromisesNatives[0];
    return kFsPromisesNatives;
}
const MNativeEntry* m_path_natives(uint32_t* count) {
    *count = sizeof kPathNatives / sizeof kPathNatives[0];
    return kPathNatives;
}
const MNativeEntry* m_cipher_methods_natives(uint32_t* count) {
    *count = sizeof kCipherMethodsNatives / sizeof kCipherMethodsNatives[0];
    return kCipherMethodsNatives;
}
const MNativeEntry* m_crypto_natives(uint32_t* count) {
    *count = sizeof kCryptoNatives / sizeof kCryptoNatives[0];
    return kCryptoNatives;
}
const MNativeEntry* m_hash_natives(uint32_t* count) {
    *count = sizeof kHashNatives / sizeof kHashNatives[0];
    return kHashNatives;
}
const MNativeEntry* m_dirent_natives(uint32_t* count) {
    *count = sizeof kDirentNatives / sizeof kDirentNatives[0];
    return kDirentNatives;
}
const MNativeEntry* m_handle_natives(uint32_t* count) {
    *count = sizeof kHandleNatives / sizeof kHandleNatives[0];
    return kHandleNatives;
}
const MNativeEntry* m_stat_natives(uint32_t* count) {
    *count = sizeof kStatNatives / sizeof kStatNatives[0];
    return kStatNatives;
}

typedef struct {
    const char* specifier;
    MRegId regId;
    int hasPromises; /* node:fs carries a .promises namespace prop */
} ModuleSpec;

static const ModuleSpec kModules[] = {
    {"node:fs", MREG_FS, 1},
    {"node:fs/promises", MREG_FS_PROMISES, 0},
    {"node:path", MREG_PATH, 0},
    {"node:crypto", MREG_CRYPTO, 0},
    {"node:url", MREG_URL_MODULE, 0},
    {"node:os", MREG_OS_NATIVES, 0},
    {"node:buffer", MREG_BUFFER_MODULE, 0},
    {"node:events", MREG_EVENTS_CTOR, 0},
    {"node:net", MREG_NET_MODULE, 0},
    {"node:http", MREG_HTTP_MODULE, 0},
    {"node:https", MREG_HTTPS_MODULE, 0},
    {"node:http2", MREG_HTTP2_MODULE, 0},
    {"node:tls", MREG_TLS_MODULE, 0},
    {"node:child_process", MREG_CHILD_PROCESS, 0},
    {"node:dns", MREG_DNS, 1 /* .promises */},
    {"node:dns/promises", MREG_DNS_PROMISES, 0},
    {"node:util", MREG_UTIL, 0},
    {"node:module", MREG_MODULE_PACKAGE, 0},
    {"node:readline", MREG_READLINE, 0},
    {"node:readline/promises", MREG_READLINE_PROMISES, 0},
};

static const struct { const char* code; const char* msg; } kHttpStatusCodes[] = {
    {"100", "Continue"},
    {"101", "Switching Protocols"},
    {"102", "Processing"},
    {"103", "Early Hints"},
    {"200", "OK"},
    {"201", "Created"},
    {"202", "Accepted"},
    {"203", "Non-Authoritative Information"},
    {"204", "No Content"},
    {"205", "Reset Content"},
    {"206", "Partial Content"},
    {"207", "Multi-Status"},
    {"208", "Already Reported"},
    {"226", "IM Used"},
    {"300", "Multiple Choices"},
    {"301", "Moved Permanently"},
    {"302", "Found"},
    {"303", "See Other"},
    {"304", "Not Modified"},
    {"305", "Use Proxy"},
    {"307", "Temporary Redirect"},
    {"308", "Permanent Redirect"},
    {"400", "Bad Request"},
    {"401", "Unauthorized"},
    {"402", "Payment Required"},
    {"403", "Forbidden"},
    {"404", "Not Found"},
    {"405", "Method Not Allowed"},
    {"406", "Not Acceptable"},
    {"407", "Proxy Authentication Required"},
    {"408", "Request Timeout"},
    {"409", "Conflict"},
    {"410", "Gone"},
    {"411", "Length Required"},
    {"412", "Precondition Failed"},
    {"413", "Payload Too Large"},
    {"414", "URI Too Long"},
    {"415", "Unsupported Media Type"},
    {"416", "Range Not Satisfiable"},
    {"417", "Expectation Failed"},
    {"418", "I'm a Teapot"},
    {"421", "Misdirected Request"},
    {"422", "Unprocessable Entity"},
    {"423", "Locked"},
    {"424", "Failed Dependency"},
    {"425", "Too Early"},
    {"426", "Upgrade Required"},
    {"428", "Precondition Required"},
    {"429", "Too Many Requests"},
    {"431", "Request Header Fields Too Large"},
    {"451", "Unavailable For Legal Reasons"},
    {"500", "Internal Server Error"},
    {"501", "Not Implemented"},
    {"502", "Bad Gateway"},
    {"503", "Service Unavailable"},
    {"504", "Gateway Timeout"},
    {"505", "HTTP Version Not Supported"},
    {"506", "Variant Also Negotiates"},
    {"507", "Insufficient Storage"},
    {"508", "Loop Detected"},
    {"509", "Bandwidth Limit Exceeded"},
    {"510", "Not Extended"},
    {"511", "Network Authentication Required"},
};
static const char* const kHttpMethods[] = {
    "ACL",
    "BIND",
    "CHECKOUT",
    "CONNECT",
    "COPY",
    "DELETE",
    "GET",
    "HEAD",
    "LINK",
    "LOCK",
    "M-SEARCH",
    "MERGE",
    "MKACTIVITY",
    "MKCALENDAR",
    "MKCOL",
    "MOVE",
    "NOTIFY",
    "OPTIONS",
    "PATCH",
    "POST",
    "PROPFIND",
    "PROPPATCH",
    "PURGE",
    "PUT",
    "QUERY",
    "REBIND",
    "REPORT",
    "SEARCH",
    "SOURCE",
    "SUBSCRIBE",
    "TRACE",
    "UNBIND",
    "UNLINK",
    "UNLOCK",
    "UNSUBSCRIBE",
};
static MValue sModuleNs[sizeof kModules / sizeof kModules[0]];

int m_module_index_n(const char* bytes, uint32_t len) {
    for (size_t i = 0; i < sizeof kModules / sizeof kModules[0]; i++)
        if (strlen(kModules[i].specifier) == len &&
            memcmp(kModules[i].specifier, bytes, len) == 0) return (int)i;
    /* bare specifiers (`from"crypto"`) resolve to the node: builtin —
     * esbuild --platform=node emits them for externalized builtins */
    if (len + 5 <= sizeof("node:") + 5 + 64 &&
        len >= 2 && memcmp(bytes, "node:", 5) != 0) {
        char buf[5 + 64];
        memcpy(buf, "node:", 5);
        memcpy(buf + 5, bytes, len);
        buf[5 + len] = '\0';
        return m_module_index_n(buf, len + 5);
    }
    return -1;
}

int m_module_index(const char* specifier) {
    return m_module_index_n(specifier, (uint32_t)strlen(specifier));
}

MValue m_module_namespace(int idx) { return sModuleNs[idx]; }
uint32_t m_module_count(void) { return (uint32_t)(sizeof kModules / sizeof kModules[0]); }
const char* m_module_specifier(int idx) { return kModules[idx].specifier; }

/* Build the four namespace objects once at runtime init; namespaces are
 * plain objects whose props are native fns — the same dynamic dispatch as
 * every global constructor. node:fs gains `.promises` (the fs.promises
 * pattern many bundles use). */
void m_module_namespaces_init(VM* vm) {
    static int done = 0;
    if (done) return;
    done = 1;
    for (size_t i = 0; i < sizeof kModules / sizeof kModules[0]; i++) {
        const ModuleSpec* spec = &kModules[i];
        uint32_t n;
        const MNativeEntry* ents = m_registry_table(spec->regId, &n);
        MObject* ns = m_object_new();
        for (uint32_t k = 0; k < n; k++) {
            uint32_t idx = m_registry_offset(spec->regId, k);
            MFn* fn = m_native_fn_at(vm, idx);
            m_native_fn_set_name(fn, ents[k].name);
            m_object_set(ns, hidden_key(ents[k].name), m_fn_value(fn));
        }
        sModuleNs[i] = m_obj_value(ns);
    }
    /* node:fs.promises */
    {
        MObject* fs = m_as_obj(sModuleNs[0]);
        m_object_set(fs, hidden_key("promises"), sModuleNs[1]);
    }
    /* node:dns.promises — same pattern; the bare `dns` specifier resolves
     * here too (m_module_index_n retries with a node: prefix) */
    {
        for (size_t i = 0; i < sizeof kModules / sizeof kModules[0]; i++)
            if (strcmp(kModules[i].specifier, "node:dns") == 0) {
                m_object_set(m_as_obj(sModuleNs[i]), hidden_key("promises"),
                             sModuleNs[i + 1]);
                break;
            }
    }
    /* node:url re-exports the global URL / URLSearchParams ctors —
     * identical fn values, so `import {URL} from "node:url"` is the
     * same constructor as the global */
    {
        for (size_t i = 0; i < sizeof kModules / sizeof kModules[0]; i++) {
            if (strcmp(kModules[i].specifier, "node:url") != 0 &&
                strcmp(kModules[i].specifier, "node:buffer") != 0 &&
                strcmp(kModules[i].specifier, "node:events") != 0) continue;
            if (strcmp(kModules[i].specifier, "node:events") == 0) {
                MObject* nsev = m_as_obj(sModuleNs[i]);
                /* shared methods proto from the registry — method identity
                 * is the same MFn the ctor's OP_NEW wiring uses */
                MObject* methods = m_object_new();
                uint32_t mn;
                const MNativeEntry* ments = m_registry_table(MREG_EVENTS_METHODS, &mn);
                for (uint32_t k = 0; k < mn; k++) {
                    MFn* mfn = m_native_fn_at(vm, m_registry_offset(MREG_EVENTS_METHODS, k));
                    m_native_fn_set_name(mfn, ments[k].name);
                    m_object_set(methods,
                                 m_ptr_value(m_string_new(ments[k].name,
                                                          (uint32_t)strlen(ments[k].name))),
                                 m_fn_value(mfn));
                }
                ee_set_methods_proto(methods);
                MFn* ctor = m_native_fn_at(vm, m_registry_offset(MREG_EVENTS_CTOR, 0));
                m_native_fn_set_name(ctor, "EventEmitter");
                FnProp* p = m_fnprops_attach(vm, ctor);
                p->proto = methods;
                m_object_set(nsev, m_ptr_value(m_string_new("EventEmitter", 12)),
                             m_fn_value(ctor));
                continue;
            }
            if (strcmp(kModules[i].specifier, "node:buffer") == 0) {
                MObject* nsbuf = m_as_obj(sModuleNs[i]);
                int gi = host_global_index("Buffer");
                if (gi >= 0)
                    m_object_set(nsbuf, m_ptr_value(m_string_new("Buffer", 6)),
                                 m_vm_global_at(vm, gi));
                continue;
            }
            MObject* nsurl = m_as_obj(sModuleNs[i]);
            int gi = host_global_index("URL");
            if (gi >= 0)
                m_object_set(nsurl, m_ptr_value(m_string_new("URL", 3)), m_vm_global_at(vm, gi));
            gi = host_global_index("URLSearchParams");
            if (gi >= 0)
                m_object_set(nsurl, m_ptr_value(m_string_new("URLSearchParams", 15)),
                             m_vm_global_at(vm, gi));
        }
    }
    /* net/http proto construction (needs the ee methods proto) */
    m_net_init(vm);
    /* fetch: Response/Headers/AbortController protos (own module) */
    m_fetch_init(vm);
    /* path constants */
    {
        MObject* path = m_as_obj(sModuleNs[2]);
        m_object_set(path, hidden_key("sep"), m_ptr_value(m_string_new("/", 1)));
        m_object_set(path, hidden_key("delimiter"), m_ptr_value(m_string_new(":", 1)));
    }
    /* os constants — EOL is a string value, devNull a plain string */
    {
        for (size_t i = 0; i < sizeof kModules / sizeof kModules[0]; i++)
            if (strcmp(kModules[i].specifier, "node:os") == 0) {
                MObject* osNs = m_as_obj(sModuleNs[i]);
                m_object_set(osNs, hidden_key("EOL"),
                             m_ptr_value(m_string_new("\n", 1)));
                m_object_set(osNs, hidden_key("devNull"),
                             m_ptr_value(m_string_new("/dev/null", 9)));
                break;
            }
    }
    /* fs constants — platform-true values straight from fcntl.h */
    {
        for (size_t i = 0; i < sizeof kModules / sizeof kModules[0]; i++)
            if (strcmp(kModules[i].specifier, "node:fs") == 0) {
                MObject* fsNs = m_as_obj(sModuleNs[i]);
                MObject* fsc = m_object_new();
                static const struct { const char* k; long v; } kFsC[] = {
                    {"COPYFILE_EXCL", 1},
                    {"F_OK", F_OK}, {"R_OK", R_OK}, {"W_OK", W_OK}, {"X_OK", X_OK},
                    {"O_RDONLY", O_RDONLY}, {"O_WRONLY", O_WRONLY}, {"O_RDWR", O_RDWR},
                    {"O_CREAT", O_CREAT}, {"O_EXCL", O_EXCL}, {"O_TRUNC", O_TRUNC},
                    {"O_APPEND", O_APPEND},
#ifdef O_DIRECTORY
                    {"O_DIRECTORY", O_DIRECTORY},
#endif
#ifdef O_NOFOLLOW
                    {"O_NOFOLLOW", O_NOFOLLOW},
#endif
#ifdef O_NONBLOCK
                    {"O_NONBLOCK", O_NONBLOCK},
#endif
                };
                for (size_t j = 0; j < sizeof kFsC / sizeof kFsC[0]; j++)
                    m_object_set(fsc, hidden_key(kFsC[j].k),
                                 m_number_value((double)kFsC[j].v));
                m_object_set(fsNs, hidden_key("constants"), m_obj_value(fsc));
                break;
            }
    }
    /* http constants — STATUS_CODES (object) and METHODS (array) */
    {
        for (size_t i = 0; i < sizeof kModules / sizeof kModules[0]; i++)
            if (strcmp(kModules[i].specifier, "node:http") == 0 ||
                strcmp(kModules[i].specifier, "node:https") == 0) {
                MObject* httpNs = m_as_obj(sModuleNs[i]);
                if (!httpNs) continue;
                MObject* sc = m_object_new();
                for (size_t j = 0; j < sizeof kHttpStatusCodes / sizeof kHttpStatusCodes[0]; j++)
                    m_object_set(sc, hidden_key(kHttpStatusCodes[j].code),
                                 m_ptr_value(m_string_new(kHttpStatusCodes[j].msg,
                                        (uint32_t)strlen(kHttpStatusCodes[j].msg))));
                m_object_set(httpNs, hidden_key("STATUS_CODES"), m_obj_value(sc));
                MArray* ma = m_array_new();
                for (size_t j = 0; j < sizeof kHttpMethods / sizeof kHttpMethods[0]; j++)
                    m_array_set(ma, ma->len,
                                m_ptr_value(m_string_new(kHttpMethods[j],
                                                         (uint32_t)strlen(kHttpMethods[j]))));
                m_object_set(httpNs, hidden_key("METHODS"), m_arr_value(ma));
            }
    }
}

/* — GC integration: loaded module namespaces are roots (import binds
 * them once); the cipher context owns a plain ciphertext buffer freed
 * at sweep — */
static void fin_cipher(void* self) {
    MCipher* c = self;
    free(c->ct);
    free(c->pending);
}

static void roots_modules(void) {
    for (size_t i = 0; i < sizeof kModules / sizeof kModules[0]; i++)
        gc_mark_v(sModuleNs[i]);
    /* the lazily-minted module-family protos — GC slab singletons */
    if (sDirentProto) gc_mark_any(sDirentProto);
    if (sStatProto) gc_mark_any(sStatProto);
    if (sHandleProto) gc_mark_any(sHandleProto);
}

void modules_gc_boot(void) {
    gc_set_finalizer(GC_CIPHER, fin_cipher);
    gc_add_roots(roots_modules);
}
