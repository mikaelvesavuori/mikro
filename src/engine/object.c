#include "object.h"
#include "object-internal.h"
#include "gc.h"
#include "codec.h"
#include "vm.h"
#include "host.h"
#include "regex.h"
#include "unicode_case_tables.h"
#include <math.h>
#include <strings.h>
#include <time.h>

/* — wrappers : ordinary MObjects with a \x01PRIMV slot holding
 * the primitive's [[PrimitiveValue]] — String/Number/Boolean/Symbol
 * wrappers. Host ctors build them through mint_wrapper; Object(v) and
 * the X.prototype objects go through the same mint. */
MValue m_mint_wrapper(struct VM* vm, MValue thisv, MValue prim,
                      struct MObject* proto);

static uint8_t arr_index_attrs(MArray* a, uint32_t i); /* fwd */
int m_array_index_enumerable(MArray* a, uint32_t i); /* the keys/values/spread enumerable rule */
static void arr_set_index_attrs(MArray* a, uint32_t i, uint8_t attrs); /* fwd */
static void arr_seal_bits(MArray* a, int freeze); /* fwd */
#include <stdlib.h>
#include <string.h>

/* — containers — */

/* spec ToObject of a primitive: the kind wrapper (boxes).
 * Assumes the caller ruled out null/undefined (their own TypeError laws) */
MValue m_box_primitive(VM* vm, MValue a) {
    if (m_is_string(a)) return m_mint_wrapper(vm, M_UNDEFINED, a, m_vm_kind_proto(vm, "String"));
    if (m_is_number(a)) return m_mint_wrapper(vm, M_UNDEFINED, a, m_vm_kind_proto(vm, "Number"));
    if (m_is_bool(a))   return m_mint_wrapper(vm, M_UNDEFINED, a, m_vm_kind_proto(vm, "Boolean"));
    if (m_is_sym(a))    return m_mint_wrapper(vm, M_UNDEFINED, a, m_vm_kind_proto(vm, "Symbol"));
    /* every MValue is one of the above at the call sites; be loud anyway */
    m_throw_named(vm, "TypeError", "ToObject: unsupported primitive");
}

MObject* m_object_new(void) {
    MObject* o = gc_alloc(GC_OBJ, sizeof(MObject));
    if (!o) m_fatal("out of memory");
    o->count = 0;
    o->cap = 0;
    o->accCount = 0; /* init every field: gc_alloc memory is dirty */
    o->accCap = 0;
    o->props = NULL;
    o->accs = NULL;
    o->seqNext = 0; /* insertion-order counter (enumeration merge) */
    o->proto = NULL;
    o->isArgsCube = 0;
    o->isErrorObject = 0; /*   lesson: every field, always — the
        ASan battery caught a garbage flag making every plain object
        inspect (and clone) as an Error */
    o->extensible = 1;
    o->frozen = 0;
    o->nullProto = 0; /* the flat-model default is proto==null + trio
                         backstop — Object.create(null)/groupBy mint
                         with the flag instead */
    return o;
}

uint32_t m_string_hash(MString* s) {
    if (s->hash == 0) { /* fnv-1a over code units; 0 marks uncomputed, fine because fnv */
        uint32_t h = 2166136261u;
        for (uint32_t i = 0; i < s->len; i++) {
            h ^= s->units[i];
            h *= 16777619u;
        }
        s->hash = h == 0 ? 1 : h;
    }
    return s->hash;
}

/* The property-key hash over the full key space: string keys hash their
 * units; symbol keys hash the unique identity (the pointer/id) — an
 * Identity match and content match can never agree on the same key pair:
 * the tags differ, so m_key_eq resolves by equality-_rule disjointly. */
static uint32_t m_key_hash(MValue key) {
    if (m_is_sym(key)) {
        uint64_t id = m_as_sym(key)->id;
        return (uint32_t)(id * 2654435761u) | 1u;
    }
    return m_string_hash(m_as_string(key));
}

/* key equality across the space: symbol keys are identity (pointer equality
 * of the MSymbol, per spec); string keys compare content */
static int m_key_eq(MValue a, MValue b) {
    if (m_is_sym(a) || m_is_sym(b))
        return a == b; /* identical symbols, or a symbol vs a string: false */
    return m_string_eq(m_as_string(a), m_as_string(b));
}

/* — symbols: unique-identity primitives —
 *
 * Identity is the pointer (and the id counter); two symbols with the
 * same description are never equal — that is the point of the
 * value kind. Registry (Symbol.for): description->symbol, so
 * `.for` returns the same pointer across calls. */
static uint64_t sSymbolId = 0;

/* — the regex tier's byte-world subject wrapper —
 *
 * mre_* runs over wtf-8 bytes (per-unit encoding: a well-formed pair
 * is the two halves back to back; a lone surrogate unit keeps its own
 * 3 bytes — no information loss, so lone surrogate atoms match lone
 * surrogate units). A subject string wraps once per native call: its
 * wtf-8 form plus a byte-offset -> unit-offset map (regex spans
 * report in code units per spec; slices cut the original string's
 * units via the map — re-decoding bytes would shatter lone units). */
void wire_init(WireSubject* w, MString* s) {
    w->utf8 = m_string_wtf8(s, &w->n);
    w->toUnits = m_utf8_offset_map(w->utf8, w->n, NULL);
}

void wire_free(WireSubject* w) {
    free(w->utf8);
    free(w->toUnits);
}

/* convert a stored lastIndex (unit space) into a byte cursor.
 * Under fullUnicode a lastIndex landing mid-pair coerces back to the
 * enclosing pair's start (both halves of a valid pair map to the pair
 * start — node-probed law). */
size_t from_lastindex_units(WireSubject* w, MString* s,
                                   uint32_t want, int unicodeGet) {
    if (unicodeGet && want > 0 && want < (uint32_t)s->len) {
        uint16_t u = s->units[want - 1], v = s->units[want];
        if (u >= 0xD800 && u <= 0xDBFF && v >= 0xDC00 && v <= 0xDFFF)
            want -= 1;
    }
    size_t from = 0;
    while (from < w->n && w->toUnits[from] < want) from++;
    if (w->toUnits[from] < want) from = w->n + 1; /* past the end (sentinel read is valid: n+1 entries) */
    return from;
}

MSymbol* m_symbol_new(const char* desc) {
    MSymbol* s = gc_alloc(GC_SYMBOL, sizeof(MSymbol));
    if (!s) m_fatal("out of memory");
    s->id = ++sSymbolId;
    s->desc = NULL;
    if (desc) {
        size_t n = strlen(desc);
        s->desc = malloc(n + 1);
        if (!s->desc) m_fatal("out of memory");
        memcpy(s->desc, desc, n + 1);
        m_external_add(n + 1);
    }
    return s;
}

/* the Symbol.for registry: linear list; string descriptions */
typedef struct SymReg {
    MSymbol* sym;
    struct SymReg* next;
} SymReg;
static SymReg* sSymReg;

MSymbol* m_symbol_for(const char* desc) {
    for (SymReg* r = sSymReg; r; r = r->next)
        if (strcmp(r->sym->desc, desc) == 0) return r->sym;
    MSymbol* s = m_symbol_new(desc);
    SymReg* r = malloc(sizeof(SymReg));
    if (!r) m_fatal("out of memory");
    r->sym = s;
    r->next = sSymReg;
    sSymReg = r;
    return s;
}

int m_symbol_key_for(MSymbol* sy, const char** out) {
    for (SymReg* r = sSymReg; r; r = r->next)
        if (r->sym == sy) {
            *out = sy->desc;
            return 1;
        }
    return 0;
}

/* the spec's [[OwnPropertyKeys]] class ordering (ECMA-262 10.1.11.1):
 * array indices ascending, then string keys in creation order, then
 * symbols in creation order. rank() + the (idx|seq) pair is the full
 * sort key; both arrays stay sorted by it. */
static uint32_t key_rank(MValue key, uint32_t idx) {
    if (m_is_sym(key)) return 2;
    return idx != IDX_NONE ? 0 : 1;
}

static int key_before(MValue ka, uint32_t ia, uint32_t sa, MValue kb,
                      uint32_t ib, uint32_t sb) {
    uint32_t ra = key_rank(ka, ia), rb = key_rank(kb, ib);
    if (ra != rb) return ra < rb;
    return ra == 0 ? ia < ib : sa < sb;
}

/* canonical non-negative integer strings below 2^32-1 only (the spec's
 * array-index class: no leading zeros, no sign, no float text) */
static uint32_t key_index_of(MValue key) {
    if (!m_is_string(key)) return IDX_NONE;
    MString* s = m_as_string(key);
    if (s->len == 0 || s->len > 10) return IDX_NONE;
    if (s->len > 1 && s->units[0] == '0') return IDX_NONE;
    uint64_t v = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        uint16_t u = s->units[i];
        if (u < '0' || u > '9') return IDX_NONE;
        v = v * 10 + (uint64_t)(u - '0');
        if (v > 4294967294ull) return IDX_NONE;
    }
    return (uint32_t)v;
}

static uint32_t ordered_insert_pos_props(MObject* o, MProp* np) {
    /* append is the common path; otherwise find the first entry that
     * must follow the newcomer (arrays stay sorted, lookups unaffected) */
    if (o->count == 0) return 0;
    MProp* last = &o->props[o->count - 1];
    if (key_before(last->key, last->idx, last->seq, np->key, np->idx,
                   np->seq))
        return o->count;
    uint32_t at = 0;
    while (at < o->count &&
           !key_before(np->key, np->idx, np->seq, o->props[at].key,
                       o->props[at].idx, o->props[at].seq))
        at++;
    return at;
}

static uint32_t ordered_insert_pos_accs(MObject* o, MAccessor* na) {
    if (o->accCount == 0) return 0;
    MAccessor* last = &o->accs[o->accCount - 1];
    if (key_before(last->key, last->idx, last->seq, na->key, na->idx,
                   na->seq))
        return o->accCount;
    uint32_t at = 0;
    while (at < o->accCount &&
           !key_before(na->key, na->idx, na->seq, o->accs[at].key,
                       o->accs[at].idx, o->accs[at].seq))
        at++;
    return at;
}

void m_object_set_attrs(MObject* o, MValue key, uint8_t attrs) {
    /* rewrite the attribute bitmap of an own data prop (callers:
     * the arguments cube's length, post-create) */
    uint32_t kh = m_key_hash(key);
    for (uint32_t i = 0; i < o->count; i++)
        if (m_key_hash(o->props[i].key) == kh &&
            m_key_eq(o->props[i].key, key)) {
            o->props[i].attrs = attrs;
            return;
        }
}

void m_object_set_accessor(MObject* o, MValue key, MValue get, MValue set) {
    /* the object-literal face (MethodDefinition accessors): spec says
     * configurable+enumerable; defineProperty installs explicit bits */
    m_object_set_accessor_attrs(o, key, get, set,
                                MP_ENUMERABLE | MP_CONFIGURABLE);
}

void m_object_set_accessor_attrs(MObject* o, MValue key, MValue get,
                                 MValue set, uint8_t attrs) {
    for (uint32_t i = 0; i < o->accCount; i++) {
        if (m_key_eq(o->accs[i].key, key)) {
            /* spec replace semantics: defineProperty installs the pair
             * given, overwriting both sides. (The object literal's
             * `get x(){}` + `set x(v){}` merge lives one layer up, in the
             * VM's OP_OBJ_ACCESSOR arm.) */
            o->accs[i].get = get;
            o->accs[i].set = set;
            o->accs[i].attrs = attrs;
            return;
        }
    }
    if (o->accCount >= o->accCap) {
        uint32_t oldCap = o->accCap;
        o->accCap = o->accCap ? o->accCap * 2 : 4;
        o->accs = realloc(o->accs, sizeof(MAccessor) * o->accCap);
        if (!o->accs) m_fatal("out of memory");
        m_external_add((size_t)(o->accCap - oldCap) * sizeof(MAccessor));
    }
    uint32_t seq = o->seqNext++;
    for (uint32_t i = 0; i < o->count; i++)
        if (m_key_eq(o->props[i].key, key)) {
            seq = o->props[i].seq; /* redefine keeps the original slot */
            break;
        }
    MAccessor na = {key, get, set, attrs, seq, key_index_of(key)};
    uint32_t at = ordered_insert_pos_accs(o, &na);
    if (at == o->accCount) o->accs[o->accCount++] = na;
    else {
        memmove(&o->accs[at + 1], &o->accs[at],
                sizeof(MAccessor) * (o->accCount - at));
        o->accs[at] = na;
        o->accCount++;
    }
    /* purge the data twin only — m_object_delete would sweep the
     * accessor list too and remove the very pair installed above */
    MObject oShadow = {0}; (void)oShadow;
    for (uint32_t i = 0; i < o->count; i++) {
        if (m_key_eq(o->props[i].key, key)) {
            memmove(&o->props[i], &o->props[i + 1],
                    sizeof(MProp) * (o->count - i - 1));
            o->count--;
            break;
        }
    }
}

int m_enum_next(MObject* o, MEnumCursor* c, MEnumItem* it) {
    if (c->pi >= o->count && c->ai >= o->accCount) return 0;
    int takeProp;
    if (c->pi >= o->count) takeProp = 0;
    else if (c->ai >= o->accCount) takeProp = 1;
    else {
        MProp* pp = &o->props[c->pi];
        MAccessor* pa = &o->accs[c->ai];
        takeProp = key_before(pp->key, pp->idx, pp->seq, pa->key, pa->idx,
                              pa->seq);
    }
    if (takeProp) {
        it->key = o->props[c->pi].key;
        it->val = o->props[c->pi].val;
        it->acc = NULL;
        c->pi++;
    } else {
        it->key = o->accs[c->ai].key;
        it->val = M_UNDEFINED;
        it->acc = &o->accs[c->ai];
        c->ai++;
    }
    return 1;
}

/* engine-internal hidden keys ride the '\x01' prefix — a string-only
 * convention; symbol keys are never internal and never hidden keys */
static int key_is_internal(MValue key) {
    return m_is_string(key) && m_as_string(key)->units[0] == 0x01;
}
/* the hidden fn-typed "__proto__" slot — the wiring for a
 * function-typed [[Prototype]] (OP_SET_OBJ_PROTO plants the same
 * shape; the stratum family prototypes use it to chain to
 * %Function.prototype%, an MFn) — is a representation, not an own
 * property: it is filtered from the descriptor/enumeration surfaces
 * like any hidden key */
static int slot_is_fn_proto_wire(MObject* o, MValue key) {
    /* hidden wiring: an own slot whose attrs are exactly MP_PROTO_SLOT —
     * the flat model's fn/array-typed [[Prototype]] plant (val fn/arr) or
     * an intrinsic-delete tombstone (delete on a JS closure's length/
     * name, val undefined). Not an own property */
    if (!o || !m_is_string(key)) return 0;
    int isAcc = 0;
    uint8_t at = m_object_own_attrs(o, key, &isAcc);
    return !isAcc && at == MP_PROTO_SLOT;
}

/* the string-only enumeration surfaces (keys/values/entries/json/for-in
 * names): symbol-keyed own props skip per spec — gOPS is their surface */
static int key_enumerates(MObject* o, MValue key) {
    return m_is_string(key) && !key_is_internal(key) &&
           m_prop_enumerable(o, key);
}

MAccessor* m_object_find_accessor(MObject* o, MValue key) {
    for (uint32_t i = 0; i < o->accCount; i++) {
        if (m_key_eq(o->accs[i].key, key))
            return &o->accs[i];
    }
    return NULL;
}

MArray* m_array_new(void) {
    MArray* a = gc_alloc(GC_ARR, sizeof(MArray));
    if (!a) m_fatal("out of memory");
    a->len = 0;
    a->cap = 0;
    a->items = NULL;
    a->lenRO = 0; /* the descriptor tier's length-write flag */
    a->noExtend = 0; /* integrity levels: no new indices */
    a->idxAttrs = NULL; /* lazy per-index attribute map */
    a->named = NULL;    /* engine-minted named keys only (template objects) */
    return a;
}

/* — GetTemplateObject (spec 13.2.8.4) —
 * Elements: writable:false enumerable:true configurable:false (set per
 * index at mint); the raw lane identical without the 'raw' link; 'raw'
 * itself w:false e:false c:false; both arrays frozen (length included).
 * Sites are cached per realm — a mikro process is one realm; the cache
 * rides the TmplSite record on the root Program (OP_TMPL_SITE). */
MValue m_template_mint(VM* vm, TmplSite* site) {
    (void)vm;
    MArray* t = m_array_new();
    for (uint32_t i = 0; i < site->count; i++) {
        m_array_set(t, i, site->cooked[i]);
        arr_set_index_attrs(t, i, MP_ENUMERABLE);
    }
    MArray* raw = m_array_new();
    for (uint32_t i = 0; i < site->count; i++) {
        m_array_set(raw, i, site->raw[i]);
        arr_set_index_attrs(raw, i, MP_ENUMERABLE);
    }
    t->named = m_object_new();
    MValue rawv = m_arr_value(raw);
    MValue k = m_ptr_value(m_string_ascii("raw"));
    m_object_set(t->named, k, rawv);
    m_object_set_attrs(t->named, k, 0); /* w:false e:false c:false */
    arr_seal_bits(t, 1);
    arr_seal_bits(raw, 1);
    return m_arr_value(t);
}

/* — the for-in enumeration mint —
 *
 * for-in enumerates the whole prototype chain (own integer indices
 * ascending, then own string keys in creation order, per level — with a
 * key already enumerated at a more-derived level never re-yielded from
 * a base level). Additions during the loop never enter the snapshot; a
 * key deleted before its turn is not enumerated (the spec's enumeration
 * latitude; node 26 skips it). Symbols are not eligible string keys and
 * are never enumerated. The minted array is fresh and plain. */
static int for_in_seen(MArray* seen, MValue key) {
    for (uint32_t i = 0; i < seen->len; i++)
        if (m_string_eq(m_as_string(seen->items[i]), m_as_string(key)))
            return 1;
    return 0;
}
/* register a key at the nearest level of the chain: a key already
 * seen is shadowed and never yielded again. Returns 1 iff this level
 * owns the key (non-enumerable keys shadow enumerable ones). */
static int for_in_note(MArray* seen, MValue key) {
    if (for_in_seen(seen, key)) return 0;
    m_array_set(seen, seen->len, key);
    return 1;
}
/* emit one index of an array level, gated by the enumerability of its
 * own descriptor (spec [[Enumerable]]; the dense default is W|E|C).
 * idx_gate (set below an integer-indexed receiver) notes the key
 * without emitting it — node's for-in law for ta chains */
static void for_in_emit_index(MArray* a, uint32_t ix, MArray* out,
                              MArray* seen, int idx_gate) {
    MValue ik = m_ptr_value(m_number_string((double)ix));
    if (!for_in_note(seen, ik)) return;
    if (idx_gate) return;
    if (!(arr_index_attrs(a, ix) & MP_ENUMERABLE)) return;
    m_array_set(out, out->len, ik);
}
static void for_in_walk_obj(VM* vm, MObject* o, MArray* out, MArray* seen,
                            int idx_gate) {
    /* a String wrapper's own enumerable indices mint first, ascending */
    MValue objVal = m_obj_value(o);
    MString* sw = string_wrapper_str(objVal);
    if (sw) {
        for (uint32_t i = 0; i < sw->len; i++) {
            MValue ik = m_ptr_value(m_number_string((double)i));
            /* the synthesized indices are non-enumerable own — noted,
             * shadowed outward, never a property of the wrapper itself */
            if (for_in_note(seen, ik) && !idx_gate)
                m_array_set(out, out->len, ik);
        }
        /* the synthesized own "length" is noted (shadows outward) */
        for_in_note(seen, m_ptr_value(m_string_ascii("length")));
    }
    MEnumCursor ec = {0};
    MEnumItem it;
    while (m_enum_next(o, &ec, &it)) {
        if (!m_is_string(it.key)) continue;
        if (sw && (m_string_eq_ascii(m_as_string(it.key), "length") ||
                   str_index_bounded(sw, m_as_string(it.key)))) {
            /* noted at the wrapper level — shadowed outward, never a
             * property of the wrapper object itself */
            for_in_note(seen, it.key);
            continue;
        }
        uint32_t gix;
        if (idx_gate && m_key_to_index(it.key, &gix)) {
            /* below an integer-indexed receiver: canonical indices
             * are owned by the exotic law — noted, never emitted */
            for_in_note(seen, it.key);
            continue;
        }
        if (for_in_note(seen, it.key) && key_enumerates(o, it.key))
            m_array_set(out, out->len, it.key);
    }
    (void)vm;
}
static MValue for_in_proto_of(VM* vm, MValue v) {
    /* the unified [[GetPrototypeOf]] — fn faces chain to the
     * Function stratum (fpFn → Object.prototype → null) */
    if (m_is_obj(v) || m_is_fn(v) || m_is_arr(v) || m_is_string(v) ||
        m_is_number(v) || m_is_bool(v) || m_is_typedarray(v) ||
        m_is_buffer(v) || m_is_map(v) || m_is_set(v) || m_is_promise(v) ||
        m_is_arraybuffer(v) || m_is_dataview(v))
        return m_next_proto_value(vm, v);
    return M_NULL;
}
static int for_in_objecty(MValue v) {
    return m_is_obj(v) || m_is_fn(v) || m_is_arr(v) || m_is_string(v) ||
           m_is_number(v) || m_is_bool(v) || m_is_typedarray(v) ||
           m_is_buffer(v) || m_is_map(v) || m_is_set(v) || m_is_promise(v) ||
           m_is_arraybuffer(v) || m_is_dataview(v);
}
MValue m_for_in_keys(VM* vm, MValue coll) {
    MArray* out = m_array_new();
    MArray* seen = m_array_new();
    MValue cur = coll;
    /* node 26's for-in law below an integer-indexed receiver: levels
     * below a typed array never yield canonical-index keys (the spec's
     * latitude for chains containing an Integer-Indexed exotic object —
     * the receiver's own indices still mint) */
    int skipIdx = m_is_typedarray(coll);
    for (uint32_t depth = 0; depth < 64; depth++) {
        if (m_is_obj(cur)) {
            for_in_walk_obj(vm, m_as_obj(cur), out, seen,
                            skipIdx && depth > 0);
        } else if (m_is_arr(cur)) {
            MArray* a = m_as_arr(cur);
            /* integer lane: dense ∪ idxAttrs (descriptor/accessor
             * records — an accessor-defined index has no dense slot),
             * ascending, deduped — spec OwnPropertyKeys order */
            uint32_t* accIx = NULL;
            uint32_t nAcc = 0, accCap = 16;
            if (a->idxAttrs) {
                MEnumCursor ec = {0};
                MEnumItem it;
                accIx = malloc(accCap * sizeof(uint32_t));
                while (m_enum_next(a->idxAttrs, &ec, &it)) {
                    if (!m_is_string(it.key)) continue;
                    uint32_t ix;
                    if (!m_key_to_index(it.key, &ix)) continue;
                    if (nAcc == accCap) {
                        accCap *= 2;
                        accIx = realloc(accIx, accCap * sizeof(uint32_t));
                    }
                    accIx[nAcc++] = ix;
                }
                if (nAcc > 1) {
                    for (uint32_t k = 1; k < nAcc; k++) {
                        uint32_t v = accIx[k], j = k;
                        while (j > 0 && accIx[j - 1] > v) {
                            accIx[j] = accIx[j - 1];
                            j--;
                        }
                        accIx[j] = v;
                    }
                    uint32_t w = 0;
                    for (uint32_t k = 0; k < nAcc; k++)
                        if (k == 0 || accIx[k] != accIx[k - 1])
                            accIx[w++] = accIx[k];
                    nAcc = w;
                }
            }
            uint32_t i = 0, ai = 0;
            while (i < a->len || ai < nAcc) {
                if (ai < nAcc && (i >= a->len || accIx[ai] < i)) {
                    for_in_emit_index(a, accIx[ai++], out, seen,
                                      skipIdx && depth > 0);
                    continue;
                }
                uint32_t curIx = i;
                if (ai < nAcc && accIx[ai] == i) ai++;
                if (a->items[i] != M_HOLE ||
                    (a->idxAttrs &&
                     (m_object_find(a->idxAttrs,
                                     m_ptr_value(m_number_string((double)i))) ||
                      m_object_find_accessor(a->idxAttrs,
                                     m_ptr_value(m_number_string((double)i))))))
                    for_in_emit_index(a, curIx, out, seen,
                                      skipIdx && depth > 0);
                i++;
            }
            free(accIx);
            if (a->named) /* the named own layer */
                for_in_walk_obj(vm, a->named, out, seen,
                                skipIdx && depth > 0);
            /* the own non-enumerable "length" is noted at every array
             * level — node's shadowing law: it shadows an inherited
             * enumerable "length" from every base level */
            for_in_note(seen, m_ptr_value(m_string_ascii("length")));
        } else if (m_is_string(cur)) {
            MString* str = m_as_string(cur);
            int gate = skipIdx && depth > 0;
            for (uint32_t i = 0; i < str->len; i++) {
                MValue ik = m_ptr_value(m_number_string((double)i));
                if (for_in_note(seen, ik) && !gate)
                    m_array_set(out, out->len, ik);
            }
            /* own non-enumerable "length" noted (shadows outward) */
            for_in_note(seen, m_ptr_value(m_string_ascii("length")));
        } else if (m_is_typedarray(cur)) {
            MTypedArray* t = m_as_typedarray(cur);
            int gate = skipIdx && depth > 0;
            for (uint32_t i = 0; i < t->length; i++) {
                MValue ik = m_ptr_value(m_number_string((double)i));
                if (for_in_note(seen, ik) && !gate)
                    m_array_set(out, out->len, ik);
            }
            if (t->named) /* the named own layer */
                for_in_walk_obj(vm, t->named, out, seen, gate);
        } else if (m_is_arraybuffer(cur) || m_is_dataview(cur)) {
            /* no integer lane — every own key lives on the named layer */
            MObject* named = m_is_arraybuffer(cur)
                ? m_as_arraybuffer(cur)->named
                : m_as_dataview(cur)->named;
            if (named) for_in_walk_obj(vm, named, out, seen,
                                       skipIdx && depth > 0);
        } else if (m_is_fn(cur)) {
            FnProp* p = fnprops_find(m_as_fn(cur));
            if (p && p->props) for_in_walk_obj(vm, p->props, out, seen,
                                               skipIdx && depth > 0);
            /* the own non-enumerable "length"/"name" noted (shadow
             * outward — node's law) */
            for_in_note(seen, m_ptr_value(m_string_ascii("length")));
            for_in_note(seen, m_ptr_value(m_string_ascii("name")));
        } else if (m_is_promise(cur)) {
            MObject* named = m_as_promise(cur)->named; /* the carrier */
            if (named) for_in_walk_obj(vm, named, out, seen,
                                       skipIdx && depth > 0);
        }
        MValue nxt = for_in_proto_of(vm, cur);
        if (!for_in_objecty(nxt)) break;
        cur = nxt;
    }
    return m_arr_value(out);
}
/* the live-deletion skip's HasProperty: does `key` still resolve
 * anywhere on the chain (any attribute — the skip only asks
 * existence)? */
static int has_own_now(VM* vm, MValue v, MValue key) {
    if (m_is_obj(v)) {
        MObject* o = m_as_obj(v);
        /* a String wrapper's exotic indices are computed, not props */
        MString* sw = string_wrapper_str(m_obj_value(o));
        if (sw) {
            uint32_t ix = key_index_of(key);
            if (ix != IDX_NONE && ix < sw->len) return 1;
        }
        return m_object_find(o, key) != NULL ||
               m_object_find_accessor(o, key) != NULL;
    }
    if (m_is_arr(v)) {
        MArray* a = m_as_arr(v);
        uint32_t ix = key_index_of(key);
        if (ix == IDX_NONE) {
            if (a->named &&
                (m_object_find(a->named, key) != NULL ||
                 m_object_find_accessor(a->named, key) != NULL))
                return 1;
            if (a->idxAttrs)
                return m_object_find_accessor(a->idxAttrs, key) != NULL;
            return 0;
        }
        if (ix < a->len && a->items[ix] != M_HOLE) return 1;
        if (a->idxAttrs)
            return m_object_find_accessor(a->idxAttrs, key) != NULL;
        return 0;
    }
    if (m_is_string(v)) {
        MString* str = m_as_string(v);
        uint32_t ix = key_index_of(key);
        return ix != IDX_NONE && ix < str->len;
    }
    if (m_is_typedarray(v)) {
        MTypedArray* t = m_as_typedarray(v);
        uint32_t ix = key_index_of(key);
        if (ix != IDX_NONE && ix < t->length) return 1;
        return t->named &&
               (m_object_find(t->named, key) != NULL ||
                m_object_find_accessor(t->named, key) != NULL);
    }
    if (m_is_arraybuffer(v) || m_is_dataview(v)) {
        MObject* named = m_is_arraybuffer(v) ? m_as_arraybuffer(v)->named
                                             : m_as_dataview(v)->named;
        return named && (m_object_find(named, key) != NULL ||
                         m_object_find_accessor(named, key) != NULL);
    }
    if (m_is_fn(v)) {
        FnProp* p = fnprops_find(m_as_fn(v));
        return p && p->props &&
               (m_object_find(p->props, key) != NULL ||
                m_object_find_accessor(p->props, key) != NULL);
    }
    if (m_is_promise(v)) {
        MObject* named = m_as_promise(v)->named;
        return named &&
               (m_object_find(named, key) != NULL ||
                m_object_find_accessor(named, key) != NULL);
    }
    (void)vm;
    return 0; /* buffers/maps/sets carry no enumerable own string keys */
}
int m_has_prop_chain(VM* vm, MValue coll, MValue key) {
    MValue cur = coll;
    for (uint32_t depth = 0; depth < 64; depth++) {
        if (has_own_now(vm, cur, key)) return 1;
        cur = for_in_proto_of(vm, cur);
        if (!for_in_objecty(cur)) break;
    }
    return 0;
}

int m_prop_enumerable(MObject* o, MValue key) {
    if (o->isArgsCube && m_is_string(key)) {
        MString* k = m_as_string(key);
        if (k->len == 6 &&
            (m_string_eq_ascii(k, "length") || m_string_eq_ascii(k, "callee")))
            return 0; /* own, readable, gOPN-visible — never enumerated */
    }
    /* the descriptor tier's real bit */
    MValue* slot = m_object_find(o, key);
    if (slot) {
        uint32_t kh = m_key_hash(key);
        for (uint32_t i = 0; i < o->count; i++)
            if (m_key_hash(o->props[i].key) == kh &&
                m_key_eq(o->props[i].key, key))
                return (o->props[i].attrs & MP_ENUMERABLE) != 0;
    }
    MAccessor* acc = m_object_find_accessor(o, key);
    if (acc) return (acc->attrs & MP_ENUMERABLE) != 0;
    return 1;
}

uint8_t m_object_own_attrs(MObject* o, MValue key, int* isAcc) {
    *isAcc = 0;
    MAccessor* acc = m_object_find_accessor(o, key);
    if (acc) {
        *isAcc = 1;
        return acc->attrs;
    }
    uint32_t kh = m_key_hash(key);
    for (uint32_t i = 0; i < o->count; i++)
        if (m_key_hash(o->props[i].key) == kh &&
            m_key_eq(o->props[i].key, key))
            return o->props[i].attrs;
    return 0;
}

MValue* m_object_find(MObject* o, MValue key) {
    uint32_t kh = m_key_hash(key);
    for (uint32_t i = 0; i < o->count; i++) {
        MValue ik = o->props[i].key;
        if (m_key_hash(ik) == kh && m_key_eq(ik, key))
            return &o->props[i].val;
    }
    return NULL;
}

void m_object_set(MObject* o, MValue key, MValue val) {
    /* CreateDataProperty semantics: a data define removes a same-named
     * accessor pair (a name is data or accessor — never both) */
    uint32_t inheritSeq = 0xFFFFFFFFu; /* a redefinition keeps its slot */
    for (uint32_t i = 0; i < o->accCount; i++) {
        if (m_key_eq(o->accs[i].key, key)) {
            inheritSeq = o->accs[i].seq;
            memmove(&o->accs[i], &o->accs[i + 1],
                    sizeof(MAccessor) * (o->accCount - i - 1));
            o->accCount--;
            break;
        }
    }
    MValue* slot = m_object_find(o, key);
    if (slot) {
        *slot = val;
        return; /* CreateDataProperty keeps W|E|C set on the survivor */
    }
    if (o->count >= o->cap) {
        uint32_t oldCap = o->cap;
        o->cap = o->cap ? o->cap * 2 : 8;
        o->props = realloc(o->props, sizeof(MProp) * o->cap);
        if (!o->props) m_fatal("out of memory");
        m_external_add((size_t)(o->cap - oldCap) * sizeof(MProp));
    }
    uint32_t seq = inheritSeq;
    if (seq == 0xFFFFFFFFu) seq = o->seqNext++;
    MProp np = {key, val, MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE, seq,
                key_index_of(key)};
    uint32_t at = ordered_insert_pos_props(o, &np);
    if (at == o->count) o->props[o->count++] = np;
    else {
        memmove(&o->props[at + 1], &o->props[at],
                sizeof(MProp) * (o->count - at));
        o->props[at] = np;
        o->count++;
    }
}

/* the fn-typed [[Prototype]] plant: like CreateDataProperty but the
 * slot carries MP_PROTO_SLOT so the reporting laws (m_next_proto_value
 * / setPrototypeOf's replacement scan) can tell a model prototype from
 * an ordinary data property of the same name */
void m_object_set_proto_slot(MObject* o, MValue key, MValue val) {
    m_object_set(o, key, val);
    uint32_t kh = m_key_hash(key);
    for (uint32_t i = 0; i < o->count; i++) {
        if (m_key_hash(o->props[i].key) == kh &&
            m_key_eq(o->props[i].key, key)) {
            /* spec/node: an own "__proto__" slot planted for the flat
             * model's fn/array-typed [[Prototype]] is invisible to own-key
             * reports (neither enumerable, writable nor configurable) —
             * the same shape the OP_SET_OBJ_PROTO literal plant uses */
            o->props[i].attrs = MP_PROTO_SLOT;
            return;
        }
    }
}

MValue m_object_get(MObject* o, MValue key) {
    MValue* slot = m_object_find(o, key);
    return slot ? *slot : M_UNDEFINED;
}

/* remove an own property, keeping insertion order of the survivors
 * (spec: the remaining properties keep their relative order). 1 = removed. */
