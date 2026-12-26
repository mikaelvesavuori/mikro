/* obj-mapset.c — the container tier (Map/Set instances, the native
 * constructors and receiver-facing methods, the ES2025 Set methods,
 * the AddEntriesFromIterable law, WeakMap/WeakSet, the WeakRef tier
 * faces the GC roots mark, the node-byte-matched refusal texts),
 * split from object.c (the strata table); the corpus byte-diff pins
 * behavior. Shared cross-stratum helpers live in object-internal.h. */
#include "object.h"
#include "object-internal.h"
#include "gc.h"
#include "codec.h"
#include "vm.h"
#include "host.h"
#include <math.h>
#include <strings.h>

/* the SameValueZero law (defined with the Set tier) */
static int m_svz_eq(MValue a, MValue b);


MMap* m_map_new(void) {
    MMap* mp = gc_alloc(GC_MAP, sizeof *mp);
    if (!mp) m_fatal("out of memory");
    mp->len = 0;
    mp->cap = 8;
    mp->weak = 0;
    mp->keys = malloc(mp->cap * sizeof(MValue));
    mp->vals = malloc(mp->cap * sizeof(MValue));
    mp->hashes = malloc(mp->cap * sizeof(uint32_t));
    m_external_add((size_t)mp->cap * (2 * sizeof(MValue) + sizeof(uint32_t)));
    mp->idx = NULL;
    mp->idxCap = 0;
    mp->seqs = malloc(mp->cap * sizeof(uint32_t));
    mp->seqNext = 0;
    m_external_add((size_t)mp->cap * sizeof(uint32_t));
    if (!mp->keys || !mp->vals || !mp->hashes || !mp->seqs) m_fatal("out of memory");
    mp->proto = NULL;
    mp->protoV = M_UNDEFINED; /* the runtime wire — unset */
    return mp;
}

uint32_t m_map_len(const MMap* mp) { return mp->len; }

/* SameValueZero-consistent hash: strings by content, numbers with the
 * svz normalizations (+0 === -0, one canonical NaN), everything else by
 * word — the word compare mirrors m_svz_eq's final `a == b` branch, so
 * hash equality never splits a pair svz considers equal. */
static uint32_t m_svz_hash(MValue v) {
    if (m_is_string(v)) return m_string_hash(m_as_string(v));
    if (m_is_number(v)) {
        double d = m_as_double(v);
        uint64_t u;
        if (isnan(d)) u = 0x7ff8000000000000ull; /* all NaNs one bucket */
        else if (d == 0.0) u = 0;                 /* +0 and -0 one bucket */
        else memcpy(&u, &d, sizeof u);
        uint32_t h = (uint32_t)(u >> 32) ^ (uint32_t)u;
        h *= 16777619u;
        return h ? h : 1;
    }
    uint64_t w = (uint64_t)v;
    uint32_t h = (uint32_t)(w >> 32) ^ (uint32_t)w;
    h *= 16777619u;
    return h ? h : 1;
}

int m_map_find(const MMap* mp, MValue key) {
    if (mp->idx) {
        uint32_t mask = mp->idxCap - 1;
        uint32_t h = m_svz_hash(key);
        uint32_t p = h & mask;
        uint32_t step = (h | 1u) & mask;
        for (;;) {
            uint32_t e = mp->idx[p];
            if (!e) return -1; /* open addressing: empty slot ends the run */
            if (mp->hashes[e - 1] == h && m_svz_eq(mp->keys[e - 1], key))
                return (int)(e - 1);
            p = (p + step) & mask;
        }
    }
    for (uint32_t i = 0; i < mp->len; i++)
        if (m_svz_eq(mp->keys[i], key)) return (int)i;
    return -1;
}

MValue m_map_get(const MMap* mp, MValue key) {
    int i = m_map_find(mp, key);
    return i >= 0 ? mp->vals[i] : M_UNDEFINED;
}

/* (re)build the open-addressing index over the entry arrays */
static void map_index_rebuild(MMap* mp) {
    if (mp->len < 8) { /* dropped below the threshold: retire the index,
                        * its slots now point at shifted entries */
        if (mp->idx) {
            m_external_sub((size_t)mp->idxCap * sizeof(uint32_t));
            free(mp->idx);
            mp->idx = NULL;
            mp->idxCap = 0;
        }
        return;
    }
    uint32_t want = 32;
    while (want < mp->len * 2) want *= 2;
    if (want != mp->idxCap) {
        if (mp->idx) m_external_sub((size_t)mp->idxCap * sizeof(uint32_t));
        free(mp->idx);
        mp->idx = malloc(want * sizeof(uint32_t));
        if (!mp->idx) m_fatal("out of memory");
        m_external_add((size_t)want * sizeof(uint32_t));
        mp->idxCap = want;
    }
    memset(mp->idx, 0, mp->idxCap * sizeof(uint32_t));
    uint32_t mask = mp->idxCap - 1;
    for (uint32_t i = 0; i < mp->len; i++) {
        uint32_t h = mp->hashes[i];
        uint32_t p = h & mask;
        uint32_t step = (h | 1u) & mask;
        while (mp->idx[p]) p = (p + step) & mask;
        mp->idx[p] = i + 1;
    }
}

void m_map_set(MMap* mp, MValue key, MValue v) {
    /* spec Map set (and the container ctor): -0 is stored as +0 */
    if (m_is_number(key) && m_as_double(key) == 0.0 && signbit(m_as_double(key)))
        key = m_number_value(0.0);
    int i = m_map_find(mp, key);
    if (i >= 0) {
        mp->vals[i] = v;
        return;
    }
    if (mp->len == mp->cap) {
        uint32_t oldCap = mp->cap;
        mp->cap *= 2;
        mp->keys = realloc(mp->keys, mp->cap * sizeof(MValue));
        mp->vals = realloc(mp->vals, mp->cap * sizeof(MValue));
        mp->hashes = realloc(mp->hashes, mp->cap * sizeof(uint32_t));
        mp->seqs = realloc(mp->seqs, mp->cap * sizeof(uint32_t));
        m_external_add((size_t)(mp->cap - oldCap) *
                       (2 * sizeof(MValue) + 2 * sizeof(uint32_t)));
        if (!mp->keys || !mp->vals || !mp->hashes || !mp->seqs) m_fatal("out of memory");
    }
    uint32_t h = m_svz_hash(key);
    mp->keys[mp->len] = key;
    mp->hashes[mp->len] = h;
    mp->vals[mp->len] = v;
    mp->seqs[mp->len] = ++mp->seqNext;
    mp->len++;
    if (!mp->idx && mp->len >= 8) {
        map_index_rebuild(mp);
    } else if (mp->idx && mp->len * 2 >= mp->idxCap) {
        map_index_rebuild(mp);
    } else if (mp->idx) {
        uint32_t mask = mp->idxCap - 1;
        uint32_t p = h & mask;
        uint32_t step = (h | 1u) & mask;
        while (mp->idx[p]) p = (p + step) & mask;
        mp->idx[p] = mp->len; /* the new entry is len-1; stored as +1 */
    }
}

int m_map_delete(MMap* mp, MValue key) {
    int i = m_map_find(mp, key);
    if (i < 0) return 0;
    memmove(mp->keys + i, mp->keys + i + 1, (mp->len - i - 1) * sizeof(MValue));
    memmove(mp->vals + i, mp->vals + i + 1, (mp->len - i - 1) * sizeof(MValue));
    memmove(mp->hashes + i, mp->hashes + i + 1, (mp->len - i - 1) * sizeof(uint32_t));
    memmove(mp->seqs + i, mp->seqs + i + 1, (mp->len - i - 1) * sizeof(uint32_t));
    mp->len--;
    map_index_rebuild(mp); /* entry slots shifted: rebuild grounds truth */
    return 1;
}

void m_map_clear(MMap* mp) {
    mp->len = 0;
    if (mp->idx) memset(mp->idx, 0, mp->idxCap * sizeof(uint32_t));
}

/* — Set instances — */

