/* obj-structured-clone.c — DOMException + structuredClone + the WHATWG
 * text codecs + btoa/atob, split from object.c (the strata table);
 * the corpus byte-diff pins behavior. Shared cross-stratum helpers live
 * in object-internal.h. */
#include "object.h"
#include "object-internal.h"
#include "gc.h"
#include "codec.h"
#include "vm.h"
#include "host.h"
#include <strings.h>

/* — DOMException + structuredClone + the WHATWG text codecs — */

/* DOMException: the web's exception object. Node 26 exposes it globally;
 * mikro needs it because structuredClone's refusals are DOMExceptions of
 * name DataCloneError. The mint mirrors the Error family: message/name
 * own and non-enumerable, inspect renders `Name: message`. */
static void domex_mint_proto(VM* vm, MObject* o) {
    static MObject* proto = NULL; /* leaked at boot by design */
    if (!proto) {
        int gi = host_global_index("DOMException");
        MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(gv)) {
            FnProp* fp = fnprops_find(m_as_fn(gv));
            if (fp && fp->proto) proto = fp->proto;
        }
    }
    o->proto = proto;
}
static MValue native_domexception_ctor(VM* vm, MValue thisv, MValue* args,
                                       uint32_t argc) {
    (void)vm;
    MObject* o;
    if (m_is_obj(thisv)) {
        o = m_as_obj(thisv); /* OP_NEW wired the proto table already */
    } else {
        o = m_object_new();
        domex_mint_proto(vm, o);
    }
    MValue nameKey = m_ptr_value(m_string_new("name", 4));
    MValue msgKey = m_ptr_value(m_string_new("message", 7));
    MString* nameS = argc > 1 && args[1] != M_UNDEFINED
        ? m_value_string(args[1])
        : m_string_new("Error", 5); /* the spec default name */
    MString* msgS = argc > 0 && args[0] != M_UNDEFINED
        ? m_value_string(args[0])
        : m_string_new("", 0);
    m_object_set(o, nameKey, m_ptr_value(m_string_units(nameS->units, nameS->len)));
    m_object_set_attrs(o, nameKey, MP_WRITABLE | MP_CONFIGURABLE);
    m_object_set(o, msgKey, m_ptr_value(m_string_units(msgS->units, msgS->len)));
    m_object_set_attrs(o, msgKey, MP_WRITABLE | MP_CONFIGURABLE);
    o->isErrorObject = 1;
    return m_obj_value(o);
}
static const MNativeEntry kDomExceptionNatives[] = {
    {"DOMException", native_domexception_ctor},
};
const MNativeEntry* m_domexception_natives(uint32_t* count) {
    *count = 1;
    return kDomExceptionNatives;
}

/* — structuredClone: the probed node laws —
 * deep copies: scalars, strings, plain objects (enumerable own
 * string-keyed data + getter-evaluated props, non-enumerables and
 * symbol keys dropped), arrays (holes preserved), Sets, Maps, Dates,
 * byte buffers/Uint8Arrays (independent bytes), -0 bits, errors
 * (name/message re-mint on the base Error proto — even
 * AggregateError's errors drop, node T13), regexps (re-minted from
 * source+flags), user-class instances (cloned plain, proto dropped),
 * and mikro's own core-class objects (EventEmitter-style instances
 * clone as their plain view). refuses, as a DOMException name
 * DataCloneError: symbols, functions, Promises, WeakSet/WeakMap, and
 * the web-interface instances (URL/URLSearchParams/Headers — node
 * throws for those). Cycles preserve identity (cyc.self === cyc). */
static int td_refuses_clone(VM* vm, MObject* o) {
    /* the web-interface protos refuse; mikro's core-class instances
     * (EventEmitter, Server, Stats, Hash…) clone as plain views —
     * exactly node's split. Cached once at boot. */
    static MObject* urlP = NULL;
    static MObject* uspP = NULL;
    static MObject* hdrP = NULL;
    static int armed = 0;
    if (!armed) {
        armed = 1;
        static const char* names[3] = {"URL", "URLSearchParams", "Headers"};
        MObject** slots[3] = {&urlP, &uspP, &hdrP};
        for (int i = 0; i < 3; i++) {
            int gi = host_global_index(names[i]);
            MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
            if (m_is_fn(gv)) {
                FnProp* fp = fnprops_find(m_as_fn(gv));
                if (fp && fp->proto) *slots[i] = fp->proto;
            }
        }
    }
    return o->proto && (o->proto == urlP || o->proto == uspP ||
                        o->proto == hdrP);
}

/* the DataCloneError mint (engine-worded message) */
static MValue make_data_clone_error(VM* vm, const char* what) {
    MObject* o = m_object_new();
    domex_mint_proto(vm, o);
    MValue nameKey = m_ptr_value(m_string_new("name", 4));
    m_object_set(o, nameKey, m_ptr_value(m_string_new("DataCloneError", 14)));
    m_object_set_attrs(o, nameKey, MP_WRITABLE | MP_CONFIGURABLE);
    MValue msgKey = m_ptr_value(m_string_new("message", 7));
    char buf[160];
    snprintf(buf, sizeof buf, "%s could not be cloned", what);
    m_object_set(o, msgKey, m_ptr_value(m_string_new(buf, (uint32_t)strlen(buf))));
    m_object_set_attrs(o, msgKey, MP_WRITABLE | MP_CONFIGURABLE);
    o->isErrorObject = 1;
    return m_obj_value(o);
}

#define CLONE_NEST_MAX 4096
static MValue clone_deep(VM* vm, MValue v, MMap* seen, uint32_t nest);