int m_object_delete(MObject* o, MValue key) {
    /* a name is either data or accessor: deleting the name removes both
     * shapes' records (the data loop below plus the accessor sweep) */
    for (uint32_t i = 0; i < o->accCount; i++) {
        if (m_key_eq(o->accs[i].key, key)) {
            memmove(&o->accs[i], &o->accs[i + 1],
                    sizeof(MAccessor) * (o->accCount - i - 1));
            o->accCount--;
            break;
        }
    }
    uint32_t kh = m_key_hash(key);
    for (uint32_t i = 0; i < o->count; i++) {
        MValue ik = o->props[i].key;
        if (m_key_hash(ik) == kh && m_key_eq(ik, key)) {
            memmove(&o->props[i], &o->props[i + 1],
                    sizeof(MProp) * (o->count - i - 1));
            o->count--;
            return 1;
        }
    }
    return 0;
}

MValue m_array_get(MArray* a, uint32_t i) {
    if (i >= a->len) return M_UNDEFINED;
    return a->items[i] == M_HOLE ? M_UNDEFINED : a->items[i]; /* the read
        gateway: elisions read as undefined everywhere, never raw */
}

int m_array_has(MArray* a, uint32_t i) {
    return i < a->len && a->items[i] != M_HOLE;
}

void m_array_set(MArray* a, uint32_t i, MValue v) {
    if (i >= a->len) m_array_resize(a, i + 1);
    a->items[i] = v;
}

void m_array_resize(MArray* a, uint32_t len) {
    if (len > a->cap) {
        if (len > ARRAY_MAX_LEN)
            m_fatal("array length exceeds profile bound");
        size_t cap = a->cap ? a->cap : 8;
        size_t want = len;
        while (cap < want) cap *= 2; /* size_t: never wraps */
        if (cap > (size_t)ARRAY_MAX_LEN) cap = ARRAY_MAX_LEN;
        a->items = realloc(a->items, sizeof(MValue) * cap);
        if (!a->items) m_fatal("out of memory");
        m_external_add((size_t)(cap - a->cap) * sizeof(MValue));
        a->cap = cap;
    }
    for (uint32_t i = a->len; i < len; i++) a->items[i] = M_HOLE; /* spec:
        growth leaves holes; creators that want dense zeros write them */
    if (len < a->len && a->idxAttrs) {
        /* spec ArraySetLength: shrinking deletes own elements from the
         * top — the index descriptor/accessor records go with them
         * (the reverse/length-get_if_present rows demand it) */
        for (uint32_t i = len; i < a->len; i++) {
            char ib[16];
            uint32_t li = i;
            arr_index_count(ib, sizeof ib, li);
            m_object_delete(a->idxAttrs,
                            m_ptr_value(m_string_new(ib,
                                         (uint32_t)strlen(ib))));
        }
    }
    a->len = len; /* truncation is implicit: shorter len drops the tail */
}

/* canonical array index, per the spec's array index definition */
int m_key_to_index(MValue key, uint32_t* out) {
    if (m_is_sym(key)) return 0; /* symbols are never array indices */
    if (m_is_number(key)) {
        double d = m_as_double(key);
        if (isnan(d) || d < 0 || d != trunc(d) || d >= 4294967295.0) return 0;
        *out = (uint32_t)d;
        return 1;
    }
    if (m_is_string(key)) {
        MString* s = m_as_string(key);
        if (s->len == 0 || s->len > 10) return 0;
        uint64_t acc = 0;
        for (uint32_t i = 0; i < s->len; i++) {
            uint16_t c = s->units[i];
            if (c < '0' || c > '9') return 0;
            acc = acc * 10 + (uint64_t)(c - '0');
        }
        if (acc >= 4294967295ull) return 0;
        if (s->len > 1 && s->units[0] == '0') return 0; /* "01" isn't canonical */
        *out = (uint32_t)acc;
        return 1;
    }
    return 0;
}

/* — ToString pieces (spec) — */

/* Array.prototype.join semantics; null/undefined become the empty string,
 * but separators appear for every position, so holes keep their commas.
 * 16-bit tier: the buffer holds code units (concat semantics, per spec) */
MString* m_array_join_string(MArray* a, const char* sep) {
    size_t cap = 32, len = 0;
    uint16_t* buf = malloc(cap * sizeof(uint16_t));
    if (!buf) m_fatal("out of memory");
    size_t sepLen = strlen(sep);
    for (uint32_t i = 0; i < a->len; i++) {
        if (i > 0) { /* separator before every element but the first */
            while (len + sepLen + 1 > cap) cap *= 2;
            buf = realloc(buf, cap * sizeof(uint16_t));
            if (!buf) m_fatal("out of memory");
            for (size_t k = 0; k < sepLen; k++) buf[len + k] = (uint16_t)(unsigned char)sep[k];
            len += sepLen;
        }
        MValue v = a->items[i];
        if (v == M_UNDEFINED || v == M_NULL || v == M_HOLE) continue; /* empty */
        MString* s = m_value_string(v); /* spec ToString for the element */
        while (len + s->len + 1 > cap) cap *= 2;
        buf = realloc(buf, cap * sizeof(uint16_t));
        if (!buf) m_fatal("out of memory");
        memcpy(buf + len, s->units, (size_t)s->len * sizeof(uint16_t));
        len += s->len;
    }
    MString* out = m_string_units(buf, (uint32_t)len);
    free(buf);
    return out;
}

/* — console-style inspection — */

static void ins_need(Inspect* is, size_t n) {
    if (is->len + n + 1 > is->cap) {
        while (is->len + n + 1 > is->cap) is->cap *= 2;
        is->buf = realloc(is->buf, is->cap);
        if (!is->buf) m_fatal("out of memory");
    }
}
static void ins_lit(Inspect* is, const char* s) {
    size_t n = strlen(s);
    ins_need(is, n);
    memcpy(is->buf + is->len, s, n);
    is->len += n;
}
static void ins_str(Inspect* is, const char* s, size_t n) {
    ins_need(is, n);
    memcpy(is->buf + is->len, s, n);
    is->len += n;
}
static int cycle_check(Inspect* is, void* p) {
    for (uint32_t i = 0; i < is->nseen; i++)
        if (is->seen[i] == p) return 1;
    if (is->nseen < 64) is->seen[is->nseen++] = p;
    return 0;
}
static void cycle_pop(Inspect* is) {
    if (is->nseen) is->nseen--;
}


/* node's inspect key law : a key renders raw only when it is
 * identifier-shaped — letter/_ then alnum/_ (node quotes keys containing
 * $: {$ok: 1} prints {'$ok': 1}; probed node 26) */
static int m_key_is_identifier(MString* k) {
    if (k->len == 0) return 0;
    uint16_t c0 = k->units[0];
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z') ||
          c0 == '_'))
        return 0;
    for (uint32_t i = 1; i < k->len; i++) {
        uint16_t c = k->units[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }
    return 1;
}

/* strings render quoted, with the minimal escapes needed to match node.
 * Quote selection is node's law : single quotes by default; a
 * string containing ' but no " flips to double quotes unescaped */
static void inspect_string(Inspect* is, MString* s) {
    /* 16-bit tier: quotes/escapes render per-unit, everything else
     * emits its UTF-8 form (inspect ends in a boundary decode) */
    uint16_t q = '\'';
    int hasApo = 0, hasQuo = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        if (s->units[i] == '\'') hasApo = 1;
        if (s->units[i] == '"') hasQuo = 1;
    }
    if (hasApo && !hasQuo) q = '"';
    char qc[1] = {(char)q};
    ins_str(is, qc, 1);
    for (uint32_t i = 0; i < s->len; i++) {
        uint16_t u = s->units[i];
        if ((u == '\'' && q == '\'') || u == '\\') {
            char tmp[2] = {'\\', (char)u};
            ins_str(is, tmp, 2);
        } else if (u == '\n') {
            ins_lit(is, "\\n");
        } else if (u == '\t') {        /*  node's control-char
                                        * escape law (seed 18's tab) —
                                        * shorthands t/r/b/f, \xHH for the
                                        * rest below 0x20 and del itself */
            ins_lit(is, "\\t");
        } else if (u == '\r') {
            ins_lit(is, "\\r");
        } else if (u == '\b') {
            ins_lit(is, "\\b");
        } else if (u == '\f') {
            ins_lit(is, "\\f");
        } else if (u < 0x20 || u == 0x7F) {
            char tmp[5];
            snprintf(tmp, sizeof tmp, "\\x%02X", u);
            ins_str(is, tmp, 4);
        } else if (u < 0x80) {
            char tmp[1] = {(char)u};
            ins_str(is, tmp, 1);
        } else {
            uint32_t j = i;
            uint32_t cp = 0xFFFFFFFFu;
            if (u >= 0xD800 && u <= 0xDBFF && i + 1 < s->len &&
                s->units[i + 1] >= 0xDC00 && s->units[i + 1] <= 0xDFFF) {
                cp = 0x10000 + ((u - 0xD800) << 10) + (s->units[i + 1] - 0xDC00);
                i++;
            } else if (u >= 0xD800 && u <= 0xDFFF) {
                char tmp[8];
                snprintf(tmp, sizeof tmp, "\\u%04x", u);
                ins_lit(is, tmp);
                (void)j;
                continue;
            } else if (u < 0x800 && u >= 0x80) {
                cp = u;
            } else {
                cp = u; /* 0x800..0xFFFF minus surrogates */
            }
            char enc[4];
            int n = 0;
            if (cp < 0x800) {
                enc[n++] = (char)(0xC0 | (cp >> 6));
                enc[n++] = (char)(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                enc[n++] = (char)(0xE0 | (cp >> 12));
                enc[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                enc[n++] = (char)(0x80 | (cp & 0x3F));
            } else {
                enc[n++] = (char)(0xF0 | (cp >> 18));
                enc[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                enc[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                enc[n++] = (char)(0x80 | (cp & 0x3F));
            }
            ins_str(is, enc, (size_t)n);
        }
    }
    ins_str(is, qc, 1);
}

/* append a string's units: ASCII units one byte each; the rest in
 * their UTF-8 form (the final boundary decode renders them) */
static void ins_units(Inspect* is, const uint16_t* u, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = u[i];
        if (c < 0x80) {
            char tmp[1] = {(char)c};
            ins_str(is, tmp, 1);
        } else if (c < 0x800) {
            char tmp[2] = {(char)(0xC0 | (c >> 6)), (char)(0x80 | (c & 0x3F))};
            ins_str(is, tmp, 2);
        } else {
            char tmp[3] = {(char)(0xE0 | (c >> 12)),
                           (char)(0x80 | ((c >> 6) & 0x3F)),
                           (char)(0x80 | (c & 0x3F))};
            ins_str(is, tmp, 3);
        }
    }
}

/* append Buffer payload bytes raw (unit-per-byte values); the tail
 * decode of inspect renders invalid utf8 as replacement, exactly the
 * old world's behavior */
static void ins_bytes_units(Inspect* is, const uint16_t* u, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        char tmp[1] = {(char)(u[i] & 0xFF)};
        ins_str(is, tmp, 1);
    }
}

void inspect_value(VM* vm, Inspect* is, MValue v, int depth) {
    /* node's console truncation (the b4+b5 ladder): containers
     * expand at depths 0-2 and truncate to [Object]/[Array] (marker by
     * own kind) at depth 3+; scalars always render, at any depth. */
    if (m_is_string(v)) {
        inspect_string(is, m_as_string(v));
        return;
    }
    if (m_is_number(v)) {
        MString* s = m_number_string(m_as_double(v));
        ins_units(is, s->units, s->len);
        return;
    }
    if (m_is_fn(v)) {
        const char* n = m_fn_name(m_as_fn(v));
        if (n && n[0]) {
            ins_lit(is, "[Function: ");
            ins_lit(is, n);
            ins_lit(is, "]");
        } else {
            ins_lit(is, "[Function (anonymous)]");
        }
        return;
    }
    if (m_is_set(v)) {
        MSet* st = m_as_set(v);
        if (st->weak) {
            ins_lit(is, "WeakSet { <items unknown> }"); /* node's literal */
            return;
        }
        if (depth > 2) {
            ins_lit(is, "[Set]"); /* node's own-kind truncation (b9) */
            return;
        }
        if (cycle_check(is, st)) {
            ins_lit(is, "[Circular]");
            return;
        }
        char n[32];
        int hl = snprintf(n, sizeof n, "Set(%u)", st->len);
        ins_str(is, n, (uint32_t)hl);
        if (st->len == 0) {
            ins_lit(is, " {}"); /* node: no space when empty */
            cycle_pop(is);
            return;
        }
        ins_lit(is, " { ");
        for (uint32_t i = 0; i < st->len; i++) {
            if (i) ins_lit(is, ", ");
            inspect_value(vm, is, m_set_at(st, i), depth + 1);
        }
        ins_lit(is, " }");
        cycle_pop(is);
        return;
    }
    if (m_is_map(v)) {
        MMap* mp = m_as_map(v);
        if (mp->weak) {
            ins_lit(is, "WeakMap { <items unknown> }"); /* node's literal */
            return;
        }
        if (depth > 2) {
            ins_lit(is, "[Map]"); /* node's own-kind truncation (b9) */
            return;
        }
        if (cycle_check(is, mp)) {
            ins_lit(is, "[Circular]");
            return;
        }
        char n[32];
        int hl = snprintf(n, sizeof n, "Map(%u)", mp->len);
        ins_str(is, n, (uint32_t)hl);
        if (mp->len == 0) {
            ins_lit(is, " {}"); /* node: no space when empty */
            cycle_pop(is);
            return;
        }
        ins_lit(is, " { ");
        for (uint32_t i = 0; i < mp->len; i++) {
            if (i) ins_lit(is, ", ");
            inspect_value(vm, is, mp->keys[i], depth + 1);
            ins_lit(is, " => ");
            inspect_value(vm, is, mp->vals[i], depth + 1);
        }
        ins_lit(is, " }");
        cycle_pop(is);
        return;
    }
    if (m_is_buffer(v)) {
        ins_lit(is, "<Buffer ");
        ins_bytes_units(is, m_as_buffer(v)->data->units,
                        m_as_buffer(v)->data->len < 24 ? m_as_buffer(v)->data->len : 24);
        ins_lit(is, m_as_buffer(v)->data->len > 24 ? "\xe2\x80\xa6>" : ">");
        return;
    }
    if (m_is_date(v)) {
        ins_lit(is, "[object Date]");
        return;
    }
    if (m_is_promise(v)) {
        ins_lit(is, "[object Promise]");
        return;
    }
    if (m_is_hash(v)) {
        ins_lit(is, "[object Hash]");
        return;
    }
    if (m_is_obj(v) && m_as_obj(v)->isErrorObject) {
        /* node's inspect renders errors `Name: message` — at any depth
         * (the depth budget spares them: {a:{b:{c: Error: x}}} prints
         * the error) — and never as a prop walk. A missing
         * or empty message renders the bare name; the name defaults to
         * "Error" when absent or non-string. A console render has no
         * stack line (mikro's slice has no stack traces). */
        MObject* eo = m_as_obj(v);
        MValue nameV = m_object_get(eo, m_ptr_value(m_key_ascii("name")));
        if (m_is_string(nameV)) {
            ins_bytes_units(is, m_as_string(nameV)->units,
                            m_as_string(nameV)->len);
        } else {
            ins_lit(is, "Error");
        }
        MValue msgV = m_object_get(eo, m_ptr_value(m_key_ascii("message")));
        if (m_is_string(msgV) && m_as_string(msgV)->len > 0) {
            ins_lit(is, ": ");
            ins_bytes_units(is, m_as_string(msgV)->units,
                            m_as_string(msgV)->len);
        }
        return;
    }
    if (m_is_arr(v)) {
        if (depth > 2) {
            /* node renders empty containers in full at any
             * depth (the truncation only budgets non-empty bodies) */
            if (m_as_arr(v)->len == 0) {
                ins_lit(is, "[]");
                return;
            }
            ins_lit(is, "[Array]");
            return;
        }
        MArray* a = m_as_arr(v);
        if (cycle_check(is, a)) {
            ins_lit(is, "[Circular]");
            return;
        }
        if (a->len == 0) {
            ins_lit(is, "[]");
            cycle_pop(is);
            return;
        }
        ins_lit(is, "[ ");
        for (uint32_t i = 0; i < a->len; i++) {
            if (i) ins_lit(is, ", ");
            if (a->items[i] == M_HOLE) {
                /* node's console face: elision runs render as
                 * `<N empty items>` (hasOwn/in stay the identity oracle) */
                uint32_t holes = 1;
                while (i + 1 < a->len && a->items[i + 1] == M_HOLE) {
                    holes++;
                    i++;
                }
                char hb[40];
                snprintf(hb, sizeof hb, "<%u empty item%s>",
                         holes, holes == 1 ? "" : "s");
                ins_lit(is, hb);
            } else {
                inspect_value(vm, is, a->items[i], depth + 1);
            }
        }
        ins_lit(is, " ]");
        cycle_pop(is);
        return;
    }
    if (m_is_obj(v)) {
        /* the regex faces (fuzzer seed 2/7): node renders a
         * regex as its literal form /source/flags — the generator-face
         * walk below never fired for them because the face's own
         * enumerable-looking props leaked the generic object render */
        if (is_regexp_obj(vm, m_as_obj(v))) {
            MString* srcM = face_rx_source(m_as_obj(v));
            MString* flgM = regexp_original_flags_string(v);
            ins_lit(is, "/");
            ins_units(is, srcM->units, srcM->len);
            ins_lit(is, "/");
            ins_units(is, flgM->units, flgM->len);
            return;
        }
        /* the generator faces : node's markers — Object [Generator] {}
         * and the async flavor's Object [AsyncGenerator] {} (the faces own
         * nothing enumerable; the state rides hidden) */
        {
            extern struct MGenerator* m_gen_node_of(MValue face);
            extern int m_gen_is_async(struct MGenerator* g);
            struct MGenerator* fg = m_gen_node_of(v);
            if (fg) {
                ins_lit(is, m_gen_is_async(fg)
                          ? "Object [AsyncGenerator] {}"
                          : "Object [Generator] {}");
                return;
            }
        }
        /* node's console faces for the weak tier — WeakRef { }
         * and FinalizationRegistry { } (the state rides hidden and
         * the faces own nothing visible, like the generator faces) */
        {
            extern struct MWRefRec* m_wref_node_of(MValue face);
            extern struct MFRegRec* m_freg_node_of(MValue face);
            if (m_wref_node_of(v)) { ins_lit(is, "WeakRef {}"); return; }
            if (m_freg_node_of(v)) {
                ins_lit(is, "FinalizationRegistry {}");
                return;
            }
        }
        if (depth > 2) {
            MObject* eo = m_as_obj(v);
            uint32_t shown = 0;
            for (uint32_t i = 0; i < eo->count; i++) { /* hidden \x01 never */
                if (m_is_string(eo->props[i].key) &&
                    m_as_string(eo->props[i].key)->len &&
                    m_as_string(eo->props[i].key)->units[0] == 0x01)
                    continue;
                shown = 1;
                break;
            }
            if (!shown && eo->accCount == 0) { /* node renders {} at depth */
                ins_lit(is, "{}");
                return;
            }
            ins_lit(is, "[Object]");
            return;
        }
        MObject* o = m_as_obj(v);        if (cycle_check(is, o)) {
            ins_lit(is, "[Circular]");
            return;
        }
        /* the visible load: -internal slots never render (generator
         * state, iterator indexes, emitter bookkeeping), so a carrier
         * whose every slot is internal still shows the empty form */
        uint32_t nVisible = o->accCount;
        for (uint32_t i = 0; i < o->count; i++)
            if (!(m_is_string(o->props[i].key) &&
                  m_as_string(o->props[i].key)->units[0] == 0x01))
                nVisible++;
        if (nVisible == 0) {
            ins_lit(is, "{}");
            cycle_pop(is);
            return;
        }
        ins_lit(is, "{ ");
        uint32_t shown = 0;
        for (uint32_t i = 0; i < o->count; i++) {
            /* engine-internal \x01 slots never render (the generator
             * state, iterator indexes, event-emitter bookkeeping) */
            if (m_is_string(o->props[i].key) &&
                m_as_string(o->props[i].key)->units[0] == 0x01)
                continue;
            if (m_is_sym(o->props[i].key)) {
                /* symbol keys render as their 'Symbol(desc)' form */
                if (shown) ins_lit(is, ", ");
                char* r = m_str_utf8dup(m_value_string(o->props[i].key));
                ins_lit(is, r);
                ins_lit(is, ": ");
                inspect_value(vm, is, o->props[i].val, depth + 1);
                shown = 1;
                continue;
            }
            if (shown) ins_lit(is, ", ");
            MString* k = (MString*)m_as_ptr(o->props[i].key);
            /* node renders identifier-shaped keys raw and every
             * other key quoted (the numeric-like strings — '0', '2' —
             * borrowed inspect_string's whole quoting law) */
            if (m_key_is_identifier(k)) {
                ins_units(is, k->units, k->len);
            } else {
                inspect_string(is, k);
            }
            ins_lit(is, ": ");
            inspect_value(vm, is, o->props[i].val, depth + 1);
            shown = 1;
        }
        /* accessors render Node-style: the pair itself, never the
         * getter's value (util.inspect does not invoke getters) */
        for (uint32_t i = 0; i < o->accCount; i++) {
            if (i || shown) ins_lit(is, ", ");
            if (m_is_sym(o->accs[i].key)) {
                char* rr = m_str_utf8dup(m_value_string(o->accs[i].key));
                ins_lit(is, rr);
            } else {
                MString* ak = (MString*)m_as_ptr(o->accs[i].key);
                if (m_key_is_identifier(ak))
                    ins_units(is, ak->units, ak->len);
                else
                    inspect_string(is, ak);
            }
            ins_lit(is, ": ");
            if (o->accs[i].get != M_UNDEFINED &&
                o->accs[i].set != M_UNDEFINED)
                ins_lit(is, "[Getter/Setter]");
            else if (o->accs[i].get != M_UNDEFINED)
                ins_lit(is, "[Getter]");
            else
                ins_lit(is, "[Setter]");
        }
        ins_lit(is, " }");
        cycle_pop(is);
        return;
    }
    if (v == M_UNDEFINED) ins_lit(is, "undefined");
    else if (v == M_NULL) ins_lit(is, "null");
    else if (v == M_TRUE) ins_lit(is, "true");
    else if (v == M_FALSE) ins_lit(is, "false");
}


/* — Map instances — */

/* GetMethod for the @@symbol families (spec GetMethod/GetV): object and
 * functional matchers absorb the Get (accessors fire, abrupts propagate
 * raw); primitives skip the lookup entirely (the matcher rows demand the
 * accessor is never touched). Non-callable non-nullish matchers are
 * TypeErrors, per GetMethod. */
/* spec IsRegExp (7.2.8): ToBoolean(Get(O, @@match)) — any object/fn,
 * the Get fires accessors (abrupts propagate raw through the unwind);
 * non-objects are never regexps. The flat is_regexp_obj stays for the
 * engine paths (match/search/replace/inspect render) where a mikro
 * face is demanded, not an @@match-truthy object */
int is_regexp_value(VM* vm, MValue v) {
    if (!m_is_obj(v) && !m_is_fn(v)) return 0;
    MValue sk = sym_boot_symbol(vm, "match");
    if (sk != M_UNDEFINED) {
        MValue m = get_prop_key(vm, v, sk); /* abrupts propagate raw */
        /* spec IsRegExp: a present @@match decides outright —
         * ToBoolean, even a false (a face with @@match=false is not a
         * regexp for the refusal tests and the ctor identity law);
         * the brand is consulted only when @@match is absent */
        if (m != M_UNDEFINED) return m_truthy(m);
    }
    /* mikro faces carry no @@match gate — a real regex is a regexp
     * when @@match is absent */
    return m_is_obj(v) && is_regexp_obj(vm, m_as_obj(v));
}

MValue sym_matcher(VM* vm, MValue matcher, const char* sym,
                          const char* who) {
    if (!m_is_obj(matcher) && !m_is_fn(matcher)) return M_UNDEFINED;
    MValue sk = sym_boot_symbol(vm, sym);
    if (sk == M_UNDEFINED) return M_UNDEFINED;
    MValue fn = get_prop_key(vm, matcher, sk);
    if (fn == M_UNDEFINED || fn == M_NULL) return M_UNDEFINED;
    if (!m_is_fn(fn))
        m_throw_named(vm, "TypeError",
                      "String.prototype.%s called with a non-callable @@%s",
                      who, sym);
    return fn;
}

MValue scalar_to_string_arg(VM* vm, MValue v) {
    if (m_is_string(v)) return v;
    /* spec ToString of an argument — the full protocol (exceptions,
     * symbol poison); exceptions propagate raw through the unwind */
    return m_vm_to_string(vm, v);
}

/* node's TypeError text for a non-callable in a callback position:
 * undefined renders bare, null takes the
 * object prefix, numbers/booleans render ToString, strings render
 * JSON-quoted, symbols and objects drop the value (V8's argument rendering
 * refuses an unrepresentable tail) */
static void js_quote_into(char** out, const char* s) {
    *(*out)++ = '"';
    for (; *s; s++) {
        switch (*s) {
        case '"':  *(*out)++ = '\\'; *(*out)++ = '"';  break;
        case '\\': *(*out)++ = '\\'; *(*out)++ = '\\'; break;
        case '\n': *(*out)++ = '\\'; *(*out)++ = 'n';  break;
        case '\r': *(*out)++ = '\\'; *(*out)++ = 'r';  break;
        case '\t': *(*out)++ = '\\'; *(*out)++ = 't';  break;
        default: *(*out)++ = *s;
        }
    }
    *(*out)++ = '"';
}

void require_callback(VM* vm, MValue v) {
    if (m_is_fn(v)) return;
    if (v == M_UNDEFINED)
        m_throw_named(vm, "TypeError", "undefined is not a function");
    if (v == M_NULL)
        m_throw_named(vm, "TypeError", "object null is not a function");
    if (m_is_number(v))
        m_throw_named(vm, "TypeError", "number %s is not a function",
                      m_str_utf8dup(m_value_string(v)));
    if (m_is_string(v)) {
        char* raw = m_str_utf8dup(m_value_string(v));
        char* q = malloc(strlen(raw) * 2 + 4);
        if (!q) m_fatal("out of memory");
        char* w = q;
        js_quote_into(&w, raw);
        *w = 0;
        m_throw_named(vm, "TypeError", "string %s is not a function", q);
    }
    if (m_is_bool(v))
        m_throw_named(vm, "TypeError",
                      v == M_TRUE ? "boolean true is not a function"
                                  : "boolean false is not a function");
    if (m_is_sym(v))
        m_throw_named(vm, "TypeError", "symbol is not a function");
    m_throw_named(vm, "TypeError", "object is not a function");
}

/* ToBoolean for callback results comes from value.c (m_truthy) */

/* — the Object constructor: spec Object(x) — an object argument returns
 * itself, everything else a fresh object; construct mode keeps the
 * modeled plain-object shape (no proto root — {}'s truth) — */
static MValue native_object_ctor(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    /* spec 19.1.1.1 Object(value): null/undefined → a fresh ordinary
     * object; an Object argument returns itself (any object kind —
     * arrays, functions, containers, dates); a primitive boxes to its
     * wrapper (Object(5) instanceof Number) */
    MValue a = argc > 0 ? args[0] : M_UNDEFINED;
    int nullish = (a == M_UNDEFINED || a == M_NULL || a == M_HOLE);
    if (m_is_obj(a) || m_is_arr(a) || m_is_fn(a) || m_is_map(a) ||
        m_is_set(a) || m_is_buffer(a) || m_is_arraybuffer(a) ||
        m_is_typedarray(a) || m_is_dataview(a) || m_is_promise(a) ||
        m_is_hash(a) || m_is_cipher(a))
        return a;
    if (nullish) {
        if (m_vm_native_construct(vm) && m_is_obj(thisv)) return thisv;
        /* the Object() mint closes on the canonical carrier
         * (node: getPrototypeOf(Object()) === Object.prototype) */
        MObject* o = m_object_new();
        o->proto = m_object_proto_object();
        return m_obj_value(o);
    }
    /* primitives box : fresh wrappers on the kind prototype —
     * not the construct carrier (thisv's proto is Object.prototype,
     * spec ToObject ignores NewTarget for primitives) */
    return m_box_primitive(vm, a);
}
static const MNativeEntry kObjectCtorNatives[] = {
    {"Object", native_object_ctor},
};

/* the strict-mode arguments poison: Micro is a strict universe, so
 * `.callee` on an arguments object is an accessor whose both sides throw
 * Node-strict's exact TypeError — never a silent undefined read */
static MValue native_callee_guard(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
    m_throw_named(vm, "TypeError",
                  "'caller', 'callee', and 'arguments' properties may not "
                  "be accessed on strict mode functions or the arguments "
                  "objects for calls to them");
}
static const MNativeEntry kArgumentsGuardNatives[] = {
    {"calleeGuard", native_callee_guard},
};

/* — Object statics (this = the Object global; unused) — */

/* (fuzzer seeds 7/11): the ToObject statics refuse null and
 * undefined with node's exact text — Object.keys(null) answered []
 * before. Non-null primitives stay boxed-per-spec (empty key sets) */
static void require_coercible_arg(VM* vm, MValue v) {
    if (v == M_UNDEFINED || v == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
}



/* a live own record — hidden wiring (MP_PROTO_SLOT: proto links and the
 * intrinsic-delete tombstone) is not an own property */
static int live_own_record(MObject* props, MValue key) {
    if (m_object_find_accessor(props, key)) return 1;
    MValue* rec = m_object_find(props, key);
    if (!rec) return 0;
    int isAcc;
    uint8_t at = m_object_own_attrs(props, key, &isAcc);
    return !(!isAcc && at == MP_PROTO_SLOT);
}
/* the fn side-table spec order (spec 10.1.11.1 / OrdinaryOwnPropertyKeys
 * on a function): integer indices ascending, then string keys in creation
 * order — and the intrinsics length/name/prototype are minted at closure
 * creation, before any user own slot. The side table carries them only
 * when a user redefined them (DefineOwnProperty reconfigures the closure
 * creation records), so hoist the own intrinsic records to the head of
 * the string tail to keep node's order */
static void fn_hoist_intrinsics(MArray* keys) {
    static const char* const kIntrinsic[3] = { "length", "name", "prototype" };
    uint32_t n = keys->len;
    /* the integer lane leads — find the boundary to the string tail */
    uint32_t tail = 0;
    while (tail < n) {
        MValue k = keys->items[tail];
        uint32_t ix;
        if (!m_is_string(k) || !m_key_to_index(k, &ix)) break;
        tail++;
    }
    /* sweep the string tail: collect intrinsics in canonical order,
     * keep the rest in relative order, splice back */
    MValue hoist[3] = { M_UNDEFINED, M_UNDEFINED, M_UNDEFINED };
    MValue* rest = NULL;
    uint32_t nRest = 0, capRest = 0;
    for (uint32_t i = tail; i < n; i++) {
        MValue k = keys->items[i];
        int hit = -1;
        for (int j = 0; j < 3; j++)
            if (m_is_string(k) && m_string_eq_ascii(m_as_string(k), kIntrinsic[j])) {
                hit = j;
                break;
            }
        if (hit >= 0) {
            hoist[hit] = k;
            continue;
        }
        if (nRest == capRest) {
            capRest = capRest ? capRest * 2 : 16;
            rest = realloc(rest, capRest * sizeof(MValue));
        }
        rest[nRest++] = k;
    }
    uint32_t w = tail;
    for (int j = 0; j < 3; j++)
        if (hoist[j] != M_UNDEFINED) keys->items[w++] = hoist[j];
    for (uint32_t i = 0; i < nRest; i++) keys->items[w++] = rest[i];
    free(rest);
}


/* spec 10.4.3.9 [[OwnPropertyKeys]] for the String exotic: integer
 * indices ascending over (0..len-1) ∪ the own canonical numeric keys,
 * then "length", then every other own string key in creation order.
 * The intrinsic index properties already own 0..len-1 — an own record
 * at a bounded index reconfigures it and emits at its position. */
static void string_exotic_keys(MString* sw, MObject* ob, MArray* out,
                               int emit_length, int enumerable_only) {
    uint32_t* ext = NULL;
    uint32_t nExt = 0, capExt = 0;
    MValue* tail = NULL;
    uint32_t nTail = 0, capTail = 0;
    if (ob) {
        MEnumCursor ec = {0};
        MEnumItem it;
        /* one merged walk: data props and accessor pairs interleave in
         * creation order (strings only; gOPS owns symbols) */
        while (m_enum_next(ob, &ec, &it)) {
            if (!m_is_string(it.key) || key_is_internal(it.key)) continue;
            MString* k = m_as_string(it.key);
            if (m_string_eq_ascii(k, "length")) continue;
            if (enumerable_only && !key_enumerates(ob, it.key)) continue;
            uint32_t ix;
            if (m_key_to_index(it.key, &ix)) {
                if (ix < sw->len) continue; /* the intrinsic position */
                if (nExt == capExt) {
                    capExt = capExt ? capExt * 2 : 8;
                    ext = realloc(ext, capExt * sizeof(uint32_t));
                }
                ext[nExt++] = ix;
                continue;
            }
            if (nTail == capTail) {
                capTail = capTail ? capTail * 2 : 16;
                tail = realloc(tail, capTail * sizeof(MValue));
            }
            tail[nTail++] = it.key;
        }
        /* canonical order for the extended integer lane */
        for (uint32_t i = 1; i < nExt; i++) {
            uint32_t v = ext[i], j = i;
            while (j > 0 && ext[j - 1] > v) {
                ext[j] = ext[j - 1];
                j--;
            }
            ext[j] = v;
        }
    }
    for (uint32_t i = 0; i < (uint32_t)sw->len; i++)
        m_array_set(out, out->len, m_ptr_value(m_number_string((double)i)));
    for (uint32_t i = 0; i < nExt; i++)
        m_array_set(out, out->len,
                    m_ptr_value(m_number_string((double)ext[i])));
    if (emit_length)
        m_array_set(out, out->len, m_ptr_value(m_key_ascii("length")));
    for (uint32_t i = 0; i < nTail; i++)
        m_array_set(out, out->len, tail[i]);
    free(ext);
    free(tail);
}

static MValue native_object_keys(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    MArray* r = m_array_new();
    require_coercible_arg(vm, argc == 0 ? M_UNDEFINED : args[0]);
    if (m_is_fn(args[0])) {
        /* fn receivers (class statics): the props side-object's keys,
         * accessors included */
        FnProp* p = fnprops_find(m_as_fn(args[0]));
        if (p && p->props) {
            MValue sub[1] = {m_obj_value(p->props)};
            MArray* subKeys = m_as_arr(native_object_keys(vm, thisv, sub, 1));
            fn_hoist_intrinsics(subKeys);
            return m_arr_value(subKeys);
        }
    } else if (m_is_obj(args[0])) {
        MObject* o = m_as_obj(args[0]);
        MString* sw = string_wrapper_str(args[0]);
        if (sw) { /* String exotic: the integer lane merges the own
                    * uncapped numeric indices, ascending (spec 10.4.3.9) */
            string_exotic_keys(sw, o, r, 0, 1);
        } else {
            MEnumCursor ec = {0};
            MEnumItem it;
            /* one merged walk: data props and accessor pairs interleave
             * in creation order (strings only; gOPS owns symbols) */
            while (m_enum_next(o, &ec, &it))
                if (key_enumerates(o, it.key))
                    m_array_set(r, r->len, it.key);
        }
    } else if (m_is_promise(args[0])) {
        MPromise* p = m_as_promise(args[0]);
        if (p->named) { /* the carrier own enumerable string keys */
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(p->named, &ec, &it)) {
                if (!m_is_string(it.key)) continue;
                if (key_enumerates(p->named, it.key))
                    m_array_set(r, r->len, it.key);
            }
        }
    } else if (m_is_arr(args[0])) {
        MArray* a = m_as_arr(args[0]);
        /* integer lane: canonical numeric indices ascending — dense
         * ∪ idxAttrs descriptor/accessor records (an accessor-defined
         * index can exist without a dense slot) */
        uint32_t* accIx = NULL;
        uint32_t nAcc = 0, accCap = 16;
        if (a->idxAttrs) {
            accIx = malloc(accCap * sizeof(uint32_t));
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(a->idxAttrs, &ec, &it)) {
                /* data records ride props, accessors ride accs — the
                 * cursor merges both in spec order */
                if (!m_is_string(it.key)) continue;
                uint32_t ix;
                if (!m_key_to_index(it.key, &ix)) continue;
                if (nAcc == accCap) {
                    accCap *= 2;
                    accIx = realloc(accIx, accCap * sizeof(uint32_t));
                }
                accIx[nAcc++] = ix;
            }
            if (nAcc > 1) { /* definition order -> canonical order */
                for (uint32_t i = 1; i < nAcc; i++) {
                    uint32_t v = accIx[i], j = i;
                    while (j > 0 && accIx[j - 1] > v) {
                        accIx[j] = accIx[j - 1];
                        j--;
                    }
                    accIx[j] = v;
                }
            }
        }
        {
            uint32_t i = 0, ai = 0;
            while (i < a->len || ai < nAcc) {
                if (ai < nAcc && (i >= a->len || accIx[ai] < i)) {
                    uint32_t x = accIx[ai++];
                    if (arr_index_attrs(a, x) & MP_ENUMERABLE)
                        m_array_set(r, r->len,
                                    m_ptr_value(m_number_string((double)x)));
                    continue;
                }
                if (ai < nAcc && accIx[ai] == i) {
                    if (arr_index_attrs(a, i) & MP_ENUMERABLE)
                        m_array_set(r, r->len,
                                    m_ptr_value(m_number_string((double)i)));
                    ai++;
                    i++;
                    continue;
                }
                if (a->items[i] != M_HOLE &&
                    (arr_index_attrs(a, i) & MP_ENUMERABLE))
                    m_array_set(r, r->len,
                                m_ptr_value(m_number_string((double)i)));
                i++;
            }
        }
        free(accIx);
        if (a->named) { /* the named own layer */
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(a->named, &ec, &it)) {
                if (!m_is_string(it.key)) continue;
                if (key_enumerates(a->named, it.key))
                    m_array_set(r, r->len, it.key);
            }
        }
    } else if (m_is_string(args[0])) {
        /* a string receiver enumerates its indices per spec
         * (Object.keys("ab") is ["0","1"]; `for (const k in "ab")`
         * rides it) */
        MString* s = m_as_string(args[0]);
        for (uint32_t i = 0; i < s->len; i++)
            m_array_set(r, r->len,
                        m_ptr_value(m_number_string((double)i)));
    } else if (m_is_typedarray(args[0])) {
        MTypedArray* t = m_as_typedarray(args[0]);
        for (uint32_t i = 0; i < t->length; i++)
            m_array_set(r, r->len,
                        m_ptr_value(m_number_string((double)i)));
        if (t->named) { /* the named own layer  */
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(t->named, &ec, &it))
                if (m_is_string(it.key) && !key_is_internal(it.key))
                    if (key_enumerates(t->named, it.key))
                        m_array_set(r, r->len, it.key);
        }
    } else if (m_is_arraybuffer(args[0]) || m_is_dataview(args[0])) {
        MObject* named = m_is_arraybuffer(args[0])
            ? m_as_arraybuffer(args[0])->named
            : m_as_dataview(args[0])->named;
        if (named) {
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(named, &ec, &it))
                if (m_is_string(it.key) && !key_is_internal(it.key))
                    if (key_enumerates(named, it.key))
                        m_array_set(r, r->len, it.key);
        }
    }
    return m_arr_value(r);
}

