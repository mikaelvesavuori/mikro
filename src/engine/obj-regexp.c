/* obj-regexp.c — the RegExp tier (RegExpExec helpers, the
 * %RegExpStringIteratorPrototype%, the @@split/replace/match/search arms,
 * the runtime constructor, the methods and the Get-protocols). Cut
 * split from object.c (the strata table); the corpus byte-diff
 * pins behavior. Shared cross-stratum helpers live in
 * object-internal.h. */
#include "object.h"
#include "object-internal.h"
#include "gc.h"
#include "codec.h"
#include "vm.h"
#include "host.h"
#include "regex.h"
#include <math.h>
#include <strings.h>

static uint32_t cp_advance(MString* s, uint32_t u, int unicodeGet);
static void regexp_set_lastindex(VM* vm, MObject* reObj, double units);
static double re_lastindex(VM* vm, MValue rx);
static int re_get_bool(VM* vm, MValue rx, const char* name);
static void re_setlastindex_v(VM* vm, MValue rx, double units);

/* ══════════════ — RegExpExec: the user-exec honor ══════════════
 * The spec's RegExpExec (R, S ): Get(R, "exec"); a callable exec is called
 * (its result must be Object or null — everything else TypeErrors); a real
 * RegExp with a missing/non-callable exec runs the BuiltinExec. mikro keeps
 * the compiled-wire fast path for the intrinsic entry (identity compare —
 * a user exec is never the registry entry) and calls user execs through the
 * ordinary call machinery, interpreting the result per protocol. */

/* the face brand — a hidden own key on every face minted by
 * m_regexp_face_new (the spec's [[RegExpMatcher]] requirement for the
 * builtin path). Survives proto replacement, unlike the brand-by-chain. */
MValue m_regexp_face_brand_key(void) {
    static MValue key = M_UNDEFINED;
    if (key == M_UNDEFINED) {
        char b[3] = { (char)0x01, 'r', 'x' };
        key = m_ptr_value(m_string_new(b, 3));
    }
    return key;
}
/* the hidden flags word + source string — node's faces carry
 * no own plants for either (proto accessors answer), so the engine's
 * internal readers (compile, exec internals, the toString face) use
 * these slots directly; the spec's Get always goes through the
 * accessors */
MValue m_regexp_face_word_key(void) {
    static MValue key = M_UNDEFINED;
    if (key == M_UNDEFINED) {
        char b[3] = { (char)0x01, 'r', 'w' };
        key = m_ptr_value(m_string_new(b, 3));
    }
    return key;
}
MValue m_regexp_face_source_key(void) {
    static MValue key = M_UNDEFINED;
    if (key == M_UNDEFINED) {
        char b[3] = { (char)0x01, 'r', 's' };
        key = m_ptr_value(m_string_new(b, 3));
    }
    return key;
}
static unsigned face_rx_word(MObject* reObj) {
    MValue v = m_object_get(reObj, m_regexp_face_word_key());
    return m_is_number(v) ? (unsigned)m_as_double(v) : 0u;
}
MString* face_rx_source(MObject* reObj) {
    MValue v = m_object_get(reObj, m_regexp_face_source_key());
    return m_is_string(v) ? m_as_string(v) : m_string_new("", 0);
}
static int is_regexp_face(MValue rx) {
    if (!m_is_obj(rx)) return 0;
    return m_object_get(m_as_obj(rx), m_regexp_face_brand_key()) == M_TRUE;
}

/* spec ToLength as a double (NaN→0, <0→0, ceiling 2^53−1, floored) */
static double re_to_length_d(double d) {
    if (isnan(d) || d <= 0) return 0;
    if (d > 9007199254740991.0) return 9007199254740991.0;
    return floor(d);
}
/* spec ToIntegerOrInfinity then clamp [0, stringLength] */
static uint32_t position_clamp(MString* s, double d) {
    if (isnan(d) || d <= 0) return 0;
    double f = floor(d);
    if (f > (double)s->len) f = (double)s->len;
    return (uint32_t)f;
}
static int flags_contains(MString* flags, char c) {
    for (uint32_t i = 0; i < flags->len; i++)
        if (flags->units[i] == (uint16_t)c) return 1;
    return 0;
}
/* the duck-type fallback (plain objects carrying source+flags
 * strings — the documented face-shaped extension): parse the own "flags"
 * prop into a word; a face never takes this path (its hidden word is
 * the internal slot) */
static unsigned flags_word_of_string(MString* f) {
    unsigned word = 0;
    if (!f) return 0;
    for (uint32_t i = 0; i < f->len; i++) {
        switch (f->units[i]) {
            case 'i': word |= RE_F_ICASE; break;
            case 'g': word |= RE_F_GLOBAL; break;
            case 'm': word |= RE_F_MULTILINE; break;
            case 's': word |= RE_F_DOTALL; break;
            case 'y': word |= RE_F_STICKY; break;
            case 'u': word |= RE_F_UNICODE; break;
            default: break;
        }
    }
    return word;
}
static unsigned face_rx_word_of(MValue v) {
    if (is_regexp_face(v)) return face_rx_word(m_as_obj(v));
    MValue fv = m_object_get(m_as_obj(v), m_ptr_value(m_string_ascii("flags")));
    return m_is_string(fv) ? flags_word_of_string(m_as_string(fv)) : 0u;
}
MString* regexp_original_flags_string(MValue rx) {
    return regexp_face_flags_join(face_rx_word(m_as_obj(rx)));
}
/* the @@matchAll/@@split law: flags = ToString(Get("flags")) — the spec
 * Get, shadows fire; regexp_original_flags_string is the [[OriginalFlags]]
 * sibling for toString/inspect/clone. */
static MString* regexp_flags_string(VM* vm, MValue rx) {
    return m_as_string(m_vm_to_string(vm, m_vm_get_prop(vm, rx, "flags")));
}
/* spec SameValue (only what @@search's save/restore needs: numbers with
 * the -0/+0 law, strings by content, everything else by tag identity) */
static int same_value_kind(MValue a, MValue b) {
    if (m_is_number(a) || m_is_number(b)) {
        if (!m_is_number(a) || !m_is_number(b)) return 0;
        double da = m_as_double(a), db = m_as_double(b);
        if (da == 0 && db == 0) return signbit(da) == signbit(db);
        if (isnan(da) && isnan(db)) return 1;
        return da == db;
    }
    if (m_is_string(a) && m_is_string(b)) {
        MString* x = m_as_string(a), *y = m_as_string(b);
        if (x->len != y->len) return 0;
        return !memcmp(x->units, y->units, (size_t)x->len * sizeof(uint16_t));
    }
    return a == b;
}
/* LengthOfArrayLike(O) — ToLength(ToNumber(Get(O, "length"))) */
static uint32_t result_length(VM* vm, MValue v) {
    MValue lv = m_vm_get_prop(vm, v, "length");
    double d = m_to_number_value(vm, lv);
    if (isnan(d) || d <= 0) return 0;
    if (d > 4294967295.0) d = 4294967295.0; /* group counts never exceed uint32 */
    return (uint32_t)floor(d);
}

static MValue builtin_regexp_exec(VM* vm, MValue rx, MString* subj,
                                  double* ixOut);

/* RegExpExec (R, S ) — the honor. Result: an Object/array or M_NULL;
 * everything else TypeErrors. ixOut (may be null) receives the unit index
 * of a builtin match (or -1 when the honor path ran / no match). */
static MValue regexp_exec_honor(VM* vm, MValue rx, MString* subj,
                                double* ixOut) {
    MValue execV = m_vm_get_prop(vm, rx, "exec");
    if (m_is_fn(execV) && m_fn_is_intrinsic_regexp_exec(m_as_fn(execV)))
        /* the compiled-wire fast path — the intrinsic's own law,
         * applied inline (identical observable behavior, no re-entry) */
        return builtin_regexp_exec(vm, rx, subj, ixOut);
    if (m_is_fn(execV)) {
        MValue arg = m_ptr_value(subj);
        MValue result = m_call_value(vm, execV, rx, &arg, 1);
        if (!m_is_obj(result) && !m_is_arr(result) && !m_is_fn(result) &&
            !(result == M_NULL))
            m_throw_named(vm, "TypeError",
                          "RegExp exec must return an object or null");
        if (ixOut) *ixOut = -1;
        return result;
    }
    if (!is_regexp_face(rx))
        m_throw_named(vm, "TypeError",
                      "this value must be a RegExp or have a callable exec method");
    return builtin_regexp_exec(vm, rx, subj, ixOut);
}

/* species — SpeciesConstructor (O, %RegExp%) (ES2024 steps 2..8) */
static MValue species_constructor(VM* vm, MValue original,
                                  const char* defaultName) {
    MValue C = m_vm_get_prop(vm, original, "constructor");
    if (C == M_UNDEFINED) {
        int gi = host_global_index(defaultName);
        return gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
    }
    if (!m_is_obj(C) && !m_is_fn(C))
        m_throw_named(vm, "TypeError",
                      "%s constructor property must be an object",
                      defaultName);
    MValue sk = sym_boot_symbol(vm, "species");
    if (sk == M_UNDEFINED) {
        int gi = host_global_index(defaultName);
        return gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
    }
    MValue S = get_prop_key(vm, C, sk);
    if (S == M_UNDEFINED || S == M_NULL) {
        int gi = host_global_index(defaultName);
        return gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
    }
    if (!m_is_fn(S))
        m_throw_named(vm, "TypeError",
                      "Symbol.species must be a constructor");
    return S;
}

/* — %RegExpStringIteratorPrototype% — */
static MValue regexp_string_iter_mint(VM* vm, MValue matcher, MString* s,
                                      int global, int unicode);
MValue native_regexp_string_iter_next(VM* vm, MValue thisv,
                                             MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "RegExp String Iterator next called on a non-object");
    MObject* it = m_as_obj(thisv);
    if (m_object_get(it, m_ptr_value(iter_state_key("rt"))) != M_TRUE)
        m_throw_named(vm, "TypeError",
                      "this value is not a RegExp String Iterator");
    if (iter_done_get(it)) return iter_result(M_UNDEFINED, 1);
    MValue matcher = m_object_get(it, m_ptr_value(iter_state_key("re")));
    MValue sv = m_object_get(it, m_ptr_value(iter_state_key("st")));
    MString* s = m_is_string(sv) ? m_as_string(sv) : NULL;
    if (!s) m_throw_named(vm, "TypeError",
                          "RegExp String Iterator's string is missing");
    int global = m_object_get(it, m_ptr_value(iter_state_key("gl"))) == M_TRUE;
    int uni = m_object_get(it, m_ptr_value(iter_state_key("un"))) == M_TRUE;
    MValue result = regexp_exec_honor(vm, matcher, s, NULL);
    if (result == M_NULL) {
        iter_done_set(it);
        return iter_result(M_UNDEFINED, 1);
    }
    if (!global) {
        iter_done_set(it);
        return iter_result(result, 0);
    }
    MValue mv = m_vm_get_prop(vm, result, "0");
    MString* ms = m_as_string(m_vm_to_string(vm, mv));
    if (ms->len == 0) {
        MValue lvv = m_vm_get_prop(vm, matcher, "lastIndex");
        double li = re_to_length_d(m_to_number_value(vm, lvv));
        double unext = li >= (double)s->len
            ? li + 1.0 /* spec AdvanceStringIndex's ToLength(index+1) */
            : (double)cp_advance(s, (uint32_t)li, uni);
        m_vm_set_prop(vm, matcher, "lastIndex", m_number_value(unext));
    }
    return iter_result(result, 0);
}
static MValue regexp_string_iter_mint(VM* vm, MValue matcher, MString* s,
                                      int global, int unicode) {
    (void)vm;
    MObject* it = m_object_new();
    it->proto = m_regexp_string_iter_proto();
    m_object_set(it, m_ptr_value(iter_state_key("re")), matcher);
    m_object_set(it, m_ptr_value(iter_state_key("st")), m_ptr_value(s));
    m_object_set(it, m_ptr_value(iter_state_key("gl")),
                 global ? M_TRUE : M_FALSE);
    m_object_set(it, m_ptr_value(iter_state_key("un")),
                 unicode ? M_TRUE : M_FALSE);
    m_object_set(it, m_ptr_value(iter_state_key("dn")), M_FALSE);
    m_object_set(it, m_ptr_value(iter_state_key("rt")), M_TRUE);
    return m_obj_value(it);
}