static MObject* clone_error_into(VM* vm, MObject* src) {
    /* the cloned error re-mints on the base Error proto (node: a custom
     * class Err instance clones as Error, subclassing lost), carrying
     * the source's name/message values; errors in .errors drop */
    MObject* o = m_object_new();
    static MObject* errP = NULL; /* leaked at boot by design: the Error methods table */
    if (!errP) {
        int gi = host_global_index("Error");
        MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(gv)) {
            FnProp* fp = fnprops_find(m_as_fn(gv));
            if (fp && fp->proto) errP = fp->proto;
        }
    }
    o->proto = errP;
    MValue nameV = m_object_get(src, m_ptr_value(m_string_new("name", 4)));
    MValue msgV = m_object_get(src, m_ptr_value(m_string_new("message", 7)));
    MValue nameKey = m_ptr_value(m_string_new("name", 4));
    MValue msgKey = m_ptr_value(m_string_new("message", 7));
    MValue name = m_is_string(nameV)
                      ? nameV
                      : m_ptr_value(m_string_new("Error", 5));
    MValue msg = m_is_string(msgV) ? msgV : m_ptr_value(m_string_new("", 0));
    m_object_set(o, nameKey, name);
    m_object_set_attrs(o, nameKey, MP_WRITABLE | MP_CONFIGURABLE);
    m_object_set(o, msgKey, msg);
    m_object_set_attrs(o, msgKey, MP_WRITABLE | MP_CONFIGURABLE);
    o->isErrorObject = 1;
    return o;
}

static MValue clone_deep(VM* vm, MValue v, MMap* seen, uint32_t nest) {
    if (nest >= CLONE_NEST_MAX)
        m_throw_named(vm, "RangeError",
                      "Maximum call stack size exceeded");
    if (m_is_string(v)) return v; /* immutable: node's copy is the same
                                      bytes; identity never observable */
    if (!m_is_obj(v) && !m_is_arr(v) && !m_is_set(v) && !m_is_map(v) &&
        !m_is_buffer(v) && !m_is_fn(v) &&
        !m_is_promise(v) && !m_is_sym(v) && !m_is_hash(v) &&
        !m_is_cipher(v) && !m_is_typedarray(v) && !m_is_arraybuffer(v) &&
        !m_is_dataview(v))
        return v; /* the engine scalars ride through (-0 bits intact) */
    if (m_is_obj(v)) {
        MObject* src = m_as_obj(v);
        /* seen before the walk: cycles must find the clone */
        int found = m_map_find(seen, v);
        if (found >= 0) return seen->vals[found];
        if (src->isErrorObject) {
            MObject* o = clone_error_into(vm, src);
            m_map_set(seen, v, m_obj_value(o));
            return m_obj_value(o);
        }
        if (td_refuses_clone(vm, src)) {
            m_throw(vm, make_data_clone_error(vm, "an instance of a web class"));
        }
        if (is_regexp_obj(vm, src)) {
            /* node clones regexps for real: source+flags re-mint */
            MObject* fo = src;
            MValue a2[2];
            a2[0] = m_ptr_value(face_rx_source(fo));
            a2[1] = m_ptr_value(regexp_original_flags_string(m_obj_value(fo)));
            MValue re = native_regexp_ctor(vm, M_UNDEFINED, a2, 2);
            m_map_set(seen, v, re);
            return re;
        }
        MObject* o = m_object_new();
        m_map_set(seen, v, m_obj_value(o));
        /* the same merged walk JSON uses: enumerable own string-keyed
         * data + accessor (getter-evaluated) props; symbols, internal
         * keys and non-enumerables (error name/message, args length)
         * never survive a structured clone in node either */
        MEnumCursor ec = {0};
        MEnumItem it;
        while (m_enum_next(src, &ec, &it)) {
            if (!m_is_string(it.key)) continue;
            { MString* hk = (MString*)m_as_ptr(it.key);
              if (hk->len > 0 && hk->units[0] == 0x01) continue; }
            if (!m_prop_enumerable(src, it.key)) continue;
            MValue member = it.acc
                ? (it.acc->get != M_UNDEFINED
                       ? m_call_value(vm, it.acc->get, v, NULL, 0)
                       : M_UNDEFINED)
                : it.val;
            m_object_set(o, it.key, clone_deep(vm, member, seen, nest + 1));
        }
        return m_obj_value(o);
    }
    if (m_is_arr(v)) {
        int found = m_map_find(seen, v);
        if (found >= 0) return seen->vals[found];
        MArray* src = m_as_arr(v);
        MArray* a = m_array_new();
        m_map_set(seen, v, m_arr_value(a));
        m_array_resize(a, src->len);
        for (uint32_t i = 0; i < src->len; i++)
            a->items[i] = src->items[i] == M_HOLE
                              ? M_HOLE /* holes are preserved */
                              : clone_deep(vm, src->items[i], seen, nest + 1);
        return m_arr_value(a);
    }
    if (m_is_set(v)) {
        MSet* src = m_as_set(v);
        if (src->weak) m_throw(vm, make_data_clone_error(vm, "a WeakSet"));
        int found = m_map_find(seen, v);
        if (found >= 0) return seen->vals[found];
        MSet* s = m_set_new();
        m_map_set(seen, v, m_set_value(s));
        for (uint32_t i = 0; i < src->len; i++)
            m_set_add(s, clone_deep(vm, m_set_at(src, i), seen, nest + 1));
        return m_set_value(s);
    }
    if (m_is_map(v)) {
        MMap* src = m_as_map(v);
        if (src->weak) m_throw(vm, make_data_clone_error(vm, "a WeakMap"));
        int found = m_map_find(seen, v);
        if (found >= 0) return seen->vals[found];
        MMap* mp = m_map_new();
        m_map_set(seen, v, m_map_value(mp));
        for (uint32_t i = 0; i < src->len; i++)
            m_map_set(mp, clone_deep(vm, src->keys[i], seen, nest + 1),
                      clone_deep(vm, src->vals[i], seen, nest + 1));
        return m_map_value(mp);
    }
    if (m_is_buffer(v)) {
        MBuffer* src = m_as_buffer(v);
        return m_buffer_value(m_buffer_new(
            m_string_units(src->data->units, src->data->len)));
    }
    if (m_is_arraybuffer(v)) {
        MArrayBuffer* srcA = m_as_arraybuffer(v);
        MArrayBuffer* out = m_array_buffer_new(srcA->byteLength);
        if (srcA->byteLength) memcpy(out->bytes, srcA->bytes, srcA->byteLength);
        return m_arraybuffer_value(out);
    }
    if (m_is_typedarray(v)) {
        MTypedArray* srcT = m_as_typedarray(v);
        /* clone by kind: the cloned view sees its own fresh buffer of
         * the same byteLength, and the values ride across converted */
        MArrayBuffer* buf = m_array_buffer_new(
            (size_t)srcT->length * (size_t)m_ta_kind_size(srcT->elemKind));
        MTypedArray* out = m_typedarray_new(buf, 0, srcT->length,
                                            srcT->elemKind);
        for (uint32_t i = 0; i < srcT->length; i++)
            m_ta_put(out, i, m_ta_get(srcT, i));
        return m_typedarray_value(out);
    }
    if (m_is_dataview(v)) {
        MDataView* srcD = m_as_dataview(v);
        MArrayBuffer* buf = m_array_buffer_new(srcD->byteLength);
        MDataView* out = m_dataview_new(buf, 0, srcD->byteLength);
        if (srcD->byteLength)
            memcpy(buf->bytes, srcD->buf->bytes + srcD->byteOffset,
                   srcD->byteLength);
        return m_dataview_value(out);
    }
    if (m_is_date(v)) {
        /* dates are objects: a fresh carrier with the same ms (own
         * props are not cloned — the flat model's container law) */
        return mint_date(vm, M_UNDEFINED, date_ms_of(m_as_obj(v)));
    }
    if (m_is_fn(v)) m_throw(vm, make_data_clone_error(vm, "a function"));
    if (m_is_promise(v)) m_throw(vm, make_data_clone_error(vm, "a Promise"));
    if (m_is_sym(v)) m_throw(vm, make_data_clone_error(vm, "a Symbol"));
    if (m_is_hash(v) || m_is_cipher(v)) {
        /* core cypher state is a plain {} in node's clone (EventEmitter
         * law): no enumerable surface survives */
        return m_obj_value(m_object_new());
    }
    /* every remaining heap kind (upvalue/reaction internals) never
     * reaches user code — loud rather than silent if ever extended */
    m_throw(vm, make_data_clone_error(vm, "this value"));
}

