/* obj-string.c — the String tier (natives, full case conversion with the
 * UCD 17.0.0 tables, String.raw, the kStringNatives/kStringStatics
 * registries and their accessors), split from object.c with the strata
 * table; the corpus byte-diff pins behavior. Shared cross-stratum
 * helpers live in object-internal.h. */
#include "object.h"
#include "object-internal.h"
#include "gc.h"
#include "codec.h"
#include "vm.h"
#include "host.h"
#include "unicode_case_tables.h"
#include "regex.h"
#include <math.h>

/* — string natives (receiver: MString — UTF-16 code units) — */

MValue str_this(VM* vm, MValue thisv, const char* who) {
    return m_this_string_value(vm, thisv, who);
}

static MValue scalar_str_arg(VM* vm, MValue* args, uint32_t argc, uint32_t i) {
    if (i >= argc) return m_ptr_value(m_string_new("undefined", 9));
    return scalar_to_string_arg(vm, args[i]);
}

/* Final_Sigma (SpecialCasings, the language-insensitive conditional):
 * Σ → ς when the nearest cased character before it exists and the
 * nearest code point after it is not cased — skipping Case_Ignorable
 * code points on both sides (U180E, MONGOLIAN VOWEL separator, is
 * Case_Ignorable; the t262 u180e rows). Unpaired surrogates decode as
 * their lone units (they are never Case_Ignorable), non-BMP pairs
 * decode as one cp. */
static uint32_t fs_cp_before(const uint16_t* units, uint32_t* j) {
    uint32_t end = *j - 1;
    uint32_t cp;
    if (units[end] >= 0xDC00 && units[end] <= 0xDFFF && end >= 1 &&
        units[end - 1] >= 0xD800 && units[end - 1] <= 0xDBFF) {
        cp = 0x10000u + (((uint32_t)(units[end - 1] - 0xD800u)) << 10) +
             (units[end] - 0xDC00u);
        *j = end - 1;
    } else {
        cp = units[end];
        *j = end;
    }
    return cp;
}
static void fs_scan_back(const uint16_t* units, uint32_t i, int* before_cased) {
    uint32_t j = i;
    *before_cased = 0;
    while (j > 0) {
        uint32_t cp = fs_cp_before(units, &j);
        if (m_unicode_is_case_ignorable(cp)) continue;
        *before_cased = m_unicode_is_cased(cp);
        return;
    }
}
static void fs_scan_fwd(const uint16_t* units, uint32_t len, uint32_t i, int* after_cased) {
    uint32_t j = i + 1; /* Σ is the single unit i */
    *after_cased = 0;
    while (j < len) {
        uint32_t cp, next;
        if (units[j] >= 0xD800 && units[j] <= 0xDBFF && j + 1 < len &&
            units[j + 1] >= 0xDC00 && units[j + 1] <= 0xDFFF) {
            cp = 0x10000u + (((uint32_t)(units[j] - 0xD800u)) << 10) +
                 (units[j + 1] - 0xDC00u);
            next = j + 2;
        } else {
            cp = units[j];
            next = j + 1;
        }
        if (m_unicode_is_case_ignorable(cp)) { j = next; continue; }
        *after_cased = m_unicode_is_cased(cp);
        return;
    }
}

/* — full case conversion (String.prototype.toUpperCase/toLowerCase) —
 * the tables (src/unicode_case_tables.h, generated from UCD 17.0.0)
 * carry the complete locale-insensitive mappings: simple 1:1 pairs
 * out of UnicodeData.txt, with the unconditional multi-code-point
 * mappings from SpecialCasing.txt overriding (00DF -> SS, ligatures,
 * Greek dialytika+tonos, Armenian ech yiwn, astral Deseret etc.).
 * U+03A3 Final_Sigma stays in the lowercase native below. */
