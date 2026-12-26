/* obj-buffer.c — the Buffer + typed-array tier (Buffer instances,
 * ArrayBuffer, typed arrays, the ES2026 Uint8Array base64/hex tier,
 * the iterator-helper bridge, the kIterBuiltinNatives / kTypedArraySharedNatives
 * / %TypedArray% intrinsic registries and their accessors). Cut
 * split from object.c (the strata table); the corpus byte-diff
 * pins behavior. Shared cross-stratum helpers live in
 * object-internal.h. */
#include "object.h"
#include "object-internal.h"
#include "gc.h"
#include "codec.h"
#include "vm.h"
#include "host.h"
#include <math.h>
#include <strings.h>

/* — Buffer instances — */

MBuffer* m_buffer_new(MString* data) {
    MBuffer* b = gc_alloc(GC_BUFFER, sizeof *b);
    if (!b) m_fatal("out of memory");
    b->data = data;
    return b;
}
/* raw bytes -> a byte-string Buffer value (the views' interchange
 * face: socket payloads, cloned clones, crypto args) */
MValue m_buffer_from_bytes(const uint8_t* p, uint32_t n) {
    uint16_t stack_units[256] = {0}; /* zero-init: GCC -Wmaybe-uninitialized (n == 0 path) */
    uint16_t* units = n <= 256 ? stack_units
                               : malloc((size_t)n * sizeof(uint16_t));
    if (!units) m_fatal("out of memory");
    for (uint32_t i = 0; i < n; i++) units[i] = p[i];
    MString* str = m_string_units(units, n);
    if (units != stack_units) free(units);
    return m_buffer_value(m_buffer_new(str));
}

static int buf_enc(MString* enc) {
    if (!enc) return 0; /* utf8 default */
    if (m_string_eq_ascii(enc, "utf8") || m_string_eq_ascii(enc, "utf-8")) return 0;
    if (m_string_eq_ascii(enc, "base64")) return 1;
    if (m_string_eq_ascii(enc, "base64url")) return 2;
    if (m_string_eq_ascii(enc, "hex")) return 3;
    return -1;
}

/* a Buffer's byte-string holds one byte per unit; codec entry points want
 * a raw byte array — this borrows the units as bytes (caller frees) */
static char* buf_raw_bytes(MString* data) {
    char* p = malloc((size_t)data->len + 1);
    if (!p) m_fatal("out of memory");
    for (uint32_t i = 0; i < data->len; i++) p[i] = (char)(uint8_t)data->units[i];
    p[data->len] = '\0';
    return p;
}

/* Buffer.from(string[, encoding]) — utf8 (default), base64, base64url, hex;
 * Buffer.from(buffer) — a copy; Buffer.from(array|typedArray) — a byte
 * array (elements wrapped mod 256); Buffer.from(arrayBuffer) — a raw byte
 * copy (the (byteOffset, length) form is a loud profile error);
 * anything else is a hard error *//* the two statics the observed needed-surface listed but nothing exercised: the
 * observed needed-surface listed byteLength and isBuffer, but no pinned
 * test ever exercised them directly and the registry never carried them.
 * Semantics per node: utf8-only encodings (anything else is the profile's
 * loud RangeError, matching Buffer.from's rule). isBuffer answers the
 * byte-value tag — which, per deviation #22, is also what a Uint8Array carries:
 * the two ctors make the same value kind, so isBuffer(u8) is true
 * (mikro's documented deviation; node answers false) and instanceof
 * cannot distinguish the two kinds at all (both answers false). */
static MValue native_buffer_byte_length(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1 || !m_is_string(args[0]))
        m_throw_named(vm, "TypeError",
                      "Buffer.byteLength expects a string (Mikro profile)");
    MString* enc = NULL;
    if (argc > 1) {
        if (!m_is_string(args[1]))
            m_throw_named(vm, "TypeError",
                          "Buffer.byteLength encoding must be a string");
        enc = m_as_string(args[1]);
    }
    int e = buf_enc(enc);
    if (e < 0 || e != 0)
        m_throw_named(vm, "RangeError",
                      "Buffer.byteLength encoding is not supported "
                      "(utf8 only, per the Mikro profile)");
    uint32_t n = 0;
    char* owned = m_string_utf8(m_as_string(args[0]), &n);
    free(owned);
    return m_number_value((double)n);
}

static MValue native_buffer_is_buffer(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    (void)thisv;
    return (argc >= 1 && m_is_buffer(args[0])) ? M_TRUE : M_FALSE;
}

/* to-byte wrap shared by the array and typed-array arms: ToNumber ->
 * truncate toward zero -> wrap modulo 256 (NaN/±Infinity -> 0) */
static uint8_t buf_value_byte(double d) {
    if (isnan(d) || !isfinite(d)) return 0;
    d = trunc(d);
    double m = fmod(d, 256.0);
    if (m < 0) m += 256.0;
    return (uint8_t)m;
}

/* raw-byte copy for the ArrayBuffer source face:
 * Buffer.from(arrayBuffer) copies the whole store (m_bytes_of_ta's
 * contract). Caller-owned bytes, free()d here. */
static MValue buffer_from_ta_source(MValue v) {
    uint32_t n = 0;
    uint8_t* bytes = m_bytes_of_ta(v, &n);
    MValue r = m_buffer_value(m_buffer_new(m_string_latin1((const char*)bytes, n)));
    free(bytes);
    return r;
}

static MValue native_buffer_from(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Buffer.from requires a string, Buffer, Array, TypedArray or ArrayBuffer");
    if (m_is_buffer(args[0])) {
        MBuffer* b = m_as_buffer(args[0]);
        /* byte-string copy: unit-for-unit (values are 0x00-0xFF) */
        return m_buffer_value(m_buffer_new(m_string_units(b->data->units, b->data->len)));
    }
    if (m_is_arr(args[0])) {
        /* Buffer.from(array) — node-true: each element ToNumber ->
         * truncate toward zero -> wrap modulo 256 (NaN/±Infinity -> 0);
         * holes read undefined -> NaN -> 0. An encoding argument, when
         * given, is ignored (node-true). */
        MArray* list = m_as_arr(args[0]);
        uint32_t n = list->len;
        uint8_t* tmp = malloc(n ? n : 1);
        if (!tmp) m_fatal("out of memory");
        for (uint32_t i = 0; i < n; i++)
            tmp[i] = buf_value_byte(m_to_number_value(vm, m_array_get(list, i)));
        MValue r = m_buffer_value(m_buffer_new(m_string_latin1((const char*)tmp, n)));
        free(tmp);
        return r;
    }
    if (m_is_typedarray(args[0])) {
        /* node-true: typed arrays ride the same values path as arrays —
         * element ToNumber -> truncate toward zero -> wrap modulo 256
         * (NaN/±Infinity -> 0) — NOT a raw-byte copy:
         * Float64Array([1.5, NaN]) -> [1, 0], Uint16Array([0x0201]) -> [1].
         * Extra args are ignored (node-true). */
        MTypedArray* t = m_as_typedarray(args[0]);
        uint32_t n = t->length;
        uint8_t* tmp = malloc(n ? n : 1);
        if (!tmp) m_fatal("out of memory");
        for (uint32_t i = 0; i < n; i++)
            tmp[i] = buf_value_byte(m_ta_get(t, i));
        MValue r = m_buffer_value(m_buffer_new(m_string_latin1((const char*)tmp, n)));
        free(tmp);
        return r;
    }
    if (m_is_arraybuffer(args[0])) {
        if ((argc > 1 && args[1] != M_UNDEFINED) || (argc > 2 && args[2] != M_UNDEFINED))
            /* node takes (byteOffset, length) here; mikro refuses the
             * partial form loudly instead of pinning node's erratic
             * (silent-empty) corners — copy the whole buffer, subarray in JS */
            m_throw_named(vm, "RangeError",
                          "Buffer.from(arrayBuffer, byteOffset, length) is not in the Mikro profile "
                          "(copy the whole buffer, then subarray in JS)");
        return buffer_from_ta_source(args[0]);
    }
    if (!m_is_string(args[0]))
        m_throw_named(vm, "TypeError",
                      "Buffer.from requires a string, Buffer, Array, TypedArray or ArrayBuffer");
    MString* data = m_as_string(args[0]);
    MString* enc = NULL;
    if (argc > 1) {
        if (!m_is_string(args[1]))
            m_throw_named(vm, "TypeError",
                          "Buffer.from encoding must be a string");
        enc = m_as_string(args[1]);
    }
    int e = buf_enc(enc);
    if (e < 0)
        m_throw_named(vm, "RangeError",
                      "Buffer.from encoding is not supported (utf8, base64, base64url, hex)");
    if (e == 0) {
        /* encode at the boundary: string units -> UTF-8 bytes, held as a
         * byte-string (one byte per unit) inside the Buffer */
        uint32_t n = 0;
        char* utf8 = m_string_utf8(data, &n);
        MString* payload = m_string_latin1(utf8, n);
        free(utf8);
        return m_buffer_value(m_buffer_new(payload));
    }
    /* hex/base64 ride through the string's wire form (both are ASCII) */
    char* wire = m_str_utf8dup(data);
    if (e == 3) {
        size_t wl = strlen(wire);
        uint8_t* tmp = malloc(wl / 2 + 1);
        if (!tmp) { free(wire); m_fatal("out of memory"); }
        int n = hex_decode(wire, wl, tmp);
        free(wire);
        if (n < 0) { free(tmp); m_throw_named(vm, "RangeError", "Buffer.from: invalid hex string"); }
        MValue r = m_buffer_value(m_buffer_new(m_string_latin1((const char*)tmp, (uint32_t)n)));
        free(tmp);
        return r;
    }
    size_t wl = strlen(wire);
    size_t maxn = b64_decode_maxlen(wl);
    uint8_t* tmp = malloc(maxn + 1);
    if (!tmp) { free(wire); m_fatal("out of memory"); }
    size_t n = b64_decode(wire, wl, e == 2, tmp);
    free(wire);
    MValue r = m_buffer_value(m_buffer_new(m_string_latin1((const char*)tmp, (uint32_t)n)));
    free(tmp);
    return r;
}

static MValue native_buffer_toString(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_buffer(thisv))
        m_throw_named(vm, "TypeError",
                      "Method Buffer.prototype.toString called on incompatible receiver");
    MString* enc = NULL;
    if (argc > 0 && m_is_string(args[0])) enc = m_as_string(args[0]);
    MBuffer* b = m_as_buffer(thisv);
    int e = buf_enc(enc);
    if (e < 0)
        m_throw_named(vm, "RangeError",
                      "Buffer toString encoding is not supported (utf8, base64, base64url, hex)");
    char* raw = buf_raw_bytes(b->data); /* freed at every exit below */
    if (e == 0) {
        /* decode at the boundary: raw bytes read as UTF-8 -> units
         * (invalid sequences ride through m_string_new's decoder) */
        MString* out = m_string_new(raw, b->data->len);
        free(raw);
        return m_ptr_value(out);
    }
    if (e == 3) {
        char* tmp = malloc((size_t)b->data->len * 2 + 1);
        if (!tmp) { free(raw); m_fatal("out of memory"); }
        hex_encode((const uint8_t*)raw, b->data->len, tmp);
        MValue r = m_ptr_value(m_string_ascii(tmp));
        free(tmp);
        free(raw);
        return r;
    }
    char* tmp = malloc(b64_encode_len(b->data->len));
    if (!tmp) { free(raw); m_fatal("out of memory"); }
    b64_encode((const uint8_t*)raw, b->data->len, e == 2, tmp);
    MValue r = m_ptr_value(m_string_ascii(tmp));
    free(tmp);
    free(raw);
    return r;
}

/* Buffer.alloc(size[, fill[, encoding]]) — zero-filled by default (the
 * safe subset of node); fill may be a byte number (0-255, wrapped),
 * a utf8 string (bytes repeat, truncated to size), or a Buffer.
 * encoding, when given, must be 'utf8' — the Mikro profile. */
static MValue native_buffer_alloc(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1) m_throw_named(vm, "TypeError", "Buffer.alloc requires a size");
    double d = m_to_number_value(vm, args[0]);
    if (isnan(d) || d < 0 || d != trunc(d))
        m_throw_named(vm, "RangeError", "Buffer.alloc size must be a non-negative integer");
    if (d > 512.0 * 1024.0 * 1024.0)
        m_throw_named(vm, "RangeError", "Buffer.alloc size exceeds the slice ceiling");
    uint32_t n = (uint32_t)d;
    if (argc >= 3 && m_is_string(args[2])) {
        MString* enc = m_as_string(args[2]);
        if (!m_string_eq_ascii(enc, "utf8") && !m_string_eq_ascii(enc, "utf-8"))
            m_throw_named(vm, "RangeError",
                          "Buffer.alloc encoding is not supported (utf8 only, per the Mikro profile)");
    }
    uint8_t fillByte = 0;
    const uint8_t* fillBytes = NULL;
    uint64_t fillLen = 0;
    uint8_t* fillTmp = NULL;
    if (argc >= 2 && args[1] != M_UNDEFINED) {
        MValue fill = args[1];
        if (m_is_number(fill)) {
            fillByte = (uint8_t)((int)llround(m_as_double(fill)) & 0xFF);
            fillBytes = &fillByte;
            fillLen = 1;
        } else if (m_is_string(fill)) {
            uint32_t u8n = 0;
            char* u8 = m_string_utf8(m_as_string(fill), &u8n);
            fillTmp = malloc(u8n ? u8n : 1);
            if (u8n && fillTmp) memcpy(fillTmp, u8, u8n);
            free(u8);
            fillBytes = fillTmp;
            fillLen = u8n;
        } else if (m_is_buffer(fill)) {
            MBuffer* fb = m_as_buffer(fill);
            fillTmp = malloc(fb->data->len ? fb->data->len : 1);
            if (!fillTmp) m_fatal("out of memory");
            for (uint64_t i = 0; i < fb->data->len; i++)
                fillTmp[i] = (uint8_t)fb->data->units[i];
            fillBytes = fillTmp;
            fillLen = fb->data->len;
        } else {
            m_throw_named(vm, "TypeError",
                          "Buffer.alloc fill must be a number, string, or Buffer");
        }
    }
    uint8_t* buf = calloc(n + 1, 1);
    if (!buf) { free(fillTmp); m_fatal("out of memory"); }
    if (fillLen > 0)
        for (uint32_t i = 0; i < n; i++) buf[i] = fillBytes[i % fillLen];
    free(fillTmp);
    MValue r = m_buffer_from_bytes(buf, n);
    free(buf);
    return r;
}

/* Buffer.allocUnsafe(n) — zero-filled here (spec permits any prior
 * contents; zero is the safe subset) */
static MValue native_buffer_alloc_unsafe(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1) m_throw_named(vm, "TypeError", "Buffer.allocUnsafe requires a size");
    double d = m_to_number_value(vm, args[0]);
    if (isnan(d) || d < 0 || d != trunc(d))
        m_throw_named(vm, "RangeError", "Buffer.allocUnsafe size must be a non-negative integer");
    if (d > 512.0 * 1024.0 * 1024.0)
        m_throw_named(vm, "RangeError", "Buffer.allocUnsafe size exceeds the slice ceiling");
    uint32_t n = (uint32_t)d;
    char* zeros = calloc(n + 1, 1);
    if (!zeros) m_fatal("out of memory");
    MValue r = m_buffer_value(m_buffer_new(m_string_new(zeros, n)));
    free(zeros);
    return r;
}

/* Buffer.concat(list[, totalLength]) — list items must be Buffers */
static MValue native_buffer_concat(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1 || !m_is_arr(args[0]))
        m_throw_named(vm, "TypeError", "Buffer.concat requires an array of Buffers");
    MArray* list = m_as_arr(args[0]);
    double totalOverride = -1;
    if (argc >= 2 && args[1] != M_UNDEFINED) {
        totalOverride = m_to_number_value(vm, args[1]);
        if (isnan(totalOverride) || totalOverride < 0 || totalOverride != trunc(totalOverride))
            m_throw_named(vm, "RangeError", "Buffer.concat totalLength must be a non-negative integer");
    }
    uint64_t sum = 0;
    for (uint32_t i = 0; i < list->len; i++) {
        if (!m_is_buffer(list->items[i]))
            m_throw_named(vm, "TypeError", "Buffer.concat: list items must be Buffers");
        sum += m_as_buffer(list->items[i])->data->len;
    }
    if (totalOverride >= 0) {
        if (totalOverride > 512.0 * 1024.0 * 1024.0)
            m_throw_named(vm, "RangeError",
                          "Buffer.concat totalLength exceeds the slice ceiling");
        sum = (uint64_t)totalOverride; /* spec: result is exactly totalLength bytes */
    }
    if (sum > 512ull * 1024 * 1024)
        m_throw_named(vm, "RangeError",
                      "Buffer.concat total length exceeds the slice ceiling");
    /* calloc: the tail past the copied bytes is zero (node-true) */
    char* out = calloc((size_t)sum + 1, 1);
    if (!out) m_fatal("out of memory");
    uint64_t o = 0;
    for (uint32_t i = 0; i < list->len && o < sum; i++) {
        MBuffer* b = m_as_buffer(list->items[i]);
        uint64_t left = sum - o;
        uint64_t take = b->data->len < left ? b->data->len : left;
        for (uint64_t k = 0; k < take; k++)
            out[o + k] = (char)(uint8_t)b->data->units[k]; /* byte-string mode */
        o += take;
    }
    MValue r = m_buffer_value(m_buffer_new(m_string_latin1(out, (uint32_t)sum)));
    free(out);
    return r;
}

/* buf.subarray(start[, end]) — a copy (the slice has no shared-memory view
 * type yet; documented deviation). The clamps run in double space so no
 * integer cast ever sees NaN/±Infinity/large values: (int64_t) of those
 * is undefined in C and folded differently per ISA, which turned
 * subarray penalties (NaN/±Infinity starts and ends) into
 * platform-dependent slices. */