/* — the RegExp-prototype @@split arm shared by String.prototype.split
 * and RegExp.prototype[@@split] — */
static MArray* re_exec_split(VM* vm, MString* s, MValue rx,
                             unsigned sflags, uint32_t limit) {
    (void)sflags; /* the drives read the Get-decisions now */
    MValue objV = rx;
    MArray* r = m_array_new();
    if (limit == 0) return r; /* spec: lim == 0 bails before SpeciesConstructor */
    MString* flags = regexp_flags_string(vm, objV);
    int unicodeMatching = flags_contains(flags, 'u');
    /* splitter flags: flags + "y" when absent (spec) */
    MString* newFlags = flags;
    if (!flags_contains(flags, 'y')) {
        uint16_t* buf = malloc(((size_t)flags->len + 1) * sizeof(uint16_t));
        if (!buf) m_fatal("out of memory");
        memcpy(buf, flags->units, (size_t)flags->len * sizeof(uint16_t));
        buf[flags->len] = 'y';
        newFlags = m_string_units(buf, flags->len + 1);
        free(buf);
    }
    MValue speciesCtor = species_constructor(vm, objV, "RegExp");
    MValue sargv[2] = { objV, m_ptr_value(newFlags) };
    int threw = 0;
    MValue splitter = m_construct_absorbing(vm, speciesCtor, sargv, 2, &threw);
    if (threw) m_throw(vm, splitter);
    if (s->len == 0) {
        MValue m = regexp_exec_honor(vm, splitter, s, NULL);
        if (m == M_NULL)
            m_array_set(r, 0, m_ptr_value(m_string_new("", 0)));
        return r;
    }
    uint32_t size = s->len;
    uint32_t lastMatchEnd = 0, searchIndex = 0, lengthA = 0;
    while (searchIndex < size) {
        m_vm_set_prop(vm, splitter, "lastIndex",
                      m_number_value((double)searchIndex));
        MValue matchResult = regexp_exec_honor(vm, splitter, s, NULL);
        if (matchResult == M_NULL) {
            searchIndex = cp_advance(s, searchIndex, unicodeMatching);
            continue;
        }
        MValue meV = m_vm_get_prop(vm, splitter, "lastIndex");
        double me = m_to_number_value(vm, meV);
        if (isnan(me) || me < 0) me = 0;
        if (me > (double)size) me = (double)size;
        me = floor(me);
        uint32_t matchEnd = (uint32_t)me;
        if (matchEnd == lastMatchEnd) {
            searchIndex = cp_advance(s, searchIndex, unicodeMatching);
            continue;
        }
        m_array_set(r, r->len,
                    m_ptr_value(m_string_slice_units(s, lastMatchEnd,
                                                      searchIndex)));
        lengthA++;
        if (lengthA == limit) return r;
        lastMatchEnd = matchEnd;
        uint32_t ncaps = result_length(vm, matchResult);
        uint32_t captureCount = ncaps > 0 ? ncaps - 1 : 0;
        for (uint32_t ci = 1; ci <= captureCount; ci++) {
            char ib[16];
            snprintf(ib, sizeof ib, "%u", ci);
            m_array_set(r, r->len,
                        m_vm_get_prop(vm, matchResult, ib));
            lengthA++;
            if (lengthA == limit) return r;
        }
        searchIndex = lastMatchEnd;
    }
    m_array_set(r, r->len,
                m_ptr_value(m_string_slice_units(s, lastMatchEnd, size)));
    return r;
}

/* ToUint32 with the protocol wrap (NaN -> 0, negatives wrap through 2^32;
 * shared by split's limit and @@split — ) */
static uint32_t m_to_uint32_wrap(VM* vm, MValue v) {
    double d = m_to_number_value(vm, v);
    if (isnan(d)) return 0;
    double t = fmod(trunc(d), 4294967296.0);
    if (t < 0) t += 4294967296.0;
    return (uint32_t)t;
}

MValue native_split(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* 1. RequireObjectCoercible — the receiver is not ToString'd yet:
     * a non-string receiver with a throwing toString is never touched
     * on the @@split path (this-value-tostring-error) */
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
                      "String.prototype.split called on null or undefined");
    /* 2. GetMethod(separator, @@split) first — the object-matcher
     * protocol (invocation rows); O and the limit pass through raw
     * (no ToString, no ToUint32 — spec steps 2-3) */
    if (argc > 0 && args[0] != M_UNDEFINED && args[0] != M_NULL) {
        MValue matcher = sym_matcher(vm, args[0], "split", "split");
        if (matcher != M_UNDEFINED) {
            MValue lim = argc > 1 ? args[1] : M_UNDEFINED;
            MValue argv[2] = { thisv, lim };
            return m_call_value(vm, matcher, args[0], argv, 2);
        }
    }
    /* 3. S = ToString(O) — the full spec coercion (user toString
     * fires now) */
    MString* s = m_as_string(m_this_string_value(vm, thisv, "split"));
    MArray* r = m_array_new();
    /* 4. lim = ToUint32(limit) — undefined → 2^32−1 (callers rely on
     * the parse before the separator handling) */
    uint32_t limit = 4294967295u;
    if (argc > 1 && args[1] != M_UNDEFINED)
        limit = m_to_uint32_wrap(vm, args[1]);
    if (argc == 0 || args[0] == M_UNDEFINED) {
        if (limit == 0) return m_arr_value(r); /* lim = 0 short-circuits */
        m_array_set(r, 0, m_ptr_value(s)); /* whole string, per spec */
        return m_arr_value(r);
    }
    if (m_is_obj(args[0]) && is_regexp_face(args[0])) {
        /* the regexp-face path — the face source drives re_exec_split
         * directly; ToString(face) is the literal form and cannot
         * throw, so the lim==0 short-circuit is evaluation-equivalent
         * here (spec step order preserved observably) */
        if (limit == 0) return m_arr_value(r);
        MObject* o = m_as_obj(args[0]);
        unsigned sflags = face_rx_word_of(m_obj_value(o));
        MArray* ra = re_exec_split(vm, s, m_obj_value(o), sflags, limit);
        return m_arr_value(ra);
    }
    /* 5. R = ToString(separator) — fires before the lim==0
     * short-circuit (separator-tostring-error) */
    MString* sep = m_as_string(scalar_to_string_arg(vm, args[0]));
    if (limit == 0) return m_arr_value(r);
    if (m_is_obj(args[0])) {
        MObject* o = m_as_obj(args[0]);
        MValue sv = m_object_get(o, m_ptr_value(m_string_ascii("source")));
        if (m_is_string(sv)) {
            unsigned sflags = 0;
            MArray* ra = re_exec_split(vm, s, m_obj_value(o), sflags, limit);
            return m_arr_value(ra);
        }
    }
    if (sep->len == 0) {
        for (uint32_t i = 0; i < s->len && i < limit; i++)
            m_array_set(r, i, m_ptr_value(m_string_units(s->units + i, 1)));
        return m_arr_value(r);
    }
    uint32_t start = 0;
    for (uint32_t i = 0; i + sep->len <= s->len && r->len < limit; i++) {
        if (memcmp(s->units + i, sep->units, (size_t)sep->len * sizeof(uint16_t)) == 0) {
            m_array_set(r, r->len,
                        m_ptr_value(m_string_units(s->units + start, i - start)));
            i += sep->len - 1;
            start = i + 1;
        }
    }
    if (r->len < limit)
        m_array_set(r, r->len,
                    m_ptr_value(m_string_units(s->units + start, s->len - start)));
    return m_arr_value(r);
}

