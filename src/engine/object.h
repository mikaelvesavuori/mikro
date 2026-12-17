#ifndef MIKRO_OBJECT_H
#define MIKRO_OBJECT_H

#include "common.h"
#include "value.h"

typedef struct TmplSite TmplSite; /* compile.h — GetTemplateObject sites */

/*
 * Containers — mark-sweep GC, every container is a GC node.
 * - objects: insertion-ordered linear property array with lazy-hashed
 * string keys (content compare). Fast enough for semantics-first; the
 * shape/hidden-class work is out of profile.
 * - arrays: dense contiguous items. Sparse behavior (holes) is undefined
 * for writes via non-index keys; index writes grow with undefined fill,
 * exactly like the spec's array growth.
 * GC note: allocations here register as GC nodes; roots and references follow the gc.h protocol.
 */

/* property attribute bits — the descriptor tier */
#define MP_WRITABLE 1
#define MP_ENUMERABLE 2
#define MP_CONFIGURABLE 4
/* private: the model's fn-typed [[Prototype]] rides an own
 * "__proto__" slot (the flat model's representation for a function-
 * valued prototype). Only slots planted by the prototype-setting laws
 * carry this bit — an ordinary data property of the same name never
 * does, so getPrototypeOf/instanceof never mistake one for the other */
#define MP_PROTO_SLOT 8

/* not an array index (the [0, 2^32-2] canonical-key class) */
#define IDX_NONE 0xFFFFFFFFu

/* the slice ceiling for any single array (100m elements) */
#define ARRAY_MAX_LEN 100000000u
typedef struct {
    MValue key; /* boxed MString* */
    MValue val;
    uint8_t attrs; /* the descriptor tier: MP_* bits  */
    uint32_t seq;  /* insertion order across both shapes (see MObject) */
    uint32_t idx;  /* array-index value, or IDX_NONE: spec keys order
                      indices ascending first, then strings, then symbols */
} MProp;

struct MObject {
    GcNode gc;
    uint32_t count;
    uint32_t cap;
    MProp* props; /* { key: MString*, value } pairs, insertion order */
    uint32_t accCount;
    uint32_t accCap;
    struct MAccessor* accs; /* own accessor pairs, insertion order */
    uint32_t seqNext; /* monotonic creation counter: data props and
                         accessor pairs interleave by it in the spec's
                         [[OwnPropertyKeys]] order  */
    struct MObject* proto; /* class methods table for instances; null for
                              plain objects. One pointer; chains walk. */
    int isArgsCube; /* the strict arguments object: `length` and the
                       poisoned `callee` are own but non-enumerable
                       (spec); every enumeration surface asks the
                       m_prop_enumerable gate */
    int isErrorObject; /* minted by the Error-family ctors or the
                          engine's throw path: inspect renders it as
                          `Name: message` (node's inspect law), not
                          as a prop walk; JSON keeps the class-true
                          {} (message/name non-enumerable) */
    int extensible; /* preventExtensions: new-key writes (set_prop and
                       defineProperty) throw the spec TypeError */
    int frozen;     /* freeze: every data-property write throws
                       (setters still intercept:
                       frozen polices data slots — the per-property
                       attrs below are the finer truth) */
    int nullProto;  /*  this plain record chains to nothing —
                       the spec's ordinary object with a null [[Prototype]]
                       (Object.create(null), Object.groupBy results).
                       proto == null still means "plain object, the flat
                       model's %Object.prototype% backstop applies"; this
                       flag suppresses the flat-model Object trio
                       backstop (hasOwnProperty/isPrototypeOf/
                       propertyIsEnumerable/toString/valueOf) at every
                       resolution tail — spec [[Get]] answers undefined,
                       `in` answers false, getPrototypeOf answers null. */
};

struct MArray {
    GcNode gc;
    uint32_t len;
    uint32_t cap;
    MValue* items;
    uint8_t lenRO;    /* length writable:false (defineProperty or freeze) */
    uint8_t noExtend; /* preventExtensions/seal/freeze: no new indices */
    MObject* idxAttrs; /* lazy: per-index descriptor bits  */
    MObject* named;   /* engine-minted named own keys only (the template
                         object's "raw"); null for every ordinary array —
                         the array model law (no named props) stands */
};

