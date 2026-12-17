#ifndef MIKRO_VALUE_H
#define MIKRO_VALUE_H

#include "common.h"
#include "gc.h" /* GcNode — MString's collector head */

typedef struct VM VM; /* opaque: defined in the VM layer */

/*
 * MValue — 64-bit NaN-boxed value word. This representation is final;
 * the profile exercises part of it.
 *
 * The Mikro profile carries strings (heap MString pointers), undefined, null,
 * booleans, doubles, objects and the GC — all in the same word.
 *
 * Tagged words occupy IEEE-754 quiet-NaN space: sign 0, exponent 0x7ff, a
 * 4-bit type tag at bits 48..51. User-space pointers stay below 2^47 on
 * x86-64/ARM64, so bits 47..51 are guard bits no real pointer reaches.
 *
 * Standard engine assumption, safe here by construction: the only NaN the
 * language can ever observe is the canonical 0x7ff8000000000000 (no
 * BigInt/typed-array word-games to craft exotic payloads — see the language
 * profile's out-of-scope list), and hardware arithmetic on sane doubles
 * never materializes our tag patterns.
 */
typedef uint64_t MValue;

#define M_TOP_MASK 0xffff000000000000ULL
#define M_TAG_PTR 0x7ffa000000000000ULL
#define M_TAG_FN 0x7ff9000000000000ULL
/* Object/array live in the negative NaN space (sign bit set): hardware
 * arithmetic on our targets yields the canonical positive NaN
 * (0x7ff8000000000000), never a negative-pattern NaN, so these tags can't
 * collide with arithmetic results. Same reasoning as the MFn tag: the only
 * NaN the language can observe is the canonical one. */
#define M_TAG_OBJ 0xfff8000000000000ULL
#define M_TAG_ARR 0xfff9000000000000ULL
#define M_TAG_MAP 0xfffa000000000000ULL
#define M_TAG_BUFFER 0xfffb000000000000ULL
#ifndef MIKRO_TYPEDARRAY_TIER
#define MIKRO_TYPEDARRAY_TIER
#endif
/* the tags live in the negative NaN-class band (0xfff1/0xfff2/
 * 0xfff3): the exp-0x7fe finite-double band (0xffeX) holds real
 * numbers (-8.99e307 is 0xffe000b2…);
 * 0xfff0 is -Infinity and equally out. 0xfff1-0xfff3 are negative
 * signaling NaNs (payload MSB nibble < 0x8): hardware arithmetic never
 * produces signaling NaNs (results are quieted), user source cannot
 * spell payloads into existence, and the NaN gate canonicalizes the
 * one hole (-canonical-NaN lands on M_TAG_OBJ, pre-existing). */
#define M_TAG_ARRAYBUFFER 0xfff1000000000000ULL
#define M_TAG_DATAVIEW 0xfff2000000000000ULL
#define M_TAG_TYPEDARRAY 0xfff3000000000000ULL
#define M_TAG_DATE 0xfffc000000000000ULL
#define M_TAG_PROMISE 0xfffd000000000000ULL
#define M_TAG_HASH 0xfffe000000000000ULL
#define M_TAG_CIPHER 0xffff000000000000ULL
/* Set instances (heap MSet pointers). Positive quiet-NaN space: the tag can
 * never collide with hardware arithmetic NaN (canonical 0x7ff8…). */
#define M_TAG_SET 0x7fff000000000000ULL
/* Symbols (heap MSymbol pointers): unique identity primitives. Positive
 * quiet-NaN space, one step below set — the full spec value kind:
 * `typeof s === "symbol"`, unique-identity equality, description,
 * a global registry, and the well-known registrations. Symbol-keyed
 * properties (identity-matched object keys) stay loud-by-doc until
 * their own tier: A[s] throws rather than lying "undefined". */
#define M_TAG_SYMBOL 0x7ff6000000000000ULL
/* Derived-constructor `this` sentinel: until super() completes, a derived
 * class constructor sees this value instead of a heap object; reading it
 * is a ReferenceError per spec. Never escapes the constructor frame. */
#define M_TAG_UNINITIALIZED 0x7ff7000000000000ULL
#define M_UNINITIALIZED M_TAG_UNINITIALIZED
/* M_HOLE: an array elision / deleted slot — never escapes to userland
 * (m_array_get converts to undefined at every read gateway); the
 * spec-native family consults presence via m_is_hole directly */
#define M_HOLE 0x7ff5000000000000ULL
static inline int m_is_hole(MValue v)      { return v == M_HOLE; }
/* M_ITER_DONE: the for-of protocol's done sentinel —
 * what OP_ITER_ELEM pushes when the iterator reports done, so the loop
 * can tell a real undefined element from the end of the stream. Like
 * M_HOLE: a non-heap immediate, never user-visible, GC-inert */