static MValue native_buffer_subarray(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_buffer(thisv))
        m_throw_named(vm, "TypeError", "Buffer.prototype.subarray called on incompatible receiver");
    MBuffer* b = m_as_buffer(thisv);
    double dlen = (double)b->data->len;
    double sd = 0, ed = dlen;
    if (argc >= 1 && args[0] != M_UNDEFINED) sd = m_to_number_value(vm, args[0]);
    if (argc >= 2 && args[1] != M_UNDEFINED) ed = m_to_number_value(vm, args[1]);
    sd = trunc(isnan(sd) ? 0 : sd);
    ed = trunc(isnan(ed) ? 0 : ed);
    if (sd < 0) sd += dlen;
    if (ed < 0) ed += dlen;
    if (sd < 0) sd = 0;
    if (sd > dlen) sd = dlen;
    if (ed > dlen) ed = dlen;
    if (sd > ed) sd = ed;
    return m_buffer_value(m_buffer_new(
        m_string_units(b->data->units + (uint32_t)sd, (uint32_t)(ed - sd))));
}

/* Buffer.prototype.equals(otherBuffer) — byte parity. otherBuffer may be
 * a Buffer or a Uint8Array (node-true: other typed arrays, DataViews and
 * ArrayBuffers refuse with node's ERR_INVALID_ARG_TYPE text). Different
 * lengths answer false without reading bytes. */
static MValue native_buffer_equals(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_buffer(thisv))
        m_throw_named(vm, "TypeError",
                      "Method Buffer.prototype.equals called on incompatible receiver");
    MValue other = argc > 0 ? args[0] : M_UNDEFINED;
    int ok = m_is_buffer(other) ||
        (m_is_typedarray(other) && m_as_typedarray(other)->elemKind == TA_UINT8);
    if (!ok) {
        char shown[192];
        if (other == M_UNDEFINED) snprintf(shown, sizeof shown, "undefined");
        else if (other == M_NULL) snprintf(shown, sizeof shown, "null");
        else if (m_is_number(other))
            snprintf(shown, sizeof shown, "type number (%g)", m_as_double(other));
        else if (m_is_string(other)) {
            char* raw = m_str_utf8dup(m_as_string(other));
            snprintf(shown, sizeof shown, "type string ('%.32s')", raw);
            free(raw);
        } else if (other == M_TRUE || other == M_FALSE)
            snprintf(shown, sizeof shown, "type boolean (%s)", other == M_TRUE ? "true" : "false");
        else if (m_is_sym(other)) snprintf(shown, sizeof shown, "type symbol");
        else if (m_is_arr(other)) snprintf(shown, sizeof shown, "an instance of Array");
        else if (m_is_typedarray(other))
            snprintf(shown, sizeof shown, "an instance of %s",
                     m_ta_kind_name(m_as_typedarray(other)->elemKind));
        else if (m_is_dataview(other)) snprintf(shown, sizeof shown, "an instance of DataView");
        else if (m_is_arraybuffer(other)) snprintf(shown, sizeof shown, "an instance of ArrayBuffer");
        else snprintf(shown, sizeof shown, "an instance of Object");
        m_throw_named(vm, "TypeError",
                      "The \"otherBuffer\" argument must be an instance of Buffer or Uint8Array. "
                      "Received %s", shown);
    }
    MBuffer* a = m_as_buffer(thisv);
    uint32_t an = a->data->len;
    const uint16_t* au = a->data->units;
    if (m_is_buffer(other)) {
        MBuffer* b = m_as_buffer(other);
        if (b->data->len != an) return M_FALSE;
        const uint16_t* bu = b->data->units;
        for (uint32_t i = 0; i < an; i++) if (au[i] != bu[i]) return M_FALSE;
        return M_TRUE;
    }
    MTypedArray* t = m_as_typedarray(other);
    if ((uint32_t)m_ta_byte_length(t) != an) return M_FALSE;
    const uint8_t* p = t->buf->bytes + t->byteOffset;
    for (uint32_t i = 0; i < an; i++) if ((uint8_t)au[i] != p[i]) return M_FALSE;
    return M_TRUE;
}

static MValue native_buffer_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "TypeError",
                  "Buffer is not a constructor (use Buffer.from, Mikro profile)");
    return M_UNDEFINED;
}

/* — the typed-array tier — ArrayBuffer is the shared byte
 * store; views carry no element storage. No detach/transfer in the
 * profile (nothing detaches); ArrayBuffer.prototype.detached is
 * permanently false. Hidden allocation order follows the spec:
 * allocate the shared buffer first, then mint the view. */
static const struct { const char* name; int size; } kTaKinds[TA_KIND_COUNT] = {
    {"Int8Array", 1}, {"Uint8Array", 1}, {"Uint8ClampedArray", 1},
    {"Int16Array", 2}, {"Uint16Array", 2}, {"Int32Array", 4},
    {"Uint32Array", 4}, {"Float32Array", 4}, {"Float64Array", 8},
};
int m_ta_kind_size(uint8_t k) { return kTaKinds[k].size; }
const char* m_ta_kind_name(uint8_t k) { return kTaKinds[k].name; }

size_t sExternalBytes;
/* the heap face for process.memoryUsage(): ArrayBuffer payloads are
 * allocated outside the managed heap, so they are reported as
 * node's `external` (Buffer/ArrayBuffer-ish external memory). */
size_t m_arraybuffer_external_bytes(void) { return sExternalBytes; }

MArrayBuffer* m_array_buffer_new(size_t byteLength) {
    MArrayBuffer* b = gc_alloc(GC_ARRAYBUFFER, sizeof *b);
    b->bytes = NULL;
    if (byteLength) {
        b->bytes = calloc(1, byteLength);
        if (!b->bytes) m_fatal("out of memory");
        sExternalBytes += byteLength;
    }
    b->byteLength = byteLength;
    b->detached = 0;
    b->named = NULL;
    b->noExtend = 0;
    b->proto = NULL;
    return b;
}
MTypedArray* m_typedarray_new(MArrayBuffer* buf, size_t byteOffset,
                              uint32_t length, uint8_t elemKind) {
    MTypedArray* t = gc_alloc(GC_TYPEDARRAY, sizeof *t);
    t->buf = buf;
    t->byteOffset = byteOffset;
    t->length = length;
    t->elemKind = elemKind;
    t->named = NULL;
    t->noExtend = 0;
    t->proto = NULL;
    return t;
}
MDataView* m_dataview_new(MArrayBuffer* buf, size_t byteOffset,
                          uint32_t byteLength) {
    MDataView* d = gc_alloc(GC_DATAVIEW, sizeof *d);
    d->buf = buf;
    d->byteOffset = byteOffset;
    d->byteLength = byteLength;
    d->named = NULL;
    d->noExtend = 0;
    d->proto = NULL;
    return d;
}
size_t m_ta_byte_length(const MTypedArray* t) {
    return (size_t)t->length * (size_t)m_ta_kind_size(t->elemKind);
}
/* view validation: byteOffset/length fit, byteOffset aligned to the
 * element size. Returns 1 and throws RangeError with the node-26 texts
 * on misuse (caller does not double-check). */
/* little-endian element load/store (the storage order; hosts are
 * little-endian and the format is normative) */
static uint64_t ta_load_le(const uint8_t* p, int size) {
    uint64_t v = 0;
    for (int i = size - 1; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}
static void ta_store_le(uint8_t* p, int size, uint64_t v) {
    for (int i = 0; i < size; i++) { p[i] = (uint8_t)(v & 0xff); v >>= 8; }
}
double m_ta_get(const MTypedArray* t, uint32_t i) {
    if (i >= t->length) return 0.0 / 0.0;
    size_t off = t->byteOffset + (size_t)i * (size_t)m_ta_kind_size(t->elemKind);
    const uint8_t* p = t->buf->bytes + off;
    switch (t->elemKind) {
        case TA_INT8: return (double)(int8_t)p[0];
        case TA_UINT8: case TA_UINT8_CLAMPED: return (double)p[0];
        case TA_INT16: return (double)(int16_t)ta_load_le(p, 2);
        case TA_UINT16: return (double)(uint16_t)ta_load_le(p, 2);
        case TA_INT32: return (double)(int32_t)ta_load_le(p, 4);
        case TA_UINT32: {
            uint32_t v = (uint32_t)ta_load_le(p, 4);
            return (double)v;
        }
        case TA_FLOAT32: {
            uint32_t bits = (uint32_t)ta_load_le(p, 4);
            float f;
            memcpy(&f, &bits, 4);
            return (double)f;
        }
        case TA_FLOAT64: {
            uint64_t bits = ta_load_le(p, 8);
            double f;
            memcpy(&f, &bits, 8);
            return f;
        }
        default: return 0.0 / 0.0;
    }
}
/* ToIntN/ToUintN: modulo 2^N wrap-around on the truncated integer */
static uint64_t ta_wrap(double d, int bits) {
    if (isnan(d)) return 0;
    double t = d >= 0.0 ? floor(d) : ceil(d);
    double m = ldexp(1.0, bits);
    double r = fmod(t, m);
    if (r < 0) r += m;
    return (uint64_t)r;
}
/* ToUint8Clamp: NaN->0, <=0->0, >=255->255, else round-half-to-even */
static uint8_t ta_clamp_u8(double d) {
    if (isnan(d) || d <= 0.0) return 0;
    if (d >= 255.0) return 255;
    double f = floor(d);
    double diff = d - f;
    if (diff < 0.5) return (uint8_t)f;
    if (diff > 0.5) return (uint8_t)(f + 1.0);
    /* exactly .5: pick the even neighbour */
    return ((uint64_t)f % 2 == 0) ? (uint8_t)f : (uint8_t)(f + 1.0);
}
void m_ta_put(MTypedArray* t, uint32_t i, double d) {
    if (i >= t->length) return; /* oob writes are silent no-ops (spec) */
    size_t off = t->byteOffset + (size_t)i * (size_t)m_ta_kind_size(t->elemKind);
    uint8_t* p = t->buf->bytes + off;
    switch (t->elemKind) {
        case TA_INT8: p[0] = (uint8_t)ta_wrap(d, 8); return;
        case TA_UINT8: p[0] = (uint8_t)ta_wrap(d, 8); return;
        case TA_UINT8_CLAMPED: p[0] = ta_clamp_u8(d); return;
        case TA_INT16: ta_store_le(p, 2, ta_wrap(d, 16)); return;
        case TA_UINT16: ta_store_le(p, 2, ta_wrap(d, 16)); return;
        case TA_INT32: ta_store_le(p, 4, ta_wrap(d, 32)); return;
        case TA_UINT32: ta_store_le(p, 4, ta_wrap(d, 32)); return;
        case TA_FLOAT32: {
            float f = (float)d;
            uint32_t bits;
            memcpy(&bits, &f, 4);
            ta_store_le(p, 4, bits);
            return;
        }
        case TA_FLOAT64: {
            uint64_t bits;
            memcpy(&bits, &d, 8);
            ta_store_le(p, 8, bits);
            return;
        }
    }
}

/* — the typed-array tier — construction, validation, natives.
 * No detach/transfer in the profile: ArrayBuffer.prototype.detached is
 * permanently false, resizable buffers are refused loudly (the options
 * second argument is ignored — mikro never resizes), and nothing detaches. */
static double ta_to_index(VM* vm, MValue v, int* isError) {
    double d = m_to_number_value(vm, v);
    if (isnan(d)) { *isError = 0; return 0; }
    double t = trunc(d); /* ToInteger first — -0.1 truncates to 0, no error */
    if (t < 0 || t > 9007199254740991.0) { *isError = 1; return 0; }
    *isError = 0;
    return t;
}
/* ================= ArrayBuffer ================= */
static MValue native_arraybuffer_ctor(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    (void)thisv;
    int bad = 0;
    double bl = 0;
    if (argc > 0) {
        bl = ta_to_index(vm, args[0], &bad);
        if (bad)
            m_throw_named(vm, "RangeError", "Invalid ArrayBuffer length");
    }
    if (bl > 268435455.0) /* 256 mb slice ceiling — profile law */
        m_throw_named(vm, "RangeError", "Invalid ArrayBuffer length: %.0f", bl);
    /* the {maxByteLength} options argument is accepted and ignored:
     * mikro never resizes (documented deviation), so the buffer is
     * simply never resizable either */
    return m_arraybuffer_value(m_array_buffer_new((size_t)bl));
}
static MValue native_arraybuffer_is_view(VM* vm, MValue thisv, MValue* args,
                                         uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc == 0) return M_FALSE;
    return (m_is_typedarray(args[0]) || m_is_dataview(args[0])) ? M_TRUE : M_FALSE;
}
static MValue native_arraybuffer_slice(VM* vm, MValue thisv, MValue* args,
                                       uint32_t argc) {
    (void)vm;
    if (!m_is_arraybuffer(thisv))
        m_throw_named(vm, "TypeError",
                      "Method ArrayBuffer.prototype.slice called on incompatible receiver");
    MArrayBuffer* src = m_as_arraybuffer(thisv);
    double startD = 0, endD = (double)src->byteLength;
    /* ToIntegerOrInfinity: NaN -> 0, truncate toward zero, then the
     * negative-from-end walk (spec GetStart/GetEndIndex) */
    if (argc > 0 && args[0] != M_UNDEFINED) {
        double v = m_to_number_value(vm, args[0]);
        if (isnan(v)) v = 0;
        v = trunc(v);
        if (v < 0) { v += (double)src->byteLength; if (v < 0) v = 0; }
        if (v > (double)src->byteLength) v = (double)src->byteLength;
        startD = v;
    }
    if (argc > 1 && args[1] != M_UNDEFINED) {
        double v = m_to_number_value(vm, args[1]);
        if (isnan(v)) v = 0;
        v = trunc(v);
        if (v < 0) { v += (double)src->byteLength; if (v < 0) v = 0; }
        if (v > (double)src->byteLength) v = (double)src->byteLength;
        endD = v;
    }
    size_t start = (size_t)startD, end = (size_t)endD;
    size_t n = end > start ? end - start : 0;
    /* ArrayBufferSpeciesCreate: SpeciesConstructor(O, %ArrayBuffer%) →
     * Construct(ctor, «newLen») → the result must be an ArrayBuffer
     * exotic (a non-Object is a TypeError; SameValue(new, O) is a
     * TypeError; new's byteLength < newLen is a TypeError) */
    MValue defAB = M_UNDEFINED;
    { int gi = host_global_index("ArrayBuffer");
      if (gi >= 0) defAB = m_vm_global_at(vm, gi); }
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue ctor = species_ctor(vm, thisv, defAB, &threw, &err);
    if (threw) m_throw(vm, err);
    MValue larg[1] = { m_number_value((double)n) };
    MValue A = m_construct_absorbing(vm, ctor, larg, 1, &threw);
    if (threw) m_throw(vm, A);
    if (!spec_is_object(A))
        m_throw_named(vm, "TypeError",
            "species result is not an Object");
    if (A == thisv)
        m_throw_named(vm, "TypeError",
            "ArrayBuffer subclass returned this from species constructor");
    if (!m_is_arraybuffer(A))
        m_throw_named(vm, "TypeError",
            "species result is not an ArrayBuffer");
    MArrayBuffer* out = m_as_arraybuffer(A);
    if ((size_t)out->byteLength < n)
        m_throw_named(vm, "TypeError",
            "Derived ArrayBuffer constructor created a buffer which was too small");
    if (n && src->bytes && out->bytes) memcpy(out->bytes, src->bytes + start, n);
    return A;
}

/* ================= DataView ================= */
static MValue native_dataview_ctor(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)thisv;
    /* spec: NewTarget is verified first — plain call is a TypeError,
     * before any argument coercion runs */
    if (!m_vm_native_construct(vm))
        m_throw_named(vm, "TypeError",
                      "Constructor DataView requires 'new'");
    if (argc == 0 || !m_is_arraybuffer(args[0]))
        m_throw_named(vm, "TypeError",
                      "First argument to DataView constructor must be an ArrayBuffer");
    MArrayBuffer* buf = m_as_arraybuffer(args[0]);
    double offD = 0, lenD = (double)buf->byteLength;
    if (argc > 1) {
        offD = m_to_number_value(vm, args[1]);
        if (isnan(offD)) offD = 0;
        int bad = 0;
        double v = ta_to_index(vm, args[1], &bad);
        if (bad) {
            m_throw_named(vm, "RangeError",
                          "Start offset %.0f is outside the bounds of the buffer",
                          m_to_number_value(vm, args[1]));
        }
        offD = v;
    }
    if (argc > 2 && args[2] != M_UNDEFINED) {
        /* spec 24.3.2.1 step 7: only an explicit undefined byteLength
         * defaults to the rest of the buffer; null coerces via ToIndex */
        int bad = 0;
        double v = ta_to_index(vm, args[2], &bad);
        if (bad)
            m_throw_named(vm, "RangeError",
                          "Invalid DataView length %.0f", m_to_number_value(vm, args[2]));
        lenD = v;
    } else if (argc > 1) {
        lenD = (double)buf->byteLength - offD;
    }
    if (offD > (double)buf->byteLength)
        m_throw_named(vm, "RangeError",
                      "Start offset %.0f is outside the bounds of the buffer", offD);
    if (lenD + offD > (double)buf->byteLength)
        m_throw_named(vm, "RangeError",
                      "Invalid DataView length %.0f", lenD);
    return m_dataview_value(m_dataview_new(buf, (size_t)offD, (uint32_t)lenD));
}
/* bounds check shared by every DataView get/set: node-26 text */
static void dv_check(VM* vm, MDataView* d, size_t byteOffset, size_t n,
                     int isWrite) {
    (void)isWrite;
    /* no byteOffset + n addition — it wraps for absurd offsets */
    if (byteOffset > (size_t)d->byteLength ||
        n > (size_t)d->byteLength - byteOffset)
        m_throw_named(vm, "RangeError",
                      "Offset is outside the bounds of the DataView");
}
static void dv_write_le(MDataView* d, size_t byteOffset,
                        size_t n, int littleEndian, uint64_t v) {
    uint8_t* p = d->buf->bytes + d->byteOffset + byteOffset;
    if (littleEndian) {
        for (size_t i = 0; i < n; i++) { p[i] = (uint8_t)(v & 0xff); v >>= 8; }
    } else {
        for (size_t i = n; i-- > 0;) { p[i] = (uint8_t)(v & 0xff); v >>= 8; }
    }
}
static uint64_t dv_read_bits(const MDataView* d, size_t byteOffset,
                             size_t n, int littleEndian) {
    const uint8_t* p = d->buf->bytes + d->byteOffset + byteOffset;
    uint64_t v = 0;
    if (littleEndian) {
        for (size_t i = n; i-- > 0;) v = (v << 8) | p[i];
    } else {
        for (size_t i = 0; i < n; i++) v = (v << 8) | p[i];
    }
    return v;
}
static double dv_read_float(const MDataView* d, size_t byteOffset,
                            size_t n, int littleEndian) {
    uint64_t bits = dv_read_bits(d, byteOffset, n, littleEndian);
    if (n == 4) {
        uint32_t b32 = (uint32_t)bits;
        float f;
        memcpy(&f, &b32, 4);
        return (double)f;
    }
    double f;
    memcpy(&f, &bits, 8);
    return f;
}
static void dv_write_float(MDataView* d, size_t byteOffset,
                           size_t n, int littleEndian, double x) {
    if (n == 4) {
        float f = (float)x;
        uint32_t b32;
        memcpy(&b32, &f, 4);
        dv_write_le(d, byteOffset, n, littleEndian, b32);
        return;
    }
    uint64_t bits;
    memcpy(&bits, &x, 8);
    dv_write_le(d, byteOffset, n, littleEndian, bits);
}
#define DV_GET(name, n, sign) \
    static MValue native_dataview_##name(VM* vm, MValue thisv, MValue* args, uint32_t argc) { \
        if (!m_is_dataview(thisv)) \
            m_throw_named(vm, "TypeError", "Method DataView.prototype." #name " called on incompatible receiver"); \
        MDataView* d = m_as_dataview(thisv); \
        double offD = m_to_number_value(vm, argc > 0 ? args[0] : M_UNDEFINED); \
        if (isnan(offD)) offD = 0; \
        offD = trunc(offD); /* ToInteger — Infinity and absurd values RangeError */ \
        if (offD < 0 || !isfinite(offD) || offD >= 18446744073709551616.0) \
            m_throw_named(vm, "RangeError", "Offset is outside the bounds of the DataView"); \
        size_t off = (size_t)offD; \
        int le = argc > 1 && m_truthy(args[1]); \
        dv_check(vm, d, off, n, 0); \
        uint64_t bits = dv_read_bits(d, off, n, le); \
        if (sign) { \
            /* two's complement: sign-extend the n-byte field (the raw */ \
            /* bytes carry the wrapped value, never a sign-magnitude pair) */ \
            int ext = 64 - 8 * n; \
            return m_number_value( \
                (double)((int64_t)(bits << ext) >> ext)); \
        } \
        return m_number_value((double)bits); \
    }