/* spec EnumerableOwnPropertyNames: the output-time enumerability check —
 * a getter firing during an earlier Get may have flipped or removed this
 * key's enumerable bit; the own-key gather happened before any Get did.
 * Per kind, the current descriptor answers. */
static int own_key_enumerable_now(VM* vm, MValue v, MValue key) {
    (void)vm;
    /* absent keys never emit — a getter firing during an earlier Get
     * may have deleted or un-enumerable'd this one */
    if (m_is_obj(v))
        return (m_object_find(m_as_obj(v), key) ||
                m_object_find_accessor(m_as_obj(v), key))
                   && key_enumerates(m_as_obj(v), key);
    if (m_is_promise(v)) {
        MPromise* p = m_as_promise(v);
        return p->named &&
               (m_object_find(p->named, key) ||
                m_object_find_accessor(p->named, key)) &&
               key_enumerates(p->named, key);
    }
    if (m_is_fn(v)) {
        FnProp* p = fnprops_find(m_as_fn(v));
        return p && p->props &&
               (m_object_find(p->props, key) ||
                m_object_find_accessor(p->props, key)) &&
               key_enumerates(p->props, key);
    }
    if (m_is_arr(v)) {
        MArray* a = m_as_arr(v);
        uint32_t ix;
        if (m_key_to_index(key, &ix)) {
            if (a->idxAttrs) {
                char ib[16];
                snprintf(ib, sizeof ib, "%u", ix);
                MValue kv = m_ptr_value(m_string_ascii(ib));
                if (m_object_find(a->idxAttrs, kv) ||
                    m_object_find_accessor(a->idxAttrs, kv))
                    return (arr_index_attrs(a, ix) & MP_ENUMERABLE) != 0;
            }
            return ix < a->len && a->items[ix] != M_HOLE
                   && (arr_index_attrs(a, ix) & MP_ENUMERABLE);
        }
        return a->named &&
               (m_object_find(a->named, key) ||
                m_object_find_accessor(a->named, key)) &&
               key_enumerates(a->named, key);
    }
    if (m_is_string(v))
        return m_is_string(key); /* indices are always enumerable */
    if (m_is_typedarray(v)) {
        MTypedArray* t = m_as_typedarray(v);
        uint32_t ix;
        if (m_key_to_index(key, &ix))
            return ix < t->length;
        return t->named &&
               (m_object_find(t->named, key) ||
                m_object_find_accessor(t->named, key)) &&
               key_enumerates(t->named, key);
    }
    if (m_is_arraybuffer(v) || m_is_dataview(v)) {
        MObject* named = m_is_arraybuffer(v) ? m_as_arraybuffer(v)->named
                                             : m_as_dataview(v)->named;
        return named &&
               (m_object_find(named, key) ||
                m_object_find_accessor(named, key)) &&
               key_enumerates(named, key);
    }
    return 0;
}

static MValue native_object_values(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    require_coercible_arg(vm, argc == 0 ? M_UNDEFINED : args[0]);
    if (m_is_typedarray(args[0])) { /* own reads: indices through the slots, then the named layer  */
        MTypedArray* t = m_as_typedarray(args[0]);
        MArray* r = m_array_new();
        m_array_resize(r, t->length);
        for (uint32_t i = 0; i < t->length; i++)
            r->items[i] = m_number_value(m_ta_get(t, i));
        if (t->named) { /* the named layer (spec order: indices then named) */
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(t->named, &ec, &it)) {
                if (!m_is_string(it.key) || key_is_internal(it.key)) continue;
                if (!key_enumerates(t->named, it.key)) continue;
                MAccessor* acc = m_object_find_accessor(t->named, it.key);
                MValue v = acc
                    ? (acc->get != M_UNDEFINED
                           ? m_call_value(vm, acc->get, args[0], NULL, 0)
                           : M_UNDEFINED)
                    : *m_object_find(t->named, it.key);
                m_array_set(r, r->len, v);
            }
        }
        return m_arr_value(r);
    }
    /* spec 19.1.3.5: the own enumerable string keys gather first
     * (OrdinaryOwnPropertyKeys — no accessor fires), then each value
     * reads with the accessor protocol per key */
    MArray* keys = m_as_arr(native_object_keys(vm, thisv, args, argc));
    MArray* r = m_array_new();
    for (uint32_t i = 0; i < keys->len; i++) {
        MValue k = keys->items[i];
        if (!own_key_enumerable_now(vm, args[0], k)) continue;
        m_array_resize(r, r->len + 1);
        r->items[r->len - 1] = get_prop_key(vm, args[0], k);
    }
    return m_arr_value(r);
}

static MValue native_object_entries(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    require_coercible_arg(vm, argc == 0 ? M_UNDEFINED : args[0]);
    /* spec 19.1.3.6: the same two-phase law as Object.values */
    MArray* keys = m_as_arr(native_object_keys(vm, thisv, args, argc));
    MArray* r = m_array_new();
    for (uint32_t i = 0; i < keys->len; i++) {
        MValue k = keys->items[i];
        if (!own_key_enumerable_now(vm, args[0], k)) continue;
        MArray* pair = m_array_new();
        m_array_resize(pair, 2);
        pair->items[0] = k;
        pair->items[1] = get_prop_key(vm, args[0], k);
        m_array_set(r, r->len, m_arr_value(pair));
    }
    return m_arr_value(r);
}

/* Object.assign's target write is [[Set]] with Throw=true (spec): an
 * own non-writable data prop or a non-extensible object throws */
static int assign_into(VM* vm, MValue tgt, MObject* target, MArray* tarr,
                       MFn* tfn, MValue key, MValue val);
static void assign_write(VM* vm, MObject* target, MValue key, MValue val) {
    /* the String exotic tier (boxes): a boxed String's
     * canonical numeric indices and `length` are non-writable,
     * non-configurable data props — a write of a different value throws
     * (spec OrdinarySet through the exotic; node's exact message).
     * index SameValue-equal writes ride the same law: mikro is a strict
     * universe, a read-only record refuses every write */
    {
        MValue prim = m_wrapper_prim(m_obj_value(target));
        if (m_is_string(prim)) {
            uint32_t ix, ixBad;
            MString* p = m_as_string(prim);
            (void)ixBad;
            if (m_key_to_index(key, &ix) && ix < p->len)
                m_throw_named(vm, "TypeError",
                              "Cannot assign to read only property '%s' of object '[object String]'",
                              m_str_utf8dup(m_value_string(key)));
            if (m_is_string(key) &&
                m_string_eq_ascii(m_as_string(key), "length") &&
                !(m_object_find(target, key)))
                m_throw_named(vm, "TypeError",
                              "Cannot assign to read only property 'length' of object '[object String]'");
        }
    }
    int isAcc;
    uint8_t at = m_object_own_attrs(target, key, &isAcc);
    int found = m_object_find(target, key) != NULL || isAcc;
    if (!found) {
        if (!target->extensible)
            m_throw_named(vm, "TypeError",
                          "Cannot add property %s, object is not extensible",
                          m_str_utf8dup(m_value_string(key)));
        m_object_set(target, key, val);
        return;
    }
    if (isAcc) { /* no setter: spec Set throws in this strict universe */
        m_throw_named(vm, "TypeError",
                      "Cannot set property %s of #<Object> which has only "
                      "a getter", m_str_utf8dup(m_value_string(key)));
        return;
    }
    if (!(at & MP_WRITABLE))
        m_throw_named(vm, "TypeError",
                      "Cannot assign to read only property '%s' of object "
                      "'#<Object>'", m_str_utf8dup(m_value_string(key)));
    m_object_set(target, key, val);
}

static MValue native_object_assign(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    /**/
    (void)thisv;
    if (argc == 0) return M_UNDEFINED;
    MValue tgt = args[0];
    if (tgt == M_UNDEFINED || tgt == M_NULL)
        m_throw_named(vm, "TypeError", "Cannot convert undefined or null to object");
    /* spec: ToObject(target) — a primitive target gets its wrapper,
     * the copy writes into it, and the wrapper is what comes back */
    {
        int isContainer = m_is_obj(tgt) || m_is_arr(tgt) || m_is_fn(tgt) ||
            m_is_map(tgt) || m_is_set(tgt) || m_is_buffer(tgt) ||
            m_is_arraybuffer(tgt) || m_is_typedarray(tgt) || m_is_dataview(tgt) ||
            m_is_promise(tgt) || m_is_hash(tgt) || m_is_cipher(tgt);
        if (!isContainer) tgt = m_box_primitive(vm, tgt);
    }
    MObject* target = m_is_obj(tgt) ? m_as_obj(tgt) : NULL;
    MArray* tarr = m_is_arr(tgt) ? m_as_arr(tgt) : NULL;
    MFn* tfn = m_is_fn(tgt) ? m_as_fn(tgt) : NULL;
    if (!target && !tarr && !tfn && !m_is_promise(tgt) &&
        !m_is_typedarray(tgt) && !m_is_arraybuffer(tgt) &&
        !m_is_dataview(tgt))
        return tgt; /* primitives stay untouched (profile) */

    /* Set-From reads every kind with enumerable own props — fn statics
     * (picomatch installs its whole facade via Object.assign(picomatch,
     * ...)), array indices, string indices. Each kind enumerated in spec
     * insertion order. */
    for (uint32_t i = 1; i < argc; i++) {
        MValue srcv = args[i];
        FnProp* sfp = m_is_fn(srcv) ? fnprops_find(m_as_fn(srcv)) : NULL;
        int isArr = m_is_arr(srcv);
        int isStr = m_is_string(srcv);
        int isPromise = m_is_promise(srcv);
        int isTA = m_is_typedarray(srcv);
        int isAB = m_is_arraybuffer(srcv);
        int isDV = m_is_dataview(srcv);
        if (!m_is_obj(srcv) && !sfp && !isArr && !isStr && !isPromise &&
            !isTA && !isAB && !isDV)
            continue; /* spec: null/undefined skipped */

        if (isPromise || isTA || isAB || isDV) {
            MObject* named = isPromise ? m_as_promise(srcv)->named
                : isTA ? m_as_typedarray(srcv)->named
                : isAB ? m_as_arraybuffer(srcv)->named
                       : m_as_dataview(srcv)->named;
            if (isTA) { /* the exotic integer lane, ascending */
                MTypedArray* t = m_as_typedarray(srcv);
                for (uint32_t k = 0; k < t->length; k++) {
                    MValue key = m_ptr_value(m_number_string((double)k));
                    if (!assign_into(vm, tgt, target, tarr, tfn, key,
                                     m_number_value(m_ta_get(t, k))))
                        return M_UNDEFINED;
                }
            }
            if (!named) continue; /* nothing own on the named layer */
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(named, &ec, &it)) {
                if (!m_prop_enumerable(named, it.key)) continue;
                MValue val = it.acc
                    ? (it.acc->get != M_UNDEFINED
                           ? m_call_value(vm, it.acc->get, srcv, NULL, 0)
                           : M_UNDEFINED)
                    : it.val;
                if (!assign_into(vm, tgt, target, tarr, tfn, it.key, val))
                    return M_UNDEFINED; /* a guard threw */
            }
            continue;
        }
        if (m_is_obj(srcv)) {
            MObject* src = m_as_obj(srcv);
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(src, &ec, &it)) { /* merged spec order */
                if (!m_prop_enumerable(src, it.key)) continue;
                MValue val = it.acc
                    ? (it.acc->get != M_UNDEFINED
                           ? m_call_value(vm, it.acc->get, srcv, NULL, 0)
                           : M_UNDEFINED)
                    : it.val;
                if (!assign_into(vm, tgt, target, tarr, tfn, it.key, val))
                    return M_UNDEFINED; /* a guard threw */
            }
            continue;
        }
        if (sfp && sfp->props) {
            MObject* src = sfp->props;
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(src, &ec, &it)) { /* fn statics source */
                if (!m_prop_enumerable(src, it.key)) continue;
                MValue val = it.acc
                    ? (it.acc->get != M_UNDEFINED
                           ? m_call_value(vm, it.acc->get, srcv, NULL, 0)
                           : M_UNDEFINED)
                    : it.val;
                if (!assign_into(vm, tgt, target, tarr, tfn, it.key, val))
                    return M_UNDEFINED;
            }
            continue;
        }
        if (isArr) {
            MArray* src = m_as_arr(srcv);
            for (uint32_t k = 0; k < src->len; k++) {
                if (!m_array_has(src, k)) continue; /* holes are not own */
                MValue key = m_ptr_value(m_number_string((double)k));
                if (!assign_into(vm, tgt, target, tarr, tfn, key,
                                 m_array_get(src, k)))
                    return M_UNDEFINED;
            }
            if (src->named) { /* the named own layer */
                MEnumCursor ec = {0};
                MEnumItem it;
                while (m_enum_next(src->named, &ec, &it)) {
                    if (!m_prop_enumerable(src->named, it.key)) continue;
                    MValue val = it.acc
                        ? (it.acc->get != M_UNDEFINED
                               ? m_call_value(vm, it.acc->get, srcv, NULL, 0)
                               : M_UNDEFINED)
                        : it.val;
                    if (!assign_into(vm, tgt, target, tarr, tfn, it.key,
                                     val))
                        return M_UNDEFINED;
                }
            }
            continue;
        }
        if (isStr) {
            MString* src = m_as_string(srcv);
            for (uint32_t k = 0; k < src->len; k++) {
                MValue key = m_ptr_value(m_number_string((double)k));
                MValue val = m_ptr_value(
                    m_string_units(&src->units[k], 1));
                if (!assign_into(vm, tgt, target, tarr, tfn, key, val))
                    return M_UNDEFINED;
            }
            continue;
        }
    }
    return tgt;
}

/* the assign target dispatch: object/array/fn, one place — the array
 * index guard and the accessor arms stay byte-identical with the
 * plain-set semantics each kind documents */
static int assign_into(VM* vm, MValue tgt, MObject* target, MArray* tarr,
                       MFn* tfn, MValue key, MValue val) {
    /**/
    if (m_is_promise(tgt)) {
        /* the carrier named layer on promise targets :
         * OrdinarySet semantics, accessors fire on the face */
        m_carrier_named_set(vm, tgt, key, tgt, val, 0);
        return 1;
    }
    if (m_is_typedarray(tgt) || m_is_arraybuffer(tgt) ||
        m_is_dataview(tgt)) {
        /* follow-through — view targets: canonical integer
         * indices write through, everything else mints/fires through
         * OrdinarySet on the named layer (node-probed) */
        if (m_is_typedarray(tgt)) {
            MTypedArray* t = m_as_typedarray(tgt);
            double n;
            if (m_is_canonical_numeric(key, &n)) {
                double ix = trunc(n);
                if (n == ix && !signbit(n)) {
                    if (ix < (double)t->length)
                        m_ta_put(t, (uint32_t)ix,
                                 m_to_number_value(vm, val));
                    return 1; /* out of bounds: silently dropped */
                }
                return 1; /* canonical non-integral: dropped */
            }
        }
        m_carrier_named_set(vm, tgt, key, tgt, val, 0);
        return 1;
    }
    if (tfn) {
        /* a function target: the same side-object statics a plain
         * assignment installs (enumeration reads it — node:
         * Object.keys(fn) lists them) */
        FnProp* fp = m_fnprops_attach(vm, tfn);
        if (!fp->props) fp->props = m_object_new();
        MAccessor* facc = m_object_find_accessor(fp->props, key);
        if (facc && facc->set != M_UNDEFINED) {
            MValue argv1[1] = {val};
            m_call_value(vm, facc->set, tgt, argv1, 1);
        } else {
            m_object_set(fp->props, key, val);
        }
        return 1;
    }
    if (tarr) { /* array target: index keys ride the array guards */
        uint32_t ix;
        if (!m_key_to_index(key, &ix)) {
            /* the named layer : an own named key
             * mints/fires through OrdinarySet semantics (accessors
             * fire with the array as receiver) */
            m_array_named_set(vm, tarr, key, tgt, val, 0);
            return 1;
        }
        if (!m_array_write_guard(vm, tarr, ix, val))
            m_array_set(tarr, ix, val);
        return 1;
    }
    MAccessor* own = m_object_find_accessor(target, key);
    if (own && own->set != M_UNDEFINED) {
        MValue argv1[1] = {val};
        m_call_value(vm, own->set, tgt, argv1, 1);
    } else {
        /* data path, or a getter-only pair (assign_write throws
         * the strict Set TypeError) */
        assign_write(vm, target, key, val);
    }
    return 1;
}

MValue native_array_isArray(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0) return M_FALSE;
    if (m_is_arr(args[0])) return M_TRUE;
    /* spec 23.1.2.1: %Array.prototype% is an Array exotic object —
     * mikro's kind-proto carrier is its face in the flat model; the
     * user's `Array.prototype` is that same carrier singleton */
    MObject* carrier = m_vm_kind_proto(vm, "Array");
    if (carrier && m_is_obj(args[0]) && m_as_obj(args[0]) == carrier)
        return M_TRUE;
    return M_FALSE;
}

static MValue native_object_getOwnPropertySymbols(VM* vm, MValue thisv,
                                                   MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    MArray* r = m_array_new();
    if (argc == 0 || args[0] == M_UNDEFINED || args[0] == M_NULL)
        /* spec 19.1.2.9: O = ? ToObject(O) — null/undefined reject */
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    MValue o = args[0];
    MObject* ob = NULL;
    if (m_is_obj(o)) {
        ob = m_as_obj(o);
    } else if (m_is_fn(o)) {
        /* fn receivers (class statics): symbols on the props side-object */
        FnProp* p = fnprops_find(m_as_fn(o));
        if (p && p->props) ob = p->props;
    } else if (m_is_arr(o)) {
        /* the named layer carries the symbol own keys */
        ob = m_as_arr(o)->named;
    } else if (m_is_promise(o)) {
        /* the carrier named layer carries the symbol own keys */
        ob = m_as_promise(o)->named;
    }
    if (!ob) return m_arr_value(r); /* primitives carry no symbol keys */
    MEnumCursor ec = {0};
    MEnumItem it;
    while (m_enum_next(ob, &ec, &it))
        if (m_is_sym(it.key)) m_array_set(r, r->len, it.key);
    return m_arr_value(r);
}

/* the flat-carrier chain opener — exported for the VM layer's
 * unified [[GetPrototypeOf]] */

static MValue native_object_getPrototypeOf(VM* vm, MValue thisv,
                                           MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Object.getPrototypeOf requires an argument");
    MValue v = args[0];
    if (m_is_obj(v) || m_is_fn(v) || m_is_arr(v) || m_is_set(v) ||
        m_is_map(v) || m_is_promise(v) || m_is_arraybuffer(v) ||
        m_is_dataview(v) || m_is_typedarray(v))
        /* the unified [[GetPrototypeOf]] — fn faces chain to
         * %Function.prototype% / the family prototypes / the internal
         * %Function% intrinsic as the spec requires */
        return m_next_proto_value(vm, v);
    if (v == M_UNDEFINED || v == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    /* primitive faces : ToObject — the kind prototype answers
     * (node: getPrototypeOf(true) === Boolean.prototype) */
    const char* kn = NULL;
    if (m_is_string(v)) kn = "String";
    else if (m_is_number(v)) kn = "Number";
    else if (m_is_bool(v)) kn = "Boolean";
    else if (m_is_sym(v)) kn = "Symbol";
    else if (m_is_arr(v)) kn = "Array";
    if (kn) {
        MObject* kp = m_vm_kind_proto(vm, kn);
        if (kp) return m_obj_value(kp);
    }
    /* remaining faces (monkey-patched host carriers) have no proto
     * face here — typed arrays answer their kind prototype above */
    return M_NULL;
}

static MValue native_object_has_own(VM* vm, MValue thisv,
                                   MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc < 2)
        m_throw_named(vm, "TypeError",
                      "Object.hasOwn requires an object and a key");
    MValue o = args[0];
    /* spec sec-object.hasown: ToObject(args[0]) runs before ToPropertyKey
     * (the ToObject refusal precedes any key coercion — t262
     * Object/hasOwn/toobject_before_topropertykey.js pins it) */
    if (o == M_UNDEFINED || o == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    MValue keyV = m_key_to_string(vm, args[1]); /* full ToPropertyKey */
    if (m_is_sym(keyV)) {
        /* symbol keys: the own-record walks (arrays/carriers/fn side
         * tiers carry symbol own records in mikro) */
        MObject* so = NULL;
        if (m_is_obj(o)) so = m_as_obj(o);
        else if (m_is_fn(o)) {
            FnProp* p = fnprops_find(m_as_fn(o));
            if (p && p->props) so = p->props;
        } else if (m_is_arr(o)) so = m_as_arr(o)->named;
        else if (m_is_promise(o)) so = m_as_promise(o)->named;
        else if (m_is_typedarray(o)) so = m_as_typedarray(o)->named;
        else if (m_is_dataview(o)) so = m_as_dataview(o)->named;
        else if (m_is_arraybuffer(o)) so = m_as_arraybuffer(o)->named;
        /* spec: primitives own nothing; flat containers hold no
         * named layer (documented gap — hasOwn on a Set instance's
         * symbol key answers false, exactly as mikro answers string
         * keys) */
        if (!so) return M_FALSE;
        return (m_object_find(so, keyV) ||
                m_object_find_accessor(so, keyV)) ? M_TRUE : M_FALSE;
    }
    MString* key = m_as_string(keyV);
    if (m_is_fn(o)) {
        if (m_fn_has_own_key(vm, o, m_ptr_value(key))) return M_TRUE;
        FnProp* p = fnprops_find(m_as_fn(o));
        return p && p->props && live_own_record(p->props, m_ptr_value(key))
                   ? M_TRUE
                   : M_FALSE;
    }
    if (m_is_obj(o))
        return live_own_record(m_as_obj(o), m_ptr_value(key))
                   ? M_TRUE
                   : M_FALSE;
    if (m_is_arr(o)) {
        uint32_t idx;
        if (m_key_to_index(m_ptr_value(key), &idx))
            return m_array_has(m_as_arr(o), idx) ? M_TRUE : M_FALSE;
        return m_string_eq_ascii((MString*)key, "length") ? M_TRUE : M_FALSE;
    }
    return M_FALSE; /* primitives: no own props (no boxes yet) */
}

/* — the integrity family: seal/freeze install real bits, so
 * every read/write/delete/enumeration surface tells the same truth —
 * probe-pinned against node, messages included — */

uint32_t arr_index_count(char* ib, size_t cap, uint32_t i) {
    int n = snprintf(ib, cap, "%u", i);
    return (uint32_t)n;
}

/* current attribute bitmap of an own index (default W|E|C) */
int m_array_index_enumerable(MArray* a, uint32_t i) {
    return (arr_index_attrs(a, i) & MP_ENUMERABLE) != 0;
}
static uint8_t arr_index_attrs(MArray* a, uint32_t i) {
    if (!a->idxAttrs) return MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE;
    char ib[16];
    arr_index_count(ib, sizeof ib, i);
    MValue kv = m_ptr_value(m_string_ascii(ib));
    if (!m_object_find(a->idxAttrs, kv) &&
        !m_object_find_accessor(a->idxAttrs, kv))
        return MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE;
    int isAcc;
    return m_object_own_attrs(a->idxAttrs, kv, &isAcc);
}

/* install/replace the attribute bitmap of an own index */
static void arr_set_index_attrs(MArray* a, uint32_t i, uint8_t attrs) {
    if (!a->idxAttrs) a->idxAttrs = m_object_new();
    char ib[16];
    arr_index_count(ib, sizeof ib, i);
    MValue kv = m_ptr_value(m_string_ascii(ib));
    if (!m_object_find(a->idxAttrs, kv) &&
        !m_object_find_accessor(a->idxAttrs, kv)) {
        m_object_set(a->idxAttrs, kv, m_array_get(a, i));
        m_object_set_attrs(a->idxAttrs, kv, attrs);
        return;
    }
    if (m_object_find(a->idxAttrs, kv)) m_object_set_attrs(a->idxAttrs, kv, attrs);
    else m_object_set_accessor_attrs(a->idxAttrs, kv,
                                     m_object_find_accessor(a->idxAttrs, kv)->get,
                                     m_object_find_accessor(a->idxAttrs, kv)->set,
                                     attrs);
}

/* — the named layer's integrity sync (the carrier contract):
 * seal clears configurable on the named records; freeze clears writable
 * too. Views have no index records to touch — exotic indices are
 * immutable-by-law (their own descriptors are W|E|C fixed). */
static void view_integrity_lock(MObject* named, int freeze) {
    if (!named) return;
    named->extensible = 0;
    for (uint32_t i = 0; i < named->count; i++)
        named->props[i].attrs = (uint8_t)(
            named->props[i].attrs & ~MP_CONFIGURABLE &
            (freeze ? (uint8_t)~MP_WRITABLE : (uint8_t)0xFF));
    for (uint32_t i = 0; i < named->accCount; i++)
        named->accs[i].attrs &= (uint8_t)~MP_CONFIGURABLE;
}
/* 1 when the named layer is sealed/frozen (the views' own integrity
 * face — indices on a TypedArray are always configurable, so a
 * non-empty view is never sealed, per spec) */
static int view_named_locked(MObject* named, int wantFrozen) {
    if (!named) return 1;
    for (uint32_t i = 0; i < named->count; i++) {
        uint8_t at = named->props[i].attrs;
        if (at & MP_CONFIGURABLE) return 0;
        if (wantFrozen && (at & MP_WRITABLE)) return 0;
    }
    for (uint32_t i = 0; i < named->accCount; i++)
        if (named->accs[i].attrs & MP_CONFIGURABLE) return 0;
    return 1;
}
static void arr_seal_bits(MArray* a, int freeze) {
    a->noExtend = 1;
    if (freeze) a->lenRO = 1;
    for (uint32_t i = 0; i < a->len; i++) {
        if (!m_array_has(a, i)) continue; /* holes are absent, not own */
        uint8_t at = arr_index_attrs(a, i) & ~MP_CONFIGURABLE;
        if (freeze) at &= ~MP_WRITABLE;
        arr_set_index_attrs(a, i, at);
    }
    if (a->named) { /* the named layer seals/freezes too */
        a->named->extensible = 0;
        for (uint32_t i = 0; i < a->named->count; i++)
            a->named->props[i].attrs = (uint8_t)(
                a->named->props[i].attrs & ~MP_CONFIGURABLE &
                (freeze ? (uint8_t)~MP_WRITABLE : (uint8_t)0xFF));
        for (uint32_t i = 0; i < a->named->accCount; i++)
            a->named->accs[i].attrs &= (uint8_t)~MP_CONFIGURABLE;
    }
}

/* the promise twins : the integrity level rides the MPromise
 * (noExtend) with the carrier store as the own-record book */
static void promise_seal_bits(MPromise* p, int freeze) {
    p->noExtend = 1;
    MObject* named = p->named;
    if (named) { /* the named layer seals/freezes too */
        named->extensible = 0;
        for (uint32_t i = 0; i < named->count; i++)
            named->props[i].attrs = (uint8_t)(
                named->props[i].attrs & ~MP_CONFIGURABLE &
                (freeze ? (uint8_t)~MP_WRITABLE : (uint8_t)0xFF));
        for (uint32_t i = 0; i < named->accCount; i++)
            named->accs[i].attrs &= (uint8_t)~MP_CONFIGURABLE;
    }
}
static int promise_all_locked(MPromise* p, int wantFrozen) {
    if (!p->noExtend) return 0;
    MObject* named = p->named;
    if (named) {
        for (uint32_t i = 0; i < named->count; i++) {
            uint8_t at = named->props[i].attrs;
            if (at & MP_CONFIGURABLE) return 0;
            if (wantFrozen && (at & MP_WRITABLE)) return 0;
        }
        for (uint32_t i = 0; i < named->accCount; i++)
            if (named->accs[i].attrs & MP_CONFIGURABLE) return 0;
    }
    return 1;
}
static int arr_all_locked(MArray* a, int wantFrozen) {
    if (!a->noExtend) return 0;
    if (wantFrozen && !a->lenRO) return 0; /* frozen needs length ro */
    for (uint32_t i = 0; i < a->len; i++) {
        if (!m_array_has(a, i)) continue;
        uint8_t at = arr_index_attrs(a, i);
        if (at & MP_CONFIGURABLE) return 0;
        if (wantFrozen && (at & MP_WRITABLE)) return 0;
    }
    if (a->named) { /* named records lock too */
        for (uint32_t i = 0; i < a->named->count; i++) {
            uint8_t at = a->named->props[i].attrs;
            if (at & MP_CONFIGURABLE) return 0;
            if (wantFrozen && (at & MP_WRITABLE)) return 0;
        }
        for (uint32_t i = 0; i < a->named->accCount; i++)
            if (a->named->accs[i].attrs & MP_CONFIGURABLE) return 0;
    }
    return 1;
}

static MValue native_object_prevent_extensions(VM* vm, MValue thisv,
                                               MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    /* additions become a loud TypeError at the write sites (never a
     * silent no-op) */
    if (argc >= 1 && m_is_obj(args[0]))
        m_as_obj(args[0])->extensible = 0;
    else if (argc >= 1 && m_is_arr(args[0])) {
        m_as_arr(args[0])->noExtend = 1;
        if (m_as_arr(args[0])->named) /* eager integrity sync */
            m_as_arr(args[0])->named->extensible = 0;
    }
    else if (argc >= 1 && m_is_promise(args[0])) {
        MPromise* p = m_as_promise(args[0]);
        p->noExtend = 1;
        if (p->named) /* eager integrity sync */
            p->named->extensible = 0;
    }
    else if (argc >= 1 && (m_is_typedarray(args[0]) || m_is_dataview(args[0]) ||
                           m_is_arraybuffer(args[0]))) {
        /* views are carrier objects now — the face locks */
        if (m_is_typedarray(args[0])) {
            m_as_typedarray(args[0])->noExtend = 1;
            if (m_as_typedarray(args[0])->named) /* eager sync */
                m_as_typedarray(args[0])->named->extensible = 0;
        } else if (m_is_dataview(args[0])) {
            m_as_dataview(args[0])->noExtend = 1;
            if (m_as_dataview(args[0])->named)
                m_as_dataview(args[0])->named->extensible = 0;
        } else {
            m_as_arraybuffer(args[0])->noExtend = 1;
            if (m_as_arraybuffer(args[0])->named)
                m_as_arraybuffer(args[0])->named->extensible = 0;
        }
    }
    else if (argc >= 1 && m_is_fn(args[0]))
        /* functions are ordinary objects: the integrity level rides
         * the MFn (seal/freeze do the same via the shared helper) */
        m_fn_set_integrity(m_as_fn(args[0]), 1);
    return argc >= 1 ? args[0] : M_UNDEFINED;
}

static MValue native_object_is_frozen(VM* vm, MValue thisv,
                                      MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc >= 1 && m_is_obj(args[0])) {
        MObject* o = m_as_obj(args[0]);
        if (o->frozen) return M_TRUE;
        if (o->extensible) return M_FALSE;
        /* TestIntegrityLevel: every own data prop non-writable and every
         * own prop (pair or data) non-configurable */
        for (uint32_t i = 0; i < o->count; i++)
            if (o->props[i].attrs & (MP_WRITABLE | MP_CONFIGURABLE))
                return M_FALSE;
        for (uint32_t i = 0; i < o->accCount; i++)
            if (o->accs[i].attrs & MP_CONFIGURABLE) return M_FALSE;
        return M_TRUE;
    }
    if (argc >= 1 && m_is_arr(args[0]))
        return arr_all_locked(m_as_arr(args[0]), 1) ? M_TRUE : M_FALSE;
    if (argc >= 1 && m_is_promise(args[0]))
        return promise_all_locked(m_as_promise(args[0]), 1) ? M_TRUE : M_FALSE;
    if (argc >= 1 && (m_is_typedarray(args[0]) || m_is_dataview(args[0]) ||
                      m_is_arraybuffer(args[0]))) {
        /* — TestIntegrityLevel(frozen): a TypedArray's exotic
         * indices are always configurable, so a non-empty view is never
         * frozen; empty views / buffers / DataViews answer by the named
         * layer (all-locked) once non-extensible */
        if (m_is_typedarray(args[0])) {
            MTypedArray* t = m_as_typedarray(args[0]);
            if (t->length > 0) return M_FALSE;
            if (!t->noExtend) return M_FALSE;
            return view_named_locked(t->named, 1) ? M_TRUE : M_FALSE;
        }
        if (m_is_dataview(args[0])) {
            MDataView* d = m_as_dataview(args[0]);
            if (!d->noExtend) return M_FALSE;
            return view_named_locked(d->named, 1) ? M_TRUE : M_FALSE;
        }
        MArrayBuffer* b = m_as_arraybuffer(args[0]);
        if (!b->noExtend) return M_FALSE;
        return view_named_locked(b->named, 1) ? M_TRUE : M_FALSE;
    }
    if (argc >= 1 && m_is_fn(args[0]))
        return m_fn_integrity(m_as_fn(args[0])) == 2 ? M_TRUE : M_FALSE;
    /* other primitives own nothing at all — vacuously frozen, per spec */
    return M_TRUE;
}