static MValue native_structured_clone(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    (void)thisv;
    if (argc > 1 && args[1] != M_UNDEFINED)
        m_throw_named(vm, "TypeError",
                      "structuredClone transfer options are not in the Mikro profile (no transferables exist)");
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "structuredClone requires a value");
    MMap* seen = m_map_new();
    return clone_deep(vm, args[0], seen, 0);
}
static const MNativeEntry kStructuredCloneNatives[] = {
    {"structuredClone", native_structured_clone},
};
const MNativeEntry* m_structured_clone_natives(uint32_t* count) {
    *count = 1;
    return kStructuredCloneNatives;
}

/* — TextDecoder / TextEncoder : WHATWG UTF-8, the only
 * encoding the profile carries. Node accepts a wide label set (ICU);
 * mikro accepts the utf-8 label family and refuses the rest with
 * node's RangeError text. decode() honors fatal (the exact TypeError
 * text) and ignoreBOM (strip/keep EF bb BF); the {stream:true} option
 * refuses loudly (chunked decodes need stream state). */

static MObject* textcodec_self(VM* vm) {
    static MObject* proto = NULL; /* leaked at boot by design */
    if (!proto) {
        int gi = host_global_index("TextDecoder");
        MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(gv)) {
            FnProp* fp = fnprops_find(m_as_fn(gv));
            if (fp && fp->proto) proto = fp->proto;
        }
    }
    MObject* o = m_object_new();
    o->proto = proto;
    return o;
}

static MObject* textencoder_self(VM* vm) {
    static MObject* proto = NULL; /* leaked at boot by design */
    if (!proto) {
        int gi = host_global_index("TextEncoder");
        MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
        if (m_is_fn(gv)) {
            FnProp* fp = fnprops_find(m_as_fn(gv));
            if (fp && fp->proto) proto = fp->proto;
        }
    }
    MObject* o = m_object_new();
    o->proto = proto;
    return o;
}

static int utf8_label_ok(const char* s) {
    static const char* const ok[] = {
        "utf-8", "utf8", "unicode-1-1-utf-8", "unicode11utf8",
        "unicode20utf8", "x-unicode20utf8", NULL,
    }; /* the WHATWG utf-8 label family; matching is case-insensitive */
    for (int i = 0; ok[i]; i++)
        if (strcasecmp(s, ok[i]) == 0) return 1;
    return 0;
}