#define M_ITER_DONE 0x7ff4000000000000ULL
static inline int m_is_iter_done(MValue v) { return v == M_ITER_DONE; }
#define M_UNDEFINED 0x7ffb000000000000ULL
#define M_NULL 0x7ffc000000000000ULL
#define M_FALSE 0x7ffd000000000000ULL
#define M_TRUE 0x7ffe000000000000ULL
#define M_PTR_PAYLOAD 0x0000ffffffffffffULL

/* Function objects (runtime closure records; defined in the VM). */
typedef struct MFn MFn;
/* Containers (defined in object.h). */
typedef struct MObject MObject;
typedef struct MArray MArray;
typedef struct MSet MSet;
typedef struct MMap MMap;
typedef struct MBuffer MBuffer;
typedef struct MArrayBuffer MArrayBuffer;
typedef struct MDataView MDataView;
typedef struct MTypedArray MTypedArray;
typedef struct MPromise MPromise;
typedef struct MHash MHash;
typedef struct MCipher MCipher;
typedef struct MSymbol MSymbol;

static inline int m_is_fn(MValue v)          { return (v & M_TOP_MASK) == M_TAG_FN; }
static inline MFn* m_as_fn(MValue v)         { return (MFn*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_fn_value(MFn* f)      { return M_TAG_FN | (uintptr_t)f; }
const char* m_fn_name(MFn* f);
double m_fn_length_value(VM* vm, MFn* f);
/* Function.prototype.toString's exact law as a string value —
 * closures print their captured source slice; bound trampolines and
 * anonymous residents print the `function () { [native code] }` shapes;
 * named residents print `function <name>() { [native code] }`. The
 * spec's ToString(a-function) is this value — error texts, prints,
 * implicit coercions all flow through it (the console/inspect tier
 * has its own bracket rendering and never sees this) */
struct MString* m_fn_source(MFn* f);

static inline int m_is_obj(MValue v)         { return (v & M_TOP_MASK) == M_TAG_OBJ; }
static inline MObject* m_as_obj(MValue v)    { return (MObject*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_obj_value(MObject* o) { return M_TAG_OBJ | (uintptr_t)o; }

static inline int m_is_arr(MValue v)         { return (v & M_TOP_MASK) == M_TAG_ARR; }
static inline MArray* m_as_arr(MValue v)     { return (MArray*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_arr_value(MArray* a)  { return M_TAG_ARR | (uintptr_t)a; }
static inline int m_is_set(MValue v)         { return (v & M_TOP_MASK) == M_TAG_SET; }
static inline MSet* m_as_set(MValue v)       { return (MSet*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_set_value(MSet* st)   { return M_TAG_SET | (uintptr_t)st; }
static inline int m_is_sym(MValue v)           { return (v & M_TOP_MASK) == M_TAG_SYMBOL; }
static inline MSymbol* m_as_sym(MValue v)             { return (MSymbol*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_sym_value(MSymbol* sy)  { return M_TAG_SYMBOL | (uintptr_t)sy; }
static inline int m_is_bool(MValue v)          { return v == M_TRUE || v == M_FALSE; }
static inline int m_is_map(MValue v)         { return (v & M_TOP_MASK) == M_TAG_MAP; }
static inline MMap* m_as_map(MValue v)       { return (MMap*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_map_value(MMap* mp)   { return M_TAG_MAP | (uintptr_t)mp; }
static inline int m_is_buffer(MValue v)      { return (v & M_TOP_MASK) == M_TAG_BUFFER; }
static inline MBuffer* m_as_buffer(MValue v) { return (MBuffer*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_buffer_value(MBuffer* b) { return M_TAG_BUFFER | (uintptr_t)b; }
/* dates are ordinary MObjects carrying the hidden internal slot
 * "\x01timeValue" (m_number_value ms) — the brand is the slot, not a
 * value-tag; see object.c */
int m_is_date(MValue v);
static inline int m_is_arraybuffer(MValue v)  { return (v & M_TOP_MASK) == M_TAG_ARRAYBUFFER; }
static inline MArrayBuffer* m_as_arraybuffer(MValue v) { return (MArrayBuffer*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_arraybuffer_value(MArrayBuffer* b) { return M_TAG_ARRAYBUFFER | (uintptr_t)b; }
static inline int m_is_typedarray(MValue v)   { return (v & M_TOP_MASK) == M_TAG_TYPEDARRAY; }
static inline MTypedArray* m_as_typedarray(MValue v) { return (MTypedArray*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_typedarray_value(MTypedArray* t) { return M_TAG_TYPEDARRAY | (uintptr_t)t; }
static inline int m_is_dataview(MValue v)     { return (v & M_TOP_MASK) == M_TAG_DATAVIEW; }
static inline MDataView* m_as_dataview(MValue v) { return (MDataView*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_dataview_value(MDataView* d) { return M_TAG_DATAVIEW | (uintptr_t)d; }
static inline int m_is_promise(MValue v)     { return (v & M_TOP_MASK) == M_TAG_PROMISE; }
static inline MPromise* m_as_promise(MValue v) { return (MPromise*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_promise_value(MPromise* p) { return M_TAG_PROMISE | (uintptr_t)p; }
static inline int m_is_hash(MValue v)        { return (v & M_TOP_MASK) == M_TAG_HASH; }
static inline int m_is_cipher(MValue v)      { return (v & M_TOP_MASK) == M_TAG_CIPHER; }
static inline int m_is_uninitialized(MValue v){ return v == M_UNINITIALIZED; }
static inline MHash* m_as_hash(MValue v)     { return (MHash*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MCipher* m_as_cipher(MValue v) { return (MCipher*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_hash_value(MHash* h)  { return M_TAG_HASH | (uintptr_t)h; }
static inline MValue m_cipher_value(MCipher* c) { return M_TAG_CIPHER | (uintptr_t)c; }

typedef struct MString {
    GcNode gc;
    uint32_t len;   /* UTF-16 code units, per spec */
    uint32_t hash;  /* 0 = uncomputed */
    uint16_t units[]; /* the code units (not NUL-terminated); the IO
                         boundary converts UTF-8 <-> units (m_string_new
                         decodes, m_string_utf8 encodes), ASCII fast-
                         paths inside both */
} MString;

MString* m_string_new(const char* bytes, uint32_t len); /* UTF-8 boundary decode */
MString* m_string_units(const uint16_t* units, uint32_t n); /* internal builder */
MString* m_string_slice_units(const MString* s, uint32_t ufrom, uint32_t uto); /* unit-index slice; never re-decodes */
MString* m_string_ascii(const char* ascii);                /* C-literal fast path */
MString* m_key_ascii(const char* ascii);                    /* interned: short literal keys share one resident */
void m_key_intern_roots(void);                              /* the intern table's GC roots */
MString* m_string_latin1(const char* bytes, uint32_t n);  /* unit-per-byte (Buffer/raw digest worlds) */
int m_string_less(const MString* x, const MString* y); /* code-unit order (relational/sort) */

/* string-iterator step: the code point at index i spans this many units
 * (a valid surrogate pair is one element — spread/from/for..of iterate
 * code points; indexing/charAt/charCodeAt stay per-unit per spec) */
static inline uint32_t m_string_iter_step(const MString* s, uint32_t i) {
    if (s->units[i] >= 0xD800 && s->units[i] <= 0xDBFF &&
        i + 1 < s->len && s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF)
        return 2;
    return 1;
}
char* m_string_utf8(const MString* s, uint32_t* outlen);   /* boundary encode (WHATWG law); caller frees */
char* m_string_wtf8(const MString* s, uint32_t* outlen);   /* per-unit encode: lone surrogates keep their 3 bytes (regex wire); caller frees */
char* m_str_utf8dup(const MString* s);   /* ditto without the out-param: a C string */
int m_string_eq_ascii(const MString* s, const char* ascii);  /* literal compare */
int m_string_is_ascii(const MString* s);   /* every unit < 0x80; value.c */
uint32_t* m_utf8_offset_map(const char* src, size_t n, uint32_t* unitTotal); /* regex span mapping; caller frees */

static inline int m_is_ptr(MValue v)       { return (v & M_TOP_MASK) == M_TAG_PTR; }
static inline void* m_as_ptr(MValue v)     { return (void*)(uintptr_t)(v & M_PTR_PAYLOAD); }
static inline MValue m_ptr_value(void* p)  { return M_TAG_PTR | (uintptr_t)p; }
static inline int m_is_string(MValue v)    { return m_is_ptr(v); }
static inline MString* m_as_string(MValue v) { return (MString*)m_as_ptr(v); }

/*
 * Numbers — IEEE-754 doubles stored raw in the word (the payoff of the
 * representation: doubles need no allocation and no tag). The canonical
 * arithmetic NaN, 0x7ff8000000000000, lands outside our tag range and is
 * simply the number NaN.
 */
static inline int m_is_number(MValue v) {
    uint64_t top = v & M_TOP_MASK;
    if (v == M_HOLE) return 0;
    return top != M_TAG_PTR && top != M_TAG_FN && top != M_TAG_OBJ &&
           top != M_TAG_ARR && top != M_TAG_SET && top != M_TAG_MAP &&
           top != M_TAG_BUFFER && top != M_TAG_DATE && top != M_TAG_PROMISE &&
           top != M_TAG_HASH && top != M_TAG_CIPHER && top != M_TAG_UNINITIALIZED && top != M_UNDEFINED &&
           top != M_TAG_ARRAYBUFFER && top != M_TAG_DATAVIEW && top != M_TAG_TYPEDARRAY &&
           top != M_NULL && top != M_FALSE && top != M_TRUE &&
           top != M_TAG_SYMBOL;
}
static inline MValue m_number_value(double d) {
    MValue w;
    /* the NaN gate: the
     * only NaN the language may ever observe is the canonical positive
     * one. Hardware arithmetic never yields negative-pattern NaNs, but
     * unary minus on the canonical NaN flips the sign — and the result
     * bitwise equals the M_TAG_OBJ space (a null-payload "object" in
     * the crash case, an attacker-uncontrolled garbage payload in
     * worse ones). Canonicalize at this single gate */
    if (d != d) { /* NaN — no isnan needed inside the tag layer */
        w = 0x7ff8000000000000ULL;
        return w;
    }
    memcpy(&w, &d, sizeof w); /* no type-punning games, per C11 */
    return w;
}
static inline double m_as_double(MValue v) {
    double d;
    memcpy(&d, &v, sizeof d);
    return d;
}

/* Coercions (Mikro value space: string/number/boolean/null/undefined/symbol) */
double m_to_number_value_slow(MValue v); /* ToNumber, silent-NaN symbol fallback
                                             (the %d formatter; node prints NaN) */
int m_is_canonical_numeric(MValue key, double* outN); /*   — CanonicalNumericIndexString
                                           ("-0" special case; otherwise the ToString round-trip) */
int m_canonical_integer(MValue key, double* outN);  /*   — canonical and integral and signbit-free */
double m_to_number_value(VM* vm, MValue v);    /* ToNumber — a symbol throws
                                             the spec TypeError */
MString* m_value_string(MValue v);    /* ToString subset; borrows strings, allocs otherwise */
MString* m_number_string(double d);   /* shortest-round-trip formatting */
int m_number_ascii(char* outbuf, size_t cap, double d); /* the same layout
    into a caller buffer — no GC, no heap (the JSON emit hot path) */
MString* m_string_concat(const MString* a, const MString* b);

/* Logic & equality over the Mikro value space */
int m_truthy(MValue v);               /* ToBoolean */
int m_string_eq(const MString* a, const MString* b);
int m_strict_eq(MValue a, MValue b);   /* ===; strings by content, per spec */
int m_same_value(MValue a, MValue b);  /* SameValue; NaN === NaN, +0/-0 distinct */
int m_loose_eq(VM* vm, MValue a, MValue b);   /* ==; spec's LooseEquality table subset */
int m_lt(VM* vm, MValue a, MValue b);     /* relational; string pair compares bytewise */
int m_gt(VM* vm, MValue a, MValue b);
int m_le(VM* vm, MValue a, MValue b);
int m_ge(VM* vm, MValue a, MValue b);

/* Arithmetic (the spec's Add over the Mikro value space; others are numeric) */
MValue m_wrapper_prim(MValue v);
MString* m_wrapper_prim_key(void); /* the wrapper tier's [[PrimitiveValue]] fold  */
MString* m_object_tag_of(MValue v); /* chain tag → builtin tag → [object Object]  */
MValue m_add(VM* vm, MValue a, MValue b);
MValue m_sub(VM* vm, MValue a, MValue b);
MValue m_mul(VM* vm, MValue a, MValue b);
double m_spec_pow(double x, double y);
MValue m_pow(VM* vm, MValue a, MValue b);
MValue m_div(VM* vm, MValue a, MValue b);
MValue m_mod(VM* vm, MValue a, MValue b);
MValue m_neg(VM* vm, MValue v);
MValue m_band(VM* vm, MValue a, MValue b);
MValue m_bor(VM* vm, MValue a, MValue b);
MValue m_bxor(VM* vm, MValue a, MValue b);
MValue m_bnot(VM* vm, MValue v);
MValue m_shl(VM* vm, MValue a, MValue b);
MValue m_shr(VM* vm, MValue a, MValue b);
MValue m_ushr(VM* vm, MValue a, MValue b);

#endif
size_t m_external_bytes(void);
void m_external_add(size_t n);
void m_external_sub(size_t n);