MSet* m_set_new(void) {
    MSet* s = gc_alloc(GC_SET, sizeof *s);
    if (!s) m_fatal("out of memory");
    s->len = 0;
    s->cap = 8;
    s->items = malloc(s->cap * sizeof(MValue));
    s->hashes = malloc(s->cap * sizeof(uint32_t));
    m_external_add((size_t)s->cap * (sizeof(MValue) + sizeof(uint32_t)));
    s->idx = NULL;
    s->idxCap = 0;
    s->seqs = malloc(s->cap * sizeof(uint32_t));
    s->seqNext = 0;
    m_external_add((size_t)s->cap * sizeof(uint32_t));
    if (!s->items || !s->hashes || !s->seqs) m_fatal("out of memory");
    s->weak = 0;
    s->proto = NULL;
    s->protoV = M_UNDEFINED; /* the runtime wire — unset */
    return s;
}

uint32_t m_set_len(const MSet* s) { return s->len; }

MValue m_set_at(const MSet* s, uint32_t i) {
    return i < s->len ? s->items[i] : M_UNDEFINED;
}

/* SameValueZero: numbers compare by IEEE (NaN equal, -0 == +0), everything
 * else by word (tags make null/undefined/true/false/ptr compare right). */
static int m_svz_eq(MValue a, MValue b) {
    if (m_is_string(a) && m_is_string(b))
        return m_string_eq(m_as_string(a), m_as_string(b)); /* content, not heap identity */
    if (m_is_number(a) && m_is_number(b)) {
        double x = m_as_double(a), y = m_as_double(b);
        if (isnan(x) && isnan(y)) return 1;
        return x == y;
    }
    return a == b;
}

int m_set_has(const MSet* s, MValue v) {
    if (s->idx) {
        uint32_t mask = s->idxCap - 1;
        uint32_t h = m_svz_hash(v);
        uint32_t p = h & mask;
        uint32_t step = (h | 1u) & mask;
        for (;;) {
            uint32_t e = s->idx[p];
            if (!e) return 0;
            if (s->hashes[e - 1] == h && m_svz_eq(s->items[e - 1], v))
                return 1;
            p = (p + step) & mask;
        }
    }
    for (uint32_t i = 0; i < s->len; i++)
        if (m_svz_eq(s->items[i], v)) return 1;
    return 0;
}

static void set_index_rebuild(MSet* s) {
    if (s->len < 8) {
        if (s->idx) {
            m_external_sub((size_t)s->idxCap * sizeof(uint32_t));
            free(s->idx);
            s->idx = NULL;
            s->idxCap = 0;
        }
        return;
    }
    uint32_t want = 32;
    while (want < s->len * 2) want *= 2;
    if (want != s->idxCap) {
        if (s->idx) m_external_sub((size_t)s->idxCap * sizeof(uint32_t));
        free(s->idx);
        s->idx = malloc(want * sizeof(uint32_t));
        if (!s->idx) m_fatal("out of memory");
        m_external_add((size_t)want * sizeof(uint32_t));
        s->idxCap = want;
    }
    memset(s->idx, 0, s->idxCap * sizeof(uint32_t));
    uint32_t mask = s->idxCap - 1;
    for (uint32_t i = 0; i < s->len; i++) {
        uint32_t h = s->hashes[i];
        uint32_t p = h & mask;
        uint32_t step = (h | 1u) & mask;
        while (s->idx[p]) p = (p + step) & mask;
        s->idx[p] = i + 1;
    }
}

int m_set_add(MSet* s, MValue v) {
    /* spec Set add (and the container ctor): -0 is stored as +0 */
    if (m_is_number(v) && m_as_double(v) == 0.0 && signbit(m_as_double(v)))
        v = m_number_value(0.0);
    if (m_set_has(s, v)) return 0;
    if (s->len == s->cap) {
        uint32_t oldCap = s->cap;
        s->cap *= 2;
        s->items = realloc(s->items, s->cap * sizeof(MValue));
        s->hashes = realloc(s->hashes, s->cap * sizeof(uint32_t));
        s->seqs = realloc(s->seqs, s->cap * sizeof(uint32_t));
        m_external_add((size_t)(s->cap - oldCap) *
                       (sizeof(MValue) + 2 * sizeof(uint32_t)));
        if (!s->items || !s->hashes || !s->seqs) m_fatal("out of memory");
    }
    uint32_t h = m_svz_hash(v);
    s->items[s->len] = v;
    s->hashes[s->len] = h;
    s->seqs[s->len] = ++s->seqNext;
    s->len++;
    if (!s->idx && s->len >= 8) {
        set_index_rebuild(s);
    } else if (s->idx && s->len * 2 >= s->idxCap) {
        set_index_rebuild(s);
    } else if (s->idx) {
        uint32_t mask = s->idxCap - 1;
        uint32_t p = h & mask;
        uint32_t step = (h | 1u) & mask;
        while (s->idx[p]) p = (p + step) & mask;
        s->idx[p] = s->len; /* the new item is len-1; stored as +1 */
    }
    return 1;
}

int m_set_delete(MSet* s, MValue v) {
    if (s->idx) {
        uint32_t mask = s->idxCap - 1;
        uint32_t h = m_svz_hash(v);
        uint32_t p = h & mask;
        uint32_t step = (h | 1u) & mask;
        int at = -1;
        for (;;) {
            uint32_t e = s->idx[p];
            if (!e) return 0;
            if (s->hashes[e - 1] == h && m_svz_eq(s->items[e - 1], v)) {
                at = (int)(e - 1);
                break;
            }
            p = (p + step) & mask;
        }
        memmove(s->items + at, s->items + at + 1,
                (s->len - at - 1) * sizeof(MValue));     /* keeps order */
        memmove(s->hashes + at, s->hashes + at + 1,
                (s->len - at - 1) * sizeof(uint32_t));
        memmove(s->seqs + at, s->seqs + at + 1,
                (s->len - at - 1) * sizeof(uint32_t));
        s->len--;
        set_index_rebuild(s);
        return 1;
    }
    for (uint32_t i = 0; i < s->len; i++)
        if (m_svz_eq(s->items[i], v)) {
            memmove(s->items + i, s->items + i + 1,
                    (s->len - i - 1) * sizeof(MValue));   /* keeps order */
            memmove(s->hashes + i, s->hashes + i + 1,
                    (s->len - i - 1) * sizeof(uint32_t));
            memmove(s->seqs + i, s->seqs + i + 1,
                    (s->len - i - 1) * sizeof(uint32_t));
            s->len--;
            return 1;
        }
    return 0;
}

void m_set_clear(MSet* s) {
    s->len = 0;
    if (s->idx) memset(s->idx, 0, s->idxCap * sizeof(uint32_t));
}

MString* m_inspect(VM* vm, MValue v) {
    Inspect is = {0};
    is.cap = 64;
    is.buf = malloc(is.cap);
    if (!is.buf) m_fatal("out of memory");
    inspect_value(vm, &is, v, 0);
    MString* out = m_string_new(is.buf, (uint32_t)is.len);
    free(is.buf);
    return out;
}


/* — native helpers — */

/* — Set: the native constructor and the receiver-facing methods — */

/* — the AddEntriesFromIterable law — shared by the Map and
 * Set ctors' iterable paths. The caller mints the target (the fresh
 * container) and Gets the adder (Get(target, "set"/"add")) before this
 * runs: a non-callable adder is a TypeError and the source is never
 * consumed; an adder getter that throws propagates with identity.
 * isMap selects the pair law — entry must be an Object ("Iterator
 * value %s is not an entry object" + close), Get(entry, "0")/Get(
 * entry, "1") with close-on-abrupt, 2-arg Call — vs the raw law: the
 * entry passes as-is (primitives included), 1-arg Call, no Gets.
 * Node-probed abrupt laws: next() abrupt, a non-object iterator
 * record, and done/value accessor abrupts propagate raw with no
 * close; entry Gets and the adder call close the iterator
 * (combinator_iter_close — zero-arg return(), outcome swallowed;
 * the outer abrupt wins whenever the close itself throws or returns
 * non-object). */
