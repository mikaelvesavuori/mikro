#include "value.h"
#include "object.h"
#include "gc.h"
#include <math.h>
#include <stdarg.h>

/* the VM entry points the value core reaches — declared locally so
 * value.c needs no vm.h (the engine's layering law; the canonical
 * prototypes live in vm.h) */
MValue m_vm_to_primitive(VM* vm, MValue v, uint8_t hint);
MValue m_regexp_face_brand_key(void);
MValue m_regexp_face_source_key(void);
MValue m_regexp_face_word_key(void);

/* vm.h's layer is above this one — one _Noreturn prototype only, the
 * same pattern other layers use to reach the VM's exception path */
_Noreturn void m_throw_named(VM* vm, const char* name, const char* fmt, ...);

/* — the wrapper tier —
 * Wrapper objects (String/Number/Boolean/Symbol) are ordinary MObjects
 * carrying a hidden \x01PRIMV slot with the primitive's [[PrimitiveValue]]
 * internal slot (Object(v), new X(v), and the X.prototype objects).
 * The slot check is VM-free, like every other carrier check here. */
MString* m_wrapper_prim_key(void) {
    static MString* k = NULL;
    if (!k) k = m_string_ascii("\x01PRIMV");
    return k;
}
#define primv_key m_wrapper_prim_key

/* the wrapper's [[PrimitiveValue]], or v itself when not a wrapper —
 * the ToPrimitive/ToNumber/==/relational folds (OrdinaryToPrimitive
 * without user code: the builtin valueOf/toString answer the slot
 * directly; a user override on the instance is the impl-ToPrimitive
 * tier, unchanged) */
MValue m_wrapper_prim(MValue v) {
    if (!m_is_obj(v)) return v;
    MValue* s = m_object_find(m_as_obj(v), m_ptr_value(primv_key()));
    return s ? *s : v;
}

/* the @@toStringTag consult alone: a string tag on the carrier or its
 * chain names the bracket form (node's own Date.prototype carries no
 * @@toStringTag — the builtin path stays for slot-carrying carriers).
 * The key compare is by the boot symbol's desc — the one VM-free
 * identity this layer has. Returns the bracket string or null. */
static MString* chain_bracket_tag(MObject* o) {
    for (MObject* p = o; p; p = p->proto) {
        /* the spec's Get(O, @@toStringTag) resolves once: the nearest
         * binding wins; a non-string value (or an accessor this
         * VM-free layer cannot evaluate) is terminal — the builtin tag
         * applies, never the next link up the chain */
        MValue nearest = M_UNDEFINED;
        int have = 0, fromAcc = 0, i;
        for (i = 0; i < (int)p->count; i++) {
            MValue k = p->props[i].key;
            if (!m_is_sym(k)) continue;
            MSymbol* sy = m_as_sym(k);
            if (sy->desc && strcmp(sy->desc, "Symbol.toStringTag") == 0) {
                nearest = k; have = 1; break;
            }
        }
        if (!have) {
            for (i = 0; i < (int)p->accCount; i++) {
                MValue k = p->accs[i].key;
                if (!m_is_sym(k)) continue;
                MSymbol* sy = m_as_sym(k);
                if (sy->desc && strcmp(sy->desc, "Symbol.toStringTag") == 0) {
                    have = 1; fromAcc = 1; break;
                }
            }
        }
        if (!have) continue;
        if (fromAcc) return NULL; /* accessor: unevaluable here — builtin, terminal */
        MValue* slot = m_object_find(p, nearest);
        MValue val = slot ? *slot : M_UNDEFINED;
        if (!m_is_string(val)) return NULL; /* non-string tag is ignored — builtin, terminal */
        {
            char* tag = m_str_utf8dup(m_as_string(val));
            size_t n = 9 + strlen(tag); /* "[object " + tag + "]" */
            char* buf = malloc(n + 1);
            if (!buf) m_fatal("out of memory");
            snprintf(buf, n + 1, "[object %s]", tag);
            MString* out = m_string_new(buf, (uint32_t)n);
            free(buf);
            free(tag);
            return out;
        }
    }
    return NULL;
}

/* the full Object.prototype.toString tag algorithm for an object
 * receiver: chain @@toStringTag, then the wrapper's builtin tag, then
 * the regex-face row, else [object Object]. Objects always answer —
 * this is the shared tail of both the VM-free stringifier and the
 * Object.prototype.toString native. */
MString* m_object_tag_of(MValue v) {
    /* non-MObject carriers (containers/wrappers bypasses): no obj
     * layout to walk — the builtin fallback row is [object Object]
     * (the VM-consult owns the tag-bearing cases) */
    if (!m_is_obj(v)) return m_string_new("[object Object]", 15);
    MObject* o = m_as_obj(v);
    MString* t = chain_bracket_tag(o);
    if (t) return t;
    {
        MValue* s = m_object_find(o, m_ptr_value(primv_key()));
        if (s) {
            if (m_is_string(*s)) return m_string_new("[object String]", 15);
            if (m_is_number(*s)) return m_string_new("[object Number]", 15);
            if (*s == M_TRUE || *s == M_FALSE) return m_string_new("[object Boolean]", 16);
            if (m_is_sym(*s)) return m_string_new("[object Object]", 15); /* no builtin Symbol row — deleted/never-tagged wraps fall back to Object (node-true) */
        }
    }
    /* regex faces : spec tag is RegExp — detected by the
     * hidden [[RegExpMatcher]] brand key; a proto-replaced face still
     * carries it, and user objects never do */
    MValue* brand = m_object_find(o, m_regexp_face_brand_key());
    if (brand && *brand == M_TRUE)
        return m_string_new("[object RegExp]", 15);
    return m_string_new("[object Object]", 15);
}

/* — the UTF-16 tier's boundary conversions —
 *
 * MString stores spec-exact UTF-16 code units; the byte world lives at
 * the IO boundary (source files, console, sockets, regex, C literals).
 * Both directions carry ASCII fast-paths (a plain loop when no unit is
 * over 0x7F — the profile's measured hot case). Lone surrogates are
 * legal code units per spec and round-trip through the converters via
 * their natural encodings. */

/* UTF-8 -> units. Returns the unit count; *offsets (when non-null)
 * receives a byte-offset -> unit-offset map (len+1 entries — the regex
 * tier uses it to map byte spans back to unit spans). */
/* The WHATWG UTF-8 decoder, spec form : a state machine over
 * bytes that (1) accepts exactly the valid sequences — no overlongs,
 * no surrogate-range encodings, nothing above U+10FFFF; (2) on a bad
 * byte inside a sequence, emits one replacement for the sequence and
 * reprocesses the bad byte (it may start the next one); (3) emits one
 * replacement for a truncated tail. The byte cases node pins (b10):
 * lone lead C3 -> one U+FFFD; E2 82 truncated -> one; ED A0 80
 * (surrogate encoding) -> three (ED fails, A0 fails alone, 80 fails
 * alone); FF -> one. */