static void textcodec_install(VM* vm, MObject* o, const char* encoding,
                              int fatal, int ignoreBOM) {
    (void)vm;
    struct { const char* k; MValue v; } fields[3] = {
        {"encoding", m_ptr_value(m_string_new("utf-8", 5))},
        {"fatal", fatal ? M_TRUE : M_FALSE},
        {"ignoreBOM", ignoreBOM ? M_TRUE : M_FALSE},
    };
    (void)encoding;
    for (int i = 0; i < 3; i++) {
        MValue k = m_ptr_value(m_string_new(fields[i].k,
                                            (uint32_t)strlen(fields[i].k)));
        m_object_set(o, k, fields[i].v);
        m_object_set_attrs(o, k, MP_WRITABLE | MP_CONFIGURABLE);
        /* non-enumerable, prototype-visible in node (getters); own
         * data props here — every node-visible probe (reads, keys(),
         * JSON, for-in) sees the same face */
    }
}

static double truthy_prop(MValue v) {
    return m_truthy(v);
}

static MValue native_textdecoder_ctor(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    if (argc > 0 && !m_is_string(args[0]))
        m_throw_named(vm, "TypeError",
                      "TextDecoder encoding label must be a string");
    if (argc > 0) {
        char* label = m_str_utf8dup(m_as_string(args[0]));
        if (!utf8_label_ok(label)) {
            char buf[160];
            snprintf(buf, sizeof buf,
                     "The \"%s\" encoding is not supported", label);
            free(label);
            m_throw_named(vm, "RangeError", "%s", buf);
        }
        free(label);
    }
    int fatal = 0, ignoreBOM = 0;
    if (argc > 1 && m_is_obj(args[1])) {
        MObject* opts = m_as_obj(args[1]);
        MValue f = m_object_get(opts, m_ptr_value(m_string_new("fatal", 5)));
        MValue b = m_object_get(opts,
                        m_ptr_value(m_string_new("ignoreBOM", 9)));
        fatal = truthy_prop(f);
        ignoreBOM = truthy_prop(b);
    }
    MObject* o;
    if (m_is_obj(thisv)) {
        o = m_as_obj(thisv); /* OP_NEW carried the proto */
    } else {
        o = textcodec_self(vm);
    }
    textcodec_install(vm, o, "utf-8", fatal, ignoreBOM);
    return m_obj_value(o);
}

/* — the TextDecoder stream tier (remainder): incremental UTF-8
 * tracking, WHATWG-shaped. Hidden slots on the decoder instance (the
 * '\x01' prefix law — invisible to enumeration and JSON):
 * '\x01tdp' — a Buffer of the not-yet-complete trailing bytes (0..3)
 * '\x01tbm' — M_TRUE once any byte has been consumed (the bom law:
 * EF bb BF is stripped only in the decoder's initial
 * state, spec utf-8 decode bom-seen law) */
static char td_pending_key[4] = { (char)0x01, 't', 'd', 'p' };
static char td_bom_key[4]     = { (char)0x01, 't', 'b', 'm' };

static int utf8_seq_len(uint8_t c) {
    if (c < 0xC2 || c > 0xF4) return 0; /* continuations, F5..FF, C0 C1 */
    if (c < 0xE0) return 2;
    if (c < 0xF0) return 3;
    return 4;
}

/* the bytes b[i .. n) are a proper, valid prefix of one sequence —
 * i.e. they may still be completed by later chunks (1..3 trailing
 * bytes) */
static int utf8_partial_ok(const uint8_t* b, size_t i, size_t n) {
    uint8_t c = b[i];
    size_t k = n - i;
    if (c >= 0xC2 && c <= 0xDF)
        return k == 1;
    if (c >= 0xE0 && c <= 0xEF) {
        if (k == 1) return 1;
        uint8_t c1 = b[i + 1];
        if (c == 0xE0) { if (c1 < 0xA0 || c1 > 0xBF) return 0; }
        else if (c == 0xED) { if (c1 < 0x80 || c1 > 0x9F) return 0; }
        else if ((c1 & 0xC0) != 0x80) return 0;
        if (k == 2) return 1;
        return (b[i + 2] & 0xC0) == 0x80;
    }
    if (c >= 0xF0 && c <= 0xF4) {
        if (k == 1) return 1;
        uint8_t c1 = b[i + 1];
        if (c == 0xF0) { if (c1 < 0x90 || c1 > 0xBF) return 0; }
        else if (c == 0xF4) { if (c1 < 0x80 || c1 > 0x8F) return 0; }
        else if ((c1 & 0xC0) != 0x80) return 0;
        if (k == 2) return 1;
        return (b[i + 2] & 0xC0) == 0x80;
    }
    return 0;
}

static int utf8_seq_ok(const uint8_t* b, size_t i, int need) {
    uint8_t c = b[i];
    if (need == 2)
        return (c >= 0xC2 && c <= 0xDF) && (b[i + 1] & 0xC0) == 0x80;
    if (need == 3) {
        if ((b[i + 2] & 0xC0) != 0x80) return 0;
        uint8_t c1 = b[i + 1];
        if (c == 0xE0) return c1 >= 0xA0 && c1 <= 0xBF;
        if (c == 0xED) return c1 >= 0x80 && c1 <= 0x9F;
        return (c1 & 0xC0) == 0x80;
    }
    if (need == 4) {
        if ((b[i + 2] & 0xC0) != 0x80 || (b[i + 3] & 0xC0) != 0x80)
            return 0;
        uint8_t c1 = b[i + 1];
        if (c == 0xF0) return c1 >= 0x90 && c1 <= 0xBF;
        if (c == 0xF4) return c1 >= 0x80 && c1 <= 0x8F;
        return (c1 & 0xC0) == 0x80;
    }
    return 0;
}