static void container_add_entries(VM* vm, MValue target, MValue src,
                                  MValue adder, int isMap) {
    MValue iterSym = iter_boot_symbol(vm);
    MValue method = get_prop_key(vm, src, iterSym);
    if (method == M_UNDEFINED || method == M_NULL)
        m_throw_named(vm, "TypeError", "%s", iter_refusal_text(vm, src));
    if (!m_is_fn(method))
        m_throw_named(vm, "TypeError",
                      "The value of Symbol.iterator is not a function");
    int mthrew = 0;
    MValue it = m_call_absorbing_this0(vm, method, src, &mthrew);
    if (mthrew)
        m_throw(vm, it);
    if (!spec_is_object(it))
        m_throw_named(vm, "TypeError",
                      "Result of the Symbol.iterator method is not an object");
    MValue nextK = m_ptr_value(m_string_ascii("next"));
    for (;;) {
        MValue nextFn = get_prop_key(vm, it, nextK);
        if (!m_is_fn(nextFn))
            m_throw_named(vm, "TypeError",
                          "Iterator next is not a function");
        int nrthrew = 0;
        MValue res = m_call_absorbing_this0(vm, nextFn, it, &nrthrew);
        if (nrthrew)
            m_throw(vm, res);
        if (!spec_is_object(res))
            m_throw_named(vm, "TypeError",
                          "Iterator result %s is not an object",
                          m_str_utf8dup(m_inspect(vm, res)));
        /* IteratorComplete — abrupt rejects raw, no close (node) */
        int dthrew = 0;
        MValue doneV = read_prop_absorbing(vm, res, "done", &dthrew);
        if (dthrew)
            m_throw(vm, doneV);
        if (m_truthy(doneV))
            return;
        /* IteratorValue — abrupt rejects raw, no close (node) */
        int vthrew = 0;
        MValue kValue = read_prop_absorbing(vm, res, "value", &vthrew);
        if (vthrew)
            m_throw(vm, kValue);
        if (!isMap) {
            /* the raw law: exactly one argument, the entry as-is */
            int athrew = 0;
            MValue status = m_call_absorbing_this1(vm, adder, target,
                                                   kValue, &athrew);
            if (athrew) {
                combinator_iter_close(vm, it);
                m_throw(vm, status);
            }
            continue;
        }
        if (!spec_is_object(kValue)) {
            combinator_iter_close(vm, it);
            m_throw_named(vm, "TypeError",
                          "Iterator value %s is not an entry object",
                          m_str_utf8dup(m_inspect(vm, kValue)));
        }
        /* Get(entry, "0")/Get(entry, "1") — abrupt → close + propagate
         * with identity (the absorb envelope keeps the raw error) */
        int kthrew = 0;
        MValue k = read_prop_absorbing(vm, kValue, "0", &kthrew);
        if (kthrew) {
            combinator_iter_close(vm, it);
            m_throw(vm, k);
        }
        int vthrew2 = 0;
        MValue v = read_prop_absorbing(vm, kValue, "1", &vthrew2);
        if (vthrew2) {
            combinator_iter_close(vm, it);
            m_throw(vm, v);
        }
        int athrew = 0;
        MValue status = m_call_absorbing_this2(vm, adder, target, k, v,
                                               &athrew);
        if (athrew) {
            combinator_iter_close(vm, it);
            m_throw(vm, status);
        }
    }
}

static MValue native_set_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    MSet* st = m_set_new();
    MValue target = m_set_value(st);
    if (argc == 0 || args[0] == M_UNDEFINED) return target;
    /* spec's IteratorDefinition step: a null iterable is the empty
     * container (byte-probe: new Set(null).size === 0) */
    if (args[0] == M_NULL) return target;
    MValue src = args[0];
    /* the adder: Get(set, "add") before the source is consumed —
     * non-callable → TypeError, a throwing getter propagates raw */
    int athrew = 0;
    MValue adder = read_prop_absorbing(vm, target, "add", &athrew);
    if (athrew)
        m_throw(vm, adder);
    if (!m_is_fn(adder))
        m_throw_named(vm, "TypeError",
                      "'add' returned for property 'add' of object is not a function");
    container_add_entries(vm, target, src, adder, 0);
    return target;
}

static MSet* require_set(VM* vm, MValue thisv, const char* method) {
    if (!m_is_set(thisv) || m_as_set(thisv)->weak)
        m_throw_named(vm, "TypeError",
                      "Method Set.prototype.%s called on incompatible receiver",
                      method);
    return m_as_set(thisv);
}

/* node checks the internal slot WeakSetData / WeakMapData — a strong
 * Set/Map is not enough, and a non-container is a loud TypeError.
 * The strong natives take the contrapositive (weak slot rejected);
 * these two require it. */
static MSet* require_weakset(VM* vm, MValue thisv, const char* method) {
    if (!m_is_set(thisv) || !m_as_set(thisv)->weak)
        m_throw_named(vm, "TypeError",
                      "Method WeakSet.prototype.%s called on incompatible receiver",
                      method);
    return m_as_set(thisv);
}

static MMap* require_weakmap(VM* vm, MValue thisv, const char* method) {
    if (!m_is_map(thisv) || !m_as_map(thisv)->weak)
        m_throw_named(vm, "TypeError",
                      "Method WeakMap.prototype.%s called on incompatible receiver",
                      method);
    return m_as_map(thisv);
}

static MMap* require_map(VM* vm, MValue thisv, const char* method);

/* the container iterator faces — Set keys/values/
 * entries and the forEach laws for both containers.
 * Node's identity laws hold exactly:
 * Set keys === values === @@iterator, Map @@iterator === entries
 * (the alias pass runs in vm.c after the plants). Iterator kinds
 * ride MREG_ITER_BUILTINS: setFacesNext is the set's values next
 * (kind 3), setEntriesNext yields [v,v] pairs (8), mapKeysNext the
 * bare keys (9), mapValsNext the bare values (10); the setters
 * mint through the shared iter_mint front door. */
static MValue native_set_keys(VM* vm, MValue thisv, MValue* args,
                              uint32_t argc) {
    (void)args; (void)argc;
    require_set(vm, thisv, "keys");
    return m_obj_value(iter_mint(vm, thisv, 3, 0));
}

static MValue native_set_entries(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    (void)args; (void)argc;
    require_set(vm, thisv, "entries");
    return m_obj_value(iter_mint(vm, thisv, 3, 1));
}

static MValue native_set_forEach(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    MSet* st = require_set(vm, thisv, "forEach");
    MValue cb = argc >= 1 ? args[0] : M_UNDEFINED;
    require_callback(vm, cb);
    MValue thisArg = argc >= 2 ? args[1] : M_UNDEFINED;
    /* spec 24.2.3.6 Set.prototype.forEach: the insertion-order law —
     * see native_map_forEach for the stamp-driven walk */
    uint32_t next = 1;
    for (;;) {
        uint32_t found = UINT32_MAX;
        uint32_t foundSeq = UINT32_MAX;
        for (uint32_t i = 0; i < st->len; i++) {
            uint32_t s = st->seqs[i];
            if (s >= next && s < foundSeq) { foundSeq = s; found = i; }
        }
        if (found == UINT32_MAX) break;
        next = foundSeq + 1;
        MValue v = st->items[found];
        MValue cargs[3] = { v, v, thisv };
        m_call_value(vm, cb, thisArg, cargs, 3);
    }
    return M_UNDEFINED;
}

static MValue native_map_forEach(VM* vm, MValue thisv, MValue* args,
                                 uint32_t argc) {
    MMap* mp = require_map(vm, thisv, "forEach");
    MValue cb = argc >= 1 ? args[0] : M_UNDEFINED;
    require_callback(vm, cb);
    MValue thisArg = argc >= 2 ? args[1] : M_UNDEFINED;
    /* spec 24.1.3.7 Map.prototype.forEach: iterate the entries in
     * insertion order, skipping entries deleted before their turn is
     * reached; entries appended during the callback are visited too.
     * The seqs stamp is the entry identity the dense array loses on
     * delete-compaction. */
    uint32_t next = 1; /* stamps mint from 1 */
    for (;;) {
        uint32_t found = UINT32_MAX;
        uint32_t foundSeq = UINT32_MAX;
        for (uint32_t i = 0; i < mp->len; i++) {
            uint32_t s = mp->seqs[i];
            if (s >= next && s < foundSeq) { foundSeq = s; found = i; }
        }
        if (found == UINT32_MAX) break;
        next = foundSeq + 1;
        MValue cargs[3] = { mp->vals[found], mp->keys[found], thisv };
        m_call_value(vm, cb, thisArg, cargs, 3);
    }
    return M_UNDEFINED;
}


static MValue native_set_add(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MSet* st = require_set(vm, thisv, "add");
    if (argc == 0)
        m_throw_named(vm, "TypeError", "Set.prototype.add requires an argument");
    m_set_add(st, args[0]);
    return thisv; /* per spec: add returns the set */
}

static MValue native_set_has(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MSet* st = require_set(vm, thisv, "has");
    if (argc == 0) return M_FALSE;
    return m_set_has(st, args[0]) ? M_TRUE : M_FALSE;
}