static int trim_ws(uint16_t u) { /* es WhiteSpace ∪ LineTerminator */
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
MValue native_trim(VM* vm, MValue thisv, MValue* args, uint32_t argc) {

    (void)args; (void)argc;
    MString* s = m_as_string(str_this(vm, thisv, "trim"));
    uint32_t a = 0, b = s->len;
    while (a < b && trim_ws(s->units[a]))
        a++;
    while (b > a && trim_ws(s->units[b - 1]))
        b--;
    return m_ptr_value(m_string_units(s->units + a, b - a));
}

MValue native_repeat(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* s = m_as_string(str_this(vm, thisv, "repeat"));
    double d = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    d = isnan(d) ? 0 : trunc(d);
    if (d < 0)
        m_throw_named(vm, "RangeError", "Invalid count value: %g", d);
    if (d > 1e8) m_throw_named(vm, "RangeError", "repeat count exceeds the slice ceiling");
    uint32_t n = (uint32_t)d;
    MString* out = gc_alloc(GC_STRING,
                            sizeof(MString) + (size_t)s->len * n * sizeof(uint16_t));
    out->len = s->len * n;
    out->hash = 0;
    for (uint32_t i = 0; i < n; i++)
        memcpy(out->units + (size_t)i * s->len, s->units,
               (size_t)s->len * sizeof(uint16_t));
    return m_ptr_value(out);
}

MValue native_str_concat(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* s = m_as_string(str_this(vm, thisv, "concat"));
    size_t len = s->len;
    size_t cap = s->len + 16;
    uint16_t* buf = malloc(cap * sizeof(uint16_t));
    if (!buf) m_fatal("out of memory");
    memcpy(buf, s->units, (size_t)s->len * sizeof(uint16_t));
    for (uint32_t i = 0; i < argc; i++) {
        MString* add = m_as_string(scalar_to_string_arg(vm, args[i]));
        if (len + add->len + 1 > cap) {
            while (len + add->len + 1 > cap) cap *= 2;
            buf = realloc(buf, cap * sizeof(uint16_t));
            if (!buf) m_fatal("out of memory");
        }
        memcpy(buf + len, add->units, (size_t)add->len * sizeof(uint16_t));
        len += add->len;
    }
    MString* out = m_string_units(buf, (uint32_t)len);
    free(buf);
    return m_ptr_value(out);
}

static MValue native_pad(VM* vm, MValue thisv, MValue* args, uint32_t argc,
                         int atStart) {
    (void)vm;
    MString* s = m_as_string(m_this_string_value(vm, thisv, atStart ? "padStart" : "padEnd"));
    double d = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    if (isnan(d) || d < (double)s->len) return m_ptr_value(s);
    if (d > 1e8) m_throw_named(vm, "RangeError", "pad length exceeds the slice ceiling");
    uint32_t width = (uint32_t)d;
    MString* pad = NULL;
    if (argc > 1 && args[1] != M_UNDEFINED) {
        /* spec: fill is ToString(padString) — the full ToString law
         * (an observer's toString fires; a Symbol throws the
         * implicit-conversion TypeError) */
        pad = m_as_string(scalar_to_string_arg(vm, args[1]));
    }
    if (!pad) pad = m_string_ascii(" ");
    if (pad->len == 0) return m_ptr_value(s); /* empty fill pads nothing (node-true) */
    uint32_t total = width - s->len;
    uint16_t* buf = malloc((size_t)width * sizeof(uint16_t));
    if (!buf) m_fatal("out of memory");
    if (atStart) {
        for (uint32_t i = 0; i < total; i++) buf[i] = pad->units[i % pad->len];
        memcpy(buf + total, s->units, (size_t)s->len * sizeof(uint16_t));
    } else {
        memcpy(buf, s->units, (size_t)s->len * sizeof(uint16_t));
        for (uint32_t i = 0; i < total; i++) buf[s->len + i] = pad->units[i % pad->len];
    }
    MString* out = m_string_units(buf, width);
    free(buf);
    return m_ptr_value(out);
}

MValue native_padStart(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MValue s = str_this(vm, thisv, "padStart");
    return native_pad(vm, s, args, argc, 1);
}

MValue native_padEnd(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MValue s = str_this(vm, thisv, "padEnd");
    return native_pad(vm, s, args, argc, 0);
}

/* — the RegExp-prototype @@replace arm shared by String.prototype.replace
 * and RegExp.prototype[@@replace] — */
/* $-substitution over a replacement string's units — the spec's
 * GetSubstitution. position/matchLength are unit indices; captures[i]
 * is capture i+1 (null marks an unparticipating group). namedCaptures
 * is the MValue Get(result, "groups") verbatim (M_UNDEFINED when none).
 * V8's digit law: $N of a missing group stays literal, two-digit $NN
 * prefers the wide group when it exists, else one digit + literal tail. */
static MString* subst_walk(VM* vm, MString* rep, MString* s,
                           uint32_t position, uint32_t matchLength,
                           MString** captures, uint32_t ncapture,
                           MValue namedCaptures, MString* matched) {
    size_t capN = 64, n = 0;
    uint16_t* out = malloc(capN * sizeof(uint16_t));
    if (!out) m_fatal("out of memory");
    uint32_t stringLength = s->len;
    uint32_t matchEnd = position + matchLength;
    for (uint32_t i = 0; i < rep->len;) {
        uint16_t c = rep->units[i];
        if (c != '$' || i + 1 >= rep->len) {
            if (n >= capN) { capN *= 2; out = realloc(out, capN * sizeof(uint16_t)); if (!out) m_fatal("out of memory"); }
            out[n++] = c;
            i++;
            continue;
        }
        uint16_t d = rep->units[i + 1];
        const uint16_t* piece = NULL;
        size_t pieceLen = 0;
        MString* pieceStr = NULL;
        if (d == '$') { out[n++] = '$'; i += 2; continue; }
        else if (d == '&') { piece = matched->units; pieceLen = matched->len; i += 2; }
        else if (d == '`') { piece = s->units; pieceLen = position; i += 2; }
        else if (d == '\'') { piece = s->units + matchEnd; pieceLen = stringLength - matchEnd; i += 2; }
        else if (d == '<') {
            size_t gt = SIZE_MAX;
            for (size_t k = i + 2; k < rep->len; k++)
                if (rep->units[k] == '>') { gt = k; break; }
            int usable = gt != SIZE_MAX && namedCaptures != M_UNDEFINED
                                          && namedCaptures != M_NULL;
            if (!usable) { out[n++] = '$'; out[n++] = '<'; i += 2; continue; }
            uint32_t gl = (uint32_t)(gt - (i + 2));
            MString* gn = m_string_units(rep->units + i + 2, gl);
            MValue gv = get_prop_key(vm, namedCaptures, m_ptr_value(gn));
            if (gv != M_UNDEFINED) {
                pieceStr = m_as_string(m_vm_to_string(vm, gv));
                piece = pieceStr->units;
                pieceLen = pieceStr->len;
            }
            i = (uint32_t)gt + 1;
        }
        else if (d >= '0' && d <= '9') {
            uint32_t grp = 0;
            size_t adv = 0;
            int twoValid = 0;
            if (i + 2 < rep->len && rep->units[i + 2] >= '0' &&
                rep->units[i + 2] <= '9') {
                uint32_t two = (uint32_t)(d - '0') * 10 +
                               (uint32_t)(rep->units[i + 2] - '0');
                if (two >= 1 && two <= ncapture) { grp = two; adv = 3; twoValid = 1; }
            }
            if (!twoValid) {
                if (d >= '1' && (uint32_t)(d - '0') <= ncapture) {
                    grp = (uint32_t)(d - '0');
                    adv = 2;
                } else {
                    out[n++] = '$';
                    i += 1;
                    continue;
                }
            }
            i += adv;
            if (captures[grp - 1]) {
                piece = captures[grp - 1]->units;
                pieceLen = captures[grp - 1]->len;
            }
        }
        else {
            out[n++] = '$';
            i += 1;
            continue;
        }
        if (piece) {
            if (n + pieceLen > capN) {
                capN = (n + pieceLen) * 2 + 64;
                out = realloc(out, capN * sizeof(uint16_t));
                if (!out) m_fatal("out of memory");
            }
            memcpy(out + n, piece, pieceLen * sizeof(uint16_t));
            n += pieceLen;
        }
    }
    MString* res = m_string_units(out, (uint32_t)n);
    free(out);
    return res;
}

static MValue re_exec_replace(VM* vm, MString* s, MValue rx,
                              unsigned rflags, MValue replacer) {
    (void)rflags; /* the drives read the Get-decisions now */
    MString* rflagsStr = regexp_flags_string(vm, rx);
    int globalGet = flags_contains(rflagsStr, 'g');
    int unicodeGet = re_get_bool(vm, rx, "unicode");
    MValue objV = rx;
    int fnReplacer = m_is_fn(replacer);
    MString* rep = NULL;
    if (!fnReplacer) rep = m_as_string(scalar_to_string_arg(vm, replacer));
    uint32_t stringLength = s->len;
    if (globalGet)
        re_setlastindex_v(vm, objV, 0); /* spec: global resets first */
    /* collect the results — spec @@replace's repeat loop with the
     * RegExpExec honor (the user-exec protocol) */
    MArray* results = m_array_new();
    double ixCapInit = 8;
    double* ixList = malloc(sizeof(double) * (uint32_t)ixCapInit);
    uint32_t ixCap = (uint32_t)ixCapInit;
    if (!ixList) m_fatal("out of memory");
    for (;;) {
        double ixOut = -1;
        MValue result = regexp_exec_honor(vm, objV, s, &ixOut);
        if (result == M_NULL) break;
        if (results->len == ixCap) {
            ixCap *= 2;
            ixList = realloc(ixList, sizeof(double) * ixCap);
            if (!ixList) m_fatal("out of memory");
        }
        ixList[results->len] = ixOut;
        m_array_set(results, results->len, result);
        if (!globalGet) break;
        MValue mv0 = m_vm_get_prop(vm, result, "0");
        MString* ms0 = m_as_string(m_vm_to_string(vm, mv0));
        if (ms0->len == 0) {
            double li = re_lastindex(vm, objV);
            double unext = li >= (double)stringLength
                ? li + 1.0 /* exact ≤ 2^53 — spec AdvanceStringIndex's ToLength(index+1) */
                : (double)cp_advance(s, (uint32_t)li, unicodeGet);
            re_setlastindex_v(vm, objV, unext);
        }
    }
    if (results->len == 0) { free(ixList); return m_ptr_value(s); } /* nothing matched */
    /* the substitution walk — spec @@replace's accumulation loop */
    uint32_t nextSourcePosition = 0;
    size_t capN = 64, n = 0;
    uint16_t* out = malloc(capN * sizeof(uint16_t));
    if (!out) m_fatal("out of memory");
    for (uint32_t ri = 0; ri < results->len; ri++) {
        MValue result = results->items[ri];
        MValue mv0 = m_vm_get_prop(vm, result, "0");
        MString* matched = m_as_string(m_vm_to_string(vm, mv0));
        uint32_t matchLength = matched->len;
        double ixR = ixList[ri];
        uint32_t position;
        if (ixR >= 0) {
            position = (uint32_t)ixR; /* builtin path: the unit index */
        } else {
            double pRaw = m_to_number_value(vm, m_vm_get_prop(vm, result, "index"));
            position = position_clamp(s, pRaw);
        }
        uint32_t resultLength = result_length(vm, result);
        uint32_t captureCount = resultLength > 0 ? resultLength - 1 : 0;
        MValue* rawCaps = malloc(sizeof(MValue) * (captureCount ? captureCount : 1));
        MString** strCaps = malloc(sizeof(MString*) * (captureCount ? captureCount : 1));
        if (!rawCaps || !strCaps) m_fatal("out of memory");
        for (uint32_t ci = 1; ci <= captureCount; ci++) {
            char ib[16];
            snprintf(ib, sizeof ib, "%u", ci);
            MValue cv = m_vm_get_prop(vm, result, ib);
            rawCaps[ci - 1] = cv;
            strCaps[ci - 1] = cv == M_UNDEFINED
                ? NULL : m_as_string(m_vm_to_string(vm, cv));
        }
        MValue namedCaptures = m_vm_get_prop(vm, result, "groups");
        MString* piece = NULL;
        if (fnReplacer) {
            uint32_t nargs = captureCount + 3 +
                (namedCaptures != M_UNDEFINED ? 1 : 0);
            MValue* cargs = malloc(sizeof(MValue) * nargs);
            if (!cargs) m_fatal("out of memory");
            cargs[0] = m_ptr_value(matched);
            for (uint32_t ci = 0; ci < captureCount; ci++)
                cargs[1 + ci] = strCaps[ci] ? m_ptr_value(strCaps[ci]) : M_UNDEFINED;
            cargs[captureCount + 1] = m_number_value((double)position);
            cargs[captureCount + 2] = m_ptr_value(s);
            if (namedCaptures != M_UNDEFINED)
                cargs[captureCount + 3] = namedCaptures;
            MValue r = m_call_value(vm, replacer, M_UNDEFINED, cargs, nargs);
            free(cargs);
            piece = m_as_string(m_vm_to_string(vm, r));
        } else {
            piece = subst_walk(vm, rep, s, position, matchLength,
                                strCaps, captureCount, namedCaptures, matched);
        }
        if (position >= nextSourcePosition) {
            uint32_t preLen = position - nextSourcePosition;
            if (n + preLen + piece->len > capN) {
                capN = (n + preLen + piece->len) * 2 + 64;
                out = realloc(out, capN * sizeof(uint16_t));
                if (!out) m_fatal("out of memory");
            }
            memcpy(out + n, s->units + nextSourcePosition,
                   (size_t)preLen * sizeof(uint16_t));
            n += preLen;
            memcpy(out + n, piece->units, piece->len * sizeof(uint16_t));
            n += piece->len;
            nextSourcePosition = position + matchLength;
            /* node-probed law (spec-draft divergence, node wins): the
             * tail-drop return fires only when nextSourcePosition is
             * past the end (a lying exec consumed beyond the subject);
             * == stringLength processes any remaining results and ends
             * with an empty tail. V8's guard is the > form. */
            if (nextSourcePosition > stringLength) {
                /* node: return accumulatedResult — the tail of the
                 * subject is dropped */
                MString* res = m_string_units(out, (uint32_t)n);
                free(out);
                free(rawCaps);
                free(strCaps);
                free(ixList);
                return m_ptr_value(res);
            }
        }
        /* position < nextSourcePosition: out-of-order match — the
         * substitution is ignored (spec) */
        free(rawCaps);
        free(strCaps);
    }
    {
        uint32_t tailLen = stringLength - nextSourcePosition;
        if (n + tailLen > capN) {
            capN = (n + tailLen) * 2 + 64;
            out = realloc(out, capN * sizeof(uint16_t));
            if (!out) m_fatal("out of memory");
        }
        memcpy(out + n, s->units + nextSourcePosition,
               (size_t)tailLen * sizeof(uint16_t));
        n += tailLen;
    }
    {
        MString* res = m_string_units(out, (uint32_t)n);
        free(out);
        free(ixList);
        return m_ptr_value(res);
    }
}

MValue native_replace(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)argc;
    /* spec: GetMethod(searchValue, @@replace) first — the object-matcher
     * protocol (invocation rows) */
    MValue thisv_str0 = m_this_string_value(vm, thisv, "replace");
    if (argc > 0) {
        MValue matcher = sym_matcher(vm, args[0], "replace", "replace");
        if (matcher != M_UNDEFINED) {
            MValue rv = argc > 1 ? args[1] : M_UNDEFINED;
            MValue argv[2] = { thisv_str0, rv };
            return m_call_value(vm, matcher, args[0], argv, 2);
        }
    }
    /** regex branch: the face-shaped object drives (@@replace semantics) */
    if (m_is_obj(args[0])) {
        MObject* o = m_as_obj(args[0]);
        MValue sv = is_regexp_face(m_obj_value(o))
            ? m_ptr_value(face_rx_source(o))
            : m_object_get(o, m_ptr_value(m_string_ascii("source")));
        if (m_is_string(sv)) {
            MString* s = m_as_string(str_this(vm, thisv, "replace"));
            unsigned rflags = face_rx_word_of(m_obj_value(o));
            MValue replacer = argc > 1 ? args[1] : M_UNDEFINED;
            return re_exec_replace(vm, s, m_obj_value(o), rflags, replacer);
        }
    }
    /** literal-needle branch: compare in the unit world; the fn's
     * offset argument reports unit positions per spec */
    MString* s = m_as_string(str_this(vm, thisv, "replace"));
    /* (fuzz cfg class): the non-regex needle is a literal
     * substring after ToString — the spec's replace fallback searches
     * for "undefined"/"5"/"[object Object]" verbatim (node:
     * "a5b".replace(5, "x") is "axb" — ToString(needle) then a literal
     * substring search) */
    MString* nd = m_as_string(scalar_to_string_arg(vm, args[0]));
    /* spec: ToString(replaceValue) runs before the search, even when no
     * match exists (the substitution evaluation-order rows demand the
     * side effect exactly once, before any scanning) */
    MString* repEager = NULL;
    if (!m_is_fn(args[1]))
        repEager = m_as_string(scalar_to_string_arg(vm, args[1]));
    if (nd->len > s->len) return m_ptr_value(s);
    for (uint32_t i = 0; i + nd->len <= s->len; i++) {
        if (memcmp(s->units + i, nd->units, (size_t)nd->len * sizeof(uint16_t)) == 0) {
            MValue fnres = M_UNDEFINED;
            MString* repS = NULL;
            if (m_is_fn(args[1])) {
                MValue cargs[3] = {m_ptr_value(nd), m_number_value((double)i), m_ptr_value(s)};
                fnres = m_call_value(vm, args[1], M_UNDEFINED, cargs, 3);
                repS = m_as_string(scalar_to_string_arg(vm, fnres));
            } else {
                repS = repEager; /* evaluated once, above — side effects already ran */
                /* GetSubstitution runs for literal needles too
                 * (node: "abc".replace("b", "X$&Y") is "aXbYc") — the
                 * `$$`/`$&`/`` $` ``/`$'` family over the needleless
                 * match; with no captures $N stays literal (V8's law) */
                uint32_t tailAt0 = i + nd->len;
                uint32_t tailN0 = s->len - tailAt0;
                uint32_t dcap = (repS->len / 2 + 1) *
                                (s->len + nd->len + 1);
                uint16_t* db = malloc(dcap * sizeof(uint16_t));
                if (!db) m_fatal("out of memory");
                uint32_t dn = 0;
                for (uint32_t ri = 0; ri < repS->len; ri++) {
                    uint16_t c = repS->units[ri];
                    if (c != '$' || ri + 1 >= repS->len) { db[dn++] = c; continue; }
                    uint16_t d2 = repS->units[ri + 1];
                    if (d2 == '$') { db[dn++] = '$'; ri++; }
                    else if (d2 == '&') { memcpy(db + dn, nd->units, (size_t)nd->len * 2); dn += nd->len; ri++; }
                    else if (d2 == '`') { memcpy(db + dn, s->units, (size_t)i * 2); dn += i; ri++; }
                    else if (d2 == '\'') { memcpy(db + dn, s->units + tailAt0, (size_t)tailN0 * 2); dn += tailN0; ri++; }
                    else { db[dn++] = c; } /* bare '$': the next unit rides */
                }
                repS = m_string_units(db, dn);
                free(db);
            }
            uint32_t tailAt = i + nd->len;
            uint32_t tailN = s->len - tailAt;
            MString* res = gc_alloc(GC_STRING,
                sizeof(MString) + (size_t)(i + repS->len + tailN) * sizeof(uint16_t));
            res->hash = 0;
            res->len = i + repS->len + tailN;
            memcpy(res->units, s->units, (size_t)i * sizeof(uint16_t));
            memcpy(res->units + i, repS->units, (size_t)repS->len * sizeof(uint16_t));
            memcpy(res->units + i + repS->len, s->units + tailAt, (size_t)tailN * sizeof(uint16_t));
            return m_ptr_value(res);
        }
    }
    return m_ptr_value(s);
}