DV_GET(getInt8, 1, 1)
DV_GET(getUint8, 1, 0)
DV_GET(getInt16, 2, 1)
DV_GET(getUint16, 2, 0)
DV_GET(getInt32, 4, 1)
DV_GET(getUint32, 4, 0)
#define DV_GETF(name, n) \
    static MValue native_dataview_##name(VM* vm, MValue thisv, MValue* args, uint32_t argc) { \
        if (!m_is_dataview(thisv)) \
            m_throw_named(vm, "TypeError", "Method DataView.prototype." #name " called on incompatible receiver"); \
        MDataView* d = m_as_dataview(thisv); \
        double offD = m_to_number_value(vm, argc > 0 ? args[0] : M_UNDEFINED); \
        if (isnan(offD)) offD = 0; \
        offD = trunc(offD); /* ToInteger — Infinity and absurd values RangeError */ \
        if (offD < 0 || !isfinite(offD) || offD >= 18446744073709551616.0) \
            m_throw_named(vm, "RangeError", "Offset is outside the bounds of the DataView"); \
        size_t off = (size_t)offD; \
        int le = argc > 1 && m_truthy(args[1]); \
        dv_check(vm, d, off, n, 0); \
        return m_number_value(dv_read_float(d, off, n, le)); \
    }
DV_GETF(getFloat32, 4)
DV_GETF(getFloat64, 8)
#define DV_SET(name, n, sign) \
    static MValue native_dataview_##name(VM* vm, MValue thisv, MValue* args, uint32_t argc) { \
        if (!m_is_dataview(thisv)) \
            m_throw_named(vm, "TypeError", "Method DataView.prototype." #name " called on incompatible receiver"); \
        MDataView* d = m_as_dataview(thisv); \
        double offD = m_to_number_value(vm, argc > 0 ? args[0] : M_UNDEFINED); \
        if (isnan(offD)) offD = 0; \
        offD = trunc(offD); /* ToInteger — Infinity and absurd values RangeError */ \
        if (offD < 0 || !isfinite(offD) || offD >= 18446744073709551616.0) \
            m_throw_named(vm, "RangeError", "Offset is outside the bounds of the DataView"); \
        size_t off = (size_t)offD; \
        int le = argc > 2 && m_truthy(args[2]); \
        double v = m_to_number_value(vm, argc > 1 ? args[1] : M_UNDEFINED); \
        dv_check(vm, d, off, n, 1); \
        /* signed and unsigned sets share the ToIntegerN wrap (spec \
         * SetViewValue → numericToRawBytes: value modulo 2^elementSize) — \
         * -1 encodes as all-ones raw bytes, 128 wraps to the -128 \
         * pattern. ta_wrap is the same modulo the typed-array tier uses */ \
        uint64_t bits = ta_wrap(v, 8 * n); \
        dv_write_le(d, off, n, le, bits); \
        return M_UNDEFINED; \
    }
DV_SET(setInt8, 1, 1)
DV_SET(setUint8, 1, 0)
DV_SET(setInt16, 2, 1)
DV_SET(setUint16, 2, 0)
DV_SET(setInt32, 4, 1)
DV_SET(setUint32, 4, 0)
#define DV_SETF(name, n) \
    static MValue native_dataview_##name(VM* vm, MValue thisv, MValue* args, uint32_t argc) { \
        if (!m_is_dataview(thisv)) \
            m_throw_named(vm, "TypeError", "Method DataView.prototype." #name " called on incompatible receiver"); \
        MDataView* d = m_as_dataview(thisv); \
        double offD = m_to_number_value(vm, argc > 0 ? args[0] : M_UNDEFINED); \
        if (isnan(offD)) offD = 0; \
        offD = trunc(offD); /* ToInteger — Infinity and absurd values RangeError */ \
        if (offD < 0 || !isfinite(offD) || offD >= 18446744073709551616.0) \
            m_throw_named(vm, "RangeError", "Offset is outside the bounds of the DataView"); \
        size_t off = (size_t)offD; \
        int le = argc > 2 && m_truthy(args[2]); \
        double v = m_to_number_value(vm, argc > 1 ? args[1] : M_UNDEFINED); \
        dv_check(vm, d, off, n, 1); \
        dv_write_float(d, off, n, le, v); \
        return M_UNDEFINED; \
    }
DV_SETF(setFloat32, 4)
DV_SETF(setFloat64, 8)
/* ================= TypedArray constructors ================= */
/* shared construction path (all 9 concrete ctors) */
static MValue typedarray_ctor_impl(VM* vm, MValue* args, uint32_t argc,
                                   uint8_t kind) {
    int esz = m_ta_kind_size(kind);
    /* no argument / undefined / null -> empty (ToIndex) */
    if (argc == 0 || args[0] == M_UNDEFINED || args[0] == M_NULL)
        return m_typedarray_value(
            m_typedarray_new(m_array_buffer_new(0), 0, 0, kind));
    MValue a = args[0];
    /* primitives ride the ToIndex number path (V8's order, the oracle):
     * ToNumber, NaN -> 0, truncate toward zero, and only then the
     * range check — -0.1/-0.99999 land on 0 (node truth) */
    if (!m_is_obj(a) && !m_is_arr(a) && !m_is_typedarray(a) &&
        !m_is_arraybuffer(a) && !m_is_fn(a) && !m_is_set(a) &&
        !m_is_map(a)) {
        double d = m_to_number_value(vm, a);
        double d0 = d;
        if (isnan(d)) d = 0;
        d = trunc(d);
        if (d < 0 || d > 9007199254740991.0)
            m_throw_named(vm, "RangeError",
                          "Invalid typed array length: %.0f", d0);
        if (d > 268435455.0 / (double)esz) /* 256 mb slice ceiling */
            m_throw_named(vm, "RangeError",
                          "Invalid typed array length: %.0f", d0);
        uint32_t len = (uint32_t)d;
        MArrayBuffer* buf = m_array_buffer_new((size_t)len * (size_t)esz);
        return m_typedarray_value(m_typedarray_new(buf, 0, len, kind));
    }
    /* ArrayBuffer (or a typed array copy — same-kind or cross-kind,
     * converting element values) */
    if (m_is_arraybuffer(a)) {
        MArrayBuffer* buf = m_as_arraybuffer(a);
        size_t off = 0;
        uint32_t maxlen = (uint32_t)(buf->byteLength / (size_t)esz);
        uint32_t len;
        if (argc > 1) {
            double offD = m_to_number_value(vm, args[1]);
            double offD0 = offD;
            if (isnan(offD)) offD = 0;
            offD = trunc(offD); /* ToIndex: truncate first (node truth) */
            if (offD < 0)
                m_throw_named(vm, "RangeError",
                              "Start offset %.0f is outside the bounds of the buffer", offD0);
            off = (size_t)offD;
            if (off % (size_t)esz)
                m_throw_named(vm, "RangeError",
                              "start offset of %s should be a multiple of %d",
                              m_ta_kind_name(kind), esz);
            if (off > buf->byteLength)
                m_throw_named(vm, "RangeError",
                              "Invalid typed array length: %u", (uint32_t)0);
            maxlen = (uint32_t)((buf->byteLength - off) / (size_t)esz);
            if (argc > 2 && args[2] != M_UNDEFINED) {
                double lD = m_to_number_value(vm, args[2]);
                double lD0 = lD;
                if (isnan(lD)) lD = 0; /* ToIndex: NaN -> 0 */
                lD = trunc(lD);
                if (lD < 0 || lD > 9007199254740991.0)
                    m_throw_named(vm, "RangeError",
                                  "Invalid typed array length: %.0f", lD0);
                if ((uint64_t)lD > maxlen)
                    m_throw_named(vm, "RangeError",
                                  "Invalid typed array length: %.0f", lD);
                len = (uint32_t)lD;
            } else {
                /* length undefined (absent or explicit): the modulo law */
                if ((buf->byteLength - off) % (size_t)esz)
                    m_throw_named(vm, "RangeError",
                                  "Invalid typed array length: %u",
                                  (uint32_t)((buf->byteLength - off) / (size_t)esz));
                len = maxlen;
            }
        } else {
            if (buf->byteLength % (size_t)esz)
                m_throw_named(vm, "RangeError",
                              "Invalid typed array length: %u",
                              (uint32_t)(buf->byteLength / (size_t)esz));
            len = maxlen;
        }
        return m_typedarray_value(m_typedarray_new(buf, off, len, kind));
    }
    if (m_is_typedarray(a)) {
        MTypedArray* src = m_as_typedarray(a);
        MArrayBuffer* buf = m_array_buffer_new((size_t)src->length * (size_t)esz);
        MTypedArray* dst = m_typedarray_new(buf, 0, src->length, kind);
        for (uint32_t i = 0; i < src->length; i++)
            m_ta_put(dst, i, m_ta_get(src, i));
        return m_typedarray_value(dst);
    }
    /* the iterable path first (spec: a source carrying @@iterator
     * drives the protocol — the array-like walk is only the fallback) */
    if (iter_is_iterable(vm, a)) {
        MArray* collected = m_array_new();
        iter_collect(vm, a, collected);
        uint64_t n = collected->len;
        if (n > 268435455ULL / (uint64_t)esz)
            m_throw_named(vm, "RangeError",
                          "Invalid typed array length: %llu",
                          (unsigned long long)n);
        MArrayBuffer* buf = m_array_buffer_new((size_t)n * (size_t)esz);
        MTypedArray* dst = m_typedarray_new(buf, 0, (uint32_t)n, kind);
        for (uint32_t i = 0; i < (uint32_t)n; i++)
            m_ta_put(dst, i, m_to_number_value(vm, collected->items[i]));
        return m_typedarray_value(dst);
    }
    /* array-like or iterable */
    double len = 0;
    if (m_is_arr(a)) len = (double)m_as_arr(a)->len;
    else {
        MValue lenV = m_vm_get_prop(vm, a, "length");
        len = m_to_number_value(vm, lenV); /* ToNumber unconditionally (spec) */
        if (isnan(len) || len < 0) len = 0;
        if (len > 9007199254740991) len = 9007199254740991;
        len = floor(len);
        if (len > (double)(268435455ULL / (uint64_t)esz))
            m_throw_named(vm, "RangeError",
                          "Invalid typed array length: %.0f", len);
    }
    uint32_t n = (uint32_t)len;
    MArrayBuffer* buf = m_array_buffer_new((size_t)n * (size_t)esz);
    MTypedArray* dst = m_typedarray_new(buf, 0, n, kind);
    if (m_is_arr(a)) {
        MArray* src = m_as_arr(a);
        for (uint32_t i = 0; i < n; i++)
            m_ta_put(dst, i, m_to_number_value(vm, m_array_get(src, i)));
        return m_typedarray_value(dst);
    }
    /* array-like: element reads via the int-keyed get (ToNumber) */
    for (uint32_t i = 0; i < n; i++) {
        char key[16];
        snprintf(key, sizeof key, "%u", i);
        MValue kv = m_vm_get_prop(vm, a, key);
        m_ta_put(dst, i, m_to_number_value(vm, kv));
    }
    return m_typedarray_value(dst);
}
#define TA_CTOR(NAME, KIND) \
    static MValue native_##NAME(VM* vm, MValue thisv, MValue* args, uint32_t argc) { \
        (void)thisv; \
        return typedarray_ctor_impl(vm, args, argc, KIND); \
    }
TA_CTOR(int8array_ctor, TA_INT8)
TA_CTOR(uint8array_ctor, TA_UINT8)
TA_CTOR(uint8clampedarray_ctor, TA_UINT8_CLAMPED)
TA_CTOR(int16array_ctor, TA_INT16)
TA_CTOR(uint16array_ctor, TA_UINT16)
TA_CTOR(int32array_ctor, TA_INT32)
TA_CTOR(uint32array_ctor, TA_UINT32)
TA_CTOR(float32array_ctor, TA_FLOAT32)
TA_CTOR(float64array_ctor, TA_FLOAT64)

/* %TypedArray%.from / %TypedArray%.of — the statics hang off every
 * concrete ctor; the calling ctor's kind decides the element kind */
static MValue native_typedarray_from(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    if (!m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "TypedArray.from called on a non-constructor");
    int kind = m_typedarray_kind_of(vm, thisv);
    int abstractTA = 0;
    if (kind < 0) {
        /* the abstract %TypedArray% intrinsic is a
         * constructor in spec (IsConstructor), so the source
         * protocol runs first (node probe: the @@iterator getter
         * error escapes before the abstract-class refusal) */
        abstractTA =
            m_as_fn(thisv) == m_native_fn_at(vm,
                m_registry_offset(MREG_TA_INTRINSIC, 0));
        if (!abstractTA)
            m_throw_named(vm, "TypeError",
                          "TypedArray.from called on a non-constructor");
    }
    int esz = kind >= 0 ? m_ta_kind_size((uint8_t)kind) : 4;
    MValue mapfn = argc > 1 ? args[1] : M_UNDEFINED;
    /* spec order: the mapfn callability check happens before the source
     * is touched (the iterable-access rows pin it) */
    if (mapfn != M_UNDEFINED && !m_is_fn(mapfn)) {
        MString* shown = m_value_string(mapfn);
        char* sv = m_str_utf8dup(shown);
        m_throw_named(vm, "TypeError", "%s is not a function", sv);
    }
    int hasMap = m_is_fn(mapfn);
    MValue thisArg = argc > 2 ? args[2] : M_UNDEFINED;
    if (argc == 0 || args[0] == M_UNDEFINED || args[0] == M_NULL)
        return m_typedarray_value(
            m_typedarray_new(m_array_buffer_new(0), 0, 0, (uint8_t)kind));
    MValue src = args[0];
    /* collect: fast array/view, the iterable protocol when @@iterator
     * is present, the array-like length walk otherwise, null/undefined
     * refuse (spec: ToObject first), primitives come up empty */
    MArray* list = m_array_new();
    if (m_is_arr(src)) {
        MArray* a = m_as_arr(src);
        for (uint32_t i = 0; i < a->len; i++)
            m_array_set(list, list->len, m_array_get(a, i));
    } else if (m_is_typedarray(src)) {
        MTypedArray* t = m_as_typedarray(src);
        for (uint32_t i = 0; i < t->length; i++)
            m_array_set(list, list->len, m_number_value(m_ta_get(t, i)));
    } else if (iter_is_iterable(vm, src)) {
        iter_collect(vm, src, list); /* GetIterator — spec path */
    } else if (src == M_NULL || src == M_UNDEFINED) {
        /* ToObject fails first — node's TypeError */
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    } else if (m_is_obj(src)) {
        /* the array-like path: length ToLength'd own-index reads
         * (absent/NaN length is 0; 2^53-1 ceiling, like Array.from).
         * The full Get law: accessors fire, abrupts propagate raw */
        MString* lenK = m_string_new("length", 6);
        MValue lenV = get_prop_key(vm, src, m_ptr_value(lenK));
        double d = m_to_number_value(vm, lenV); /* ToNumber unconditionally (spec) */
        if (!(d >= 0)) d = 0; /* NaN/negative -> 0 */
        if (d != trunc(d)) d = trunc(d);
        if (d > 9007199254740991.0) d = 9007199254740991.0;
        if (d > (double)(268435455ULL / (uint64_t)esz))
            m_throw_named(vm, "RangeError",
                          "Invalid typed array length: %.0f", d);
        uint32_t n = (uint32_t)d;
        for (uint32_t i = 0; i < n; i++) {
            char key[16];
            snprintf(key, sizeof key, "%u", i);
            MString* k = m_string_new(key, (uint32_t)strlen(key));
            m_array_set(list, list->len,
                        get_prop_key(vm, src, m_ptr_value(k)));
        }
    } /* every other primitive: no length, no iterator — empty (node) */
    uint32_t n = list->len;
    if ((uint64_t)n * (uint64_t)esz > 268435455ULL)
        m_throw_named(vm, "RangeError",
                      "Invalid typed array length: %u", n);
    if (abstractTA)
        /* the source protocol ran (abrupts escaped raw); the
         * abstract constructor refuses to allocate (node probe) */
        m_throw_named(vm, "TypeError",
                      "Abstract class TypedArray not directly constructable");
    MArrayBuffer* buf = m_array_buffer_new((size_t)n * (size_t)esz);
    MTypedArray* dst = m_typedarray_new(buf, 0, n, (uint8_t)kind);
    for (uint32_t i = 0; i < n; i++) {
        MValue v = list->items[i];
        if (hasMap) {
            MValue margs[2] = {v, m_number_value((double)i)};
            v = m_call_value(vm, mapfn, thisArg, margs, 2);
        }
        m_ta_put(dst, i, m_to_number_value(vm, v));
    }
    return m_typedarray_value(dst);
}
static MValue native_typedarray_of(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)vm;
    if (!m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "TypedArray.of called on a non-constructor");
    int kind = m_typedarray_kind_of(vm, thisv);
    int abstractTA = 0;
    if (kind < 0) {
        abstractTA =
            m_as_fn(thisv) == m_native_fn_at(vm,
                m_registry_offset(MREG_TA_INTRINSIC, 0));
        if (!abstractTA)
            m_throw_named(vm, "TypeError",
                          "TypedArray.of called on a non-constructor");
    }
    if (abstractTA)
        /* node probe: the abstract refusal fires before any argument
         * conversion — no mapfn, no element allocation */
        m_throw_named(vm, "TypeError",
                      "Abstract class TypedArray not directly constructable");
    int esz = m_ta_kind_size((uint8_t)kind);
    if ((uint64_t)argc * (uint64_t)esz > 268435455ULL)
        m_throw_named(vm, "RangeError",
                      "Invalid typed array length: %u", argc);
    MArrayBuffer* buf = m_array_buffer_new((size_t)argc * (size_t)esz);
    MTypedArray* dst = m_typedarray_new(buf, 0, argc, (uint8_t)kind);
    for (uint32_t i = 0; i < argc; i++)
        m_ta_put(dst, i, m_to_number_value(vm, args[i]));
    return m_typedarray_value(dst);
}
/* ================= the typed-array shared prototype ================= */
static MValue ta_this(VM* vm, MValue thisv, const char* what) {
    if (!m_is_typedarray(thisv))
        m_throw_named(vm, "TypeError",
                      "%s called on a non-typed array", what);
    return thisv;
}
/* clamped [start, end) index pair; ToIntegerOrInfinity semantics:
 * NaN -> 0, truncation toward zero, ±Inf clamp to the ends; negatives
 * count back from length (spec GetStart/GetEndIndex for slice/subarray) */