static MValue native_set_delete(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MSet* st = require_set(vm, thisv, "delete");
    if (argc == 0) return M_FALSE;
    return m_set_delete(st, args[0]) ? M_TRUE : M_FALSE;
}

static MValue native_set_clear(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MSet* st = require_set(vm, thisv, "clear");
    m_set_clear(st);
    return M_UNDEFINED;
}

/* — the ES2025 Set methods : union / intersection /
 * difference / symmetricDifference / isSubsetOf / isSupersetOf /
 * isDisjointFrom. The argument contract is the spec's GetSetRecord —
 * Type(x) is Object; Get(x, "size") ToNumber'd (NaN → TypeError),
 * ToIntegerOrInfinity'd; GetMethod(x, "has") and GetMethod(x, "keys")
 * — both required callable, in that order, validated eagerly in every
 * method. Membership through the record calls Call(has, SetObject, v)
 * and tests ToBoolean. Iteration happens through Call(keys,
 * SetObject) + the iterator protocol. All errors probe-pinned
 * against node 26. Size short-circuits (no user-code calls):
 * isSubsetOf false when this.size > other.size; isSupersetOf false
 * when this.size < other.size; isDisjointFrom iterates other (no
 * short-circuit); iterating the smaller side keeps intersection
 * proportional to min(this, other). */
typedef struct {
    MValue obj;
    double size;
    MValue hasFn;
    MValue keysFn;
} SetLike;

static int set_is_spec_object(MValue v) {
    return m_is_obj(v) || m_is_arr(v) || m_is_fn(v) || m_is_map(v) ||
           m_is_set(v) || m_is_buffer(v) || m_is_arraybuffer(v) ||
           m_is_typedarray(v) || m_is_dataview(v) || m_is_promise(v) ||
           m_is_date(v) || m_is_hash(v) || m_is_cipher(v);
}

static SetLike set_like_record(VM* vm, MValue arg, const char* method) {
    SetLike sl;
    if (!set_is_spec_object(arg))
        m_throw_named(vm, "TypeError",
                      "Set.prototype.%s argument must be an object", method);
    MValue sizeV = get_prop_key(vm, arg,
                                m_ptr_value(m_string_new("size", 4)));
    double size = m_to_number_value(vm, sizeV); /* ToNumber (symbols throw) */
    if (isnan(size))
        m_throw_named(vm, "TypeError", "The .size property is NaN");
    if (size == INFINITY) size = 9007199254740992.0;
    else if (size == -INFINITY) size = -9007199254740992.0;
    else if (size > 0) size = trunc(size);
    else if (size < 0) size = ceil(size); /* ToIntegerOrInfinity, toward zero */
    else size = 0;
    MValue has = get_prop_key(vm, arg, m_ptr_value(m_string_new("has", 3)));
    if (!m_is_fn(has))
        m_throw_named(vm, "TypeError", "string \"has\" is not a function");
    MValue keys = get_prop_key(vm, arg, m_ptr_value(m_string_new("keys", 4)));
    if (!m_is_fn(keys))
        m_throw_named(vm, "TypeError", "string \"keys\" is not a function");
    sl.obj = arg;
    sl.size = size;
    sl.hasFn = has;
    sl.keysFn = keys;
    return sl;
}

static int set_like_has(VM* vm, const SetLike* sl, MValue v) {
    MValue argv[1] = { v };
    return m_truthy(m_call_value(vm, sl->hasFn, sl->obj, argv, 1));
}

static int set_like_has_pred(VM* vm, MValue key, void* ctx) {
    (void)vm;
    return m_set_has((MSet*)ctx, key) ? 1 : 0;
}
static int set_like_lacks_pred(VM* vm, MValue key, void* ctx) {
    (void)vm;
    return m_set_has((MSet*)ctx, key) ? 0 : 1;
}

/* lazy iteration of the record's keys with a predicate early-exit:
 * returns 1 as soon as the predicate answers nonzero (no further
 * iterator traffic — spec sec-set.prototype.isdisjointfrom /
 * sec-set.prototype.issupersetof: the first witness ends the scan);
 * 0 when the iterator finishes without one; throws propagate raw */
static int set_like_keys_some(VM* vm, const SetLike* sl,
                              int (*pred)(VM* vm, MValue key, void* ctx),
                              void* ctx) {
    MValue it = m_call_value(vm, sl->keysFn, sl->obj, NULL, 0);
    if (!spec_is_object(it))
        m_throw_named(vm, "TypeError",
                      "Result of the Set-like keys() is not an object");
    MValue nextFn = get_prop_key(vm, it,
                                 m_ptr_value(m_string_ascii("next")));
    if (!m_is_fn(nextFn))
        m_throw_named(vm, "TypeError",
                      "Set-like iterator next is not callable (Mikro profile)");
    for (;;) {
        MValue res = m_call_value(vm, nextFn, it, NULL, 0);
        if (!spec_is_object(res))
            m_throw_named(vm, "TypeError",
                          "Iterator result %s is not an object",
                          m_str_utf8dup(m_inspect(vm, res)));
        MValue doneV = get_prop_key(vm, res,
                                    m_ptr_value(m_string_ascii("done")));
        if (m_truthy(doneV)) return 0;
        MValue v = get_prop_key(vm, res,
                                m_ptr_value(m_string_ascii("value")));
        if (pred(vm, v, ctx)) {
            /* spec: early exit closes the iterator (isSupersetOf /
             * isDisjointFrom) — the close's own abrupt propagates
             * (NormalCompletion close law) */
            (void)m_iterator_close(vm, it, 0);
            return 1;
        }
    }
}

static MArray* set_like_keys(VM* vm, const SetLike* sl) {
    MValue it = m_call_value(vm, sl->keysFn, sl->obj, NULL, 0);
    if (!set_is_spec_object(it))
        m_throw_named(vm, "TypeError",
                      "Result of the Set-like keys() is not an object");
    MArray* items = m_array_new();
    iter_drain(vm, it, items);
    return items;
}

static MValue native_set_union(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MSet* st = require_set(vm, thisv, "union");
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Set.prototype.union argument must be an object");
    SetLike sl = set_like_record(vm, args[0], "union");
    MSet* out = m_set_new();
    for (uint32_t i = 0; i < st->len; i++) m_set_add(out, m_set_at(st, i));
    MArray* items = set_like_keys(vm, &sl);
    for (uint32_t i = 0; i < items->len; i++) m_set_add(out, items->items[i]);
    return m_set_value(out);
}

static MValue native_set_intersection(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    MSet* st = require_set(vm, thisv, "intersection");
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Set.prototype.intersection argument must be an object");
    SetLike sl = set_like_record(vm, args[0], "intersection");
    MSet* out = m_set_new();
    if ((double)st->len > sl.size) {
        /* this is bigger: iterate other's keys, test this membership */
        MArray* items = set_like_keys(vm, &sl);
        for (uint32_t i = 0; i < items->len; i++)
            if (m_set_has(st, items->items[i])) m_set_add(out, items->items[i]);
    } else {
        for (uint32_t i = 0; i < st->len; i++) {
            MValue e = m_set_at(st, i);
            if (set_like_has(vm, &sl, e)) m_set_add(out, e);
        }
    }
    return m_set_value(out);
}

static MValue native_set_difference(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    MSet* st = require_set(vm, thisv, "difference");
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Set.prototype.difference argument must be an object");
    SetLike sl = set_like_record(vm, args[0], "difference");
    MSet* out = m_set_new();
    if ((double)st->len <= sl.size) {
        /* this is smaller-or-equal: iterate this, testing other's
         * has per element — other's keys iterator is never called
         * (the set-methods rows pin the no-keys call) */
        for (uint32_t i = 0; i < st->len; i++) {
            MValue e = m_set_at(st, i);
            if (!set_like_has(vm, &sl, e)) m_set_add(out, e);
        }
        return m_set_value(out);
    }
    /* this is bigger: copy this, then delete other's keys from the
     * copy — the record's has() is never invoked */
    for (uint32_t i = 0; i < st->len; i++) m_set_add(out, m_set_at(st, i));
    MArray* items = set_like_keys(vm, &sl);
    for (uint32_t i = 0; i < items->len; i++)
        m_set_delete(out, items->items[i]);
    return m_set_value(out);
}