MValue native_str_at(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* s = m_as_string(str_this(vm, thisv, "at"));
    if (argc == 0) return M_UNDEFINED;
    double d = m_to_number_value(vm, args[0]);
    d = isnan(d) ? 0 : trunc(d);
    if (d < 0) d += (double)s->len;
    if (d < 0 || d >= (double)s->len) return M_UNDEFINED;
    return m_ptr_value(m_string_units(s->units + (uint32_t)d, 1));
}

/* String.prototype.match — non-global RegExp only; returns a plain Array
 * ([full, ...captures]) or null. `.index`/`.input` are not present in the
 * Mikro profile (documented deviation) — positional access is what the bundled
 * code needs. The pattern comes from a RegExp literal: source/flags props
 * are read back out of the object. */
static MValue re_exec_match(VM* vm, MString* s, MValue rx,
                            MString* source, unsigned mflags);
MValue native_string_match(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /** : node's @@match coercion — a true face drives; undefined
     * mints the empty pattern (match → [""] at 0); everything else
     * stringifies into a pattern (ToString(null)="null", objects
     * "[object Object]"; with-character coercion rows probe-true:
     * "55x".match(55) is ["55"], "ab".search({}) finds the class at 1). */
    MValue thisv_str0 = m_this_string_value(vm, thisv, "match");
    /* spec: GetMethod(regexp, @@match) first — the object-matcher
     * protocol (invocation rows), then RegExpCreate for the rest */
    if (argc > 0) {
        MValue matcher = sym_matcher(vm, args[0], "match", "match");
        if (matcher != M_UNDEFINED)
            return m_call_value(vm, matcher, args[0], &thisv_str0, 1);
    }
    MString* srcV_string; unsigned mflags;
    MObject* reObj = NULL;
    if (argc > 0 && m_is_obj(args[0])) {
        MObject* o = m_as_obj(args[0]);
        MValue sv = is_regexp_face(m_obj_value(o))
            ? m_ptr_value(face_rx_source(o))
            : m_object_get(o, m_ptr_value(m_string_ascii("source")));
        if (m_is_string(sv)) {
            reObj = o;
            srcV_string = m_as_string(sv);
            mflags = face_rx_word_of(m_obj_value(o));
        } else {
            srcV_string = m_as_string(scalar_to_string_arg(vm, args[0]));
            mflags = 0;
        }
    } else if (argc == 0 || args[0] == M_UNDEFINED) {
        srcV_string = m_string_new("", 0);
        mflags = 0;
    } else {
        srcV_string = m_as_string(scalar_to_string_arg(vm, args[0]));
        mflags = 0;
    }
    MString* source = srcV_string;
    MString* s = m_as_string(m_this_string_value(vm, thisv, "match"));
    /* spec step 6-7: rx = RegExpCreate(regexp, undefined) (a fresh face
     * with the source/flags computed above); Invoke(rx, @@match, «S»)
     * — the @@match read on the minted rx resolves through the
     * prototype chain, so a patched RegExp.prototype[Symbol.match]
     * wins (the invocation rows); otherwise the intrinsic runs */
    MValue rxv = reObj ? m_obj_value(reObj)
                       : m_obj_value(m_regexp_face_new(vm, NULL,
                                                        source, mflags));
    {
        MValue matcher = sym_matcher(vm, rxv, "match", "match");
        if (matcher != M_UNDEFINED) {
            MValue sArg = m_ptr_value(s);
            return m_call_value(vm, matcher, rxv, &sArg, 1);
        }
    }
    return re_exec_match(vm, s, rxv, source, mflags);
}

/* — the RegExp-prototype @@match arm shared by String.prototype.match
 * and RegExp.prototype[@@match] — */
static MValue re_exec_match(VM* vm, MString* s, MValue rx,
                            MString* source, unsigned mflags) {
    if (!m_is_obj(rx) && !m_is_fn(rx)) {
        /* a bare string pattern — synthesize a face so the honor can run */
        rx = m_obj_value(m_regexp_face_new(vm, NULL, source, mflags));
    }
    /* the spec Get-decisions: the g-loop vs single try comes from the
     * flags string (ToString(? Get("flags")) — shadows fire); the
     * fullUnicode AdvanceStringIndex width reads Get("unicode")
     * ToBoolean — same law. The internal word drives only the compile
     * and the sticky anchor (the OriginalFlags law — builtin-infer-
     * unicode's proscription) */
    MString* mflagsStr = regexp_flags_string(vm, rx);
    int global = flags_contains(mflagsStr, 'g');
    if (!global)
        return regexp_exec_honor(vm, rx, s, NULL);
    /* global: fullUnicode first, then lastIndex resets, then the g-loop —
     * spec @@match step order */
    int unicodeGet = re_get_bool(vm, rx, "unicode");
    re_setlastindex_v(vm, rx, 0);
    MArray* r = m_array_new();
    uint32_t matchCount = 0;
    for (;;) {
        MValue result = regexp_exec_honor(vm, rx, s, NULL);
        if (result == M_NULL) {
            if (matchCount == 0) return M_NULL;
            return m_arr_value(r);
        }
        MValue mv = m_vm_get_prop(vm, result, "0");
        MString* ms = m_as_string(m_vm_to_string(vm, mv));
        m_array_set(r, matchCount, m_ptr_value(ms));
        matchCount++;
        if (ms->len == 0) {
            double li = re_lastindex(vm, rx);
            double unext = li >= (double)s->len
                ? li + 1.0 /* spec AdvanceStringIndex's ToLength(index+1) */
                : (double)cp_advance(s, (uint32_t)li, unicodeGet);
            re_setlastindex_v(vm, rx, unext);
        }
    }
}

/* — RegExp: the runtime constructor (`new RegExp(source, flags)`). The
 * object is shape-identical to a literal-created one (source/flags string
 * props, RegExp methods proto), so every existing consumer works — the
 * pattern is validated eagerly, per spec */