static MValue native_object_is_sealed(VM* vm, MValue thisv,
                                      MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc >= 1 && m_is_obj(args[0])) {
        MObject* o = m_as_obj(args[0]);
        if (o->extensible) return M_FALSE;
        for (uint32_t i = 0; i < o->count; i++)
            if (o->props[i].attrs & MP_CONFIGURABLE) return M_FALSE;
        for (uint32_t i = 0; i < o->accCount; i++)
            if (o->accs[i].attrs & MP_CONFIGURABLE) return M_FALSE;
        return M_TRUE;
    }
    if (argc >= 1 && m_is_arr(args[0]))
        return arr_all_locked(m_as_arr(args[0]), 0) ? M_TRUE : M_FALSE;
    if (argc >= 1 && m_is_promise(args[0]))
        return promise_all_locked(m_as_promise(args[0]), 0) ? M_TRUE : M_FALSE;
    if (argc >= 1 && (m_is_typedarray(args[0]) || m_is_dataview(args[0]) ||
                      m_is_arraybuffer(args[0]))) {
        /* — TestIntegrityLevel(sealed): non-empty TypedArrays
         * are never sealed; empty views/buffers/DataViews answer by
         * the named layer (all-locked) once non-extensible */
        if (m_is_typedarray(args[0])) {
            MTypedArray* t = m_as_typedarray(args[0]);
            if (t->length > 0) return M_FALSE;
            if (!t->noExtend) return M_FALSE;
            return view_named_locked(t->named, 0) ? M_TRUE : M_FALSE;
        }
        if (m_is_dataview(args[0])) {
            MDataView* d = m_as_dataview(args[0]);
            if (!d->noExtend) return M_FALSE;
            return view_named_locked(d->named, 0) ? M_TRUE : M_FALSE;
        }
        MArrayBuffer* b = m_as_arraybuffer(args[0]);
        if (!b->noExtend) return M_FALSE;
        return view_named_locked(b->named, 0) ? M_TRUE : M_FALSE;
    }
    if (argc >= 1 && m_is_fn(args[0]))
        return m_fn_integrity(m_as_fn(args[0])) >= 1 ? M_TRUE : M_FALSE;
    return M_TRUE;
}

static MValue native_object_is_extensible(VM* vm, MValue thisv,
                                          MValue* args, uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc >= 1 && m_is_obj(args[0]))
        return m_as_obj(args[0])->extensible ? M_TRUE : M_FALSE;
    if (argc >= 1 && m_is_arr(args[0]))
        return m_as_arr(args[0])->noExtend ? M_FALSE : M_TRUE;
    if (argc >= 1 && m_is_fn(args[0]))
        return m_fn_integrity(m_as_fn(args[0])) == 0 ? M_TRUE : M_FALSE;
    if (argc >= 1 && m_is_promise(args[0]))
        return m_as_promise(args[0])->noExtend ? M_FALSE : M_TRUE;
    /* — views are carrier objects: the extensible bit rides
     * the face */
    if (argc >= 1 && m_is_typedarray(args[0]))
        return m_as_typedarray(args[0])->noExtend ? M_FALSE : M_TRUE;
    if (argc >= 1 && m_is_dataview(args[0]))
        return m_as_dataview(args[0])->noExtend ? M_FALSE : M_TRUE;
    if (argc >= 1 && m_is_arraybuffer(args[0]))
        return m_as_arraybuffer(args[0])->noExtend ? M_FALSE : M_TRUE;
    /* the tagged carriers are ordinary extensible objects (mikro
     * supports no preventExtensions on them — always extensible) */
    if (argc >= 1 && (m_is_map(args[0])
                      || m_is_set(args[0])
                      || m_is_buffer(args[0])))
        return M_TRUE;
    return M_FALSE; /* other primitives are never extensible, per spec */
}

static MValue native_object_seal(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc >= 1 && m_is_obj(args[0])) {
        MObject* o = m_as_obj(args[0]);
        o->extensible = 0;
        for (uint32_t i = 0; i < o->count; i++)
            o->props[i].attrs &= (uint8_t)~MP_CONFIGURABLE;
        for (uint32_t i = 0; i < o->accCount; i++)
            o->accs[i].attrs &= (uint8_t)~MP_CONFIGURABLE;
    } else if (argc >= 1 && m_is_arr(args[0]))
        arr_seal_bits(m_as_arr(args[0]), 0);
    else if (argc >= 1 && m_is_promise(args[0]))
        promise_seal_bits(m_as_promise(args[0]), 0);
    else if (argc >= 1 && (m_is_typedarray(args[0]) ||
                           m_is_dataview(args[0]) ||
                           m_is_arraybuffer(args[0]))) {
        /* — node-probed: a TypedArray with elements refuses
         * sealing ("Cannot seal array buffer views with elements");
         * empty views/buffers/DataViews seal the named layer */
        if (m_is_typedarray(args[0]) && m_as_typedarray(args[0])->length > 0)
            m_throw_named(vm, "TypeError",
                          "Cannot seal array buffer views with elements");
        if (m_is_typedarray(args[0])) {
            MTypedArray* t = m_as_typedarray(args[0]);
            t->noExtend = 1;
            view_integrity_lock(t->named, 0);
        } else if (m_is_dataview(args[0])) {
            MDataView* d = m_as_dataview(args[0]);
            d->noExtend = 1;
            view_integrity_lock(d->named, 0);
        } else {
            MArrayBuffer* b = m_as_arraybuffer(args[0]);
            b->noExtend = 1;
            view_integrity_lock(b->named, 0);
        }
    }
    else if (argc >= 1 && m_is_fn(args[0])) {
        /* functions are ordinary objects: seal their own props (the
         * level lives in vm.c's side table — never a FnProp record) */
        m_fn_set_integrity(m_as_fn(args[0]), 1);
        FnProp* p = fnprops_find(m_as_fn(args[0]));
        if (p && p->props) {
            for (uint32_t i = 0; i < p->props->count; i++)
                p->props->props[i].attrs &= (uint8_t)~MP_CONFIGURABLE;
            for (uint32_t i = 0; i < p->props->accCount; i++)
                p->props->accs[i].attrs &= (uint8_t)~MP_CONFIGURABLE;
        }
    }
    return argc >= 1 ? args[0] : M_UNDEFINED;
}

static MValue native_object_freeze(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)vm; (void)thisv;
    if (argc >= 1 && m_is_obj(args[0])) {
        MObject* o = m_as_obj(args[0]);
        o->extensible = 0;
        o->frozen = 1; /* the fast isFrozen marker; writes ride the bits */
        for (uint32_t i = 0; i < o->count; i++)
            o->props[i].attrs &=
                (uint8_t)~(MP_WRITABLE | MP_CONFIGURABLE);
        for (uint32_t i = 0; i < o->accCount; i++)
            o->accs[i].attrs &= (uint8_t)~MP_CONFIGURABLE;
    } else if (argc >= 1 && m_is_arr(args[0]))
        arr_seal_bits(m_as_arr(args[0]), 1);
    else if (argc >= 1 && m_is_promise(args[0]))
        promise_seal_bits(m_as_promise(args[0]), 1);
    else if (argc >= 1 && (m_is_typedarray(args[0]) ||
                           m_is_dataview(args[0]) ||
                           m_is_arraybuffer(args[0]))) {
        /* — node-probed: a TypedArray with elements refuses
         * freezing ("Cannot freeze array buffer views with elements");
         * empty views/buffers/DataViews freeze the named layer */
        if (m_is_typedarray(args[0]) && m_as_typedarray(args[0])->length > 0)
            m_throw_named(vm, "TypeError",
                          "Cannot freeze array buffer views with elements");
        if (m_is_typedarray(args[0])) {
            MTypedArray* t = m_as_typedarray(args[0]);
            t->noExtend = 1;
            view_integrity_lock(t->named, 1);
        } else if (m_is_dataview(args[0])) {
            MDataView* d = m_as_dataview(args[0]);
            d->noExtend = 1;
            view_integrity_lock(d->named, 1);
        } else {
            MArrayBuffer* b = m_as_arraybuffer(args[0]);
            b->noExtend = 1;
            view_integrity_lock(b->named, 1);
        }
    }
    else if (argc >= 1 && m_is_fn(args[0])) {
        m_fn_set_integrity(m_as_fn(args[0]), 2);
        FnProp* p = fnprops_find(m_as_fn(args[0]));
        if (p && p->props) {
            for (uint32_t i = 0; i < p->props->count; i++)
                p->props->props[i].attrs &=
                    (uint8_t)~(MP_WRITABLE | MP_CONFIGURABLE);
            for (uint32_t i = 0; i < p->props->accCount; i++)
                p->props->accs[i].attrs &= (uint8_t)~MP_CONFIGURABLE;
        }
    }
    return argc >= 1 ? args[0] : M_UNDEFINED;
}
/* Object.fromEntries — ES2019 spec law:
 * RequireObjectCoercible(iterable); OrdinaryObjectCreate(%Object.prototype%);
 * GetIterator(iterable, sync); then AddEntriesFromIterable:
 * IteratorStepValue → not-done / not-object handling, Get(entry, "0"),
 * Get(entry, "1"), ToPropertyKey, CreateDataPropertyOrThrow.
 * Close-on-abrupt: only the entry-processing steps close (Get 0/1, the
 * ToPropertyKey coercion, a non-object entry) — IteratorNext / the
 * done / value getters / an uncallable next() never close (node-true;
 * the iterator-not-closed-* rows pin it). */
static MValue native_object_from_entries(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0 || args[0] == M_UNDEFINED || args[0] == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    MValue iterable = args[0];
    MObject* o = m_object_new();
    o->proto = m_object_proto_object(); /* OrdinaryObjectCreate(%Object.prototype%) */

    /* GetIterator(iterable, sync) — GetMethod abrupt propagates raw
     * (no iterator exists yet, so no close either) */
    MValue iterSym = fa_wellknown(vm, "iterator");
    if (!m_is_sym(iterSym)) iterSym = M_UNDEFINED;
    MValue method = get_prop_key(vm, iterable, iterSym);
    if (method == M_UNDEFINED || method == M_NULL)
        m_throw_named(vm, "TypeError",
                      "%s is not iterable",
                      m_str_utf8dup(m_value_string(iterable)));
    if (!m_is_fn(method))
        m_throw_named(vm, "TypeError",
                      "%s is not iterable (Symbol.iterator is not callable)",
                      m_str_utf8dup(m_value_string(iterable)));
    MValue iter = m_call_value(vm, method, iterable, NULL, 0); /* abrupt propagates, no close */
    if (!spec_is_object(iter))
        m_throw_named(vm, "TypeError",
                      "Result of the Symbol.iterator method is not an object");
    MValue nextFn = get_prop_key(vm, iter, m_ptr_value(m_string_ascii("next")));
    if (!m_is_fn(nextFn))
        m_throw_named(vm, "TypeError",
                      "Iterator result is not an object");
    MValue key0 = m_ptr_value(m_string_ascii("0"));
    MValue key1 = m_ptr_value(m_string_ascii("1"));
    for (;;) {
        /* IteratorNext — abrupt propagates without close */
        MValue res = m_call_value(vm, nextFn, iter, NULL, 0);
        if (!spec_is_object(res))
            m_throw_named(vm, "TypeError",
                          "Iterator result is not an object");
        int aerr = 0;
        MValue doneV = m_get_absorbing(vm, res,
            m_ptr_value(m_string_ascii("done")), &aerr);
        if (aerr) m_throw(vm, doneV); /* abrupt propagates, no close */
        if (m_truthy(doneV)) return m_obj_value(o);
        aerr = 0;
        MValue entry = m_get_absorbing(vm, res,
            m_ptr_value(m_string_ascii("value")), &aerr);
        if (aerr) m_throw(vm, entry); /* abrupt propagates, no close */
        if (!spec_is_object(entry)) {
            /* IteratorClose with a new TypeError */
            (void)m_iterator_close(vm, iter, 1);
            m_throw_named(vm, "TypeError",
                          "Iterator result is not an object");
        }
        aerr = 0;
        MValue key = m_get_absorbing(vm, entry, key0, &aerr);
        if (aerr) { /* IfAbruptCloseIterator */
            (void)m_iterator_close(vm, iter, 1);
            m_throw(vm, key);
        }
        aerr = 0;
        MValue value = m_get_absorbing(vm, entry, key1, &aerr);
        if (aerr) { /* IfAbruptCloseIterator */
            (void)m_iterator_close(vm, iter, 1);
            m_throw(vm, value);
        }
        /* ToPropertyKey — a throwing coercer closes */
        MValue propKey;
        if (m_is_string(key) || m_is_sym(key)) {
            propKey = key; /* passthrough */
        } else {
            aerr = 0;
            MValue prim = m_to_primitive_absorbing(vm, key, 2 /* string hint */, &aerr);
            if (aerr) {
                (void)m_iterator_close(vm, iter, 1);
                m_throw(vm, prim);
            }
            if (m_is_sym(prim) || m_is_string(prim)) propKey = prim;
            else propKey = m_ptr_value(m_value_string(prim));
        }
        /* CreateDataPropertyOrThrow — fresh ordinary extensible
         * object; cannot fail */
        m_object_set(o, propKey, value);
        m_object_set_attrs(o, propKey,
                           MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE);
    }
}
/* — the descriptor tier —
 * every own property carries real writable/enumerable/configurable bits
 * (MP_* on MProp / MAccessor). getOwnPropertyDescriptor reports them;
 * defineProperty runs the spec's ValidateAndApplyPropertyDescriptor
 * (see m_object_define_property below) — contract principle: spec truth
 * or a loud refusal, never a silent approximation. */
static void desc_set(MObject* d, const char* k, MValue v) {
    m_object_set(d, m_ptr_value(m_string_new(k, (uint32_t)strlen(k))), v);
}

/* name_is is a vm.c static; object.c compares keys itself */
static int okey_is(const MString* k, const char* lit) {
    return m_string_eq_ascii((MString*)k, lit);
}

/* — the spec defineProperty core (; V8's exact messages, the
 * probe battery pinned them byte-for-byte) — */

/* spec HasProperty for the fixed string keys ToPropertyDescriptor uses
 * (proto walk; accessor or data — never invokes a getter) */
/* MValue-generic HasProperty for descriptor members (IsObject covers
 * functions — a descriptor may be a plain function carrying own props
 * on its side-object). Chain-walks MObject arms and MFn arms; the
 * fn hop goes through the fn side-object (fp->props). */
static int desc_has(struct VM* vm, MValue d, const char* name) {
    (void)vm;
    MString* nm = m_string_ascii(name);
    MValue key = m_ptr_value(nm);
    int pd = 0;
    for (MValue cur = d;
         cur != M_NULL && cur != M_UNDEFINED && pd < 64;
         pd++, cur = m_next_proto_value(vm, cur)) {
        if (m_is_fn(cur)) {
            FnProp* fp = fnprops_find(m_as_fn(cur));
            if (fp && fp->props &&
                (m_object_find_accessor(fp->props, key) ||
                 m_object_find(fp->props, key)))
                return 1;
            continue;
        }
        if (m_is_arr(cur)) { /* the named layer carries own keys */
            MArray* da = m_as_arr(cur);
            if (da->named &&
                (m_object_find(da->named, key) ||
                 m_object_find_accessor(da->named, key)))
                return 1;
            uint32_t ix2;
            if (m_key_to_index(key, &ix2)) {
                if (m_array_has(da, ix2)) return 1;
                if (da->idxAttrs) {
                    char ib[16];
                    snprintf(ib, sizeof ib, "%u", ix2);
                    MValue kv = m_ptr_value(m_string_new(ib,
                                        (uint32_t)strlen(ib)));
                    if (m_object_find(da->idxAttrs, kv) ||
                        m_object_find_accessor(da->idxAttrs, kv))
                        return 1;
                }
            }
            continue;
        }
        if (!m_is_obj(cur)) return 0;
        MObject* o = m_as_obj(cur);
        if (m_object_find_accessor(o, key) || m_object_find(o, key))
            return 1;
    }
    /* the flat-model Object.prototype trio resolves from the segment
     * for plain objects too (same tail has_prop uses). : a
     * nullProto descriptor map (Object.create(null)) has no
     * Object.prototype — the backstop does not serve it. */
    if (!(m_is_obj(d) && m_as_obj(d)->nullProto) &&
        (okey_is(nm, "hasOwnProperty") || okey_is(nm, "isPrototypeOf") ||
         okey_is(nm, "propertyIsEnumerable") || okey_is(nm, "toString") ||
         okey_is(nm, "valueOf")))
        return 1;
    return 0;
}
#define DESC_HAS(d, name) (desc_has(vm, (d), (name)))

static MValue desc_get(struct VM* vm, MValue d, const char* name) {
    /* spec Get: invokes accessors — throws propagate, as they must */
    return m_vm_get_prop(vm, d, name);
}

static int desc_flag(struct VM* vm, MValue d, const char* name) {
    return m_truthy(desc_get(vm, d, name));
}

void m_object_define_property(struct VM* vm, MObject* o, MValue key,
                              const char* keyText, MValue desc, int fnOwn) {
    /* descriptor shape validation first (spec: the pair-mix TypeError
     * precedes every object-relative check) */
    int hasG = DESC_HAS(desc, "get"), hasS = DESC_HAS(desc, "set");
    int hasV = DESC_HAS(desc, "value"), hasW = DESC_HAS(desc, "writable");
    int hasE = DESC_HAS(desc, "enumerable"),
        hasC = DESC_HAS(desc, "configurable");
    MValue gv = hasG ? desc_get(vm, desc, "get") : M_UNDEFINED;
    MValue sv = hasS ? desc_get(vm, desc, "set") : M_UNDEFINED;
    MValue vv = hasV ? desc_get(vm, desc, "value") : M_UNDEFINED;
    int wv = hasW ? desc_flag(vm, desc, "writable") : 0;
    int ev = hasE ? desc_flag(vm, desc, "enumerable") : 0;
    int cv = hasC ? desc_flag(vm, desc, "configurable") : 0;
    if ((hasG || hasS) && (hasV || hasW))
        m_throw_named(vm, "TypeError",
                      "Invalid property descriptor. Cannot both specify "
                      "accessors and a value or writable attribute, "
                      "#<Object>");
    if (hasG && gv != M_UNDEFINED && !m_is_fn(gv))
        m_throw_named(vm, "TypeError",
                      "Getter must be a function");
    if (hasS && sv != M_UNDEFINED && !m_is_fn(sv))
        m_throw_named(vm, "TypeError",
                      "Setter must be a function");

    int isAccCur;
    uint8_t cur = m_object_own_attrs(o, key, &isAccCur);
    int found = (m_object_find(o, key) != NULL) || isAccCur;

    if (!found && !o->extensible)
        m_throw_named(vm, "TypeError",
                      "Cannot define property %s, object is not extensible",
                      keyText);
    if (found && !(cur & MP_CONFIGURABLE)) {
        /* the frozen-shape amendment rules */
        if (hasC && cv)
            m_throw_named(vm, "TypeError",
                          "Cannot redefine property: %s", keyText);
        if (hasE && ev != !!(cur & MP_ENUMERABLE))
            m_throw_named(vm, "TypeError",
                          "Cannot redefine property: %s", keyText);
        if (isAccCur) {
            if (hasV || hasW)
                m_throw_named(vm, "TypeError",
                              "Cannot redefine property: %s", keyText);
            MAccessor* a = m_object_find_accessor(o, key);
            if (hasG && !((m_is_fn(gv) && a->get == gv) ||
                          (gv == M_UNDEFINED && a->get == M_UNDEFINED)))
                m_throw_named(vm, "TypeError",
                              "Cannot redefine property: %s", keyText);
            if (hasS && !((m_is_fn(sv) && a->set == sv) ||
                          (sv == M_UNDEFINED && a->set == M_UNDEFINED)))
                m_throw_named(vm, "TypeError",
                              "Cannot redefine property: %s", keyText);
            /* the allowed amendments are the same accessor pair */
        } else if (hasG || hasS) {
            m_throw_named(vm, "TypeError",
                          "Cannot redefine property: %s", keyText);
        } else {
            MValue* slot = m_object_find(o, key);
            if (hasW && wv && !(cur & MP_WRITABLE))
                m_throw_named(vm, "TypeError",
                              "Cannot redefine property: %s", keyText);
            /* spec: a non-configurable but writable data prop takes
             * arbitrary value changes (only writable true->false is a
             * one-way move elsewhere in ValidateAndApply) */
            if (hasV && !(cur & MP_WRITABLE) && !m_same_value(vv, *slot))
                m_throw_named(vm, "TypeError",
                              "Cannot redefine property: %s", keyText);
        }
    }
    /* apply (CreateAccessorProperty / CreateDataProperty shapes) */
    if ((hasG || hasS)) {
        /* Node-verified branding: an empty-named get/set fn becomes
         * "get"/"set" at install (no key text — V8's present shape;
         * named fns keep their names) */
        if (hasG && m_is_fn(gv) && m_fn_name(m_as_fn(gv))[0] == '\0')
            m_native_fn_set_name(m_as_fn(gv), "get");
        if (hasS && m_is_fn(sv) && m_fn_name(m_as_fn(sv))[0] == '\0')
            m_native_fn_set_name(m_as_fn(sv), "set");
    }
    if (hasG || hasS || ((!hasV && !hasW) && found && isAccCur)) {
        /* the accessor arm — also for a generic descriptor (only
         * enumerable/configurable) sitting on a current accessor:
         * the current kind is kept, the pair survives, E/C merge */
        uint8_t attrs = found ? (cur & (MP_ENUMERABLE | MP_CONFIGURABLE)) : 0;
        if (hasE) attrs = ev ? (attrs | MP_ENUMERABLE) : (attrs & ~MP_ENUMERABLE);
        if (hasC) attrs = cv ? (attrs | MP_CONFIGURABLE) : (attrs & ~MP_CONFIGURABLE);
        MValue g = hasG ? gv : (found && isAccCur
                                    ? m_object_find_accessor(o, key)->get
                                    : M_UNDEFINED);
        MValue s2 = hasS ? sv : (found && isAccCur
                                    ? m_object_find_accessor(o, key)->set
                                    : M_UNDEFINED);
        m_object_set_accessor_attrs(o, key, g, s2, attrs);
    } else {
        uint8_t attrs = 0;
        if (found) {
            attrs |= (cur & (MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE));
            /* accessor → data type change: writable resets (the new
             * descriptor's [[Writable]] defaults false), but the
             * current enumerable/configurable carry when absent from
             * the new descriptor (spec ValidateAndApply) */
            if (isAccCur) attrs &= (MP_ENUMERABLE | MP_CONFIGURABLE);
        } else if (fnOwn && keyText) {
            /* the fn intrinsic owns synthesize their spec descriptor when
             * nothing is stored yet: length/name are {writable: false,
             * enumerable: false, configurable: true}; prototype is
             * {writable: true, enumerable: false, configurable: false} —
             * node keeps configurable:true for length/name forever */
            if (strcmp(keyText, "length") == 0 ||
                strcmp(keyText, "name") == 0)
                attrs |= MP_CONFIGURABLE;
            else if (strcmp(keyText, "prototype") == 0)
                attrs |= MP_WRITABLE;
        }
        if (hasW) attrs = (attrs & ~MP_WRITABLE) | (wv ? MP_WRITABLE : 0);
        if (hasE) attrs = (attrs & ~MP_ENUMERABLE) | (ev ? MP_ENUMERABLE : 0);
        if (hasC) attrs = (attrs & ~MP_CONFIGURABLE) | (cv ? MP_CONFIGURABLE : 0);
        MValue v = hasV ? vv : (found && !isAccCur ? *m_object_find(o, key)
                                                   : M_UNDEFINED);
        if (found && isAccCur) {
            /* accessor -> data: m_object_set purges the pair and the
             * slot's seq is inherited (creation order preserved) */
            m_object_set(o, key, v);
        } else if (found) {
            *m_object_find(o, key) = v;
            /* attrs applied below via the slot scan */
        } else {
            m_object_set(o, key, M_UNDEFINED); /* W|E|C */
            *m_object_find(o, key) = v;
        }
        /* write the final attrs bitmap onto the slot */
        uint32_t kh = m_key_hash(key);
        for (uint32_t i = 0; i < o->count; i++)
            if (m_key_hash(o->props[i].key) == kh &&
                m_key_eq(o->props[i].key, key)) {
                o->props[i].attrs = attrs;
                break;
            }
    }
}

static MObject* data_descriptor(MValue value, uint8_t attrs) {
    MObject* d = m_object_new();
    d->proto = m_object_proto_object();
    desc_set(d, "value", value);
    desc_set(d, "writable", (attrs & MP_WRITABLE) ? M_TRUE : M_FALSE);
    desc_set(d, "enumerable", (attrs & MP_ENUMERABLE) ? M_TRUE : M_FALSE);
    desc_set(d, "configurable", (attrs & MP_CONFIGURABLE) ? M_TRUE : M_FALSE);
    return d;
}

static MObject* accessor_descriptor(MValue get, MValue set,
                                    uint8_t attrs) {
    MObject* d = m_object_new();
    d->proto = m_object_proto_object();
    desc_set(d, "get", get);
    desc_set(d, "set", set);
    desc_set(d, "enumerable", (attrs & MP_ENUMERABLE) ? M_TRUE : M_FALSE);
    desc_set(d, "configurable", (attrs & MP_CONFIGURABLE) ? M_TRUE : M_FALSE);
    return d;
}

static MValue native_object_get_own_property_descriptor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 2)
        m_throw_named(vm, "TypeError",
                      "Object.getOwnPropertyDescriptor requires an object "
                      "and a key");
    MValue o = args[0];
    if (o == M_UNDEFINED || o == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    if (!m_is_obj(o) && !m_is_arr(o) && !m_is_fn(o) && !m_is_typedarray(o)
        && !m_is_promise(o) && !m_is_string(o) && !m_is_dataview(o)
        && !m_is_arraybuffer(o))
        /* null/undefined refuse above; numbers, booleans and symbols own
         * nothing — absent, per spec */
        return M_UNDEFINED;
    /* ToPropertyKey (spec 7.1.14): strings and symbols pass through;
     * everything else stringifies (undefined → "undefined", null →
     * "null", 0 → "0", -0 → "0", Infinity → "Infinity", NaN → "NaN",
     * true → "true"); symbols stay identity keys. */
    MValue key = m_key_to_string(vm, args[1]);
    /* the raw-primitive-string exotic arm (spec 10.4.3.4): ToObject
     * coerces a string primitive; its indices and length are
     * {w:false,c:false} data props */
    if (m_is_string(o)) {
        MString* s = m_as_string(o);
        MString* k = m_is_string(key) ? m_as_string(key)
                                      : m_value_string(key);
        uint32_t ix;
        if (m_string_eq_ascii(k, "length"))
            return m_obj_value(data_descriptor(
                m_number_value((double)s->len), 0)); /* w:false e:false c:false */
        if (m_key_to_index(m_ptr_value(k), &ix) && ix < s->len)
            return m_obj_value(data_descriptor(
                m_ptr_value(m_string_units(s->units + ix, 1)),
                MP_ENUMERABLE)); /* w:false c:false */
        return M_UNDEFINED;
    }
    /* the array faces: length is w:true e:false c:false (V8 truth, the
     * probe battery pins it); elements are W|E|C pairs */
    if (m_is_arr(o)) {
        MString* k = m_is_string(key) ? m_as_string(key)
                                      : m_value_string(key);
        if (m_string_eq_ascii(k, "length"))
            return m_obj_value(data_descriptor(
                m_number_value((double)m_as_arr(o)->len),
                m_as_arr(o)->lenRO ? 0 : MP_WRITABLE)); /* freeze: w:false */
        uint32_t ix;
        if (m_key_to_index(m_ptr_value(k), &ix)) {
            MArray* a = m_as_arr(o);
            if (a->idxAttrs) { /* a descriptor's real bits  */
                char ib[16];
                snprintf(ib, sizeof ib, "%u", ix);
                MValue kv = m_ptr_value(m_string_ascii(ib));
                MAccessor* acc = m_object_find_accessor(a->idxAttrs, kv);
                if (acc) return m_obj_value(accessor_descriptor(
                    acc->get, acc->set, m_object_own_attrs(a->idxAttrs,
                                                           kv, &(int){0})));
                MValue* mirror = m_object_find(a->idxAttrs, kv);
                if (mirror) {
                    int ia;
                    uint8_t at = m_object_own_attrs(a->idxAttrs, kv, &ia);
                    if (!m_array_has(a, ix)) { /* defined as a hole:
                        the descriptor's own value is the truth */
                        return m_obj_value(data_descriptor(
                            *mirror, at)); 
                    }
                    /* data: items carry the authoritative value */
                    return m_obj_value(data_descriptor(m_array_get(a, ix),
                                                       at));
                }
            }
            if (!m_array_has(a, ix)) return M_UNDEFINED;
            return m_obj_value(data_descriptor(m_array_get(a, ix),
                                               MP_WRITABLE | MP_ENUMERABLE |
                                                   MP_CONFIGURABLE));
        }
        {
            MArray* an = m_as_arr(o);
            if (an->named) { /* the named own layer —
                              symbol identity lookups */
                MValue* slot = m_object_find(an->named, key);
                MAccessor* acc = m_object_find_accessor(an->named, key);
                if (acc)
                    return m_obj_value(accessor_descriptor(
                        acc->get, acc->set,
                        m_object_own_attrs(an->named, key,
                                           &(int){0})));
                if (slot)
                    return m_obj_value(data_descriptor(
                        *slot,
                        m_object_own_attrs(an->named, key,
                                           &(int){0})));
            }
        }
        return M_UNDEFINED; /* nothing own (the index lane, else absent) */
    }
    /* the carrier named layer on promise faces */
    if (m_is_promise(o)) {
        MPromise* p = m_as_promise(o);
        MObject* named = p->named;
        if (named) {
            MValue* slot = m_object_find(named, key);
            MAccessor* acc = m_object_find_accessor(named, key);
            if (acc)
                return m_obj_value(accessor_descriptor(
                    acc->get, acc->set,
                    m_object_own_attrs(named, key, &(int){0})));
            if (slot)
                return m_obj_value(data_descriptor(
                    *slot,
                    m_object_own_attrs(named, key, &(int){0})));
        }
        return M_UNDEFINED;
    }
    if (m_is_typedarray(o) || m_is_arraybuffer(o) || m_is_dataview(o)) {
        /* — the named layer: the own named/symbol
         * records (spec order: indices then named keys, creation
         * order). The internal slots never materialize as own
         * descriptors — `length` & co. stay prototype accessors. */
        MString* k = m_is_string(key) ? m_as_string(key)
                                      : m_value_string(key);
        if (m_is_typedarray(o)) {
            MTypedArray* t = m_as_typedarray(o);
            uint32_t ix;
            if (m_key_to_index(m_ptr_value(k), &ix) && ix < t->length)
                return m_obj_value(data_descriptor(
                    m_number_value(m_ta_get(t, ix)),
                    MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE));
        }
        MObject* named = m_is_typedarray(o) ? m_as_typedarray(o)->named
                       : m_is_arraybuffer(o) ? m_as_arraybuffer(o)->named
                                             : m_as_dataview(o)->named;
        if (named) {
            MValue* slot = m_object_find(named, key);
            MAccessor* acc = m_object_find_accessor(named, key);
            int isAcc;
            if (acc)
                return m_obj_value(accessor_descriptor(
                    acc->get, acc->set,
                    m_object_own_attrs(named, key, &(int){0})));
            if (slot)
                return m_obj_value(data_descriptor(
                    *slot,
                    m_object_own_attrs(named, key, &(int){0})));
            (void)isAcc;
        }
        return M_UNDEFINED; /* the internal slots never materialize */
    }
    {
        MString* sw = string_wrapper_str(o);
        if (sw) {
            MString* k = m_is_string(key) ? m_as_string(key)
                                          : m_value_string(key);
            uint32_t ix;
            if (m_string_eq_ascii(k, "length"))
                return m_obj_value(data_descriptor(
                    m_number_value((double)sw->len), 0)); /* w:false e:false c:false */
            if (m_key_to_index(m_ptr_value(k), &ix) && ix < sw->len)
                return m_obj_value(data_descriptor(
                    m_ptr_value(m_string_units(sw->units + ix, 1)),
                    MP_ENUMERABLE)); /* w:false c:false */
        }
    }
    MObject* ob = m_is_obj(o) ? m_as_obj(o) : NULL;
    if (m_is_fn(o)) {
        /* the side-object answers only for keys it owns — static
         * members (methods/accessors/fields) are DefineOwnProperty'd
         * over the ctor's intrinsic owns, per the class mint law, and
         * report with their own attributes (node-true); anything else
         * (length/name/prototype on a plain ctor) synthesizesVirtually */
        FnProp* p0 = fnprops_find(m_as_fn(o));
        int hasProps = p0 && p0->props;
        int propsOwns = hasProps &&
            (m_object_find_accessor(p0->props, key) ||
             m_object_find(p0->props, key));
        if (propsOwns) {
            ob = p0->props;
        } else if (m_fn_is_native_resident(m_as_fn(o))) {
            /* native residents: the props table is the own face — every
             * resident planted its name/length at boot; an absent key
             * means no own property (deleted) — never synthesize */
            return M_UNDEFINED;
        } else {
            /* JS closures: the virtual owns (length, name, prototype)
             * synthesize their descriptors from the FnDef/FnProp record
             * */
            MValue virtual_d = m_fn_own_descriptor(vm, o, key);
            if (virtual_d != M_UNDEFINED) return virtual_d;
            if (hasProps) ob = p0->props;
        }
    }
    if (!ob) return M_UNDEFINED;
    if (slot_is_fn_proto_wire(ob, key)) return M_UNDEFINED; /* the wiring, not an own property */
    int isAcc;
    uint8_t attrs = m_object_own_attrs(ob, key, &isAcc);
    MAccessor* acc = isAcc ? m_object_find_accessor(ob, key) : NULL;
    if (isAcc && acc)
        return m_obj_value(accessor_descriptor(acc->get, acc->set, attrs));
    MValue* slot = m_object_find(ob, key);
    if (slot && !isAcc)
        return m_obj_value(data_descriptor(*slot, attrs));
    return M_UNDEFINED;
}