static size_t utf8_to_units(const char* src, size_t n,
                            uint16_t* units, uint32_t* offsets) {
    size_t i = 0, u = 0;
    uint32_t need = 0;  /* continuation bytes still owed */
    uint32_t cp = 0;
    uint32_t lo = 0x80, hi = 0xBF; /* the accepted first continuation */
    while (i < n) {
        if (offsets) offsets[i] = (uint32_t)u;
        unsigned char c = (unsigned char)src[i];
        if (need == 0) {
            if (c < 0x80) {
                cp = c;
                i += 1;
            } else if (c >= 0xC2 && c <= 0xDF) {
                need = 1;
                cp = c & 0x1F;
                lo = 0x80;
                hi = 0xBF;
                i += 1;
            } else if (c == 0xE0) {
                need = 2;
                cp = 0;
                lo = 0xA0; /* kills the E0 80..9F overlongs */
                hi = 0xBF;
                i += 1;
            } else if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
                need = 2;
                cp = c & 0x0F;
                lo = 0x80;
                hi = 0xBF;
                i += 1;
            } else if (c == 0xED) {
                need = 2;
                cp = 0x0D;
                lo = 0x80; /* kills the surrogate encodings */
                hi = 0x9F;
                i += 1;
            } else if (c == 0xF0) {
                need = 3;
                cp = 0;
                lo = 0x90; /* kills the F0 80..8F overlongs */
                hi = 0xBF;
                i += 1;
            } else if (c >= 0xF1 && c <= 0xF3) {
                need = 3;
                cp = c & 0x07;
                lo = 0x80;
                hi = 0xBF;
                i += 1;
            } else if (c == 0xF4) {
                need = 3;
                cp = 0x04;
                lo = 0x80; /* kills everything above U+10FFFF */
                hi = 0x8F;
                i += 1;
            } else {
                cp = 0xFFFD; /* 80..C1, F5..FF: not a lead byte at all */
                i += 1;
            }
        } else if (c >= lo && c <= hi) {
            cp = (cp << 6) | (c & 0x3F);
            lo = 0x80;
            hi = 0xBF;
            i += 1;
            --need;
        } else {
            /* a byte that cannot extend the sequence: one replacement
             * for the failed lead/continuations, then the byte is
             * reprocessed as a fresh start */
            cp = 0xFFFD;
            need = 0;
        }
        if (need == 0 && cp != 0xFFFFFFFFu) {
            if (cp > 0xFFFF) {
                cp -= 0x10000; /* surrogate pair, per spec */
                units[u++] = (uint16_t)(0xD800 + (cp >> 10));
                if (u == UINT32_MAX) m_fatal("string too long (profile bound)");
                units[u++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
            } else {
                units[u++] = (uint16_t)cp;
            }
            cp = 0xFFFFFFFFu; /* consumed */
        }
        if (u == UINT32_MAX) m_fatal("string too long (profile bound)");
    }
    if (need != 0) {
        /* a truncated tail sequence: one replacement for all of it */
        units[u++] = (uint16_t)0xFFFD;
    }
    if (offsets) offsets[i] = (uint32_t)u;
    return u;
}

MString* m_string_new(const char* bytes, uint32_t len) {
    /* ASCII fast path: most construction is C literals and source slices */
    size_t ulen = 0;
    for (size_t i = 0; i < len; i++)
        if ((unsigned char)bytes[i] >= 0x80) { ulen = (size_t)-1; break; }
    if (ulen == 0 && len <= UINT32_MAX) {
        MString* s = gc_alloc(GC_STRING, sizeof(MString) + len * sizeof(uint16_t));
        s->len = len;
        s->hash = 0;
        for (uint32_t i = 0; i < len; i++) s->units[i] = (uint16_t)(unsigned char)bytes[i];
        return s;
    }
    uint16_t scratch[512];
    const uint16_t* ups = scratch;
    uint16_t* heapUp = NULL;
    size_t need = (size_t)len + 1; /* units never exceed bytes+1 */
    if (need > sizeof scratch / sizeof scratch[0]) {
        heapUp = malloc(need * sizeof(uint16_t));
        if (!heapUp) m_fatal("out of memory");
        ups = heapUp;
    }
    size_t u = utf8_to_units(bytes, len, (uint16_t*)ups, NULL);
    MString* s = gc_alloc(GC_STRING, sizeof(MString) + u * sizeof(uint16_t));
    s->len = (uint32_t)u;
    s->hash = 0;
    memcpy(s->units, ups, u * sizeof(uint16_t));
    free(heapUp); /* strings live in the collector's world, this scratch doesn't */
    return s;
}

MString* m_string_units(const uint16_t* units, uint32_t n) {
    MString* s = gc_alloc(GC_STRING, sizeof(MString) + (size_t)n * sizeof(uint16_t));
    s->len = n;
    s->hash = 0;
    /* n may be 0 with units == NULL (empty literal, never-grown scratch);
     * memcpy's arguments are nonnull even for size 0 */
    if (n > 0) memcpy(s->units, units, (size_t)n * sizeof(uint16_t));
    return s;
}

MString* m_string_slice_units(const MString* s, uint32_t ufrom, uint32_t uto) {
    /* unit-index slice — never re-encodes, never re-decodes; lone
     * surrogates ride through untouched */
    MString* r = gc_alloc(GC_STRING, sizeof(MString) + (size_t)(uto - ufrom) * sizeof(uint16_t));
    r->len = uto - ufrom;
    r->hash = 0;
    if (uto > ufrom) memcpy(r->units, s->units + ufrom, (size_t)(uto - ufrom) * sizeof(uint16_t));
    return r;
}

MString* m_string_ascii(const char* ascii) {
    return m_string_new(ascii, (uint32_t)strlen(ascii));
}

/* — the interned key tier —
 *
 * Short ascii property keys ("name", "constructor", "__proto__",
 * "resolve", …) were minted fresh on every C-side use: every
 * m_vm_get_prop, every __proto__ walk, every capability box plant, the
 * bind name law — the get-tier profile counted ~90 of those mints per
 * op, all turning into malloc+gc nodes no collector ever reclaiheed
 * inside the loop. Strings are immutable after mint (no unit writes
 * anywhere post-creation), and every equality in the engine is by
 * content — so identical short keys can share one resident. The table
 * is call-site-curated (only literal keys route here) and capped: a
 * full table mints fresh, unshared — correct either way, never a
 * failure mode. Shared keys also let m_string_eq's pointer arm carry
 * most lookups: stored key == probe key, no memcmp. */
#define KEY_INTERN_CAP 513
static MString* sKeyIntern[KEY_INTERN_CAP];
static int sKeyInternFull;

/* (the single-pass helper below replaced the standalone hash: length
 * and fnv-1a in one walk over the literal) */

MString* m_key_ascii(const char* ascii) {
    /* length + hash in one pass — the strlen/fnv pair was two walks
     * over every literal key on every call, and this helper rides the
     * hot property paths */
    uint32_t len = 0;
    uint32_t h = 2166136261u;
    while (ascii[len]) {
        h ^= (uint8_t)ascii[len];
        h *= 16777619u;
        len++;
    }
    if (len > 24 || sKeyInternFull) return m_string_ascii(ascii);
    uint32_t slot = (h % KEY_INTERN_CAP);
    for (uint32_t i = 0; i < KEY_INTERN_CAP; i++) {
        uint32_t s = (slot + i) % KEY_INTERN_CAP;
        MString* k = sKeyIntern[s];
        if (!k) {
            MString* fresh = m_string_new(ascii, len);
            sKeyIntern[s] = fresh;
            return fresh;
        }
        if (k->len == len) {
            uint32_t j = 0;
            while (j < len && k->units[j] == (uint16_t)(uint8_t)ascii[j]) j++;
            if (j == len) return k;
        }
    }
    sKeyInternFull = 1; /* table full: mints stay fresh from here on */
    return m_string_new(ascii, len);
}