static void ta_slice_range(const MTypedArray* t, double startD, double endD,
                           uint32_t* outStart, uint32_t* outEnd) {
    double n = (double)t->length;
    if (isnan(startD)) startD = 0;
    if (isnan(endD)) endD = 0; /* slice's own undefined default is the caller's job */
    double s = trunc(startD);
    double e = trunc(endD);
    if (s < 0) { s = n + s; if (s < 0) s = 0; } else if (s > n) s = n;
    if (e < 0) { e = n + e; if (e < 0) e = 0; } else if (e > n) e = n;
    if (s >= e) { *outStart = 0; *outEnd = 0; return; }
    *outStart = (uint32_t)s;
    *outEnd = (uint32_t)e;
}
/* the intrinsic-mint helper is subsumed by ta_species_create
 * (same-kind default through the intrinsic ctor) — kept out: no dead paths */
static MValue native_typedarray_at(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)thisv;
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.at"));
    double d = m_to_number_value(vm, argc > 0 ? args[0] : M_UNDEFINED);
    d = trunc(d);
    if (isnan(d)) d = 0;
    double k = d < 0 ? (double)t->length + d : d;
    if (k < 0 || k >= (double)t->length) return M_UNDEFINED;
    return m_number_value(m_ta_get(t, (uint32_t)k));
}
static MValue native_typedarray_fill(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.fill"));
    double vD = m_to_number_value(vm, argc > 0 ? args[0] : M_UNDEFINED);
    double ds = argc > 1 && args[1] != M_UNDEFINED
                   ? m_to_number_value(vm, args[1]) : 0;
    double de = argc > 2 && args[2] != M_UNDEFINED
                   ? m_to_number_value(vm, args[2]) : (double)t->length;
    ds = trunc(isnan(ds) ? 0 : ds);
    de = trunc(isnan(de) ? 0 : de);
    if (ds < 0) ds += t->length;
    if (de < 0) de += t->length;
    if (ds < 0) ds = 0;
    if (de < 0) de = 0;
    if (ds > (double)t->length) ds = t->length;
    if (de > (double)t->length) de = t->length;
    for (double i = ds; i < de; i += 1.0)
        m_ta_put(t, (uint32_t)i, vD);
    return thisv;
}
static MValue native_typedarray_set(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    MTypedArray* dst = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.set"));
    if (argc == 0)
        m_throw_named(vm, "TypeError", "TypedArray.prototype.set called with no arguments");
    MValue src = args[0];
    double offD = m_to_number_value(vm, argc > 1 ? args[1] : M_UNDEFINED);
    offD = trunc(isnan(offD) ? 0 : offD);
    if (offD < 0 || offD > (double)dst->length)
        m_throw_named(vm, "RangeError", "offset is out of bounds");
    uint32_t offset = (uint32_t)offD;
    if (m_is_typedarray(src)) {
        MTypedArray* s = m_as_typedarray(src);
        if ((uint64_t)s->length + offset > dst->length)
            m_throw_named(vm, "RangeError", "offset is out of bounds");
        /* snapshot before the copy: overlapping views must see the
         * pre-copy contents (species-free either way) */
        if (s->length) {
            double* tmp = malloc((size_t)s->length * sizeof(double));
            if (!tmp) m_fatal("out of memory");
            for (uint32_t i = 0; i < s->length; i++) tmp[i] = m_ta_get(s, i);
            for (uint32_t i = 0; i < s->length; i++) m_ta_put(dst, offset + i, tmp[i]);
            free(tmp);
        }
        return M_UNDEFINED;
    }
    if (m_is_string(src)) {
        /* ToObject(string): the String wrapper — elements are the code
         * units (spec Get -> ToNumber per index) */
        MString* sw = m_as_string(src);
        uint64_t nD = sw->len;
        if (nD + offset > dst->length)
            m_throw_named(vm, "RangeError", "offset is out of bounds");
        for (uint32_t i = 0; i < (uint32_t)nD; i++) {
            MString* ch = m_string_units(sw->units + i, 1);
            m_ta_put(dst, offset + i,
                     m_to_number_value(vm, m_ptr_value(ch)));
        }
        return M_UNDEFINED;
    }
    /* array-like */
    MValue lenV = m_vm_get_prop(vm, src, "length");
    double nD = m_to_number_value(vm, lenV); /* ToNumber unconditionally (spec) */
    if (isnan(nD) || nD < 0) nD = 0;
    uint32_t n = (uint32_t)floor(nD);
    if ((uint64_t)n + offset > dst->length)
        m_throw_named(vm, "RangeError", "offset is out of bounds");
    for (uint32_t i = 0; i < n; i++) {
        char key[16];
        snprintf(key, sizeof key, "%u", i);
        MValue kv = m_vm_get_prop(vm, src, key);
        m_ta_put(dst, offset + i, m_to_number_value(vm, kv));
    }
    return M_UNDEFINED;
}
static MValue native_typedarray_subarray(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    (void)vm;
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.subarray"));
    double n = (double)t->length;
    /* ToIntegerOrInfinity: NaN -> 0, truncate toward zero, ±Inf clamped;
     * negative counts from the end (spec GetStart/GetEndIndex) */
    double ds = argc > 0 && args[0] != M_UNDEFINED
                    ? m_to_number_value(vm, args[0]) : 0.0;
    double de = argc > 1 && args[1] != M_UNDEFINED
                    ? m_to_number_value(vm, args[1]) : n;
    if (isnan(ds)) ds = 0;
    if (isnan(de)) de = 0;
    ds = trunc(ds);
    de = trunc(de);
    double s = ds < 0 ? n + ds : ds;
    double e = de < 0 ? n + de : de;
    if (s < 0) s = 0;
    if (e < 0) e = 0;
    if (s > n) s = n;
    if (e > n) e = n;
    if (e < s) e = s;
    int esz = m_ta_kind_size(t->elemKind);
    size_t newOff = t->byteOffset + (size_t)s * (size_t)esz;
    uint32_t newLen = (uint32_t)(e - s);
    MValue larg[3] = { m_arraybuffer_value(t->buf),
                       m_number_value((double)newOff),
                       m_number_value((double)newLen) };
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A = ta_species_create(vm, thisv, larg, 3, &threw, &err);
    if (threw) m_throw(vm, err);
    return A;
}
static MValue native_typedarray_slice(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.slice"));
    uint32_t s, e;
    ta_slice_range(t, argc > 0 && args[0] != M_UNDEFINED
                          ? m_to_number_value(vm, args[0]) : 0.0,
                   argc > 1 && args[1] != M_UNDEFINED
                          ? m_to_number_value(vm, args[1])
                          : (double)t->length,
                   &s, &e);
    uint32_t n = e - s;
    MValue larg[1] = { m_number_value((double)n) };
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A = ta_species_create(vm, thisv, larg, 1, &threw, &err);
    if (threw) m_throw(vm, err);
    if (!m_is_typedarray(A)) m_throw(vm, err); /* unreachable — helper guarantees */
    MTypedArray* out = m_as_typedarray(A);
    for (uint32_t i = 0; i < n; i++) m_ta_put(out, i, m_ta_get(t, s + i));
    return A;
}
static MValue native_typedarray_copy_within(VM* vm, MValue thisv,
                                            MValue* args, uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.copyWithin"));
    double n = (double)t->length;
    double tD = m_to_number_value(vm, argc > 0 ? args[0] : M_UNDEFINED);
    double sD = m_to_number_value(vm, argc > 1 ? args[1] : M_UNDEFINED);
    double eD = argc > 2 && args[2] != M_UNDEFINED
                   ? m_to_number_value(vm, args[2]) : n; /* undefined -> len */
    tD = trunc(isnan(tD) ? 0 : tD); sD = trunc(isnan(sD) ? 0 : sD); eD = trunc(isnan(eD) ? 0 : eD);
    if (tD < 0) tD += n;
    if (sD < 0) sD += n;
    if (eD < 0) eD += n;
    if (tD < 0) tD = 0;
    if (sD < 0) sD = 0;
    if (eD < 0) eD = 0;
    if (tD > n) tD = n;
    if (sD > n) sD = n;
    if (eD > n) eD = n;
    /* the count is clamped in double space before any cast: a negative
     * or non-finite difference (eD < sD after the -Infinity folds, or
     * either end at ±Infinity/NaN inputs m_to_number produced) must
     * reach the memmove loops as 0, never as a wrapped 0xFFFFFFFF —
     * (uint32_t)(-1.0) is undefined and saturates 0 on ARM but yields
     * 0xFFFFFFFF on x86-64 SSE, which ballooned the scratch malloc to
     * 34 gb and ran the copy loop 4 billion times (the CI stall). */
    double cntD = eD - sD < n - tD ? eD - sD : n - tD;
    if (!(cntD > 0)) cntD = 0;
    uint32_t len = (uint32_t)cntD;
    double* tmp = malloc((size_t)(len ? len : 1) * sizeof(double));
    if (!tmp) m_fatal("out of memory");
    for (uint32_t i = 0; i < len; i++) tmp[i] = m_ta_get(t, (uint32_t)sD + i);
    for (uint32_t i = 0; i < len; i++) m_ta_put(t, (uint32_t)tD + i, tmp[i]);
    free(tmp);
    return thisv;
}
static MValue native_typedarray_reverse(VM* vm, MValue thisv, MValue* args,
                                        uint32_t argc) {
    (void)args; (void)argc;
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.reverse"));
    for (uint32_t i = 0, j = t->length / 2; i < j; i++) {
        double a = m_ta_get(t, i), b = m_ta_get(t, t->length - 1 - i);
        m_ta_put(t, i, b);
        m_ta_put(t, t->length - 1 - i, a);
    }
    return thisv;
}
/* stable numeric sort by default (spec: ascending numeric unless a
 * comparator is given); comparator call semantics match Array.prototype.sort */
static int ta_cmp_default(double a, double b) {
    if (isnan(a) && isnan(b)) return 0;
    if (isnan(a)) return 1;
    if (isnan(b)) return -1;
    /* SortCompare steps 5-6: -0 sorts before +0 (spec 22.2.3.22.2) */
    if (a == 0.0 && b == 0.0 && signbit(a) != signbit(b))
        return signbit(a) ? -1 : 1;
    if (a < b) return -1;
    if (a > b) return 1;
    return 0;
}
/* the in-place stable merge sort shared by sort/toSorted — spec's
 * comparefn gate runs before any receiver access (thisv brand first,
 * then the callable law) */
static void ta_sort_impl(VM* vm, MTypedArray* t, MValue cmp) {
    uint32_t n = t->length;
    int hasCmp = m_is_fn(cmp);
    double* vals = malloc((size_t)(n ? n : 1) * sizeof(double));
    double* work = malloc((size_t)(n ? n : 1) * sizeof(double));
    if (!vals || !work) m_fatal("out of memory");
    for (uint32_t i = 0; i < n; i++) vals[i] = m_ta_get(t, i);
    /* bottom-up merge sort (stable) */
    for (uint32_t width = 1; width < n; width <<= 1) {
        for (uint32_t i = 0; i < n; i += 2 * width) {
            uint32_t l = i, mid = (uint32_t)(i + width < n ? i + width : n);
            uint32_t r = (uint32_t)(i + 2 * width < n ? i + 2 * width : n);
            uint32_t a = l, b = mid, k = l;
            while (a < mid && b < r) {
                int c;
                if (hasCmp) {
                    MValue cargs[2] = {m_number_value(vals[a]), m_number_value(vals[b])};
                    MValue cv = m_call_value(vm, cmp, M_UNDEFINED, cargs, 2);
                    double cd = m_to_number_value(vm, cv);
                    c = isnan(cd) || cd == 0 ? 0 : (cd < 0 ? -1 : 1);
                } else {
                    c = ta_cmp_default(vals[a], vals[b]);
                }
                work[k++] = (c <= 0) ? vals[a++] : vals[b++];
            }
            while (a < mid) work[k++] = vals[a++];
            while (b < r) work[k++] = vals[b++];
        }
        memcpy(vals, work, (size_t)n * sizeof(double));
    }
    for (uint32_t i = 0; i < n; i++) m_ta_put(t, i, vals[i]);
    free(vals);
    free(work);
}

static MValue native_typedarray_sort(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.sort"));
    MValue cmp = argc > 0 ? args[0] : M_UNDEFINED;
    /* spec: comparefn is either absent (undefined) or callable —
     * anything else (null, a number, …) is a TypeError */
    if (cmp != M_UNDEFINED && !m_is_fn(cmp)) {
        MString* shown = m_value_string(cmp);
        char* sv = m_str_utf8dup(shown);
        m_throw_named(vm, "TypeError", "%s is not a function", sv);
    }
    if (t->length < 2) return thisv;
    ta_sort_impl(vm, t, cmp);
    return thisv;
}

static MValue native_typedarray_to_sorted(VM* vm, MValue thisv, MValue* args,
                                          uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv,
                                             "TypedArray.prototype.toSorted"));
    MValue cmp = argc > 0 ? args[0] : M_UNDEFINED;
    if (cmp != M_UNDEFINED && !m_is_fn(cmp)) {
        MString* shown = m_value_string(cmp);
        char* sv = m_str_utf8dup(shown);
        m_throw_named(vm, "TypeError", "%s is not a function", sv);
    }
    MValue larg[1] = { m_number_value((double)t->length) };
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A = ta_same_type_create(vm, thisv, larg, 1, &threw, &err);
    if (threw) m_throw(vm, err);
    MTypedArray* out = m_as_typedarray(A);
    for (uint32_t i = 0; i < t->length; i++) m_ta_put(out, i, m_ta_get(t, i));
    ta_sort_impl(vm, out, cmp);
    return A;
}

static MValue native_typedarray_to_reversed(VM* vm, MValue thisv, MValue* args,
                                            uint32_t argc) {
    (void)args; (void)argc;
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv,
                                             "TypedArray.prototype.toReversed"));
    uint32_t n = t->length;
    MValue larg[1] = { m_number_value((double)n) };
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A = ta_same_type_create(vm, thisv, larg, 1, &threw, &err);
    if (threw) m_throw(vm, err);
    MTypedArray* out = m_as_typedarray(A);
    for (uint32_t i = 0; i < n; i++) m_ta_put(out, i, m_ta_get(t, n - 1 - i));
    return A;
}

static MValue native_typedarray_with(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    /* spec 22.2.3.28 %TypedArray%.prototype.with (index, value ):
     * ValidateTypedArray; relative index ToIntegerOrInfinity (negative →
     * len-relative); out-of-range ⇒ RangeError; same-kind copy with the
     * element at index replaced (ToNumber for the number-typed kinds) */
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.with"));
    uint32_t len = t->length;
    /* spec order (node 26 oracle): ToIntegerOrInfinity(index) first,
     * then ToNumber/ToBigInt(value), then the bounds RangeError —
     * index abrupts win over value abrupts (index-throw-completion),
     * value abrupts win over the RangeError (value-throw-completion),
     * and the order row pins the logging order */
    double ixD = m_to_number_value(vm, argc > 0 ? args[0] : M_UNDEFINED);
    ixD = trunc(isnan(ixD) ? 0 : ixD);
    double vD = m_to_number_value(vm, argc > 1 ? args[1] : M_UNDEFINED);
    if (ixD < 0) ixD += len;
    if (ixD < 0 || ixD >= len || ixD != trunc(ixD))
        m_throw_named(vm, "RangeError", "Invalid typed array index");
    MValue larg[1] = { m_number_value((double)len) };
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A = ta_same_type_create(vm, thisv, larg, 1, &threw, &err);
    if (threw) m_throw(vm, err);
    MTypedArray* out = m_as_typedarray(A);
    for (uint32_t i = 0; i < len; i++) m_ta_put(out, i, m_ta_get(t, i));
    m_ta_put(out, (uint32_t)ixD, vD);
    return A;
}