static int uc_case_lookup(const UcCaseMapEnt* m, uint32_t n, uint32_t cp,
                          uint32_t* off, uint32_t* len) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t c = m[mid].cp;
        if (c == cp) { *off = m[mid].off; *len = m[mid].len; return 1; }
        if (c < cp) lo = mid + 1; else hi = mid;
    }
    return 0;
}
static uint32_t cp_decode_at(const uint16_t* u, uint32_t len, uint32_t i,
                             uint32_t* next) {
    if (u[i] >= 0xD800 && u[i] <= 0xDBFF && i + 1 < len &&
        u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
        *next = i + 2;
        return 0x10000u + (((uint32_t)(u[i] - 0xD800u)) << 10) +
               (u[i + 1] - 0xDC00u);
    }
    *next = i + 1;
    return u[i];
}
/* shared conversion: src is already ToString'd; out-units are UTF-16 */
/* shared conversion: src is already ToString'd; out-units are UTF-16.
 * finalSigma (lowercase only): U+03A3 resolves via the Final_Sigma
 * conditional — word-final Σ maps to ς (U+03C2), otherwise σ (U+03C3);
 * it never reaches the table */
static MString* case_convert(MString* src, int upper, int finalSigma) {
    const UcCaseMapEnt* m = upper ? uc_case_upper_map : uc_case_lower_map;
    uint32_t mlen = upper ? UC_CASE_UPPER_MAP_LEN : UC_CASE_LOWER_MAP_LEN;
    const uint16_t* payload = upper ? uc_case_upper_payload : uc_case_lower_payload;
    /* pass 1: count output units */
    uint32_t units = 0, i = 0;
    while (i < src->len) {
        uint32_t next, off, plen;
        uint32_t cp = cp_decode_at(src->units, src->len, i, &next);
        if (finalSigma && cp == 0x03A3) { units += 1; i = next; continue; }
        if (uc_case_lookup(m, mlen, cp, &off, &plen)) units += plen;
        else units += next - i; /* identity */
        i = next;
    }
    MString* out = gc_alloc(GC_STRING,
                            sizeof(MString) + (size_t)units * sizeof(uint16_t));
    out->len = units;
    out->hash = 0;
    /* pass 2: fill */
    uint32_t o = 0, j = 0;
    while (j < src->len) {
        uint32_t next, off, plen;
        uint32_t cp = cp_decode_at(src->units, src->len, j, &next);
        if (finalSigma && cp == 0x03A3) {
            int before_cased = 0, after_cased = 0;
            fs_scan_back(src->units, j, &before_cased);
            fs_scan_fwd(src->units, src->len, j, &after_cased);
            out->units[o++] = (before_cased && !after_cased) ? 0x03C2 : 0x03C3;
            j = next;
            continue;
        }
        if (uc_case_lookup(m, mlen, cp, &off, &plen)) {
            memcpy(out->units + o, payload + off, plen * sizeof(uint16_t));
            o += plen;
        } else {
            memcpy(out->units + o, src->units + j, (next - j) * sizeof(uint16_t));
            o += next - j;
        }
        j = next;
    }
    return out;
}
static MValue native_toUpperCase(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MValue s = str_this(vm, thisv, "toUpperCase");
    return m_ptr_value(case_convert(m_as_string(s), 1, 0));
}
static MValue native_toLowerCase(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MValue s = str_this(vm, thisv, "toLowerCase");
    return m_ptr_value(case_convert(m_as_string(s), 0, 1));
}
/* the string-search position
 * argument — ToIntegerOrInfinity, then clamped to [0, len]. NaN is 0
 * for every family except lastIndexOf, whose spec special-case is
 * +infinity (search the whole string). Node-oracle probes pinned the
 * negatives: "abc".lastIndexOf("a", -1) is 0, "abc".indexOf("", 10)
 * is len, "abc".endsWith("c", NaN) is false. */
static uint32_t str_pos_arg(VM* vm, MValue* args, uint32_t argc, uint32_t len,
                            uint32_t dflt, uint32_t nanPos) {
    if (argc <= 1) return dflt;
    double d = m_to_number_value(vm, args[1]);
    if (isnan(d)) d = (double)nanPos;
    if (d < 0.0) d = 0.0;
    if (d > (double)len) d = (double)len;
    return (uint32_t)d;
}