/* the commit boundary: bytes [0, cut) form well-formed complete
 * sequences (or are malformed — committed whole, the boundary
 * decoder inside m_string_new carries the WHATWG replacement law);
 * [cut, n) is a truncated-but-plausible tail held for the next
 * chunk (WHATWG streaming) — held only while streaming, and only
 * when every byte there is a valid prefix of one sequence */
static size_t utf8_commit_boundary(const uint8_t* b, size_t n,
                                   int streaming) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = b[i];
        if (c < 0x80) { i += 1; continue; }
        int need = utf8_seq_len(c);
        if (need == 0) return n; /* malformed: commit everything */
        if (i + (size_t)need > n)
            return (streaming && utf8_partial_ok(b, i, n)) ? i : n;
        if (!utf8_seq_ok(b, i, need)) return n; /* malformed: commit all */
        i += (size_t)need;
    }
    return n;
}

/* node's "Received ..." rendering for the type-check messages
 * (probed node 26): undefined / null / type boolean (true) /
 * type number (1.5) / type string ('s') / function name /
 * an instance of <Ctor> */
static void received_desc(MValue v, char* buf, size_t cap) {
    if (v == M_UNDEFINED) { snprintf(buf, cap, "undefined"); return; }
    if (v == M_NULL)      { snprintf(buf, cap, "null"); return; }
    if (v == M_TRUE)      { snprintf(buf, cap, "type boolean (true)"); return; }
    if (v == M_FALSE)     { snprintf(buf, cap, "type boolean (false)"); return; }
    if (m_is_number(v)) {
        char num[40];
        snprintf(num, sizeof num, "%g", m_as_double(v));
        snprintf(buf, cap, "type number (%s)", num);
        return;
    }
    if (m_is_string(v)) {
        char* s = m_str_utf8dup(m_as_string(v));
        snprintf(buf, cap, "type string ('%s')", s);
        free(s);
        return;
    }
    if (m_is_fn(v)) {
        const char* nm = m_fn_name(m_as_fn(v));
        if (nm[0]) snprintf(buf, cap, "function %s", nm);
        else       snprintf(buf, cap, "function");
        return;
    }
    if (m_is_arr(v))        { snprintf(buf, cap, "an instance of Array"); return; }
    if (m_is_typedarray(v)) {
        snprintf(buf, cap, "an instance of %s",
                 m_ta_kind_name(m_as_typedarray(v)->elemKind));
        return;
    }
    if (m_is_arraybuffer(v)) { snprintf(buf, cap, "an instance of ArrayBuffer"); return; }
    if (m_is_dataview(v))    { snprintf(buf, cap, "an instance of DataView"); return; }
    if (m_is_promise(v))     { snprintf(buf, cap, "an instance of Promise"); return; }
    if (m_is_map(v))         { snprintf(buf, cap, "an instance of Map"); return; }
    if (m_is_set(v))         { snprintf(buf, cap, "an instance of Set"); return; }
    if (m_is_obj(v))         { snprintf(buf, cap, "an instance of Object"); return; }
    snprintf(buf, cap, "object");
}

/* WHATWG validity scan (the fatal gate): walks the same sequences the
 * boundary decoder accepts; 1 when any malformed byte exists */
static int utf8_bytes_valid(const uint8_t* b, size_t n) {
    size_t i = 0;
    while (i < n) {
        uint8_t c = b[i];
        if (c < 0x80) { i += 1; }
        else if (c >= 0xC2 && c <= 0xDF) {
            if (i + 1 >= n || (b[i + 1] & 0xC0) != 0x80) return 0;
            i += 2;
        } else if (c == 0xE0) {
            if (i + 2 >= n || b[i + 1] < 0xA0 || b[i + 1] > 0xBF ||
                (b[i + 2] & 0xC0) != 0x80) return 0;
            i += 3;
        } else if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
            if (i + 2 >= n || (b[i + 1] & 0xC0) != 0x80 ||
                (b[i + 2] & 0xC0) != 0x80) return 0;
            i += 3;
        } else if (c == 0xED) {
            if (i + 2 >= n || b[i + 1] < 0x80 || b[i + 1] > 0x9F ||
                (b[i + 2] & 0xC0) != 0x80) return 0;
            i += 3;
        } else if (c == 0xF0) {
            if (i + 3 >= n || b[i + 1] < 0x90 || b[i + 1] > 0xBF ||
                (b[i + 2] & 0xC0) != 0x80 || (b[i + 3] & 0xC0) != 0x80)
                return 0;
            i += 4;
        } else if (c >= 0xF1 && c <= 0xF3) {
            if (i + 3 >= n || (b[i + 1] & 0xC0) != 0x80 ||
                (b[i + 2] & 0xC0) != 0x80 || (b[i + 3] & 0xC0) != 0x80)
                return 0;
            i += 4;
        } else if (c == 0xF4) {
            if (i + 3 >= n || b[i + 1] < 0x80 || b[i + 1] > 0x8F ||
                (b[i + 2] & 0xC0) != 0x80 || (b[i + 3] & 0xC0) != 0x80)
                return 0;
            i += 4;
        } else {
            return 0; /* continuation alone, overlong lead, F5..FF */
        }
    }
    return 1;
}

/* packed-byte extraction for the byte-source faces (decode/encode
 * sides of the codec tier): Buffer (units one-per-slot), any typed
 * array or DataView (raw little-endian bytes at the view's offset),
 * any ArrayBuffer (raw bytes). Caller owns the returned buffer. */