struct MAccessor; /* sampled below: {key, get, set}, per-own-property */

MObject* m_object_new(void);
/* — the special-struct per-instance [[Prototype]] override (subclassed natives) */
MObject* m_special_proto_override(MValue v);
void m_special_set_proto(MValue v, MObject* p);
MArray* m_array_new(void);

/* key is consumed as a boxed property-key string */
MValue* m_object_find(MObject* o, MValue key); /* null if absent */
void m_object_set(MObject* o, MValue key, MValue val); /* adds or replaces */
void m_object_set_proto_slot(MObject* o, MValue key, MValue val); /* the fn-typed [[Prototype]] plant (MP_PROTO_SLOT) */
MValue m_object_get(MObject* o, MValue key);
int m_object_delete(MObject* o, MValue key);            /* undefined if absent */

/* — accessor properties (spec): an own {get, set} pair intercepts reads
 * and writes before data slots. Descriptors report the accessor shape
 * with its own enumerable/configurable bits . Deleting the
 * name removes the pair. — */
typedef struct MAccessor {
    MValue key;   /* boxed string, hashed like data keys */
    MValue get;   /* M_UNDEFINED when only a setter exists */
    MValue set;
    uint8_t attrs; /* MP_ENUMERABLE | MP_CONFIGURABLE (n/a writable) */
    uint32_t seq;  /* insertion order (mirrors MProp.seq) */
    uint32_t idx;  /* array-index value, or IDX_NONE (see MProp.idx) */
} MAccessor;

/* the enumeration cursor: the two arrays are each append-ordered, so a
 * spec-order walk merges them by seq (a data prop defined after an
 * accessor still comes after it — node-probed order) */
typedef struct {
    uint32_t pi, ai;
} MEnumCursor;
typedef struct {
    MValue key;
    MValue val;          /* data value (unused for accessors) */
    struct MAccessor* acc; /* null = data prop */
} MEnumItem;
int m_enum_next(MObject* o, MEnumCursor* c, MEnumItem* it);
MValue m_for_in_keys(VM* vm, MValue coll);
int m_has_prop_chain(VM* vm, MValue coll, MValue key);

void m_object_set_accessor(MObject* o, MValue key, MValue get, MValue set);
MAccessor* m_object_find_accessor(MObject* o, MValue key); /* null if absent */

/* the enumerability gate: 0 only for the arguments cube's length and
 * poisoned callee (they stay own + gOPN-visible + readable; they vanish
 * from keys/values/entries/spread/assign/JSON — Node-strict truth) */
int m_prop_enumerable(MObject* o, MValue key);
/* the spec's own-property attribute lookup: MP_* bits for a data or
 * accessor prop; *isAcc marks the shape; returns 0 when absent */
uint8_t m_object_own_attrs(MObject* o, MValue key, int* isAcc);
/* the spec CreateDataProperty shape existing callers already mean */
/* rewrite the attribute bitmap of an own data prop */
void m_object_set_attrs(MObject* o, MValue key, uint8_t attrs);
void m_object_set_accessor_attrs(MObject* o, MValue key, MValue get,
                                 MValue set, uint8_t attrs);
/* array element access; bounds are the caller's concern */
MValue m_array_get(MArray* a, uint32_t i);
int m_array_has(MArray* a, uint32_t i); /* HasProperty: */
int m_array_index_enumerable(MArray* a, uint32_t i); /* keys/values/spread: */
void m_array_set(MArray* a, uint32_t i, MValue v);
void m_array_resize(MArray* a, uint32_t len); /* grows with undefined fill */

/* true if the value is a canonical array index (per spec: a String that is
 * the canonical decimal of a uint32 below 2^32-1, and the boxed-number
 * equivalent) */
int m_key_to_index(MValue key, uint32_t* out);
/* the array index write guard (vm.c): 1 = an accessor pair intercepted
 * (caller must not touch items[]), else validates writability, frozen
 * length and sealed growth — throws node's exact messages */