MObject* shared_regexp_proto(VM* vm) {
    /* the shared RegExp methods proto (see vm.c OP_NEW_REGEXP): the
     * brand a real regex carries — the only object whose source/flags
     * copy on re-wrap. vm may be null: a probe for the cached value
     * only (the GC root enumerator) */
    static MObject* proto = NULL; /* leaked at boot by design */
    if (!proto) {
        if (!vm) return NULL;
        int gi = host_global_index("RegExp");
        MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(gv)) {
            FnProp* fp = fnprops_find(m_as_fn(gv));
            if (fp) proto = fp->proto;
        }
    }
    return proto;
}

int is_regexp_obj(VM* vm, MObject* o) {
    MObject* brand = shared_regexp_proto(vm);
    if (!brand) return 0;
    for (MObject* p = o->proto; p; p = p->proto)
        if (p == brand) return 1;
    return 0;
}

/* The spec's Set(rx, "lastIndex", v, Throw=true) — the VM's Set path is
 * OrdinarySet (own-data read-only throws, own/inherited accessors fire
 * against the right receiver, extensibility checked). */
static void regexp_set_lastindex(VM* vm, MObject* reObj, double units) {
    re_setlastindex_v(vm, m_obj_value(reObj), units);
}

/* The fullUnicode advance: one code point when the face's unicode
 * reads truthy (spec AdvanceStringIndex), one unit otherwise. Returns
 * the unit offset past the code point at `u`. */
static uint32_t cp_advance(MString* s, uint32_t u, int unicodeGet) {
    uint32_t next = u + 1;
    if (unicodeGet && u < s->len) {
        uint16_t hi = s->units[u];
        if (hi >= 0xD800 && hi <= 0xDBFF && u + 1 < s->len) {
            uint16_t lo = s->units[u + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) next = u + 2;
        }
    }
    return next;
}

/* the shared face planter — the ctor and OP_NEW_REGEXP's
 * literal arm both land here, so every regexp face carries the whole
 * surface: source, the sorted flags string (spec order dgimsy), the
 * five booleans, hasIndices (always false — the d flag stays out-of-profile
 * out with the result-array props tier), and the writable lastIndex
 * (exec/test drive it when global or sticky; the corpus pins
 * the law) */
MObject* m_regexp_face_new(VM* vm, MObject* o, MString* source,
                           unsigned flags) {
    if (!o) o = m_object_new();
    if (!o->proto) {
        int gi = host_global_index("RegExp");
        MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(gv)) {
            FnProp* fp = fnprops_find(m_as_fn(gv));
            if (fp && fp->proto) o->proto = fp->proto;
        }
    }
    m_object_set(o, m_ptr_value(m_string_ascii("lastIndex")),
                 m_number_value(0));
    /* the [[RegExpMatcher]] brand — RequireInternalSlot for the honor's
     * builtin path (a proto-replaced face still has it) */
    m_object_set(o, m_regexp_face_brand_key(), M_TRUE);
    /* the flags word + source live in hidden slots — node's
     * faces carry the own plant nothing; source/flags/the five booleans
     * + hasIndices are non-writable, configurable prototype accessors.
     * The engine's internal readers use the hidden word; the spec's
     * Get reads fire the accessors (user shadows honored). lastIndex is
     * the one own prop — writable, non-enum, non-configurable */
    m_object_set(o, m_regexp_face_word_key(), m_number_value((double)flags));
    m_object_set(o, m_regexp_face_source_key(), m_ptr_value(source));
    m_object_set_attrs(o, m_ptr_value(m_string_ascii("lastIndex")),
                      MP_WRITABLE);
    return o;
}

/* String.prototype.search — (the fuzz coercion class): the
 * @@search law is save-lastIndex, zero it for the single try, restore
 * (node probe: /b/g preset to 1 searches, ends at 1; sticky /b/y
 * preset to 1 answers -1 — the zeroed exec at 0 missed — and restores).
 * The coerce family matches @@match: undefined → the empty pattern,
 * everything non-face ToString's into one */
static MValue re_exec_search(VM* vm, MString* s, MValue rx,
                             MString* source, unsigned flags);
MValue native_str_search(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /**/
    MString* s = m_as_string(str_this(vm, thisv, "search"));
    /* spec: GetMethod(searchValue, @@search) first — the object-matcher
     * protocol (invocation rows) */
    MValue thisv_str0 = m_ptr_value(s);
    if (argc > 0) {
        MValue matcher = sym_matcher(vm, args[0], "search", "search");
        if (matcher != M_UNDEFINED)
            return m_call_value(vm, matcher, args[0], &thisv_str0, 1);
    }
    MString* source;
    unsigned flags;
    MObject* reObj = NULL;
    if (argc > 0 && m_is_obj(args[0])) {
        MObject* o = m_as_obj(args[0]);
        MValue sv = is_regexp_face(m_obj_value(o))
            ? m_ptr_value(face_rx_source(o))
            : m_object_get(o, m_ptr_value(m_string_ascii("source")));
        if (m_is_string(sv)) {
            reObj = o;
            source = m_as_string(sv);
            flags = face_rx_word_of(m_obj_value(o));
        } else {
            source = m_as_string(scalar_to_string_arg(vm, args[0]));
            flags = 0;
        }
    } else if (argc == 0 || args[0] == M_UNDEFINED) {
        source = m_string_new("", 0);
        flags = 0;
    } else {
        source = m_as_string(scalar_to_string_arg(vm, args[0]));
        flags = 0;
    }
    MValue rxv = reObj ? m_obj_value(reObj)
                       : m_obj_value(m_regexp_face_new(vm, NULL,
                                                        source, flags));
    {
        MValue matcher = sym_matcher(vm, rxv, "search", "search");
        if (matcher != M_UNDEFINED) {
            MValue sArg = m_ptr_value(s);
            return m_call_value(vm, matcher, rxv, &sArg, 1);
        }
    }
    return re_exec_search(vm, s, rxv, source, flags);
}

/* String.prototype.matchAll — spec: GetMethod(searchValue, @@matchAll)
 * first (the object-matcher protocol); else, if the argument is a RegExp
 * without the g flag, TypeError; else Construct(%RegExp%, «arg, "g" »)
 * and invoke its @@matchAll. */
MValue native_string_match_all(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MString* s = m_as_string(str_this(vm, thisv, "matchAll"));
    MValue strV = m_ptr_value(s);
    MValue searchRegexp = argc > 0 ? args[0] : M_UNDEFINED;
    if (argc > 0) {
        /* spec String.prototype.matchAll: IsRegExp first (Gets
         * @@match), then Get("flags") + RequireObjectCoercible + the
         * g-substring check — all before GetMethod(@@matchAll) */
        if (searchRegexp != M_UNDEFINED && searchRegexp != M_NULL &&
            is_regexp_value(vm, searchRegexp)) {
            MValue flagsV = m_vm_get_prop(vm, searchRegexp, "flags");
            if (flagsV == M_UNDEFINED || flagsV == M_NULL)
                m_throw_named(vm, "TypeError",
                              "String.prototype.matchAll called with a non-coercible flags property");
            MString* f = m_as_string(m_vm_to_string(vm, flagsV));
            if (!flags_contains(f, 'g'))
                m_throw_named(vm, "TypeError",
                              "String.prototype.matchAll called with a non-global RegExp argument");
        }
        MValue m = sym_matcher(vm, searchRegexp, "matchAll", "matchAll");
        if (m != M_UNDEFINED)
            return m_call_value(vm, m, searchRegexp, &strV, 1);
    }
    int gi = host_global_index("RegExp");
    if (gi < 0)
        m_fatal("internal: the RegExp global is unregistered");
    MValue gv = m_vm_global_at(vm, gi);
    MValue rargv[2] = { searchRegexp, m_ptr_value(m_string_ascii("g")) };
    int threw = 0;
    MValue rx2 = m_construct_absorbing(vm, gv, rargv, 2, &threw);
    if (threw) m_throw(vm, rx2);
    MValue m = sym_matcher(vm, rx2, "matchAll", "matchAll");
    if (m == M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "RegExp.prototype[Symbol.matchAll] is not callable");
    return m_call_value(vm, m, rx2, &strV, 1);
}

/* — the RegExp-prototype @@search arm shared by String.prototype.search
 * and RegExp.prototype[@@search] — */
static MValue re_exec_search(VM* vm, MString* s, MValue rx,
                             MString* source, unsigned flags) {
    if (!m_is_obj(rx) && !m_is_fn(rx))
        rx = m_obj_value(m_regexp_face_new(vm, NULL, source, flags));
    MValue objV = rx;
    /* spec @@search: Save lastIndex (spec Get) and zero it for one
     * attempt; restore afterwards when anything moved */
    MValue prevLI = m_vm_get_prop(vm, objV, "lastIndex");
    if (!same_value_kind(prevLI, m_number_value(0)))
        m_vm_set_prop(vm, objV, "lastIndex", m_number_value(0));
    double ixOut = -1;
    MValue result = regexp_exec_honor(vm, objV, s, &ixOut);
    MValue curLI = m_vm_get_prop(vm, objV, "lastIndex");
    if (!same_value_kind(curLI, prevLI))
        m_vm_set_prop(vm, objV, "lastIndex", prevLI);
    if (result == M_NULL) return m_number_value(-1);
    if (ixOut >= 0) return m_number_value(ixOut);
    /* the honor path: return ToNumber(? Get(result, "index")) — no
     * clamping; a custom exec may report any index */
    double pRaw = m_to_number_value(vm, m_vm_get_prop(vm, result, "index"));
    if (isnan(pRaw)) pRaw = 0;
    return m_number_value(pRaw);
}

/* the flags-string scratch ring: the refusal texts are formatted from
 * borrowed 512-byte slots (m_throw_named's own cap, so the throw
 * truncates exactly where the formatter would), and nothing frees
 * mid-throw — the same scratch law modules.c's data ring uses. The
 * ring keys on the last 8 constructors. */
#define FLAG_SCRATCH_MAX 8
static char sFlagScratch[FLAG_SCRATCH_MAX][512];
static unsigned sFlagScratchIdx;

/* the flags-string parse shared by the ctor's two legs (explicit flags
 * arg and the pattern's own Get("flags")): validation + SyntaxError law */