static MValue native_object_get_own_property_names(VM* vm, MValue thisv,
                                                   MValue* args,
                                                   uint32_t argc);
/* (the reliability sweep): Object.getOwnPropertyDescriptors —
 * one descriptor record per own name (strings and symbols), the same
 * records the singular gOPD mints, insertion order (V8 probed) */
static MValue native_object_get_own_property_descriptors(VM* vm, MValue thisv,
                                                          MValue* args,
                                                          uint32_t argc) {
    /**/
    (void)thisv;
    MObject* r = m_object_new();
    r->proto = m_object_proto_object();
    if (argc == 0) return m_obj_value(r);
    MValue o = args[0];
    if (o == M_UNDEFINED || o == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    /* enumerate the own names exactly as gOPN does, then ask the
     * singular gOPD machinery for each record */
    MArray* names = (MArray*)m_as_arr(native_object_get_own_property_names(
        vm, thisv, args, argc));
    if (m_is_obj(o) || m_is_fn(o) || m_is_arr(o) || m_is_string(o)) {
        for (uint32_t i = 0; i < names->len; i++) {
            /* string names: gOPN's list; symbols ride the enum walk */
        }
    }
    /* the string names */
    for (uint32_t i = 0; i < names->len; i++) {
        MValue key = m_array_get(names, i);
        MValue sub[2] = {o, key};
        MValue d = native_object_get_own_property_descriptor(vm, thisv, sub, 2);
        if (d != M_UNDEFINED)
            m_object_set(r, key, d);
    }
    /* the symbol names (the same props table walk gOPS uses) */
    {
        MObject* ob = NULL;
        if (m_is_obj(o)) ob = m_as_obj(o);
        else if (m_is_fn(o)) {
            FnProp* p = fnprops_find(m_as_fn(o));
            if (p && p->props) ob = p->props;
        } else if (m_is_arr(o)) {
            MArray* sarr = m_as_arr(o);
            ob = sarr->named; /* the named layer carries the symbols */
        }
        if (ob) {
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(ob, &ec, &it))
                if (m_is_sym(it.key)) {
                    MValue sub[2] = {o, it.key};
                    MValue d = native_object_get_own_property_descriptor(
                        vm, thisv, sub, 2);
                    if (d != M_UNDEFINED) m_object_set(r, it.key, d);
                }
        }
    }
    return m_obj_value(r);
}

/* (the reliability sweep): the groupBy pair — Object.groupBy
 * answers a null-prototype object keyed by ToPropertyKey (insertion
 * order = first appearance); Map.groupBy answers a real Map with the
 * raw callback result as the key (V8: Map.groupBy keys are not
 * stringified — Map.get(0) hits the integer key). Items read entirely
 * through the ArrLike machinery; holes group as present undefined */
int spec_is_object(MValue v);

static MValue group_by_impl(VM* vm, MValue* args, uint32_t argc, int asMap) {
    (void)argc;
    MValue cb = args[1];
    if (!m_is_fn(cb))
        m_throw_named(vm, "TypeError",
                      "%s is not a function",
                      m_str_utf8dup(m_value_string(cb)));
    MValue items = args[0];
    if (items == M_UNDEFINED || items == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    /* the spec's GetIterator: GetMethod(items, @@iterator) — a missing
     * (undefined/null) method is a TypeError; a present non-callable
     * method is a TypeError too (GetMethod throws); a throwing getter
     * propagates raw */
    MValue iterSym = iter_boot_symbol(vm);
    MValue method = get_prop_key(vm, items, iterSym); /* ? GetMethod */
    if (method == M_UNDEFINED || method == M_NULL)
        m_throw_named(vm, "TypeError",
                      "%s is not iterable",
                      m_str_utf8dup(m_inspect(vm, items)));
    if (!m_is_fn(method))
        m_throw_named(vm, "TypeError",
                      "items[Symbol.iterator] is not a function");
    MValue it = m_call_value(vm, method, items, NULL, 0);
    if (!spec_is_object(it))
        m_throw_named(vm, "TypeError",
                      "Symbol.iterator returned a non-object");
    /* the IteratorRecord caches NextMethod at creation */
    MValue nextFn = get_prop_key(vm, it,
                                 m_ptr_value(m_key_ascii("next")));
    if (!m_is_fn(nextFn))
        m_throw_named(vm, "TypeError",
                      "Iterator next is not callable (Mikro profile text)");
    MMap* groupMap = NULL;
    MObject* groupObj = NULL;
    if (asMap) groupMap = m_map_new();
    else { groupObj = m_object_new(); groupObj->nullProto = 1; /* OrdinaryObjectCreate(null) */ }
    uint64_t k = 0;
    for (;;) {
        MValue res = m_call_value(vm, nextFn, it, NULL, 0);
        if (!spec_is_object(res))
            m_throw_named(vm, "TypeError",
                          "Iterator result %s is not an object",
                          m_str_utf8dup(m_inspect(vm, res)));
        MValue doneV = get_prop_key(vm, res,
                                    m_ptr_value(m_key_ascii("done")));
        if (m_truthy(doneV)) break; /* plain ? — no close */
        MValue v = get_prop_key(vm, res,
                                m_ptr_value(m_key_ascii("value")));
        MValue argv[2] = { v, m_number_value((double)k++) };
        int threw = 0;
        /* Call(cb, undefined, « value, k ») — the receiver is
         * undefined; an abrupt runs IfAbruptCloseIterator (the
         * underlying iterator is closed, then the abrupt travels) */
        MValue key = m_call_absorbing_this2(vm, cb, M_UNDEFINED,
                                            argv[0], argv[1], &threw);
        if (threw) {
            (void)m_iterator_close(vm, it, 1); /* swallow: original stands */
            m_throw(vm, key);
        }
        if (asMap) {
            /* raw key identity bucket */
            long at = m_map_find(groupMap, key);
            if (at < 0) {
                MArray* fresh = m_array_new();
                m_map_set(groupMap, key, m_arr_value(fresh));
                m_array_set(fresh, fresh->len, v);
                continue;
            }
            MValue gval = m_map_get(groupMap, key);
            m_array_set(m_as_arr(gval), m_as_arr(gval)->len, v);
            continue;
        } else {
            /* ToPropertyKey(key) — a throwing key coercer travels raw
             * (the IfAbruptCloseIterator close for the coercion leg is
             * un-pinned by any in-slice row today) */
            MValue ko = m_key_to_string(vm, key);
            MValue* slot = m_object_find(groupObj, ko);
            if (!slot) {
                MArray* fresh = m_array_new();
                m_object_set(groupObj, ko, m_arr_value(fresh));
                m_array_set(fresh, fresh->len, v);
                continue;
            }
            MValue gval = *slot;
            m_array_set(m_as_arr(gval), m_as_arr(gval)->len, v);
            continue;
        }
    }
    return asMap ? m_map_value(groupMap) : m_obj_value(groupObj);
}

static MValue native_object_group_by(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    /**/
    (void)thisv;
    return group_by_impl(vm, args, argc, 0);
}

MValue native_map_group_by(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    /**/
    (void)thisv;
    return group_by_impl(vm, args, argc, 1);
}

/* (the reliability sweep): Object.prototype.isPrototypeOf —
 * the chain membership walk. The receiver's chain is walked through
 * the canonical/kind proto singletons exactly the way OP_INSTANCEOF's
 * name-match tier documents them; a null/undefined V is the spec
 * ToObject refusal text. Primitive receivers answer false (the
 * no-boxing tier: only String.prototype.isPrototypeOf("s") would need
 * a box — out-of-profile, never printed by any twin) */
/* the want-name -> global-index memo: host_global_index scans the
 * name table with strcmp per call, and kind_proto_singleton runs on
 * every flat-carrier chain hop — the name table itself is fixed at
 * boot, so the index is a constant; the prototype VALUE continues to
 * be read live below (a `Promise.prototype = x` reassignment keeps
 * its observable — only the unchanging lookup is skipped). */
#define KPS_GI_MEMO 24
static const char* sKpsWant[KPS_GI_MEMO];
static int sKpsGi[KPS_GI_MEMO];

MObject* kind_proto_singleton(VM* vm, MValue v) {
    const char* want = NULL;
    if (m_is_arr(v)) want = "Array";
    else if (m_is_set(v)) want = m_as_set(v)->weak ? "WeakSet" : "Set";
    else if (m_is_map(v)) want = m_as_map(v)->weak ? "WeakMap" : "Map";
    else if (m_is_promise(v)) want = "Promise";
    else if (m_is_arraybuffer(v)) want = "ArrayBuffer";
    else if (m_is_dataview(v)) want = "DataView";
    else if (m_is_typedarray(v)) want = m_ta_kind_name(m_as_typedarray(v)->elemKind);
    /* dates are objects now : the plain-object path covers them */
    else if (m_is_fn(v)) {
        FnProp* p = fnprops_find(m_as_fn(v));
        return p && p->proto ? p->proto : NULL;
    }
    if (!want) return NULL;
    int gi = -1;
    for (uint32_t i = 0; i < KPS_GI_MEMO; i++) {
        if (sKpsWant[i] == want) { gi = sKpsGi[i]; break; }
    }
    if (gi == -1) {
        gi = host_global_index(want);
        for (uint32_t i = 0; i < KPS_GI_MEMO; i++) {
            if (!sKpsWant[i]) {
                sKpsWant[i] = want;
                sKpsGi[i] = gi;
                break;
            }
        }
    }
    MValue gv = gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
    if (!m_is_fn(gv)) return NULL;
    FnProp* p = fnprops_find(m_as_fn(gv));
    MValue* prot = p && p->props
        ? m_object_find(p->props, m_ptr_value(m_key_ascii("prototype")))
        : NULL;
    return prot && m_is_obj(*prot) ? m_as_obj(*prot) : NULL;
}

static MValue native_object_is_prototype_of(VM* vm, MValue thisv,
                                            MValue* args, uint32_t argc) {
    /**/
    (void)vm;
    MValue v = argc == 0 ? M_UNDEFINED : args[0];
    /* spec 19.1.3.7 step 1: Type(V) is not Object, return false —
     * before the this value coerces (null this with a primitive V is
     * false, not a throw) */
    if (!m_is_obj(v) && !m_is_fn(v) && !m_is_arr(v) && !m_is_set(v) &&
        !m_is_map(v) && !m_is_promise(v) && !m_is_arraybuffer(v) &&
        !m_is_dataview(v) && !m_is_typedarray(v) && !m_is_buffer(v) &&
        !m_is_date(v) && !m_is_hash(v) && !m_is_cipher(v))
        return M_FALSE;
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    MValue cur = m_next_proto_value(vm, v);
    if (!m_is_obj(thisv) && !m_is_fn(thisv)) return M_FALSE;
    for (int depth = 0; depth < 64 && cur != M_NULL &&
                        cur != M_UNDEFINED; depth++) {
        int same = 0;
        if (m_is_obj(cur) && m_is_obj(thisv))
            same = m_as_obj(cur) == m_as_obj(thisv);
        else if (m_is_fn(cur) && m_is_fn(thisv))
            same = m_as_fn(cur) == m_as_fn(thisv);
        if (same) return M_TRUE;
        cur = m_next_proto_value(vm, cur);
    }
    return M_FALSE;
}

/* — the toJSON consult (spec: SerializeJSONProperty consults a callable
 * toJSON on every serialized value, with the member key as the argument
 * and the value itself as `this`; toJSON's exceptions propagate). mikro
 * values split into bundles:
 * (a) m_is_obj carriers — own props first (spec says own toJSON wins),
 * then the proto chain;
 * (b) values with a kind-proto singleton (arrays, Sets, Maps, Promises,
 * Dates, functions) — mikro refuses own foreign-named writes on
 * those kinds, so the chain walk from the kind proto is complete;
 * (c) the byte-view kinds, Buffers and ArrayBuffers — resolved through
 * their ctor globals' .prototype (the shared segment mints the
 * same shape for the nine typed-array kinds).
 * A non-callable toJSON is ignored (node-true); an absent toJSON returns 0. */
/* the spec Get(v, "toJSON") chain walk (spec 7.3.2 OrdinaryGet):
 * MObject links (plain objects and the intrinsic prototype objects)
 * and MFn links (the fn stratum — %Function.prototype% chains to
 * %Object.prototype%). Accessors on the chain fire per ordinary Get;
 * a non-callable toJSON is ignored (node-true); an absent toJSON
 * returns 0. never the fn's own `.prototype` object — that is the
 * instance mint, not the fn's [[Prototype]] (a raw p->proto walk
 * would invoke Date.prototype.toJSON on the Date constructor itself). */
static int tojson_chain_get(VM* vm, MValue recv, MValue start,
                            MValue key, MValue* out) {
    MValue tojsonKey = m_ptr_value(m_key_ascii("toJSON"));
    MValue cur = start;
    for (uint32_t depth = 0; depth < 64 && cur != M_NULL &&
         cur != M_UNDEFINED; depth++) {
        if (m_is_obj(cur)) {
            for (MObject* p = m_as_obj(cur); p; p = p->proto) {
                MAccessor* acc = m_object_find_accessor(p, tojsonKey);
                if (acc) {
                    if (acc->get == M_UNDEFINED) return 0;
                    MValue g = m_call_value(vm, acc->get, recv, NULL, 0);
                    if (!m_is_fn(g)) return 0;
                    *out = m_call_value(vm, g, recv, &key, 1);
                    return 1;
                }
                MValue* slot = m_object_find(p, tojsonKey);
                if (slot) {
                    if (!m_is_fn(*slot)) return 0;
                    *out = m_call_value(vm, *slot, recv, &key, 1);
                    return 1;
                }
            }
            return 0; /* plain-object chain ended (null proto) */
        }
        if (m_is_fn(cur)) {
            FnProp* q = fnprops_find(m_as_fn(cur));
            if (q && q->props) {
                MAccessor* acc = m_object_find_accessor(q->props, tojsonKey);
                if (acc) {
                    if (acc->get == M_UNDEFINED) return 0;
                    MValue g = m_call_value(vm, acc->get, recv, NULL, 0);
                    if (!m_is_fn(g)) return 0;
                    *out = m_call_value(vm, g, recv, &key, 1);
                    return 1;
                }
                MValue* slot = m_object_find(q->props, tojsonKey);
                if (slot) {
                    if (!m_is_fn(*slot)) return 0;
                    *out = m_call_value(vm, *slot, recv, &key, 1);
                    return 1;
                }
            }
            /* fn stratum link — spec GetPrototypeOf */
            cur = m_next_proto_value(vm, cur);
            continue;
        }
        return 0;
    }
    return 0;
}

int m_to_json_consult(VM* vm, MValue v, MValue key, MValue* out) {
    MValue tojsonKey = m_ptr_value(m_key_ascii("toJSON"));
    if (m_is_arr(v)) {
        /* the named layer carries a user's own toJSON —
         * spec Get: a getter fires, a non-callable result is ignored
         * (node-true), abrupts propagate */
        MArray* a = m_as_arr(v);
        if (a->named) {
            MAccessor* acc = m_object_find_accessor(a->named, tojsonKey);
            if (acc) {
                MValue g = acc->get == M_UNDEFINED ? M_UNDEFINED
                              : m_call_value(vm, acc->get, v, NULL, 0);
                if (!m_is_fn(g)) return 0;
                *out = m_call_value(vm, g, v, &key, 1);
                return 1;
            }
            MValue* slot = m_object_find(a->named, tojsonKey);
            if (slot) {
                if (!m_is_fn(*slot)) return 0;
                *out = m_call_value(vm, *slot, v, &key, 1);
                return 1;
            }
        }
    }
    if (m_is_fn(v)) {
        /* functions may carry own toJSON on their fnprops side object */
        FnProp* fp = fnprops_find(m_as_fn(v));
        MValue* slot = fp && fp->props ? m_object_find(fp->props, tojsonKey)
                                       : NULL;
        if (slot) {
            if (!m_is_fn(*slot)) return 0;
            *out = m_call_value(vm, *slot, v, &key, 1);
            return 1;
        }
    }
    {
        MValue start = m_is_obj(v) ? v : m_next_proto_value(vm, v);
        return tojson_chain_get(vm, v, start, key, out);
    }
}

static MValue native_object_define_property(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 3)
        m_throw_named(vm, "TypeError",
                      "Object.defineProperty requires (target, key, "
                      "descriptor)");
    if (!m_is_obj(args[2]) && !m_is_fn(args[2]) && !m_is_arr(args[2]))
        m_throw_named(vm, "TypeError",
                      "Property description must be an object: %s",
                      m_str_utf8dup(m_value_string(args[2])));
    /* the carrier named layer on promise faces : ordinary
     * [[DefineOwnProperty]] on the named records — the same
     * ValidateAndApply machinery the object path runs, minus the
     * chain (define never walks it) */
    if (m_is_promise(args[0]) || m_is_typedarray(args[0]) ||
        m_is_dataview(args[0]) || m_is_arraybuffer(args[0])) {
        /* (views/carriers): ordinary [[DefineOwnProperty]] on
         * the named store — canonical-numeric keys on a TypedArray
         * ride the index law (write-through / accessor re-define
         * refused), every other key lands on the named records */
        MValue nk = m_key_to_string(vm, args[1]);
        if (m_is_typedarray(args[0]) && !m_is_sym(nk)) {
            double n;
            MTypedArray* t = m_as_typedarray(args[0]);
            if (m_is_canonical_numeric(nk, &n)) {
                /* the integer-indexed exotic [[DefineOwnProperty]]
                 * (spec 10.4.5.5, node probed): canonical numerics
                 * never mint named records — in-bounds indices write
                 * through the buffer, everything else is "Invalid
                 * typed array index"; attributes are immutable */
                double ixd = trunc(n);
                int valid = (n == ixd && !signbit(n)
                             && ixd < (double)t->length);
                if (!valid)
                    m_throw_named(vm, "TypeError",
                                  "Invalid typed array index");
                uint32_t ix = (uint32_t)ixd;
                int hasGet = DESC_HAS(args[2], "get"),
                    hasSet = DESC_HAS(args[2], "set");
                if (hasGet || hasSet)
                    m_throw_named(vm, "TypeError",
                                  "Cannot redefine property: %s",
                                  m_str_utf8dup(m_as_string(nk)));
                /* node: exotic index descriptors are fixed
                 * {writable:true, enumerable:true, configurable:true} —
                 * any Desc demanding a different fixed attribute throws
                 * (sec-integer-indexed-exotic-objects-defineownproperty
                 * steps iii/v/vi, the key-is-numericindex-desc-* rows) */
                int hasE = DESC_HAS(args[2], "enumerable"),
                    hasW = DESC_HAS(args[2], "writable"),
                    hasC = DESC_HAS(args[2], "configurable");
                if ((hasE && !desc_flag(vm, args[2], "enumerable")) ||
                    (hasW && !desc_flag(vm, args[2], "writable")) ||
                    (hasC && !desc_flag(vm, args[2], "configurable")))
                    m_throw_named(vm, "TypeError",
                                  "Cannot redefine property: %s",
                                  m_str_utf8dup(m_as_string(nk)));
                if (DESC_HAS(args[2], "value")) /* attributes can't
                    change on exotic indices — the value writes through */
                    m_ta_put(t, ix, m_to_number_value(vm,
                        m_vm_get_prop(vm, args[2], "value")));
                return args[0];
            }
        }
        MObject* named = carrier_store(vm, args[0], 1);
        if (!named)
            m_throw_named(vm, "TypeError",
                          "Object.defineProperty called on non-object");
        m_object_define_property(vm, named, nk,
                                 m_is_sym(nk)
                                     ? m_str_utf8dup(m_string_ascii("<Symbol>"))
                                     : m_str_utf8dup(m_as_string(nk)),
                                 args[2], 0);
        return args[0];
    }
    if (m_is_arr(args[0])) {
        /* the pinned strict truths: index
         * descriptors are real (attrs live in a lazy per-index map,
         * values in the items); length is a non-configurable data prop
         * with live writable semantics */
        MArray* a = m_as_arr(args[0]);
        MValue dkey = m_key_to_string(vm, args[1]);
        MString* shownk = m_is_sym(dkey)
            ? m_string_ascii("\x01~symbol-key")
            : m_as_string(dkey);
        if (m_string_eq_ascii(shownk, "length")) {
            MValue d = args[2];
            int hasG0 = DESC_HAS(d, "get"), hasS0 = DESC_HAS(d, "set");
            int hasV0 = DESC_HAS(d, "value"), hasW0 = DESC_HAS(d, "writable");
            int hasE0 = DESC_HAS(d, "enumerable");
            if ((hasG0 || hasS0) && (hasV0 || hasW0))
                m_throw_named(vm, "TypeError",
                              "Invalid property descriptor. Cannot both "
                              "specify accessors and a value or writable "
                              "attribute, #<Object>");
            if (hasG0 || hasS0)
                m_throw_named(vm, "TypeError",
                              "Cannot redefine property: length");
            /* spec 10.4.2.1 [[DefineOwnProperty]] order: the value is
             * converted and range-checked first (ToNumber throws on
             * symbols; NaN/negative/>=2^32 -> RangeError) — node-pinned
             * ahead of the enumerable/configurable/writability TypeErrors */
            double dvl = 0;
            uint32_t newLen = 0;
            if (hasV0) {
                dvl = m_to_number_value(vm, desc_get(vm, d, "value"));
                if (isnan(dvl) || dvl < 0 || dvl >= 4294967296.0 ||
                    dvl != (double)(uint32_t)dvl)
                    m_throw_named(vm, "RangeError", "Invalid array length");
                newLen = (uint32_t)dvl;
            }
            if (m_truthy(desc_get(vm, d, "enumerable")))
                m_throw_named(vm, "TypeError",
                              "Cannot redefine property: length");
            if (m_truthy(desc_get(vm, d, "configurable")))
                m_throw_named(vm, "TypeError",
                              "Cannot redefine property: length");
            /* a present enumerable:false is legal (matches the current
             * bit); any truthy enumerable/configurable was refused above */
            (void)hasE0;
            /* the frozen-length check reads the pre-amend state —
             * the descriptor's own writable bit must not lock the
             * value phase on a not-yet-frozen length */
            int preLenRO = a->lenRO;
            /* spec 10.4.2.1 [[DefineOwnProperty]]: the descriptor's
             * writable bit applies before the value/delete phase —
             * a failing shrink still leaves length non-writable
             * (node probe: writable:false lands even when the
             * non-configurable-element check throws) */
            if (hasW0) {
                if (m_truthy(desc_get(vm, d, "writable"))) {
                    if (a->lenRO)
                        m_throw_named(vm, "TypeError",
                                      "Cannot redefine property: length");
                } else {
                    a->lenRO = 1;
                }
            }
            if (hasV0) {
                if (newLen == a->len)
                    /* spec 10.4.2.1 step 3.f.i: a SameValue rewrite is
                     * permitted even on a read-only length */;
                else if (preLenRO) /* node: a frozen length takes no value
                                amend — probe-pinned */
                    m_throw_named(vm, "TypeError",
                                  "Cannot redefine property: length");
                else if (newLen < a->len) {
                    /* spec 10.4.5.1.1 [[DefineOwnProperty]]: shrinking
                     * past a non-configurable own element throws and
                     * leaves the length alone — all-or-nothing slice vs
                     * spec's partial shrink (flagged) */
                    for (uint32_t ix = a->len; ix-- > newLen;) {
                        /* an accessor-without-value at a hole is a
                         * real own element (DeletePropertyOrThrow) */
                        int isAccIx = 0;
                        uint8_t at = arr_index_attrs(a, ix);
                        if (a->idxAttrs) {
                            char ib[16];
                            arr_index_count(ib, sizeof ib, ix);
                            MValue kv = m_ptr_value(m_string_ascii(ib));
                            int present =
                                m_object_find(a->idxAttrs, kv) ||
                                m_object_find_accessor(a->idxAttrs, kv);
                            if (present && !(at & MP_CONFIGURABLE)) {
                                /* spec 10.4.5.1.1 step 3.l.i: length is
                                 * set to the blocking index + 1 before
                                 * the TypeError — the partial shrink is
                                 * observable */
                                m_array_resize(a, ix + 1);
                                m_throw_named(vm, "TypeError",
                                              "Cannot delete property "
                                              "'%s' of #<Array>", ib);
                            }
                        }
                        (void)isAccIx;
                    }
                }
                m_array_resize(a, newLen); /* truncate or holes-grow */
            }
            return args[0];
        }
        uint32_t ix;
        if (m_key_to_index(m_ptr_value(shownk), &ix)) {
            if (ix >= a->len && a->lenRO)
                /* spec 10.4.5.1.1 [[DefineOwnProperty]]: length is
                 * read-only, so an index at/past it can never be
                 * added */
                m_throw_named(vm, "TypeError",
                              "Cannot define property %u, object is not "
                              "extensible", ix);
            if (a->noExtend && (!m_array_has(a, ix) || ix >= a->len))
                m_throw_named(vm, "TypeError",
                              "Cannot define property %u, object is not "
                              "extensible", ix);
            if (!a->idxAttrs) a->idxAttrs = m_object_new();
            MValue kv = m_ptr_value(shownk);
            char* kt = m_str_utf8dup(shownk);
            /* a dense element with no record is a W|E|C data descriptor
             * (the lazy tier's documented default) — seed it so the
             * spec's attr inheritance (absent E/C keep current) works */
            if (ix < a->len && a->items[ix] != M_HOLE) {
                int isAcc0 = 0;
                uint8_t cur0 = a->idxAttrs
                    ? m_object_own_attrs(a->idxAttrs, kv, &isAcc0) : 0;
                (void)cur0;
                if (!m_object_find(a->idxAttrs, kv) &&
                    !m_object_find_accessor(a->idxAttrs, kv)) {
                    MObject* seed = data_descriptor(
                        a->items[ix],
                        MP_WRITABLE | MP_ENUMERABLE | MP_CONFIGURABLE);
                    m_object_define_property(vm, a->idxAttrs, kv, kt,
                                              m_obj_value(seed), 0);
                }
            }
            /* the attribute map holds the mirror record; the
             * ValidateAndApply rules run on it unchanged */
            m_object_define_property(vm, a->idxAttrs, kv, kt,
                                     args[2], 0);
            /* index defineProperty may extend (holes) while length
             * stays writable — any define kind (accessor too): the
             * spec's array [[DefineOwnProperty]] sets length to
             * index+1 regardless of descriptor kind */
            if (ix >= a->len && !a->lenRO) {
                if (ix < ARRAY_MAX_LEN)
                    m_array_resize(a, ix + 1);
            }
            MValue* mirror = m_object_find(a->idxAttrs, kv);
            if (mirror && ix < a->len) {
                /* data define: items carry the authoritative value;
                 * an accessor define leaves items' slot alone (reads
                 * route the accessor first) */
                if (!m_object_find_accessor(a->idxAttrs, kv))
                    a->items[ix] = *mirror;
            }
            return args[0];
        }
        /* the named layer : ordinary
         * [[DefineOwnProperty]] on the named records — the same
         * ValidateAndApply machinery the object path runs, minus the
         * chain (define never walks it) */
        {
            MValue nk = m_key_to_string(vm, args[1]);
            MObject* named = m_array_named_store(vm, a, 1);
            m_object_define_property(vm, named, nk,
                                     m_is_sym(nk)
                                         ? m_str_utf8dup(
                                               m_string_ascii("<Symbol>"))
                                         : m_str_utf8dup(m_as_string(nk)),
                                     args[2], 0);
            return args[0];
        }
    }
    if (!m_is_obj(args[0]) && !m_is_fn(args[0]))
        m_throw_named(vm, "TypeError",
                      "Object.defineProperty called on non-object");
    MObject* target = m_is_obj(args[0]) ? m_as_obj(args[0]) : NULL;
    if (!target) { /* the fn staticsProps tier stays flat: only plain
     * objects carry the real descriptor state (documented; the census
     * family is small) */
        FnProp* p = fnprops_find(m_as_fn(args[0]));
        if (!p || !p->props) {
            p = m_fnprops_attach(vm, m_as_fn(args[0]));
            if (p && !p->props) p->props = m_object_new();
        }
        if (p && p->props) target = p->props;
    }
    if (!target)
        m_throw_named(vm, "TypeError",
                      "function property descriptors could not be "
                      "allocated (profile bound)");
    MValue keyV = m_key_to_string(vm, args[1]);
    if (m_is_fn(args[0]) && !m_is_sym(keyV)) {
        /* spec: the closure-creation own records (length/name, both
         * {w:false,e:false,c:true}) exist — a DefineOwnProperty that
         * reconfigures one merges onto it (spec 10.1.11.3 / ValidateAndApply
         * step 6), keeping the intrinsic value when the descriptor omits
         * it. Seed the backing record so the ordinary merge does the work. */
        MString* ks = m_as_string(keyV);
        if ((m_string_eq_ascii(ks, "length") || m_string_eq_ascii(ks, "name")) &&
            !m_object_find(target, keyV) && !m_object_find_accessor(target, keyV)) {
            MValue seed = M_UNDEFINED;
            if (m_string_eq_ascii(ks, "length")) {
                double d = m_fn_length_value(vm, m_as_fn(args[0]));
                if (d >= 0) seed = m_number_value(d);
            } else {
                const char* res = m_fn_name(m_as_fn(args[0]));
                seed = m_ptr_value(m_string_new(res, (uint32_t)strlen(res)));
            }
            if (seed != M_UNDEFINED) {
                m_object_set(target, keyV, seed);
                m_object_set_attrs(target, keyV, MP_CONFIGURABLE);
            }
        }
    }
    char* kt = m_is_sym(keyV)
        ? m_str_utf8dup(m_string_ascii("<Symbol>"))
        : m_str_utf8dup(m_as_string(keyV));
    m_object_define_property(vm, target, keyV, kt, args[2],
                             m_is_fn(args[0]) ? 1 : 0);
    return args[0];
}

/* — the EnumerableOwnProperties gather (spec ObjectCreate /
 * CreateDataProperties): every own enumerable string key of any
 * object-like carrier — objects, fn side-objects, arrays (index lane
 * then the named layer). Callers size via enum_keys_cap. */