struct VM;
int m_array_write_guard(struct VM* vm, MArray* a, uint32_t idx, MValue val);
/* mint the spec template object for a compile-time site: frozen cooked
 * array (undefined elements for NotEscapeSequence escapes) with the
 * frozen raw lane under a non-enumerable 'raw' own property */
MValue m_template_mint(struct VM* vm, TmplSite* site);

/* spec ToString pieces implemented in object.c, used by value.c */
MString* m_array_join_string(MArray* a, const char* sep);

/* console-style inspection (the `m_inspect` rendering), cycle-aware;
 * vm reaches the face-brand lookups (regex faces render /source/flags) */
MString* m_inspect(struct VM* vm, MValue v);

/* Set instances (Mikro profile): insertion-ordered, SameValueZero uniqueness.
 * No iteration protocol yet — for-of/Array.from view a set through the
 * array-index lens (length === size, i-th value at index i), documented
 * as deviation #15 in the language profile. */
struct MSet {
    GcNode gc;
    uint32_t len, cap;
    MValue* items;
    uint32_t* hashes; /* the hashed index (see MMap) */
    uint32_t* idx;
    uint32_t idxCap;
    /* the insertion-order stamp : every appended entry mints
     * the next sequence number; delete compacts it alongside the other
     * arrays. The live forEach/keys() iterators ride it to visit
     * entries in insertion order, skipping entries deleted before
     * their turn and visiting entries appended during iteration. */
    uint32_t* seqs;
    uint32_t seqNext;
    uint8_t weak; /* 1: WeakSet — objects only, no clear/size/iteration */
    MObject* proto; /*  per-instance [[Prototype]] override —
                       new.target.prototype for subclassed natives
                       (OrdinaryCreateFromConstructor); null = the
                       flat kind-proto chain */
    /* the runtime [[Prototype]]
     * wire — anything Object, or M_NULL, set via Object.setPrototypeOf;
     * M_UNDEFINED = unset (the override, then kind chain) */
    MValue protoV;
};

/* Map instances (Mikro profile): insertion-ordered; SameValueZero keys.
 * No iteration protocol — keys()/values()/entries() return plain arrays,
 * so for-of and Array.from work unchanged (deviation #15). */
struct MMap {
    GcNode gc;
    uint32_t len, cap;
    MValue* keys;
    MValue* vals;
    /* the hashed index (rung 1): the keys/vals arrays stay
     * insertion-ordered (spec iteration), while idx maps hash->entry+1
     * so find is O(1) instead of a linear scan with string compares —
     * the write-through profiler caught that scan at ~26% of samples.
     * hashes[] caches each entry's m_svz_hash. Built lazily (len>=8);
     * delete rebuilds (it is already O(N) via its memmove). */
    uint32_t* hashes;
    uint32_t* idx;   /* open addressing: slot -> entry index + 1, 0 empty */
    uint32_t idxCap; /* power of two (0 = no index yet) */
    int weak; /* WeakMap: object-only keys, no length/iteration surface */
    /* the insertion-order stamp — see MSet */
    uint32_t* seqs;
    uint32_t seqNext;
    MObject* proto; /*  per-instance [[Prototype]] override —
                       new.target.prototype for subclassed natives
                       (OrdinaryCreateFromConstructor); null = the
                       flat kind-proto chain */
    /* see MSet */
    MValue protoV;
};

MMap* m_map_new(void);
uint32_t m_map_len(const MMap* mp);
int m_map_find(const MMap* mp, MValue key);   /* index or -1 */
MValue m_map_get(const MMap* mp, MValue key); /* undefined when missing */
void m_map_set(MMap* mp, MValue key, MValue v);
int m_map_delete(MMap* mp, MValue key);       /* 1 when removed */
void m_map_clear(MMap* mp);

/* Buffer (node:buffer) — a byte string with a .length. Mikro profile:
 * Buffer.from(string, "utf8") and .toString("utf8") only. */
struct MBuffer {
    GcNode gc;
    MString* data; /* bytes, as one MString */
};

/* — the typed-array tier — ArrayBuffer is the shared byte
 * store; views carry no element storage of their own. No detach/
 * transfer in the profile (nothing detaches); `detached` is permanently
 * false and resize/transfer are simply absent APIs. */