static MValue native_str_indexOf(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* hay = m_as_string(str_this(vm, thisv, "indexOf"));
    MValue sv = scalar_str_arg(vm, args, argc, 0);
    MString* nd = m_as_string(sv);
    uint32_t from = str_pos_arg(vm, args, argc, hay->len, 0, 0);
    if (nd->len == 0) return m_number_value((double)from);
    if ((uint64_t)from + nd->len > (uint64_t)hay->len)
        return m_number_value(-1.0);
    for (uint32_t i = from; i + nd->len <= hay->len; i++)
        if (memcmp(hay->units + i, nd->units, (size_t)nd->len * sizeof(uint16_t)) == 0)
            return m_number_value((double)i);
    return m_number_value(-1.0);
}

static MValue native_str_lastIndexOf(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* hay = m_as_string(str_this(vm, thisv, "lastIndexOf"));
    MValue sv = scalar_str_arg(vm, args, argc, 0);
    MString* nd = m_as_string(sv);
    if (nd->len > hay->len) return m_number_value(-1.0);
    uint32_t k = str_pos_arg(vm, args, argc, hay->len, hay->len, hay->len);
    if (nd->len == 0) return m_number_value((double)k);
    uint32_t limit = (k <= hay->len - nd->len) ? k : hay->len - nd->len;
    for (int64_t i = (int64_t)limit; i >= 0; i--)
        if (memcmp(hay->units + i, nd->units, (size_t)nd->len * sizeof(uint16_t)) == 0)
            return m_number_value((double)i);
    return m_number_value(-1.0);
}

static MValue native_str_includes(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MString* hay = m_as_string(str_this(vm, thisv, "includes"));
    if (argc > 0 && is_regexp_value(vm, args[0]))
        m_throw_named(vm, "TypeError",
                      "First argument to String.prototype.includes must not be a regular expression");
    MValue sv = scalar_str_arg(vm, args, argc, 0);
    MString* nd = m_as_string(sv);
    uint32_t from = str_pos_arg(vm, args, argc, hay->len, 0, 0);
    if (nd->len == 0) return M_TRUE;
    if (nd->len > hay->len) return M_FALSE;
    for (uint32_t i = from; i + nd->len <= hay->len; i++)
        if (memcmp(hay->units + i, nd->units, (size_t)nd->len * sizeof(uint16_t)) == 0) return M_TRUE;
    return M_FALSE;
}

static MValue native_str_startsWith(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MString* hay = m_as_string(str_this(vm, thisv, "startsWith"));
    if (argc > 0 && is_regexp_value(vm, args[0]))
        m_throw_named(vm, "TypeError",
                      "First argument to String.prototype.startsWith must not be a regular expression");
    MValue sv = scalar_str_arg(vm, args, argc, 0);
    MString* nd = m_as_string(sv);
    uint32_t from = str_pos_arg(vm, args, argc, hay->len, 0, 0);
    if ((uint64_t)from + nd->len > (uint64_t)hay->len) return M_FALSE;
    return memcmp(hay->units + from, nd->units,
                  (size_t)nd->len * sizeof(uint16_t)) == 0 ? M_TRUE : M_FALSE;
}

static MValue native_str_endsWith(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MString* hay = m_as_string(str_this(vm, thisv, "endsWith"));
    if (argc > 0 && is_regexp_value(vm, args[0]))
        m_throw_named(vm, "TypeError",
                      "First argument to String.prototype.endsWith must not be a regular expression");
    MValue sv = scalar_str_arg(vm, args, argc, 0);
    MString* nd = m_as_string(sv);
    uint32_t end = str_pos_arg(vm, args, argc, hay->len, hay->len, 0);
    if (nd->len > end) return M_FALSE;
    return memcmp(hay->units + end - nd->len, nd->units,
                  (size_t)nd->len * sizeof(uint16_t)) == 0 ? M_TRUE : M_FALSE;
}

static MValue native_charAt(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* s = m_as_string(str_this(vm, thisv, "charAt"));
    double d = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    d = isnan(d) ? 0 : trunc(d);
    if (d < 0 || d >= (double)s->len) return m_ptr_value(m_string_ascii(""));
    return m_ptr_value(m_string_units(s->units + (uint32_t)d, 1));
}