static uint32_t enum_keys_cap(MValue mapV) {
    if (m_is_arr(mapV)) {
        MArray* ma = m_as_arr(mapV);
        uint32_t cap = ma->len;
        if (ma->named) cap += ma->named->count + ma->named->accCount;
        return cap;
    }
    MObject* defs = m_is_obj(mapV) ? m_as_obj(mapV)
        : (m_is_fn(mapV) && fnprops_find(m_as_fn(mapV))
               ? fnprops_find(m_as_fn(mapV))->props : NULL);
    return defs ? defs->count + defs->accCount : 0;
}
static uint32_t collect_enum_keys(MValue mapV, MValue* keys) {
    uint32_t nkeys = 0;
    if (m_is_arr(mapV)) {
        MArray* ma = m_as_arr(mapV);
        for (uint32_t i = 0; i < ma->len; i++) {
            if (ma->items[i] == M_HOLE) continue;
            if (!m_array_index_enumerable(ma, i)) continue;
            keys[nkeys++] =
                m_ptr_value(m_number_string((double)i));
        }
        if (ma->named) {
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(ma->named, &ec, &it))
                if (!key_is_internal(it.key) &&
                    m_prop_enumerable(ma->named, it.key))
                    keys[nkeys++] = it.key;
        }
        return nkeys;
    }
    MObject* defs = m_is_obj(mapV) ? m_as_obj(mapV)
        : (m_is_fn(mapV) && fnprops_find(m_as_fn(mapV))
               ? fnprops_find(m_as_fn(mapV))->props : NULL);
    if (defs) {
        MEnumCursor ec = {0};
        MEnumItem it;
        while (m_enum_next(defs, &ec, &it))
            if (!key_is_internal(it.key) &&
                m_prop_enumerable(defs, it.key))
                keys[nkeys++] = it.key;
    }
    return nkeys;
}
static int desc_obj_ok(MValue descObj) {
    return m_is_obj(descObj) || m_is_fn(descObj) || m_is_arr(descObj);
}
static MValue native_object_create(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Object.create requires a prototype value");
    MValue proto = args[0];
    if (proto != M_NULL && !m_is_obj(proto))
        m_throw_named(vm, "TypeError",
                      "Object.create: prototype must be an object or null");
    MObject* o = m_object_new();
    o->proto = proto == M_NULL ? NULL : m_as_obj(proto);
    o->nullProto = proto == M_NULL ? 1 : 0; /*   — a true null-proto record */
    if (argc >= 2 && args[1] == M_NULL)
        /* spec ObjectCreate step 3 + ObjectDefineProperties step 2:
         * ToObject(null) rejects */
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    if (argc >= 2 && m_is_string(args[1]) && m_as_string(args[1])->len > 0)
        /* ToObject(string): own enumerable indices '0'..'len-1' whose
         * Get yields a primitive — the descriptor check rejects the
         * first one (node-true shape: "must be an object: a") */
        m_throw_named(vm, "TypeError",
                      "Property description must be an object: %s",
                      m_str_utf8dup(
                          m_string_units(m_as_string(args[1])->units, 1)));
    if (argc >= 2 && (m_is_obj(args[1]) || m_is_fn(args[1]) ||
                      m_is_arr(args[1]))) {
        /* spec ObjectCreate(prop, descriptors): let descriptors be
         * EnumerableOwnProperties(Properties) — gather every own
         * enumerable key first, then descObj = Get(props, key) and
         * define onto the fresh object, in order; accessors on the
         * map are invoked with this = the map. Functions are objects
         * per IsObject — a fn map's own enumerable keys are the fn
         * side-object's entries; arrays carry their own (indices,
         * then the named layer) */
        MValue mapV = args[1];
        uint32_t cap = enum_keys_cap(mapV);
        MValue* keys = (MValue*)malloc(sizeof(MValue) * (cap ? cap : 1));
        if (!keys) m_fatal("out of memory");
        uint32_t nkeys = collect_enum_keys(mapV, keys);
        for (uint32_t i = 0; i < nkeys; i++) {
            MValue key = keys[i];
            MValue descObj = get_prop_key(vm, mapV, key);
            if (!desc_obj_ok(descObj)) {
                free(keys);
                m_throw_named(vm, "TypeError",
                              "Property description must be an object: %s",
                              m_str_utf8dup(m_value_string(descObj)));
            }
            MValue fake[3] = { m_obj_value(o), key, descObj };
            native_object_define_property(vm, M_UNDEFINED, fake, 3);
        }
        free(keys);
    }
    return m_obj_value(o);
}

static MValue native_object_define_properties(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    /* spec 19.1.3.7 Object.defineProperties (O, Properties ):
     * Let O be ? ToObject(O). — arrays and functions are objects for
     * this purpose (spec boxes primitives with valueOf/toString —
     * the wrapper boxing; refused until then, same law as defineProperty). */
    if (argc < 2)
        m_throw_named(vm, "TypeError",
                      "Object.defineProperties requires an object and a "
                      "property map");
    MValue targV = args[0];
    if (!m_is_obj(targV) && !m_is_arr(targV) && !m_is_fn(targV) &&
        !m_is_typedarray(targV))
        m_throw_named(vm, "TypeError",
                      "Object.defineProperties requires an object and a "
                      "property map");
    MValue mapV = args[1];
    if (!m_is_obj(mapV) && !m_is_fn(mapV) && !m_is_arr(mapV)) {
        if (mapV == M_NULL || mapV == M_UNDEFINED)
            /* spec 20.1.2.3 step 1 + ObjectDefineProperties step 2:
             * ToObject(Properties) rejects null/undefined */
            m_throw_named(vm, "TypeError",
                          "Cannot convert undefined or null to object");
        if (m_is_string(mapV)) {
            if (m_as_string(mapV)->len > 0) {
                /* ToObject(string): own indices with primitive desc
                 * values — the first one rejects (node-true shape) */
                char cb[8];
                cb[0] = (char)m_as_string(mapV)->units[0];
                cb[1] = '\0';
                m_throw_named(vm, "TypeError",
                              "Property description must be an object: %s",
                              cb);
            }
            return targV; /* empty string: no own keys */
        }
        return targV; /* numbers/bools/symbols: no own keys */
    }
    /* spec: let keys be the props' own enumerable keys in order
     * (indices, strings, then symbols) — internal '\x01' keys skip;
     * Get-then-define, in order (a map defining its own shape
     * mid-loop stays irrelevant). Node pins: non-enumerable own keys
     * of the map are not defined (es5id describeProperties tests). */
    uint32_t cap = enum_keys_cap(mapV);
    MValue* keys = (MValue*)malloc(sizeof(MValue) * (cap ? cap : 1));
    if (!keys) m_fatal("out of memory");
    uint32_t nkeys = collect_enum_keys(mapV, keys);
    /* spec: the full key list is gathered, then each descObj =
     * Get(props, nextKey) is defined, in order — a descriptor map
     * defining its own shape mid-loop stays irrelevant; accessors on
     * the map are invoked with this = the map. */
    for (uint32_t i = 0; i < nkeys; i++) {
        MValue key = keys[i];
        MValue descObj = get_prop_key(vm, mapV, key);
        if (!desc_obj_ok(descObj)) {
            free(keys);
            m_throw_named(vm, "TypeError",
                          "Property description must be an object: %s",
                          m_str_utf8dup(m_value_string(descObj)));
        }
        MValue fake[3] = { targV, key, descObj };
        native_object_define_property(vm, M_UNDEFINED, fake, 3);
    }
    free(keys);
    return targV;
}

static MValue native_object_property_is_enumerable(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (argc < 1)
        m_throw_named(vm, "TypeError",
                      "Object.prototype.propertyIsEnumerable requires a "
                      "key");
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    /* spec: ToPropertyKey runs before ToObject (the ToPropertyKey
     * protocol throws for null/undefined-ish primitives — a wrapper
     * whose toString returns a symbol resolves to that symbol) */
    MValue key0 = m_key_to_string(vm, args[0]);
    /* symbol keys: the ordinary own-prop path (spec enumerable own) */
    if (m_is_sym(key0)) {
        FnProp* fp = NULL;
        MObject* o = m_is_obj(thisv) ? m_as_obj(thisv) : NULL;
        if (!o && m_is_fn(thisv)) {
            FnProp* p = fnprops_find(m_as_fn(thisv));
            if (p && p->props) o = p->props;
        }
        if (!o && m_is_promise(thisv))
            o = m_as_promise(thisv)->named; /* the carrier */
        (void)fp;
        if (!o) return M_FALSE; /* arrays/primitives: no own symbol faces */
        if (!m_object_find(o, key0) && !m_object_find_accessor(o, key0))
            return M_FALSE;
        return m_prop_enumerable(o, key0) ? M_TRUE : M_FALSE;
    }
    if (m_is_arr(thisv)) {
        MArray* a = m_as_arr(thisv);
        MString* k = m_is_string(key0) ? m_as_string(key0)
                                       : m_value_string(key0);
        if (okey_is(k, "length")) return M_FALSE;
        uint32_t idx;
        if (m_key_to_index(m_ptr_value(k), &idx) && idx < a->len) {
            if (a->items[idx] != M_HOLE) {
                uint8_t at = arr_index_attrs(a, idx); /* default W|E|C */
                return (at & MP_ENUMERABLE) ? M_TRUE : M_FALSE;
            }
            if (a->idxAttrs) {
                char ib[16];
                int n = snprintf(ib, sizeof ib, "%u", idx);
                MValue ikv = m_ptr_value(m_string_new(ib, (uint32_t)n));
                if (m_object_find(a->idxAttrs, ikv) ||
                    m_object_find_accessor(a->idxAttrs, ikv)) {
                    int isAcc;
                    uint8_t at = m_object_own_attrs(a->idxAttrs, ikv, &isAcc);
                    return (at & MP_ENUMERABLE) ? M_TRUE : M_FALSE;
                }
            }
            return M_FALSE;
        }
        if (a->named) {
            MValue nk = m_ptr_value(k);
            if (m_object_find(a->named, nk) ||
                m_object_find_accessor(a->named, nk)) {
                int isAcc;
                uint8_t at = m_object_own_attrs(a->named, nk, &isAcc);
                return (at & MP_ENUMERABLE) ? M_TRUE : M_FALSE;
            }
        }
        return M_FALSE;
    }
    if (m_is_promise(thisv)) {
        MPromise* p = m_as_promise(thisv);
        MValue nk = m_ptr_value(m_value_string(key0));
        if (p->named && (m_object_find(p->named, nk) ||
                         m_object_find_accessor(p->named, nk))) {
            int isAcc;
            uint8_t at = m_object_own_attrs(p->named, nk, &isAcc);
            return (at & MP_ENUMERABLE) ? M_TRUE : M_FALSE;
        }
        return M_FALSE;
    }
    if (m_is_fn(thisv)) {
        /* fn receivers: the props side-table is the own face (class
         * statics/fields); the virtual owns (length/name/prototype)
         * are non-enumerable */
        FnProp* p = fnprops_find(m_as_fn(thisv));
        if (p && p->props) {
            MValue key2 = m_ptr_value(m_value_string(key0));
            if (!m_object_find(p->props, key2) &&
                !m_object_find_accessor(p->props, key2))
                return M_FALSE;
            return m_prop_enumerable(p->props, key2) ? M_TRUE : M_FALSE;
        }
        return M_FALSE;
    }
    if (!m_is_obj(thisv)) return M_FALSE; /* primitives box empty */
    {
        MString* sw = string_wrapper_str(thisv);
        if (sw) {
            MString* k2 = m_is_string(key0) ? m_as_string(key0)
                                               : m_value_string(key0);
            uint32_t ix;
            if (m_string_eq_ascii(k2, "length")) return M_FALSE;
            if (m_key_to_index(m_ptr_value(k2), &ix) && ix < sw->len)
                return M_TRUE;
        }
    }
    MObject* o = m_as_obj(thisv);
    MValue key = m_ptr_value(m_value_string(key0));
    if (!m_object_find(o, key) && !m_object_find_accessor(o, key))
        return M_FALSE; /* absent is neither enumerable nor anything */
    return m_prop_enumerable(o, key) ? M_TRUE : M_FALSE;
}

/* the flat-model prototype trio: toString (the same value-stringifier
 * the + operator uses — arrays join, objects "[object Object]") and
 * valueOf (identity, per spec for the reference kinds). Function source
 * strings are not in the profile: fns stringify as their inspect form. */
/* the spec Get(O, @@toStringTag) full algorithm with accessor
 * invocation (the VM-aware twin of value.c's chain_bracket_tag): nearest
 * binding on the chain wins; a string tag names the bracket form; a
 * non-string tag — or a getter whose result is not a string — is
 * terminal and yields the builtin tag (the walk never falls through to
 * the next link). A throwing getter propagates, per spec */
/* one level of the @@toStringTag walk: the plain-record carrier (own
 * records of an object/array-named/fn-side object, or any chain link).
 * 1 when a binding was found (*out null = the non-string terminal —
 * builtin tag); 0 when the level is silent. */
static int tag_from_level(VM* vm, MObject* p, MValue receiver, MString** out) {
    MValue nearest = M_UNDEFINED;
    MAccessor* nearestAcc = NULL;
    int have = 0, i;
    for (i = 0; i < (int)p->count; i++) {
        MValue k = p->props[i].key;
        if (!m_is_sym(k)) continue;
        MSymbol* sy = m_as_sym(k);
        if (sy->desc && strcmp(sy->desc, "Symbol.toStringTag") == 0) {
            nearest = k; have = 1; break;
        }
    }
    for (i = 0; i < (int)p->accCount && !have; i++) {
        MValue k = p->accs[i].key;
        if (!m_is_sym(k)) continue;
        MSymbol* sy = m_as_sym(k);
        if (sy->desc && strcmp(sy->desc, "Symbol.toStringTag") == 0) {
            nearest = k; nearestAcc = &p->accs[i]; have = 1; break;
        }
    }
    if (!have) { *out = NULL; return 0; }
    MValue val = M_UNDEFINED;
    if (nearestAcc) {
        val = nearestAcc->get == M_UNDEFINED
                  ? M_UNDEFINED
                  : m_call_value(vm, nearestAcc->get, receiver, NULL, 0);
    } else {
        MValue* slot = m_object_find(p, nearest);
        val = slot ? *slot : M_UNDEFINED;
    }
    if (!m_is_string(val)) { *out = NULL; return 1; /* terminal */ }
    MString* sv = m_as_string(val);
    char* tag = m_str_utf8dup(sv);
    size_t n = 9 + strlen(tag);
    char* buf = malloc(n + 1);
    if (!buf) m_fatal("out of memory");
    snprintf(buf, n + 1, "[object %s]", tag);
    MString* outS = m_string_new(buf, (uint32_t)n);
    free(buf);
    free(tag);
    *out = outS;
    return 1;
}
static MString* tag_of_vm(VM* vm, MValue v) {
    /* own layers first (spec Get walks O itself before the chain): an
     * array's named layer, a fn's side-object hold own symbol records */
    if (m_is_arr(v)) {
        MArray* a = m_as_arr(v);
        MString* t = NULL;
        if (a->named && tag_from_level(vm, a->named, v, &t)) return t;
    } else if (m_is_fn(v)) {
        FnProp* p = fnprops_find(m_as_fn(v));
        MString* t = NULL;
        if (p && p->props && tag_from_level(vm, p->props, v, &t)) return t;
    }
    /* the flat container faces carry no [[Prototype]] link of their own —
     * the spec chain opens on the kind prototype singleton (the carrier
     * holds only its internal data; no own props exist there) */
    MObject* start = m_is_obj(v) ? m_as_obj(v) : kind_proto_singleton(vm, v);
    for (MObject* p = start; p; p = p->proto) {
        MString* t = NULL;
        if (tag_from_level(vm, p, v, &t)) return t;
    }
    return NULL; /* no binding anywhere — builtin */
}

static MValue native_flat_to_string(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    /** Object.prototype.toString is the tag
     * bracket row of the spec — the flat kinds name themselves
     * ([object String]/[object Undefined]…), arrays [object Array],
     * functions [object Function], errors [object Error] spec-wide
     * (a SyntaxError face still tags Error); tag-carrying carriers
     * keep their @@toStringTag consult through m_value_string */
    (void)args; (void)argc;
    if (thisv == M_UNDEFINED)
        return m_ptr_value(m_string_new("[object Undefined]", 18));
    if (thisv == M_NULL)
        return m_ptr_value(m_string_new("[object Null]", 13));
    /* ToObject(O) — a primitive receiver mints its wrapper for
     * the chain consult, so a user tag planted on the kind prototype is
     * honored and an absent/deleted one falls back to the builtin row
     * (undefined/null answer their own rows per spec steps 1-2 before
     * ToObject; node-true: the builtin rows exist for String, Number and
     * Boolean — a Symbol has none and falls back to [object Object]) */
    if (m_is_string(thisv) || m_is_number(thisv) || m_is_sym(thisv) ||
        thisv == M_TRUE || thisv == M_FALSE) {
        const char* kn = m_is_string(thisv) ? "String"
                       : m_is_number(thisv) ? "Number"
                       : m_is_sym(thisv) ? "Symbol" : "Boolean";
        MObject* kp = m_vm_kind_proto(vm, kn);
        MValue w = m_mint_wrapper(vm, M_UNDEFINED, thisv, kp);
        MString* t = tag_of_vm(vm, w); /* string binding wins */
        if (t) return m_ptr_value(t);
        const char* builtin = m_is_string(thisv) ? "[object String]"
                            : m_is_number(thisv) ? "[object Number]"
                            : (thisv == M_TRUE || thisv == M_FALSE)
                                  ? "[object Boolean]"
                                  : "[object Object]"; /* symbols have no builtin row */
        return m_ptr_value(m_string_new(builtin, strlen(builtin)));
    }
    /* the VM-aware Get(O, @@toStringTag) — nearest binding
     * wins, accessors invoked; a non-string result is terminal and
     * yields the builtin tail below (wrapper builtins, regex faces,
     * [object Object]) — never the next link up the chain (node-true).
     * User tags outrank every builtin row, so the consult comes first */
    { MString* t = tag_of_vm(vm, thisv);
      if (t) return m_ptr_value(t); }
    if (m_is_fn(thisv)) {
        /* generator function faces tag per node — JS closures only,
         * natives stay plain Function */
        const char* gt = m_vm_genfn_tag(vm, thisv);
        if (gt) return m_ptr_value(m_string_new(gt, strlen(gt)));
        return m_ptr_value(m_string_new("[object Function]", 17));
    }
    if (m_is_obj(thisv) && m_as_obj(thisv)->isArgsCube)
        return m_ptr_value(m_string_new("[object Arguments]", 18));
    if (m_is_arr(thisv))
        return m_ptr_value(m_string_new("[object Array]", 14));
    if (m_is_obj(thisv) && m_as_obj(thisv)->isErrorObject)
        return m_ptr_value(m_string_new("[object Error]", 14));
    /* the byte-view rows: node prints [object Uint8Array] etc. — mikro
     * has no %TypedArray% intrinsic (the out-of-profile row in the deviations
     * index), so the kind name is the builtin tag. A user-set tag on
     * those prototypes already won above (deviation documented) */
    if (m_is_typedarray(thisv)) {
        MTypedArray* t = m_as_typedarray(thisv);
        char buf[40];
        int n = snprintf(buf, sizeof buf, "[object %s]",
                         m_ta_kind_name(t->elemKind));
        return m_ptr_value(m_string_new(buf, (uint32_t)n));
    }
    if (m_is_buffer(thisv))
        return m_ptr_value(m_string_new("[object Buffer]", 15)); /* mik extension (deviations) */
    /* the remaining builtin rows: Date and the crypto faces — the own
     * @@toStringTags (Map/Set/WeakMap/WeakSet/Promise/ArrayBuffer/
     * DataView) do their work in the consult above; a deleted/overridden
     * own tag falls through to [object Object], node-true */
    if (m_is_date(thisv))
        return m_ptr_value(m_string_new("[object Date]", 13));
    if (m_is_hash(thisv) || m_is_cipher(thisv))
        return m_ptr_value(m_string_new("[object Object]", 15));
    return m_ptr_value(m_object_tag_of(thisv));
}

/* Object.prototype.toLocaleString — node: it is toString (no
 * locale-aware formatting in the spec's own default row) */
static MValue native_flat_to_locale_string(VM* vm, MValue thisv,
                                           MValue* args, uint32_t argc) {
    /* spec: ToObject(this) runs first — unlike toString (which tags
     * the Undefined/Null), toLocaleString has no primitive-tag row */
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    return native_flat_to_string(vm, thisv, args, argc);
}

static MValue native_flat_value_of(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    (void)args; (void)argc;
    /* spec 20.1.3.7: ToObject(this value) — undefined/null trace,
     * primitives box (kind wrappers) */
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    if (m_is_obj(thisv) || m_is_fn(thisv) || m_is_arr(thisv) ||
        m_is_set(thisv) || m_is_map(thisv) || m_is_promise(thisv) ||
        m_is_typedarray(thisv) || m_is_buffer(thisv))
        return thisv; /* arrays/promises/fns are ToObject results */
    return m_box_primitive(vm, thisv);
}

static MValue native_object_has_own_property(VM* vm, MValue thisv,
                                            MValue* args, uint32_t argc) {
    if (argc == 0) return M_FALSE;
    /* spec: ToPropertyKey runs before ToObject — the key coercion
     * throws first, the receiver check second */
    MValue key = m_vm_to_primitive(vm, args[0], 2 /* string */);
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    if (m_is_sym(key)) {
        /* identity probe over fn side-objects and own props */
        if (m_is_obj(thisv))
            return (m_object_find(m_as_obj(thisv), key) ||
                    m_object_find_accessor(m_as_obj(thisv), key))
                       ? M_TRUE
                       : M_FALSE;
        if (m_is_fn(thisv)) {
            FnProp* p = fnprops_find(m_as_fn(thisv));
            return p && p->props && live_own_record(p->props, key)
                       ? M_TRUE
                       : M_FALSE;
        }
        if (m_is_promise(thisv)) {
            MPromise* p = m_as_promise(thisv);
            return p->named &&
                       (m_object_find(p->named, key) ||
                        m_object_find_accessor(p->named, key))
                       ? M_TRUE
                       : M_FALSE;
        }
        if (m_is_typedarray(thisv) || m_is_arraybuffer(thisv) ||
            m_is_dataview(thisv)) {
            /* — the named layer carries own symbol records */
            MObject* named = m_is_typedarray(thisv)
                ? m_as_typedarray(thisv)->named
                : m_is_arraybuffer(thisv) ? m_as_arraybuffer(thisv)->named
                                          : m_as_dataview(thisv)->named;
            return named && (m_object_find(named, key) ||
                             m_object_find_accessor(named, key))
                       ? M_TRUE
                       : M_FALSE;
        }
        return M_FALSE; /* arrays/primitives: no own symbol faces */
    }
    MString* k = m_is_string(key) ? m_as_string(key)
                                  : m_as_string(m_vm_to_string(vm, key));
    if (m_is_obj(thisv)) {
        MString* sw = string_wrapper_str(thisv);
        if (sw) {
            uint32_t ix;
            if (m_string_eq_ascii(k, "length")) return M_TRUE;
            if (m_key_to_index(m_ptr_value(k), &ix) && ix < sw->len)
                return M_TRUE;
        }
        return (m_object_find(m_as_obj(thisv), m_ptr_value(k)) ||
                m_object_find_accessor(m_as_obj(thisv), m_ptr_value(k)))
                   ? M_TRUE
                   : M_FALSE;
    }
    if (m_is_typedarray(thisv) || m_is_arraybuffer(thisv) ||
        m_is_dataview(thisv)) {
        /* — own keys: in-bounds indices + the named layer */
        if (m_is_typedarray(thisv)) {
            uint32_t ix;
            if (m_key_to_index(m_ptr_value(k), &ix) &&
                ix < m_as_typedarray(thisv)->length)
                return M_TRUE;
        }
        MObject* named = m_is_typedarray(thisv)
            ? m_as_typedarray(thisv)->named
            : m_is_arraybuffer(thisv) ? m_as_arraybuffer(thisv)->named
                                      : m_as_dataview(thisv)->named;
        return named && (m_object_find(named, m_ptr_value(k)) ||
                         m_object_find_accessor(named, m_ptr_value(k)))
                   ? M_TRUE
                   : M_FALSE;
    }
    if (m_is_promise(thisv)) {
        MPromise* p = m_as_promise(thisv);
        return p->named &&
                   (m_object_find(p->named, m_ptr_value(k)) ||
                    m_object_find_accessor(p->named, m_ptr_value(k)))
                   ? M_TRUE
                   : M_FALSE;
    }
    if (m_is_arr(thisv)) {
        MArray* a = m_as_arr(thisv);
        if (okey_is(k, "length")) return M_TRUE;
        uint32_t idx;
        if (m_key_to_index(m_ptr_value(k), &idx) && idx < a->len) {
            if (a->items[idx] != M_HOLE) return M_TRUE;
            /* an own accessor/descriptor record at the index lives in
             * idxAttrs even when the elements slot is a hole (defineProperty
             * with only accessors, absent non-configurable records) */
            if (a->idxAttrs) {
                char ib[16];
                int n = snprintf(ib, sizeof ib, "%u", idx);
                MValue ikv = m_ptr_value(m_string_new(ib, (uint32_t)n));
                if (m_object_find(a->idxAttrs, ikv) ||
                    m_object_find_accessor(a->idxAttrs, ikv))
                    return M_TRUE;
            }
            return M_FALSE;
        }
        if (a->named) { /* the engine-minted named keys (template objects) */
            MValue nk = m_ptr_value(k);
            if (m_object_find(a->named, nk) ||
                m_object_find_accessor(a->named, nk))
                return M_TRUE;
        }
        return M_FALSE;
    }
    if (m_is_string(thisv)) {
        MString* str = m_as_string(thisv);
        if (okey_is(k, "length")) return M_TRUE;
        uint32_t idx;
        if (m_key_to_index(m_ptr_value(k), &idx) && idx < str->len)
            return M_TRUE;
        return M_FALSE;
    }
    if (m_is_fn(thisv)) {
        if (m_fn_has_own_key(vm, thisv, m_ptr_value(k))) return M_TRUE;
        FnProp* p = fnprops_find(m_as_fn(thisv));
        return p && p->props && live_own_record(p->props, m_ptr_value(k))
                   ? M_TRUE
                   : M_FALSE;
    }
    return M_FALSE; /* other primitives: no own props (no boxes) */
}

static MValue native_object_get_own_property_names(VM* vm, MValue thisv,
                                                   MValue* args,
                                                   uint32_t argc) {
    (void)vm; (void)thisv;
    MArray* r = m_array_new();
    if (argc == 0) return m_arr_value(r);
    MValue o = args[0];
    if (m_is_fn(o)) {
        /* JS closures: the virtual owns (length, name, prototype) plus
         * the spec-ordered statics — synthesized in vm.c where the
         * FnDef/FnProp layouts are visible; natives keep their
         * side-object truth */
        MValue fnNames = m_fn_own_property_names(vm, o);
        if (m_is_arr(fnNames)) return fnNames;
        FnProp* p = fnprops_find(m_as_fn(o));
        if (p && p->props) {
            MValue sub[1] = {m_obj_value(p->props)};
            return native_object_get_own_property_names(vm, thisv, sub, 1);
        }
    } else if (m_is_string(o) ||
               (m_is_obj(o) && string_wrapper_str(o))) {
        /* String exotic own keys (spec [[OwnPropertyKeys]]): the integer
         * lane merges the own uncapped numeric indices, then "length",
         * then the other own string keys in creation order */
        MString* sw = m_is_string(o) ? m_as_string(o) : string_wrapper_str(o);
        MObject* ob = m_is_obj(o) ? m_as_obj(o) : NULL;
        string_exotic_keys(sw, ob, r, 1, 0);
    } else if (m_is_obj(o)) {
        MObject* ob = m_as_obj(o);
        MEnumCursor ec = {0};
        MEnumItem it;
        while (m_enum_next(ob, &ec, &it)) /* accessors are names too */
            if (m_is_string(it.key) && !key_is_internal(it.key) &&
                !slot_is_fn_proto_wire(ob, it.key))
                m_array_set(r, r->len, it.key);
    } else if (m_is_promise(o)) {
        MPromise* p = m_as_promise(o);
        if (p->named) { /* the carrier own string keys */
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(p->named, &ec, &it))
                if (m_is_string(it.key) && !key_is_internal(it.key))
                    m_array_set(r, r->len, it.key);
        }
    } else if (m_is_arr(o)) {
        MArray* a = m_as_arr(o);
        for (uint32_t i = 0; i < a->len; i++) {
            int own = m_array_has(a, i); /* holes are absent */
            if (!own && a->idxAttrs) {
                char ib[16];
                snprintf(ib, sizeof ib, "%u", i);
                MValue kv = m_ptr_value(m_string_ascii(ib));
                own = m_object_find(a->idxAttrs, kv) ||
                      m_object_find_accessor(a->idxAttrs, kv);
            }
            if (own)
                m_array_set(r, r->len,
                            m_ptr_value(m_number_string((double)i)));
        }
        m_array_set(r, r->len,
                    m_ptr_value(m_key_ascii("length")));
        if (a->named) { /* engine-minted named keys, insertion order
                          (the template object's 'raw') — string keys
                          after indices and length, spec order */
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(a->named, &ec, &it))
                if (m_is_string(it.key) && !key_is_internal(it.key))
                    m_array_set(r, r->len, it.key);
        }
    } else if (m_is_typedarray(o)) {
        MTypedArray* t = m_as_typedarray(o);
        for (uint32_t i = 0; i < t->length; i++)
            m_array_set(r, r->len,
                        m_ptr_value(m_number_string((double)i)));
        /* no "length": it is an accessor on the prototype, not own */
        if (t->named) { /* the named own keys  */
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(t->named, &ec, &it))
                if (m_is_string(it.key) && !key_is_internal(it.key))
                    m_array_set(r, r->len, it.key);
        }
    } else if (m_is_arraybuffer(o) || m_is_dataview(o)) {
        /* no indices — every own key lives on the named layer */
        MObject* named = m_is_arraybuffer(o) ? m_as_arraybuffer(o)->named
                                             : m_as_dataview(o)->named;
        if (named) {
            MEnumCursor ec = {0};
            MEnumItem it;
            while (m_enum_next(named, &ec, &it))
                if (m_is_string(it.key) && !key_is_internal(it.key))
                    m_array_set(r, r->len, it.key);
        }
    } else if (o == M_UNDEFINED || o == M_NULL) {
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    }
    return m_arr_value(r);
}

/* node 26 renders the receiver in OrdinarySet-failure messages as
 * "#<Ctor>" for objects whose proto chain roots at a named JS
 * function (plain objects: #<Object>); builtins like typed arrays
 * render "[object Object]". */
void fa_receiver_tag(MValue rec, char* buf, size_t bufLen) {
    if (!m_is_obj(rec)) {
        snprintf(buf, bufLen, "[object Object]");
        return;
    }
    const char* name = "Object";
    MObject* proto = m_as_obj(rec)->proto;
    if (proto) {
        MValue key = m_ptr_value(m_key_ascii("constructor"));
        MValue* ctor = m_object_find(proto, key);
        if (ctor && m_is_fn(*ctor)) {
            const char* fn = m_fn_name(m_as_fn(*ctor));
            if (fn && *fn) name = fn;
        }
    }
    snprintf(buf, bufLen, "#<%s>", name);
}


/* the non-extensible SetPrototypeOf refusal:
 * functions render their source text; arrays/TAs render
 * "[object <tag>]"; builtins and plain objects render "#<Ctor>" */
static void fa_nonext_tag(MValue target, char* buf, size_t bufLen) {
    if (m_is_fn(target)) {
        MString* s = m_value_string(target);
        snprintf(buf, bufLen, "%.*s", (int)bufLen - 1,
                 s ? m_str_utf8dup(s) : "function");
        return;
    }
    if (m_is_arr(target)) { snprintf(buf, bufLen, "[object Array]"); return; }
    if (m_is_typedarray(target)) {
        snprintf(buf, bufLen, "[object %s]",
                 m_ta_kind_name(m_as_typedarray(target)->elemKind));
        return;
    }
    if (m_is_arraybuffer(target)) { snprintf(buf, bufLen, "#<ArrayBuffer>"); return; }
    if (m_is_dataview(target)) { snprintf(buf, bufLen, "#<DataView>"); return; }
    if (m_is_promise(target)) { snprintf(buf, bufLen, "#<Promise>"); return; }
    fa_receiver_tag(target, buf, bufLen);
}