#define TA_INT8 0
#define TA_UINT8 1
#define TA_UINT8_CLAMPED 2
#define TA_INT16 3
#define TA_UINT16 4
#define TA_INT32 5
#define TA_UINT32 6
#define TA_FLOAT32 7
#define TA_FLOAT64 8
#define TA_KIND_COUNT 9
struct MArrayBuffer {
    GcNode gc;
    uint8_t* bytes;    /* malloc'd, byteLength bytes; null at length 0 */
    size_t byteLength;
    int detached;      /* always 0 in the profile */
    /* the named store — ordinary named/symbol own
     * keys live in a lazily-minted, ArrayBuffer.prototype-chained side
     * store, ordinary OrdinarySet/DefineOwnProperty/Get semantics */
    MObject* named;
    uint8_t noExtend;
    MObject* proto; /*  per-instance [[Prototype]] override —
                       new.target.prototype for subclassed natives
                       (OrdinaryCreateFromConstructor); null = the
                       flat kind-proto chain */
};
struct MTypedArray {
    GcNode gc;
    MArrayBuffer* buf;
    size_t byteOffset;
    uint32_t length;   /* elements (not bytes) */
    uint8_t elemKind;  /* TA_* */
    /* the named store — ordinary named/symbol own
     * keys, chained onto the canonical kind prototype (Int32Array...)
     * whose chain reaches Object; integer-index keys never reach it */
    MObject* named;
    uint8_t noExtend;
    MObject* proto; /*  per-instance [[Prototype]] override —
                       new.target.prototype for subclassed natives
                       (OrdinaryCreateFromConstructor); null = the
                       flat kind-proto chain */
};
struct MDataView {
    GcNode gc;
    MArrayBuffer* buf;
    size_t byteOffset;
    uint32_t byteLength;
    /* the named store */
    MObject* named;
    uint8_t noExtend;
    MObject* proto; /*  per-instance [[Prototype]] override —
                       new.target.prototype for subclassed natives
                       (OrdinaryCreateFromConstructor); null = the
                       flat kind-proto chain */
};
double m_ta_get(const MTypedArray* t, uint32_t i);
void m_ta_put(MTypedArray* t, uint32_t i, double d);
size_t m_ta_byte_length(const MTypedArray* t);
/* the byte-source face: Buffer (units one-per-slot), typed arrays /
 * DataViews (raw bytes at the view offset), ArrayBuffers. The returned
 * buffer is malloc'd (caller frees); null when v isn't a byte source. */
uint8_t* m_bytes_of_ta(MValue v, uint32_t* outN);
int m_is_ta_source(MValue v);
MValue m_buffer_from_bytes(const uint8_t* p, uint32_t n);
const char* m_ta_kind_name(uint8_t elemKind);
int m_ta_kind_size(uint8_t elemKind);

/* Symbols: unique-identity primitives. desc null = `Symbol()`;
 * else the ToString of the constructor argument, per spec. */
struct MSymbol {
    GcNode gc;
    char* desc;   /* null when `Symbol()` was called with no argument */
    uint64_t id;  /* unique identity; part of the GC-scanned storage */
};

MSymbol* m_symbol_new(const char* desc); /* desc copied; null = none */
/* Symbol.for / Symbol.keyFor: the global registry */
MSymbol* m_symbol_for(const char* desc);
int m_symbol_key_for(MSymbol* sy, const char** out); /* 1 = registered */

/* Promises (deviation #18): promises settle synchronously at the
 * resolve/reject site, and every `await` suspends its frame (async
 * body or entry) and resumes one microtask later — node's own await
 * tick, for settled promises, plain values, and thenables alike
 * (the thenable conversion rides the spec PromiseResolveThenableJob).
 * Resolution hop counts match node across the board: settled-promise
 * resolution, finally's value recovery, and Promise.all's element
 * resolution each run the spec's two-job pair. The unhandled law is
 * node's per-tick law: the check runs at the end of every drain.
 * Out of profile, loud or absent: species/subclassing, race/any/
 * allSettled/try, engine-worded warnings. The executor's (resolve,
 * reject) pair is bound to its promise (spliced first argument).
 * Handler exceptions reject the reaction's target instead of
 * propagating. */