static MValue native_typedarray_to_locale_string(VM* vm, MValue thisv,
                                                 MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    /* ValidateTypedArray — this member is not generic (unlike the
     * Array face, which toObject-wraps primitives); the internal
     * [[ArrayLength]] slot is the length, no Get("length") */
    if (!m_is_typedarray(thisv))
        m_throw_named(vm, "TypeError",
                      "Method %TypedArray%.prototype.toLocaleString called on "
                      "incompatible receiver");
    MTypedArray* t = m_as_typedarray(thisv);
    MValue tlsKey = m_ptr_value(m_string_ascii("toLocaleString"));
    uint16_t* out = malloc(16 * sizeof(uint16_t));
    size_t cap = 16, n = 0;
    if (!out) m_fatal("out of memory");
    uint32_t len = t->length;
    for (uint32_t i = 0; i < len; i++) {
        if (i > 0) {
            if (n + 1 > cap) { cap *= 2; out = realloc(out, cap * sizeof(uint16_t)); if (!out) m_fatal("out of memory"); }
            out[n++] = ',';
        }
        MValue el = m_number_value(m_ta_get(t, i));
        /* Invoke(elem, "toLocaleString") — primitive generic receiver:
         * mikro boxes the number to reach the prototype's member (the
         * array toLocaleString law, verbatim); the call's `this` stays
         * the primitive (node's Invoke passes it through) */
        MValue lookup = m_box_primitive(vm, el);
        MValue fn = get_prop_key(vm, lookup, tlsKey);
        if (!m_is_fn(fn))
            m_throw_named(vm, "TypeError",
                          "element %u has a non-callable toLocaleString", i);
        MValue res = m_call_value(vm, fn, el, NULL, 0);
        MString* r = m_as_string(m_vm_to_string(vm, res));
        if (n + r->len > cap) { cap = (n + r->len) * 2 + 16; out = realloc(out, cap * sizeof(uint16_t)); if (!out) m_fatal("out of memory"); }
        memcpy(out + n, r->units, (size_t)r->len * sizeof(uint16_t));
        n += r->len;
    }
    MString* res = m_string_units(out, (uint32_t)n);
    free(out);
    return m_ptr_value(res);
}
static MValue ta_call_cb(VM* vm, MValue cb, MValue thisArg, MValue v,
                         uint32_t i, MValue arrV) {
    MValue argv[3] = {v, m_number_value((double)i), arrV};
    return m_call_value(vm, cb, thisArg, argv, 3);
}
static MValue native_typedarray_forEach(VM* vm, MValue thisv, MValue* args,
                                        uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.forEach"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0], thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint32_t i = 0; i < t->length; i++)
        (void)ta_call_cb(vm, cb, thisArg, m_number_value(m_ta_get(t, i)), i, thisv);
    return M_UNDEFINED;
}
static MValue native_typedarray_map(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.map"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0], thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    MValue larg[1] = { m_number_value((double)t->length) };
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A = ta_species_create(vm, thisv, larg, 1, &threw, &err);
    if (threw) m_throw(vm, err);
    MTypedArray* out = m_as_typedarray(A);
    for (uint32_t i = 0; i < t->length; i++)
        m_ta_put(out, i, m_to_number_value(vm,
            ta_call_cb(vm, cb, thisArg, m_number_value(m_ta_get(t, i)), i, thisv)));
    return A;
}
static MValue native_typedarray_filter(VM* vm, MValue thisv, MValue* args,
                                       uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.filter"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0], thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    double* keep = malloc((size_t)(t->length ? t->length : 1) * sizeof(double));
    if (!keep) m_fatal("out of memory");
    uint32_t kept = 0;
    for (uint32_t i = 0; i < t->length; i++)
        if (m_truthy(ta_call_cb(vm, cb, thisArg, m_number_value(m_ta_get(t, i)), i, thisv)))
            keep[kept++] = m_ta_get(t, i);
    /* spec 10.: callbacks before the species create — A is minted after
     * the loop, from the captured length */
    MValue larg[1] = { m_number_value((double)kept) };
    int threw = 0;
    MValue err = M_UNDEFINED;
    MValue A = ta_species_create(vm, thisv, larg, 1, &threw, &err);
    if (threw) m_throw(vm, err);
    MTypedArray* out = m_as_typedarray(A);
    for (uint32_t i = 0; i < kept; i++) m_ta_put(out, i, keep[i]);
    free(keep);
    return A;
}
static MValue native_typedarray_every(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.every"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0], thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint32_t i = 0; i < t->length; i++)
        if (!m_truthy(ta_call_cb(vm, cb, thisArg, m_number_value(m_ta_get(t, i)), i, thisv)))
            return M_FALSE;
    return M_TRUE;
}
static MValue native_typedarray_some(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.some"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0], thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint32_t i = 0; i < t->length; i++)
        if (m_truthy(ta_call_cb(vm, cb, thisArg, m_number_value(m_ta_get(t, i)), i, thisv)))
            return M_TRUE;
    return M_FALSE;
}
static MValue native_typedarray_find(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.find"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0], thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint32_t i = 0; i < t->length; i++) {
        /* the element is read once per step — the callback may mutate the
         * array mid-iteration; the value handed to the callback is the
         * one a matching find returns (node, and the spec's kValue) */
        MValue v = m_number_value(m_ta_get(t, i));
        if (m_truthy(ta_call_cb(vm, cb, thisArg, v, i, thisv)))
            return v;
    }
    return M_UNDEFINED;
}
static MValue native_typedarray_find_index(VM* vm, MValue thisv, MValue* args,
                                           uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.findIndex"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0], thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint32_t i = 0; i < t->length; i++)
        if (m_truthy(ta_call_cb(vm, cb, thisArg, m_number_value(m_ta_get(t, i)), i, thisv)))
            return m_number_value((double)i);
    return m_number_value(-1.0);
}
static MValue native_typedarray_find_last(VM* vm, MValue thisv, MValue* args,
                                          uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.findLast"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0], thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint32_t i = t->length; i-- > 0;) {
        MValue v = m_number_value(m_ta_get(t, i));
        if (m_truthy(ta_call_cb(vm, cb, thisArg, v, i, thisv)))
            return v;
    }
    return M_UNDEFINED;
}
static MValue native_typedarray_find_last_index(VM* vm, MValue thisv,
                                                MValue* args, uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.findLastIndex"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0], thisArg = argc > 1 ? args[1] : M_UNDEFINED;
    for (uint32_t i = t->length; i-- > 0;)
        if (m_truthy(ta_call_cb(vm, cb, thisArg, m_number_value(m_ta_get(t, i)), i, thisv)))
            return m_number_value((double)i);
    return m_number_value(-1.0);
}
static MValue native_typedarray_reduce(VM* vm, MValue thisv, MValue* args,
                                       uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.reduce"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    uint32_t i = 0;
    MValue acc;
    if (argc > 1) acc = args[1];
    else {
        if (t->length == 0)
            m_throw_named(vm, "TypeError", "Reduce of empty array with no initial value");
        acc = m_number_value(m_ta_get(t, 0));
        i = 1;
    }
    for (; i < t->length; i++) {
        MValue argv[4] = {acc, m_number_value(m_ta_get(t, i)),
                          m_number_value((double)i), thisv};
        acc = m_call_value(vm, cb, M_UNDEFINED, argv, 4);
    }
    return acc;
}
static MValue native_typedarray_reduce_right(VM* vm, MValue thisv,
                                             MValue* args, uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.reduceRight"));
    require_callback(vm, argc > 0 ? args[0] : M_UNDEFINED);
    MValue cb = args[0];
    int64_t i = (int64_t)t->length - 1;
    MValue acc;
    if (argc > 1) acc = args[1];
    else {
        if (t->length == 0)
            m_throw_named(vm, "TypeError", "Reduce of empty array with no initial value");
        acc = m_number_value(m_ta_get(t, (uint32_t)i));
        i--;
    }
    for (; i >= 0; i--) {
        MValue argv[4] = {acc, m_number_value(m_ta_get(t, (uint32_t)i)),
                          m_number_value((double)i), thisv};
        acc = m_call_value(vm, cb, M_UNDEFINED, argv, 4);
    }
    return acc;
}
/* includes: SameValueZero (NaN matches); indexOf/lastIndexOf: strict (NaN never) */
/* SameValueZero over the raw values (spec: the search element is never
 * coerced — SameValueZero("42", 42) is false; NaN matches NaN) */
static int ta_same_value_zero_raw(MValue a, MValue b) {
    if (m_is_number(a) && m_is_number(b)) {
        double x = m_as_double(a), y = m_as_double(b);
        if (isnan(x) && isnan(y)) return 1;
        return x == y;
    }
    return a == b;
}
/* strict equality (indexOf/lastIndexOf): no coercion, no NaN match */
static int ta_strict_eq_raw(MValue a, MValue b) {
    if (m_is_number(a) && m_is_number(b))
        return m_as_double(a) == m_as_double(b);
    return a == b;
}
static MValue native_typedarray_includes(VM* vm, MValue thisv, MValue* args,
                                         uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.includes"));
    MValue search = argc > 0 ? args[0] : M_UNDEFINED; /* raw — never ToNumber */
    if (t->length == 0) return M_FALSE; /* spec: length checked before
        ToInteger(fromIndex) — a throwing valueOf never runs */
    /* spec: ToInteger(fromIndex) — Symbol throws (m_to_number_value),
     * valueOf abrupts propagate; NaN/−∞ → 0, +∞ → len, negatives walk
     * back from len, everything clamps into [0, len] */
    double fromD = m_to_number_value(vm, argc > 1 ? args[1] : M_UNDEFINED);
    int64_t len = (int64_t)t->length;
    /* the fromIndex folds ride double-space clamps: (int64_t) of a
     * huge finite (|d| > 2^63) is undefined in C and the gcc/x86-64
     * fold is INT64_MIN, which the negative wrap turned into a from
     * of 0 — the search then ran from the head on x86 where ARM
     * saturates and clamps to len. Only provably in-range values
     * reach the cast. */
    double L = (double)len;
    if (isnan(fromD)) fromD = 0;
    fromD = trunc(fromD);
    if (fromD < 0 && fromD != -INFINITY) fromD += L;
    int64_t from = fromD <= 0 ? 0 : (fromD >= L ? len : (int64_t)fromD);
    if (from > len) from = len;
    for (int64_t i = from; i < len; i++)
        if (ta_same_value_zero_raw(search,
                                   m_number_value(m_ta_get(t, (uint32_t)i))))
            return M_TRUE;
    return M_FALSE;
}
static MValue native_typedarray_index_of(VM* vm, MValue thisv, MValue* args,
                                         uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.indexOf"));
    MValue search = argc > 0 ? args[0] : M_UNDEFINED; /* raw — strict equality */
    if (t->length == 0) return m_number_value(-1.0); /* spec: length checked first */
    double fromD = m_to_number_value(vm, argc > 1 ? args[1] : M_UNDEFINED);
    int64_t len = (int64_t)t->length;
    /* the same double-space clamp as includes (the huge-finite fold) */
    double L = (double)len;
    if (isnan(fromD)) fromD = 0;
    fromD = trunc(fromD);
    if (fromD < 0 && fromD != -INFINITY) fromD += L;
    int64_t from = fromD <= 0 ? 0 : (fromD >= L ? len : (int64_t)fromD);
    for (int64_t i = from; i < len; i++)
        if (ta_strict_eq_raw(search,
                             m_number_value(m_ta_get(t, (uint32_t)i))))
            return m_number_value((double)i);
    return m_number_value(-1.0);
}
static MValue native_typedarray_last_index_of(VM* vm, MValue thisv,
                                              MValue* args, uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.lastIndexOf"));
    MValue search = argc > 0 ? args[0] : M_UNDEFINED; /* raw — strict equality */
    if (t->length == 0) return m_number_value(-1.0); /* spec: length checked first */
    double fromD = argc > 1
                       ? m_to_number_value(vm, args[1])  /* undefined -> NaN -> 0 */
                       : (double)t->length - 1;
    /* the same double-space clamp: NaN folds 0, +Infinity saturates
     * to len-1, -Infinity never enters the loop, huge finite values
     * clamp at the ceiling — the (int64_t) cast never sees a
     * non-representable value */
    double L = (double)t->length;
    if (isnan(fromD)) fromD = 0;
    fromD = trunc(fromD);
    if (fromD == -INFINITY) return m_number_value(-1.0);
    if (fromD < 0) fromD += L;
    if (fromD < 0) return m_number_value(-1.0);
    if (fromD >= L) fromD = L - 1;
    int64_t from = (int64_t)fromD;
    for (int64_t i = from; i >= 0; i--)
        if (ta_strict_eq_raw(search,
                             m_number_value(m_ta_get(t, (uint32_t)i))))
            return m_number_value((double)i);
    return m_number_value(-1.0);
}
static MValue native_typedarray_join(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    MTypedArray* t = m_as_typedarray(ta_this(vm, thisv, "TypedArray.prototype.join"));
    /* spec: undefined separator -> ","; anything else rides the throwing
     * spec ToString (Symbol poison throws, objects consult their
     * toString/valueOf — node: [1,2].join(null) === "1null2null3") */
    MString* sep = (argc > 0 && args[0] != M_UNDEFINED)
                       ? m_as_string(m_vm_to_string(vm, args[0]))
                       : m_string_ascii(",");
    /* UTF-16 unit assembly (the shared join law): elements ToString,
     * separator between neighbors */
    uint64_t total = t->length ? (uint64_t)(t->length - 1) * sep->len : 0;
    for (uint32_t i = 0; i < t->length; i++) {
        MString* ev = m_value_string(m_number_value(m_ta_get(t, i)));
        total += ev->len;
    }
    if (total >= 0x3FFFFFFF) m_fatal("join result too long");
    uint16_t* buf = malloc(((size_t)total + 1) * sizeof(uint16_t));
    if (!buf) m_fatal("out of memory");
    uint32_t o2 = 0;
    for (uint32_t i = 0; i < t->length; i++) {
        if (i) { memcpy(buf + o2, sep->units, (size_t)sep->len * sizeof(uint16_t)); o2 += sep->len; }
        MString* ev = m_value_string(m_number_value(m_ta_get(t, i)));
        memcpy(buf + o2, ev->units, (size_t)ev->len * sizeof(uint16_t));
        o2 += ev->len;
    }
    MString* out = m_string_units(buf, o2);
    free(buf);
    return m_ptr_value(out);
}
static MValue native_typedarray_to_string(VM* vm, MValue thisv,
                                          MValue* args, uint32_t argc) {
    return native_typedarray_join(vm, thisv, args, argc);
}

/* kArrayBufferCtorNatives/kArrayBufferStatics/kArrayBufferMethodNatives + the nine ta ctor registry one-liners */
static const MNativeEntry kArrayBufferCtorNatives[] = {
    {"ArrayBuffer", native_arraybuffer_ctor},
};
static const MNativeEntry kArrayBufferStatics[] = {
    {"isView", native_arraybuffer_is_view},
};
static const MNativeEntry kArrayBufferMethodNatives[] = {
    {"slice", native_arraybuffer_slice},
};
static const MNativeEntry kInt8ArrayCtorNatives[] = { {"Int8Array", native_int8array_ctor} };
static const MNativeEntry kUint8ArrayCtorNatives[] = { {"Uint8Array", native_uint8array_ctor} };
static const MNativeEntry kUint8ClampedArrayCtorNatives[] = { {"Uint8ClampedArray", native_uint8clampedarray_ctor} };
static const MNativeEntry kInt16ArrayCtorNatives[] = { {"Int16Array", native_int16array_ctor} };
static const MNativeEntry kUint16ArrayCtorNatives[] = { {"Uint16Array", native_uint16array_ctor} };
static const MNativeEntry kInt32ArrayCtorNatives[] = { {"Int32Array", native_int32array_ctor} };
static const MNativeEntry kUint32ArrayCtorNatives[] = { {"Uint32Array", native_uint32array_ctor} };
static const MNativeEntry kFloat32ArrayCtorNatives[] = { {"Float32Array", native_float32array_ctor} };
static const MNativeEntry kFloat64ArrayCtorNatives[] = { {"Float64Array", native_float64array_ctor} };


/* — the typed-array iterator faces: values (reuses kind 1 as the
 * @@iterator), keys, entries — the mints take the source typed array and
 * the next-native offset, mirroring the array kinds. */
static MValue native_ta_symbol_iterator(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_typedarray(thisv))
        m_throw_named(vm, "TypeError",
                      "TypedArray iterator called on a non-typed array");
    return m_obj_value(iter_mint(vm, thisv, 1, 3));
}
static MValue native_ta_values(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    return native_ta_symbol_iterator(vm, thisv, args, argc);
}
static MValue native_ta_keys(VM* vm, MValue thisv, MValue* args,
                               uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_typedarray(thisv))
        m_throw_named(vm, "TypeError",
                      "TypedArray iterator called on a non-typed array");
    return m_obj_value(iter_mint(vm, thisv, 1, 4));
}
static MValue native_ta_entries(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_typedarray(thisv))
        m_throw_named(vm, "TypeError",
                      "TypedArray iterator called on a non-typed array");
    return m_obj_value(iter_mint(vm, thisv, 1, 5));
}
static const MNativeEntry kIterBuiltinNatives[] = {
    {"arrayIterator", native_arr_symbol_iterator},
    {"arrayIteratorNext", native_arr_iter_next},
    {"setIterator", native_set_symbol_iterator},
    {"setIteratorNext", native_set_iter_next},
    {"mapIterator", native_map_symbol_iterator},
    {"mapIteratorNext", native_map_iter_next},
    {"stringIterator", native_str_symbol_iterator},
    {"stringIteratorNext", native_str_iter_next},
    /* the legacy per-kind slots stay registered (the binary layout is
     * locked) but point at the unified family natives — the hidden
     * "kd" kind slot disambiguates at runtime, never the offset */
    {"setEntriesIteratorNext", native_set_iter_next},
    {"mapKeysIteratorNext", native_map_iter_next},
    {"mapValsIteratorNext", native_map_iter_next},
    /* the resident carries the spec own-name — %IteratorPrototype%
     * [Symbol.iterator]'s fn is "[Symbol.iterator]" (was "iteratorSelf") */
    {"[Symbol.iterator]", native_iter_self},
    {"arrayKeysIteratorNext", native_arr_iter_next},
    {"arrayEntriesIteratorNext", native_arr_iter_next},
    {"taValuesIteratorNext", native_arr_iter_next},
    {"taKeysIteratorNext", native_arr_iter_next},
    {"taEntriesIteratorNext", native_arr_iter_next},
    /* the RegExp String Iterator's next — appended at the end
     * (the registry layout only grows at the tail) */
    {"regexpStringIteratorNext", native_regexp_string_iter_next},
};