static MValue native_set_symmetricDifference(VM* vm, MValue thisv,
                                             MValue* args, uint32_t argc) {
    MSet* st = require_set(vm, thisv, "symmetricDifference");
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Set.prototype.symmetricDifference argument must be an object");
    SetLike sl = set_like_record(vm, args[0], "symmetricDifference");
    /* the node-true algorithm: copy this; walk other's keys once —
     * a key present in this is removed from the copy, one absent is
     * added — the record's has() is never invoked */
    MSet* out = m_set_new();
    for (uint32_t i = 0; i < st->len; i++) m_set_add(out, m_set_at(st, i));
    MArray* items = set_like_keys(vm, &sl);
    for (uint32_t i = 0; i < items->len; i++) {
        MValue e = items->items[i];
        if (m_set_has(st, e)) m_set_delete(out, e);
        else m_set_add(out, e);
    }
    return m_set_value(out);
}

static MValue native_set_isSubsetOf(VM* vm, MValue thisv, MValue* args,
                                    uint32_t argc) {
    MSet* st = require_set(vm, thisv, "isSubsetOf");
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Set.prototype.isSubsetOf argument must be an object");
    SetLike sl = set_like_record(vm, args[0], "isSubsetOf");
    if ((double)st->len > sl.size) return M_FALSE; /* short-circuit: no calls */
    for (uint32_t i = 0; i < st->len; i++)
        if (!set_like_has(vm, &sl, m_set_at(st, i))) return M_FALSE;
    return M_TRUE;
}

static MValue native_set_isSupersetOf(VM* vm, MValue thisv, MValue* args,
                                      uint32_t argc) {
    MSet* st = require_set(vm, thisv, "isSupersetOf");
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Set.prototype.isSupersetOf argument must be an object");
    SetLike sl = set_like_record(vm, args[0], "isSupersetOf");
    if ((double)st->len < sl.size) return M_FALSE; /* short-circuit: no calls */
    /* lazy: the first missing member ends the scan — the remaining
     * iterator is never asked for its next() */
    if (set_like_keys_some(vm, &sl, set_like_lacks_pred, st))
        return M_FALSE;
    return M_TRUE;
}

static MValue native_set_isDisjointFrom(VM* vm, MValue thisv, MValue* args,
                                        uint32_t argc) {
    MSet* st = require_set(vm, thisv, "isDisjointFrom");
    if (argc == 0)
        m_throw_named(vm, "TypeError",
                      "Set.prototype.isDisjointFrom argument must be an object");
    SetLike sl = set_like_record(vm, args[0], "isDisjointFrom");
    if ((double)st->len <= sl.size) {
        /* this is smaller-or-equal: test this's elements via other's
         * has — other's keys iterator is never called */
        for (uint32_t i = 0; i < st->len; i++)
            if (set_like_has(vm, &sl, m_set_at(st, i))) return M_FALSE;
        return M_TRUE;
    }
    /* this is bigger: iterate other's keys lazily, stopping at the
     * first key that is a member of this (spec: the first witness
     * ends the scan — later next() calls never happen) */
    if (set_like_keys_some(vm, &sl, set_like_has_pred, st))
        return M_FALSE;
    return M_TRUE;
}

/* the boxed kinds the weak tiers accept — typed arrays,
 * ArrayBuffers and DataViews are objects in node (weak-keyable) too */
static int m_is_boxed(MValue v) {
    return m_is_obj(v) || m_is_arr(v) || m_is_set(v) || m_is_map(v) ||
           m_is_buffer(v) || m_is_promise(v) ||
           m_is_fn(v) || m_is_hash(v) ||
           m_is_typedarray(v) || m_is_arraybuffer(v) || m_is_dataview(v);
}
static MValue native_weakset_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    MSet* st = m_set_new();
    st->weak = 1;
    MValue target = m_set_value(st);
    if (argc == 0 || args[0] == M_UNDEFINED) return target;
    /* spec's IteratorDefinition step: a null iterable is the empty
     * container (byte-probe: new Set(null).size === 0) */
    if (args[0] == M_NULL) return target;
    MValue src = args[0];
    /* the adder: Get(set, "add") before the source is consumed —
     * non-callable → TypeError; a throwing getter propagates raw.
     * The weakability validation lives inside the native add (ES2021:
     * plain symbols and objects are weak-set members); a monkey-patched
     * add decides its own contract — spec-true */
    int athrew = 0;
    MValue adder = read_prop_absorbing(vm, target, "add", &athrew);
    if (athrew)
        m_throw(vm, adder);
    if (!m_is_fn(adder))
        m_throw_named(vm, "TypeError",
                      "'add' returned for property 'add' of object is not a function");
    container_add_entries(vm, target, src, adder, 0);
    return target;
}

static int weakset_addable(MValue v) {
    /* ES2021: plain symbols are weak-set members too (see weakmap_keyable) */
    if (m_is_sym(v)) {
        const char* unused;
        return !m_symbol_key_for(m_as_sym(v), &unused);
    }
    return m_is_boxed(v);
}

static MValue native_weakset_add(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MSet* st = require_weakset(vm, thisv, "add");
    if (!weakset_addable(argc > 0 ? args[0] : M_UNDEFINED))
        m_throw_named(vm, "TypeError", "Invalid value used in weak set");
    m_set_add(st, args[0]);
    return thisv;
}

static MValue native_weakset_has(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MSet* st = require_weakset(vm, thisv, "has");
    if (argc == 0 || !weakset_addable(args[0])) return M_FALSE; /* spec: false */
    return m_set_has(st, args[0]) ? M_TRUE : M_FALSE;
}

static MValue native_weakset_delete(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MSet* st = require_weakset(vm, thisv, "delete");
    if (argc == 0 || !weakset_addable(args[0])) return M_FALSE; /* spec: false */
    return m_set_delete(st, args[0]) ? M_TRUE : M_FALSE;
}

static const MNativeEntry kWeakSetCtorNatives[] = {
    {"WeakSet", native_weakset_ctor},
};

static const MNativeEntry kSetCtorNatives[] = {
    {"Set", native_set_ctor},
};

static const MNativeEntry kWeakSetMethodNatives[] = {
    {"has", native_weakset_has},
    {"add", native_weakset_add},
    {"delete", native_weakset_delete},
};

static const MNativeEntry kSetMethodNatives[] = {
    /* node's own-name order: constructor,has,add,delete,difference,clear,entries,
     * forEach,intersection,isSubsetOf,isSupersetOf,isDisjointFrom,
     * (size),symmetricDifference,union,values,keys */
    {"has", native_set_has},
    {"add", native_set_add},
    {"delete", native_set_delete},
    {"difference", native_set_difference},
    {"clear", native_set_clear},
    {"entries", native_set_entries},
    {"forEach", native_set_forEach},
    {"intersection", native_set_intersection},
    {"isSubsetOf", native_set_isSubsetOf},
    {"isSupersetOf", native_set_isSupersetOf},
    {"isDisjointFrom", native_set_isDisjointFrom},
    {"symmetricDifference", native_set_symmetricDifference},
    {"union", native_set_union},
    {"values", native_set_keys},
    {"keys", native_set_keys},
};

const MNativeEntry* m_set_ctor(uint32_t* count) {
    *count = sizeof kSetCtorNatives / sizeof kSetCtorNatives[0];
    return kSetCtorNatives;
}

const MNativeEntry* m_set_methods(uint32_t* count) {
    *count = sizeof kSetMethodNatives / sizeof kSetMethodNatives[0];
    return kSetMethodNatives;
}

const MNativeEntry* m_weakset_ctor(uint32_t* count) {
    *count = sizeof kWeakSetCtorNatives / sizeof kWeakSetCtorNatives[0];
    return kWeakSetCtorNatives;
}

const MNativeEntry* m_weakset_methods(uint32_t* count) {
    *count = sizeof kWeakSetMethodNatives / sizeof kWeakSetMethodNatives[0];
    return kWeakSetMethodNatives;
}

/* — WeakMap (MMap with weak=1): object-only keys, the four methods — */

static int weakmap_keyable(MValue v) {
    /* ES2021 symbols-as-weak-keys: a plain symbol is a valid weak key
     * (traceable — MSymbol is a collector node); registered symbols
     * (Symbol.for) are not, nor anything primitive */
    if (m_is_sym(v)) {
        const char* unused;
        return !m_symbol_key_for(m_as_sym(v), &unused);
    }
    return m_is_boxed(v);
}