typedef struct MReaction MReaction;
struct MSuspend; /* vm.c-owned await continuation  */

struct MPromise {
    GcNode gc;
    uint8_t state;      /* 0 pending, 1 fulfilled, 2 rejected */
    MValue value;       /* fulfillment value / rejection reason */
    MReaction* reactions;
    MArray* allResults;    /* Promise.all-family scratch: results/reasons */
    uint32_t allRemaining; /* Promise.all-family scratch: outstanding count */
    uint8_t allMode;       /* 1 all, 2 any, 3 allSettled (the one
                                 collector branches per mode) */
    /* the named layer (the named side-table law, applied to
     * promise faces): own named/symbol props live in a lazily-minted,
     * Promise.prototype-chained side store — ordinary OrdinarySet/
     * DefineOwnProperty/GetOwnProperty semantics, same descriptor tier
     * as plain objects. noExtend = the integrity face (seal/
     * preventExtensions; freeze also clears writable/configurable on
     * the store's props) */
    MObject* named;
    uint8_t noExtend;      /* 0 default */
    MObject* proto; /*  per-instance [[Prototype]] override —
                       new.target.prototype for subclassed natives
                       (OrdinaryCreateFromConstructor); null = the
                       flat kind-proto chain */
};

struct MReaction {
    GcNode gc;
    MReaction* next;
    MValue onF, onR;     /* handlers; M_UNDEFINED = pass-through */
    MValue target;       /* the promise (value) to settle */
    uint32_t index;      /* Promise.all bookkeeping */
    uint8_t passthrough; /* finally: ignore the handler outcome value */
    uint8_t internal;    /* the handler owns settlement (Promise.all's
                            collector); the drain must not settle the
                            reaction's target from the return value */
    struct MSuspend* suspend; /* await continuation: resume this
                                 frame instead of calling a handler */
    uint8_t thenableCall; /* spec PromiseResolveThenableJob ( 
                             thenable tier): call tnThen with (tnRes, tnRej)
                             as one microtask job */
    uint8_t finRecover;  /* the finally-recovery reaction: the awaited
                           fin result fulfilled — recover origState/
                           origValue into the target (  remainder
                           tier; a rejection propagates via onR=undefined) */
    uint8_t origState;   /* finRecover: the outcome to recover */
    MValue tnThen, tnThis, tnRes, tnRej; /* thenableCall payload */
    MValue origValue;    /* finRecover: the value/reason to recover */
    /* a reaction bound to a custom SpeciesConstructor capability
     * (native_promise_then's non-%Promise% lane — NewPromiseCapability
     * per spec sec-newpromisecapability): the reaction target is an
     * arbitrary object from Construct(S, «executor»), not an engine
     * MPromise, and the settlement law is Call(capability.[[Resolve]]/
     * [[Reject]], undefined, «outcome») inside the drain (spec
     * PerformPromiseThen / PromiseReactionJob) — the box runs the full
     * adoption law itself. customCap == 0 keeps every existing lane
     * (combinators, finally continuations, await, then with the
     * default %Promise%) byte-identical on the MPromise fast path. */
    MValue capResolve, capReject;
    uint8_t customCap;
};

MPromise* m_promise_new(void);
typedef struct VM VM;

/* ValidateAndApplyPropertyDescriptor: install per the spec, throwing
 * V8's exact messages; keyText is the human-readable key for them */
void m_object_define_property(struct VM* vm, MObject* o, MValue key,
                              const char* keyText, MValue desc, int fnOwn);
MValue m_promise_bind_this(VM* vm, MValue handler, MValue thisv);
void m_promise_settle(VM* vm, MPromise* p, uint8_t state, MValue v);
MValue m_promise_then_internal(VM* vm, MValue promise, MValue onF,
                               MValue onR);
void m_promise_adopt(VM* vm, MPromise* outer, MPromise* inner);

/* the microtask queue (see the promise-universe comment above): drains
 * at script end and after every loop callback — FIFO, creation order */
void m_jobs_drain(VM* vm);

/* the wrapper tier — ordinary MObjects with a \x01PRIMV slot
 * holding the primitive's [[PrimitiveValue]] (String/Number/Boolean/
 * Symbol wrappers: Object(v), new X(v), and the X.prototype objects) */