uint8_t* m_bytes_of_ta(MValue v, uint32_t* outN) {
    if (m_is_buffer(v)) {
        MBuffer* b = m_as_buffer(v);
        uint32_t n = b->data->len;
        uint8_t* bytes = malloc(n ? n : 1);
        if (!bytes) m_fatal("out of memory");
        for (uint32_t i = 0; i < n; i++) bytes[i] = (uint8_t)b->data->units[i];
        *outN = n;
        return bytes;
    }
    if (m_is_typedarray(v)) {
        MTypedArray* t = m_as_typedarray(v);
        uint32_t n = (uint32_t)m_ta_byte_length(t);
        uint8_t* bytes = malloc(n ? n : 1);
        if (!bytes) m_fatal("out of memory");
        if (n) memcpy(bytes, t->buf->bytes + t->byteOffset, n);
        *outN = n;
        return bytes;
    }
    if (m_is_dataview(v)) {
        MDataView* d = m_as_dataview(v);
        uint8_t* bytes = malloc(d->byteLength ? d->byteLength : 1);
        if (!bytes) m_fatal("out of memory");
        if (d->byteLength)
            memcpy(bytes, d->buf->bytes + d->byteOffset, d->byteLength);
        *outN = (uint32_t)d->byteLength;
        return bytes;
    }
    if (m_is_arraybuffer(v)) {
        MArrayBuffer* b = m_as_arraybuffer(v);
        uint32_t n = (uint32_t)b->byteLength;
        uint8_t* bytes = malloc(n ? n : 1);
        if (!bytes) m_fatal("out of memory");
        if (n) memcpy(bytes, b->bytes, n);
        *outN = n;
        return bytes;
    }
    return NULL;
}
int m_is_ta_source(MValue v) {
    return m_is_buffer(v) || m_is_typedarray(v) || m_is_dataview(v) ||
           m_is_arraybuffer(v);
}

static MValue native_textdecoder_decode(VM* vm, MValue thisv, MValue* args,
                                        uint32_t argc) {
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "TextDecoder.prototype.decode called on a non-TextDecoder");
    if (argc >= 1 && !m_is_ta_source(args[0]))
        m_throw_named(vm, "TypeError",
                      "TextDecoder.decode expects a BufferSource (Mikro profile: bytes are the only input)");
    int stream = 0;
    if (argc > 1 && m_is_obj(args[1])) {
        MValue s = m_object_get(m_as_obj(args[1]),
                        m_ptr_value(m_string_new("stream", 6)));
        if (s != M_UNDEFINED && m_truthy(s)) stream = 1;
    }
    MObject* self = m_as_obj(thisv);
    int ignoreBOM = m_truthy(m_object_get(self,
                          m_ptr_value(m_string_new("ignoreBOM", 9))));
    int fatal = m_truthy(m_object_get(self,
                        m_ptr_value(m_string_new("fatal", 5))));

    /* pull the pending trailing bytes from the hidden slot, if any */
    uint32_t plen_buf = 0;
    uint8_t pending[4] = {0};
    MValue pv = m_object_get(self,
                    m_ptr_value(m_string_new(td_pending_key, 4)));
    if (m_is_buffer(pv)) {
        plen_buf = m_as_buffer(pv)->data->len;
        if (plen_buf > sizeof pending) plen_buf = sizeof pending; /* defensive */
        for (uint32_t i = 0; i < plen_buf; i++)
            pending[i] = (uint8_t)m_as_buffer(pv)->data->units[i];
    }

    uint32_t blen = 0;
    uint8_t* input = NULL;
    if (argc >= 1) input = m_bytes_of_ta(args[0], &blen);

    /* combined = pending ++ input */
    size_t n = (size_t)plen_buf + blen;
    uint8_t* buf = NULL;
    if (n) {
        buf = malloc(n);
        if (!buf) m_fatal("out of memory");
        memcpy(buf, pending, plen_buf);
        if (input) memcpy(buf + plen_buf, input, blen);
    }
    if (input) free(input);

    /* the commit boundary: [0, cut) is complete-or-malformed UTF-8 to
     * decode now; [cut, n) is a truncated-but-plausible tail — held
     * only while streaming */
    size_t cut = buf ? utf8_commit_boundary(buf, n, stream) : 0;

    /* the fatal gate validates what will be decoded this call —
     * a flush validates everything incl. the truncated tail */
    if (fatal && cut && !utf8_bytes_valid(buf, cut)) goto fatal_out;
    if (fatal && !stream && n && !utf8_bytes_valid(buf, n)) goto fatal_out;

    /* bom: stripped only in the decoder's initial state (spec:
     * bom-seen) — a prior consumed byte suppresses it forever */
    int bomSeen = m_object_get(self,
                    m_ptr_value(m_string_new(td_bom_key, 4))) != M_UNDEFINED;
    const uint8_t* units8 = buf;
    size_t ln = cut;
    if (!ignoreBOM && !bomSeen && cut >= 3 && buf &&
        buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) {
        units8 += 3;
        ln -= 3;
    }
    /* the WHATWG replacement law rides the boundary decoder */
    MString* s = m_string_new((const char*)units8, (uint32_t)ln);

    /* persist the bom boundary once any byte was consumed */
    if (n > 0 && !bomSeen)
        m_object_set(self, m_ptr_value(m_string_new(td_bom_key, 4)), M_TRUE);
    /* persist (stream) or drop (flush) the trailing tail */
    if (stream) {
        size_t rem = n - cut;
        uint8_t tail[4] = {0};
        for (size_t i = 0; i < rem; i++) tail[i] = buf[cut + i];
        m_object_set(self, m_ptr_value(m_string_new(td_pending_key, 4)),
                     m_buffer_from_bytes(rem ? tail : (const uint8_t*)"",
                                         (uint32_t)rem));
    } else {
        /* a flush resets the utf-8 decoder to its initial state
         * (node 26: bom-eligibility and pending are both per cycle) */
        m_object_delete(self, m_ptr_value(m_string_new(td_pending_key, 4)));
        m_object_delete(self, m_ptr_value(m_string_new(td_bom_key, 4)));
    }
    free(buf);
    return m_ptr_value(s);