static unsigned regexp_parse_flags(VM* vm, MString* f) {
    unsigned flags = 0;
    char* fv = sFlagScratch[sFlagScratchIdx++ & (FLAG_SCRATCH_MAX - 1)];
    {
        char* full = m_str_utf8dup(f);
        size_t n = strlen(full);
        if (n >= sizeof sFlagScratch[0]) n = sizeof sFlagScratch[0] - 1;
        memcpy(fv, full, n);
        fv[n] = 0;
        free(full);
    }
    unsigned seen = 0;
    for (uint32_t i = 0; i < f->len; i++) {
        char fc = (char)f->units[i];
        unsigned bit = 0;
        switch (fc) {
            case 'i': flags |= RE_F_ICASE; bit = 1u; break;
            case 'g': flags |= RE_F_GLOBAL; bit = 2u; break;
            case 'm': flags |= RE_F_MULTILINE; bit = 4u; break;
            case 's': flags |= RE_F_DOTALL; bit = 8u; break;
            case 'y': flags |= RE_F_STICKY; bit = 16u; break;
            case 'u': flags |= RE_F_UNICODE; bit = 32u; break;
            default:
                if (strchr("dv", fc)) {
                    /* a flag V8 accepts but the slice does not: the
                     * loud deviation text (out-of-profile, named).
                     * d: hasIndices needs the result-array props
                     * tier. v: the unicodeSets tier. */
                    m_throw_named(vm, "SyntaxError",
                                  "RegExp: flag '%c' is not supported",
                                  (int)fc);
                }
                /* a flag both worlds reject: V8's byte-exact text */
                m_throw_named(vm, "SyntaxError",
                              "Invalid flags supplied to RegExp "
                              "constructor '%s'",
                              fv);
        }
        if (seen & bit) {
            /* a duplicate flag: V8's byte-exact text */
            m_throw_named(vm, "SyntaxError",
                          "Invalid flags supplied to RegExp "
                          "constructor '%s'",
                          fv);
        }
        seen |= bit;
    }
    return flags;
}
static int fn_value_same(MValue a, MValue b) {
    return m_is_fn(a) && m_is_fn(b) && m_as_fn(a) == m_as_fn(b);
}
MValue native_regexp_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MString* sourceStr = NULL;
    unsigned copiedFlags = 0;
    int gotCopyFlags = 0;
    MString* presetFlags = NULL;
    /* the spec identity law (node-probed): RegExp(R) — NewTarget
     * undefined, pattern a RegExp, flags undefined, and
     * SameValue(Get(R, "constructor"), %RegExp%) — returns R itself.
     * Get fires (an accessor-shadowed constructor re-mints); abrupts
     * propagate; a flags argument of any kind breaks identity. */
    if (!m_vm_native_construct(vm) && argc > 0 && args[0] != M_UNDEFINED &&
        (argc < 2 || args[1] == M_UNDEFINED) &&
        is_regexp_value(vm, args[0])) {
        MValue ctorv = m_vm_get_prop(vm, args[0], "constructor");
        int gi = host_global_index("RegExp");
        MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (fn_value_same(gv, ctorv))
            return args[0];
    }
    if (argc > 0 && args[0] != M_UNDEFINED) {
        MValue a0 = args[0];
        if (m_is_string(a0)) {
            sourceStr = m_as_string(a0);
        } else if (m_is_obj(a0) && is_regexp_face(a0)) {
            /* a real regex re-wraps: source and flags copy from the
             * hidden internal slots (never the shadowable plants) */
            MObject* fo = m_as_obj(a0);
            sourceStr = face_rx_source(fo);
            copiedFlags = face_rx_word(fo);
            gotCopyFlags = 1;
        } else if (is_regexp_value(vm, a0)) {
            /* patternIsRegExp true, not a face — spec leg: source and
             * flags come from Get (accessors fire); an undefined Get
             * result is the spec's absent case (source → (?:), flags →
             * the empty string), not a "undefined" string */
            MValue sv = m_vm_get_prop(vm, a0, "source");
            sourceStr = sv == M_UNDEFINED
                ? m_string_new("(?:)", 4)
                : m_as_string(m_vm_to_string(vm, sv));
            if (argc < 2 || args[1] == M_UNDEFINED) {
                MValue fv = m_vm_get_prop(vm, a0, "flags");
                presetFlags = fv == M_UNDEFINED
                    ? m_string_new("", 0)
                    : m_as_string(m_vm_to_string(vm, fv));
            }
        } else {
            /* spec (V8 truth): every other value converts with the full
             * ToString law — new RegExp(5) -> "5", new RegExp({}) ->
             * "[object Object]" (or the user's toString), true -> "true" —
             * an object with a toString fires it; a Symbol throws the
             * spec's TypeError */
            sourceStr = m_as_string(m_vm_to_string(vm, a0));
        }
    } else {
        sourceStr = m_string_new("(?:)", 4);
    }
    /* spec (V8 truth): an empty source text is stored (?:) — the ctor
     * arm missed it (the toString row exposed it) */
    if (sourceStr->len == 0) sourceStr = m_string_new("(?:)", 4);
    unsigned flags = copiedFlags;
    if (presetFlags) {
        flags = regexp_parse_flags(vm, presetFlags);
    } else if (argc > 1 && args[1] != M_UNDEFINED) {
        /* spec ToString(flags) — the full coercion (sputnik rows: flags
         * an object with valueOf('mig') answers 'mig'; a Symbol throws) */
        MString* f = m_as_string(m_vm_to_string(vm, args[1]));
        flags = regexp_parse_flags(vm, f);
    } else if (!gotCopyFlags) {
        flags = 0;
    }
    size_t errAt = 0;
    char* srcv = m_str_utf8dup(sourceStr); /* the pattern's wire form */
    const char* verr = mre_validate(srcv, strlen(srcv), flags, &errAt);
    free(srcv);
    if (verr)
        m_throw_named(vm, "SyntaxError", "invalid regular expression: %s", verr);
    /* construct mode (`new`): OP_NEW created the instance and wired the
     * RegExp methods proto; the planter plants the whole surface (the
     * sorted flags string, the booleans, lastIndex) and procures the
     * proto for plain-call mode itself — `RegExp("0").exec("1")` and
     * `new RegExp("0")` resolve identically */
    MObject* o = m_is_obj(thisv) ? m_as_obj(thisv) : NULL;
    o = m_regexp_face_new(vm, o, sourceStr, flags);
    return m_obj_value(o);
}

/* — RegExp methods (proto of every RegExp instance) — */

/* — RegExp.prototype[Symbol.match/search/replace/split] —
 * spec 21.2.5.2/21.2.5.8/21.2.5.10/21.2.5.12 with this = the face.
 * mikro's match/replace arms carry a documented model exception — the
 * match array cannot hold .index/.input (named props on an MArray are
 * not representable) — everything else is spec-shaped. */
static unsigned regexp_parts(VM* vm, MValue thisv, MString** sourceOut);
static MValue native_reg_match(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec 22.2.5.6 (the @@match law): rx = this — non-Object throws;
     * S = ToString(string) first (full protocol; valueOf and abrupts
     * propagate); flags = ToString(? Get(rx, "flags")); the g decision
     * comes from the string; the non-g path returns RegExpExec raw. */
    if (!m_is_obj(thisv) && !m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "RegExp.prototype[Symbol.match] called on a non-object");
    MString* s = m_as_string(m_vm_to_string(vm,
        argc > 0 ? args[0] : M_UNDEFINED));
    return re_exec_match(vm, s, thisv, NULL, 0);
}

static MValue native_reg_search(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec 22.2.5.9 (the @@search law): rx = this — non-Object throws;
     * S = ToString(string); save lastIndex; zero it; RegExpExec;
     * restore. */
    if (!m_is_obj(thisv) && !m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "RegExp.prototype[Symbol.search] called on a non-object");
    MString* s = m_as_string(m_vm_to_string(vm,
        argc > 0 ? args[0] : M_UNDEFINED));
    return re_exec_search(vm, s, thisv, NULL, 0);
}

static MValue native_reg_replace(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec 22.2.5.10 (the @@replace law): rx = this — non-Object
     * throws; S = ToString(string); replacer coerced ToString (when not
     * a function); flags = ToString(? Get(rx, "flags")); global drives
     * the reset + g-loop; the exec honor and the Get(result, "0")
     * coercion follow. */
    if (!m_is_obj(thisv) && !m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "RegExp.prototype[Symbol.replace] called on a non-object");
    MString* s = m_as_string(m_vm_to_string(vm,
        argc > 0 ? args[0] : M_UNDEFINED));
    MValue replacer = argc > 1 ? args[1] : M_UNDEFINED;
    return re_exec_replace(vm, s, thisv, 0, replacer);
}

static MValue native_reg_split(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec step order (ES2024 §22.2.6.11): this must be an Object;
     * S = ToString(string); lim = ToUint32(limit); the lim == 0 bail
     * fires before SpeciesConstructor; the splitter species-mint runs
     * after (in re_exec_split); every receiver kind rides the same
     * path (faces and fake splitters alike). */
    if (!m_is_obj(thisv) && !m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "RegExp.prototype[Symbol.split] called on a non-object");
    MString* s = m_as_string(m_vm_to_string(vm,
        argc > 0 ? args[0] : M_UNDEFINED));
    uint32_t limit = 4294967295u;
    if (argc > 1 && args[1] != M_UNDEFINED)
        limit = m_to_uint32_wrap(vm, args[1]);
    return m_arr_value(re_exec_split(vm, s, thisv, 0, limit));
}

/* RegExp.prototype [ @@matchAll ] (string) — spec 22.2.6.9 (ES2024+):
 * build the species-minted matcher, Set its lastIndex from the face
 * (spec Set — throwing), then hand out a RegExp String Iterator. The
 * global/fullUnicode decisions read the flags string (ToString of the
 * Get — the @@matchAll era law, unlike @@match/@@replace's ToBoolean
 * Get). Species steps per SpeciesConstructor. */
static MValue native_reg_match_all(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (!m_is_obj(thisv) && !m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "RegExp.prototype[Symbol.matchAll] called on a non-object");
    MValue rx = thisv;
    MString* s = m_as_string(scalar_to_string_arg(vm,
        argc > 0 ? args[0] : M_UNDEFINED));
    MValue speciesCtor = species_constructor(vm, rx, "RegExp");
    MString* flags = regexp_flags_string(vm, rx);
    MValue sargv[2] = { rx, m_ptr_value(flags) };
    int threw = 0;
    MValue matcher = m_construct_absorbing(vm, speciesCtor, sargv, 2, &threw);
    if (threw) m_throw(vm, matcher);
    MValue lv = m_vm_get_prop(vm, rx, "lastIndex");
    double li = re_to_length_d(m_to_number_value(vm, lv));
    m_vm_set_prop(vm, matcher, "lastIndex", m_number_value(li));
    int global = flags_contains(flags, 'g');
    int unicode = flags_contains(flags, 'u');
    return regexp_string_iter_mint(vm, matcher, s, global, unicode);
}

static const MNativeEntry kRegExpSymbolMethodNatives[] = {
    {"@@match", native_reg_match},
    {"@@search", native_reg_search},
    {"@@replace", native_reg_replace},
    {"@@split", native_reg_split},
    {"@@matchAll", native_reg_match_all},
};
const MNativeEntry* m_regexp_symbol_method_natives(uint32_t* count) {
    *count = sizeof kRegExpSymbolMethodNatives / sizeof kRegExpSymbolMethodNatives[0];
    return kRegExpSymbolMethodNatives;
}

/* the parts are the source and the flag word */
static unsigned regexp_parts(VM* vm, MValue thisv, MString** sourceOut) {
    (void)vm;
    if (!m_is_obj(thisv) || !is_regexp_face(thisv))
        m_throw_named(vm, "TypeError",
                      "RegExp method called on incompatible receiver");
    MObject* reObj = m_as_obj(thisv);
    *sourceOut = face_rx_source(reObj);
    return face_rx_word(reObj);
}

/* — the RegExp Get-protocols —
 * ToLength(? Get(rx, "lastIndex")) for arbitrary receivers. The Get
 * fires (accessors included); the coercion runs the full ToNumber
 * law (valueOf fires exactly once; its throw propagates). NaN and
 * ±0 become 0; the result is truncated toward zero and clamped to
 * [0, 2^53-1] — spec ToLength. */
static double re_lastindex(VM* vm, MValue rx) {
    return re_to_length_d(
        m_to_number_value(vm, m_vm_get_prop(vm, rx, "lastIndex")));
}
/* ToBoolean(? Get(rx, name)) — propagates abrupts */
static int re_get_bool(VM* vm, MValue rx, const char* name) {
    return m_truthy(m_vm_get_prop(vm, rx, name));
}
/* Ordinary Set(rx, "lastIndex", v, Throw=true) — the VM's Set path is
 * the OrdinarySet law (own-data read-only throws, own/inherited
 * accessors fire against the right receiver, extensible checked). */