MValue m_mint_wrapper(VM* vm, MValue thisv, MValue prim, struct MObject* proto);
MValue m_this_string_value(VM* vm, MValue thisv, const char* who); /* thisStringValue */
double m_this_number_value(VM* vm, MValue thisv, const char* who); /* thisNumberValue */
MValue m_this_boolean_value(VM* vm, MValue thisv, const char* who); /* thisBooleanValue */
MValue m_this_symbol_value(VM* vm, MValue thisv, const char* who); /* thisSymbolValue */

/* vm.c materializes the canonical Object.prototype carrier
 * while the Object global builds; every plain-literal/ctor mint and
 * kind-proto chain closes on it (motivated by the mikrovalid twin's
 * isPlainObject find) */
struct MObject* m_object_proto_object(void);
int m_jobs_pending(void);
/* attach an await continuation to a promise ; the reaction is
 * returned for the entry frame's VM root */
struct MReaction* m_promise_await_suspend(VM* vm, MPromise* p,
                                          struct MSuspend* s);
/* queue the thenable conversion job: then.call(v, resolve, reject) as
 * one microtask (thenable tier) */
void m_promise_thenable_job(VM* vm, MPromise* wrap, MValue thenFn,
                            MValue thisv);
/* the resolver pair for an arbitrary promise, bound to it (the ctor's
 * trampolines, factored for the thenable tier) */
void m_promise_resolvers(struct VM* vm, MPromise* p,
                         MValue* outRes, MValue* outRej);
int m_promise_is(MValue v);
/* unhandled-rejection tracking (Node-shaped): a promise rejected with no
 * reactions is tentative-unhandled; await/then/catch/finally/adopt/all
 * mark it handled. At loop quiescence the survivors fire process's
 * 'unhandledRejection'; with no listener the default reports and the
 * process exits non-zero (modern Node's throw mode). */
void m_promise_mark_handled(struct VM* vm, MPromise* p);
void m_promise_drain_unhandled(VM* vm);

MBuffer* m_buffer_new(MString* data);

size_t m_arraybuffer_external_bytes(void);
/* dates are ordinary MObjects with a hidden internal slot
 * "\x01timeValue" (m_number_value ms) — brand checks read the slot;
 * see object.c (the carrier remodel) */

MSet* m_set_new(void);
uint32_t m_set_len(const MSet* s);
MValue m_set_at(const MSet* s, uint32_t i);          /* undefined past end */
int m_set_has(const MSet* s, MValue v);              /* 0/1 */
int m_set_add(MSet* s, MValue v);                    /* 1 if inserted */
int m_set_delete(MSet* s, MValue v);                 /* 1 if removed */
void m_set_clear(MSet* s);

/* native function values: `this` comes from the receiver position; vm gives
 * callback-capable natives (map/filter/...) a way to call back in. */
typedef struct VM VM; /* opaque: defined in the VM layer */

typedef MValue (*NativeFn)(VM* vm, MValue thisv, MValue* args, uint32_t argc);

typedef struct {
    const char* name;
    NativeFn fn;
} MNativeEntry;

/* receiver natives installed as properties of array/string values */
const MNativeEntry* m_array_natives(uint32_t* count);
/* the queueMicrotask global's table (object.c, beside the
 * promise machinery) */
const MNativeEntry* m_queue_microtask_natives(uint32_t* count);
const MNativeEntry* m_array_ctor_natives(uint32_t* count);
const MNativeEntry* m_string_natives(uint32_t* count);
const MNativeEntry* m_string_statics(uint32_t* count);

/* statics on the Object/Array global objects (Object.keys, Array.isArray) */
const MNativeEntry* m_object_statics(uint32_t* count);
const MNativeEntry* m_object_ctor_natives(uint32_t* count);
const MNativeEntry* m_arguments_guard_natives(uint32_t* count);
const MNativeEntry* m_array_statics(uint32_t* count);
const MNativeEntry* m_map_statics(uint32_t* count);
const MNativeEntry* m_set_ctor(uint32_t* count);
const MNativeEntry* m_set_methods(uint32_t* count);
/* the ES2025 iterator-helpers tier: the Iterator global's
 * abstract ctor native (always throws), its statics, the
 * %IteratorPrototype% helper methods (reduce…flatMap + @@dispose),
 * and the two internal-slot prototypes' next/return natives */