static MValue native_object_setPrototypeOf(VM* vm, MValue thisv,
                                           MValue* args, uint32_t argc) {
    (void)thisv;
    if (argc < 1)
        m_throw_named(vm, "TypeError",
                      "Object.setPrototypeOf requires a target");
    MValue target = args[0];
    /* spec 19.1.3.19 step 1-2: RequireObjectCoercible(target) throws
     * for null/undefined before the non-object no-op return */
    if (target == M_UNDEFINED || target == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    /* spec: non-object targets return unchanged (primitives are a no-op,
     * V8 truth); the prototype arg must be object or null when the
     * target is an object */
    if (!m_is_obj(target) && !m_is_fn(target) && !is_carrier_target(target) &&
        !m_is_set(target) && !m_is_map(target))
        return target;
    if (argc < 2 || (!spec_is_object(args[1]) && args[1] != M_NULL)) {
        MString* shown = m_value_string(argc < 2 ? M_UNDEFINED : args[1]);
        char* sv2 = m_str_utf8dup(shown);
        m_throw_named(vm, "TypeError",
                      "Object prototype may only be an Object or null: %s",
                      sv2);
    }
    /* the OrdinarySetPrototypeOf cycle scan (spec 10.1.1.3 steps 5-6):
     * p walks V's ancestry (the would-be new proto's chain) looking for
     * target itself — the only refusal the spec makes here. Ancestor
     * extensibility is irrelevant (node accepts a
     * non-extensible intermediate; only O's own [[Extensible]] gates,
     * below); a revoked-proxy-style immutable-prototype exotic is not
     * modeled in this profile. The strict universe surfaces the cycle
     * as TypeError */
    {
        MValue p = args[1];
        for (int depth = 0; depth < 64 && p != M_NULL &&
                              p != M_UNDEFINED; depth++) {
            if (p == target)
                m_throw_named(vm, "TypeError",
                              "Cyclic __proto__ value");
            MValue nxt = m_next_proto_value(vm, p);
            if (nxt == p) break;
            p = nxt;
        }
    }
    if (is_carrier_target(target)) {
        /* the carrier named store is the retarget's home — any value
         * (M_NULL included) rides the marked __proto__ slot */
        MValue kwire2 = m_ptr_value(m_key_ascii("__proto__"));
        MValue cur = m_next_proto_value(vm, target);
        if (cur != args[1] && carrier_no_extend(target)) {
            char ntag[96];
            fa_nonext_tag(target, ntag, sizeof ntag);
            m_throw_named(vm, "TypeError", "%s is not extensible", ntag);
        }
        MObject* named = carrier_store(vm, target, 1);
        m_object_set_proto_slot(named, kwire2, args[1]);
        return target;
    }
    if (m_is_set(target) || m_is_map(target)) {
        /* the runtime wire
         * (protoV) holds any Object or null — mirroring the carrier law
         * for every other exotic receiver. The mint-time
         * override stays the subclass link (shadowed by the wire).
         * The write/delete law for containers is unchanged (own-prop
         * creation stays refused loudly — deviation #15). */
        if (!spec_is_object(args[1]) && args[1] != M_NULL) {
            MString* shown = m_value_string(args[1]);
            char* sv2 = m_str_utf8dup(shown);
            m_throw_named(vm, "TypeError",
                          "Object prototype may only be an Object "
                          "or null: %s", sv2);
        }
        if (m_is_set(target)) m_as_set(target)->protoV = args[1];
        else m_as_map(target)->protoV = args[1];
        return target;
    }
    if (m_is_obj(target)) {
        MObject* o = m_as_obj(target);
        /* spec OrdinarySetPrototypeOf: assigning the same [[Prototype]]
         * is a no-op even on a non-extensible object; a different one
         * requires extensibility (strict universe → TypeError). fn
         * prototypes are valid [[Prototype]] values (spec: any object) —
         * the flat model's proto chain is MObject-typed, so an fn target
         * rides the own fn-typed __proto__ slot (OP_SET_OBJ_PROTO's
         * representation) and shadows any earlier MObject link */
        MValue kwire2 = m_ptr_value(m_key_ascii("__proto__"));
        MValue* wireSlot = m_object_find(o, kwire2);
        int wireMarked = 0;
        if (wireSlot) {
            int isAccW = 0;
            uint8_t atW = m_object_own_attrs(o, kwire2, &isAccW);
            wireMarked = !isAccW && (atW & MP_PROTO_SLOT) &&
                         (m_is_fn(*wireSlot) || m_is_arr(*wireSlot));
        }
        MValue cur = wireMarked ? *wireSlot
                 : o->proto ? m_obj_value(o->proto) : M_NULL;
        if (cur != args[1] && !o->extensible) {
            char ntag[96];
            fa_nonext_tag(target, ntag, sizeof ntag);
            m_throw_named(vm, "TypeError", "%s is not extensible", ntag);
        }
        if (args[1] != M_NULL && !m_is_obj(args[1])) {
            /* fn-typed, array-typed and other exotic [[Prototype]]
             * values — the marked own slot is the wire (spec: any
             * Object is a legal [[Prototype]]) */
            m_object_set_proto_slot(o, kwire2, args[1]);
            return target;
        }
        if (wireSlot && wireMarked)
            m_object_delete(o, kwire2); /* an object target replaces the
                fn-typed wire — the slot must not shadow the new link */
        o->proto = m_is_obj(args[1]) ? m_as_obj(args[1]) : NULL;
        return target;
    }
    /* function receivers: the runtime [[Prototype]] rides the FnProp as a
     * value (an MFn* must never wire into an MObject* chain) — super()
     * consults it first, per spec GetSuperConstructor */
    MFn* f = m_as_fn(target);
    FnProp* p = fnprops_find(f);
    if (!p) p = m_fnprops_attach(vm, f);
    /* same extensibility law on the fn tier (functions are ordinary
     * objects — their integrity level rides the MFn) */
    MValue wantF = args[1] == M_NULL ? M_NULL : args[1];
    MValue curF = p->dynParent == M_UNDEFINED ? M_NULL : p->dynParent;
    if (curF != wantF && m_fn_integrity(f)) {
        char ntag[96];
        fa_nonext_tag(target, ntag, sizeof ntag);
        m_throw_named(vm, "TypeError", "%s is not extensible", ntag);
    }
    p->dynParent = wantF;
    return target;
}

/* — the B.2.2.1 %Object.prototype%.__proto__ accessor pair.
 * mikro minted the dunder faces inline (member-path special cases) but
 * never minted the accessor on %Object.prototype% itself — every
 * object-side Get/Set already carries the same law; this mints the
 * intrinsic face (configurable, non-enumerable, node's own-key order). */
static MValue native_object_proto_getter(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    /* RequireObjectCoercible (node's message), then GetPrototypeOf over
     * ToObject(this) — primitives box onto the family prototypes
     * (node: getPrototypeOf(true) === Boolean.prototype) */
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
                      "Cannot convert undefined or null to object");
    MValue o = thisv;
    if (!m_is_obj(o) && !m_is_fn(o) && !m_is_arr(o) && !m_is_set(o) &&
        !m_is_map(o) && !m_is_promise(o) && !m_is_arraybuffer(o) &&
        !m_is_dataview(o) && !m_is_typedarray(o))
        o = m_box_primitive(vm, thisv);
    return m_next_proto_value(vm, o);
}

static MValue native_object_proto_setter(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    /* B.2.2.1: RequireObjectCoercible (the null/undefined throw), then
     * Type(O) != Object → the silent undefined; proto neither Object
     * nor null → the silent undefined; else OrdinarySetPrototypeOf is
     * the shared setPrototypeOf law (same-value no-op, extensibility
     * gates, the fn-typed own-slot arm) */
    if (thisv == M_UNDEFINED || thisv == M_NULL)
        m_throw_named(vm, "TypeError",
                      "set Object.prototype.__proto__ called on null or undefined");
    MValue proto = argc >= 1 ? args[0] : M_UNDEFINED;
    if (!m_is_obj(thisv) && !m_is_fn(thisv))
        return M_UNDEFINED; /* primitives: ignored */
    if (!(m_is_obj(proto) || m_is_fn(proto) || proto == M_NULL))
        return M_UNDEFINED;
    MValue pargs[2] = { thisv, proto };
    native_object_setPrototypeOf(vm, thisv, pargs, 2);
    return M_UNDEFINED;
}

static MValue native_promise_species_getter(VM* vm, MValue thisv,
                                            MValue* args, uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    /* spec sec-promise-species / the unified @@species native: return
     * `this` verbatim — any this, including undefined/null (node
     * probed: getter.call(undefined) === undefined, no throw) */
    return thisv;
}

/* the @@species accessor — the identity native, node-true: a
 * getter-only accessor named "get [Symbol.species]" returning `this`
 * verbatim (any this, undefined included), {e:false, c:true}. One
 * entry per carrier intrinsic (node 26's own-accessor set + the
 * %TypedArray% intrinsic the kind ctors inherit through) */
static const MNativeEntry kPromiseSpeciesGetterNatives[] = {
    {"get [Symbol.species]", native_promise_species_getter},  /* 0 Promise */
    {"get [Symbol.species]", native_promise_species_getter},  /* 1 Array */
    {"get [Symbol.species]", native_promise_species_getter},  /* 2 Map */
    {"get [Symbol.species]", native_promise_species_getter},  /* 3 Set */
    {"get [Symbol.species]", native_promise_species_getter},  /* 4 RegExp */
    {"get [Symbol.species]", native_promise_species_getter},  /* 5 ArrayBuffer */
    {"get [Symbol.species]", native_promise_species_getter},  /* 6 %TypedArray% */
};

const MNativeEntry* m_promise_species_getters(uint32_t* count) {
    *count = sizeof kPromiseSpeciesGetterNatives /
             sizeof kPromiseSpeciesGetterNatives[0];
    return kPromiseSpeciesGetterNatives;
}

static const MNativeEntry kObjectDunderGetterNatives[] = {
    {"get __proto__", native_object_proto_getter},
    {"set __proto__", native_object_proto_setter},
};

const MNativeEntry* m_object_dunder_getters(uint32_t* count) {
    *count = sizeof kObjectDunderGetterNatives / sizeof kObjectDunderGetterNatives[0];
    return kObjectDunderGetterNatives;
}

static const MNativeEntry kObjectStatics[] = {
    {"keys", native_object_keys},
    {"fromEntries", native_object_from_entries},
    {"freeze", native_object_freeze},
    {"seal", native_object_seal},
    {"isSealed", native_object_is_sealed},
    {"getOwnPropertyNames", native_object_get_own_property_names},
    {"getOwnPropertyDescriptor", native_object_get_own_property_descriptor},
    {"defineProperty", native_object_define_property},
    {"defineProperties", native_object_define_properties},
    {"create", native_object_create},
    {"propertyIsEnumerable", native_object_property_is_enumerable},
    {"hasOwnProperty", native_object_has_own_property},
    {"toString", native_flat_to_string},
    {"toLocaleString", native_flat_to_locale_string},
    {"valueOf", native_flat_value_of},
    {"values", native_object_values},
    {"entries", native_object_entries},
    {"assign", native_object_assign},
    {"getOwnPropertySymbols", native_object_getOwnPropertySymbols},
    {"getPrototypeOf", native_object_getPrototypeOf},
    {"setPrototypeOf", native_object_setPrototypeOf},
    {"hasOwn", native_object_has_own},
    {"preventExtensions", native_object_prevent_extensions},
    {"isExtensible", native_object_is_extensible},
    {"isFrozen", native_object_is_frozen},
    {"is", native_object_is},
    /* (the reliability sweep): gOPDs + groupBy + the
     * prototype chain walk (isPrototypeOf also plants on the
     * canonical carrier — see vm.c's kSurf) */
    {"getOwnPropertyDescriptors", native_object_get_own_property_descriptors},
    {"groupBy", native_object_group_by},
    {"isPrototypeOf", native_object_is_prototype_of},
};

const MNativeEntry* m_arguments_guard_natives(uint32_t* count) {
    *count = sizeof kArgumentsGuardNatives / sizeof kArgumentsGuardNatives[0];
    return kArgumentsGuardNatives;
}

const MNativeEntry* m_object_ctor_natives(uint32_t* count) {
    *count = sizeof kObjectCtorNatives / sizeof kObjectCtorNatives[0];
    return kObjectCtorNatives;
}

const MNativeEntry* m_object_statics(uint32_t* count) {
    *count = sizeof kObjectStatics / sizeof kObjectStatics[0];
    return kObjectStatics;
}

/* — the intrinsic iterators —
 * Array, Set, Map and String each carry a Symbol.iterator whose
 * iterator object yields exactly what the for-of fast path yields
 * (Map: [key, value] pairs; strings: code points; arrays: live
 * length re-read each step, per spec). The per-instance state rides
 * \x01-internal props (the EventEmitter's hidden-slot pattern), and
 * each kind's `next` is a native over that state. */

MString* iter_state_key(const char* two) {
    /* \x01 + the 2-char tag: an internal key (the EventEmitter's
     * hidden-slot pattern) — enumerators and JSON never surface it */
    char b[3] = { (char)0x01, two[0], two[1] };
    return m_string_new(b, 3);
}

/* {value, done} — the protocol result object: both props enumerable,
 * insertion order value then done (node-true); proto is the
 * canonical Object.prototype (spec: OrdinaryObjectCreate) */
MValue iter_result(MValue value, int done) {
    MObject* r = m_object_new();
    r->proto = m_object_proto_object();
    m_object_set(r, m_ptr_value(m_key_ascii("value")), value);
    m_object_set(r, m_ptr_value(m_key_ascii("done")),
                 done ? M_TRUE : M_FALSE);
    return m_obj_value(r);
}

/* the %IteratorPrototype% self law — node's iterator
 * objects answer @@iterator with themselves (spread and for-of accept
 * the bare iterator). iter_mint plants the self native under the boot
 * Symbol.iterator so every minted iterator carries the law without a
 * shared prototype node (GC rooting stays trivial) */
MValue native_iter_self(VM* vm, MValue thisv, MValue* args,
                               uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    return thisv;
}

static int iter_kind_get(MObject* it);
static void iter_kind_set(MObject* it, uint32_t kd);
MObject* iter_mint(VM* vm, MValue src, uint32_t protoOffset,
                          uint32_t kind) {
    (void)vm;
    MObject* it = m_object_new();
    /* the shared family prototype (@@toStringTag + @@iterator + next +
     * Object.prototype chain) — node's ancestry; the instance owns no
     * methods (node-true: the patched-prototype laws hold) */
    it->proto = m_iter_proto_by_offset(protoOffset);
    m_object_set(it, m_ptr_value(iter_state_key("is")), src);
    m_object_set(it, m_ptr_value(iter_state_key("ii")), m_number_value(0));
    iter_kind_set(it, kind);
    return it;
}

/* the latch first (spec: a done iterator never re-reads) */
int iter_done_get(MObject* it) {
    MValue v = m_object_get(it, m_ptr_value(iter_state_key("dn")));
    return v == M_TRUE;
}
void iter_done_set(MObject* it) {
    m_object_set(it, m_ptr_value(iter_state_key("dn")), M_TRUE);
}
/* the iterator kind — one shared next native per family branching on
 * this hidden slot (node-true: one %ArrayIteratorPrototype%, one
 * %SetIteratorPrototype%, one %MapIteratorPrototype%, each whose
 * "next" reads the kind off the instance — so a patched prototype
 * "next" is honored by every iterator in the family) */
static int iter_kind_get(MObject* it) {
    MValue v = m_object_get(it, m_ptr_value(iter_state_key("kd")));
    return m_is_number(v) ? (int)m_as_double(v) : 0;
}
static void iter_kind_set(MObject* it, uint32_t kd) {
    m_object_set(it, m_ptr_value(iter_state_key("kd")), m_number_value((double)kd));
}

static double iter_idx_get(MObject* it) {
    return m_as_double(m_object_get(it, m_ptr_value(iter_state_key("ii"))));
}
static void iter_idx_set(MObject* it, double d) {
    m_object_set(it, m_ptr_value(iter_state_key("ii")), m_number_value(d));
}
static MValue iter_src_get(MObject* it) {
    return m_object_get(it, m_ptr_value(iter_state_key("is")));
}

MValue native_arr_symbol_iterator(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    /* generic over array-likes (spec): ToObject(this value) happens at
     * the mint (the t262 this-val rows demand the TypeError here) */
    MValue rcv = iter_to_object(vm, thisv, "Array.prototype[Symbol.iterator]");
    return m_obj_value(iter_mint(vm, rcv, 1, 0));
}

/* the array-iterator next — one shared method on the single
 * %ArrayIteratorPrototype% (node-true: values/keys/entries and the ta
 * iterators are one family; the hidden "kd" kind slot disambiguates)
 * kd 0 values · 1 keys · 2 entries · 3 ta-values · 4 ta-keys · 5 ta-entries */
MValue native_arr_iter_next(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)args; (void)argc; (void)vm;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "Array iterator next called on a non-object");
    MObject* it = m_as_obj(thisv);
    MValue src = iter_src_get(it);
    int kd = iter_kind_get(it);
    /* the latch first (spec: a done iterator never re-reads) */
    if (iter_done_get(it))
        return iter_result(M_UNDEFINED, 1);
    double d = iter_idx_get(it); /* (1) snapshot the index before the
        length read fires getters — the nested next() case demands it */
    if (kd >= 3) {
        if (!m_is_typedarray(src))
            m_throw_named(vm, "TypeError",
                          "TypedArray iterator's source is not a TypedArray");
        MTypedArray* t = m_as_typedarray(src);
        if (d >= 0 && d < (double)t->length) {
            iter_idx_set(it, d + 1);
            if (kd == 4)
                return iter_result(m_number_value(d), 0);
            MValue tv = m_number_value(m_ta_get(t, (uint32_t)d));
            if (kd == 3)
                return iter_result(tv, 0);
            MArray* pair = m_array_new();
            m_array_resize(pair, 2);
            pair->items[0] = m_number_value(d);
            pair->items[1] = tv;
            return iter_result(m_arr_value(pair), 0);
        }
        iter_done_set(it);
        return iter_result(M_UNDEFINED, 1);
    }
    ArrLike A; arrlike_init(vm, src, kd == 1 ? "keys" : kd == 2 ? "entries"
                                                                : "values",
                            &A); /* (2) LengthOfArrayLike */
    if (d >= 0 && d < (double)A.len) {
        iter_idx_set(it, d + 1);
        if (kd == 1)
            return iter_result(m_number_value(d), 0);
        MValue v;
        (void)arrlike_get(vm, &A, (uint64_t)d, &v); /* absent -> undefined */
        v = v == M_HOLE ? M_UNDEFINED : v;
        if (kd == 0)
            return iter_result(v, 0);
        MArray* pair = m_array_new();
        m_array_resize(pair, 2);
        pair->items[0] = m_number_value(d);
        pair->items[1] = v;
        return iter_result(m_arr_value(pair), 0);
    }
    iter_done_set(it);
    return iter_result(M_UNDEFINED, 1); /* past the end, per spec */
}

MValue native_set_symbol_iterator(VM* vm, MValue thisv,
                                          MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_set(thisv) || m_as_set(thisv)->weak)
        m_throw_named(vm, "TypeError",
                      "Set iterator called on a non-Set");
    return m_obj_value(iter_mint(vm, thisv, 3, 0));
}

/* the set-iterator next — one shared method on the single
 * %SetIteratorPrototype% (node-true: keys===values===@@iterator; the
 * hidden "kd" kind slot disambiguates: 0 values · 1 entries) */
MValue native_set_iter_next(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)args; (void)argc; (void)vm;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "Set iterator next called on a non-object");
    MObject* it = m_as_obj(thisv);
    MValue src = iter_src_get(it);
    if (!m_is_set(src))
        m_throw_named(vm, "TypeError",
                      "Set iterator's source is not a Set");
    MSet* s = m_as_set(src);
    int kd = iter_kind_get(it);
    if (iter_done_get(it)) return iter_result(M_UNDEFINED, 1);
    /* the insertion-order law : walk by the seq stamps, not
     * the dense index — entries deleted before their turn are skipped,
     * entries appended during iteration are visited */
    uint32_t next = (uint32_t)iter_idx_get(it);
    if (next == 0) next = 1;
    uint32_t found = UINT32_MAX, foundSeq = UINT32_MAX;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t q = s->seqs[i];
        if (q >= next && q < foundSeq) { foundSeq = q; found = i; }
    }
    if (found == UINT32_MAX) {
        iter_done_set(it);
        return iter_result(M_UNDEFINED, 1);
    }
    iter_idx_set(it, foundSeq + 1);
    if (kd == 1) { /* entries: [v, v] pair */
        MArray* pair = m_array_new();
        m_array_resize(pair, 2);
        pair->items[0] = s->items[found];
        pair->items[1] = pair->items[0];
        return iter_result(m_arr_value(pair), 0);
    }
    return iter_result(s->items[found], 0);
}

MValue native_map_symbol_iterator(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_map(thisv) || m_as_map(thisv)->weak)
        m_throw_named(vm, "TypeError",
                      "Map iterator called on a non-Map");
    return m_obj_value(iter_mint(vm, thisv, 5, 0));
}

/* the map-iterator next — one shared method on the single
 * %MapIteratorPrototype% (node-true: keys===values===entries differ
 * only by which half they yield; the hidden "kd" kind slot
 * disambiguates: 0 entries · 1 keys · 2 values) */
MValue native_map_iter_next(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)args; (void)argc; (void)vm;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "Map iterator next called on a non-object");
    MObject* it = m_as_obj(thisv);
    MValue src = iter_src_get(it);
    if (!m_is_map(src))
        m_throw_named(vm, "TypeError",
                      "Map iterator's source is not a Map");
    MMap* mp = m_as_map(src);
    int kd = iter_kind_get(it);
    if (iter_done_get(it)) return iter_result(M_UNDEFINED, 1);
    /* the insertion-order law — see native_set_iter_next */
    uint32_t next = (uint32_t)iter_idx_get(it);
    if (next == 0) next = 1;
    uint32_t found = UINT32_MAX, foundSeq = UINT32_MAX;
    for (uint32_t i = 0; i < mp->len; i++) {
        uint32_t q = mp->seqs[i];
        if (q >= next && q < foundSeq) { foundSeq = q; found = i; }
    }
    if (found == UINT32_MAX) {
        iter_done_set(it);
        return iter_result(M_UNDEFINED, 1);
    }
    iter_idx_set(it, foundSeq + 1);
    if (kd == 1) return iter_result(mp->keys[found], 0);
    if (kd == 2) return iter_result(mp->vals[found], 0);
    MArray* pair = m_array_new();
    m_array_resize(pair, 2);
    pair->items[0] = mp->keys[found];
    pair->items[1] = mp->vals[found];
    return iter_result(m_arr_value(pair), 0);
}

MValue native_str_symbol_iterator(VM* vm, MValue thisv,
                                         MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    {
        MValue srcP = m_this_string_value(vm, thisv, "@@iterator");
        return m_obj_value(iter_mint(vm, srcP, 7, 0));
    }
}

MValue native_str_iter_next(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)args; (void)argc; (void)vm;
    if (!m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "String iterator next called on a non-object");
    MObject* it = m_as_obj(thisv);
    MValue src = iter_src_get(it);
    if (!m_is_string(src))
        m_throw_named(vm, "TypeError",
                      "String iterator's source is not a string");
    MString* str = m_as_string(src);
    if (iter_done_get(it)) return iter_result(M_UNDEFINED, 1);
    double d = iter_idx_get(it);
    if (d >= 0 && d < (double)str->len) {
        uint32_t i = (uint32_t)d;
        uint32_t step = m_string_iter_step(str, i);
        iter_idx_set(it, (double)(i + step));
        return iter_result(
            m_ptr_value(m_string_units(str->units + i, step)), 0);
    }
    iter_done_set(it); /* the DONE latch */
    return iter_result(M_UNDEFINED, 1);
}

/* — spec sec-iterator.prototype.constructor and
 * sec-get/set-%Iterator.prototype%-@@toStringTag (ES2025): accessor
 * pairs over %IteratorPrototype% as `home` — get constructor returns
 * %Iterator%, get @@toStringTag returns "Iterator", both setters are
 * SetterThatIgnoresPrototypeProperties: a non-object this throws
 * TypeError; this === home throws; an own data/accessor record routes
 * to the ordinary throwing Set; otherwise CreateDataPropertyOrThrow
 * mints an own {w,e,c:true} data property (the inherited accessor is
 * bypassed entirely) */
static int own_prop_present(VM* vm, MValue thisv, MValue key) {
    (void)vm;
    if (m_is_obj(thisv)) {
        MObject* o = m_as_obj(thisv);
        return (m_object_find(o, key) || m_object_find_accessor(o, key)) ? 1 : 0;
    }
    if (m_is_fn(thisv)) {
        FnProp* p = fnprops_find(m_as_fn(thisv));
        return p && p->props &&
               (m_object_find(p->props, key) ||
                m_object_find_accessor(p->props, key));
    }
    if (m_is_arr(thisv) || m_is_promise(thisv) || m_is_typedarray(thisv) ||
        m_is_arraybuffer(thisv) || m_is_dataview(thisv)) {
        MObject* carrier = m_is_arr(thisv) ? m_as_arr(thisv)->named
            : m_is_promise(thisv) ? m_as_promise(thisv)->named
            : m_is_typedarray(thisv) ? m_as_typedarray(thisv)->named
            : m_is_arraybuffer(thisv) ? m_as_arraybuffer(thisv)->named
                                      : m_as_dataview(thisv)->named;
        return carrier &&
               (m_object_find(carrier, key) ||
                m_object_find_accessor(carrier, key));
    }
    return 0;
}
static MValue iterator_proto_setter(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc, int isTag) {
    if (argc < 1)
        m_throw_named(vm, "TypeError", "SetterThatIgnoresPrototypeProperties requires an argument");
    if (!spec_is_object(thisv))
        m_throw_named(vm, "TypeError",
            "SetterThatIgnoresPrototypeProperties called on non-object");
    MObject* home = m_iter_base_proto();
    if (home && thisv == m_obj_value(home))
        m_throw_named(vm, "TypeError",
            "Iterator.prototype %s is immutable",
            isTag ? "@@toStringTag" : "constructor");
    MValue key = isTag ? sym_boot_symbol(vm, "toStringTag")
                       : m_ptr_value(m_string_ascii("constructor"));
    if (key == M_UNDEFINED)
        m_throw_named(vm, "TypeError", "Symbol.toStringTag unavailable");
    MValue v = args[0];
    if (own_prop_present(vm, thisv, key)) {
        /* ordinary throwing Set — own accessor fires; returns undefined */
        m_vm_set_prop_key(vm, thisv, key, v);
        return M_UNDEFINED;
    }
    /* CreateDataPropertyOrThrow — own {w,e,c:true} */
    if (m_is_obj(thisv)) {
        MObject* o = m_as_obj(thisv);
        if (!o->extensible)
            m_throw_named(vm, "TypeError",
                "Cannot add property, object is not extensible");
        m_object_set(o, key, v); /* defaults {w,e,c} */
        return M_UNDEFINED;
    }
    if (m_is_fn(thisv)) {
        FnProp* p = fnprops_find(m_as_fn(thisv));
        if (!p) p = m_fnprops_attach(vm, m_as_fn(thisv));
        if (!p->props) p->props = m_object_new();
        m_object_set(p->props, key, v);
        return M_UNDEFINED;
    }
    {
        MObject* named = carrier_store(vm, thisv, 1);
        if (named && named->extensible) {
            m_object_set(named, key, v);
            return M_UNDEFINED;
        }
        m_throw_named(vm, "TypeError",
            "Cannot add property, object is not extensible");
    }
}
static MValue native_iterator_set_constructor(VM* vm, MValue thisv,
                                              MValue* args, uint32_t argc) {
    return iterator_proto_setter(vm, thisv, args, argc, 0);
}
static MValue native_iterator_set_tag(VM* vm, MValue thisv,
                                      MValue* args, uint32_t argc) {
    return iterator_proto_setter(vm, thisv, args, argc, 1);
}
static MValue native_iterator_get_constructor(VM* vm, MValue thisv,
                                              MValue* args, uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
    int gi = host_global_index("Iterator");
    return gi >= 0 ? m_vm_global_at(vm, gi) : M_UNDEFINED;
}
static MValue native_iterator_get_tag(VM* vm, MValue thisv,
                                      MValue* args, uint32_t argc) {
    (void)vm; (void)thisv; (void)args; (void)argc;
    return m_ptr_value(m_string_ascii("Iterator"));
}

/* — the abstract Iterator constructor (ES2025, sec-iterator-
 * constructor + sec-iterator): the Iterator function throws when
 * NewTarget is undefined (a plain call) or the active function object
 * (a direct `new Iterator()`) — every other NewTarget constructs
 * ordinarily and the instance lands on that target's .prototype (the
 * "subclassable" law — `class T extends Iterator {}; new T()`).
 * OP_NEW pre-refuses callee-named-Iterator direct constructions, so
 * the native only ever sees a construct context from OP_SUPER_CALL —
 * returning M_UNDEFINED there yields the fresh instance (the caller
 * arms hold it) exactly as the ordinary-native mint does. */
static MValue native_iterator_abstract(VM* vm, MValue thisv, MValue* args,
                                       uint32_t argc) {
    (void)thisv; (void)args; (void)argc;
    if (m_vm_native_construct(vm))
        return M_UNDEFINED; /* an outer new.target — construct legally */
    m_throw_named(vm, "TypeError",
                  "Abstract class Iterator not directly constructable");
}

/* Iterator.from (ES2025) — the GetIteratorFlattenable walk pinned
 * probe-by-probe against node 26 (see the tier comment). */
static MValue native_iterator_from(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)thisv;
    MValue x = argc > 0 ? args[0] : M_UNDEFINED;
    /* the GetMethod/method-call receivers are the value itself: for a
     * string primitive the @@iterator lookup and call run on the raw
     * primitive (the getter observes this === "string" — node's
     * GetIteratorFlattenable(iterate-Strings) law, t262
     * from/iterable-primitives.js pins it); the box appears only where
     * object-ness is required (none here — the string arms resolve the
     * String face with the primitive as the access receiver) */
    if (m_is_string(x)) {
        /* keep the raw primitive; the default String.prototype[Symbol.iterator]
         * and user overrides both resolve with this === the primitive */
    } else if (!it_is_object_like(x))
        m_throw_named(vm, "TypeError",
                      "Iterator.from called on non-object");
    /* GetMethod(obj, @@iterator) — raw (a throwing getter propagates
     * with no close — plain ? GetMethod in GetIteratorFlattenable) */
    MValue iterSym = sym_boot_symbol(vm, "iterator");
    MValue method = get_prop_key(vm, x, iterSym);
    MValue iterator;
    if (method == M_UNDEFINED || method == M_NULL) {
        iterator = x; /* the "next"-only path */
    } else if (!m_is_fn(method)) {
        char buf[240];
        snprintf(buf, sizeof buf,
                 "'%s' returned for property 'Symbol(Symbol.iterator)' of object '%s' is not a function",
                 m_str_utf8dup(m_value_string(method)),
                 m_str_utf8dup(m_inspect(vm, x)));
        m_throw_named(vm, "TypeError", "%s", buf);
    } else {
        iterator = m_call_value(vm, method, x, NULL, 0); /* raw */
        if (!it_is_object_like(iterator))
            m_throw_named(vm, "TypeError", "%s is not iterable",
                          m_str_utf8dup(m_inspect(vm, x)));
    }
    /* OrdinaryHasInstance(%Iterator%, iterator) — identity */
    if (it_is_iterator_instance(vm, iterator)) return iterator;
    /* the wrapper: captured NextMethod (raw eager Get — validated at
     * call time, never at creation) */
    MValue nm = get_prop_key(vm, iterator,
                             m_ptr_value(m_key_ascii("next")));
    return m_obj_value(iter_wrap_mint(vm, iterator, nm));
}

/* — the receiver check shared by the five lazy helpers: obj must be an
 * Object (node's "called on non-object"); the callback check (close +
 * throw on non-callable) is per-helper since the argument index
 * differs. "meth" is the node-shaped method name for the message. */
static MValue it_helper_this(VM* vm, MValue thisv, const char* meth) {
    if (!it_is_object_like(thisv)) {
        char buf[120];
        snprintf(buf, sizeof buf, "Iterator.prototype.%s called on non-object",
                 meth);
        m_throw_named(vm, "TypeError", "%s", buf);
    }
    return thisv;
}

/* capture the record: cb check first (close + throw on failure — the
 * record with an undefined NextMethod still closes via "return"), then
 * the raw eager GetIteratorDirect("next") */
static MValue it_helper_record_nm(VM* vm, MValue src, MValue cb) {
    if (!m_is_fn(cb)) {
        (void)m_iterator_close(vm, src, 1); /* swallow: original stands */
        it_throw_not_callable(vm, cb);
    }
    return get_prop_key(vm, src, m_ptr_value(m_key_ascii("next")));
}

static MValue native_iter_map(VM* vm, MValue thisv, MValue* args,
                              uint32_t argc) {
    MValue src = it_helper_this(vm, thisv, "map");
    MValue cb = argc > 0 ? args[0] : M_UNDEFINED;
    MValue nm = it_helper_record_nm(vm, src, cb);
    return m_obj_value(iter_helper_mint(vm, src, nm, cb, IT_MODE_MAP, 0));
}

static MValue native_iter_filter(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    MValue src = it_helper_this(vm, thisv, "filter");
    MValue cb = argc > 0 ? args[0] : M_UNDEFINED;
    MValue nm = it_helper_record_nm(vm, src, cb);
    return m_obj_value(iter_helper_mint(vm, src, nm, cb, IT_MODE_FILTER, 0));
}

/* the take/drop limit law (spec: ToNumber → IfAbruptCloseIterator on
 * abrupt; NaN / negative ToIntegerOrInfinity → RangeError "%s must be
 * positive" with the original argument stringified — node's texts) */
static double it_limit(VM* vm, MValue src, MValue limit) {
    int abr = 0;
    MValue numV = m_to_number_absorbing(vm, limit, &abr);
    if (abr) {
        (void)m_iterator_close(vm, src, 1);
        m_throw(vm, numV); /* the original exception wins */
    }
    double n = m_as_double(numV);
    double i = n < 0 ? -trunc(-n) : trunc(n); /* ToIntegerOrInfinity */
    if (n != n || i < 0) {
        (void)m_iterator_close(vm, src, 1);
        char buf[120];
        snprintf(buf, sizeof buf, "%s must be positive",
                 m_str_utf8dup(m_value_string(limit)));
        m_throw_named(vm, "RangeError", "%s", buf);
    }
    return i;
}

static MValue native_iter_take(VM* vm, MValue thisv, MValue* args,
                               uint32_t argc) {
    MValue src = it_helper_this(vm, thisv, "take");
    MValue limit = argc > 0 ? args[0] : M_UNDEFINED;
    double i = it_limit(vm, src, limit);
    MValue nm = get_prop_key(vm, src, m_ptr_value(m_key_ascii("next")));
    return m_obj_value(iter_helper_mint(vm, src, nm, M_UNDEFINED, IT_MODE_TAKE, i));
}

static MValue native_iter_drop(VM* vm, MValue thisv, MValue* args,
                               uint32_t argc) {
    MValue src = it_helper_this(vm, thisv, "drop");
    MValue limit = argc > 0 ? args[0] : M_UNDEFINED;
    double i = it_limit(vm, src, limit);
    MValue nm = get_prop_key(vm, src, m_ptr_value(m_key_ascii("next")));
    return m_obj_value(iter_helper_mint(vm, src, nm, M_UNDEFINED, IT_MODE_DROP, i));
}

static MValue native_iter_flat_map(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    MValue src = it_helper_this(vm, thisv, "flatMap");
    MValue cb = argc > 0 ? args[0] : M_UNDEFINED;
    MValue nm = it_helper_record_nm(vm, src, cb);
    return m_obj_value(iter_helper_mint(vm, src, nm, cb, IT_MODE_FLATMAP, 0));
}

/* — the wrap's next/return (%WrapForValidIterator%) — */
static void it_throw_incompatible(VM* vm, const char* meth, MValue thisv) {
    char buf[220];
    snprintf(buf, sizeof buf,
             "Method %s called on incompatible receiver %s",
             meth, m_str_utf8dup(m_inspect(vm, thisv)));
    m_throw_named(vm, "TypeError", "%s", buf);
}

static MValue native_wrap_iter_next(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv) || !it_wrap_of(m_as_obj(thisv)))
        it_throw_incompatible(vm, "%WrapForValidIteratorPrototype%.next", thisv);
    MValue hs = it_slot_get(m_as_obj(thisv), "hs");
    MValue nm = it_slot_get(m_as_obj(thisv), "nm");
    /* spec: Return ? Call(record.NextMethod, record.Iterator) — the
     * raw inner result, never validated (not IteratorNext!) */
    return m_call_value(vm, nm, hs, NULL, 0);
}