static MValue native_weakmap_ctor(VM* vm, MValue thisv, MValue* args,
                                  uint32_t argc) {
    (void)thisv;
    MMap* mp = m_map_new();
    mp->weak = 1;
    if (argc == 0 || args[0] == M_UNDEFINED) return m_map_value(mp);
    /* spec's IteratorDefinition step: a null iterable is the empty
     * container (byte-probe: new Map(null).size === 0) */
    if (args[0] == M_NULL) return m_map_value(mp);
    MValue src = args[0];
    MValue target = m_map_value(mp);
    /* the adder: Get(map, "set") before the source is consumed —
     * non-callable → TypeError; a throwing getter propagates raw.
     * The weak-key validation lives inside the native set (ES2021:
     * plain symbols and objects are weak keys); a monkey-patched
     * set decides its own contract — spec-true */
    int athrew = 0;
    MValue adder = read_prop_absorbing(vm, target, "set", &athrew);
    if (athrew)
        m_throw(vm, adder);
    if (!m_is_fn(adder))
        m_throw_named(vm, "TypeError",
                      "'set' returned for property 'set' of object is not a function");
    container_add_entries(vm, target, src, adder, 1);
    return target;
}

/* CanonicalizeKeyedCollectionKey (es-262 23.1.3.5): -0𝔽 → +0𝔽, everything else unchanged */
static MValue canon_key(MValue key) {
    if (m_is_number(key) && m_as_double(key) == 0.0 && signbit(m_as_double(key)))
        return m_number_value(0.0);
    return key;
}

static MValue native_weakmap_get_or_insert(VM* vm, MValue thisv,
                                          MValue* args, uint32_t argc) {
    MMap* mp = require_weakmap(vm, thisv, "getOrInsert");
    MValue key = argc >= 1 ? args[0] : M_UNDEFINED;
    if (!weakmap_keyable(key))
        m_throw_named(vm, "TypeError", "Invalid value used as weak map key");
    key = canon_key(key);
    MValue value = argc >= 2 ? args[1] : M_UNDEFINED;
    int i = m_map_find(mp, key);
    if (i >= 0) return mp->vals[i];
    m_map_set(mp, key, value);
    return value;
}

static MValue native_weakmap_get_or_insert_computed(VM* vm, MValue thisv,
                                                    MValue* args,
                                                    uint32_t argc) {
    MMap* mp = require_weakmap(vm, thisv, "getOrInsertComputed");
    MValue key = argc >= 1 ? args[0] : M_UNDEFINED;
    if (!weakmap_keyable(key))
        m_throw_named(vm, "TypeError", "Invalid value used as weak map key");
    MValue callback = argc >= 2 ? args[1] : M_UNDEFINED;
    if (!m_is_fn(callback))
        m_throw_named(vm, "TypeError", "callback is not a function");
    key = canon_key(key);
    int i = m_map_find(mp, key);
    if (i >= 0) return mp->vals[i];
    MValue argv[1] = { key };
    MValue value = m_call_value(vm, callback, M_UNDEFINED, argv, 1);
    /* the callback may have inserted the key — re-scan (spec note) and
     * overwrite the record rather than append a duplicate */
    i = m_map_find(mp, key);
    if (i >= 0) {
        mp->vals[i] = value;
        return value;
    }
    m_map_set(mp, key, value);
    return value;
}

static MValue native_map_get_or_insert(VM* vm, MValue thisv,
                                        MValue* args, uint32_t argc) {
    MMap* mp = require_map(vm, thisv, "getOrInsert");
    MValue key = argc >= 1 ? args[0] : M_UNDEFINED;
    key = canon_key(key);
    MValue value = argc >= 2 ? args[1] : M_UNDEFINED;
    int i = m_map_find(mp, key);
    if (i >= 0) return mp->vals[i];
    m_map_set(mp, key, value);
    return value;
}

static MValue native_map_get_or_insert_computed(VM* vm, MValue thisv,
                                                MValue* args,
                                                uint32_t argc) {
    MMap* mp = require_map(vm, thisv, "getOrInsertComputed");
    MValue callback = argc >= 2 ? args[1] : M_UNDEFINED;
    if (!m_is_fn(callback))
        m_throw_named(vm, "TypeError", "callback is not a function");
    MValue key = argc >= 1 ? args[0] : M_UNDEFINED;
    key = canon_key(key);
    int i = m_map_find(mp, key);
    if (i >= 0) return mp->vals[i];
    MValue argv[1] = { key };
    MValue value = m_call_value(vm, callback, M_UNDEFINED, argv, 1);
    i = m_map_find(mp, key);
    if (i >= 0) {
        mp->vals[i] = value;
        return value;
    }
    m_map_set(mp, key, value);
    return value;
}

static MValue native_weakmap_get(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)argc;
    MMap* mp = require_weakmap(vm, thisv, "get");
    if (!weakmap_keyable(args[0])) return M_UNDEFINED;
    /* spec: WeakMap.prototype.get(key) — no fallback parameter (that
     * is Map.get's signature; probe-verified against V8) */
    int i = m_map_find(mp, args[0]);
    return i >= 0 ? mp->vals[i] : M_UNDEFINED;
}

static MValue native_weakmap_set(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm; (void)argc;
    MMap* mp = require_weakmap(vm, thisv, "set");
    if (!weakmap_keyable(args[0]))
        m_throw_named(vm, "TypeError", "Invalid value used as weak map key");
    m_map_set(mp, args[0], args[1]);
    return thisv; /* spec: chainable */
}

static MValue native_weakmap_has(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MMap* mp = require_weakmap(vm, thisv, "has"); /* brand check first, spec order */
    if (argc == 0) return M_FALSE;
    return m_map_find(mp, args[0]) >= 0 ? M_TRUE : M_FALSE;
}

static MValue native_weakmap_delete(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)vm;
    MMap* mp = require_weakmap(vm, thisv, "delete");
    if (argc == 0) return M_FALSE;
    return m_map_delete(mp, args[0]) ? M_TRUE : M_FALSE;
}

static const MNativeEntry kWeakMapCtorNatives[] = {
    {"WeakMap", native_weakmap_ctor},
};
static const MNativeEntry kWeakMapMethodNatives[] = {
    {"get", native_weakmap_get},
    {"set", native_weakmap_set},
    {"has", native_weakmap_has},
    {"delete", native_weakmap_delete},
    {"getOrInsert", native_weakmap_get_or_insert},
    {"getOrInsertComputed", native_weakmap_get_or_insert_computed},
};

const MNativeEntry* m_weakmap_ctor(uint32_t* count) {
    *count = sizeof kWeakMapCtorNatives / sizeof kWeakMapCtorNatives[0];
    return kWeakMapCtorNatives;
}

const MNativeEntry* m_weakmap_methods(uint32_t* count) {
    *count = sizeof kWeakMapMethodNatives / sizeof kWeakMapMethodNatives[0];
    return kWeakMapMethodNatives;
}

/* ————————————————————————————————————————————
 * WeakRef / FinalizationRegistry — the weak-edges tier
 *
 * The law, node-probed: targets must be weak-keyable (every boxed
 * kind, plus plain symbols — the registered ones refuse, the
 * ES2021 law); deref answers the target while it lives and
 * undefined after the GC collects it; the target stays keep-alive to
 * the end of the current job (ctor and every deref push it; the job
 * boundary clears); a dying registration delivers (callback, held)
 * to a queue that drains at the start of the next microtask drain —
 * never synchronous, never same-drain (V8's law, observed; delivery
 * order is registration order); a dead token is never unregisterable;
 * unregister cancels everything the token names. The errors match
 * node's texts byte-for-byte — the corpus prints e.message.
 * ———————————————————————————————————————————— */

static MWRefRec* sWeakHead;      /* every weak record, for post-mark */
/* the keep-alive list: ctor/deref targets root until the job ends */
static MValue* sKeep;
static size_t sKeepN, sKeepCap;

int m_weak_keyable(MValue v) {
    if (m_is_sym(v)) {
        const char* unused;
        return !m_symbol_key_for(m_as_sym(v), &unused);
    }
    return m_is_obj(v) || m_is_arr(v) || m_is_set(v) || m_is_map(v) ||
           m_is_buffer(v) || m_is_promise(v) ||
           m_is_fn(v) || m_is_hash(v) ||
           m_is_typedarray(v) || m_is_arraybuffer(v) || m_is_dataview(v);
}