const MNativeEntry* m_iterator_ctor_natives(uint32_t* count);
const MNativeEntry* m_iterator_statics_natives(uint32_t* count);
const MNativeEntry* m_iterator_methods_natives(uint32_t* count);
const MNativeEntry* m_iter_helper_methods_natives(uint32_t* count);
const MNativeEntry* m_wrap_iter_methods_natives(uint32_t* count);
/* the ES2026 Uint8Array base64/hex tier */
const MNativeEntry* m_uint8_statics_natives(uint32_t* count);
const MNativeEntry* m_uint8_methods_natives(uint32_t* count);
/* the ES2026 riders tier */
const MNativeEntry* m_error_statics_natives(uint32_t* count);
const MNativeEntry* m_regexp_statics_natives(uint32_t* count);
/* the ES2026 Array.fromAsync tier */
const MNativeEntry* m_fromasync_internal_natives(uint32_t* count);
/* the ES2026 Math.sumPrecise tier */
MValue m_math_sum_precise(struct VM* vm, MValue thisv, MValue* args, uint32_t argc);
const MNativeEntry* m_weakset_ctor(uint32_t* count);
const MNativeEntry* m_weakmap_ctor(uint32_t* count);
const MNativeEntry* m_weakmap_methods(uint32_t* count);
const MNativeEntry* m_weakset_methods(uint32_t* count);
const MNativeEntry* m_map_ctor(uint32_t* count);
const MNativeEntry* m_map_methods(uint32_t* count);
const MNativeEntry* m_promise_ctor(uint32_t* count);
const MNativeEntry* m_promise_statics(uint32_t* count);
const MNativeEntry* m_promise_methods(uint32_t* count);
const MNativeEntry* m_promise_internal(uint32_t* count);
const MNativeEntry* m_buffer_ctor(uint32_t* count);
const MNativeEntry* m_arraybuffer_ctor(uint32_t* count);
const MNativeEntry* m_arraybuffer_statics(uint32_t* count);
const MNativeEntry* m_int8array_ctor(uint32_t* count);
const MNativeEntry* m_uint8array_ctor(uint32_t* count);
const MNativeEntry* m_uint8clampedarray_ctor(uint32_t* count);
const MNativeEntry* m_int16array_ctor(uint32_t* count);
const MNativeEntry* m_uint16array_ctor(uint32_t* count);
const MNativeEntry* m_int32array_ctor(uint32_t* count);
const MNativeEntry* m_uint32array_ctor(uint32_t* count);
const MNativeEntry* m_float32array_ctor(uint32_t* count);
const MNativeEntry* m_float64array_ctor(uint32_t* count);
const MNativeEntry* m_typedarray_shared(uint32_t* count);
const MNativeEntry* m_typedarray_statics(uint32_t* count);
const MNativeEntry* m_ta_intrinsic(uint32_t* count);
const MNativeEntry* m_ta_getters(uint32_t* count);
const MNativeEntry* m_arraybuffer_getters(uint32_t* count);
const MNativeEntry* m_dataview_getters(uint32_t* count);
const MNativeEntry* m_dataview_ctor(uint32_t* count);
const MNativeEntry* m_dataview_methods(uint32_t* count);
const MNativeEntry* m_arraybuffer_methods(uint32_t* count);
const MNativeEntry* m_buffer_module_natives(uint32_t* count);
const MNativeEntry* m_buffer_statics(uint32_t* count);
const MNativeEntry* m_buffer_methods(uint32_t* count);
const MNativeEntry* m_domexception_natives(uint32_t* count);
const MNativeEntry* m_structured_clone_natives(uint32_t* count);
int m_to_json_consult(VM* vm, MValue v, MValue key, MValue* out);
const MNativeEntry* m_textdecoder_ctor_natives(uint32_t* count);
const MNativeEntry* m_btoa_natives(uint32_t* count);
const MNativeEntry* m_atob_natives(uint32_t* count);
const MNativeEntry* m_textdecoder_methods_natives(uint32_t* count);
const MNativeEntry* m_textencoder_ctor_natives(uint32_t* count);
const MNativeEntry* m_textencoder_methods_natives(uint32_t* count);
const MNativeEntry* m_iter_builtin_natives(uint32_t* count);
const MNativeEntry* m_gen_method_natives(uint32_t* count);
const MNativeEntry* m_date_ctor(uint32_t* count);
const MNativeEntry* m_date_statics(uint32_t* count);
const MNativeEntry* m_date_methods(uint32_t* count);
const MNativeEntry* m_regexp_ctor_natives(uint32_t* count);
const MNativeEntry* m_regexp_methods_natives(uint32_t* count);
const MNativeEntry* m_regexp_face_getter_natives(uint32_t* count);
const MNativeEntry* m_regexp_symbol_method_natives(uint32_t* count);
/* the shared regexp-face planter (ctor + OP_NEW_REGEXP) */
struct MObject* m_regexp_face_new(struct VM* vm, struct MObject* o,
                                  struct MString* source, unsigned flags);