static MValue native_wrap_iter_return(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    (void)args; (void)argc; /* the argument is never forwarded (spec) */
    if (!m_is_obj(thisv) || !it_wrap_of(m_as_obj(thisv)))
        it_throw_incompatible(vm, "%WrapForValidIteratorPrototype%.return", thisv);
    MValue hs = it_slot_get(m_as_obj(thisv), "hs");
    /* GetMethod(iterator, "return") — absorbed getters; the pending
     * exception propagates raw (no generator to close) */
    int abr = 0;
    MValue retFn = m_get_absorbing(vm, hs,
                                   m_ptr_value(m_key_ascii("return")),
                                   &abr);
    if (abr) m_throw(vm, retFn); /* the getter's exception wins */
    if (retFn == M_UNDEFINED || retFn == M_NULL)
        return iter_result(M_UNDEFINED, 1);
    if (!m_is_fn(retFn)) {
        char buf[240];
        snprintf(buf, sizeof buf,
                 "'%s' returned for property 'return' of object '%s' is not a function",
                 m_str_utf8dup(m_value_string(retFn)),
                 m_str_utf8dup(m_inspect(vm, hs)));
        m_throw_named(vm, "TypeError", "%s", buf);
    }
    /* spec: Return ? Call(returnMethod, iterator) — raw inner result,
     * no Object check, no argument */
    return m_call_value(vm, retFn, hs, NULL, 0);
}

/* — the helper's next/return (%IteratorHelper%) — */
static MValue it_helper_get(VM* vm, MObject* h, const char* two, MValue dflt) {
    (void)vm;
    MValue* p = m_object_find(h, it_key(two));
    return p ? *p : dflt;
}

static MValue native_iter_helper_next(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    (void)args; (void)argc;
    if (!m_is_obj(thisv) || !it_helper_of(m_as_obj(thisv)))
        it_throw_incompatible(vm, "Iterator Helper.prototype.next", thisv);
    MObject* h = m_as_obj(thisv);
    double st = m_as_double(it_helper_get(vm, h, "st", m_number_value(0)));
    if (st == 2) { /* completed — a stale executing mark self-heals */
        it_slot_set(h, "dp", m_number_value(0));
        return iter_result(M_UNDEFINED, 1);
    }
    /* generator law: a re-entrant next() while executing is a TypeError
     * (node: "Generator is already running") */
    if (m_as_double(it_helper_get(vm, h, "dp", m_number_value(0))) > 0)
        m_throw_named(vm, "TypeError", "Generator is already running");
    it_slot_set(h, "dp", m_number_value(1));
    it_slot_set(h, "st", m_number_value(1)); /* started */
    uint32_t mode = (uint32_t)m_as_double(it_slot_get(h, "md"));
    MValue src = it_slot_get(h, "hs");
    MValue nm = it_slot_get(h, "nm");
    MValue cb = it_slot_get(h, "cb");
    double ii = m_as_double(it_slot_get(h, "ii"));

    for (;;) {
        MValue v, caught;
        if (mode == IT_MODE_TAKE) {
            if (ii <= 0) {
                /* exhausted by count — spec sec-iteratorprototype.take:
                 * If remaining is 0, Return ? IteratorClose(iterated,
                 * NormalCompletion(undefined)). The close runs now (at
                 * the next next() call), not at the moment the counter
                 * hit zero; a throwing close propagates (after the
                 * generator already completed) */
                it_slot_set(h, "st", m_number_value(2));
                (void)m_iterator_close(vm, src, 0); /* abrupt propagates */
                it_slot_set(h, "dp", m_number_value(0)); return iter_result(M_UNDEFINED, 1);
            }
            int rc = it_step_catch(vm, src, nm, &v, &caught);
            if (rc == IT_STEP_DONE) {
                it_slot_set(h, "st", m_number_value(2));
                it_slot_set(h, "dp", m_number_value(0)); return iter_result(M_UNDEFINED, 1);
            }
            if (rc == IT_STEP_THROW) {
                it_slot_set(h, "st", m_number_value(2));
                m_throw(vm, caught);
            }
            ii = ii - 1;
            it_slot_set(h, "ii", m_number_value(ii));
            /* do not complete here — the remaining===0 branch runs the
             * spec's IteratorClose at the next next() call */
            it_slot_set(h, "dp", m_number_value(0)); return iter_result(v, 0);
        }
        if (mode == IT_MODE_DROP) {
            /* skip `ii` elements without yielding, then yield the rest */
            while (ii > 0) {
                int rc = it_step_catch(vm, src, nm, &v, &caught);
                if (rc == IT_STEP_DONE) {
                    it_slot_set(h, "st", m_number_value(2));
                    it_slot_set(h, "dp", m_number_value(0)); return iter_result(M_UNDEFINED, 1);
                }
                if (rc == IT_STEP_THROW) {
                it_slot_set(h, "st", m_number_value(2));
                m_throw(vm, caught);
            }
                ii = ii - 1;
                it_slot_set(h, "ii", m_number_value(ii));
            }
            int rc = it_step_catch(vm, src, nm, &v, &caught);
            if (rc == IT_STEP_DONE) {
                it_slot_set(h, "st", m_number_value(2));
                it_slot_set(h, "dp", m_number_value(0)); return iter_result(M_UNDEFINED, 1);
            }
            if (rc == IT_STEP_THROW) {
                it_slot_set(h, "st", m_number_value(2));
                m_throw(vm, caught);
            }
            it_slot_set(h, "dp", m_number_value(0)); return iter_result(v, 0);
        }
        if (mode == IT_MODE_CONCAT) {
            double cn = m_as_double(it_slot_get(h, "cn"));
            uint32_t ci = (uint32_t)m_as_double(it_slot_get(h, "ci"));
            MValue ac = M_UNDEFINED;
            MValue* acP = m_object_find(h, it_key("ac"));
            if (acP) ac = *acP;
            for (;;) {
                if (!it_is_object_like(ac)) {
                    if ((double)ci >= cn) {
                        it_slot_set(h, "st", m_number_value(2));
                        it_slot_set(h, "dp", m_number_value(0)); return iter_result(M_UNDEFINED, 1);
                    }
                    MValue itsV = it_slot_get(h, "its");
                    MValue metsV = it_slot_get(h, "mets");
                    MValue item = m_array_get(m_as_arr(itsV), ci);
                    MValue method = m_array_get(m_as_arr(metsV), ci);
                    ci++;
                    it_slot_set(h, "ci", m_number_value((double)ci));
                    int threw = 0;
                    MValue iter = m_call_absorbing_this0(vm, method, item,
                                                         &threw);
                    if (threw) { it_slot_set(h, "st", m_number_value(2)); m_throw(vm, iter); }
                    if (!it_is_object_like(iter))
                        m_throw_named(vm, "TypeError",
                            "Result of the Symbol.iterator method is not an object");
                    MValue nm = get_prop_key(vm, iter,
                        m_ptr_value(m_key_ascii("next")));
                    if (!m_is_fn(nm))
                        m_throw_named(vm, "TypeError",
                            "Iterator next is not callable (Mikro profile text)");
                    ac = iter;
                    it_slot_set(h, "ac", ac);
                    it_slot_set(h, "an", nm);
                }
                MValue subNm = it_slot_get(h, "an");
                int rc = it_step_catch_c(vm, ac, subNm, &v, &caught, 1);
                if (rc == IT_STEP_DONE) {
                    ac = M_UNDEFINED; /* the local too — else the loop re-steps the dead inner forever */
                    it_slot_set(h, "ac", M_UNDEFINED);
                    continue;
                }
                if (rc == IT_STEP_THROW) {
                it_slot_set(h, "st", m_number_value(2));
                m_throw(vm, caught);
            }
                it_slot_set(h, "dp", m_number_value(0)); return iter_result(v, 0);
            }
        }
        if (mode == IT_MODE_FLATMAP) {
            MValue* ac = m_object_find(h, it_key("ac"));
            MValue sub = ac ? *ac : M_UNDEFINED;
            if (it_is_object_like(sub)) {
                MValue subNm = it_slot_get(h, "an");
                int rc = it_step_catch(vm, sub, subNm, &v, &caught);
                if (rc == IT_STEP_DONE) { /* sub exhausted naturally */
                    it_slot_set(h, "ac", M_UNDEFINED);
                    continue;
                }
                if (rc == IT_STEP_THROW) {
                    it_slot_set(h, "st", m_number_value(2));
                    (void)m_iterator_close(vm, src, 1); /* finally: close source */
                    m_throw(vm, caught);
                }
                it_slot_set(h, "dp", m_number_value(0)); return iter_result(v, 0);
            }
        }
        int rc = it_step_catch(vm, src, nm, &v, &caught);
        if (rc == IT_STEP_DONE) {
            it_slot_set(h, "st", m_number_value(2));
            it_slot_set(h, "dp", m_number_value(0)); return iter_result(M_UNDEFINED, 1);
        }
        if (rc == IT_STEP_THROW) {
                it_slot_set(h, "st", m_number_value(2));
                m_throw(vm, caught);
            }

        if (mode == IT_MODE_MAP || mode == IT_MODE_FILTER) {
            MValue argv[2] = { v, m_number_value(ii) };
            int threw = 0;
            MValue r = m_call_absorbing_va(vm, cb, argv, 2, &threw);
            ii = ii + 1; /* the local too — a filter may loop several times within one next() */
            it_slot_set(h, "ii", m_number_value(ii));
            if (threw) {
                it_slot_set(h, "st", m_number_value(2));
                (void)m_iterator_close(vm, src, 1);
                m_throw(vm, r);
            }
            if (mode == IT_MODE_MAP) {
                it_slot_set(h, "dp", m_number_value(0));
                return iter_result(r, 0);
            }
            if (!m_truthy(r)) continue; /* filtered out */
            it_slot_set(h, "dp", m_number_value(0));
            return iter_result(v, 0);
        }
        if (mode == IT_MODE_FLATMAP) {
            MValue argv[2] = { v, m_number_value(ii) };
            int threw = 0;
            MValue mapped = m_call_absorbing_va(vm, cb, argv, 2, &threw);
            ii = ii + 1; /* keep the local in sync across outer steps */
            it_slot_set(h, "ii", m_number_value(ii));
            if (threw) {
                it_slot_set(h, "st", m_number_value(2));
                (void)m_iterator_close(vm, src, 1);
                m_throw(vm, mapped);
            }
            /* GetIteratorFlattenable(mapped, reject primitives): */
            if (!it_is_object_like(mapped)) {
                it_slot_set(h, "st", m_number_value(2));
                (void)m_iterator_close(vm, src, 1);
                m_throw_named(vm, "TypeError",
                              "Iterator.prototype.flatMap called on non-object");
            }
            int abr = 0;
            MValue iterSym = sym_boot_symbol(vm, "iterator");
            MValue method = m_get_absorbing(vm, mapped, iterSym, &abr);
            if (abr) {
                it_slot_set(h, "st", m_number_value(2));
                (void)m_iterator_close(vm, src, 1);
                m_throw(vm, method); /* the getter's exception wins */
            }
            MValue sub;
            if (method == M_UNDEFINED || method == M_NULL) {
                sub = mapped; /* next-only */
            } else if (!m_is_fn(method)) {
                char buf[240];
                snprintf(buf, sizeof buf,
                         "'%s' returned for property 'Symbol(Symbol.iterator)' of object '%s' is not a function",
                         m_str_utf8dup(m_value_string(method)),
                         m_str_utf8dup(m_inspect(vm, mapped)));
                it_slot_set(h, "st", m_number_value(2));
                (void)m_iterator_close(vm, src, 1);
                m_throw_named(vm, "TypeError", "%s", buf);
            } else {
                int threw2 = 0;
                MValue inner = m_call_absorbing_this0(vm, method, mapped,
                                                      &threw2);
                if (threw2) {
                    it_slot_set(h, "st", m_number_value(2));
                    (void)m_iterator_close(vm, src, 1);
                    m_throw(vm, inner);
                }
                sub = inner;
                if (!it_is_object_like(sub)) {
                    it_slot_set(h, "st", m_number_value(2));
                    (void)m_iterator_close(vm, src, 1);
                    m_throw_named(vm, "TypeError", "%s is not iterable",
                                  m_str_utf8dup(m_inspect(vm, mapped)));
                }
            }
            abr = 0;
            MValue subNm = m_get_absorbing(vm, sub,
                                           m_ptr_value(m_key_ascii("next")),
                                           &abr);
            if (abr) {
                it_slot_set(h, "st", m_number_value(2));
                (void)m_iterator_close(vm, src, 1);
                m_throw(vm, subNm);
            }
            it_slot_set(h, "ac", sub);
            it_slot_set(h, "an", subNm);
            continue;
        }
        m_fatal("internal: iterator helper mode %u", mode);
    }
}

static MValue native_iter_helper_return(VM* vm, MValue thisv, MValue* args,
                                        uint32_t argc) {
    (void)args; (void)argc; /* the argument is never forwarded */
    if (!m_is_obj(thisv) || !it_helper_of(m_as_obj(thisv)))
        it_throw_incompatible(vm, "Iterator Helper.prototype.return", thisv);
    MObject* h = m_as_obj(thisv);
    double st = m_as_double(it_helper_get(vm, h, "st", m_number_value(0)));
    if (st == 2) { /* completed */
        it_slot_set(h, "dp", m_number_value(0));
        return iter_result(M_UNDEFINED, 1);
    }
    /* generator law: a re-entrant return() while executing is a
     * TypeError (node: "Generator is already running") */
    if (m_as_double(it_helper_get(vm, h, "dp", m_number_value(0))) > 0)
        m_throw_named(vm, "TypeError", "Generator is already running");
    it_slot_set(h, "dp", m_number_value(1));
    /* NormalCompletion: close failures replace the completion, but the
     * generator completes regardless — the closes are absorbed here,
     * the helper seals itself, then the abrupt rethrows (spec:
     * IteratorClose NormalCompletion; the abrupt replaces the
     * completion; GeneratorValidate distinguishes executing) */
    int threw = 0;
    MValue abrupt = M_UNDEFINED;
    MValue* ac = m_object_find(h, it_key("ac"));
    MValue sub = (ac && it_is_object_like(*ac)) ? *ac : M_UNDEFINED;
    if (it_is_object_like(sub)) { /* copy before clearing the slot */
        it_slot_set(h, "ac", M_UNDEFINED);
        MValue r = m_iterator_close_absorbing(vm, sub, &threw);
        if (threw) abrupt = r;
        else if (!m_is_iter_done(r) && !it_is_object_like(r))
            abrupt = m_error_value(vm, "TypeError",
                                   "return called on non-object");
    }
    if (abrupt == M_UNDEFINED) {
        int threw2 = 0;
        MValue r = m_iterator_close_absorbing(vm, it_slot_get(h, "hs"),
                                              &threw2);
        if (threw2) abrupt = r;
        else if (!m_is_iter_done(r) && !it_is_object_like(r))
            abrupt = m_error_value(vm, "TypeError",
                                   "return called on non-object");
    }
    /* the generator is completed — the abrupt (if any) now travels */
    it_slot_set(h, "st", m_number_value(2));
    it_slot_set(h, "dp", m_number_value(0));
    if (abrupt != M_UNDEFINED)
        m_throw(vm, abrupt);
    return iter_result(M_UNDEFINED, 1);
}

/* — the terminals (forEach/some/every/find/reduce/toArray): eager
 * drains; natural exhaustion never closes; early exits close with
 * NormalCompletion; callback throws close with a throw completion
 * (the original error wins) — */
static void it_cb_or_close(VM* vm, MValue src, MValue cb) {
    if (!m_is_fn(cb)) {
        (void)m_iterator_close(vm, src, 1); /* swallow: original stands */
        it_throw_not_callable(vm, cb);
    }
}

static MValue it_raw_next_nm(VM* vm, MValue src) {
    return get_prop_key(vm, src, m_ptr_value(m_key_ascii("next")));
}

static MValue native_iter_for_each(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    MValue src = it_helper_this(vm, thisv, "forEach");
    MValue cb = argc > 0 ? args[0] : M_UNDEFINED;
    it_cb_or_close(vm, src, cb);
    MValue nm = it_raw_next_nm(vm, src);
    double idx = 0;
    for (;;) {
        MValue v, caught;
        int rc = it_step_catch(vm, src, nm, &v, &caught);
        if (rc == IT_STEP_DONE) return M_UNDEFINED;
        if (rc == IT_STEP_THROW) m_throw(vm, caught);
        MValue argv[2] = { v, m_number_value(idx) };
        int threw = 0;
        MValue r = m_call_absorbing_va(vm, cb, argv, 2, &threw);
        idx += 1;
        if (threw) {
            (void)m_iterator_close(vm, src, 1);
            m_throw(vm, r); /* the original exception wins */
        }
    }
}

static MValue native_iter_some_every(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc, int isSome) {
    MValue src = it_helper_this(vm, thisv, isSome ? "some" : "every");
    MValue cb = argc > 0 ? args[0] : M_UNDEFINED;
    it_cb_or_close(vm, src, cb);
    MValue nm = it_raw_next_nm(vm, src);
    double idx = 0;
    for (;;) {
        MValue v, caught;
        int rc = it_step_catch(vm, src, nm, &v, &caught);
        if (rc == IT_STEP_DONE)
            return isSome ? M_FALSE : M_TRUE;
        if (rc == IT_STEP_THROW) m_throw(vm, caught);
        MValue argv[2] = { v, m_number_value(idx) };
        int threw = 0;
        MValue r = m_call_absorbing_va(vm, cb, argv, 2, &threw);
        idx += 1;
        if (threw) {
            (void)m_iterator_close(vm, src, 1);
            m_throw(vm, r);
        }
        if (m_truthy(r) == (isSome ? 1 : 0)) {
            /* early exit — NormalCompletion close (close failures
             * propagate: an inner abrupt wins; a non-object inner
             * result → "return called on non-object") */
            it_close_normal(vm, src);
            return isSome ? M_TRUE : M_FALSE;
        }
    }
}
static MValue native_iter_some(VM* vm, MValue thisv, MValue* args,
                               uint32_t argc) {
    return native_iter_some_every(vm, thisv, args, argc, 1);
}
static MValue native_iter_every(VM* vm, MValue thisv, MValue* args,
                                uint32_t argc) {
    return native_iter_some_every(vm, thisv, args, argc, 0);
}

static MValue native_iter_find(VM* vm, MValue thisv, MValue* args,
                               uint32_t argc) {
    MValue src = it_helper_this(vm, thisv, "find");
    MValue cb = argc > 0 ? args[0] : M_UNDEFINED;
    it_cb_or_close(vm, src, cb);
    MValue nm = it_raw_next_nm(vm, src);
    double idx = 0;
    for (;;) {
        MValue v, caught;
        int rc = it_step_catch(vm, src, nm, &v, &caught);
        if (rc == IT_STEP_DONE) return M_UNDEFINED;
        if (rc == IT_STEP_THROW) m_throw(vm, caught);
        MValue argv[2] = { v, m_number_value(idx) };
        int threw = 0;
        MValue r = m_call_absorbing_va(vm, cb, argv, 2, &threw);
        idx += 1;
        if (threw) {
            (void)m_iterator_close(vm, src, 1);
            m_throw(vm, r);
        }
        if (m_truthy(r)) {
            it_close_normal(vm, src);
            return v;
        }
    }
}

static MValue native_iter_reduce(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    MValue src = it_helper_this(vm, thisv, "reduce");
    MValue cb = argc > 0 ? args[0] : M_UNDEFINED;
    it_cb_or_close(vm, src, cb);
    int hasInit = argc > 1;
    MValue nm = it_raw_next_nm(vm, src);
    double idx = 0;
    MValue acc;
    if (hasInit) {
        acc = args[1];
    } else {
        MValue v, caught;
        int rc = it_step_catch(vm, src, nm, &v, &caught);
        if (rc == IT_STEP_DONE)
            m_throw_named(vm, "TypeError",
                          "Reduce of a done iterator with no initial value");
        if (rc == IT_STEP_THROW) m_throw(vm, caught);
        acc = v;
        idx = 1;
    }
    for (;;) {
        MValue v, caught;
        int rc = it_step_catch(vm, src, nm, &v, &caught);
        if (rc == IT_STEP_DONE) return acc;
        if (rc == IT_STEP_THROW) m_throw(vm, caught);
        MValue argv[3] = { acc, v, m_number_value(idx) };
        int threw = 0;
        MValue r = m_call_absorbing_va(vm, cb, argv, 3, &threw);
        idx += 1;
        if (threw) {
            (void)m_iterator_close(vm, src, 1);
            m_throw(vm, r);
        }
        acc = r;
    }
}

static MValue native_iter_to_array(VM* vm, MValue thisv, MValue* args,
                                   uint32_t argc) {
    (void)args; (void)argc;
    MValue src = it_helper_this(vm, thisv, "toArray");
    MValue nm = it_raw_next_nm(vm, src);
    MArray* out = m_array_new();
    for (;;) {
        MValue v, caught;
        int rc = it_step_catch(vm, src, nm, &v, &caught);
        if (rc == IT_STEP_DONE) return m_arr_value(out);
        if (rc == IT_STEP_THROW) m_throw(vm, caught);
        m_array_set(out, out->len, v);
    }
}

/* %Iterator.prototype% [ @@dispose ] — GetMethod(obj, "return"); if
 * not undefined: Call(return, obj) with no argument, the result
 * discarded, no type check; the receiver may be any value. */
static MValue native_iter_dispose(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    (void)args; (void)argc;
    MValue retFn = M_UNDEFINED;
    if (it_is_object_like(thisv)) {
        int abr = 0;
        retFn = m_get_absorbing(vm, thisv,
                                m_ptr_value(m_key_ascii("return")),
                                &abr);
        if (abr) m_throw(vm, retFn); /* the getter's exception wins */
    }
    if (retFn == M_UNDEFINED || retFn == M_NULL) return M_UNDEFINED;
    if (!m_is_fn(retFn)) {
        char buf[240];
        snprintf(buf, sizeof buf,
                 "'%s' returned for property 'return' of object '%s' is not a function",
                 m_str_utf8dup(m_value_string(retFn)),
                 m_str_utf8dup(m_inspect(vm, thisv)));
        m_throw_named(vm, "TypeError", "%s", buf);
    }
    int threw = 0;
    MValue inner = m_call_absorbing_this0(vm, retFn, thisv, &threw);
    if (threw) m_throw(vm, inner); /* node: the inner throw propagates */
    /* the inner result is discarded — no type check (spec) */
    return M_UNDEFINED;
}

static const MNativeEntry kIteratorCtorNatives[] = {
    {"Iterator", native_iterator_abstract},
    {"get constructor", native_iterator_get_constructor},
    {"set constructor", native_iterator_set_constructor},
    {"get [Symbol.toStringTag]", native_iterator_get_tag},
    {"set [Symbol.toStringTag]", native_iterator_set_tag},
};
/* Iterator.concat(...items) — the spec's Iterator sequencing
 * (es-262). Items are validated eagerly at the call (object
 * + GetMethod, abrupt propagates raw); the OpenMethod is called
 * lazily — when iteration reaches the item — and each in-flight
 * inner record closes on every abrupt with swallow-whole (node 26
 * probed: next throw / non-object result / throwing done getter all
 * call return() exactly once, the original error wins). The consumer's
 * .return() closes the in-flight inner via the shared helper-return
 * arm (spec: the yield's return-completion → IteratorClose; an inner
 * return() throw replaces the completion — consumer.return() throws).
 * [[UnderlyingIterators]] stays empty; the result is an ordinary
 * %IteratorHelper% (instanceof Iterator ✓, no own name). */
static MValue native_iterator_concat(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    (void)thisv;
    MValue iterSym = sym_boot_symbol(vm, "iterator");
    MArray* its = m_array_new();
    MArray* mets = m_array_new();
    for (uint32_t i = 0; i < argc; i++) {
        MValue item = args[i];
        if (!spec_is_object(item))
            m_throw_named(vm, "TypeError",
                          "Iterator.concat called on non-object");
        MValue method = get_prop_key(vm, item, iterSym);
        if (method == M_UNDEFINED || method == M_NULL)
            m_throw_named(vm, "TypeError", "%s is not iterable",
                          m_str_utf8dup(m_inspect(vm, item)));
        if (!m_is_fn(method))
            m_throw_named(vm, "TypeError",
                "Iterator.concat item's Symbol.iterator is not a function");
        m_array_set(its, i, item);
        m_array_set(mets, i, method);
    }
    MObject* h = iter_helper_mint(vm, M_UNDEFINED, M_UNDEFINED,
                                  M_UNDEFINED, IT_MODE_CONCAT, 0);
    it_slot_set(h, "its", m_arr_value(its));
    it_slot_set(h, "mets", m_arr_value(mets));
    it_slot_set(h, "cn", m_number_value((double)argc));
    it_slot_set(h, "ci", m_number_value(0));
    return m_obj_value(h);
}

static const MNativeEntry kIteratorStaticsNatives[] = {
    {"from", native_iterator_from},
    {"concat", native_iterator_concat},
};
static const MNativeEntry kIteratorMethodsNatives[] = {
    {"reduce", native_iter_reduce},
    {"toArray", native_iter_to_array},
    {"forEach", native_iter_for_each},
    {"some", native_iter_some},
    {"every", native_iter_every},
    {"find", native_iter_find},
    {"map", native_iter_map},
    {"filter", native_iter_filter},
    {"take", native_iter_take},
    {"drop", native_iter_drop},
    {"flatMap", native_iter_flat_map},
    {"@@dispose", native_iter_dispose},
};
static const MNativeEntry kIterHelperMethodsNatives[] = {
    {"next", native_iter_helper_next},
    {"return", native_iter_helper_return},
};
static const MNativeEntry kWrapIterMethodsNatives[] = {
    {"next", native_wrap_iter_next},
    {"return", native_wrap_iter_return},
};

const MNativeEntry* m_iterator_ctor_natives(uint32_t* count) {
    *count = sizeof kIteratorCtorNatives / sizeof kIteratorCtorNatives[0];
    return kIteratorCtorNatives;
}
const MNativeEntry* m_iterator_statics_natives(uint32_t* count) {
    *count = sizeof kIteratorStaticsNatives / sizeof kIteratorStaticsNatives[0];
    return kIteratorStaticsNatives;
}
const MNativeEntry* m_iterator_methods_natives(uint32_t* count) {
    *count = sizeof kIteratorMethodsNatives / sizeof kIteratorMethodsNatives[0];
    return kIteratorMethodsNatives;
}
const MNativeEntry* m_iter_helper_methods_natives(uint32_t* count) {
    *count = sizeof kIterHelperMethodsNatives / sizeof kIterHelperMethodsNatives[0];
    return kIterHelperMethodsNatives;
}
const MNativeEntry* m_wrap_iter_methods_natives(uint32_t* count) {
    *count = sizeof kWrapIterMethodsNatives / sizeof kWrapIterMethodsNatives[0];
    return kWrapIterMethodsNatives;
}

/* — generator faces — the four methods that
 * live on the one shared Generator prototype; every face chains to it,
 * so gi.next === gj.next holds and a face's own name set stays empty
 * (node-true). The state machine itself is vm.c's m_gen_drive. */
static MValue native_gen_next(VM* vm, MValue thisv, MValue* args,
                               uint32_t argc) {
    struct MGenerator* g = m_gen_node_of(thisv);
    if (!g)
        m_throw_named(vm, "TypeError",
                      "Method Generator.prototype.next called on an "
                      "incompatible receiver (Mikro profile text)");
    return m_gen_drive(vm, g, M_GEN_NEXT,
                       argc ? args[0] : M_UNDEFINED);
}

static MValue native_gen_return(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    struct MGenerator* g = m_gen_node_of(thisv);
    if (!g)
        m_throw_named(vm, "TypeError",
                      "Method Generator.prototype.return called on an "
                      "incompatible receiver (Mikro profile text)");
    return m_gen_drive(vm, g, M_GEN_RET,
                       argc ? args[0] : M_UNDEFINED);
}

static MValue native_gen_throw(VM* vm, MValue thisv, MValue* args,
                                uint32_t argc) {
    struct MGenerator* g = m_gen_node_of(thisv);
    if (!g)
        m_throw_named(vm, "TypeError",
                      "Method Generator.prototype.throw called on an "
                      "incompatible receiver (Mikro profile text)");
    return m_gen_drive(vm, g, M_GEN_THROW,
                       argc ? args[0] : M_UNDEFINED);
}

static MValue native_gen_self(VM* vm, MValue thisv, MValue* args,
                               uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    return thisv; /* @@iterator answers the receiver, always (spec §27.5.3) */
}

/* — the async faces : MREG_GEN_METHODS entries 4..7.
 * Every call mints a promise, queues the request, and returns the
 * promise synchronously — the body's arms settle it (vm.h's
 * m_gen_adrive state machine). */
/* — spec §27.6.3.5 AsyncGeneratorEnqueue: a bad `this` is not a
 * synchronous throw — the returned promise rejects with a fresh
 * TypeError. Node probe: next/return/throw on any non-async-generator
 * receiver return a rejected promise ("[AsyncGenerator].prototype.*
 * called on incompatible receiver"). §27.6.3.8 / §27.5.3: the
 * @@iterator/@@asyncIterator self methods return the receiver itself,
 * unconditionally — no brand check. */
static MValue rejected_promise_typeerror(VM* vm, const char* msg) {
    MPromise* rej = m_promise_new();
    m_promise_settle(vm, rej, 2, m_error_value(vm, "TypeError", msg));
    return m_promise_value(rej);
}

static MValue native_gen_anext(VM* vm, MValue thisv, MValue* args,
                                uint32_t argc) {
    struct MGenerator* g = m_gen_node_of(thisv);
    if (!g || !m_gen_is_async(g))
        return rejected_promise_typeerror(vm,
            "Method [AsyncGenerator].prototype.next called on "
            "incompatible receiver");
    return m_gen_adrive(vm, g, M_GEN_NEXT,
                        argc ? args[0] : M_UNDEFINED);
}

static MValue native_gen_areturn(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    struct MGenerator* g = m_gen_node_of(thisv);
    if (!g || !m_gen_is_async(g))
        return rejected_promise_typeerror(vm,
            "Method [AsyncGenerator].prototype.return called on "
            "incompatible receiver");
    return m_gen_adrive(vm, g, M_GEN_RET,
                        argc ? args[0] : M_UNDEFINED);
}

static MValue native_gen_athrow(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    struct MGenerator* g = m_gen_node_of(thisv);
    if (!g || !m_gen_is_async(g))
        return rejected_promise_typeerror(vm,
            "Method [AsyncGenerator].prototype.throw called on "
            "incompatible receiver");
    return m_gen_adrive(vm, g, M_GEN_THROW,
                        argc ? args[0] : M_UNDEFINED);
}

static MValue native_gen_async_self(VM* vm, MValue thisv, MValue* args,
                                     uint32_t argc) {
    (void)vm; (void)args; (void)argc;
    return thisv; /* @@asyncIterator answers the receiver, always (spec §27.6.3.8) */
}

static const MNativeEntry kGenMethodNatives[] = {
    {"generatorNext", native_gen_next},
    {"generatorReturn", native_gen_return},
    {"generatorThrow", native_gen_throw},
    {"generatorSelf", native_gen_self},
    {"generatorANext", native_gen_anext},
    {"generatorAReturn", native_gen_areturn},
    {"generatorAThrow", native_gen_athrow},
    {"generatorASelf", native_gen_async_self},
};

const MNativeEntry* m_gen_method_natives(uint32_t* count) {
    *count = sizeof kGenMethodNatives / sizeof kGenMethodNatives[0];
    return kGenMethodNatives;
}

/* — GC integration (gc.h): object.c's finalizers + root sets — */

static void fin_object(void* self) {
    MObject* o = self;
    if (o->props) m_external_sub((size_t)o->cap * sizeof(MProp));
    if (o->accs) m_external_sub((size_t)o->accCap * sizeof(MAccessor));
    free(o->props);
    free(o->accs);
}

static void fin_array(void* self) {
    MArray* a = self;
    if (a->items) m_external_sub((size_t)a->cap * sizeof(MValue));
    free(a->items);
}

static void fin_arraybuffer(void* self) {
    MArrayBuffer* b = self;
    if (b->bytes) sExternalBytes -= b->byteLength;
    free(b->bytes);
}

static void fin_set(void* self) {
    MSet* s = self;
    if (s->items) m_external_sub((size_t)s->cap * (sizeof(MValue) + 2 * sizeof(uint32_t)));
    if (s->idx) m_external_sub((size_t)s->idxCap * sizeof(uint32_t));
    free(s->items);
    free(s->hashes);
    free(s->idx);
    free(s->seqs);
}

static void fin_map(void* self) {
    MMap* m = self;
    if (m->keys) m_external_sub((size_t)m->cap * (2 * sizeof(MValue) + 2 * sizeof(uint32_t)));
    if (m->idx) m_external_sub((size_t)m->idxCap * sizeof(uint32_t));
    free(m->keys);
    free(m->vals);
    free(m->hashes);
    free(m->idx);
    free(m->seqs);
}

static void fin_symbol(void* self) {
    MSymbol* s = self;
    if (s->desc) m_external_sub(strlen(s->desc) + 1);
    free(s->desc);
}

static void roots_object(void) {
    /* the Symbol.for registry: interned forever by spec (Symbol.for
     * must not forget); the registry nodes and their descs stay live */
    for (SymReg* r = sSymReg; r; r = r->next) gc_mark_any(r->sym);
    /* tentative-unhandled promises live between the rejection and the
     * quiescence drain; the drain reads their nodes and values */
    for (MUnhandled* u = sUnhandledHead; u; u = u->next)
        if (u->p) gc_mark_any(u->p);
    /* the in-flight capability: its box is written by the executor
     * during Construct() and must stay reachable across user code */
    if (sCapInflight) gc_mark_any(sCapInflight);
    /* the shared RegExp methods proto (OP_NEW_REGEXP plants it on every
     * literal): a C-cached node, root-held */
    MObject* rp = shared_regexp_proto(NULL);
    if (rp) gc_mark_any(rp);
}

void object_gc_boot(void) {
    gc_set_finalizer(GC_OBJ, fin_object);
    gc_set_finalizer(GC_ARR, fin_array);
    gc_set_finalizer(GC_ARRAYBUFFER, fin_arraybuffer);
    gc_set_finalizer(GC_SET, fin_set);
    gc_set_finalizer(GC_MAP, fin_map);
    gc_set_finalizer(GC_SYMBOL, fin_symbol);
    /* the weak-edges tier — tracers, the unlink finalizer, the
     * roots (keep-alive targets + queued deliveries) and the post-mark
     * observer (the whole tier hangs off this one hook) */
    gc_set_tracer(GC_WREF, trace_wref);
    gc_set_tracer(GC_FREG, trace_freg);
    gc_set_finalizer(GC_WREF, fin_wref);
    gc_add_roots(roots_weak);
    gc_set_post_mark(weakref_post_mark);
    gc_add_roots(roots_object);
    gc_add_roots(roots_jobs);
    gc_add_roots(m_key_intern_roots); /* the interned key tier (value.c) */
}