fatal_out:
    /* the throwing call consumes the buffer (node: a following
     * flush returns "" and does not re-throw) — drop the cycle */
    m_object_delete(self, m_ptr_value(m_string_new(td_pending_key, 4)));
    m_object_delete(self, m_ptr_value(m_string_new(td_bom_key, 4)));
    free(buf);
    m_throw_named(vm, "TypeError",
                  "The encoded data was not valid for encoding utf-8");
}

static MValue native_textencoder_ctor(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    (void)args; (void)argc; /* node ignores constructor arguments (T10) */
    MObject* o;
    if (m_is_obj(thisv)) {
        o = m_as_obj(thisv);
    } else {
        o = textencoder_self(vm);
    }
    textcodec_install(vm, o, "utf-8", 0, 0);
    return m_obj_value(o);
}

static MValue native_textencoder_encode(VM* vm, MValue thisv, MValue* args,
                                        uint32_t argc) {
    (void)vm;
    (void)thisv;
    MString* src = argc > 0 ? m_value_string(args[0]) : m_string_new("", 0);
    uint32_t blen = 0;
    char* bytes = m_string_utf8(src, &blen); /* WHATWG encoder: lone
                                    surrogates -> EF BF BD  */
    /* Node returns a genuine Uint8Array; mikro's Buffer is a byte-placement
     * carrier that is not one (no byteLength/byteOffset, fails instanceof),
     * so the bytes go into a real ArrayBuffer + Uint8Array view — the
     * typed-array mint. The decode side already accepts typed arrays via
     * m_bytes_of_ta, so round-trips (encode -> decode) need no other law. */
    MArrayBuffer* buf = m_array_buffer_new(blen);
    if (blen) memcpy(buf->bytes, bytes, blen);
    free(bytes);
    MTypedArray* t = m_typedarray_new(buf, 0, blen, TA_UINT8);
    return m_typedarray_value(t);
}

/* — TextEncoder.prototype.encodeInto (WHATWG encoding) —
 * encodes src, writes into dest (a Uint8Array — node's exact type
 * gate), returns a plain { read, written } object in key order.
 * read counts source units fully consumed (a code point split at the
 * dest boundary is not counted); written counts dest bytes used. */
static MValue native_textencoder_encode_into(VM* vm, MValue thisv,
                                             MValue* args, uint32_t argc) {
    (void)thisv;
    char rdesc[96];
    if (argc == 0 || !m_is_string(args[0])) {
        received_desc(argc == 0 ? M_UNDEFINED : args[0], rdesc, sizeof rdesc);
        char msg[160];
        snprintf(msg, sizeof msg,
                 "The \"src\" argument must be of type string. Received %s",
                 rdesc);
        m_throw_named(vm, "TypeError", "%s", msg);
    }
    MValue destV = argc > 1 ? args[1] : M_UNDEFINED;
    if (!m_is_typedarray(destV) ||
        m_as_typedarray(destV)->elemKind != TA_UINT8) {
        received_desc(destV, rdesc, sizeof rdesc);
        char msg[160];
        snprintf(msg, sizeof msg,
                 "The \"dest\" argument must be an instance of Uint8Array. Received %s",
                 rdesc);
        m_throw_named(vm, "TypeError", "%s", msg);
    }
    MTypedArray* dest = m_as_typedarray(destV);
    MString* src = m_as_string(args[0]);
    uint32_t cap = (uint32_t)m_ta_byte_length(dest);
    uint32_t written = 0, read = 0;
    for (uint32_t i = 0; i < src->len; ) {
        uint16_t u = src->units[i];
        uint32_t cp;
        uint32_t units_used;
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < src->len) {
            uint16_t u2 = src->units[i + 1];
            if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                cp = 0x10000 + (((uint32_t)u - 0xD800) << 10) +
                     ((uint32_t)u2 - 0xDC00);
                units_used = 2;
            } else {
                cp = 0xFFFD; /* lone lead surrogate — replacement, 1 unit */
                units_used = 1;
            }
        } else {
            cp = (u >= 0xDC00 && u <= 0xDFFF) ? 0xFFFD : u; /* lone trail */
            units_used = 1;
        }
        uint32_t need = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (written + need > cap) break; /* dest full — stop before a partial cp */
        uint8_t* base = dest->buf->bytes + dest->byteOffset;
        if (cp < 0x80) {
            base[written++] = (uint8_t)cp;
        } else if (cp < 0x800) {
            base[written++] = (uint8_t)(0xC0 | (cp >> 6));
            base[written++] = (uint8_t)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            base[written++] = (uint8_t)(0xE0 | (cp >> 12));
            base[written++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
            base[written++] = (uint8_t)(0x80 | (cp & 0x3F));
        } else {
            base[written++] = (uint8_t)(0xF0 | (cp >> 18));
            base[written++] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
            base[written++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
            base[written++] = (uint8_t)(0x80 | (cp & 0x3F));
        }
        read += units_used;
        i += units_used;
    }
    MObject* o = m_object_new();
    o->proto = m_object_proto_object(); /* OrdinaryObjectCreate(%Object.prototype%) — node-true */
    MValue kRead = m_ptr_value(m_string_new("read", 4));
    MValue kWritten = m_ptr_value(m_string_new("written", 7));
    m_object_set(o, kRead, m_number_value((double)read));
    m_object_set_attrs(o, kRead, MP_WRITABLE | MP_ENUMERABLE |
                                 MP_CONFIGURABLE);
    m_object_set(o, kWritten, m_number_value((double)written));
    m_object_set_attrs(o, kWritten, MP_WRITABLE | MP_ENUMERABLE |
                                   MP_CONFIGURABLE);
    return m_obj_value(o);
}