MWRefRec* m_wrec_new(VM* vm) {
    (void)vm;
    MWRefRec* r = gc_alloc(GC_WREF, sizeof *r);
    /* the heads-never-memset law: every field is set here */
    r->target = M_UNDEFINED;
    r->token = M_UNDEFINED;
    r->held = M_UNDEFINED;
    r->owner = NULL;
    r->wkPrev = NULL;
    r->wkNext = sWeakHead;
    if (sWeakHead) sWeakHead->wkPrev = r;
    sWeakHead = r;
    r->oPrev = r->oNext = NULL;
    return r;
}

MFRegRec* m_frec_new(VM* vm) {
    (void)vm;
    MFRegRec* f = gc_alloc(GC_FREG, sizeof *f);
    f->callback = M_UNDEFINED;
    f->regs = NULL;
    return f;
}

struct MWRefRec* m_wref_node_of(MValue face) {
    if (!m_is_obj(face)) return NULL;
    char kb[3] = { (char)0x01, 'w', 'r' };
    MValue n = m_object_get(m_as_obj(face),
                             m_ptr_value(m_string_new(kb, 3)));
    if (!m_is_ptr(n)) return NULL;
    return (struct MWRefRec*)m_as_ptr(n);
}

struct MFRegRec* m_freg_node_of(MValue face) {
    if (!m_is_obj(face)) return NULL;
    char kb[3] = { (char)0x01, 'f', 'r' };
    MValue n = m_object_get(m_as_obj(face),
                             m_ptr_value(m_string_new(kb, 3)));
    if (!m_is_ptr(n)) return NULL;
    return (struct MFRegRec*)m_as_ptr(n);
}

void m_weakref_keepalive_push(MValue target) {
    if (sKeepN == sKeepCap) {
        sKeepCap = sKeepCap ? sKeepCap * 2 : 16;
        sKeep = realloc(sKeep, sKeepCap * sizeof *sKeep);
        if (!sKeep) m_fatal("out of memory (weakref keep-alive)");
    }
    sKeep[sKeepN++] = target;
}

void m_weakref_job_boundary(void) { sKeepN = 0; }

/* the mark-side roots: keep-alive targets + queued deliveries (the
 * held values and callbacks live until delivered — spec keep-alive) */
void roots_weak(void) {
    for (size_t i = 0; i < sKeepN; i++) gc_mark_v(sKeep[i]);
    for (MCleanup* c = sCleanupHead; c; c = c->next) {
        gc_mark_v(c->cb);
        gc_mark_v(c->held);
    }
}

/* the weak-edge tracer: target and token are never marked (the whole
 * tier); the registration's held value and its owning registry are */
void trace_wref(void* self) {
    MWRefRec* r = self;
    if (r->owner) {
        gc_mark_v(r->held);
        gc_mark_any(r->owner);
    }
}

void trace_freg(void* self) {
    MFRegRec* f = self;
    gc_mark_v(f->callback);
    for (MWRefRec* r = f->regs; r; r = r->oNext) gc_mark_any(r);
}

void fin_wref(void* self) {
    MWRefRec* r = self;
    /* the global list is the only always-valid link state; the owner
     * list was handled where the owner was provably alive (deliver
     * or unregister) — never here (the island may die in any order) */
    if (r->wkPrev) r->wkPrev->wkNext = r->wkNext;
    else if (sWeakHead == r) sWeakHead = r->wkNext;
    if (r->wkNext) r->wkNext->wkPrev = r->wkPrev;
}

/* the post-mark observation: mark bits are final, nothing freed yet.
 * Reads every record's edges; nulls the dead ones; queues (callback,
 * held) for every dying registration whose registry survives this
 * cycle (a dead registry takes its backlog with it, the spec law) */
void weakref_post_mark(void) {
    for (MWRefRec* r = sWeakHead; r; r = r->wkNext) {
        if (r->target != M_UNDEFINED) {
            GcNode* n = (GcNode*)(uintptr_t)(r->target & M_PTR_PAYLOAD);
            if (n && !n->mark) {
                r->target = M_UNDEFINED; /* deref answers undefined */
                if (r->owner) {
                    MFRegRec* f = r->owner;
                    if (((GcNode*)f)->mark) {
                        /* queue | detach from the live registry's
                         * list (f provably alive by the mark bit) */
                        MCleanup* c = malloc(sizeof *c);
                        if (!c) m_fatal("out of memory (cleanup queue)");
                        c->cb = f->callback;
                        c->held = r->held;
                        c->next = NULL;
                        if (sCleanupTail) sCleanupTail->next = c;
                        else sCleanupHead = c;
                        sCleanupTail = c;
                        if (r->oPrev) r->oPrev->oNext = r->oNext;
                        else if (f->regs == r) f->regs = r->oNext;
                        if (r->oNext) r->oNext->oPrev = r->oPrev;
                        r->owner = NULL;
                        r->held = M_UNDEFINED;
                    }
                }
            }
        }
        if (r->token != M_UNDEFINED) {
            GcNode* n = (GcNode*)(uintptr_t)(r->token & M_PTR_PAYLOAD);
            if (n && !n->mark)
                r->token = M_UNDEFINED; /* never unregisterable, no
                                           dangling: identity compares
                                           never dereference the slot */
        }
    }
}

void m_cleanup_drain(VM* vm) {
    while (sCleanupHead) {
        MCleanup* c = sCleanupHead;
        sCleanupHead = c->next;
        if (!sCleanupHead) sCleanupTail = NULL;
        MValue cb = c->cb, held = c->held;
        free(c);
        if (m_is_fn(cb)) {
            MValue one = held;
            m_call_value(vm, cb, M_UNDEFINED, &one, 1);
        }
    }
}

/* — the natives (texts byte-match node; the corpus prints them) — */

static const char* kInvalidUnregisterToken = "Invalid unregisterToken ('%s')";

static void throw_incompatible_receiver(VM* vm, const char* method,
                                        MValue thisv) {
    /* node's text carries the receiver's class: `#<Object>` — derived
     * from the same bracket tag String() prints */
    MString* tag = m_value_string(thisv);
    char* t = m_str_utf8dup(tag);
    const char* cls = "Object";
    if (strncmp(t, "[object ", 8) == 0) {
        size_t n = strlen(t);
        if (n > 0 && t[n - 1] == ']') {
            t[n - 1] = 0;
            cls = t + 8;
        }
    }
    m_throw_named(vm, "TypeError",
                  "Method %s called on incompatible receiver #<%s>",
                  method, cls);
}

static MValue native_wref_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (thisv == M_UNDEFINED || !m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "Constructor WeakRef requires 'new'");
    MValue target = argc > 0 ? args[0] : M_UNDEFINED;
    if (!m_weak_keyable(target))
        m_throw_named(vm, "TypeError", "WeakRef: invalid target");
    MWRefRec* r = m_wrec_new(vm);
    r->target = target;
    char kb[3] = { (char)0x01, 'w', 'r' };
    m_object_set(m_as_obj(thisv), m_ptr_value(m_string_new(kb, 3)),
                 m_ptr_value(r));
    m_weakref_keepalive_push(target); /* ctor keep-alive (V8's law) */
    return thisv; /* OP_NEW's fresh: proto already planted by the VM */
}

static MValue native_wref_deref(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MWRefRec* r = m_wref_node_of(thisv);
    if (!r)
        throw_incompatible_receiver(vm, "WeakRef.prototype.deref", thisv);
    if (r->target == M_UNDEFINED) return M_UNDEFINED;
    m_weakref_keepalive_push(r->target); /* deref keep-alive */
    return r->target;
}

static MValue native_freg_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    if (thisv == M_UNDEFINED || !m_is_obj(thisv))
        m_throw_named(vm, "TypeError",
                      "Constructor FinalizationRegistry requires 'new'");
    MValue cb = argc > 0 ? args[0] : M_UNDEFINED;
    if (!m_is_fn(cb))
        m_throw_named(vm, "TypeError",
                      "FinalizationRegistry: cleanup must be callable");
    MFRegRec* f = m_frec_new(vm);
    f->callback = cb;
    char kb[3] = { (char)0x01, 'f', 'r' };
    m_object_set(m_as_obj(thisv), m_ptr_value(m_string_new(kb, 3)),
                 m_ptr_value(f));
    return thisv;
}

static MFRegRec* require_freg(VM* vm, MValue thisv, const char* method) {
    MFRegRec* f = m_freg_node_of(thisv);
    if (!f) {
        char full[96];
        snprintf(full, sizeof full,
                 "FinalizationRegistry.prototype.%s", method);
        throw_incompatible_receiver(vm, full, thisv);
    }
    return f;
}