static MValue native_charCodeAt(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* s = m_as_string(str_this(vm, thisv, "charCodeAt"));
    double d = argc > 0 ? m_to_number_value(vm, args[0]) : 0; /* missing arg: ToInteger(undefined) = +0 (spec 22.1.3.3) */
    d = isnan(d) ? 0 : trunc(d);
    if (d < 0 || d >= (double)s->len) return m_number_value(NAN);
    return m_number_value((double)s->units[(uint32_t)d]); /* the code unit, per spec */
}

static MValue native_str_slice(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* s = m_as_string(str_this(vm, thisv, "slice"));
    uint32_t from = 0, to = s->len;
    if (argc > 0) {
        double d = m_to_number_value(vm, args[0]);
        if (!isnan(d)) {
            d = trunc(d);
            if (d < 0) d += (double)s->len;
            /* the clamp stays in double space: (uint32_t) of +Infinity
             * or any value above 2^32 is undefined in C and folds 0 on
             * x86-64 SSE (a from of 0, not len, on slice(Infinity, n)),
             * where it saturates on ARM — the cast only sees a value
             * already proven inside [0, len] */
            from = d <= 0 ? 0 : (d >= (double)s->len ? s->len : (uint32_t)d);
        }
    }
    if (argc > 1 && args[1] != M_UNDEFINED) {
        double d = m_to_number_value(vm, args[1]);
        if (isnan(d)) d = 0; /* NaN end: ToIntegerOrInfinity(NaN) = +0 (spec 22.1.3.21); undefined stays len */
        d = trunc(d);
        if (d < 0) d += (double)s->len;
        to = d <= 0 ? 0 : (d >= (double)s->len ? s->len : (uint32_t)d);
    }
    if (to < from) to = from;
    return m_ptr_value(m_string_units(s->units + from, to - from));
}

static MValue native_substring(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* s = m_as_string(str_this(vm, thisv, "substring"));
    double a = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    double b = argc > 1 && args[1] != M_UNDEFINED ? m_to_number_value(vm, args[1]) : (double)s->len;
    a = isnan(a) ? 0 : trunc(a);
    b = isnan(b) ? 0 : trunc(b);
    if (a < 0) a = 0;
    if (b < 0) b = 0;
    if (a > (double)s->len) a = (double)s->len;
    if (b > (double)s->len) b = (double)s->len;
    if (a > b) { double t = a; a = b; b = t; } /* substring swaps, per spec */
    return m_ptr_value(m_string_units(s->units + (uint32_t)a, (uint32_t)(b - a)));
}

/* Annex B.2.3 — the web-compat substring variant mikromail's EHLO
 * parse needs (the only consumer on disk; lenient start/length
 * clamping, never swaps) */
static MValue native_substr(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* s = m_as_string(str_this(vm, thisv, "substr"));
    double a = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    if (isnan(a)) a = 0;
    if (a < 0) { a = (double)s->len + a; if (a < 0) a = 0; }
    if (a > (double)s->len) a = (double)s->len;
    double e;
    if (argc > 1 && args[1] != M_UNDEFINED) {
        double l = m_to_number_value(vm, args[1]);
        if (isnan(l) || l < 0) l = 0;
        e = a + l;
        if (e > (double)s->len) e = (double)s->len;
    } else {
        e = (double)s->len;
    }
    return m_ptr_value(m_string_units(s->units + (uint32_t)a, (uint32_t)(e - a)));
}

/* — String.raw (spec 22.1.2.4) — the template tag that interpolates its
 * substitutions but never processes escape sequences */