/* ================================================================
 * — the ES2026 Uint8Array base64/hex tier —
 * Uint8Array.fromBase64 / fromHex, %Uint8Array.prototype%.toBase64 /
 * setFromBase64 / toHex / setFromHex. Algorithm pinned probe-by-probe
 * against node 26 (the spec text and node disagree on exactly one
 * corner — trailing extra `=` ("TWE=="); node wins):
 *
 * grammar (any whitespace of {09,0A,0C,0D,20} skipped anywhere,
 * including between groups and inside the final group):
 * 4 data chars → 3 bytes
 * 2 data + "==" at end → 1 byte
 * 3 data + "=" at end → 2 bytes
 * any other '=' placement → SyntaxError
 * "Found a character that cannot be part of a valid base64 string."
 * trailing 1 char → SyntaxError
 * "The base64 input terminates with a single character, excluding padding (=)."
 * trailing 2-3 chars unpadded → loose: 1-2 bytes (spare bits
 * discarded); strict: SyntaxError
 * (same message); stop-before-
 * partial: dropped silently
 * strict → must be fully padded, correct pad
 * counts, zero spare bits
 * ("The base64 input terminates with
 * non-zero padding bits.")
 * data after a padded group → SyntaxError (same "Found a
 * character…" text)
 *
 * setFromBase64/setFromHex write chunkwise into the destination
 * (base64: all-or-nothing 4-char chunks; hex: single bytes); on a
 * mid-stream error, bytes already written stay (probed). {read,
 * written} is reported as a fresh plain object with enumerable
 * data props. maxLength = the destination's capacity; a full
 * maxLength = the destination's capacity; a full destination stops
 * silently at the next chunk boundary (no further scanning); a
 * maxLength of 0 returns without scanning at all. stop-before-
 * partial drops the final partial chunk silently. Hex: even-length
 * check precedes all writes (probed).
 *
 * Deviations (documented): mikro's m_inspect has no intrinsic branches
 * (pre-existing profile gap), so the incompatible-receiver render uses
 * a kind-tag fallback ("[object DataView]" / the typed-array kind
 * name) where node prints #<…>; the invalid-option TypeError uses
 * mikro's m_value_string (spec ToString — "[object Object]", empty
 * string for arrays) where node prints its own inspect format;
 * fn.length stays undefined (the blanket law); global own-key order
 * follows mikro's statics-then-consts planting (engine-wide, blanket);
 * a user subclass of Uint8Array mints a plain instance (the
 * subclass-of-native deviation — the shared methods refuse it, like
 * every native ctor).
 *
 * Node's exact grammar (probed; the spec text and node agree here):
 * whitespace {09,0A,0C,0D,20} is skipped between any two chars,
 * including between data chars and inside the tail; a group is
 * [4 chars] | [3 chars '='] | [2 chars '==']; anything on either
 * side of a terminated group but ws/EOS → "Found a character…";
 * an unpadded tail is: loose → decode (spare bits discarded, a lone
 * char → "single character…"), strict → "single character…" for any
 * partial tail, stop-before-partial → silently dropped.
 * ─────────────────────────────────────────────────────────────── */
#define B64_LOOSE 0
#define B64_STRICT 1
#define B64_SBP 2

static int b64_ws(uint16_t c) {
    return c == 0x20 || c == 0x09 || c == 0x0A || c == 0x0D || c == 0x0C;
}
/* char → 6 bits, -1 invalid. base64url maps -_→+/ and rejects +/ */
static int b64_val(uint16_t c, int isUrl) {
    uint16_t u = c;
    if (isUrl) {
        if (u == '-') u = '+';
        else if (u == '_') u = '/';
        else if (u == '+' || u == '/') return -1;
    }
    if (u >= 'A' && u <= 'Z') return (int)(u - 'A');
    if (u >= 'a' && u <= 'z') return (int)(u - 'a' + 26);
    if (u >= '0' && u <= '9') return (int)(u - '0' + 52);
    if (u == '+') return 62;
    if (u == '/') return 63;
    return -1;
}

typedef struct {
    uint8_t* out;
    size_t cap;    /* maxLength (dst capacity; (size_t)len for from*) */
    uint32_t n;    /* bytes written */
    uint32_t read; /* chars consumed (incl. padding) */
} B64Sink;

typedef enum { B64_OK = 1, B64_ERR_FOUND = -1, B64_ERR_SINGLE = -2,
               B64_ERR_EXTRA = -3 } B64Result;

/* the padded/unpadded final decode. strict requires zero spare bits
 * ("The base64 input terminates with non-zero padding bits.").
 * All-or-nothing: if the tail's bytes don't fit, nothing is written
 * and read stays at the last group boundary (probed). `mark` is the
 * index that read should reach on a full write. */
static B64Result b64_finish_final(B64Sink* sink, const uint8_t v[4],
                                  uint32_t nv, int handling, uint32_t mark) {
    size_t remaining = sink->cap - sink->n;
    if (nv == 2) {
        if (handling == B64_STRICT && (v[1] & 0x0F) != 0)
            return B64_ERR_EXTRA;
        if (remaining >= 1) {
            sink->out[sink->n++] = (uint8_t)((v[0] << 2) | (v[1] >> 4));
            sink->read = mark;
        }
        return B64_OK;
    }
    /* nv == 3 */
    if (handling == B64_STRICT && (v[2] & 0x03) != 0)
        return B64_ERR_EXTRA;
    if (remaining >= 2) {
        sink->out[sink->n++] = (uint8_t)((v[0] << 2) | (v[1] >> 4));
        sink->out[sink->n++] =
            (uint8_t)(((v[1] & 0x0F) << 4) | (v[2] >> 2));
        sink->read = mark;
    }
    return B64_OK;
}

/* The FromBase64 engine (full spec shape, maxLength = sink capacity).
 * Returns B64_OK or one of the error codes; sink->read/n updated. */
static B64Result b64_decode_units(MString* s, int isUrl, int handling,
                            B64Sink* sink) {
    uint32_t len = s->len;
    uint32_t i = 0;
    uint8_t v[4];
    uint32_t nv = 0;
    if (sink->cap == 0) return B64_OK; /* maxLength = 0: no scanning at all */
    for (;;) {
        uint32_t j = i;
        while (j < len && b64_ws(s->units[j])) j++;
        i = j;
        if (i >= len) {
            /* unpadded tail at end of input (ws skipped) */
            if (nv == 0) {
                sink->read = len; /* the trailing ws tail counts as read */
                return B64_OK;
            }
            if (handling == B64_SBP) return B64_OK; /* any partial tail dropped */
            if (nv == 1) return B64_ERR_SINGLE;
            if (handling == B64_STRICT)
                return B64_ERR_SINGLE; /* strict: no partial tails at all */
            /* loose: spare bits discarded (or tail dropped when full) */
            return b64_finish_final(sink, v, nv, handling, len);
        }
        uint16_t c = s->units[i];
        if (c != '=' && nv == 3) {
            /* all-or-nothing: the 4th char completes a group that needs
             * 3 bytes — if the dst can't hold them, stop silently before
             * any validation of this chunk (probed). A '=' as the 4th
             * char is a 2-byte padded tail — legal when 2 bytes fit */
            if (sink->cap - sink->n < 3) return B64_OK;
        }
        if (c == '=') {
            if (nv == 1) {
                /* 'A=' / 'A==' → single-character error; anything else →
                 * "Found a character…" (probed: sbp/strict identical) */
                i++;
                uint32_t k = i;
                while (k < len && b64_ws(s->units[k])) k++;
                if (k < len && s->units[k] == '=') {
                    k++;
                    while (k < len && b64_ws(s->units[k])) k++;
                }
                if (k < len) return B64_ERR_FOUND;
                return B64_ERR_SINGLE;
            }
            if (nv == 0) return B64_ERR_FOUND;
            i++;
            uint32_t k = i;
            while (k < len && b64_ws(s->units[k])) k++;
            if (nv == 2) {
                if (k >= len) {
                    if (handling == B64_SBP) return B64_OK; /* silent stop */
                    return handling == B64_STRICT ? B64_ERR_SINGLE
                                                  : B64_ERR_FOUND; /* 'TQ=' */
                }
                if (s->units[k] != '=') return B64_ERR_FOUND; /* 'TQ=A' */
                k++;
                while (k < len && b64_ws(s->units[k])) k++;
                if (k < len) return B64_ERR_FOUND; /* data after '==' */
                return b64_finish_final(sink, v, 2, handling, len);
            }
            /* nv == 3: a single '=' then only ws/EOS */
            if (k < len) return B64_ERR_FOUND;
            return b64_finish_final(sink, v, 3, handling, len);
        }
        int bits = b64_val(c, isUrl);
        if (bits < 0) return B64_ERR_FOUND;
        v[nv++] = (uint8_t)bits;
        i++;
        if (nv == 4) {
            sink->out[sink->n++] = (uint8_t)((v[0] << 2) | (v[1] >> 4));
            sink->out[sink->n++] = (uint8_t)(((v[1] & 0x0F) << 4) | (v[2] >> 2));
            sink->out[sink->n++] = (uint8_t)(((v[2] & 0x03) << 6) | v[3]);
            nv = 0;
            sink->read = i;
        }
    }
}

static void b64_throw(VM* vm, B64Result r) {
    switch (r) {
        case B64_ERR_FOUND:
            m_throw_named(vm, "SyntaxError",
                          "Found a character that cannot be part of a valid base64 string.");
        case B64_ERR_SINGLE:
            m_throw_named(vm, "SyntaxError",
                          "The base64 input terminates with a single character, excluding padding (=).");
        case B64_ERR_EXTRA:
            m_throw_named(vm, "SyntaxError",
                          "The base64 input terminates with non-zero padding bits.");
        default: break;
    }
}

static int hex_val(uint16_t c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return (int)(c - 'A') + 10;
    return -1;
}

/* mint a fresh Uint8Array of n bytes from a malloc'd staging buffer */
static MValue b64_mint_u8(VM* vm, const uint8_t* bytes, uint32_t n) {
    (void)vm;
    MArrayBuffer* buf = m_array_buffer_new((size_t)n);
    if (n && buf->bytes) memcpy(buf->bytes, bytes, n);
    MTypedArray* t = m_typedarray_new(buf, 0, n, TA_UINT8);
    return m_typedarray_value(t);
}

/* — fromHex (allocating, %TypedArray% static) — maxLength = ∞ — */
static MValue native_uint8_from_hex(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    (void)thisv;
    MValue arg = argc > 0 ? args[0] : M_UNDEFINED;
    if (!m_is_string(arg))
        m_throw_named(vm, "TypeError", "input argument must be a string");
    MString* s = (MString*)m_as_ptr(arg);
    uint32_t len = s->len;
    if (len % 2 != 0)
        m_throw_named(vm, "SyntaxError",
                      "Input string must contain hex characters in even length");
    uint32_t n = len / 2;
    uint8_t* tmp = n ? malloc(n) : NULL;
    if (n && !tmp) m_fatal("out of memory");
    for (uint32_t i = 0; i < n; i++) {
        uint16_t hi = s->units[i * 2];
        uint16_t lo = s->units[i * 2 + 1];
        int h = hex_val(hi), l = hex_val(lo);
        if (h < 0 || l < 0) {
            free(tmp);
            m_throw_named(vm, "SyntaxError",
                          "Input string must contain hex characters in even length");
        }
        tmp[i] = (uint8_t)((h << 4) | l);
    }
    MValue out = b64_mint_u8(vm, tmp, n);
    free(tmp);
    return out;
}

/* — shared options plumbing (fromBase64 / setFromBase64 / toBase64) —
 * node law: options undefined → defaults; any non-object → TypeError
 * "invalid_argument" (null included); extra keys ignored; alphabet
 * must be "base64"|"base64url", lastChunkHandling one of the three —
 * anything else → TypeError "invalid option <value>" (value as node
 * renders it). omitPadding is plain ToBoolean. */
static void b64_bad_option(VM* vm, MValue v) {
    char buf[240];
    snprintf(buf, sizeof buf, "invalid option %s",
             m_str_utf8dup(m_value_string(v)));
    m_throw_named(vm, "TypeError", "%s", buf);
}

static int b64_opt_alphabet(VM* vm, MValue opts, int* isUrl) {
    *isUrl = 0;
    MValue av = get_prop_key(vm, opts, m_ptr_value(m_string_new("alphabet", 8)));
    if (av == M_UNDEFINED) return 1; /* absent: default */
    if (!m_is_string(av)) b64_bad_option(vm, av);
    const char* as = m_str_utf8dup(m_as_string(av));
    if (strcmp(as, "base64") == 0) return 1;
    if (strcmp(as, "base64url") == 0) { *isUrl = 1; return 1; }
    b64_bad_option(vm, av);
    return 0;
}

static int b64_opt_lench(VM* vm, MValue opts, int* handling) {
    *handling = B64_LOOSE;
    MValue lv = get_prop_key(vm, opts,
        m_ptr_value(m_string_new("lastChunkHandling", 17)));
    if (lv == M_UNDEFINED) return 1;
    if (!m_is_string(lv)) b64_bad_option(vm, lv);
    const char* ls = m_str_utf8dup(m_as_string(lv));
    if (strcmp(ls, "loose") == 0) return 1;
    if (strcmp(ls, "strict") == 0) { *handling = B64_STRICT; return 1; }
    if (strcmp(ls, "stop-before-partial") == 0) { *handling = B64_SBP; return 1; }
    b64_bad_option(vm, lv);
    return 0;
}

static MValue native_uint8_from_base64(VM* vm, MValue thisv, MValue* args,
                                       uint32_t argc) {
    (void)thisv;
    MValue arg = argc > 0 ? args[0] : M_UNDEFINED;
    if (!m_is_string(arg))
        m_throw_named(vm, "TypeError", "input argument must be a string");
    MString* s = (MString*)m_as_ptr(arg);
    MValue opts = argc > 1 ? args[1] : M_UNDEFINED;
    int isUrl = 0, handling = B64_LOOSE;
    if (opts == M_UNDEFINED) {
        /* defaults */
    } else if (!it_is_object_like(opts)) {
        m_throw_named(vm, "TypeError", "invalid_argument");
    } else {
        b64_opt_alphabet(vm, opts, &isUrl);
        b64_opt_lench(vm, opts, &handling);
    }
    size_t cap = (size_t)s->len + 4; /* output ≤ input length */
    uint8_t* tmp = malloc(cap);
    if (!tmp) m_fatal("out of memory");
    B64Sink sink = { tmp, cap, 0, 0 };
    B64Result r = b64_decode_units(s, isUrl, handling, &sink);
    if (r != B64_OK) {
        free(tmp);
        b64_throw(vm, r);
    }
    MValue out = b64_mint_u8(vm, tmp, sink.n);
    free(tmp);
    return out;
}

/* — the Uint8Array receiver check (kind-shared) — */
/* mikro's m_inspect has no intrinsic branches (DataView/TypedArray/
 * ArrayBuffer render as the empty string — pre-existing profile gap);
 * fall back to the kind's toString tag so the message never trails
 * off into white space */
static void it_u8_rx_tag(VM* vm, MValue v, char* out, size_t cap) {
    MString* ins = m_inspect(vm, v);
    char* cs = ins ? m_str_utf8dup(ins) : strdup("");
    if (!cs) m_fatal("out of memory");
    if (cs[0]) {
        snprintf(out, cap, "%s", cs);
        free(cs);
        return;
    }
    free(cs);
    if (m_is_dataview(v)) snprintf(out, cap, "[object DataView]");
    else if (m_is_typedarray(v))
        snprintf(out, cap, "[object %s]",
                 m_ta_kind_name(m_as_typedarray(v)->elemKind));
    else if (m_is_arraybuffer(v)) snprintf(out, cap, "[object ArrayBuffer]");
    else {
        char* vs = m_str_utf8dup(m_value_string(v));
        snprintf(out, cap, "%s", vs);
        free(vs);
    }
}

static MTypedArray* it_u8_rx(VM* vm, MValue thisv, const char* meth) {
    if (!m_is_typedarray(thisv))
        goto incompatible;
    MTypedArray* t = m_as_typedarray(thisv);
    if (t->elemKind != TA_UINT8)
        goto incompatible;
    return t;
incompatible:
    {
        char tag[280], buf[400];
        it_u8_rx_tag(vm, thisv, tag, sizeof tag);
        snprintf(buf, sizeof buf,
                 "Method Uint8Array.prototype.%s called on incompatible receiver %s",
                 meth, tag);
        m_throw_named(vm, "TypeError", "%s", buf);
        return NULL;
    }
}

/* read dst bytes for encodes */
static void u8_bytes(MTypedArray* t, uint8_t* tmp, uint32_t n) {
    memcpy(tmp, t->buf->bytes + t->byteOffset, n);
}