void m_key_intern_roots(void) {
    for (uint32_t i = 0; i < KEY_INTERN_CAP; i++)
        if (sKeyIntern[i]) gc_mark_any(sKeyIntern[i]);
}

int m_string_is_ascii(const MString* s) {
    for (uint32_t i = 0; i < s->len; i++)
        if (s->units[i] >= 0x80) return 0;
    return 1;
}

char* m_string_utf8(const MString* s, uint32_t* outlen) {
    /* units -> UTF-8. Valid scalars encode per spec; lone surrogates
     * become U+FFFD bytes (WHATWG encoder law) — this file's
     * decoder rejects their natural forms, matching node byte-for-
     * byte on every valid and invalid input. */
    size_t cap = (size_t)s->len * 3 + 1;
    char* out = malloc(cap);
    if (!out) m_fatal("out of memory");
    size_t o = 0;
    int ascii = 1;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t u = s->units[i];
        if (u >= 0x80) ascii = 0;
        if (u < 0x80) {
            out[o++] = (char)u;
        } else if (u < 0x800) {
            out[o++] = (char)(0xC0 | (u >> 6));
            out[o++] = (char)(0x80 | (u & 0x3F));
        } else if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s->len &&
                   s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF) {
            uint32_t cp = 0x10000 + ((u - 0xD800) << 10) + (s->units[i + 1] - 0xDC00);
            out[o++] = (char)(0xF0 | (cp >> 18));
            out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
            i++; /* consumed the low half */
        } else if (u >= 0xD800 && u <= 0xDFFF) {
            /* a lone surrogate is not a scalar: the web's UTF-8 encoder
             * emits U+FFFD for it (EF BF BD) — Buffer.from("a\ud800b")
             * is 61 EF BF BD 62 */
            out[o++] = (char)0xEF;
            out[o++] = (char)0xBF;
            out[o++] = (char)0xBD;
        } else {
            out[o++] = (char)(0xE0 | (u >> 12));
            out[o++] = (char)(0x80 | ((u >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (u & 0x3F));
        }
    }
    if (outlen) *outlen = (uint32_t)o;
    if (ascii) { /* fast path wrote single bytes already; o == len */ }
    out[o] = '\0';
    return out; /* heap; caller frees — this is not a collector node */
}

/* wtf-8: every UTF-16 code unit encoded independently — a lone
 * surrogate encodes its natural 3 bytes (ED A0 B4 / ED B8 86), never
 * EF BF BD, and a well-formed pair is the two halves back to back.
 * No astral 4-byte sequences ever appear. This is the regex wire's
 * encoding: the non-u matcher matches unit sequences byte-for-byte,
 * and the u-mode decoder joins a well-formed lead/trail pair at read
 * time (rx_cp_at) — so lone surrogate units match lone surrogate
 * atoms and nothing else anywhere. not for I/O: the boundary law is
 * m_string_utf8 (WHATWG, EF BF BD). */