static void re_setlastindex_v(VM* vm, MValue rx, double units) {
    m_vm_set_prop(vm, rx, "lastIndex", m_number_value(units));
}
/* — the exec core both natives share: the lastIndex law. global
 * and sticky consult the receiver's lastIndex through Get + ToLength
 * (always read — spec RegExpBuiltinExec step 4; the plain /./ row pins
 * the single Get) and write it back on every g/y outcome: a hit stores
 * the whole-match end (units), a miss resets to 0. Plain regexes write
 * nothing. */
static int regexp_exec_core(VM* vm, MValue thisv, MRe* re,
                            WireSubject* w, MString* subj, size_t* cap,
                            uint32_t ngr, unsigned flags) {
    MObject* reObj = m_as_obj(thisv);
    int drives = (flags & (RE_F_GLOBAL | RE_F_STICKY)) != 0;
    size_t from = 0;
    {
        int unicodeGet = (flags & RE_F_UNICODE) != 0; /* the internal word */
        double d = re_lastindex(vm, m_obj_value(reObj));
        if (drives && d > (double)subj->len) {
            /* spec RegExpBuiltinExec step 10a: lastIndex > length —
             * reset to +0 (Set) and return null; no attempt is made.
             * `cap` belongs to the caller (freed on the miss path). */
            regexp_set_lastindex(vm, reObj, 0);
            return 0;
        }
        if (drives && d > 0 && d < 4.0e9 &&
            d == (double)(uint32_t)d) {
            uint32_t want = (uint32_t)d;
            from = from_lastindex_units(w, subj, want, unicodeGet);
        }
    }
    int hit;
    if (flags & RE_F_STICKY)
        hit = mre_exec_at(re, w->utf8, w->n, from, cap, 2 * (ngr + 1));
    else if (flags & RE_F_GLOBAL)
        hit = mre_exec_from(re, w->utf8, w->n, from, cap, 2 * (ngr + 1));
    else
        hit = mre_exec(re, w->utf8, w->n, cap, 2 * (ngr + 1));
    /* the recursion budget was exceeded (deep stateful repeats): a
     * catchable RangeError, never a stack smash */
    if (hit < 0)
        m_throw_named(vm, "RangeError", "pattern too complex (profile bound)");
    if (drives) {
        regexp_set_lastindex(vm, reObj,
                             hit ? (double)w->toUnits[cap[1]] : 0);
    }
    return hit;
}

static MValue native_regexp_test(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec: S = ToString(string) — a missing argument coerces
     * undefined → "undefined" (full protocol; valueOf and abrupts
     * propagate, like exec) */
    MString* subj = m_as_string(scalar_to_string_arg(vm,
        argc >= 1 ? args[0] : M_UNDEFINED));
    MValue result = regexp_exec_honor(vm, thisv, subj, NULL);
    return (result == M_NULL) ? M_FALSE : M_TRUE;
}

/* the builtin path — what the registry's exec entry runs when the face
 * is called without a user exec (honor short-circuits to this). Same
 * wire law as before; ixOut (may be null) receives the unit index of a
 * hit (or -1 on a miss). */
static MValue builtin_regexp_exec(VM* vm, MValue rx, MString* subj,
                                  double* ixOut) {
    MString* source;
    unsigned flags = regexp_parts(vm, rx, &source);
    char* pat = m_string_wtf8(source, NULL);
    MRe* re = mre_compile_flags(pat, strlen(pat), flags);
    free(pat);
    if (!re) m_fatal("internal: bad pattern compiled fine at JS-compile time");
    WireSubject w;
    wire_init(&w, subj);
    uint32_t ngr = mre_ngroups(re);
    size_t* cap = malloc(sizeof(size_t) * 2 * (ngr + 1));
    if (!cap) m_fatal("out of memory");
    int hit = regexp_exec_core(vm, rx, re, &w, subj, cap, ngr, flags);
    if (!hit) {
        free(cap);
        mre_free(re);
        wire_free(&w);
        if (ixOut) *ixOut = -1;
        return M_NULL;
    }
    MArray* r = m_array_new();
    m_array_resize(r, ngr + 1);
    for (uint32_t i = 0; i <= ngr; i++) {
        size_t a = cap[2 * i], b = cap[2 * i + 1];
        if (a == SIZE_MAX) {
            r->items[i] = M_UNDEFINED;
            continue;
        }
        uint32_t ua = w.toUnits[a], ub = w.toUnits[b];
        r->items[i] = m_ptr_value(m_string_units(subj->units + ua, ub - ua));
    }
    /* .index/.input mint as own named records —
     * node-pinned descriptors: {writable:true, enumerable:true,
     * configurable:true} (the spec mints both via CreateDataProperty) */
    {
        double idxD = (double)w.toUnits[cap[0]];
        m_array_named_set(vm, r, m_ptr_value(m_string_new("index", 5)),
                          m_arr_value(r), m_number_value(idxD), 0);
        m_array_named_set(vm, r, m_ptr_value(m_string_new("input", 5)),
                          m_arr_value(r), m_ptr_value(subj), 0);
    }
    if (ixOut) *ixOut = (double)w.toUnits[cap[0]];
    free(cap);
    mre_free(re);
    wire_free(&w);
    return m_arr_value(r);
}

static MValue native_regexp_exec(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    /* spec RegExp.prototype [ @@exec ]: S = ToString(string) — a missing
     * arg coerces undefined → "undefined" (full protocol; valueOf and
     * throws propagate); then the RegExpExec honor (own exec fires). */
    MString* subj = m_as_string(scalar_to_string_arg(vm,
        argc >= 1 ? args[0] : M_UNDEFINED));
    return regexp_exec_honor(vm, thisv, subj, NULL);
}

/* .1 — RegExp.prototype.toString: the spec renders
 * "/source/flags" from the face's own surface (spec read of
 * [[OriginalSource]]/flags, which the planter stores sorted). Mikro
 * faces plant both props, so toString composes them — exactly what
 * node's console render showed all along (inspect path).
 * The receiver check is the house law (spec: incompatible receiver
 * throws a TypeError). */
static MValue native_regexp_toString(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MString* source;
    (void)regexp_parts(vm, thisv, &source);
    MString* flags = regexp_original_flags_string(thisv);
    MString* open = m_string_concat(m_string_ascii("/"), source);
    MString* body = m_string_concat(open, m_string_ascii("/"));
    return m_ptr_value(m_string_concat(body, flags));
}

/* the RegExp.prototype accessor getters — node faces carry the
 * plants on the prototype as accessors, reads spec-Get'd through them.
 * The laws (node-probed, ES2024): a non-Object receiver throws TypeError
 * ("non-RegExp object"; the flags getter says "non-object %s"); a face
 * answers from the hidden slot; the intrinsic RegExp.prototype identity
 * answers the spec fallback (source → "(?:)", flags → "", the booleans →
 * undefined); any other object throws (hasIndices-getter message). The
 * flags getter is the exception — it reads the eight semantic props via
 * Get on any object (user shadows fire, abrupts propagate) and joins
 * d g i m s u v y, node-true. */
MString* regexp_face_flags_join(unsigned word) {
    char buf[8];
    uint32_t n = 0;
    /* spec order dgimsuy — 'd' never set (hasIndices out-of-profile out) */
    if (word & RE_F_GLOBAL) buf[n++] = 'g';
    if (word & RE_F_ICASE) buf[n++] = 'i';
    if (word & RE_F_MULTILINE) buf[n++] = 'm';
    if (word & RE_F_DOTALL) buf[n++] = 's';
    if (word & RE_F_UNICODE) buf[n++] = 'u';
    if (word & RE_F_STICKY) buf[n++] = 'y';
    return m_string_new(buf, n);
}
static int rx_face_receiver_kind(VM* vm, MValue thisv) {
    /* 1 = a face; 2 = the intrinsic RegExp.prototype identity; 0 = throw */
    if (is_regexp_face(thisv)) return 1;
    MObject* p = shared_regexp_proto(vm);
    if (p && m_is_obj(thisv) && m_as_obj(thisv) == p) return 2;
    return 0;
}
static MValue rx_face_need_face(VM* vm, MValue thisv, const char* name) {
    (void)vm; (void)thisv;
    m_throw_named(vm, "TypeError",
                  "RegExp.prototype.%s getter called on non-RegExp object",
                  name);
    return M_UNDEFINED; /* not reached */
}
static MValue native_rx_face_source(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    int kind = rx_face_receiver_kind(vm, thisv);
    if (kind == 0) return rx_face_need_face(vm, thisv, "source");
    if (kind == 2) return m_ptr_value(m_string_ascii("(?:)"));
    return m_ptr_value(face_rx_source(m_as_obj(thisv)));
}
static MValue native_rx_face_flags(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv) && !m_is_fn(thisv))
        m_throw_named(vm, "TypeError",
                      "RegExp.prototype.flags getter called on non-object %s",
                      m_str_utf8dup(m_value_string(thisv)));
    /* the spec joins the eight accessor reads — Get on each (user
     * shadows fire, abrupts propagate), never the internal slot */
    char buf[9]; uint32_t n = 0;
    if (m_truthy(m_vm_get_prop(vm, thisv, "hasIndices"))) buf[n++] = 'd';
    if (m_truthy(m_vm_get_prop(vm, thisv, "global"))) buf[n++] = 'g';
    if (m_truthy(m_vm_get_prop(vm, thisv, "ignoreCase"))) buf[n++] = 'i';
    if (m_truthy(m_vm_get_prop(vm, thisv, "multiline"))) buf[n++] = 'm';
    if (m_truthy(m_vm_get_prop(vm, thisv, "dotAll"))) buf[n++] = 's';
    if (m_truthy(m_vm_get_prop(vm, thisv, "unicode"))) buf[n++] = 'u';
    if (m_truthy(m_vm_get_prop(vm, thisv, "unicodeSets"))) buf[n++] = 'v';
    if (m_truthy(m_vm_get_prop(vm, thisv, "sticky"))) buf[n++] = 'y';
    return m_ptr_value(m_string_new(buf, n));
}
static MValue rx_face_bool(VM* vm, MValue thisv, const char* name, unsigned bit) {
    int kind = rx_face_receiver_kind(vm, thisv);
    if (kind == 0) return rx_face_need_face(vm, thisv, name);
    if (kind == 2) return M_UNDEFINED;
    return (face_rx_word(m_as_obj(thisv)) & bit) ? M_TRUE : M_FALSE;
}
static MValue native_rx_face_global(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return rx_face_bool(vm, thisv, "global", RE_F_GLOBAL);
}
static MValue native_rx_face_ignoreCase(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return rx_face_bool(vm, thisv, "ignoreCase", RE_F_ICASE);
}
static MValue native_rx_face_multiline(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return rx_face_bool(vm, thisv, "multiline", RE_F_MULTILINE);
}
static MValue native_rx_face_dotAll(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return rx_face_bool(vm, thisv, "dotAll", RE_F_DOTALL);
}
static MValue native_rx_face_sticky(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return rx_face_bool(vm, thisv, "sticky", RE_F_STICKY);
}
static MValue native_rx_face_unicode(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    return rx_face_bool(vm, thisv, "unicode", RE_F_UNICODE);
}
static MValue native_rx_face_hasIndices(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    int kind = rx_face_receiver_kind(vm, thisv);
    if (kind == 0) return rx_face_need_face(vm, thisv, "hasIndices");
    if (kind == 2) return M_UNDEFINED;
    return M_FALSE; /* the d flag stays out-of-profile out  */
}