static const char kB64Std[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char kB64Url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static const char kHexLoDigits[] = "0123456789abcdef";

static MString* b64_encode_units(const uint8_t* b, uint32_t n, int isUrl,
                                 int omitPadding) {
    const char* alpha = isUrl ? kB64Url : kB64Std;
    uint32_t groups = (n + 2) / 3;
    uint32_t outLen = groups * 4;
    char* out = malloc(outLen + 1);
    if (!out) m_fatal("out of memory");
    uint32_t j = 0;
    for (uint32_t i = 0; i < n; i += 3) {
        uint32_t rem = n - i;
        uint32_t w = rem >= 3 ? 3 : rem;
        uint32_t triple = ((uint32_t)b[i] << 16) |
                          (w > 1 ? (uint32_t)b[i + 1] << 8 : 0) |
                          (w > 2 ? (uint32_t)b[i + 2] : 0);
        out[j++] = alpha[(triple >> 18) & 0x3F];
        out[j++] = alpha[(triple >> 12) & 0x3F];
        if (w == 3) {
            out[j++] = alpha[(triple >> 6) & 0x3F];
            out[j++] = alpha[triple & 0x3F];
        } else if (!omitPadding) {
            if (w == 2) {
                out[j++] = alpha[(triple >> 6) & 0x3F];
                out[j++] = '=';
            } else {
                out[j++] = '=';
                out[j++] = '=';
            }
        } else {
            if (w == 2) out[j++] = alpha[(triple >> 6) & 0x3F];
        }
    }
    out[j] = '\0';
    MString* s = m_string_new(out, j);
    free(out);
    return s;
}

static MString* hex_encode_units(const uint8_t* b, uint32_t n) {
    uint32_t outLen = n * 2;
    char* out = malloc(outLen + 1);
    if (!out) m_fatal("out of memory");
    for (uint32_t i = 0; i < n; i++) {
        out[i * 2] = kHexLoDigits[(b[i] >> 4) & 0xF];
        out[i * 2 + 1] = kHexLoDigits[b[i] & 0xF];
    }
    out[outLen] = '\0';
    MString* s = m_string_new(out, outLen);
    free(out);
    return s;
}

/* options for toBase64: {alphabet?, omitPadding?} */
static void b64_encode_opts(VM* vm, MValue opts, int* isUrl, int* omit) {
    *isUrl = 0;
    *omit = 0;
    /* validation loop shared with decode: alphabet */
    if (opts == M_UNDEFINED) return;
    if (!it_is_object_like(opts))
        m_throw_named(vm, "TypeError", "invalid_argument");
    b64_opt_alphabet(vm, opts, isUrl);
    MValue ov = get_prop_key(vm, opts,
        m_ptr_value(m_string_new("omitPadding", 11)));
    if (ov != M_UNDEFINED) *omit = m_truthy(ov);
}

static MValue native_uint8_to_base64(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    MTypedArray* t = it_u8_rx(vm, thisv, "toBase64");
    /* the options (and their getters) run before the byte read — the
     * alphabet getter may mutate the buffer and the conversion sees
     * the mutation (t262 Uint8Array/toBase64/option-coercion pins it) */
    MValue opts = argc > 0 ? args[0] : M_UNDEFINED;
    int isUrl, omit;
    b64_encode_opts(vm, opts, &isUrl, &omit);
    uint32_t n = t->length;
    uint8_t* tmp = n ? malloc(n) : NULL;
    if (n && !tmp) m_fatal("out of memory");
    if (n) u8_bytes(t, tmp, n);
    MString* s = b64_encode_units(tmp ? tmp : (const uint8_t*)"", n, isUrl,
                                  omit);
    free(tmp);
    return m_ptr_value(s);
}

static MValue native_uint8_to_hex(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    (void)args; (void)argc;
    MTypedArray* t = it_u8_rx(vm, thisv, "toHex");
    uint32_t n = t->length;
    uint8_t* tmp = n ? malloc(n) : NULL;
    if (n && !tmp) m_fatal("out of memory");
    if (n) u8_bytes(t, tmp, n);
    MString* s = hex_encode_units(tmp ? tmp : (const uint8_t*)"", n);
    free(tmp);
    return m_ptr_value(s);
}

/* {read, written} — a fresh plain object, OrdinaryObjectCreate shape */
static MValue b64_rw_object(VM* vm, uint32_t read, uint32_t written) {
    (void)vm;
    MObject* o = m_object_new();
    o->proto = m_object_proto_object();
    m_object_set(o, m_ptr_value(m_string_new("read", 4)),
                 m_number_value((double)read));
    m_object_set(o, m_ptr_value(m_string_new("written", 7)),
                 m_number_value((double)written));
    return m_obj_value(o);
}

/* decode-into-dst shared by setFromBase64/setFromHex */
static MValue b64_set_from(VM* vm, MValue thisv, MValue* args, uint32_t argc,
                           int isHex) {
    const char* meth = isHex ? "setFromHex" : "setFromBase64";
    MTypedArray* t = it_u8_rx(vm, thisv, meth);
    MValue arg = argc > 0 ? args[0] : M_UNDEFINED;
    if (!m_is_string(arg))
        m_throw_named(vm, "TypeError", "input argument must be a string");
    MString* s = (MString*)m_as_ptr(arg);
    uint32_t cap = t->length;
    uint8_t* dst = t->buf->bytes ? t->buf->bytes + t->byteOffset : NULL;

    if (isHex) {
        uint32_t len = s->len;
        if (len % 2 != 0)
            m_throw_named(vm, "SyntaxError",
                          "Input string must contain hex characters in even length");
        uint32_t n = 0;
        uint32_t i = 0;
        while (i + 1 < len && n < cap) {
            int h = hex_val(s->units[i]);
            int l = hex_val(s->units[i + 1]);
            if (h < 0 || l < 0)
                m_throw_named(vm, "SyntaxError",
                              "Input string must contain hex characters in even length");
            dst[n++] = (uint8_t)((h << 4) | l);
            i += 2;
        }
        return b64_rw_object(vm, i, n);
    }

    /* base64 */
    MValue opts = argc > 1 ? args[1] : M_UNDEFINED;
    int isUrl = 0, handling = B64_LOOSE;
    if (opts == M_UNDEFINED) {
        /* defaults */
    } else if (!it_is_object_like(opts)) {
        m_throw_named(vm, "TypeError", "invalid_argument");
    } else {
        b64_opt_alphabet(vm, opts, &isUrl);
        b64_opt_lench(vm, opts, &handling);
    }
    B64Sink sink = { dst, cap, 0, 0 };
    B64Result r = b64_decode_units(s, isUrl, handling, &sink);
    if (r != B64_OK) b64_throw(vm, r);
    return b64_rw_object(vm, sink.read, sink.n);
}

static MValue native_uint8_set_from_base64(VM* vm, MValue thisv, MValue* args,
                                           uint32_t argc) {
    return b64_set_from(vm, thisv, args, argc, 0);
}
static MValue native_uint8_set_from_hex(VM* vm, MValue thisv, MValue* args,
                                        uint32_t argc) {
    return b64_set_from(vm, thisv, args, argc, 1);
}

/* node: the Uint8Array global owns only fromBase64/fromHex — from/of
 * stay inherited from %TypedArray% via the fnProto link (the taStatics
 * path above refuses to plant them as own props) */
static const MNativeEntry kUint8StaticsNatives[] = {
    {"fromBase64", native_uint8_from_base64},
    {"fromHex", native_uint8_from_hex},
};
static const MNativeEntry kUint8MethodsNatives[] = {
    {"toBase64", native_uint8_to_base64},
    {"setFromBase64", native_uint8_set_from_base64},
    {"toHex", native_uint8_to_hex},
    {"setFromHex", native_uint8_set_from_hex},
};

const MNativeEntry* m_uint8_statics_natives(uint32_t* count) {
    *count = sizeof kUint8StaticsNatives / sizeof kUint8StaticsNatives[0];
    return kUint8StaticsNatives;
}
const MNativeEntry* m_uint8_methods_natives(uint32_t* count) {
    *count = sizeof kUint8MethodsNatives / sizeof kUint8MethodsNatives[0];
    return kUint8MethodsNatives;
}

/* ═══ the ES2026 riders tier ═══
 * Error.isError (ES2026): is the value a real Error-family instance?
 * mikro mints error carriers with the isErrorObject marker (host.c /
 * object.c error ctor paths), never by walking a prototype — so
 * Object.create(Error.prototype) and error-shaped plain objects are
 * false (node-true), AggregateError and user subclasses are true
 * (node-true), 0 args → false (node-true). The arity/`this` are
 * irrelevant to the result (node probed call with any receiver).
 *
 * RegExp.escape (ES2025): node 26 is the law; the spec algorithm
 * (22.2.5.1.1 EncodeForRegExpEscape + the first-code-point rule) is
 * implemented exactly:
 *
 * input must be a String — anything else → TypeError
 * "input argument must be a string" (no coercion, even from an
 * object with toString — probed)
 * per code point (astral pairs stay whole):
 * a. the first code point, if DecimalDigit/AsciiLetter → \xNN
 * (2 lowercase hex; '_' is not escaped, even first)
 * b. SyntaxCharacter (^ $ \ . * + ? [ ] { } |) or '/' →
 * a reverse SOLIDUS and the char itself
 * c. control escapes (Table 63): 09 \t, 0A \n, 0B \v, 0C \f, 0D \r
 * d. otherPunctuators (",-=<>#&!%:;@~'`" + '"'), or WhiteSpace, or
 * LineTerminator, or a surrogate-valued code point →
 * cp ≤ 0xFF → \xNN (2 lowercase hex); else \uNNNN (cp ≤ 0xFFFF —
 * astral code points never match this arm)
 * e. otherwise the code point itself
 *
 * Node's exact output for these rules is byte-pinned by the corpus
 * pin (test/regexp-escape.js).
 * ─────────────────────────────────────────────────────────────── */
static MValue native_error_is_error(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    (void)vm; (void)thisv;
    MValue v = argc > 0 ? args[0] : M_UNDEFINED;
    return (m_is_obj(v) && m_as_obj(v)->isErrorObject) ? M_TRUE : M_FALSE;
}

static int rx_syntax(uint32_t cp) {
    switch (cp) {
        case '^': case '$': case '\\': case '.': case '*': case '+':
        case '?': case '(': case ')': case '[': case ']': case '{':
        case '}': case '|': case '/': return 1;
        default: return 0;
    }
}
static int rx_ws(uint32_t cp) { /* WhiteSpace ∪ LineTerminator */
    if (cp > 0xFFFF) return 0;
    uint16_t c = (uint16_t)cp;
    switch (c) {
        case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x20:
        case 0xA0: case 0x1680: case 0x2028: case 0x2029: case 0x202F:
        case 0x205F: case 0x3000: case 0xFEFF: return 1;
        default: return c >= 0x2000 && c <= 0x200A;
    }
}
static int rx_other_pnct(uint32_t cp) {
    switch (cp) {
        case ',': case '-': case '=': case '<': case '>': case '#':
        case '&': case '!': case '%': case ':': case ';': case '@':
        case '~': case '\'': case '`': case '"': return 1;
        default: return 0;
    }
}
static void rx_hex(uint16_t* out, uint32_t* n, uint32_t v, int width) {
    static const char kH[] = "0123456789abcdef";
    for (int k = width - 1; k >= 0; k--)
        out[(*n)++] = (uint16_t)kH[(v >> (uint32_t)(k * 4)) & 0xF];
}
static MValue native_regexp_escape(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)thisv;
    MValue v = argc > 0 ? args[0] : M_UNDEFINED;
    if (!m_is_string(v))
        m_throw_named(vm, "TypeError", "input argument must be a string");
    MString* s = (MString*)m_as_ptr(v);
    uint32_t len = s->len, cap = len * 6 + 16, n = 0;
    uint16_t* out = malloc((size_t)cap * sizeof(uint16_t));
    if (!out) m_fatal("out of memory");
#define RX_U(ch) do { out[n++] = (uint16_t)(ch); } while (0)
    int first = 1;
    for (uint32_t i = 0; i < len; i++) {
        uint32_t cp = s->units[i];
        int pair = 0;
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            uint16_t lo = s->units[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + (((uint32_t)cp - 0xD800) << 10) +
                     ((uint32_t)lo - 0xDC00);
                pair = 1;
            }
        }
        if (pair) i += 1;
        if (first && ((cp >= '0' && cp <= '9') ||
                      (cp >= 'A' && cp <= 'Z') ||
                      (cp >= 'a' && cp <= 'z'))) {
            RX_U('\\'); RX_U('x'); rx_hex(out, &n, cp, 2);
            first = 0;
            continue;
        }
        first = 0;
        if (rx_syntax(cp)) { RX_U('\\'); RX_U(cp); continue; }
        if (cp == 0x09) { RX_U('\\'); RX_U('t'); continue; }
        if (cp == 0x0A) { RX_U('\\'); RX_U('n'); continue; }
        if (cp == 0x0B) { RX_U('\\'); RX_U('v'); continue; }
        if (cp == 0x0C) { RX_U('\\'); RX_U('f'); continue; }
        if (cp == 0x0D) { RX_U('\\'); RX_U('r'); continue; }
        if (rx_other_pnct(cp) || rx_ws(cp) ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            if (cp <= 0xFF) { RX_U('\\'); RX_U('x'); rx_hex(out, &n, cp, 2); }
            else { RX_U('\\'); RX_U('u'); rx_hex(out, &n, cp, 4); }
            continue;
        }
        if (cp > 0xFFFF) {
            out[n++] = (uint16_t)(0xD800 + ((cp - 0x10000) >> 10));
            out[n++] = (uint16_t)(0xDC00 + ((cp - 0x10000) & 0x3FF));
            continue;
        }
        RX_U(cp);
    }
#undef RX_U
    MString* r = m_string_units(out, n);
    free(out);
    return m_ptr_value(r);
}

static const MNativeEntry kErrorStaticsNatives[] = {
    {"isError", native_error_is_error},
};
static const MNativeEntry kRegExpStaticsNatives[] = {
    {"escape", native_regexp_escape},
};

const MNativeEntry* m_error_statics_natives(uint32_t* count) {
    *count = sizeof kErrorStaticsNatives / sizeof kErrorStaticsNatives[0];
    return kErrorStaticsNatives;
}
const MNativeEntry* m_regexp_statics_natives(uint32_t* count) {
    *count = sizeof kRegExpStaticsNatives / sizeof kRegExpStaticsNatives[0];
    return kRegExpStaticsNatives;
}

int spec_is_object(MValue v);

/* — the per-instance [[Prototype]] override for the special
 * structs (OrdinaryCreateFromConstructor with new.target's .prototype):
 * a subclassed native (`class SubPromise extends Promise`) mints its
 * instance with new.target.prototype as the [[Prototype]]. null = the
 * flat kind-proto chain answers (the default for direct `new Promise`). */
MObject* m_special_proto_override(MValue v);
void m_special_set_proto(MValue v, MObject* p);

/* ═══ the ES2025 Iterator helpers tier ═══
 * Iterator.from, the eleven %Iterator.prototype% methods (reduce,
 * toArray, forEach, some, every, find, map, filter, take, drop,
 * flatMap), the shared %IteratorHelper% internal-slot prototype and
 * %WrapForValidIterator% prototype, and the abstract Iterator
 * constructor. Spec law pinned probe-by-probe against node 26:
 * - Iterator.from: GetIteratorFlattenable(obj, iterate-strings) —
 * String primitives box first; non-Object else TypeError
 * ("Iterator.from called on non-object"); @@iterator GetMethod'd
 * raw (a throwing getter propagates with no close); method absent
 * → next-only wrap; OrdinaryHasInstance(%Iterator%, iterator)
 * true → returned as-is (identity); otherwise the wrapper mints
 * with the captured NextMethod (raw eager Get — validated only at
 * call time, never at creation).
 * - The helpers mint %IteratorHelper% instances: lazy, one shared
 * prototype, [[UnderlyingIterators]] slot "hs", the captured
 * NextMethod "nm", the callback "cb", the mode "md" (1 map, 2
 * filter, 3 take, 4 drop, 5 flatMap), the counter "ii", flatMap's
 * in-flight sub-iterator "ac"/"an", the state "st" (0 fresh,
 * 1 started, 2 done). A bad callback/limit closes the source
 * (record exists before the checks); the eager next-Get does not
 * (plain ? GetIteratorDirect); coercions (take/drop limit) go
 * through IfAbruptCloseIterator — close-on-abrupt.
 * - Terminals (forEach/some/every/find/reduce/toArray) run the
 * drain inline: natural exhaustion never closes; early exits
 * (some/every/find) close with a NormalCompletion (close failures
 * propagate); callback throws close with a throw completion
 * (the original error wins).
 * Node-true texts kept verbatim where node spells them: "Reduce of a
 * done iterator with no initial value", "… must be positive", "return
 * called on non-object", "%s is not iterable", "Iterator.prototype.%s
 * called on non-object" (mikro's form), the "%s is not a function" /
 * "number N is not a function" shapes (mikro's type-prefix law,
 * node-identical for primitives). The inspect rendering of objects
 * stays mikro's ([object Object] — node prints #<Object>; documented
 * deviation). */


int it_is_object_like(MValue v) {
    return m_is_obj(v) || m_is_arr(v) || m_is_set(v) || m_is_map(v) ||
           m_is_fn(v) || m_is_typedarray(v) || m_is_buffer(v) ||
           m_is_arraybuffer(v) || m_is_dataview(v) || m_is_promise(v);
}

/* OrdinaryHasInstance(%Iterator%, v): walk v's proto chain for the
 * shared %IteratorPrototype% (every minted iterator/helper/wrap chains
 * to it; sync generator faces chain through %GeneratorPrototype%).
 * Non-chainable values never match. */
int it_is_iterator_instance(VM* vm, MValue v) {
    (void)vm;
    MObject* base = m_iter_base_proto();
    if (!base) return 0;
    MObject* p = NULL;
    if (m_is_obj(v)) p = m_as_obj(v)->proto;
    for (int depth = 0; p && depth < 64; depth++) {
        if (p == base) return 1;
        p = p->proto;
    }
    return 0;
}

MValue it_key(const char* two) {
    return m_ptr_value(iter_state_key(two));
}

MValue it_slot_get(MObject* o, const char* two) {
    return m_object_get(o, it_key(two));
}

void it_slot_set(MObject* o, const char* two, MValue v) {
    m_object_set(o, it_key(two), v);
}