char* m_string_wtf8(const MString* s, uint32_t* outlen) {
    size_t cap = (size_t)s->len * 3 + 1;
    char* out = malloc(cap);
    if (!out) m_fatal("out of memory");
    size_t o = 0;
    int ascii = 1;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t u = s->units[i];
        if (u >= 0x80) ascii = 0;
        if (u < 0x80) {
            out[o++] = (char)u;
        } else if (u < 0x800) {
            out[o++] = (char)(0xC0 | (u >> 6));
            out[o++] = (char)(0x80 | (u & 0x3F));
        } else {
            out[o++] = (char)(0xE0 | (u >> 12));
            out[o++] = (char)(0x80 | ((u >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (u & 0x3F));
        }
    }
    if (outlen) *outlen = (uint32_t)o;
    (void)ascii;
    out[o] = '\0';
    return out; /* heap; caller frees */
}

int m_string_eq_ascii(const MString* s, const char* ascii) {
    size_t n = strlen(ascii);
    if (s->len != n) return 0;
    for (size_t i = 0; i < n; i++)
        if (s->units[i] != (uint16_t)(unsigned char)ascii[i]) return 0;
    return 1;
}

char* m_str_utf8dup(const MString* s) { return m_string_utf8(s, NULL); }

MString* m_string_latin1(const char* bytes, uint32_t n) {
    /* the byte-string world: one unit per byte, values 0x00..0xFF.
     * Buffer payloads and raw digests live here; these strings never
     * escape to user code (the Buffer tag wraps them) */
    MString* s = gc_alloc(GC_STRING, sizeof(MString) + (size_t)n * sizeof(uint16_t));
    s->len = n;
    s->hash = 0;
    for (uint32_t i = 0; i < n; i++) s->units[i] = (uint16_t)(unsigned char)bytes[i];
    return s;
}

uint32_t* m_utf8_offset_map(const char* src, size_t n, uint32_t* unitTotal) {
    /* byte-offset -> unit-offset map (n+1 entries), the regex tier's
     * span-mapping table; heap, caller frees. The wire is wtf-8: every
     * UTF-16 code unit encodes independently (an astral pair is two
     * 3-byte units, never a 4-byte sequence), so each unit advances the
     * unit count by exactly one — no decoding needed, and no way for
     * lone surrogates to inflate the map. (The WHATWG decoder this map
     * expands a surrogate encoding to three replacements
     * which corrupted every capture span.) */
    uint32_t* map = malloc((n + 1) * sizeof(uint32_t));
    if (!map) m_fatal("out of memory");
    size_t i = 0;
    uint32_t u = 0;
    while (i < n) {
        unsigned char c = (unsigned char)src[i];
        size_t clen = 1;
        if (c < 0x80) clen = 1;
        else if ((c & 0xE0) == 0xC0) clen = 2;
        else if ((c & 0xF0) == 0xE0) clen = 3;
        else if ((c & 0xF8) == 0xF0) clen = 4;
        for (size_t k = 0; k < clen && i + k < n; k++)
            map[i + k] = u;
        u += (clen == 4) ? 2 : 1; /* 4-byte: astral halves, two units */
        i += clen;
    }
    map[n] = u;
    if (unitTotal) *unitTotal = u;
    return map;
}

MString* m_string_concat(const MString* a, const MString* b) {
    uint32_t n = a->len + b->len;
    MString* r = gc_alloc(GC_STRING, sizeof(MString) + (size_t)n * sizeof(uint16_t));
    r->len = n;
    r->hash = 0;
    memcpy(r->units, a->units, (size_t)a->len * sizeof(uint16_t));
    memcpy(r->units + a->len, b->units, (size_t)b->len * sizeof(uint16_t));
    return r;
}

/*
 * ToNumber for strings (spec 7.1.3.1): StrWhiteSpace StrNumericLiteral
 * StrWhiteSpace. The grammar is evaluated on the UTF-16 units (before
 * any byte truncation); the literal itself is pure ASCII. Decimal
 * grammar validated manually, then strtod; hex / binary / octal with a
 * leading sign; "Infinity" case-sensitive; empty / lone sign / lone
 * dot / trailing garbage all NaN; whitespace-only is 0.
 */
static int is_js_ws(uint16_t u) {
    switch (u) {
        case 0x0009: case 0x000A: case 0x000B: case 0x000C: case 0x000D:
        case 0x0020: case 0x00A0: case 0x1680:
        case 0x2000: case 0x2001: case 0x2002: case 0x2003: case 0x2004:
        case 0x2005: case 0x2006: case 0x2007: case 0x2008: case 0x2009:
        case 0x200A: case 0x2028: case 0x2029: case 0x202F: case 0x205F:
        case 0x3000: case 0xFEFF:
            return 1;
        default:
            return 0;
    }
}

/* consume the longest digit run for the base; >= 1 digit required.
 * Returns the number of units consumed (>0 ok, 0 none), and writes the
 * value to *out — double arithmetic overflows to Infinity naturally,
 * which is the spec's answer for absurd radices like 0xFFFFFFFFFFFFFFFFF. */
static uint32_t hex_or_digits(const uint16_t* p, uint32_t n, int base,
                              double* out) {
    uint32_t i = 0, nd = 0;
    double d = 0.0;
    while (i < n) {
        uint16_t c = p[i];
        int dv = -1;
        if (c >= '0' && c <= '9') dv = c - '0';
        else if (base == 16 && c >= 'a' && c <= 'f') dv = c - 'a' + 10;
        else if (base == 16 && c >= 'A' && c <= 'F') dv = c - 'A' + 10;
        if (dv < 0 || dv >= base) break;
        d = d * (double)base + (double)dv; /* overflows to inf naturally */
        i++; nd++;
    }
    (void)nd;
    if (i == 0) return 0;
    *out = d;
    return i;
}

static int string_to_double(const uint16_t* s, uint32_t len, double* out) {
    uint32_t a = 0, b = len;
    while (a < b && is_js_ws(s[a])) a++;
    while (b > a && is_js_ws(s[b - 1])) b--;
    if (a == b) {
        *out = 0;
        return 1;
    }
    uint32_t i = a;
    int sign = 1, hasSign = 0;
    if (i < b && (s[i] == '+' || s[i] == '-')) {
        if (s[i] == '-') sign = -1;
        hasSign = 1;
        i++;
    }
    /* non-decimal prefixes — sign is not allowed (spec: the sign applies
     * only to decimal and Infinity; node probes agree) */
    if (i + 1 < b && s[i] == '0' && !hasSign) {
        uint16_t p0 = s[i + 1];
        int base = (p0 == 'x' || p0 == 'X') ? 16
                 : (p0 == 'b' || p0 == 'B') ? 2
                 : (p0 == 'o' || p0 == 'O') ? 8
                 : 0;
        if (base) {
            double d;
            uint32_t r = hex_or_digits(s + i + 2, b - i - 2, base, &d);
            if (r == 0) return 0;          /* no digits */
            if (i + 2 + r != b) return 0;  /* trailing garbage */
            *out = sign * d;
            return 1;
        }
    }
    /* "Infinity" — exact, case-sensitive */
    if (i + 8 == b) {
        static const uint16_t kInf[8] = {'I','n','f','i','n','i','t','y'};
        int ok = 1;
        for (uint32_t k = 0; k < 8; k++) if (s[i + k] != kInf[k]) { ok = 0; break; }
        if (ok) {
            *out = sign > 0 ? INFINITY : -INFINITY;
            return 1;
        }
    }
    /* decimal: copy ASCII into a scratch buffer, validate, strtod */
    {
        char buf[66];
        uint32_t n = 0;
        if (sign < 0) buf[n++] = '-';
        uint32_t j = i;
        int intDigits = 0, fracDigits = 0, expDigits = 0;
        int sawDot = 0, sawExp = 0;
        while (j < b) {
            uint16_t c = s[j];
            if (c >= '0' && c <= '9') {
                if (n >= 64) return 0;
                buf[n++] = (char)c;
                if (sawExp) expDigits++; else if (sawDot) fracDigits++; else intDigits++;
                j++;
                continue;
            }
            if (c == '.' && !sawDot && !sawExp) {
                if (n >= 64) return 0;
                buf[n++] = '.'; sawDot = 1; j++; continue;
            }
            if ((c == 'e' || c == 'E') && !sawExp &&
                (intDigits + fracDigits) > 0) {
                if (n >= 64) return 0;
                buf[n++] = 'e'; sawExp = 1; j++; continue;
            }
            if ((c == '+' || c == '-') && sawExp && expDigits == 0 &&
                buf[n - 1] == 'e') {
                if (n >= 64) return 0;
                buf[n++] = (char)c; j++; continue;
            }
            return 0;
        }
        if (intDigits + fracDigits == 0) return 0; /* ".", "+e3" … */
        if (sawExp && expDigits == 0) return 0;    /* "1e", "1e+" … */
        buf[n] = '\0';
        {
            char* end;
            double d = strtod(buf, &end);
            if (end != buf + n) return 0;
            *out = d;
            return 1;
        }
    }
}

double m_to_number_value_slow(MValue v) {
    v = m_wrapper_prim(v);
    if (m_is_number(v)) return m_as_double(v);
    if (v == M_UNDEFINED) return NAN;
    if (v == M_NULL) return 0;
    if (v == M_TRUE) return 1;
    if (v == M_FALSE) return 0;
    if (m_is_sym(v)) return NAN; /* unthrowable twin of the vm arm */
    if (m_is_fn(v) || m_is_obj(v) || m_is_arr(v)) {
        /* ToPrimitive first — ToNumber([]) is ToNumber("") is 0,
         * ToNumber([7]) is 7; objects/functions render NaN through their
         * flat string form (the profile's documented join/"[object
         * Object]" model). The old direct NaN broke unary plus, neg and
         * every arithmetic op over arrays */
        MString* s = m_value_string(v);
        double d2;
        return string_to_double(s->units, s->len, &d2) ? d2 : NAN;
    }
    /* only strings are pointers in the Mikro value space */
    MString* s = m_as_string(v);
    double d;
    return string_to_double(s->units, s->len, &d) ? d : NAN;
}


/* spec ToNumber (7.1.3): a Symbol throws the spec TypeError — implicit or
 * explicit conversion alike (this wrapper is what every non-formatter
 * call site reaches; the silent-NaN twin above is for the %d console
 * formatter, which node renders NaN instead of throwing). */
static int value_spec_object(MValue v) {
    switch (v & M_TOP_MASK) {
        case M_TAG_OBJ: case M_TAG_ARR: case M_TAG_MAP: case M_TAG_BUFFER:
        case M_TAG_ARRAYBUFFER: case M_TAG_DATAVIEW: case M_TAG_TYPEDARRAY:
        case M_TAG_DATE: case M_TAG_PROMISE: case M_TAG_HASH:
        case M_TAG_CIPHER: case M_TAG_SET: case M_TAG_FN:
            return 1;
        default:
            return 0;
    }
}

double m_to_number_value(VM* vm, MValue v) {
    if (m_is_sym(v))
        m_throw_named(vm, "TypeError",
                      "Cannot convert a Symbol value to a number");
    if (value_spec_object(v)) {
        /* the spec protocol: @@toPrimitive, then OrdinaryToPrimitive
         * (valueOf toString for the number hint) — exceptions from
         * userland propagate raw through the exec unwind. The default
         * intrinsic's symbol result throws the same TypeError one step
         * down the recursion, exactly the spec's ToPrimitive-then-
         * ToNumber shape. */
        MValue prim = m_vm_to_primitive(vm, v, 1 /* number */);
        return m_to_number_value(vm, prim); /* primitives now */
    }
    return m_to_number_value_slow(v);
}
/* — CanonicalNumericIndexString (spec 7.1.21). A string key is
 * canonical-numeric iff ToString(ToNumber(s)) === s compared in code
 * units — with the one spec special case, "-0", whose ToString is "0"
 * yet is canonical. Numbers are always their own canonical form. The
 * views' named-key law (integer indices aside) is defined in terms of
 * this predicate: canonical-but-never-valid indices are refused by
 * DefineOwnProperty ("Invalid typed array index") and silently dropped
 * by Set (pinned against node). */
int m_is_canonical_numeric(MValue key, double* outN) {
    double n;
    if (m_is_number(key)) {
        n = m_as_double(key);
        if (outN) *outN = n;
        return 1;
    }
    if (!m_is_string(key)) return 0;
    MString* s = m_as_string(key);
    if (s->len == 2 && s->units[0] == '-' && s->units[1] == '0') {
        n = -0.0;
    } else if (s->len == 3 && s->units[0] == 'N' && s->units[1] == 'a' &&
               s->units[2] == 'N') {
        /* "NaN" never reaches string_to_double (its decimal/hex/
         * Infinity arms all fail), yet it is canonical: ToNumber
         * unparseable strings yield NaN, ToString(NaN) is "NaN" */
        n = NAN;
    } else {
        if (!string_to_double(s->units, s->len, &n)) return 0;
        MString* back = m_number_string(n);
        if (!back || back->len != s->len) return 0;
        for (uint32_t i = 0; i < s->len; i++)
            if (back->units[i] != s->units[i]) return 0;
    }
    if (outN) *outN = n;
    return 1;
}
/* — the named-key law's validity probe for canonical numerics
 * (spec 10.4.5.2, node-probed): is `key` a canonical numeric that
 * denotes a mathematical integer (negative sign free — −0 refuses)?
 * The caller owns the bounds check against the view's length and
 * decides what an out-of-bounds answer means (DefineOwnProperty:
 * TypeError "Invalid typed array index"; Set: silently dropped). */
int m_canonical_integer(MValue key, double* outN) {
    double n;
    if (!m_is_canonical_numeric(key, &n)) return 0;
    if (n != trunc(n) || signbit(n)) return 0;
    if (outN) *outN = n;
    return 1;
}
/*
 * ToString for numbers — shortest round-trip we can afford without a full
 * dtoa port: exact integers print as integers; everything else searches %g
 * precisions 1..17 for the first that parses back bit-identical, which
 * matches ECMAScript on the common cases (0.30000000000000004 et al).
 * Known slice deviations vs. spec ToString: -0 prints "0"; the fixed/
 * exponential switch at 1e21 isn't spec-exact on all edges.
 */
/* the shared formatting core: ECMA-262 Number::toString layout over the
 * shortest-round-trip digits, written into a caller buffer. the byte
 * contract: m_number_string wraps this, so every surface (String(num),
 * number-to-key, JSON emit) prints identically from one code path. */
int m_number_ascii(char* outbuf, size_t cap, double d) {
    char buf[40];

    if (isnan(d)) { snprintf(outbuf, cap, "NaN"); return 3; }
    if (isinf(d)) {
        int w = d < 0 ? snprintf(outbuf, cap, "-Infinity")
                      : snprintf(outbuf, cap, "Infinity");
        return w;
    }
    if (d == 0) { outbuf[0] = '0'; outbuf[1] = 0; return 1; }

    double t = trunc(d);
    if (t == d && fabs(d) < 1e15) {
        int w = snprintf(outbuf, cap, "%lld", (long long)t);
        return w;
    }
    /* exact integers past 2^53 ride the shortest-digits search like
     * every other magnitude — the %.0f fast path printed the exact
     * expansion, breaking node's shortest-round-trip rendering
     * (999999999999999900000, not ...68928) */

    for (int prec = 1; prec <= 17; prec++) {
        snprintf(buf, sizeof buf, "%.*g", prec, d);
        if (strtod(buf, NULL) == d) break;
    }
    /* layout per ECMA-262 Number::toString, not printf's: C's %g goes
     * exponential below 1e-4 and zero-pads exponents (e-07), where the
     * spec stays fixed down to 1e-6 and never pads (e-7).
     * The shortest-digits search above stays;
     * the digits are then laid out by the spec's own rules, with n the
     * decimal exponent (value = 0.digits x 10^n). */
    int neg = buf[0] == '-';
    const char* p = buf + neg;
    char digits[32];
    int k = 0, X = 0, sawExp = 0, before = 0, sawPoint = 0;
    for (; *p; p++) {
        if (*p == '.') {
            sawPoint = 1;
        } else if (*p == 'e' || *p == 'E') {
            X = (int)strtol(p + 1, NULL, 10);
            sawExp = 1;
            break;
        } else if (*p >= '0' && *p <= '9') {
            if (k < 32) digits[k++] = *p;
            if (!sawPoint) before++;
        }
    }
    if (!sawExp) X = before - 1; /* fixed form: the exponent is where
                                    the point sits (0.00x strings ride
                                    their leading zeros as digits) */
    int n = X + 1;
    char out[48];
    int o = 0;
    if (neg) out[o++] = '-';
    if (k <= n && n <= 21) { /* whole digits, trailing zeros */
        for (int i = 0; i < k; i++) out[o++] = digits[i];
        for (int i = k; i < n; i++) out[o++] = '0';
    } else if (0 < n && n <= k) { /* the point sits inside the digits */
        for (int i = 0; i < n; i++) out[o++] = digits[i];
        out[o++] = '.';
        for (int i = n; i < k; i++) out[o++] = digits[i];
    } else if (-6 < n && n <= 0) { /* 0.000digits */
        out[o++] = '0';
        out[o++] = '.';
        for (int i = n; i < 0; i++) out[o++] = '0';
        for (int i = 0; i < k; i++) out[o++] = digits[i];
    } else { /* spec exponential: no zero padding, explicit sign */
        out[o++] = digits[0];
        if (k > 1) {
            out[o++] = '.';
            for (int i = 1; i < k; i++) out[o++] = digits[i];
        }
        int e = n - 1;
        out[o++] = 'e';
        out[o++] = e < 0 ? '-' : '+';
        int xe = e < 0 ? -e : e;
        if (xe >= 100) {
            out[o++] = (char)('0' + xe / 100);
            out[o++] = (char)('0' + (xe / 10) % 10);
            out[o++] = (char)('0' + xe % 10);
        } else if (xe >= 10) {
            out[o++] = (char)('0' + xe / 10);
            out[o++] = (char)('0' + xe % 10);
        } else {
            out[o++] = (char)('0' + xe);
        }
    }
    memcpy(outbuf, out, (size_t)o);
    outbuf[o] = 0;
    return o;
}

MString* m_number_string(double d) {
    char buf[48];
    int n = m_number_ascii(buf, sizeof buf, d);
    return m_string_new(buf, (uint32_t)n);
}

MString* m_value_string(MValue v) {
    if (m_is_string(v)) return m_as_string(v); /* borrowed; the GC owns string storage */
    if (m_is_number(v)) return m_number_string(m_as_double(v));
    if (m_is_sym(v)) {
        /* spec ToString(symbol): "Symbol(desc)" — the desc part empty
         * for the no-description form. This is the explicit surface
         * (String(s), s.toString()); implicit coercion throws in the
         * VM's operator arms instead of ever reaching here. */
        MSymbol* s = m_as_sym(v);
        if (!s->desc) return m_string_new("Symbol()", 8);
        size_t n = 8 + strlen(s->desc);
        char* buf = malloc(n + 1);
        if (!buf) m_fatal("out of memory");
        snprintf(buf, n + 1, "Symbol(%s)", s->desc);
        MString* out = m_string_new(buf, (uint32_t)n);
        free(buf);
        return out;
    }
    if (m_is_arr(v)) return m_array_join_string(m_as_arr(v), ","); /* spec ToString */
    if (m_is_typedarray(v)) {
        /* spec ToString = Array.prototype.toString = join(",") */
        MTypedArray* t = m_as_typedarray(v);
        MArray* tmp = m_array_new();
        for (uint32_t i = 0; i < t->length; i++)
            m_array_set(tmp, i, m_number_value(m_ta_get(t, i)));
        return m_array_join_string(tmp, ",");
    }
    if (m_is_buffer(v)) return m_string_new("[object Buffer]", 15); /* mik extension (deviations) */
    if (m_is_date(v)) return m_string_new("[object Date]", 13); /* builtin row — node's own Date.prototype carries no @@toStringTag */
    /* /211: the container faces print their builtin brackets (node's
     * default for the own-tag carriers). The VM-free stringifier cannot
     * invoke accessors or observe a deleted/overridden kind-proto tag —
     * it always prints the default (Object.prototype.toString owns the
     * tag-consult truth; the String() coercion of a tag-deleted container
     * diverges to the default bracket here — deviations index) */
    if (m_is_set(v))
        return m_string_new(m_as_set(v)->weak ? "[object WeakSet]"
                                                : "[object Set]",
                            m_as_set(v)->weak ? 16 : 12);
    if (m_is_map(v))
        return m_string_new(m_as_map(v)->weak ? "[object WeakMap]"
                                                : "[object Map]",
                            m_as_map(v)->weak ? 16 : 12);
    if (m_is_promise(v))
        return m_string_new("[object Promise]", 16);
    if (m_is_arraybuffer(v))
        return m_string_new("[object ArrayBuffer]", 20);
    if (m_is_dataview(v))
        return m_string_new("[object DataView]", 17);
    if (m_is_obj(v)) {
        /* (coverage sweep): ERROR faces stringify through the
         * Error.prototype.toString law — name (default "Error") and
         * message join as "name: message", the bare name when the
         * message is empty (node: String(new Error()) is "Error");
         * a user toString override rides the out-of-profile method-consult
         * tier (this layer carries no VM to call it) */
        if (m_as_obj(v)->isErrorObject) {
            MObject* eo = m_as_obj(v);
            const char* nm = "Error";
            char nbuf[64];
            size_t nmlen = 5;
            MValue nameV = m_object_get(eo, m_ptr_value(m_string_ascii("name")));
            if (m_is_string(nameV)) {
                MString* n = m_as_string(nameV);
                nmlen = n->len < sizeof nbuf - 1 ? n->len : sizeof nbuf - 1;
                for (size_t j = 0; j < nmlen; j++) nbuf[j] = (char)n->units[j];
                nbuf[nmlen] = 0;
                nm = nbuf;
            }
            size_t need = nmlen + 2 + 512;
            MValue msgV = m_object_get(eo, m_ptr_value(m_string_ascii("message")));
            MString* mgs = m_is_string(msgV) ? m_as_string(msgV) : NULL;
            size_t mlen = mgs ? mgs->len : 0;
            char* buf = malloc(need + mlen);
            if (!buf) m_fatal("out of memory");
            size_t wAt = 0;
            memcpy(buf + wAt, nm, nmlen);
            wAt += nmlen;
            if (mlen) {
                if (mgs && mgs->len < 16000) {  /* ASCII-plane faces */
                    buf[wAt++] = ':';
                    buf[wAt++] = ' ';
                    for (size_t j = 0; j < mgs->len; j++)
                        buf[wAt++] = (char)mgs->units[j];
                }
            }
            MString* out = m_string_new(buf, (uint32_t)wAt);
            free(buf);
            return out;
        }
        /* the wrapper's ToString law — OrdinaryToPrimitive via
         * the builtin String.prototype.toString answers the slot (a user
         * override on the instance is the impl-ToPrimitive tier) */
        {
            MValue prim = m_wrapper_prim(v);
            if (prim != v) return m_value_string(prim);
        }
        /* regex faces : spec ToString is the literal form
         * /source/flags — read from the hidden [[OriginalSource]]/word
         * slots (the VM-aware paths ride native_regexp_toString) */
        {
            MObject* o = m_as_obj(v);
            MValue* brand = m_object_find(o, m_regexp_face_brand_key());
            if (brand && *brand == M_TRUE) {
                MValue* sv = m_object_find(o, m_regexp_face_source_key());
                MValue* wv = m_object_find(o, m_regexp_face_word_key());
                if (sv && m_is_string(*sv) && wv && m_is_number(*wv)) {
                    MString* s0 = m_as_string(*sv);
                    unsigned word = (unsigned)m_as_double(*wv);
                    char fb[8]; uint32_t fi = 0;
                    if (word & 2u) fb[fi++] = 'g';
                    if (word & 1u) fb[fi++] = 'i';
                    if (word & 4u) fb[fi++] = 'm';
                    if (word & 8u) fb[fi++] = 's';
                    if (word & 32u) fb[fi++] = 'u';
                    if (word & 16u) fb[fi++] = 'y';
                    char* buf = malloc((size_t)s0->len + fi + 3);
                    if (!buf) m_fatal("out of memory");
                    buf[0] = '/';
                    for (uint32_t j = 0; j < s0->len; j++) buf[1 + j] = (char)s0->units[j];
                    buf[1 + s0->len] = '/';
                    for (uint32_t j = 0; j < fi; j++) buf[2 + s0->len + j] = fb[j];
                    MString* out = m_string_new(buf, s0->len + fi + 2);
                    free(buf);
                    return out;
                }
            }
        }
        return m_object_tag_of(v); /* chain tag, else [object Object] */
    }
    if (m_is_fn(v))
        /* ToString(a-function) is Function.prototype.toString —
         * the captured source slice (or the native/bound shapes). The
         * console/inspect tier keeps its own bracket rendering
         * (m_inspect), so node's console output is unaffected */
        return m_fn_source(m_as_fn(v));
    if (v == M_UNDEFINED) return m_string_new("undefined", 9);
    if (v == M_NULL) return m_string_new("null", 4);
    if (v == M_TRUE) return m_string_new("true", 4);
    if (v == M_FALSE) return m_string_new("false", 5);
    m_fatal("unprintable value");
}

/* The spec's Add: string concat if either side is a string, else numeric.
 * The `+` operands fold through the spec OrdinaryToPrimitive protocol
 * (default hint) — objects with @@toPrimitive / valueOf / toString are
 * honored in sequence with full side-effect observability. */
static MValue to_primitive_add(VM* vm, MValue v) {
    if (!value_spec_object(v))
        return m_wrapper_prim(v);
    return m_vm_to_primitive(vm, v, 0 /* default */);
}

MValue m_add(VM* vm, MValue a, MValue b) {
    /* ToPrimitive first (the protocol), then the symbol poison: an
     * operand may BE a symbol after the fold (a Symbol.toPrimitive
     * returning one, Object(Symbol()) folding, or a raw symbol) —
     * the operator throws the Symbol TypeError */
    a = to_primitive_add(vm, a);
    b = to_primitive_add(vm, b);
    if (m_is_sym(a) || m_is_sym(b)) {
        int str = m_is_string(a) || m_is_string(b);
        m_throw_named(vm, "TypeError",
                      str ? "Cannot convert a Symbol value to a string"
                          : "Cannot convert a Symbol value to a number");
    }
    if (m_is_string(a) || m_is_string(b))
        return m_ptr_value(m_string_concat(m_value_string(a), m_value_string(b)));
    return m_number_value(m_to_number_value(vm, a) + m_to_number_value(vm, b));
}

/* the arithmetic family pins its operand conversions by hand: the two
 * m_to_number_value calls may run user code (valueOf on an object
 * operand), and C leaves the evaluation order of a binary expression's
 * operands unspecified — gcc evaluates right-to-left in practice, which
 * the evaluation-order rows (t262 §11.5.3, the ** rows) observably
 * inverted. Sequenced locals keep the spec's left-then-right law. */
MValue m_sub(VM* vm, MValue a, MValue b) {
    double x = m_to_number_value(vm, a);
    double y = m_to_number_value(vm, b);
    return m_number_value(x - y);
}

MValue m_mul(VM* vm, MValue a, MValue b) {
    double x = m_to_number_value(vm, a);
    double y = m_to_number_value(vm, b);
    return m_number_value(x * y);
}

MValue m_div(VM* vm, MValue a, MValue b) {
    double x = m_to_number_value(vm, a);
    double y = m_to_number_value(vm, b);
    return m_number_value(x / y);
}

/* the spec order, which C pow does not honor (native_math_pow's law,
 * shared so OP_POW and Math.pow cannot diverge): any NaN exponent
 * answers NaN (libm returns 1 for 1**NaN), x**(±0) is 1 even for a NaN
 * base, |±1|**±Infinity is NaN */
double m_spec_pow(double x, double y) {
    if (isnan(y)) return NAN;
    if (y == 0.0) return 1.0;
    if (isnan(x)) return NAN;
    if (isinf(y)) {
        double ax = fabs(x);
        if (ax == 1.0) return NAN;
        if (ax < 1.0) return y > 0.0 ? 0.0 : INFINITY;
        return y > 0.0 ? INFINITY : 0.0;
    }
    return pow(x, y);
}

/* IEEE fmod is exactly the spec's % (sign of dividend, NaN on zero divisor) */
MValue m_pow(VM* vm, MValue a, MValue b) {
    /* conversions sequenced left-then-right (the same C order law as
     * the arithmetic family — valueOf may run) before the spec-pow core */
    double x = m_to_number_value(vm, a);
    double y = m_to_number_value(vm, b);
    return m_number_value(m_spec_pow(x, y));
}

MValue m_mod(VM* vm, MValue a, MValue b) {
    double x = m_to_number_value(vm, a);
    double y = m_to_number_value(vm, b);
    return m_number_value(fmod(x, y));
}

MValue m_neg(VM* vm, MValue v) {
    return m_number_value(-m_to_number_value(vm, v));
}

/* spec ToUint32: the value is truncated
 * toward zero first, then reduced mod 2^32 — computing fmod over the
 * raw double folds the negative fraction into the wrap (node:
 * (-1.25)|0 is -1). A double -> uint32_t
 * cast of a negative value is undefined in C11, so the range is
 * normalized before any cast happens */
static uint32_t to_uint32_bits(VM* vm, MValue v) {
    double d = m_to_number_value(vm, v);
    if (isnan(d) || isinf(d) || d == 0) return 0;
    d = trunc(d);                        /* spec step: trunc first */
    if (d < 0 || d >= 4294967296.0) {
        double mod = fmod(d, 4294967296.0);
        if (mod < 0) mod += 4294967296.0; /* now in [0, 2^32) */
        d = mod;
    }
    return (uint32_t)d;                   /* representable: defined */
}

static int32_t bits_to_int32(uint32_t u) {
    int32_t i;
    memcpy(&i, &u, sizeof i);
    return i;
}

static uint32_t count32(VM* vm, MValue v) { return to_uint32_bits(vm, v) & 31u; }

MValue m_band(VM* vm, MValue a, MValue b) {
    return m_number_value((double)bits_to_int32(to_uint32_bits(vm, a) & to_uint32_bits(vm, b)));
}
MValue m_bor(VM* vm, MValue a, MValue b) {
    return m_number_value((double)bits_to_int32(to_uint32_bits(vm, a) | to_uint32_bits(vm, b)));
}
MValue m_bxor(VM* vm, MValue a, MValue b) {
    return m_number_value((double)bits_to_int32(to_uint32_bits(vm, a) ^ to_uint32_bits(vm, b)));
}
MValue m_bnot(VM* vm, MValue v) {
    return m_number_value((double)bits_to_int32(~to_uint32_bits(vm, v)));
}
MValue m_shl(VM* vm, MValue a, MValue b) {
    return m_number_value((double)bits_to_int32(to_uint32_bits(vm, a) << count32(vm, b)));
}
MValue m_shr(VM* vm, MValue a, MValue b) {
    return m_number_value((double)(bits_to_int32(to_uint32_bits(vm, a)) >> count32(vm, b)));
}
MValue m_ushr(VM* vm, MValue a, MValue b) {
    return m_number_value((double)(to_uint32_bits(vm, a) >> count32(vm, b)));
}

/* — Logic & equality — */

int m_truthy(MValue v) {
    if (m_is_string(v)) return m_as_string(v)->len > 0;
    if (m_is_fn(v) || m_is_obj(v) || m_is_arr(v) || m_is_set(v) || m_is_map(v) ||
        m_is_buffer(v) || m_is_promise(v) ||
        m_is_hash(v) || m_is_typedarray(v) || m_is_dataview(v) ||
        m_is_arraybuffer(v))
        return 1; /* objects are truthy */
    if (v == M_UNDEFINED || v == M_NULL || v == M_FALSE) return 0;
    if (v == M_TRUE) return 1;
    if (m_is_sym(v)) return 1; /* every symbol is truthy */
    double d = m_as_double(v);
    return !isnan(d) && d != 0;
}

int m_string_eq(const MString* a, const MString* b) {
    /* pointer-first: the same MString is equal to itself without
     * touching units — shared/resident keys (boot symbols, cached
     * key strings) otherwise pay a full memcmp per property scan */
    return a == b ||
           (a->len == b->len &&
            memcmp(a->units, b->units, (size_t)a->len * sizeof(uint16_t)) == 0);
}

/* spec SameValue (7.2.11): NaN is identical to itself, +0 and -0 are
 * distinguishable. " === semantics, except exactly these two edges. */
int m_same_value(MValue a, MValue b) {
    if (m_is_number(a) && m_is_number(b)) {
        double x = m_as_double(a), y = m_as_double(b);
        if (isnan(x) && isnan(y)) return 1;
        if (x == 0.0 && y == 0.0) return signbit(x) == signbit(y);
        return x == y;
    }
    return m_strict_eq(a, b);
}

/* === : strings by content, numbers by IEEE (NaN != NaN falls out), specials by word */
int m_strict_eq(MValue a, MValue b) {
    if (m_is_string(a) && m_is_string(b)) return m_string_eq(m_as_string(a), m_as_string(b));
    if (m_is_number(a) && m_is_number(b)) return m_as_double(a) == m_as_double(b);
    return a == b;
}

/*
 * == : the spec's LooseEquality (7.2.14). Primitives compare by the
 * type-pair table; an object on either side ToPrimitive's (default
 * hint) and the comparison re-enters — exceptions from the protocol
 * propagate raw through the exec unwind, as the spec demands.
 */
int m_loose_eq(VM* vm, MValue a, MValue b) {
    for (;;) {
        /* no wrapper fold — wrappers are Objects to the == table; the
         * object arms below route them through the protocol (a wrapper
         * fold here compared true == true and answered identity-wrong) */
        int oa = value_spec_object(a), ob = value_spec_object(b);
        if (oa && ob) return a == b; /* two objects: identity */
        if (oa || ob) {
            MValue p = oa ? a : b;
            MValue q = oa ? b : a;
            if (q == M_UNDEFINED || q == M_NULL) return 0;
            /* p is always the spec-object side — q is the other,
             * already guarded against null/undefined above */
            if (oa) a = m_vm_to_primitive(vm, p, 0 /* default */);
            else b = m_vm_to_primitive(vm, p, 0 /* default */);
            continue;
        }
        int na = m_is_number(a), nb = m_is_number(b);
        int sa = m_is_string(a), sb = m_is_string(b);

        if (na && nb) return m_as_double(a) == m_as_double(b);
        if (sa && sb) return m_string_eq(m_as_string(a), m_as_string(b));
        if (sa && nb) return m_to_number_value(vm, a) == m_as_double(b);
        if (na && sb) return m_as_double(a) == m_to_number_value(vm, b);
        if (a == M_TRUE || a == M_FALSE) return m_loose_eq(vm, m_number_value(a == M_TRUE), b);
        if (b == M_TRUE || b == M_FALSE) return m_loose_eq(vm, a, m_number_value(b == M_TRUE));
        if ((a == M_UNDEFINED && b == M_NULL) || (a == M_NULL && b == M_UNDEFINED)) return 1;
        return a == b;
    }
}

/* Abstract relational comparison on strings: code-unit order per spec
 * (uint16 numerically, not memcmp over native-endian bytes). */
int m_string_less(const MString* x, const MString* y) {
    uint32_t n = x->len < y->len ? x->len : y->len;
    for (uint32_t i = 0; i < n; i++) {
        if (x->units[i] != y->units[i])
            return x->units[i] < y->units[i];
    }
    return x->len < y->len;
}

/* Relational: two strings compare in code-unit order; anything else goes
 * numeric, and IEEE handles NaN (every relational with NaN is false). */
/* the relational family ToPrimitive's its operands with the number
 * hint (spec 7.2.11) — full protocol fidelity: @@toPrimitive, then
 * valueOf, then toString, exceptions propagating raw */
static MValue rel_to_prim(VM* vm, MValue v) {
    return m_vm_to_primitive(vm, v, 1 /* number */);
}

static int value_less(VM* vm, MValue a, MValue b) {
    a = rel_to_prim(vm, a);
    b = rel_to_prim(vm, b);
    if (m_is_string(a) && m_is_string(b))
        return m_string_less(m_as_string(a), m_as_string(b));
    return m_to_number_value(vm, a) < m_to_number_value(vm, b);
}

/* (fuzzer seed 110): the relational family is not complements —
 * NaN makes every form false, so a<=b isn't !(b<a) (the trick answered
 * true for 3.125 <= undefined). Strings keep the complement (their
 * order is total); numbers compare directly with the NaN gate */
int m_lt(VM* vm, MValue a, MValue b) { return value_less(vm, a, b); }
int m_gt(VM* vm, MValue a, MValue b) {
    /* ToPrimitive still runs left-to-right (operands evaluate in
     * source order; the §11.8.2 order rows demand the left side's
     * protocol fires first) — compare on the reversed pair instead */
    a = rel_to_prim(vm, a);
    b = rel_to_prim(vm, b);
    if (m_is_string(a) && m_is_string(b))
        return m_string_less(m_as_string(b), m_as_string(a));
    return m_to_number_value(vm, a) > m_to_number_value(vm, b);
}
int m_le(VM* vm, MValue a, MValue b) {
    a = rel_to_prim(vm, a);
    b = rel_to_prim(vm, b);
    if (m_is_string(a) && m_is_string(b))
        return !m_string_less(m_as_string(b), m_as_string(a));
    double x = m_to_number_value(vm, a), y = m_to_number_value(vm, b);
    if (x != x || y != y) return 0;
    return x <= y;
}
int m_ge(VM* vm, MValue a, MValue b) {
    a = rel_to_prim(vm, a);
    b = rel_to_prim(vm, b);
    if (m_is_string(a) && m_is_string(b))
        return !m_string_less(m_as_string(a), m_as_string(b));
    double x = m_to_number_value(vm, a), y = m_to_number_value(vm, b);
    if (x != x || y != y) return 0;
    return x >= y;
}

/* — the external-memory accounting (process.memoryUsage().external): bytes
 * allocated outside the managed heap for JS-visible objects — property
 * arrays of objects, element arrays of arrays, Set/Map entry tables,
 * symbol descriptions. Transient match scratch (regex compiler arenas,
 * engine temporaries) and JS-invisible C machinery are not accounted;
 * managed structs themselves live in the GC's heap accounting. */
static size_t sExternalBytes;
void m_external_add(size_t n) { sExternalBytes += n; }
void m_external_sub(size_t n) { sExternalBytes = sExternalBytes >= n ? sExternalBytes - n : 0; } /* underflow means add/sub drift — clamp, never wrap */
size_t m_external_bytes(void) { return sExternalBytes; }