static MValue native_string_raw(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    /* spec: template = ToObject(arg0) — nullish throws with node's
     * exact text; primitives box to their wrapper */
    MValue arg0 = argc > 0 ? args[0] : M_UNDEFINED;
    if (arg0 == M_UNDEFINED || arg0 == M_NULL || arg0 == M_HOLE)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    MValue templateObj = arg0;
    if (!primitive_object_carrier(arg0))
        templateObj = m_box_primitive(vm, arg0);
    /* raw = Get(template, "raw"); a missing/nullish raw throws with
     * node's exact text (ToObject(raw)) */
    MValue rawVal = m_vm_get_prop(vm, templateObj, "raw");
    if (rawVal == M_UNDEFINED || rawVal == M_NULL || rawVal == M_HOLE)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    MValue rawObj = rawVal;
    if (!primitive_object_carrier(rawVal))
        rawObj = m_box_primitive(vm, rawVal);
    /* LengthOfArrayLike / indexed Gets ride the canonical arrlike
     * law — own-index accessors fire, holes read undefined, the
     * length clamps to ToLength's 2^53-1 ceiling */
    ArrLike A;
    arrlike_init(vm, rawObj, "raw", &A);
    MString* acc = m_string_ascii("");
    uint32_t nsubs = argc > 0 ? argc - 1 : 0;
    for (uint64_t i = 0; i < A.len; i++) {
        MValue seg = M_UNDEFINED;
        (void)arrlike_get(vm, &A, i, &seg);
        if (m_is_sym(seg))
            m_throw_named(vm, "TypeError",
                          "Cannot convert a Symbol value to a string");
        acc = m_string_concat(acc,
                m_as_string(m_vm_to_string(vm, seg)));
        /* the gap before the next element carries this slot's
         * substitution — or the empty string once the substitutions
         * run out (node's trailing-gap rule); beyond the raw array
         * no substitution ever interleaves */
        if (i + 1 < A.len) {
            if (i < nsubs) {
                if (m_is_sym(args[i + 1]))
                    m_throw_named(vm, "TypeError",
                                  "Cannot convert a Symbol value to a string");
                acc = m_string_concat(acc,
                        m_as_string(m_vm_to_string(vm, args[i + 1])));
            } else {
                acc = m_string_concat(acc, m_string_ascii(""));
            }
        }
    }
    return m_ptr_value(acc);
}

/* the String ctor's static face */
static const MNativeEntry kStringStatics[] = {
    {"fromCharCode", native_string_from_char_code},
    {"fromCodePoint", native_string_from_code_point},
    {"raw", native_string_raw},
};
const MNativeEntry* m_string_statics(uint32_t* count) {
    *count = sizeof kStringStatics / sizeof kStringStatics[0];
    return kStringStatics;
}

static MValue native_locale_compare(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* mikro has no collation tables (no ICU). The comparison is the
     * engine's canonical string order — UTF-16 code units,
     * case-sensitive, locale-independent, exactly the order mikro's
     * default sort uses (m_string_less). The locales/options arguments
     * are accepted and ignored — there is no locale to choose. */
    MString* s = m_as_string(str_this(vm, thisv, "localeCompare"));
    MString* o = m_as_string(scalar_str_arg(vm, args, argc, 0));
    if (m_string_less(s, o)) return m_number_value(-1.0);
    if (m_string_less(o, s)) return m_number_value(1.0);
    return m_number_value(0.0);
}

static const MNativeEntry kStringNatives[] = {
    {"toString", native_string_to_string},
    {"toLocaleString", native_string_to_locale_string},
    {"valueOf", native_string_value_of},
    {"toUpperCase", native_toUpperCase},
    {"toLowerCase", native_toLowerCase},
    {"localeCompare", native_locale_compare},
    {"indexOf", native_str_indexOf},
    {"lastIndexOf", native_str_lastIndexOf},
    {"includes", native_str_includes},
    {"startsWith", native_str_startsWith},
    {"endsWith", native_str_endsWith},
    {"charAt", native_charAt},
    {"charCodeAt", native_charCodeAt},
    {"at", native_str_at},
    {"slice", native_str_slice},
    {"substring", native_substring},
    {"substr", native_substr},
    {"split", native_split},
    {"trim", native_trim},
    {"repeat", native_repeat},
    {"concat", native_str_concat},
    {"padStart", native_padStart},
    {"padEnd", native_padEnd},
    {"replace", native_replace},
    {"match", native_string_match},
    {"search", native_str_search},
    {"trimStart", native_trim_start},
    {"trimEnd", native_trim_end},
    {"codePointAt", native_code_point_at},
    {"replaceAll", native_replace_all},
    {"toLocaleUpperCase", native_toUpperCase},   /* no ICU: shares the full table (locale-insensitive mappings only) */
    {"toLocaleLowerCase", native_toLowerCase},   /* no ICU: shares the full table */
    {"matchAll", native_string_match_all},
};

const MNativeEntry* m_string_natives(uint32_t* count) {
    *count = sizeof kStringNatives / sizeof kStringNatives[0];
    return kStringNatives;
}