static const MNativeEntry kTextDecoderCtorNatives[] = {
    {"TextDecoder", native_textdecoder_ctor},
};
static const MNativeEntry kTextDecoderMethodNatives[] = {
    {"decode", native_textdecoder_decode},
};
static const MNativeEntry kTextEncoderCtorNatives[] = {
    {"TextEncoder", native_textencoder_ctor},
};
static const MNativeEntry kTextEncoderMethodNatives[] = {
    {"encode", native_textencoder_encode},
    {"encodeInto", native_textencoder_encode_into},
};
const MNativeEntry* m_textdecoder_ctor_natives(uint32_t* count) {
    *count = 1;
    return kTextDecoderCtorNatives;
}
const MNativeEntry* m_textdecoder_methods_natives(uint32_t* count) {
    *count = 1;
    return kTextDecoderMethodNatives;
}
const MNativeEntry* m_textencoder_ctor_natives(uint32_t* count) {
    *count = 1;
    return kTextEncoderCtorNatives;
}
const MNativeEntry* m_textencoder_methods_natives(uint32_t* count) {
    *count = 2;
    return kTextEncoderMethodNatives;
}

/* — btoa/atob: node 26's data
 * URI globals — btoa takes Latin1-range UTF-16
 * units (0x00..0xFF; anything above, surrogates included, is node's
 * "Invalid character"); atob is the spec's forgiving decode: ASCII
 * whitespace strips, '=' pads only at the tail, and the two error
 * texts are node's own ("Invalid character" / the not-correctly-
 * encoded phrase for the len%4==1 shape). Both mint plain strings;
 * errors carry the DOMException-family name node's do */
static MValue native_btoa(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    /* the input argument is required (node: TypeError, the exact text) */
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "The \"input\" argument must be specified");
    MValue v = args[0];
    MString* s = m_value_string(v);
    uint8_t* bytes = malloc(s->len ? s->len : 1);
    if (!bytes) m_fatal("out of memory");
    for (uint32_t i = 0; i < s->len; i++) {
        if (s->units[i] > 0xFF) {
            free(bytes);
            m_throw_named(vm, "InvalidCharacterError", "Invalid character");
        }
        bytes[i] = (uint8_t)s->units[i];
    }
    char* out = malloc(b64_encode_len(s->len));
    if (!out) m_fatal("out of memory");
    b64_encode(bytes, s->len, 0, out);
    free(bytes);
    MString* r = m_string_new(out, (uint32_t)strlen(out));
    free(out);
    return m_ptr_value(r);
}

static MValue native_atob(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    /* the input argument is required (node: TypeError, the exact text) */
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "The \"input\" argument must be specified");
    MValue v = args[0];
    MString* s = m_value_string(v);
    /* strip ASCII whitespace, per the forgiving-decode prelude */
    uint16_t* clean = malloc(s->len ? (s->len * 2) : 2);
    if (!clean) m_fatal("out of memory");
    uint32_t n = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint16_t u = s->units[i];
        if (u == ' ' || u == '\t' || u == '\n' || u == '\f' || u == '\r')
            continue;
        clean[n++] = u;
    }
    /* the probed node 26 padding law: '=' appears only as a final "=="*
     * pair ("bw=", "Y===" throw; "YQ" and "YQ==" both decode — single
     * trailing '=' is always invalid). L%4==1 is the other error text */
    if (n % 4 == 1) {
        free(clean);
        m_throw_named(vm, "InvalidCharacterError",
                      "The string to be decoded is not correctly encoded.");
    }
    uint32_t data = n;
    if (n >= 2 && clean[n - 1] == '=' && clean[n - 2] == '=') {
        data = n - 2;
    } else if (n >= 1 && clean[n - 1] == '=') {
        free(clean);
        m_throw_named(vm, "InvalidCharacterError", "Invalid character");
    }
    for (uint32_t i = 0; i < data; i++) {
        uint16_t c = clean[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') || c == '+' || c == '/';
        if (!ok) {
            free(clean);
            m_throw_named(vm, "InvalidCharacterError", "Invalid character");
        }
    }
    if (data % 4 == 1) {
        free(clean);
        m_throw_named(vm, "InvalidCharacterError",
                      "The string to be decoded is not correctly encoded.");
    }
    if (n > 0 && data == 0) { /* "=", "==", "====": pads name no bytes */
        free(clean);
        m_throw_named(vm, "InvalidCharacterError", "Invalid character");
    }
    char* in = malloc(n + 1);
    if (!in) m_fatal("out of memory");
    for (uint32_t i = 0; i < data; i++) in[i] = (char)clean[i];
    uint8_t* out = malloc(b64_decode_maxlen(n) + 1);
    if (!out) m_fatal("out of memory");
    size_t got = b64_decode(in, data, 0, out);
    free(in);
    free(clean);
    MString* r = m_string_new((const char*)out, (uint32_t)got);
    free(out);
    return m_ptr_value(r);
}

static const MNativeEntry kBtoaNatives[] = {
    {"btoa", native_btoa},
};
static const MNativeEntry kAtobNatives[] = {
    {"atob", native_atob},
};
const MNativeEntry* m_btoa_natives(uint32_t* count) {
    *count = 1;
    return kBtoaNatives;
}
const MNativeEntry* m_atob_natives(uint32_t* count) {
    *count = 1;
    return kAtobNatives;
}