static const MNativeEntry kRegExpFaceGetterNatives[] = {
    {"source", native_rx_face_source},
    {"flags", native_rx_face_flags},
    {"global", native_rx_face_global},
    {"ignoreCase", native_rx_face_ignoreCase},
    {"multiline", native_rx_face_multiline},
    {"dotAll", native_rx_face_dotAll},
    {"sticky", native_rx_face_sticky},
    {"unicode", native_rx_face_unicode},
    {"hasIndices", native_rx_face_hasIndices},
};
const MNativeEntry* m_regexp_face_getter_natives(uint32_t* count) {
    *count = sizeof kRegExpFaceGetterNatives / sizeof kRegExpFaceGetterNatives[0];
    return kRegExpFaceGetterNatives;
}

static const MNativeEntry kRegExpMethodsNatives[] = {
    {"test", native_regexp_test},
    {"exec", native_regexp_exec},
    {"toString", native_regexp_toString},
};
const MNativeEntry* m_regexp_methods_natives(uint32_t* count) {
    *count = sizeof kRegExpMethodsNatives / sizeof kRegExpMethodsNatives[0];
    return kRegExpMethodsNatives;
}

static const MNativeEntry kRegExpCtorNatives[] = {
    {"RegExp", native_regexp_ctor},
};
const MNativeEntry* m_regexp_ctor_natives(uint32_t* count) {
    *count = sizeof kRegExpCtorNatives / sizeof kRegExpCtorNatives[0];
    return kRegExpCtorNatives;
}

/* trim's own ASCII-fold family: leading/trailing whitespace cut with the
 * same char set as trim (documented fold family) */
MValue native_trim_start(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MString* s = m_as_string(str_this(vm, thisv, "trimStart"));
    uint32_t a = 0, b = s->len;
    while (a < b && trim_ws(s->units[a]))
        a++;
    return m_ptr_value(m_string_units(s->units + a, b - a));
}
MValue native_trim_end(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MString* s = m_as_string(str_this(vm, thisv, "trimEnd"));
    uint32_t a = 0, b = s->len;
    while (b > a && trim_ws(s->units[b - 1]))
        b--;
    return m_ptr_value(m_string_units(s->units + a, b - a));
}

/* codePointAt — the code-point view of the UTF-16 store: a leading
 * surrogate with a trailing partner decodes the pair, everything else
 * reports its own unit; out of range yields undefined (spec) */
MValue native_code_point_at(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MString* s = m_as_string(str_this(vm, thisv, "codePointAt"));
    double d = argc > 0 ? m_to_number_value(vm, args[0]) : 0;
    d = isnan(d) ? 0 : trunc(d);
    if (!(d >= 0) || d >= (double)s->len) return M_UNDEFINED;
    uint32_t i = (uint32_t)d;
    uint16_t u = s->units[i];
    if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s->len) {
        uint16_t v = s->units[i + 1];
        if (v >= 0xDC00 && v <= 0xDFFF)
            return m_number_value((double)(0x10000 + ((u - 0xD800) << 10) +
                                             (v - 0xDC00)));
    }
    return m_number_value((double)u);
}

/* replaceAll — the spec law (ES2021 sec-string.prototype.replaceall):
 * 1. RequireObjectCoercible(this)
 * 2. If searchValue is neither undefined nor null:
 * a. IsRegExp — Get(@@match); a present @@match (even null/false)
 * decides truthy; absent → the brand check decides. Abrupt propagates.
 * b. If isRegExp: flags = ? Get("flags"); ToString(flags) must contain 'g'.
 * c. replacer = GetMethod(searchValue, @@replace); non-undefined →
 * Call(replacer, searchValue, « rawThis, replaceValue ») and return.
 * Only then: ToString(this), ToString(searchValue), ToString(replaceValue),
 * and the StringIndexOf scan with the empty-separator interleave and the
 * full $ substitution law per match (no captures in a literal search). */
MValue native_replace_all(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "String.prototype.replaceAll expects a search value");
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
                      "String.prototype.replaceAll called on null or undefined");
    /* 2. the object branch — primitives skip to the literal path
     * (GetV walks ToObject(v) → no @@replace on the boxed protos) */
    if (spec_is_object(args[0])) {
        /* a. IsRegExp */
        MValue mk = sym_boot_symbol(vm, "match");
        MValue m = mk == M_UNDEFINED ? M_UNDEFINED
                                     : get_prop_key(vm, args[0], mk); /* abrupt propagates */
        int isRegExp;
        if (m != M_UNDEFINED) isRegExp = m_truthy(m); /* present decides */
        else                 isRegExp = is_regexp_obj(vm, m_as_obj(args[0])); /* brand */
        /* b. flags arbitration */
        if (isRegExp) {
            MValue fV = get_prop_key(vm, args[0],
                                     m_ptr_value(m_string_ascii("flags")));
            if (fV == M_UNDEFINED || fV == M_NULL)
                m_throw_named(vm, "TypeError",
                              "String.prototype.replaceAll called with a "
                              "non-global RegExp argument"); /* flags missing */
            MValue fS = scalar_to_string_arg(vm, fV); /* ToString — abrupt propagates */
            MString* f = m_as_string(fS);
            if (!flags_contains(f, 'g'))
                m_throw_named(vm, "TypeError",
                              "String.prototype.replaceAll called with a "
                              "non-global RegExp argument");
        }
        /* c. GetMethod(@@replace) — present non-callable → TypeError */
        MValue rk = sym_boot_symbol(vm, "replace");
        MValue replacer = rk == M_UNDEFINED ? M_UNDEFINED
                                            : get_prop_key(vm, args[0], rk); /* abrupt propagates */
        if (replacer != M_UNDEFINED && replacer != M_NULL) {
            if (!m_is_fn(replacer))
                m_throw_named(vm, "TypeError",
                              "String.prototype.replaceAll called with a "
                              "non-callable Symbol.replace property");
            MValue argv[2] = { thisv, argc > 1 ? args[1] : M_UNDEFINED };
            /* Call(replacer, searchValue, « this, replaceValue ») —
             * the raw receiver (the StringObject law) */
            return m_call_value(vm, replacer, args[0], argv, 2);
        }
    }
    MString* s = m_as_string(str_this(vm, thisv, "replaceAll"));
    MString* sep = m_as_string(scalar_to_string_arg(vm, args[0])); /* abrupt propagates */
    MValue replV = argc > 1 ? args[1] : M_UNDEFINED;
    /* spec: ToString(replaceValue) once, before any scanning (side
     * effects fire exactly once); a functional replacer is consulted
     * per match instead */
    MString* repBang = m_is_fn(replV) ? NULL
        : m_as_string(scalar_to_string_arg(vm, replV));
    /* worst case: every unit replaces with the full replacer */
    uint32_t i = 0, o = 0;
    uint16_t* out = malloc(((size_t)s->len + 1) * (size_t)(24) * sizeof(uint16_t) + 64);
    if (!out) m_fatal("out of memory");
    uint32_t capN = (uint32_t)(((size_t)s->len + 1) * 24) + 64;
    while (i < s->len) {
        int isMatch = 0;
        if (sep->len == 0) {
            isMatch = 1;
        } else if (i + sep->len <= s->len &&
                   memcmp(s->units + i, sep->units, (size_t)sep->len * sizeof(uint16_t)) == 0) {
            isMatch = 1;
        }
        if (!isMatch) {
            if (o >= capN) { capN *= 2; out = realloc(out, (size_t)capN * sizeof(uint16_t)); if (!out) m_fatal("out of memory"); }
            out[o++] = s->units[i++];
            continue;
        }
        MString* piece;
        if (m_is_fn(replV)) {
            MValue cargs[3] = { m_ptr_value(sep), m_number_value((double)i), m_ptr_value(s) };
            MValue r = m_call_value(vm, replV, M_UNDEFINED, cargs, 3);
            piece = m_as_string(m_vm_to_string(vm, r)); /* abrupt propagates */
        } else {
            piece = subst_walk(vm, repBang, s, i, sep->len, NULL, 0, M_UNDEFINED, sep);
        }
        if (o + piece->len + (sep->len == 0 ? 1u : 0u) >= capN) {
            capN = (o + piece->len + (sep->len == 0 ? 1u : 0u)) * 2 + 256;
            out = realloc(out, (size_t)capN * sizeof(uint16_t));
            if (!out) m_fatal("out of memory");
        }
        memcpy(out + o, piece->units, (size_t)piece->len * sizeof(uint16_t));
        o += piece->len;
        if (sep->len == 0) {
            /* interleave: the replacer fires before each unit (spec) */
            out[o++] = s->units[i++];
        } else {
            i += sep->len;
        }
    }
    /* empty separator: the replacer fires at the trailing position too */
    if (sep->len == 0) {
        MString* piece;
        if (m_is_fn(replV)) {
            MValue cargs[3] = { m_ptr_value(sep), m_number_value((double)s->len), m_ptr_value(s) };
            MValue r = m_call_value(vm, replV, M_UNDEFINED, cargs, 3);
            piece = m_as_string(m_vm_to_string(vm, r));
        } else {
            piece = subst_walk(vm, repBang, s, s->len, 0, NULL, 0, M_UNDEFINED, sep);
        }
        if (o + piece->len >= capN) {
            capN = (o + piece->len) * 2 + 256;
            out = realloc(out, (size_t)capN * sizeof(uint16_t));
            if (!out) m_fatal("out of memory");
        }
        memcpy(out + o, piece->units, (size_t)piece->len * sizeof(uint16_t));
        o += piece->len;
    }
    MValue res = m_ptr_value(m_string_units(out, o));
    free(out);
    return res;
}

/* the String statics: fromCharCode (ToUint16 per spec), fromCodePoint
 * (RangeError off the BMP-extremes; lone surrogates are legal units) */
MValue native_string_from_char_code(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    (void)thisv;
    uint16_t* units = malloc((size_t)(argc ? argc : 1) * sizeof(uint16_t));
    if (!units) m_fatal("out of memory");
    for (uint32_t i = 0; i < argc; i++) {
        double d = m_to_number_value(vm, args[i]);
        if (isnan(d) || isinf(d)) { units[i] = 0; continue; }
        double m = fmod(trunc(d), 65536.0); /* ToUint16: mod 2^16, sign-fixed */
        if (m < 0) m += 65536.0;
        units[i] = (uint16_t)m;
    }
    MValue r = m_ptr_value(m_string_units(units, argc));
    free(units);
    return r;
}
MValue native_string_from_code_point(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    uint16_t* units = malloc((size_t)(argc ? argc * 2 : 1) * sizeof(uint16_t));
    if (!units) m_fatal("out of memory");
    uint32_t o = 0;
    for (uint32_t i = 0; i < argc; i++) {
        double d = m_to_number_value(vm, args[i]);
        if (isnan(d) || isinf(d) || d != trunc(d) || d < 0 || d > 0x10FFFF) {
            free(units);
            m_throw_named(vm, "RangeError", "Invalid code point %g", d);
        }
        uint32_t cp = (uint32_t)d;
        if (cp > 0xFFFF) {
            cp -= 0x10000;
            units[o++] = (uint16_t)(0xD800 + (cp >> 10));
            units[o++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else {
            units[o++] = (uint16_t)cp;
        }
    }
    MValue r = m_ptr_value(m_string_units(units, o));
    free(units);
    return r;
}


/* the is-a-carrier test for ToObject: anything that is already an
 * object stays, anything else is boxed */
int primitive_object_carrier(MValue v) {
    return m_is_obj(v) || m_is_arr(v) || m_is_fn(v) ||
           m_is_map(v) || m_is_set(v) || m_is_buffer(v) ||
           m_is_arraybuffer(v) || m_is_typedarray(v) ||
           m_is_dataview(v) || m_is_promise(v) ||
           m_is_hash(v) || m_is_cipher(v);
}