/* ————————————————————————————————————————————————
 * WeakRef / FinalizationRegistry — the weak-edges tier
 *
 * The record types (GC_WREF / GC_FREG nodes) — the first mikro values
 * whose tracer deliberately does not mark: a record's target and
 * unregister token are weak edges, so mark never reaches them; the
 * GC's post-mark hook observes their death (the only instant the
 * final bits are readable while every node is still allocated) and
 * nulls them in place. The held value and the registry's callback are
 * strong (spec: kept alive until the delivery runs). The JS faces are
 * plain objects with hidden \x01wr / \x01fr slots (the generator-face
 * pattern) whose proto chains to the registry-planted prototype.
 * ———————————————————————————————————————————————— */
typedef struct MWRefRec {
    GcNode gc;                   /* the collector head (offset-0 law: the
                                  * tracer reads the payload pointer as
                                  * this struct) */
    MValue target;              /* the weak target; M_UNDEFINED once dead */
    MValue token;               /* registrations: the weak unregister token */
    MValue held;                /* registrations: the strong held value */
    struct MFRegRec* owner;     /* null: a plain WeakRef; else a registration */
    struct MWRefRec *wkPrev, *wkNext; /* the global weak-record list */
    struct MWRefRec *oPrev, *oNext;   /* the owning registry's list */
} MWRefRec;

typedef struct MFRegRec {
    GcNode gc;                  /* the collector head (offset-0 law) */
    MValue callback;            /* the cleanup callback (strong) */
    struct MWRefRec* regs;      /* the registry's live registrations */
} MFRegRec;

/* records (gc_alloc'd: the sweep owns them; the ctor links the global
 * list, the finalizer unlinks — the heads-never-memset law applies) */
MWRefRec* m_wrec_new(VM* vm);
MFRegRec* m_frec_new(VM* vm);
/* the face accessors: null unless v is the right face carrying the
 * right hidden slot */
struct MWRefRec* m_wref_node_of(MValue face);
struct MFRegRec* m_freg_node_of(MValue face);
/* the weak-keyable law (objects of every boxed kind + plain symbols) */
int m_weak_keyable(MValue v);
/* deref/ctor keepalive: the target stays rooted until the next job
 * boundary (V8's keep-alive law, the tick-granular approximation) */
void m_weakref_keepalive_push(MValue target);
void m_weakref_job_boundary(void);
/* the post-GC finalization delivery drain (m_jobs_drain calls it) */
void m_cleanup_drain(struct VM* vm);

const MNativeEntry* m_wref_ctor(uint32_t* count);
const MNativeEntry* m_wref_methods(uint32_t* count);
const MNativeEntry* m_freg_ctor(uint32_t* count);
const MNativeEntry* m_freg_methods(uint32_t* count);

/* VM-layer callback bridge (vm.c): invoke a function value on a fresh
 * nested interpreter boundary; array natives use this for map/filter/… */
MValue m_call_value(VM* vm, MValue fn, MValue thisv, MValue* argv, uint32_t argc);

#endif