static MValue native_freg_register(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MFRegRec* f = require_freg(vm, thisv, "register");
    MValue target = argc > 0 ? args[0] : M_UNDEFINED;
    if (!m_weak_keyable(target))
        m_throw_named(vm, "TypeError",
                      "FinalizationRegistry.prototype.register: "
                      "invalid target");
    MValue held = argc > 1 ? args[1] : M_UNDEFINED;
    if (held == target)
        /* spec: SameValue(target, holdings) — a registry cannot
         * register a target as its own held value (node's TypeError) */
        m_throw_named(vm, "TypeError",
                      "FinalizationRegistry.prototype.register: "
                      "target and held value must differ");
    MValue token = argc > 2 ? args[2] : M_UNDEFINED;
    if (token != M_UNDEFINED && !m_weak_keyable(token)) {
        MString* shown = m_value_string(token);
        m_throw_named(vm, "TypeError", kInvalidUnregisterToken,
                      m_str_utf8dup(shown));
    }
    MWRefRec* r = m_wrec_new(vm);
    r->target = target;
    r->held = held;
    r->token = token;
    r->owner = f;
    r->oNext = f->regs;
    if (f->regs) f->regs->oPrev = r;
    f->regs = r;
    return M_UNDEFINED; /* spec: undefined */
}

static MValue native_freg_unregister(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MFRegRec* f = require_freg(vm, thisv, "unregister");
    MValue token = argc > 0 ? args[0] : M_UNDEFINED;
    if (token == M_UNDEFINED || !m_weak_keyable(token)) {
        MString* shown = m_value_string(token);
        m_throw_named(vm, "TypeError", kInvalidUnregisterToken,
                      m_str_utf8dup(shown));
    }
    int removed = 0;
    MWRefRec* r = f->regs;
    while (r) {
        MWRefRec* next = r->oNext;
        if (r->token == token) {
            /* detach from the live registry's list; the record dies by
             * the sweep (unmarked island: the owner link is severed) */
            if (r->oPrev) r->oPrev->oNext = r->oNext;
            else f->regs = r->oNext;
            if (r->oNext) r->oNext->oPrev = r->oPrev;
            r->owner = NULL;
            r->target = M_UNDEFINED;
            r->token = M_UNDEFINED;
            r->held = M_UNDEFINED;
            removed = 1;
        }
        r = next;
    }
    return removed ? M_TRUE : M_FALSE;
}

static const MNativeEntry kWRefCtorNatives[] = {
    {"WeakRef", native_wref_ctor},
};
static const MNativeEntry kWRefMethodNatives[] = {
    {"deref", native_wref_deref},
};
static const MNativeEntry kFRegCtorNatives[] = {
    {"FinalizationRegistry", native_freg_ctor},
};
static const MNativeEntry kFRegMethodNatives[] = {
    {"register", native_freg_register},
    {"unregister", native_freg_unregister},
};

const MNativeEntry* m_wref_ctor(uint32_t* count) {
    *count = sizeof kWRefCtorNatives / sizeof kWRefCtorNatives[0];
    return kWRefCtorNatives;
}
const MNativeEntry* m_wref_methods(uint32_t* count) {
    *count = sizeof kWRefMethodNatives / sizeof kWRefMethodNatives[0];
    return kWRefMethodNatives;
}
const MNativeEntry* m_freg_ctor(uint32_t* count) {
    *count = sizeof kFRegCtorNatives / sizeof kFRegCtorNatives[0];
    return kFRegCtorNatives;
}
const MNativeEntry* m_freg_methods(uint32_t* count) {
    *count = sizeof kFRegMethodNatives / sizeof kFRegMethodNatives[0];
    return kFRegMethodNatives;
}

/* — Map: the native constructor and the receiver-facing methods — */

static MValue native_map_ctor(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)thisv;
    MMap* mp = m_map_new();
    if (argc == 0 || args[0] == M_UNDEFINED) return m_map_value(mp);
    /* spec's IteratorDefinition step: a null iterable is the empty
     * container (byte-probe: new Map(null).size === 0) */
    if (args[0] == M_NULL) return m_map_value(mp);
    MValue src = args[0];
    MValue target = m_map_value(mp);
    /* the adder: Get(map, "set") before the source is consumed —
     * non-callable → TypeError, a throwing getter propagates raw */
    int athrew = 0;
    MValue adder = read_prop_absorbing(vm, target, "set", &athrew);
    if (athrew)
        m_throw(vm, adder);
    if (!m_is_fn(adder))
        m_throw_named(vm, "TypeError",
                      "'set' returned for property 'set' of object is not a function");
    container_add_entries(vm, target, src, adder, 1);
    return target;
}

static MValue native_map_size(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MMap* mp = require_map(vm, thisv, "size");
    return m_number_value((double)m_map_len(mp));
}
static MValue native_set_size(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MSet* st = require_set(vm, thisv, "size");
    return m_number_value((double)m_set_len(st));
}

static const MNativeEntry kContainerSizeGetterNatives[] = {
    {"get size", native_map_size},
    {"get size", native_set_size},
};

const MNativeEntry* m_container_size_getters(uint32_t* count) {
    *count = sizeof kContainerSizeGetterNatives /
             sizeof kContainerSizeGetterNatives[0];
    return kContainerSizeGetterNatives;
}

static MMap* require_map(VM* vm, MValue thisv, const char* method) {
    if (!m_is_map(thisv) || m_as_map(thisv)->weak)
        m_throw_named(vm, "TypeError",
                      "Method Map.prototype.%s called on incompatible receiver",
                      method);
    return m_as_map(thisv);
}

static MValue native_map_get(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MMap* mp = require_map(vm, thisv, "get");
    if (argc == 0) return M_UNDEFINED;
    return m_map_get(mp, args[0]);
}

static MValue native_map_set(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MMap* mp = require_map(vm, thisv, "set");
    if (argc < 2)
        m_throw_named(vm, "TypeError", "Map.prototype.set requires a key and a value");
    m_map_set(mp, args[0], args[1]);
    return thisv; /* per spec: set returns the map */
}

static MValue native_map_has(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MMap* mp = require_map(vm, thisv, "has");
    if (argc == 0) return M_FALSE;
    return m_map_find(mp, args[0]) >= 0 ? M_TRUE : M_FALSE;
}

static MValue native_map_delete(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    MMap* mp = require_map(vm, thisv, "delete");
    if (argc == 0) return M_FALSE;
    return m_map_delete(mp, args[0]) ? M_TRUE : M_FALSE;
}

static MValue native_map_clear(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    MMap* mp = require_map(vm, thisv, "clear");
    m_map_clear(mp);
    return M_UNDEFINED;
}

static MValue native_map_keys(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    require_map(vm, thisv, "keys");
    /* Map.keys mints the real key iterator (node's law) —
     * spread and for-of read identically */
    return m_obj_value(iter_mint(vm, thisv, 5, 1));
}

static MValue native_map_values(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    require_map(vm, thisv, "values");
    return m_obj_value(iter_mint(vm, thisv, 5, 2));
}

static MValue native_map_entries(VM* vm, MValue thisv, MValue* args, uint32_t argc) {
    (void)args; (void)argc;
    require_map(vm, thisv, "entries");
    return m_obj_value(iter_mint(vm, thisv, 5, 0));
}

static const MNativeEntry kMapCtorNatives[] = {
    {"Map", native_map_ctor},
};

static const MNativeEntry kMapMethodNatives[] = {
    {"get", native_map_get},
    {"set", native_map_set},
    {"has", native_map_has},
    {"delete", native_map_delete},
    {"clear", native_map_clear},
    {"entries", native_map_entries},
    {"forEach", native_map_forEach},
    {"keys", native_map_keys},
    {"values", native_map_values},
    {"getOrInsert", native_map_get_or_insert},
    {"getOrInsertComputed", native_map_get_or_insert_computed},
};

const MNativeEntry* m_map_ctor(uint32_t* count) {
    *count = sizeof kMapCtorNatives / sizeof kMapCtorNatives[0];
    return kMapCtorNatives;
}

const MNativeEntry* m_map_methods(uint32_t* count) {
    *count = sizeof kMapMethodNatives / sizeof kMapMethodNatives[0];
    return kMapMethodNatives;
}