/* a wrap/helper sized up by hidden slots (the internal-slot law —
 * foreign receivers miss the slot and get the incompatible-receiver
 * TypeError) */
int it_wrap_of(MObject* o) {
    return m_object_find(o, it_key("hs")) != NULL &&
           m_object_find(o, it_key("nm")) != NULL &&
           m_object_find(o, it_key("md")) == NULL;
}
int it_helper_of(MObject* o) {
    MValue* md = m_object_find(o, it_key("md"));
    return md && m_is_number(*md) && m_object_find(o, it_key("hs")) != NULL;
}

/* %IteratorHelper% mint: called after the callback/limit checks and
 * the GetIteratorDirect capture (spec order). */
MObject* iter_helper_mint(VM* vm, MValue src, MValue nm,
                                 MValue cb, uint32_t mode, double counter) {
    (void)vm;
    MObject* it = m_object_new();
    it->proto = m_iter_helper_proto();
    it_slot_set(it, "hs", src);
    it_slot_set(it, "nm", nm); /* captured NextMethod — raw, spec */
    it_slot_set(it, "cb", cb);
    it_slot_set(it, "md", m_number_value((double)mode));
    it_slot_set(it, "ii", m_number_value(counter));
    it_slot_set(it, "st", m_number_value(0)); /* fresh */
    return it;
}

/* %WrapForValidIterator% mint (nm already captured) */
MObject* iter_wrap_mint(VM* vm, MValue src, MValue nm) {
    (void)vm;
    MObject* it = m_object_new();
    it->proto = m_wrap_iter_proto();
    it_slot_set(it, "hs", src);
    it_slot_set(it, "nm", nm);
    return it;
}

/* the type-prefix law for "not a function" messages (mikro's own
 * m_iterator_close shape; node-identical for primitives) */
static const char* it_type_prefix(MValue v) {
    if (m_is_number(v)) return "number";
    if (m_is_string(v)) return "string";
    if (m_is_bool(v)) return "boolean";
    if (m_is_sym(v)) return "symbol";
    return "object";
}
void it_throw_not_callable(VM* vm, MValue v) {
    char buf[200];
    snprintf(buf, sizeof buf, "%s %s is not a function",
             it_type_prefix(v), m_str_utf8dup(m_value_string(v)));
    m_throw_named(vm, "TypeError", "%s", buf);
}

/* IteratorComplete/IteratorValue absorption on the result object:
 * three-way — 0 value, 1 done, 2 threw (caught holds the exception,
 * close already ran) */
int it_step_catch_c(VM* vm, MValue src, MValue nm, MValue* valueOut,
                           MValue* caught, int closeOnAbrupt) {
    /* the spec's IteratorStepValue law: a source-step abrupt
     * propagates — it never closes the source (node 26 probed on
     * all four abrupt kinds, sync map/take/drop: no return() is
     * called) unless the caller asks for the close (Iterator.concat's
     * inner record: every abrupt — next throw, non-object result,
     * done/value getter abrupt — calls the inner's return() exactly
     * once, swallow-whole; node 26 probed). Only callback abrupts
     * and the consumer's .return() close otherwise. */
    int threw = 0;
    MValue res = m_call_absorbing_this0(vm, nm, src, &threw);
    if (threw) {
        if (closeOnAbrupt) (void)m_iterator_close(vm, src, 1);
        *caught = res;
        return IT_STEP_THROW;
    }
    if (!it_is_object_like(res)) {
        char buf[240];
        snprintf(buf, sizeof buf, "Iterator result %s is not an object",
                 m_str_utf8dup(m_inspect(vm, res)));
        if (closeOnAbrupt) (void)m_iterator_close(vm, src, 1);
        *caught = m_error_value(vm, "TypeError", buf);
        return IT_STEP_THROW;
    }
    int abr = 0;
    MValue doneV = m_get_absorbing(vm, res,
                                   m_ptr_value(m_string_new("done", 4)),
                                   &abr);
    if (abr) {
        if (closeOnAbrupt) (void)m_iterator_close(vm, src, 1);
        *caught = doneV;
        return IT_STEP_THROW;
    }
    if (m_truthy(doneV)) return IT_STEP_DONE;
    abr = 0;
    MValue valV = m_get_absorbing(vm, res,
                                  m_ptr_value(m_string_new("value", 5)),
                                  &abr);
    if (abr) {
        if (closeOnAbrupt) (void)m_iterator_close(vm, src, 1);
        *caught = valV;
        return IT_STEP_THROW;
    }
    *valueOut = valV;
    return IT_STEP_VALUE;
}
int it_step_catch(VM* vm, MValue src, MValue nm, MValue* valueOut,
                         MValue* caught) {
    (void)src;
    return it_step_catch_c(vm, src, nm, valueOut, caught, 0);
}

/* the NormalCompletion close for early-exit terminals and helper
 * return(): close failures replace the pending completion (inner
 * abrupt / non-object → throws). Returns normally when the close
 * settled (or had nothing to settle). */
void it_close_normal(VM* vm, MValue src) {
    MValue res = m_iterator_close(vm, src, 0);
    if (m_is_iter_done(res)) return;
    if (!it_is_object_like(res))
        m_throw_named(vm, "TypeError", "return called on non-object");
}


static const MNativeEntry kTypedArraySharedNatives[] = {
    {"at", native_typedarray_at},
    {"copyWithin", native_typedarray_copy_within},
    {"entries", native_ta_entries},
    {"every", native_typedarray_every},
    {"fill", native_typedarray_fill},
    {"filter", native_typedarray_filter},
    {"find", native_typedarray_find},
    {"findIndex", native_typedarray_find_index},
    {"findLast", native_typedarray_find_last},
    {"findLastIndex", native_typedarray_find_last_index},
    {"forEach", native_typedarray_forEach},
    {"includes", native_typedarray_includes},
    {"indexOf", native_typedarray_index_of},
    {"join", native_typedarray_join},
    {"keys", native_ta_keys},
    {"lastIndexOf", native_typedarray_last_index_of},
    {"map", native_typedarray_map},
    {"reduce", native_typedarray_reduce},
    {"reduceRight", native_typedarray_reduce_right},
    {"reverse", native_typedarray_reverse},
    {"set", native_typedarray_set},
    {"slice", native_typedarray_slice},
    {"some", native_typedarray_some},
    {"sort", native_typedarray_sort},
    {"subarray", native_typedarray_subarray},
    {"toLocaleString", native_typedarray_to_locale_string},
    {"toReversed", native_typedarray_to_reversed},
    {"toSorted", native_typedarray_to_sorted},
    {"toString", native_typedarray_to_string},
    {"values", native_ta_values},
    {"with", native_typedarray_with},
};

/* — the %TypedArray% intrinsic tier (the typed-array tier): the
 * abstract intrinsic itself rides a hidden, unreferenced-by-globals
 * native. Its own call/construct both throw the spec's error; the
 * four figure accessors and the @@toStringTag brand check are the
 * shared prototype's own accessors — instances keep the C fast
 * paths (same figures), these are the spec face for reflective
 * reads and cross-realm receivers. Messages match node's shape
 * ('#<Object>' is v8's fixed tag for plain-object receivers). */
static MValue native_ta_intrinsic(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "TypeError",
                  "Abstract class TypedArray not directly constructable");
}

static MTypedArray* ta_receiver_or_throw(VM* vm, MValue thisv,
                                         const char* name) {
    if (m_is_typedarray(thisv)) return m_as_typedarray(thisv);
    m_throw_named(vm, "TypeError",
                  "Method get %s called on incompatible receiver "
                  "#<Object>", name);
    return NULL; /* unreachable */
}

static MValue native_ta_buffer_get(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)args; (void)argc;
    MTypedArray* t =
        ta_receiver_or_throw(vm, thisv, "%TypedArray%.prototype.buffer");
    return m_arraybuffer_value(t->buf);
}

static MValue native_ta_byte_length_get(VM* vm, MValue thisv, MValue* args,
                                        uint32_t argc) {
    (void)args; (void)argc;
    MTypedArray* t =
        ta_receiver_or_throw(vm, thisv, "TypedArray.prototype.byteLength");
    return m_number_value((double)t->length *
                          (double)m_ta_kind_size(t->elemKind));
}

static MValue native_ta_byte_offset_get(VM* vm, MValue thisv, MValue* args,
                                        uint32_t argc) {
    (void)args; (void)argc;
    MTypedArray* t =
        ta_receiver_or_throw(vm, thisv, "TypedArray.prototype.byteOffset");
    return m_number_value((double)t->byteOffset);
}

static MValue native_ta_length_get(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)args; (void)argc;
    MTypedArray* t =
        ta_receiver_or_throw(vm, thisv, "TypedArray.prototype.length");
    return m_number_value((double)t->length);
}

static MValue native_ta_tag_get(VM* vm, MValue thisv, MValue* args,
                                uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    if (!m_is_typedarray(thisv)) return M_UNDEFINED; /* v8: no throw */
    MTypedArray* t = m_as_typedarray(thisv);
    const char* nm = m_ta_kind_name(t->elemKind);
    return m_ptr_value(m_string_new(nm, (uint32_t)strlen(nm)));
}

static const MNativeEntry kTaIntrinsicNatives[] = {
    {"TypedArray", native_ta_intrinsic},
};

static const MNativeEntry kTaGetterNatives[] = {
    {"get buffer", native_ta_buffer_get},
    {"get byteLength", native_ta_byte_length_get},
    {"get byteOffset", native_ta_byte_offset_get},
    {"get length", native_ta_length_get},
    {"get [Symbol.toStringTag]", native_ta_tag_get},
};

static MValue native_arraybuffer_byte_length_get(VM* vm, MValue thisv,
                                                 MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    if (!m_is_arraybuffer(thisv))
        m_throw_named(vm, "TypeError",
                      "Method get ArrayBuffer.prototype.byteLength called "
                      "on incompatible receiver #<Object>");
    return m_number_value((double)m_as_arraybuffer(thisv)->byteLength);
}

/* the profile law (object.c: "nothing detaches"): the accessor exists,
 * is getter-only ({e:false,c:true}, node's exact descriptor), and
 * always reads false — so the ordinary-set law is uniform (a write
 * throws) and the no-detach invariant holds. ArrayBuffer's
 * transfer/detach/resize-or-transfer stay unimplemented — the
 * README's exclusion list says so. */
static MValue native_arraybuffer_detached_get(VM* vm, MValue thisv,
                                              MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    if (!m_is_arraybuffer(thisv))
        m_throw_named(vm, "TypeError",
                      "Method get ArrayBuffer.prototype.detached called "
                      "on incompatible receiver #<Object>");
    return M_FALSE;
}

static MValue native_dataview_buffer_get(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    if (!m_is_dataview(thisv))
        m_throw_named(vm, "TypeError",
                      "Method get DataView.prototype.buffer called on "
                      "incompatible receiver #<Object>");
    return m_arraybuffer_value(m_as_dataview(thisv)->buf);
}

static MValue native_dataview_byte_length_get(VM* vm, MValue thisv,
                                              MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    if (!m_is_dataview(thisv))
        m_throw_named(vm, "TypeError",
                      "Method get DataView.prototype.byteLength called on "
                      "incompatible receiver #<Object>");
    return m_number_value((double)m_as_dataview(thisv)->byteLength);
}

static MValue native_dataview_byte_offset_get(VM* vm, MValue thisv,
                                              MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    if (!m_is_dataview(thisv))
        m_throw_named(vm, "TypeError",
                      "Method get DataView.prototype.byteOffset called on "
                      "incompatible receiver #<Object>");
    return m_number_value((double)m_as_dataview(thisv)->byteOffset);
}

static const MNativeEntry kArrayBufferGetterNatives[] = {
    {"get byteLength", native_arraybuffer_byte_length_get},
    {"get detached", native_arraybuffer_detached_get},
};
static const MNativeEntry kDataViewGetterNatives[] = {
    {"get buffer", native_dataview_buffer_get},
    {"get byteLength", native_dataview_byte_length_get},
    {"get byteOffset", native_dataview_byte_offset_get},
};

static const MNativeEntry kTypedArrayStatics[] = {
    {"from", native_typedarray_from},
    {"of", native_typedarray_of},
};

static const MNativeEntry kDataViewCtorNatives[] = {
    {"DataView", native_dataview_ctor},
};
static const MNativeEntry kDataViewMethodNatives[] = {
    {"getInt8", native_dataview_getInt8},
    {"getUint8", native_dataview_getUint8},
    {"getInt16", native_dataview_getInt16},
    {"getUint16", native_dataview_getUint16},
    {"getInt32", native_dataview_getInt32},
    {"getUint32", native_dataview_getUint32},
    {"getFloat32", native_dataview_getFloat32},
    {"getFloat64", native_dataview_getFloat64},
    {"setInt8", native_dataview_setInt8},
    {"setUint8", native_dataview_setUint8},
    {"setInt16", native_dataview_setInt16},
    {"setUint16", native_dataview_setUint16},
    {"setInt32", native_dataview_setInt32},
    {"setUint32", native_dataview_setUint32},
    {"setFloat32", native_dataview_setFloat32},
    {"setFloat64", native_dataview_setFloat64},
};

static const MNativeEntry kBufferCtorNatives[] = {
    {"Buffer", native_buffer_ctor},
};

static const MNativeEntry kBufferStatics[] = {
    {"from", native_buffer_from},
    {"byteLength", native_buffer_byte_length},
    {"alloc", native_buffer_alloc},
    {"allocUnsafe", native_buffer_alloc_unsafe},
    {"concat", native_buffer_concat},
    {"isBuffer", native_buffer_is_buffer},
};

static const MNativeEntry kBufferMethodNatives[] = {
    {"toString", native_buffer_toString},
    {"subarray", native_buffer_subarray},
    {"equals", native_buffer_equals},
};

const MNativeEntry* m_buffer_module_natives(uint32_t* count) {
    *count = 0; /* the module's Buffer export is the global ctor (wired in
                   m_module_namespaces_init), not a distinct fn object */
    return NULL;
}

const MNativeEntry* m_buffer_ctor(uint32_t* count) {
    *count = sizeof kBufferCtorNatives / sizeof kBufferCtorNatives[0];
    return kBufferCtorNatives;
}

const MNativeEntry* m_buffer_statics(uint32_t* count) {
    *count = sizeof kBufferStatics / sizeof kBufferStatics[0];
    return kBufferStatics;
}

const MNativeEntry* m_buffer_methods(uint32_t* count) {
    *count = sizeof kBufferMethodNatives / sizeof kBufferMethodNatives[0];
    return kBufferMethodNatives;
}
const MNativeEntry* m_arraybuffer_ctor(uint32_t* count) {
    *count = sizeof kArrayBufferCtorNatives / sizeof kArrayBufferCtorNatives[0];
    return kArrayBufferCtorNatives;
}
const MNativeEntry* m_arraybuffer_statics(uint32_t* count) {
    *count = sizeof kArrayBufferStatics / sizeof kArrayBufferStatics[0];
    return kArrayBufferStatics;
}
const MNativeEntry* m_arraybuffer_methods(uint32_t* count) {
    *count = sizeof kArrayBufferMethodNatives / sizeof kArrayBufferMethodNatives[0];
    return kArrayBufferMethodNatives;
}
const MNativeEntry* m_int8array_ctor(uint32_t* count) { *count = 1; return kInt8ArrayCtorNatives; }
const MNativeEntry* m_uint8array_ctor(uint32_t* count) { *count = 1; return kUint8ArrayCtorNatives; }
const MNativeEntry* m_uint8clampedarray_ctor(uint32_t* count) { *count = 1; return kUint8ClampedArrayCtorNatives; }
const MNativeEntry* m_int16array_ctor(uint32_t* count) { *count = 1; return kInt16ArrayCtorNatives; }
const MNativeEntry* m_uint16array_ctor(uint32_t* count) { *count = 1; return kUint16ArrayCtorNatives; }
const MNativeEntry* m_int32array_ctor(uint32_t* count) { *count = 1; return kInt32ArrayCtorNatives; }
const MNativeEntry* m_uint32array_ctor(uint32_t* count) { *count = 1; return kUint32ArrayCtorNatives; }
const MNativeEntry* m_float32array_ctor(uint32_t* count) { *count = 1; return kFloat32ArrayCtorNatives; }
const MNativeEntry* m_float64array_ctor(uint32_t* count) { *count = 1; return kFloat64ArrayCtorNatives; }
const MNativeEntry* m_ta_intrinsic(uint32_t* count) {
    *count = sizeof kTaIntrinsicNatives / sizeof kTaIntrinsicNatives[0];
    return kTaIntrinsicNatives;
}
const MNativeEntry* m_ta_getters(uint32_t* count) {
    *count = sizeof kTaGetterNatives / sizeof kTaGetterNatives[0];
    return kTaGetterNatives;
}
const MNativeEntry* m_arraybuffer_getters(uint32_t* count) {
    *count = sizeof kArrayBufferGetterNatives / sizeof kArrayBufferGetterNatives[0];
    return kArrayBufferGetterNatives;
}
const MNativeEntry* m_dataview_getters(uint32_t* count) {
    *count = sizeof kDataViewGetterNatives / sizeof kDataViewGetterNatives[0];
    return kDataViewGetterNatives;
}
const MNativeEntry* m_typedarray_statics(uint32_t* count) {
    *count = sizeof kTypedArrayStatics / sizeof kTypedArrayStatics[0];
    return kTypedArrayStatics;
}
const MNativeEntry* m_dataview_ctor(uint32_t* count) {
    *count = sizeof kDataViewCtorNatives / sizeof kDataViewCtorNatives[0];
    return kDataViewCtorNatives;
}
const MNativeEntry* m_dataview_methods(uint32_t* count) {
    *count = sizeof kDataViewMethodNatives / sizeof kDataViewMethodNatives[0];
    return kDataViewMethodNatives;
}

const MNativeEntry* m_iter_builtin_natives(uint32_t* count) {
    *count = sizeof kIterBuiltinNatives / sizeof kIterBuiltinNatives[0];
    return kIterBuiltinNatives;
}
const MNativeEntry* m_typedarray_shared(uint32_t* count) {
    *count = sizeof kTypedArraySharedNatives / sizeof kTypedArraySharedNatives[0];
    return kTypedArraySharedNatives;
}


